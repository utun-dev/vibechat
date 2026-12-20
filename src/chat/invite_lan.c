#include "invite_lan.h"
#include "../local_transport/local_transport.h"
#include "../local_transport/platform.h"
#include "../routing_layer/sock_match.h"
#include "../routing_layer/topo_group.h"
#include "../transport_layer/etcp_connections.h"
#include "../transport_layer/stcp_client.h"
#include "../utun_instance.h"
#include "../../lib/mem.h"

#include <stdio.h>
#include <string.h>

#define LAN_TIMEOUT_MS 1000
#define CAT DEBUG_CATEGORY_DISCOVERY

struct lan_probe {
    struct lan_probe* next;
    struct invite_lan* owner;
    uint8_t ed[32];
    int priority, pending, success;
    uint32_t index;
    struct InviteAddr addr;
    struct stcp_client* tcp;
};

struct invite_lan {
    struct UTUN_INSTANCE* inst;
    uint64_t channel;
    uint8_t recipient[32];
    struct lan_probe* probes;
    unsigned pending;
    int starting;
    void* deadline;
    invite_lan_done_fn done;
    void* arg;
};

static int lan_ipv4(uint32_t ip) {
    unsigned first = ntohl(ip) >> 24;
    return first && first != 127 && first < 224 && !ip_is_public(ip);
}

static int lan_target(const struct local_interface* iface, const struct InviteAddr* addr, struct sockaddr_storage* target) {
    memset(target, 0, sizeof(*target));
    if (addr->family == 4 && iface->address.ss_family == AF_INET) {
        struct sockaddr_in* v4 = (struct sockaddr_in*)target;
        v4->sin_family = AF_INET; v4->sin_port = htons(addr->port);
        memcpy(&v4->sin_addr, addr->address, 4);
        uint32_t own = ((const struct sockaddr_in*)&iface->address)->sin_addr.s_addr;
        if (!lan_ipv4(own) || !lan_ipv4(v4->sin_addr.s_addr) || own == v4->sin_addr.s_addr) return 0;
    } else if (addr->family == 6 && iface->address.ss_family == AF_INET6) {
        struct sockaddr_in6* v6 = (struct sockaddr_in6*)target;
        v6->sin6_family = AF_INET6; v6->sin6_port = htons(addr->port); v6->sin6_scope_id = iface->index;
        memcpy(&v6->sin6_addr, addr->address, 16);
        const struct in6_addr* own = &((const struct sockaddr_in6*)&iface->address)->sin6_addr;
        if (!IN6_IS_ADDR_LINKLOCAL(own) || !memcmp(own, addr->address, 16)) return 0;
    } else return 0;
    return local_on_interface(iface, target);
}

int invite_lan_present(struct UTUN_INSTANCE* inst, const uint8_t recipient[32], uint32_t ifindex, const struct InviteAddr* addr) {
    struct local_interface interfaces[LOCAL_INTERFACE_MAX];
    size_t n = local_transport_peer_interfaces(inst->local_transport, recipient, interfaces, LOCAL_INTERFACE_MAX);
    struct sockaddr_storage target;
    for (size_t i = 0; i < n; i++)
        if (interfaces[i].index == ifindex && lan_target(&interfaces[i], addr, &target)) return 1;
    return 0;
}

static void udp_result(int success, uint16_t rtt, void* arg, uint64_t nonce, const uint8_t* data, size_t size);

void invite_lan_cancel(struct invite_lan* lan) {
    if (!lan) return;
    if (lan->deadline) uasync_cancel_timeout(lan->inst->ua, lan->deadline);
    while (lan->probes) {
        struct lan_probe* p = lan->probes; lan->probes = p->next;
        p->owner = NULL; /* destroy может синхронно вызвать TCP callback. */
        if (p->tcp) stcp_client_destroy(p->tcp);
        else if (p->pending) etcp_cancel_pings(lan->inst, udp_result, p);
        u_free(p);
    }
    u_free(lan);
}

static void lan_finish(struct invite_lan* lan) {
    struct TOPO_GROUP* group = topo_groups_find(lan->inst->topo_groups, lan->channel);
    const struct lan_probe* best = NULL;
    for (struct lan_probe* p = lan->probes; group && p; p = p->next) {
        if (!p->success || !topo_node_best_path(topo_node_find_by_ed(group, p->ed)) ||
            !invite_lan_present(lan->inst, lan->recipient, p->index, &p->addr)) continue;
        if (!best || p->priority < best->priority || (p->priority == best->priority && memcmp(p->ed, best->ed, 32) < 0)) best = p;
    }
    DEBUG_INFO(CAT, "LAN invite result=%s interface=%u pending=%u",
        best ? sc_public_key_hex(best->ed, (char[65]){0}) : "use main priority", best ? best->index : 0, lan->pending);
    lan->done(lan->arg, best ? best->ed : NULL, best ? &best->addr : NULL, best ? best->index : 0);
    invite_lan_cancel(lan);
}

static void lan_deadline(void* arg) {
    struct invite_lan* lan = arg;
    lan->deadline = NULL;
    lan_finish(lan);
}

static void probe_result(int success, uint16_t rtt, void* arg) {
    struct lan_probe* p = arg;
    struct invite_lan* lan = p->owner;
    if (!lan) return;
    p->pending = 0; p->tcp = NULL; p->success = success;
    DEBUG_DEBUG(CAT, "LAN invite probe peer=%s ifindex=%u port=%u proto=%u ok=%d rtt_ms=%.1f",
        sc_public_key_hex(p->ed, (char[65]){0}), p->index, p->addr.port, p->addr.proto, success, rtt / 10.0);
    if (!--lan->pending && !lan->starting) lan_finish(lan);
}

static void udp_result(int success, uint16_t rtt, void* arg, uint64_t nonce, const uint8_t* data, size_t size) {
    (void)nonce; (void)data; (void)size;
    probe_result(success, rtt, arg);
}

static void probe_address(struct invite_lan* lan, const struct local_interface* iface, const struct TOPO_NODE* node,
    int priority, const struct InviteAddr* addr) {
    struct sockaddr_storage target;
    if (!lan_target(iface, addr, &target)) return;
    struct UTUN_INSTANCE* inst = lan->inst;
    struct ETCP_SOCKET* sock = NULL;
    if (addr->proto == TOPO_PROTO_UDP) {
        for (sock = inst->etcp_sockets; sock; sock = sock->next)
            if (!sock->is_tcp && sock->fd != SOCKET_INVALID && sock_matches_lan(sock, &iface->address, iface->index)) break;
        if (!sock) { DEBUG_DEBUG(CAT, "LAN invite no matching UDP socket ifindex=%u", iface->index); return; }
    }
    struct lan_probe* p = u_calloc(1, sizeof(*p));
    if (!p) { DEBUG_ERROR(CAT, "LAN probe allocation failed"); return; }
    p->owner = lan; p->index = iface->index; p->priority = priority; p->addr = *addr;
    memcpy(p->ed, node->ed25519_public_key, 32);
    p->next = lan->probes; lan->probes = p; p->pending = 1; lan->pending++;
    DEBUG_DEBUG(CAT, "LAN invite probe node=%s ifindex=%u source=%s target=%s proto=%u",
        sc_public_key_hex(p->ed, (char[65]){0}), iface->index, sockaddr_storage_to_str(&iface->address).str,
        sockaddr_storage_to_str(&target).str, addr->proto);
    if (sock) {
        if (!etcp_send_ping_to_socket(inst, sock, node->public_key, &target, LAN_TIMEOUT_MS, udp_result, p, NULL, 0, 0)) return;
    } else if (addr->proto & TOPO_PROTO_TCP) {
        struct reality_client_config config = {0};
        const struct TOPO_REALITY_SOCK* rs = topo_node_find_reality_sock(node, addr->socketId);
        if (addr->proto & TOPO_PROTO_REALITY) {
            if (!rs || strlen(rs->server_name) >= INVITE_SNAME_MAX) {
                DEBUG_WARN(CAT, "LAN invite unusable REALITY parameters socket=%u", addr->socketId);
                probe_result(0, 0, p); return;
            }
            topo_node_reality_config(&config, rs);
        }
        char host[80];
        if (addr->family == 6) snprintf(host, sizeof(host), "%s%%%u", ip_to_str(addr->address, AF_INET6).str, iface->index);
        else snprintf(host, sizeof(host), "%s", ip_to_str(addr->address, AF_INET).str);
        struct stcp_client* tcp = stcp_ping_send(inst->ua, host, addr->port, &inst->my_keys, node->public_key,
            inst->my_ed25519_pubkey, inst->client_type, inst->keepalive_interval, LAN_TIMEOUT_MS, probe_result, p, NULL, inst,
            addr->proto & TOPO_PROTO_REALITY ? &config : NULL, &iface->address);
        if (!p->pending) return;
        if (tcp) { p->tcp = tcp; return; }
    }
    DEBUG_WARN(CAT, "LAN invite cannot start probe interface=%u target=%s", iface->index, sockaddr_storage_to_str(&target).str);
    probe_result(0, 0, p);
}

struct invite_lan* invite_lan_start(struct TOPO_GROUP* group, const uint8_t recipient[32], const struct invite_node* nodes,
    size_t count, invite_lan_done_fn done, void* arg) {
    struct UTUN_INSTANCE* inst = group->instance;
    struct local_interface interfaces[LOCAL_INTERFACE_MAX];
    size_t n = local_transport_peer_interfaces(inst->local_transport, recipient, interfaces, LOCAL_INTERFACE_MAX);
    if (!n) { DEBUG_DEBUG(CAT, "LAN invite no active discovery interfaces"); return NULL; }
    struct invite_lan* lan = u_calloc(1, sizeof(*lan));
    if (!lan) { DEBUG_ERROR(CAT, "LAN invite allocation failed"); return NULL; }
    lan->inst = inst; lan->channel = group->group_id; lan->arg = arg; lan->done = done; lan->starting = 1;
    memcpy(lan->recipient, recipient, 32);
    lan->deadline = uasync_set_timeout(inst->ua, LAN_TIMEOUT_MS * 10, lan, lan_deadline, "invite-lan");
    if (!lan->deadline) { DEBUG_ERROR(CAT, "LAN invite deadline unavailable"); u_free(lan); return NULL; }
    for (size_t i = 0; i < count; i++) {
        const struct invite_node* member = &nodes[i];
        if (!member->priority || !memcmp(member->ed, inst->my_ed25519_pubkey, 32) || !memcmp(member->ed, recipient, 32)) continue;
        const struct TOPO_GROUP_NODE* peer = topo_node_find_by_ed(group, member->ed);
        const struct TOPO_NODE* node = peer ? peer->identity : NULL;
        if (!node || !node->timestamp) continue;
        for (const struct TOPO_ADDR4* a = node->v4_addrs; a; a = a->next) {
            if (!a->port || a->type != TOPO_ADDR_INTERFACE) continue;
            struct InviteAddr addr = {.family=4, .socketId=a->socket_id, .proto=a->protocol, .port=a->port};
            memcpy(addr.address, a->addr, 4);
            for (size_t j = 0; j < n; j++) probe_address(lan, &interfaces[j], node, member->priority, &addr);
        }
        for (const struct TOPO_ADDR6* a = node->v6_addrs; a; a = a->next) {
            if (!a->port || a->type != TOPO_ADDR_INTERFACE) continue;
            struct InviteAddr addr = {.family=6, .socketId=a->socket_id, .proto=a->protocol, .port=a->port};
            memcpy(addr.address, a->addr, 16);
            for (size_t j = 0; j < n; j++) probe_address(lan, &interfaces[j], node, member->priority, &addr);
        }
    }
    lan->starting = 0;
    if (!lan->pending) { invite_lan_cancel(lan); return NULL; }
    DEBUG_DEBUG(CAT, "LAN invite interfaces=%zu probes=%u", n, lan->pending);
    return lan;
}
