/* Пропуск недоступных автосокетов, восстановление, ошибки ОС и владение ресурсами на настоящем ядре. */
#include "nat_fixture.h"
#include "test_membership.h"
#include "chat/chat_setting.h"
#include "../src/transport_layer/auto_socket.h"
#include "../src/transport_layer/stcp_link.h"
#include "../lib/sqlite3.h"
#include <ifaddrs.h>
#include <net/if.h>

static int fake_network, present = 1, fail_udp, fail_tcp, fail_random, deny_save, creates;
static unsigned address_scans;
static int fail_scan, fail_bind_type, fail_bind_family, bind_error, bind_failures, bind_remaining, clobber_close, fake_ipv6;
static uint32_t address = 0x7f000001;
static struct sockaddr_in fake_address;
static struct sockaddr_in6 fake_address_v6;
static struct ifaddrs fake_iface, fake_iface_v6;

extern int __real_getifaddrs(struct ifaddrs**);
extern void __real_freeifaddrs(struct ifaddrs*);
int __wrap_getifaddrs(struct ifaddrs** out) {
    if (!fake_network) return __real_getifaddrs(out);
    address_scans++;
    if (fail_scan) { errno = EIO; return -1; }
    memset(&fake_address, 0, sizeof(fake_address));
    fake_address.sin_family = AF_INET; fake_address.sin_addr.s_addr = htonl(address);
    fake_iface = (struct ifaddrs){.ifa_name = "lo", .ifa_flags = present ? IFF_UP : 0,
        .ifa_addr = (struct sockaddr*)&fake_address};
    if (fake_ipv6) {
        memset(&fake_address_v6, 0, sizeof(fake_address_v6)); fake_address_v6.sin6_family = AF_INET6;
        assert(inet_pton(AF_INET6, "fd42::1", &fake_address_v6.sin6_addr) == 1);
        fake_iface_v6 = (struct ifaddrs){.ifa_name = "lo", .ifa_flags = fake_iface.ifa_flags,
            .ifa_addr = (struct sockaddr*)&fake_address_v6};
        fake_iface.ifa_next = &fake_iface_v6;
    }
    *out = &fake_iface; return 0;
}
void __wrap_freeifaddrs(struct ifaddrs* list) { if (list != &fake_iface) __real_freeifaddrs(list); }

/* Отказ настоящего bind; cleanup намеренно стирает errno, как успешный closesocket в Winsock. */
extern int __real_bind(int, const struct sockaddr*, socklen_t);
int __wrap_bind(int fd, const struct sockaddr* addr, socklen_t len) {
    if (fail_bind_type && bind_remaining) {
        int type; socklen_t size = sizeof(type);
        assert(getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &size) == 0);
        if (type == fail_bind_type && (!fail_bind_family || addr->sa_family == fail_bind_family)) {
            bind_failures++;
            if (bind_remaining > 0) bind_remaining--;
            errno = bind_error; return -1;
        }
    }
    return __real_bind(fd, addr, len);
}
extern int __real_socket_close_wrapper(socket_t);
int __wrap_socket_close_wrapper(socket_t fd) {
    int result = __real_socket_close_wrapper(fd);
    if (clobber_close) errno = 0;
    return result;
}

extern struct ETCP_SOCKET* __real_etcp_socket_add(struct UTUN_INSTANCE*, struct CFG_SERVER*);
struct ETCP_SOCKET* __wrap_etcp_socket_add(struct UTUN_INSTANCE* instance, struct CFG_SERVER* server) {
    if (!strncmp(server->name, "as_", 3)) {
        creates++;
        if (fail_udp) { errno = ENOMEM; return NULL; }
    }
    struct ETCP_SOCKET* result = __real_etcp_socket_add(instance, server);
    if (!result && fail_bind_type == SOCK_DGRAM) assert(socket_get_error() == bind_error);
    return result;
}
extern struct stcp_server* __real_stcp_server_listen(struct stcp_link_config*, uint16_t,
    stcp_server_on_link_cb, struct ETCP_SOCKET*);
struct stcp_server* __wrap_stcp_server_listen(struct stcp_link_config* config, uint16_t port,
    stcp_server_on_link_cb callback, struct ETCP_SOCKET* socket) {
    if (fail_tcp) { errno = ENOMEM; return NULL; }
    struct stcp_server* result = __real_stcp_server_listen(config, port, callback, socket);
    if (!result && fail_bind_type == SOCK_STREAM) assert(socket_get_error() == bind_error);
    return result;
}
extern int __real_random_bytes(uint8_t*, size_t);
int __wrap_random_bytes(uint8_t* out, size_t size) {
    if (fail_random) { errno = EIO; return -1; }
    return __real_random_bytes(out, size);
}

static struct ETCP_SOCKET* owned_socket(struct UTUN_INSTANCE* instance, int tcp) {
    struct ETCP_SOCKET* result = NULL;
    for (struct ETCP_SOCKET* es = instance->etcp_sockets; es; es = es->next) {
        if (strncmp(es->name, "as_lo_v4_", 9) || es->is_tcp != tcp) continue;
        assert(!result); result = es;
    }
    return result;
}

static int port_count(struct UTUN_INSTANCE* instance, int* port) {
    sqlite3_stmt* statement = NULL;
    assert(sqlite3_prepare_v2(instance->topo_sqlite_db,
        "SELECT count(*), max(port) FROM auto_socket_ports WHERE if_name='lo'", -1, &statement, NULL) == SQLITE_OK);
    assert(sqlite3_step(statement) == SQLITE_ROW);
    int count = sqlite3_column_int(statement, 0);
    if (port) *port = sqlite3_column_int(statement, 1);
    assert(sqlite3_finalize(statement) == SQLITE_OK);
    return count;
}

static int authorizer(void* arg, int operation, const char* table, const char* column,
    const char* database, const char* trigger) {
    (void)arg; (void)column; (void)database; (void)trigger;
    return deny_save && operation == SQLITE_INSERT && table && !strcmp(table, "auto_socket_ports") ? SQLITE_DENY : SQLITE_OK;
}

static void rescan(struct nat_fixture* fixture, struct UTUN_INSTANCE* instance) {
    auto_socket_on_network_change(instance); uasync_poll(fixture->ua, 0);
}

/* A получает подписанные адреса B через C. У B отдельный, скрытый сокет для связи с C. */
static void check_chat_address_recovery(void) {
    struct nat_fixture fixture; nat_fixture_init(&fixture);
    fixture.transport_only = 1;
    /* Один удерживаемый запрос проверяет восстановление транспорта и группового обмена. */
    struct UTUN_INSTANCE* a = nat_fixture_node(&fixture, "127.0.0.5", NULL, "[global]\nhide_my_sockets=yes\n");
    struct UTUN_INSTANCE* c = nat_fixture_node(&fixture, "127.0.0.6", NULL, NULL);
    fake_network = 1; address = 0x7f000002;
    struct UTUN_INSTANCE* b = nat_fixture_node(&fixture, "127.0.0.4", NULL,
        "[global]\nauto_sockets=yes\nauto_socket_protocols=udp\nauto_socket_skip_no_default_route=no\nconnection_order=TU2-1\n");
    nat_fixture_add_public_socket(b, "carrier", "127.0.0.4")->type = CFG_SERVER_TYPE_PRIVATE;

    struct UTUN_INSTANCE* nodes[] = {a, b, c};
    struct TOPO_GROUP* groups[3];
    char channel[65]; sc_public_key_hex(c->my_ed25519_pubkey, channel);
    const char* name = "CHAT address recovery";
    uint8_t signature[64];
    assert(!test_group_signature(channel, name, c->my_ed25519_pubkey, c->my_keys.public_key,
        c->my_ed25519_pubkey, c->my_ed25519_privkey, signature));
    for (unsigned i = 0; i < 3; i++) {
        assert(!chat_setting_set(nodes[i], "group_autoconnect", "0"));
        nat_detection_set_automatic(nodes[i]->nat_det, 0);
        assert(!member_sync_init(nodes[i]));
        assert(!topo_node_sqlite_channel_put(nodes[i]->topo_sqlite_db, channel, name, c->my_ed25519_pubkey,
            c->my_keys.public_key, NULL, c->my_ed25519_pubkey, NULL, signature));
        for (unsigned j = 0; j < 3; j++) {
            assert(test_member_seed(nodes[i], channel, nodes[j]->my_keys.public_key, nodes[j]->my_ed25519_pubkey,
                nodes[j]->my_ed25519_privkey, c->my_ed25519_privkey, "{}", NULL, NULL) >= 0);
        }
        groups[i] = topo_groups_create_group(nodes[i]->topo_groups, 42, TOPO_GROUP_TYPE_CHAT, channel);
        assert(groups[i]);
    }
    assert(!topo_group_new_conn(groups[0], nat_fixture_connect(&fixture, a, "udp", c)));
    assert(!topo_group_new_conn(groups[1], nat_fixture_connect(&fixture, b, "carrier", c)));
    uint64_t deadline = get_time_tb() + 50000;
    while (get_time_tb() < deadline && !topo_node_find_by_id(groups[0], b->node_id)) uasync_poll(fixture.ua, 10);
    assert(topo_node_find_by_id(groups[0], b->node_id) && !instance_find_conn(a, b->node_id));

    const struct ETCP_SOCKET* socket = owned_socket(b, 0); assert(socket);
    struct sockaddr_storage old_endpoint = socket->local_addr;
    uint64_t old_generation = socket->generation;
    struct TOPO_PEER_REQUEST* request = NULL;
    assert(!topo_group_peer_open_ed(groups[0], b->my_ed25519_pubkey, &request));
    deadline = get_time_tb() + 50000;
    while (get_time_tb() < deadline && topo_group_peer_phase(request) != TOPO_PEER_READY) uasync_poll(fixture.ua, 10);
    struct ETCP_CONN* direct = topo_group_peer_conn(request);
    assert(topo_group_peer_phase(request) == TOPO_PEER_READY && direct && direct->links_up == 1);
    assert(!etcp_conn_ref_take(direct));
    assert(route_ping_addr_equal(&direct->links->remote_addr, &old_endpoint, 1));
    const struct TOPO_NODE* known = topo_node_registry_find(a->topo_groups, b->node_id);
    uint64_t old_timestamp = known->timestamp;
    DEBUG_INFO(DEBUG_CATEGORY_SOCKET, "CHAT address test READY node=%016llx endpoint=%s timestamp=%llu",
        (unsigned long long)b->node_id, sockaddr_storage_to_str(&old_endpoint).str, (unsigned long long)old_timestamp);

    present = 0; rescan(&fixture, b);
    assert(!owned_socket(b, 0));
    deadline = get_time_tb() + 120000;
    do { uasync_poll(fixture.ua, 10); known = topo_node_registry_find(a->topo_groups, b->node_id); }
    while (get_time_tb() < deadline && (!known || known->v4_addrs || direct->links_up));
    assert(known && known->timestamp > old_timestamp && !known->v4_addrs && !direct->links_up);
    uint64_t offline_timestamp = known->timestamp;
    /* Дождаться выбора протокола после DOWN, пока в новом NODEINFO нет ни одного адреса. */
    deadline = get_time_tb() + 2000;
    while (get_time_tb() < deadline) uasync_poll(fixture.ua, 10);
    assert(topo_group_peer_conn(request) == direct && topo_group_peer_ready(groups[0], c->node_id));
    assert(topo_group_peer_ready(groups[1], c->node_id));

    address = 0x7f000003; present = 1; rescan(&fixture, b);
    socket = owned_socket(b, 0); assert(socket && socket->generation != old_generation);
    struct sockaddr_storage new_endpoint = socket->local_addr;
    assert(!route_ping_addr_equal(&new_endpoint, &old_endpoint, 0));
    DEBUG_INFO(DEBUG_CATEGORY_SOCKET, "CHAT address test rebound node=%016llx old=%s new=%s offline_timestamp=%llu",
        (unsigned long long)b->node_id, sockaddr_storage_to_str(&old_endpoint).str, sockaddr_storage_to_str(&new_endpoint).str,
        (unsigned long long)offline_timestamp);

    uint64_t rebound = get_time_tb();
    deadline = rebound + 30000;
    while (get_time_tb() < deadline &&
        (topo_group_peer_phase(request) != TOPO_PEER_READY || !topo_group_peer_ready(groups[1], a->node_id))) uasync_poll(fixture.ua, 10);
    known = topo_node_registry_find(a->topo_groups, b->node_id);
    const struct TOPO_ADDR4* advertised = known ? known->v4_addrs : NULL;
    DEBUG_INFO(DEBUG_CATEGORY_SOCKET, "CHAT address test result node=%016llx timestamp=%llu port=%u links_up=%u phase=%d elapsed_ms=%llu",
        (unsigned long long)b->node_id, (unsigned long long)(known ? known->timestamp : 0), advertised ? advertised->port : 0,
        direct->links_up, topo_group_peer_phase(request), (unsigned long long)((get_time_tb() - rebound) / 10));
    assert(known && known->timestamp > offline_timestamp && topo_node_verify(known) == 0);
    assert(advertised && advertised->port == ss_get_port(&new_endpoint) &&
        !memcmp(advertised->addr, &((const struct sockaddr_in*)&new_endpoint)->sin_addr, 4));
    assert(topo_group_peer_phase(request) == TOPO_PEER_READY && topo_group_peer_ready(groups[1], a->node_id));
    assert(topo_group_peer_conn(request) == direct && direct->links_up == 1 &&
        route_ping_addr_equal(&direct->links->remote_addr, &new_endpoint, 1));
    assert(topo_group_peer_ready(groups[0], c->node_id) && topo_group_peer_ready(groups[1], c->node_id));

    topo_group_peer_close(request);
    etcp_conn_ref_free(direct);
    for (unsigned i = 0; i < 3; i++) member_sync_destroy(nodes[i]);
    nat_fixture_cleanup(&fixture);
    fake_network = 0; address = 0x7f000001;
}

/* Скрытие проверяем на настоящих UDP/TCP endpoints и опубликованном снимке во всех режимах. */
static void check_hidden_sockets(void) {
    struct nat_fixture fixture; nat_fixture_init(&fixture);
    const char* modes[] = {"no", "android", "yes"};
    fake_network = 1;
    for (unsigned i = 0; i < 3; i++) {
        char extra[512];
        snprintf(extra, sizeof(extra), "[global]\nhide_my_sockets=yes\nauto_sockets=%s\n"
                 "auto_socket_skip_no_default_route=no\n[server:tcp]\naddr=127.0.0.1:0\ntransport=tcp\ntype=public\n", modes[i]);
        struct UTUN_INSTANCE* instance = nat_fixture_node(&fixture, "127.0.0.1", NULL, extra);
        unsigned tcp = 0, udp = 0;
        for (struct ETCP_SOCKET* s = instance->etcp_sockets; s; s = s->next) {
            assert(s->type == CFG_SERVER_TYPE_PRIVATE);
            if (s->is_tcp) tcp++; else udp++;
        }
        assert(tcp && udp);
        if (i == 1) {
            uint64_t generation = test_etcp_bound_socket(instance, "udp")->generation;
            struct utun_config* next = parse_config_from_buf(extra, strlen(extra), "hidden-reconcile"); assert(next);
            /* Сохраняем UDP-секцию, чтобы проверить повторную классификацию без пересоздания. */
            struct CFG_SERVER* udp_server = u_calloc(1, sizeof(*udp_server)); assert(udp_server);
            struct CFG_SERVER* original = instance->config->servers;
            while (original && strcmp(original->name, "udp")) original = original->next;
            assert(original); *udp_server = *original;
            udp_server->next = next->servers; next->servers = udp_server;
            auto_socket_reload_config(instance, next);
            assert(test_etcp_bound_socket(instance, "udp")->generation == generation);
        } else if (i == 2) {
            uint64_t generation = owned_socket(instance, 0)->generation;
            rescan(&fixture, instance);
            assert(owned_socket(instance, 0)->generation == generation);
        }
        assert(topo_node_update_my_addresses(instance) >= 0);
        struct TOPO_NODE* node = topo_node_registry_find(instance->topo_groups, instance->node_id); assert(node);
        assert(!node->v4_addrs && !node->v6_addrs && !node->v4_sock_meta && !node->v6_sock_meta && !node->reality_socks);
        for (struct ETCP_SOCKET* s = instance->etcp_sockets; s; s = s->next) assert(s->type == CFG_SERVER_TYPE_PRIVATE);
        DEBUG_INFO(DEBUG_CATEGORY_SOCKET, "PASS hidden sockets mode=%s tcp=%u udp=%u; NODEINFO has no endpoints", modes[i], tcp, udp);
    }
    struct UTUN_INSTANCE* target = nat_fixture_node(&fixture, "127.0.0.8", NULL, NULL);
    assert(test_etcp_bound_socket(target, "udp")->type == CFG_SERVER_TYPE_PUBLIC);
    assert(nat_fixture_connect(&fixture, fixture.nodes[0], "udp", target)->links_up);
    DEBUG_INFO(DEBUG_CATEGORY_SOCKET, "PASS private source establishes outgoing UDP connection to public peer");
    nat_fixture_cleanup(&fixture);
    fake_network = 0;
}

int main(void) {
    debug_config_init(); debug_set_level(DEBUG_LEVEL_WARN);
    debug_set_category_level(DEBUG_CATEGORY_SOCKET, DEBUG_LEVEL_INFO);
    if (getenv("UTUN_TEST_DEBUG")) {
        debug_set_category_level(DEBUG_CATEGORY_BGP, DEBUG_LEVEL_INFO);
        debug_set_category_level(DEBUG_CATEGORY_ETCP, DEBUG_LEVEL_INFO);
    }
    check_chat_address_recovery();
    check_hidden_sockets();
    struct nat_fixture fixture; nat_fixture_init(&fixture);
    struct UTUN_INSTANCE* instance = nat_fixture_node(&fixture, "127.0.0.9", NULL, NULL);
    struct ETCP_SOCKET* fixed = test_etcp_bound_socket(instance, "udp");
    instance->config->global.auto_sockets = CFG_AUTO_SOCKETS_SYSTEM;
    instance->config->global.auto_socket_protocols = CFG_AUTO_SOCKET_UDP;
    instance->config->global.auto_socket_skip_no_default_route = 0;
    fake_network = 1;

    assert(auto_socket_init(instance) == 0);
    struct ETCP_SOCKET* first = owned_socket(instance, 0); assert(first);
    int saved_port; assert(port_count(instance, &saved_port) == 1 && saved_port == ss_get_port(&first->local_addr));
    auto_socket_destroy(instance);
    assert(!owned_socket(instance, 0) && port_count(instance, NULL) == 1 && instance->etcp_sockets == fixed);
    assert(auto_socket_init(instance) == 0);
    assert(ss_get_port(&owned_socket(instance, 0)->local_addr) == saved_port);
    DEBUG_INFO(DEBUG_CATEGORY_SOCKET, "PASS auto port persistence and owned endpoint destruction");

    address = 0x7f000002; fail_udp = 1;
    rescan(&fixture, instance);
    assert(!owned_socket(instance, 0));
    fail_udp = 0; rescan(&fixture, instance);
    assert(owned_socket(instance, 0) && ntohl(((struct sockaddr_in*)&owned_socket(instance, 0)->local_addr)->sin_addr.s_addr) == address);
    DEBUG_INFO(DEBUG_CATEGORY_SOCKET, "PASS failed UDP replacement leaves no stale pointer; next scan recovers");

    auto_socket_on_network_change(instance); auto_socket_on_network_change(instance);
    int before = creates;
    auto_socket_destroy(instance); uasync_poll(fixture.ua, 0);
    assert(creates == before && !instance->auto_socket_state && !owned_socket(instance, 0));
    assert(auto_socket_init(instance) == 0);
    present = 0; rescan(&fixture, instance);
    assert(!owned_socket(instance, 0) && port_count(instance, NULL) == 0);
    auto_socket_destroy(instance); present = 1;
    DEBUG_INFO(DEBUG_CATEGORY_SOCKET, "PASS pending scan cancellation and pruning absent interfaces");

    assert(sqlite3_set_authorizer(instance->topo_sqlite_db, authorizer, NULL) == SQLITE_OK);
    deny_save = 1;
    assert(auto_socket_init(instance) == 0 && owned_socket(instance, 0));
    assert(sqlite3_get_autocommit(instance->topo_sqlite_db) && port_count(instance, NULL) == 0);
    auto_socket_destroy(instance); deny_save = 0;
    assert(sqlite3_set_authorizer(instance->topo_sqlite_db, NULL, NULL) == SQLITE_OK);
    DEBUG_INFO(DEBUG_CATEGORY_SOCKET, "PASS failed port save does not leave a SQLite transaction open");

    fail_random = 1;
    address_scans = 0;
    assert(auto_socket_init(instance) == 0 && instance->auto_socket_state && !owned_socket(instance, 0));
    assert(address_scans == 1); /* Единый снимок для списка интерфейсов и классификации, сокеты ещё не создаются. */
    fail_random = 0;
    rescan(&fixture, instance); assert(owned_socket(instance, 0));
    auto_socket_destroy(instance);
    DEBUG_INFO(DEBUG_CATEGORY_SOCKET, "PASS port generation failure skips socket; next scan recovers");

    instance->config->global.auto_socket_protocols = CFG_AUTO_SOCKET_BOTH;
    fail_tcp = 1;
    assert(auto_socket_init(instance) == 0 && instance->auto_socket_state && owned_socket(instance, 0) && !owned_socket(instance, 1));
    uint64_t udp_generation = owned_socket(instance, 0)->generation;
    fail_tcp = 0;
    rescan(&fixture, instance);
    assert(owned_socket(instance, 1) && owned_socket(instance, 0)->generation == udp_generation);
    uint64_t tcp_generation = owned_socket(instance, 1)->generation;
    rescan(&fixture, instance);
    assert(owned_socket(instance, 1)->generation == tcp_generation && owned_socket(instance, 0)->generation == udp_generation);
    address = 0x7f000003; rescan(&fixture, instance);
    assert(owned_socket(instance, 1)->generation != tcp_generation && owned_socket(instance, 0)->generation != udp_generation);
    auto_socket_on_network_change(instance); auto_socket_destroy(instance); uasync_poll(fixture.ua, 0);
    assert(instance->etcp_sockets == fixed && !stcp_server_list_count(instance));
    DEBUG_INFO(DEBUG_CATEGORY_SOCKET, "PASS TCP failure preserves UDP; recovery and unchanged scans preserve working endpoints");

    fail_udp = 1;
    assert(auto_socket_init(instance) == 0 && !owned_socket(instance, 0) && owned_socket(instance, 1));
    tcp_generation = owned_socket(instance, 1)->generation;
    fail_udp = 0; rescan(&fixture, instance);
    assert(owned_socket(instance, 0) && owned_socket(instance, 1)->generation == tcp_generation);
    auto_socket_destroy(instance);
    DEBUG_INFO(DEBUG_CATEGORY_SOCKET, "PASS UDP failure preserves TCP; next scan adds only missing UDP");

    fail_udp = fail_tcp = 1;
    struct UTUN_INSTANCE* offline = nat_fixture_node(&fixture, "127.0.0.10", NULL,
        "[global]\nauto_sockets=yes\nauto_socket_protocols=tcp+udp\nauto_socket_skip_no_default_route=no\n");
    assert(offline->auto_socket_state && !offline->etcp_sockets && !stcp_server_list_count(offline));
    fail_udp = fail_tcp = 0;
    rescan(&fixture, offline); assert(owned_socket(offline, 0) && owned_socket(offline, 1));
    auto_socket_destroy(offline);
    DEBUG_INFO(DEBUG_CATEGORY_SOCKET, "PASS core starts without any usable automatic sockets and recovers on network change");

    fail_scan = 1;
    assert(auto_socket_init(instance) == -1 && !instance->auto_socket_state && instance->etcp_sockets == fixed);
    fail_scan = 0;
    DEBUG_INFO(DEBUG_CATEGORY_SOCKET, "PASS interface scan failure remains fatal and preserves unrelated sockets");

    clobber_close = 1;
    for (int tcp = 0; tcp < 2; tcp++) {
        fail_bind_type = tcp ? SOCK_STREAM : SOCK_DGRAM;
        bind_error = EADDRNOTAVAIL; bind_remaining = -1; bind_failures = 0;
        assert(auto_socket_init(instance) == 0 && bind_failures == 1);
        assert(!owned_socket(instance, tcp) && owned_socket(instance, !tcp));
        fail_bind_type = 0; rescan(&fixture, instance);
        assert(owned_socket(instance, 0) && owned_socket(instance, 1));
        auto_socket_destroy(instance);

        fail_bind_type = tcp ? SOCK_STREAM : SOCK_DGRAM;
        bind_error = EADDRINUSE; bind_remaining = 1; bind_failures = 0;
        assert(auto_socket_init(instance) == 0 && bind_failures == 1);
        assert(owned_socket(instance, 0) && owned_socket(instance, 1));
        auto_socket_destroy(instance); fail_bind_type = 0;
    }
    DEBUG_INFO(DEBUG_CATEGORY_SOCKET, "PASS UDP/TCP bind errors survive cleanup; unavailable address skips, busy port retries");

    fake_ipv6 = 1; fail_bind_family = AF_INET6; fail_bind_type = SOCK_DGRAM;
    bind_error = EADDRNOTAVAIL; bind_remaining = -1; bind_failures = 0;
    assert(auto_socket_init(instance) == 0 && bind_failures == 1);
    udp_generation = owned_socket(instance, 0)->generation; tcp_generation = owned_socket(instance, 1)->generation;
    uint64_t tcp6_generation = test_etcp_bound_socket(instance, "as_lo_v6_tcp")->generation;
    for (struct ETCP_SOCKET* es = instance->etcp_sockets; es; es = es->next) assert(strcmp(es->name, "as_lo_v6_udp"));
    fail_bind_type = 0; rescan(&fixture, instance);
    assert(test_etcp_bound_socket(instance, "as_lo_v6_udp"));
    assert(owned_socket(instance, 0)->generation == udp_generation && owned_socket(instance, 1)->generation == tcp_generation);
    assert(test_etcp_bound_socket(instance, "as_lo_v6_tcp")->generation == tcp6_generation);
    auto_socket_destroy(instance); fake_ipv6 = fail_bind_family = clobber_close = 0;
    DEBUG_INFO(DEBUG_CATEGORY_SOCKET, "PASS IPv6 UDP bind failure preserves IPv4 UDP/TCP and IPv6 TCP; rescan adds only missing socket");

    fake_network = 0; instance->config->global.auto_sockets = CFG_AUTO_SOCKETS_ANDROID;
    assert(auto_socket_init(instance) == 0);
    struct ETCP_SOCKET* android = test_etcp_bound_socket(instance, "udp");
    uint64_t original = android->generation;
    struct CFG_CLIENT* client = u_calloc(1, sizeof(*client)); assert(client);
    struct CFG_CLIENT_LINK* link = u_calloc(1, sizeof(*link)); assert(link);
    strcpy(client->name, "reference-test"); client->links = link; link->local_srv = instance->config->servers;
    instance->config->clients = client;
    const char* same = "[server:udp]\naddr=127.0.0.9:0\ntype=public\n";
    struct utun_config* updated = parse_config_from_buf(same, strlen(same), "auto-reload-test"); assert(updated);
    auto_socket_reload_config(instance, updated);
    assert(test_etcp_bound_socket(instance, "udp")->generation == original);
    assert(link->local_srv == instance->config->servers && !strcmp(link->server_name, "udp"));
    const char* changed = "[server:udp]\naddr=127.0.0.9:0\ntype=public\nmtu=1150\n";
    updated = parse_config_from_buf(changed, strlen(changed), "auto-reload-test"); assert(updated);
    auto_socket_reload_config(instance, updated);
    assert(test_etcp_bound_socket(instance, "udp")->generation != original && test_etcp_bound_socket(instance, "udp")->mtu == 1150);
    assert(link->local_srv == instance->config->servers);
    auto_socket_reload_config(instance, instance->config);
    auto_socket_destroy(instance);
    DEBUG_INFO(DEBUG_CATEGORY_SOCKET, "PASS unchanged ephemeral bind, changed options and config client reference rebinding");

    fail_bind_type = SOCK_DGRAM; bind_error = EADDRNOTAVAIL; bind_remaining = -1;
    struct UTUN_INSTANCE* android_offline = nat_fixture_node(&fixture, "127.0.0.11", NULL,
        "[global]\nauto_sockets=android\n");
    assert(android_offline->auto_socket_state && !android_offline->etcp_sockets);
    const char* partial = "[server:udp]\naddr=127.0.0.11:0\n"
        "[server:tcp]\naddr=127.0.0.11:0\ntransport=tcp\n";
    updated = parse_config_from_buf(partial, strlen(partial), "android-partial"); assert(updated);
    auto_socket_reload_config(android_offline, updated);
    struct ETCP_SOCKET* retained_tcp = test_etcp_bound_socket(android_offline, "tcp");
    tcp_generation = retained_tcp->generation;
    assert(android_offline->etcp_sockets == retained_tcp && !retained_tcp->next);
    fail_bind_type = 0;
    updated = parse_config_from_buf(partial, strlen(partial), "android-recovered"); assert(updated);
    auto_socket_reload_config(android_offline, updated);
    assert(test_etcp_bound_socket(android_offline, "udp") && test_etcp_bound_socket(android_offline, "tcp")->generation == tcp_generation);
    nat_fixture_cleanup(&fixture);
    DEBUG_INFO(DEBUG_CATEGORY_SOCKET, "PASS Android offline startup, partial reload and recovery preserve working TCP; no resource leaks");
    return 0;
}
