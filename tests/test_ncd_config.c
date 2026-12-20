#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "utun_instance.h"
#include "config_parser.h"
#include "chat/chat_core.h"
#include "routing_layer/topo_group.h"
#include "routing_layer/topo_node_sqlite.h"
#include "routing_layer/nat_detection.h"
#include "transport_layer/etcp.h"
#include "transport_layer/etcp_api.h"
#include "transport_layer/etcp_connections.h"
#include "transport_layer/node_conn_direct.h"
#include "transport_layer/stcp_link.h"
#include "../lib/u_async.h"
#include "../lib/debug_config.h"
#include "test_utils.h"

/* Настроенный транспорт к UTUN-серверу не даёт общего членства: JOIN отклоняется, NAT не выбирает сервер. */
static void check_chat_bootstrap(struct UASYNC* ua) {
    const char* listener = "[global]\nauto_sockets=no\n[server:udp]\naddr=127.0.0.1:0\ntype=public\n"
                           "[allowed_keys]\nallow_all=yes\n[ntp]\nenabled=no\n";
    struct UTUN_INSTANCE* server = utun_instance_create_from_str(ua, listener); assert(server);
    assert(utun_instance_init(server) == 0);
    char public_key[65], config[1024];
    for (unsigned i = 0; i < 32; i++) snprintf(public_key + i * 2, 3, "%02x", server->my_keys.public_key[i]);
    uint16_t port = ss_get_port(&server->etcp_sockets->local_addr);
    snprintf(config, sizeof(config), "%s[client:bootstrap]\npeer_public_key=%s\nlink=127.0.0.1:%u\n"
             "[chatserver]\ngroup_autoconnect=0\n", listener, public_key, port);
    struct UTUN_INSTANCE* client = utun_instance_create_from_str(ua, config); assert(client);
    assert(utun_core_start(client) == 0 && chat_service_start(client) == 0);
    struct ETCP_CONN* conn = node_conn_direct_get_conn(client->config_conn_handles->transport); assert(conn);
    uint64_t until = get_time_tb() + 50000;
    while (!conn->links_up && get_time_tb() < until) uasync_poll(ua, 10);
    assert(conn->links_up && !client->utun_started && !topo_groups_get_default(client->topo_groups));
    struct TOPO_PEER_REQUEST* request = NULL;
    struct TOPO_GROUP* group = topo_groups_get_default(server->topo_groups); assert(group);
    assert(topo_group_peer_open(group, client->node_id, &request) == 0);
    until = get_time_tb() + 5000;
    while (get_time_tb() < until) uasync_poll(ua, 10);
    assert(!topo_groups_get_default(client->topo_groups) && !topo_group_peer_ready(group, client->node_id));
    assert(conn->links_up && !conn->close_requested && !client->config_conn_handles->request);
    struct nat_check_status status;
    assert(nat_detection_get_status(client->nat_det, client->etcp_sockets, &status) == 0);
    assert(!memcmp(status.observer, (const uint8_t[32]){0}, 32) && !memcmp(status.helper, (const uint8_t[32]){0}, 32));
    /* После замены сокета bootstrap восстанавливается без записи сервера в общем реестре узлов. */
    assert(!topo_node_registry_find(client->topo_groups, server->node_id));
    etcp_socket_remove(client->etcp_sockets);
    struct ETCP_SOCKET* replacement = NULL;
    assert(etcp_create_server_socket(client, client->config->servers, &replacement) == 0 && replacement);
    client_connections_network_changed(client);
    until = get_time_tb() + 50000;
    while ((client->config_conn_handles->retry_timer || !conn->links_up) && get_time_tb() < until) uasync_poll(ua, 10);
    assert(!client->config_conn_handles->retry_timer && conn->links_up && !conn->close_requested);
    assert(node_conn_direct_get_conn(client->config_conn_handles->transport) == conn);
    assert(!topo_groups_get_default(client->topo_groups));
    topo_group_peer_close(request);
    utun_instance_destroy(client); utun_instance_destroy(server); uasync_poll(ua, 0);
    DEBUG_INFO(DEBUG_CATEGORY_CONNECTION, "[PASS] configured bootstrap UP without UTUN; incoming UTUN JOIN rejected; no NAT candidate");
    DEBUG_INFO(DEBUG_CATEGORY_CONNECTION, "[PASS] bootstrap without signed NODEINFO restores UDP after replacing local socket");
}

/* Полный reload сохраняет выбор сервисов и не включает UTUN у работающего чата. */
static void check_chat_reload(struct UASYNC* ua) {
    char directory[] = "/tmp/utun-config-chat-XXXXXX", path[512];
    assert(test_mkdtemp(directory) == 0); snprintf(path, sizeof(path), "%s/node.cfg", directory);
    struct UTUN_INSTANCE* inst = NULL;
    for (unsigned pass = 0; pass < 2; pass++) {
        FILE* file = fopen(path, "w"); assert(file);
        assert(fprintf(file, "[global]\nauto_sockets=no\ntun_ifname=chat%u\n"
                       "[server:udp]\naddr=127.0.0.1:0\ntype=public\n[ntp]\nenabled=no\n"
                       "[chatserver]\ngroup_autoconnect=0\n", pass) > 0);
        assert(fclose(file) == 0);
        if (!pass) {
            inst = utun_instance_create(ua, path); assert(inst);
            assert(utun_core_start(inst) == 0 && chat_service_start(inst) == 0);
        } else inst = utun_instance_reload(inst, ua, path);
        assert(inst && inst->core_started && inst->chat_started && !inst->utun_started);
        assert(!topo_groups_get_default(inst->topo_groups));
    }
    utun_instance_destroy(inst); uasync_poll(ua, 0);
    test_unlink(path); test_rmdir(directory);
    DEBUG_INFO(DEBUG_CATEGORY_CONNECTION, "[PASS] full reload preserves core/chat without starting UTUN");
}

static int links(struct ETCP_CONN* conn) {
    int count = 0;
    for (struct ETCP_LINK* link = conn->links; link; link = link->next) count++;
    return count;
}

static void endpoint(struct CFG_CLIENT_LINK* link, struct CFG_SERVER* local, int port) {
    memset(link, 0, sizeof(*link)); link->local_srv = local;
    struct sockaddr_in* addr = (struct sockaddr_in*)&link->remote_addr;
    addr->sin_family = AF_INET; addr->sin_addr.s_addr = htonl(0x7f000001); addr->sin_port = htons((uint16_t)port);
}

/* Сохранённый NODEINFO переживает запуск и годится для секции без link=. */
static void check_configured_addresses(struct UASYNC* ua) {
    const char* listener = "[global]\nauto_sockets=no\n[server:udp]\naddr=127.0.0.1:0\ntype=public\n"
                           "[allowed_keys]\nallow_all=yes\n[ntp]\nenabled=no\n";
    struct UTUN_INSTANCE* server = utun_instance_create_from_str(ua, listener); assert(server && !utun_instance_init(server));
    uint16_t port = ss_get_port(&server->etcp_sockets->local_addr);
    uint16_t old_port = port == 9 ? 10 : 9;
    struct TOPO_ADDR4 address = {.addr={127,0,0,1}, .port=old_port, .protocol=TOPO_PROTO_UDP};
    struct TOPO_NODE snapshot = {.node_id=server->node_id, .v4_addrs=&address};
    memcpy(snapshot.public_key, server->my_keys.public_key, sizeof(snapshot.public_key));
    memcpy(snapshot.ed25519_public_key, server->my_ed25519_pubkey, sizeof(snapshot.ed25519_public_key));
    assert(!topo_node_sign_self(server, &snapshot));
    char directory[] = "/tmp/utun-client-addresses-XXXXXX", base[1024], config[1024], key[65];
    assert(!test_mkdtemp(directory));
    for (unsigned i = 0; i < 32; i++) snprintf(key + i * 2, 3, "%02x", server->my_keys.public_key[i]);
    assert(snprintf(base, sizeof(base), "[global]\ndb_path=%s\n%s", directory, listener + strlen("[global]\n")) < (int)sizeof(base));
    struct UTUN_INSTANCE* client = utun_instance_create_from_str(ua, base); assert(client && client->db_worker);
    assert(!topo_node_sqlite_snapshot_put(client->topo_sqlite_db, &snapshot));
    utun_instance_destroy(client);

    assert(snprintf(config, sizeof(config), "%s[client:stored]\npeer_public_key=%s\nlink=udp:127.0.0.1:%u\n",
                    base, key, port) < (int)sizeof(config));
    client = utun_instance_create_from_str(ua, config); assert(client && !utun_instance_init(client));
    struct TOPO_GROUP* group = topo_groups_get_default(client->topo_groups); assert(group);
    uint64_t until = get_time_tb() + 50000;
    while (!topo_group_peer_ready(group, server->node_id) && get_time_tb() < until) uasync_poll(ua, 10);
    assert(topo_group_peer_ready(group, server->node_id));
    struct ETCP_CONN* conn = node_conn_direct_get_conn(client->config_conn_handles->transport); assert(conn);
    assert(links(conn) == 1 && ss_get_port(&conn->links->remote_addr) == port);
    assert(!node_conn_direct_update_node(client, server->node_id));
    assert(links(conn) == 1 && ss_get_port(&conn->links->remote_addr) == port);

    struct CFG_CLIENT replacement = {.name="stored"};
    memcpy(replacement.peer_public_key_hex, key, sizeof(key));
    struct CFG_CLIENT_LINK target;
    uint16_t new_port = old_port == 9 && port != 10 ? 10 : 11;
    endpoint(&target, client->config->servers, new_port);
    replacement.links = &target;
    assert(!init_client_connections(client, &replacement));
    assert(node_conn_direct_get_conn(client->config_conn_handles->transport) == conn);
    assert(links(conn) == 1 && ss_get_port(&conn->links->remote_addr) == new_port);
    until = get_time_tb() + 14000;
    while (get_time_tb() < until) uasync_poll(ua, 10);
    assert(links(conn) == 1 && ss_get_port(&conn->links->remote_addr) == new_port);
    utun_instance_destroy(client);

    /* Воспроизводим сохранённую старую запись для отдельного запуска с тем же пиром. */
    assert(snprintf(config, sizeof(config), "%s/fallback", directory) < (int)sizeof(config));
    assert(snprintf(base, sizeof(base), "[global]\ndb_path=%s\n%s", config, listener + strlen("[global]\n")) < (int)sizeof(base));
    client = utun_instance_create_from_str(ua, base); assert(client);
    assert(!topo_node_sqlite_snapshot_put(client->topo_sqlite_db, &snapshot));
    utun_instance_destroy(client);
    assert(snprintf(config, sizeof(config), "%s[client:stored]\npeer_public_key=%s\n", base, key) < (int)sizeof(config));
    client = utun_instance_create_from_str(ua, config); assert(client && !utun_instance_init(client));
    until = get_time_tb() + 50000;
    while (!(conn = node_conn_direct_get_conn(client->config_conn_handles->transport)) && get_time_tb() < until) uasync_poll(ua, 10);
    assert(conn && links(conn) == 1 && ss_get_port(&conn->links->remote_addr) == old_port);
    endpoint(&target, client->config->servers, new_port);
    assert(!init_client_connections(client, &replacement));
    assert(links(conn) == 1 && ss_get_port(&conn->links->remote_addr) == new_port);
    replacement.links = NULL;
    assert(!init_client_connections(client, &replacement));
    assert(links(conn) == 1 && ss_get_port(&conn->links->remote_addr) == old_port);
    utun_instance_destroy(client); utun_instance_destroy(server); uasync_poll(ua, 0);
    assert(!test_remove_tree(directory));
    DEBUG_INFO(DEBUG_CATEGORY_CONNECTION, "[PASS] client link overrides stored address through startup, reload and retry; empty link list uses SQL");
}

static void policy_wait(struct UASYNC* ua, unsigned milliseconds) {
    uint64_t until = get_time_tb() + milliseconds * 10;
    while (get_time_tb() < until) uasync_poll(ua, 10);
}

static unsigned policy_links(struct ETCP_CONN* conn) {
    unsigned mask = 0;
    for (struct ETCP_LINK* link = conn->links; link; link = link->next)
        if (!link->closing) mask |= !link->is_tcp ? 2 : link->reality_set ? 4 : 1;
    return mask;
}

static struct ETCP_LINK *ready_link(struct ETCP_CONN *conn, int tcp) {
    for (struct ETCP_LINK *link = conn->links; link; link = link->next)
        if (link->is_tcp == tcp && link->initialized && link->link_status && !link->closing) return link;
    return NULL;
}

static void policy_event(struct NODE_CONN_DIRECT* h, enum ncd_event event, void* arg) {
    (void)h;
    if (event == NCD_EVENT_TIMEOUT) (*(unsigned*)arg)++;
}

static void check_connection_policy(struct UASYNC* ua) {
    struct connection_order parsed;
    const char* valid[] = {"TUR1", "TUR2-4", "RUT2-1", "U3", "RT2-3600"};
    const char* invalid[] = {"", "TT1", "X1", "T2", "T2-0", "T2-3601", "T3-4", "T2-01", "T4"};
    for (unsigned i = 0; i < sizeof(valid) / sizeof(*valid); i++) assert(!connection_order_parse(valid[i], &parsed));
    for (unsigned i = 0; i < sizeof(invalid) / sizeof(*invalid); i++) assert(connection_order_parse(invalid[i], &parsed) < 0);
    struct UTUN_INSTANCE* peer = utun_instance_create_from_str(ua,
        "[global]\nauto_sockets=no\n[server:udp]\naddr=127.0.0.1:0\ntype=public\n"
        "[allowed_keys]\nallow_all=yes\n[ntp]\nenabled=no\n");
    struct UTUN_INSTANCE* inst = utun_instance_create_from_str(ua,
        "[global]\nauto_sockets=no\n[server:udp]\naddr=127.0.0.1:0\ntype=public\n[ntp]\nenabled=no\n");
    assert(peer && inst && !utun_instance_init(peer) && !utun_instance_init(inst));
    struct TOPO_ADDR4 tcp = {.addr={127,0,0,1}, .port=9, .protocol=TOPO_PROTO_TCP};
    struct TOPO_ADDR4 udp = {.addr={127,0,0,1}, .port=9, .protocol=TOPO_PROTO_UDP, .next=&tcp};
    struct TOPO_NODE ni = {.node_id=peer->node_id, .v4_addrs=&udp};
    memcpy(ni.public_key, peer->my_keys.public_key, 32);
    memcpy(ni.ed25519_public_key, peer->my_ed25519_pubkey, 32);
    const char* policies[] = {"TU1", "TU2-1", "TU3", ""};
    for (unsigned i = 0; i < 4; i++) {
        unsigned timeouts = 0;
        struct NODE_CONN_DIRECT* handle = NULL;
        strcpy(peer->config->global.connection_order, policies[i][0] ? policies[i] : "TUR3");
        assert(!topo_node_sign_self(peer, &ni));
        if (i == 3) {
            /* Новый peer: ранее сохранённый подписанный снимок имеет приоритет над bootstrap. */
            struct SC_MYKEYS fresh; assert(sc_generate_keypair(&fresh) == SC_OK);
            memcpy(ni.public_key, fresh.public_key, 32);
            ni.node_id = sc_derive_node_id_from_pubkey(fresh.public_key);
            ni.timestamp = 0; ni.connection_order[0] = 0;
        }
        assert(node_conn_direct_open_node(inst, ni.node_id, policy_event, &timeouts, &handle, &ni, NULL) != NCD_ERR);
        struct ETCP_CONN* conn = node_conn_direct_get_conn(handle); assert(conn);
        assert(policy_links(conn) == (i == 2 ? 3 : i == 3 ? 2 : 1));
        if (i != 2) {
            policy_wait(ua, 1150);
            assert(policy_links(conn) == (i == 0 ? 1 : i == 1 ? 2 : 1));
            if (i == 1 || i == 3) {
                assert(!timeouts);
                policy_wait(ua, 1100);
                assert(timeouts == 1);
                assert(policy_links(conn) == (i == 1 ? 1 : 2));
            }
        }
        node_conn_direct_force_close(handle); uasync_poll(ua, 0);
    }
    /* Неудачный TCP, успешный UDP: таймер останавливается, владельцы делят выбранный транспорт. */
    ni.node_id = peer->node_id; ni.timestamp = 0;
    memcpy(ni.public_key, peer->my_keys.public_key, 32);
    udp.port = ss_get_port(&peer->etcp_sockets->local_addr);
    strcpy(peer->config->global.connection_order, "TU2-1");
    assert(!topo_node_sign_self(peer, &ni));
    unsigned timeouts = 0;
    struct NODE_CONN_DIRECT *first = NULL, *second = NULL;
    assert(node_conn_direct_open_node(inst, ni.node_id, policy_event, &timeouts, &first, &ni, NULL) != NCD_ERR);
    assert(node_conn_direct_open(inst, ni.node_id, policy_event, &timeouts, &second, NULL) == NCD_REUSED);
    policy_wait(ua, 1500);
    struct ETCP_CONN* conn = node_conn_direct_get_conn(first);
    assert(conn && conn->links_up && conn->state == 1 && ready_link(conn, 0) && !ready_link(conn, 1) && !timeouts);
    node_conn_direct_close(first);
    policy_wait(ua, 1200);
    assert(node_conn_direct_get_conn(second) == conn && conn->links_up && policy_links(conn) == 2 && !timeouts);
    /* Новый NODEINFO сохраняет работающий UDP; после DOWN выбирается новая политика TCP-only. */
    strcpy(peer->config->global.connection_order, "T1");
    assert(!topo_node_sign_self(peer, &ni));
    struct NODE_CONN_DIRECT* third = NULL;
    assert(node_conn_direct_open_node(inst, ni.node_id, NULL, NULL, &third, &ni, NULL) == NCD_REUSED);
    assert(policy_links(conn) == 2);
    node_conn_direct_close(third);
    struct ETCP_LINK* live = conn->links;
    while (live && (live->closing || live->is_tcp)) live = live->next;
    assert(live); etcp_link_close(live);
    policy_wait(ua, 150);
    assert(policy_links(conn) == 1);
    node_conn_direct_force_close(second);
    utun_instance_destroy(inst); utun_instance_destroy(peer); uasync_poll(ua, 0);
    DEBUG_INFO(DEBUG_CATEGORY_CONNECTION, "[PASS] connection order parsing, modes 1/2/3, bootstrap RUT2-1 and full-pass retry");
}

struct promotion_test {
    struct ETCP_CONN *conn;
    unsigned up, down, peer_down, timeout, lost;
    uint64_t drop_until;
};

static void promotion_peer_event(struct ETCP_CONN *conn, int event, void *arg) {
    (void)conn;
    struct promotion_test *test = arg;
    test->peer_down += event == ETCP_CBK_EVENT_DOWN;
}

static unsigned close_acks, priority_checks, received;

static void promotion_log(int level, const char *category, const char *message) {
    (void)level; (void)category;
    close_acks += strstr(message, "LINK_CLOSE_ACK RX") != NULL;
    priority_checks += strstr(message, "priority check begin") != NULL;
}

static void promotion_event(struct NODE_CONN_DIRECT *h, enum ncd_event event, void *arg) {
    struct promotion_test *test = arg;
    assert(node_conn_direct_get_conn(h) == test->conn || event == NCD_EVENT_CLOSED);
    test->up += event == NCD_EVENT_UP; test->down += event == NCD_EVENT_DOWN; test->timeout += event == NCD_EVENT_TIMEOUT;
}

static ssize_t promotion_loss(socket_t fd, const void *bytes, size_t len, const struct sockaddr *addr, socklen_t addr_len,
                              struct ETCP_LINK *link, void *arg) {
    (void)link;
    struct promotion_test *test = arg;
    if (get_time_tb() < test->drop_until) { test->lost++; return len; }
    return socket_sendto(fd, bytes, len, addr, addr_len);
}

static void promotion_link(struct ETCP_CONN *conn, struct ETCP_LINK *link, int old_state, int old_status, void *arg) {
    (void)old_state;
    struct promotion_test *test = arg;
    if (conn != test->conn || link->is_tcp || old_status || !link->link_status || test->drop_until) return;
    test->drop_until = get_time_tb() + 1800;
    link->send_hook = promotion_loss; link->send_hook_ctx = test;
}

static void promotion_receive(struct ETCP_CONN *conn, struct ll_entry *e) {
    (void)conn;
    assert((e->len == 3 || (!received && e->len == 1300)) &&
           e->dgram[0] == 253 && e->dgram[1] == received && e->dgram[2] == (uint8_t)(255 - received));
    for (unsigned i = 3; i < e->len; i++) assert(e->dgram[i] == (uint8_t)i);
    received++; queue_dgram_free(e); queue_entry_free(e);
}

static void promotion_send(struct ETCP_CONN *conn, unsigned i) {
    struct ll_entry *e = ll_alloc_lldgram(3); assert(e);
    e->dgram[0] = 253; e->dgram[1] = i; e->dgram[2] = 255 - i; e->len = 3;
    assert(!etcp_send(conn, e));
}

static void promotion_duplicate_close(struct ETCP_CONN *conn, uint64_t old_tag) {
    struct ll_entry *e = ll_alloc_lldgram(sizeof(struct ncd_path_control_msg)); assert(e);
    struct ncd_path_control_msg *msg = (void *)e->dgram;
    msg->header.cmd = ETCP_ID_NCD_CONTROL; msg->header.subcmd = NCD_SUBCMD_LINK_CLOSE;
    memcpy(msg->header.ed25519, conn->instance->my_ed25519_pubkey, sizeof(msg->header.ed25519));
    uint64_t wire = htobe64(conn->reset_id); memcpy(msg->epoch, &wire, sizeof(wire));
    wire = htobe64(old_tag); memcpy(msg->tag, &wire, sizeof(wire)); e->len = sizeof(*msg);
    assert(!etcp_send(conn, e));
}

static ssize_t promotion_hold_tcp(socket_t fd, const void *bytes, size_t len, const struct sockaddr *addr, socklen_t addr_len,
                                 struct ETCP_LINK *link, void *arg) {
    (void)fd; (void)addr; (void)addr_len;
    struct promotion_test *test = arg;
    if (get_time_tb() < test->drop_until) { test->lost++; return len; }
    return stcp_link_send(link->tcp_link, bytes, len) ? -1 : (ssize_t)len;
}

enum promotion_case { PROMOTE_RETRY, PROMOTE_INCOMING_CONFLICT, PROMOTE_INCOMING, PROMOTE_NEW_ADDRESS, PROMOTE_SMALL_MTU };

/* Реальные TCP/UDP loopback. Сначала отказ UDP, затем ответ на повтор INIT, встречный UDP или новый адрес. */
static void check_priority_promotion(struct UASYNC *ua, enum promotion_case mode) {
    const char *cfg = "[global]\nauto_sockets=no\nconnection_order=RUT2-1\n"
            "[server:udp]\naddr=127.0.0.1:0\ntype=public\n[server:stcp]\naddr=127.0.0.1:0\ntype=public\ntransport=tcp\n"
            "[allowed_keys]\nallow_all=yes\n[ntp]\nenabled=no\n";
    struct UTUN_INSTANCE *a = utun_instance_create_from_str(ua, cfg), *b = utun_instance_create_from_str(ua, cfg);
    assert(a && b && !utun_instance_init(a) && !utun_instance_init(b));
    if (mode == PROMOTE_INCOMING_CONFLICT) strcpy(a->config->global.connection_order, "TU2-1");
    struct ETCP_SOCKET *a_udp = a->etcp_sockets, *b_udp = b->etcp_sockets, *b_tcp = b->etcp_sockets;
    while (a_udp && a_udp->is_tcp) a_udp = a_udp->next;
    while (b_udp && b_udp->is_tcp) b_udp = b_udp->next;
    while (b_tcp && !b_tcp->is_tcp) b_tcp = b_tcp->next;
    assert(a_udp && b_udp && b_tcp);
    b_udp->type = CFG_SERVER_TYPE_PRIVATE;
    struct TOPO_ADDR4 tcp = {.addr={127,0,0,1}, .port=ss_get_port(&b_tcp->local_addr), .protocol=TOPO_PROTO_TCP};
    struct TOPO_ADDR4 udp = {.addr={127,0,0,1}, .port=ss_get_port(&b_udp->local_addr), .protocol=TOPO_PROTO_UDP, .next=&tcp};
    if (mode == PROMOTE_NEW_ADDRESS) udp.port = udp.port == 9 ? 10 : 9;
    struct TOPO_NODE snapshot = {.node_id=b->node_id, .v4_addrs=&udp};
    memcpy(snapshot.public_key, b->my_keys.public_key, 32);
    memcpy(snapshot.ed25519_public_key, b->my_ed25519_pubkey, 32);
    assert(!topo_node_sign_self(b, &snapshot));
    assert(!etcp_bind(b, 253, promotion_receive));
    struct promotion_test test = {0};
    struct NODE_CONN_DIRECT *owner = NULL;
    close_acks = priority_checks = received = 0;
    debug_set_log_hook(promotion_log);
    assert(node_conn_direct_open_node(a, b->node_id, promotion_event, &test, &owner, &snapshot, NULL) != NCD_ERR);
    struct ETCP_CONN *conn = test.conn = node_conn_direct_get_conn(owner);
    uint64_t until = get_time_tb() + 50000;
    while ((!ready_link(conn, 1) || !priority_checks) && get_time_tb() < until) uasync_poll(ua, 10);
    struct ETCP_LINK *tcp_path = ready_link(conn, 1);
    struct ETCP_CONN *other = instance_find_conn(b, a->node_id);
    assert(tcp_path && other && ready_link(other, 1) && test.up == 1 && priority_checks == 1);
    uint64_t old_tag = tcp_path->path_tag, old_epoch = conn->reset_id;
    unsigned resets = conn->reset_count, peer_resets = other->reset_count;
    etcp_conn_add_cbk(other, promotion_peer_event, &test, ETCP_CBK_EVENT_DOWN);
    assert(old_tag && ready_link(other, 1)->peer_path_tag == old_tag);
    if (mode == PROMOTE_SMALL_MTU) {
        test.drop_until = get_time_tb() + 4000;
        tcp_path->send_hook = promotion_hold_tcp; tcp_path->send_hook_ctx = &test;
        uint8_t fragment[1302] = {(uint8_t)1300, 1300 >> 8, 253, 0, 255};
        for (unsigned i = 3; i < 1300; i++) fragment[i + 2] = i;
        assert(!etcp_int_send(conn, fragment, sizeof(fragment)));
    }
    for (unsigned i = mode == PROMOTE_SMALL_MTU; i < 10; i++) promotion_send(conn, i);
    if (mode == PROMOTE_RETRY) {
        uint64_t retries = conn->diagnostic_retries;
        etcp_add_link_status_cbk(a, promotion_link, &test);
        policy_wait(ua, 180);
        assert(!ready_link(conn, 0));
        b_udp->type = CFG_SERVER_TYPE_PUBLIC;
        for (unsigned i = 10; i < 30; i++) promotion_send(conn, i);
        until = get_time_tb() + 50000;
        while ((!ready_link(conn, 0) || ready_link(conn, 1) || ready_link(other, 1) || !close_acks || received != 30) &&
               get_time_tb() < until) uasync_poll(ua, 10);
        assert(ready_link(conn, 0) && ready_link(other, 0) && policy_links(conn) == 2 && policy_links(other) == 2);
        assert(close_acks && test.lost && received == 30 && etcp_peer_path_retired(other, old_epoch, old_tag));
        assert(conn->diagnostic_retries > retries);
        etcp_remove_link_status_cbk(a, promotion_link, &test);
        /* Повтор команды со старым поколением не может закрыть новый линк с тем же коротким ID. */
        conn->last_assigned_link_id = (uint8_t)old_tag - 1;
        struct sockaddr_storage remote = b_tcp->local_addr;
        struct ETCP_LINK *replacement = etcp_link_new(conn, NULL, &remote, 0);
        assert(replacement && replacement->local_link_id == (uint8_t)old_tag);
        etcp_tcp_link_start_connect(replacement, &remote, 0);
        until = get_time_tb() + 30000;
        while ((!ready_link(other, 1) || !ready_link(conn, 1)) && get_time_tb() < until) uasync_poll(ua, 10);
        assert(ready_link(other, 1) && ready_link(conn, 1) == replacement);
        uint64_t tag = replacement->path_tag;
        assert(tag > old_tag && ready_link(other, 1)->peer_path_tag == tag && !etcp_peer_path_retired(other, old_epoch, tag));
        unsigned previous = close_acks;
        promotion_duplicate_close(conn, old_tag);
        until = get_time_tb() + 20000;
        while (close_acks == previous && get_time_tb() < until) uasync_poll(ua, 10);
        assert(close_acks > previous && ready_link(other, 1) && ready_link(other, 1)->peer_path_tag == tag);
    } else if (mode == PROMOTE_SMALL_MTU) {
        policy_wait(ua, 150);
        b_udp->type = CFG_SERVER_TYPE_PUBLIC;
        until = get_time_tb() + 30000;
        while (!ready_link(conn, 0) && get_time_tb() < until) uasync_poll(ua, 10);
        assert(ready_link(conn, 0) && ready_link(conn, 1) == tcp_path && !received && test.lost);
        until = get_time_tb() + 50000;
        while ((policy_links(conn) != 2 || policy_links(other) != 2 || received != 10) && get_time_tb() < until) uasync_poll(ua, 10);
        assert(received == 10 && policy_links(conn) == 2 && policy_links(other) == 2);
    } else {
        policy_wait(ua, 2400);
        assert(priority_checks == 1 && policy_links(conn) == 1 && received == 10);
        if (mode == PROMOTE_NEW_ADDRESS) {
            b_udp->type = CFG_SERVER_TYPE_PUBLIC;
            udp.port = ss_get_port(&b_udp->local_addr);
            assert(!topo_node_sign_self(b, &snapshot));
            struct NODE_CONN_DIRECT *additional = NULL;
            assert(node_conn_direct_open_node(a, b->node_id, NULL, NULL, &additional, &snapshot, NULL) == NCD_REUSED);
            node_conn_direct_close(additional);
        } else assert(etcp_link_new(other, b_udp, &a_udp->local_addr, 0));
        until = get_time_tb() + 40000;
        while (!ready_link(conn, 0) && get_time_tb() < until) uasync_poll(ua, 10);
        assert(ready_link(conn, 0) && ready_link(conn, 0)->is_server == (mode != PROMOTE_NEW_ADDRESS));
        if (mode == PROMOTE_INCOMING_CONFLICT) {
            policy_wait(ua, 220);
            assert(ready_link(conn, 1) == tcp_path && ready_link(other, 1));
        } else {
            until = get_time_tb() + 40000;
            while ((policy_links(conn) != 2 || policy_links(other) != 2) && get_time_tb() < until) uasync_poll(ua, 10);
            assert(policy_links(conn) == 2 && policy_links(other) == 2);
            assert(priority_checks == (mode == PROMOTE_NEW_ADDRESS ? 2 : 1));
        }
    }
    assert(conn->reset_id == old_epoch && conn->reset_count == resets && other->reset_count == peer_resets);
    assert(test.up == 1 && !test.down && !test.peer_down && !test.timeout);
    etcp_conn_remove_cbk(other, promotion_peer_event, &test);
    debug_set_log_hook(NULL);
    node_conn_direct_force_close(owner); utun_instance_destroy(a); utun_instance_destroy(b); uasync_poll(ua, 0);
    static const char *checks[] = {
        "TCP to UDP, lost control recovered, bilateral close and duplicate with reused ID",
        "failed probe only once; conflicting incoming UDP preserves TCP",
        "incoming UDP with agreeing policies retires outgoing TCP on both peers",
        "new advertised address restarts the higher-priority probe",
        "smaller MTU: TCP stays until its oversized ordered DATA is acknowledged"
    };
    printf("[PASS] %s\n", checks[mode]);
}

int main(void) {
    debug_config_init(); debug_set_level(DEBUG_LEVEL_INFO);
    utun_instance_set_tun_init_enabled(0);
    struct UASYNC* ua = uasync_create(); assert(ua);
    check_connection_policy(ua);
    check_priority_promotion(ua, PROMOTE_RETRY);
    check_priority_promotion(ua, PROMOTE_INCOMING_CONFLICT);
    check_priority_promotion(ua, PROMOTE_INCOMING);
    check_priority_promotion(ua, PROMOTE_NEW_ADDRESS);
    check_priority_promotion(ua, PROMOTE_SMALL_MTU);
    check_chat_bootstrap(ua);
    check_chat_reload(ua);
    check_configured_addresses(ua);
    struct UTUN_INSTANCE* inst = utun_instance_create_from_str(ua,
        "[global]\n"
        "my_private_key=704f2e012c8fa8768130cb0f988a997dccb628372bc5ceccacc78dcbfec5916f\n"
        "my_public_key=7c3bfd8ea1410a9b3d979f56743ca8cd7f52a6e33c7bdcd3cd56163e11b6274f\n"
        "[server: udp]\naddr=127.0.0.1:0\ntype=public\n"
        "[server: tcp]\naddr=127.0.0.1:0\ntype=public\ntransport=tcp\n");
    assert(inst && utun_core_start(inst) == 0);
    assert(!inst->config->global.gui_utun_enabled && !inst->utun_started && !topo_groups_get_default(inst->topo_groups));
    for (struct ETCP_SOCKET* sock = inst->etcp_sockets; sock; sock = sock->next) {
        uint16_t port;
        if (sock->is_tcp) {
            struct stcp_server* listener = stcp_server_list_find_by_sock(inst, sock); assert(listener);
            port = stcp_link_server_get_port(listener);
        } else {
            struct sockaddr_storage bound; socklen_t size = sizeof(bound);
            assert(getsockname(sock->fd, (struct sockaddr*)&bound, &size) == 0);
            port = ss_get_port(&bound);
        }
        assert(port && ss_get_port(&sock->local_addr) == port && ss_get_port(&sock->interface_addr) == port);
        DEBUG_INFO(DEBUG_CATEGORY_SOCKET, "ephemeral %s socket=%s actual_port=%u verified", sock->is_tcp ? "TCP" : "UDP", sock->name, port);
    }
    struct CFG_SERVER *udp = NULL, *tcp = NULL;
    for (struct CFG_SERVER* s = inst->config->servers; s; s = s->next) {
        if (!strcmp(s->name, "udp")) udp = s;
        if (!strcmp(s->name, "tcp")) tcp = s;
    }
    assert(udp && tcp);
    struct CFG_CLIENT client = { .name = "peer" };
    struct SC_MYKEYS peer; assert(sc_generate_keypair(&peer) == SC_OK);
    for (int i = 0; i < 32; i++) snprintf(client.peer_public_key_hex + i * 2, 3, "%02x", peer.public_key[i]);
    struct CFG_CLIENT_LINK first, second, third;
    endpoint(&first, udp, 9); endpoint(&second, udp, 10); endpoint(&third, tcp, 11);
    first.next = &second; second.next = &third; client.links = &first;
    assert(init_client_connections(inst, &client) == 0);
    assert(inst->config_conn_handles && !inst->config_conn_handles->next);
    assert(!inst->config_conn_handles->request);
    struct ETCP_CONN* conn = node_conn_direct_get_conn(inst->config_conn_handles->transport);
    assert(conn && links(conn) == 2 && !conn->fin_wait);
    assert(utun_service_start(inst) == 0);
    assert(topo_group_peer_conn(inst->config_conn_handles->request) == conn);
    utun_service_stop(inst);
    assert(!inst->config_conn_handles->request && !topo_groups_get_default(inst->topo_groups));
    assert(node_conn_direct_get_conn(inst->config_conn_handles->transport) == conn && !conn->fin_wait);
    DEBUG_INFO(DEBUG_CATEGORY_CONNECTION, "[PASS] configured transport works without UTUN and survives UTUN start/stop");
    assert(utun_service_start(inst) == 0);
    struct NODE_CONN_DIRECT* chat = NULL;
    assert(node_conn_direct_open(inst, conn->peer_node_id, NULL, NULL, &chat, NULL) == NCD_REUSED);
    assert(init_client_connections(inst, &client) == 0);
    assert(topo_group_peer_conn(inst->config_conn_handles->request) == conn && links(conn) == 2 && !conn->fin_wait);

    /* Ошибка нового набора не освобождает предыдущие handles. */
    struct CFG_CLIENT invalid = { .name = "invalid", .peer_public_key_hex = "not-a-key" };
    client.next = &invalid;
    struct CONFIG_CONN_HANDLE* previous = inst->config_conn_handles;
    assert(init_client_connections(inst, &client) < 0 && inst->config_conn_handles == previous);
    assert(node_conn_direct_get_conn(chat) == conn && !conn->fin_wait);
    client.next = NULL;

    /* REALITY идёт по тому же NCD пути; полное SNI не обрезается. */
    node_conn_direct_force_close(chat); chat = NULL;
    client.links = &third; client.reality_enabled = 1;
    reality_client_config_set_defaults(&client.reality);
    memcpy(client.reality.server_static_pubkey, peer.public_key, 32);
    memset(client.reality.server_name, 'a', 180); client.reality.server_name[180] = 0;
    assert(init_client_connections(inst, &client) == 0);
    conn = node_conn_direct_get_conn(inst->config_conn_handles->transport);
    assert(links(conn) == 1);
    struct ETCP_LINK* real = NULL;
    for (struct ETCP_LINK* link = conn->links; link; link = link->next) if (link->is_tcp) real = link;
    assert(real && real->reality_set && !strcmp(real->reality.server_name, client.reality.server_name));
    assert(init_client_connections(inst, &client) == 0 && links(conn) == 1);
    assert(init_client_connections(inst, NULL) == 0 && !inst->config_conn_handles);
    assert(!chat);
    uasync_poll(ua, 0);
    /* Клиентский TCP/REALITY не требует локального TCP listen-сокета. */
    struct ETCP_SOCKET* sock = inst->etcp_sockets;
    while (sock) {
        struct ETCP_SOCKET* next = sock->next;
        if (sock->is_tcp) etcp_socket_remove(sock);
        sock = next;
    }
    third.local_srv = NULL;
    assert(init_client_connections(inst, &client) == 0);
    conn = topo_group_peer_conn(inst->config_conn_handles->request);
    assert(conn && links(conn) == 1 && conn->links->is_tcp && !conn->links->conn);
    assert(conn->links->reality_set && !strcmp(conn->links->reality.server_name, client.reality.server_name));
    /* CLOSED восстанавливает транспорт из собственной копии конфига, включая REALITY и привязку сокета. */
    etcp_connection_close(conn);
    while (inst->config_conn_handles->transport) uasync_poll(ua, 0);
    assert(!inst->config_conn_handles->transport && inst->config_conn_handles->retry_timer);
    uint64_t until = get_time_tb() + 30000;
    while (!inst->config_conn_handles->transport && get_time_tb() < until) uasync_poll(ua, 10);
    assert(inst->config_conn_handles->transport && !inst->config_conn_handles->retry_timer);
    conn = node_conn_direct_get_conn(inst->config_conn_handles->transport);
    assert(conn && conn->links->reality_set && !strcmp(conn->links->reality.server_name, client.reality.server_name));
    DEBUG_INFO(DEBUG_CATEGORY_CONNECTION, "[PASS] configured transport reopens after CLOSED with retained REALITY parameters");
    assert(init_client_connections(inst, NULL) == 0);
    inst->running = 0; utun_instance_destroy(inst);
    uasync_poll(ua, 0);
    uasync_destroy(ua, 0);
    return 0;
}
