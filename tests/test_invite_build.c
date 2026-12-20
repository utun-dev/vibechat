/* Реальные core/SQLite/локальная регистрация invite;проверяем отказы каждого SQL-этапа чтения. */
#define _GNU_SOURCE
#include "../src/chat/invite_build.c"
#include "../src/local_transport/platform.h"
#include "../src/local_transport/protocol.h"
#include "../src/transport_layer/etcp.h"
#include "../src/transport_layer/etcp_connections.h"
#include <assert.h>

enum fault { NONE, PREPARE, BIND, STEP, FINALIZE };
static enum fault fault;
static const char* target;
static unsigned skip_steps, calls;
static int last_result;
static uint64_t expected_channel;
static struct UTUN_INSTANCE* active;
static int matches(sqlite3_stmt* st) { return st && target && !strncmp(sqlite3_sql(st), target, strlen(target)); }
extern int __real_sqlite3_prepare_v2(sqlite3*, const char*, int, sqlite3_stmt**, const char**);
int __wrap_sqlite3_prepare_v2(sqlite3* db, const char* sql, int bytes, sqlite3_stmt** st, const char** tail) {
    if (fault == PREPARE && target && !strncmp(sql, target, strlen(target))) { fault = NONE; *st = NULL; return SQLITE_IOERR; }
    return __real_sqlite3_prepare_v2(db, sql, bytes, st, tail);
}
extern int __real_sqlite3_bind_blob(sqlite3_stmt*, int, const void*, int, sqlite3_destructor_type);
int __wrap_sqlite3_bind_blob(sqlite3_stmt* st, int index, const void* value, int size, sqlite3_destructor_type destroy) {
    if (fault == BIND && matches(st)) { fault = NONE; return SQLITE_IOERR; }
    return __real_sqlite3_bind_blob(st, index, value, size, destroy);
}
extern int __real_sqlite3_step(sqlite3_stmt*);
int __wrap_sqlite3_step(sqlite3_stmt* st) {
    if (fault == STEP && matches(st)) {
        if (skip_steps) skip_steps--; else { fault = NONE; return SQLITE_IOERR; }
    }
    return __real_sqlite3_step(st);
}
extern int __real_sqlite3_finalize(sqlite3_stmt*);
int __wrap_sqlite3_finalize(sqlite3_stmt* st) {
    int fail = fault == FINALIZE && matches(st); if (fail) fault = NONE;
    int rc = __real_sqlite3_finalize(st); return fail ? SQLITE_IOERR : rc;
}
static void ready(void* arg, int result, const char* link) {
    (void)arg; calls++; last_result = result;
    if (result == CHAT_JOIN_OK) {
        struct InviteData decoded; char error[128];
        assert(link && !invite_link_decode(link, strlen(link), &decoded, error, sizeof(error)));
        assert(chat_join_key_group(active, decoded.join_key) == expected_channel && !memcmp(decoded.pubkey, active->my_keys.public_key, 32));
        assert(!memcmp(decoded.inviter_pubkey, active->my_ed25519_pubkey, 32));
        assert(chat_join_key_matches(active, expected_channel, decoded.join_key, active->my_ed25519_pubkey));
    } else assert(!link);
}
static int read_query(unsigned query, struct UTUN_INSTANCE* inst, uint64_t channel) {
    uint8_t ids[4][32] = {{77},{88},{99},{111}}, before[4][32]; memcpy(before, ids, sizeof(ids));
    struct InviteAddr addresses[INVITE_ADDR_MAX]; struct InviteReality reality;
    int rc;
    if (!query) {
        rc = chat_invite_candidate_nodes(inst, channel, ids, 4);
        if (rc < 0) assert(!memcmp(ids, before, sizeof(ids)));
    } else if (query == 1) rc = node_has_both_public(CC(inst)->db, inst->my_ed25519_pubkey);
    else rc = collect_node_addrs_from_db(CC(inst)->db, inst->my_ed25519_pubkey, addresses, INVITE_ADDR_MAX, 0, &reality, NULL);
    return rc;
}
static void check_missing_endpoints(struct UASYNC* ua, int hidden) {
    active = utun_instance_create_from_str(ua, hidden ?
        "[global]\nauto_sockets=no\nhide_my_sockets=yes\n[server: udp]\naddr=127.0.0.1:0\ntype=public\n"
        "[ntp]\nenabled=no\n[chatserver]\ngroup_autoconnect=0\nstorage_autoload=0\n" :
        "[global]\nauto_sockets=no\n[ntp]\nenabled=no\n[chatserver]\ngroup_autoconnect=0\nstorage_autoload=0\n");
    assert(active && !utun_core_start(active) && !chat_service_start(active));
    expected_channel = chat_core_create_channel_auto(active, "Missing invite endpoints"); assert(expected_channel);
    assert(read_query(2, active, expected_channel) == 0);
    const unsigned before = calls;
    struct chat_invite_build* pending = chat_invite_build_link(active, expected_channel, NULL, ready, NULL);
    assert(calls == before);
    if (hidden) {
        assert(pending);
        for (unsigned i = 0; i < 100 && calls == before; i++) uasync_poll(ua, 1);
        assert(calls == before + 1 && last_result == CHAT_INVITE_LOCAL_SOCKETS_HIDDEN);
    } else assert(!pending);
    utun_instance_destroy(active); active = NULL; uasync_poll(ua, 0);
}
/* Подменяем только discovery и доставку PING, оставляя настоящие подбор сокета, BGP и lifetime запроса. */
static struct local_interface network;
static const uint8_t recipient[32] = {45};
static int probing, probe_calls, completions, winner;
static struct { etcp_ping_callback_t callback; void* arg; } probes[2];

size_t __real_local_transport_peers(struct local_transport*, struct local_peer*, size_t);
size_t __wrap_local_transport_peers(struct local_transport* t, struct local_peer* out, size_t capacity) {
    if (!probing) return __real_local_transport_peers(t, out, capacity);
    assert(capacity >= 2);
    out[0] = (struct local_peer){.address.ed={1}, .name="A"};
    out[1] = (struct local_peer){.address.ed={45}, .name="B"};
    return 2;
}

static int snapshots;
static void lan_snapshot(struct UTUN_INSTANCE* inst, int event, const uint8_t* data, int len) {
    if (event != CHAT_EVT_LOCAL_DEVICES) return;
    int count = ++snapshots;
    assert(inst == active && count <= 2 && len == 10 + count * (CHAT_LOCAL_ADDRESS_SIZE + 2));
    assert(local_get64(data) == (uint64_t)(100 + count) && data[8] == 0 && data[9] == count);
    assert(data[10] == (count == 1 ? 45 : 1));
    assert(!memcmp(data + len - CHAT_LOCAL_ADDRESS_SIZE - 2, recipient, 32));
}

size_t __real_local_transport_peer_interfaces(struct local_transport*, const uint8_t*, struct local_interface*, size_t);
size_t __wrap_local_transport_peer_interfaces(struct local_transport* t, const uint8_t* ed, struct local_interface* out, size_t capacity) {
    if (!probing) return __real_local_transport_peer_interfaces(t, ed, out, capacity);
    assert(capacity && !memcmp(recipient, ed, 32));
    *out = network;
    return 1;
}

int __real_etcp_send_ping_to_socket(struct UTUN_INSTANCE*, struct ETCP_SOCKET*, const uint8_t*, const struct sockaddr_storage*,
    int, etcp_ping_callback_t, void*, const uint8_t*, size_t, uint8_t);
int __wrap_etcp_send_ping_to_socket(struct UTUN_INSTANCE* inst, struct ETCP_SOCKET* sock, const uint8_t* x,
    const struct sockaddr_storage* addr, int timeout, etcp_ping_callback_t cb, void* arg, const uint8_t* data, size_t len, uint8_t flags) {
    if (!probing) return __real_etcp_send_ping_to_socket(inst, sock, x, addr, timeout, cb, arg, data, len, flags);
    assert(inst == active && sock->netif_index == 13 && timeout == 1000 && x[0] >= 1 && x[0] <= 2);
    assert(ss_get_port(addr) == 4000 + x[0]);
    assert(ntohl(((struct sockaddr_in*)addr)->sin_addr.s_addr) == 0xc0a80200u + x[0]);
    assert(!probes[x[0]-1].callback);
    probes[x[0]-1].callback = cb; probes[x[0]-1].arg = arg;
    probe_calls++;
    return 0;
}

void __real_etcp_cancel_pings(struct UTUN_INSTANCE*, etcp_ping_callback_t, void*);
void __wrap_etcp_cancel_pings(struct UTUN_INSTANCE* inst, etcp_ping_callback_t cb, void* arg) {
    if (!probing) { __real_etcp_cancel_pings(inst, cb, arg); return; }
    for (int i = 0; i < 2; i++) if (probes[i].callback == cb && probes[i].arg == arg) {
        probes[i].callback = NULL; return;
    }
    assert(0);
}

static void probe_reply(int i, int ok) {
    etcp_ping_callback_t cb = probes[i].callback;
    assert(cb); probes[i].callback = NULL;
    cb(ok, 7, probes[i].arg, 0, NULL, 0);
}

static void probe_done(void* arg, const uint8_t ed[32], const struct InviteAddr* addr, uint32_t index) {
    assert(arg == active);
    completions++; winner = ed ? ed[0] : 0;
    if (ed) assert(index == 13 && addr && addr->port == 4000 + winner && addr->socketId == winner);
    else assert(!index && !addr);
}

static void check_lan(void) {
    uint64_t other = chat_core_create_channel_auto(active, "Other LAN group"); assert(other);
    struct TOPO_GROUP* group = resolve_chat_group(active, expected_channel);
    struct ETCP_CONN* conn = u_calloc(1, sizeof(*conn)); assert(conn); conn->links_up = 1;
    struct TOPO_NODEPATH path = {.conn=conn};
    struct ll_queue paths = {.head=&path.ll};
    struct TOPO_GROUP_NODE peers[2] = {0};
    struct TOPO_NODE identities[2] = {0};
    struct invite_node members[2] = {0};
    struct TOPO_ADDR4 external = {.addr={8,8,8,8}, .port=80, .protocol=TOPO_PROTO_UDP};
    struct TOPO_ADDR4 wrong = {.addr={192,168,4,1}, .port=81, .protocol=TOPO_PROTO_UDP, .next=&external};
    struct TOPO_ADDR4 endpoints[2];
    for (unsigned i = 0; i < 2; i++) {
        uint8_t id = (uint8_t)(i + 1);
        members[i].ed[0] = id; members[i].priority = i ? 1 : 3;
        endpoints[i] = (struct TOPO_ADDR4){.addr={192,168,2,id}, .port=4000+id, .protocol=TOPO_PROTO_UDP, .socket_id=id, .next=&wrong};
        identities[i].timestamp = 1; identities[i].public_key[0] = id; identities[i].ed25519_public_key[0] = id;
        identities[i].v4_addrs = &endpoints[i];
        peers[i].identity = &identities[i]; peers[i].paths = &paths;
        uint32_t hash;
        assert(!topo_address_short(members[i].ed, &hash));
        topo_address_attach(group, &peers[i], members[i].ed, hash);
    }
    network = (struct local_interface){.index=13, .mask4=htonl(0xfffffe00)};
    struct sockaddr_in* ip = (struct sockaddr_in*)&network.address;
    ip->sin_family = AF_INET; ip->sin_addr.s_addr = htonl(0xc0a80310);
    struct ETCP_SOCKET matched = {.netif_index=13, .local_addr=network.address, .type=CFG_SERVER_TYPE_PRIVATE};
    struct ETCP_SOCKET mismatch = {.netif_index=14, .local_addr=network.address, .next=&matched};
    struct ETCP_SOCKET* original = active->etcp_sockets;
    active->etcp_sockets = &mismatch; probing = 1;
    struct chat_invite_build_req window = {.inst=active, .request_id=101};
    active->invite_gui_request = &window;
    chat_event_set_handler(active, lan_snapshot);
    strcpy(window.ch_id, group->channel_id);
    chat_local_peers_trampoline(active);
    window.request_id++;
    strcpy(window.ch_id, resolve_chat_group(active, other)->channel_id);
    chat_local_peers_trampoline(active);
    assert(snapshots == 2);
    chat_event_set_handler(active, NULL);
    active->invite_gui_request = NULL;
    assert(invite_lan_start(group, recipient, members, 2, probe_done, active) && probe_calls == 2);
    probe_reply(0, 1); assert(!completions);
    probe_reply(1, 1); assert(completions == 1 && winner == 2);
    assert(invite_lan_start(group, recipient, members, 2, probe_done, active));
    network.index = 14; probe_reply(0, 1); probe_reply(1, 1);
    assert(completions == 2 && !winner); network.index = 13;
    assert(invite_lan_start(group, recipient, members, 2, probe_done, active));
    probe_reply(0, 0); probe_reply(1, 0); assert(completions == 3 && !winner);
    struct invite_lan* pending = invite_lan_start(group, recipient, members, 2, probe_done, active);
    assert(pending); invite_lan_cancel(pending);
    assert(!probes[0].callback && !probes[1].callback && completions == 3);
    probing = 0; active->etcp_sockets = original;
    for (int i = 0; i < 2; i++) topo_address_detach(group, &peers[i]);
    u_free(conn);
}

static void check_preferred_address(void) {
    sqlite3* db = CC(active)->db;
    assert(!sqlite3_exec(db, "SAVEPOINT dual_stack;"
        "INSERT INTO node_addresses(node_x,family,address,port,socket_id,addr_type) SELECT x25519_pubkey,4,x'01020304',1,1,1 FROM nodes;"
        "INSERT INTO node_addresses(node_x,family,address,port,socket_id,addr_type)"
        " SELECT x25519_pubkey,6,x'20010000000000000000000000000001',2,2,1 FROM nodes;"
        "INSERT INTO node_addresses(node_x,family,address,port,socket_id,addr_type) SELECT x25519_pubkey,4,x'c0a80201',3,3,0 FROM nodes;",
        NULL, NULL, NULL));
    assert(node_has_both_public(db, active->my_ed25519_pubkey) == 1);
    struct InviteAddr preferred = {.family=4, .socketId=3, .proto=INVITE_PROTO_UDP, .address={192,168,2,1}, .port=3};
    struct InviteAddr out[2];
    assert(collect_node_addrs_from_db(db, active->my_ed25519_pubkey, out, 2, 1, NULL, &preferred) == 2);
    assert(out[0].socketId == 3 && out[0].port == 3 && !memcmp(out[0].address, preferred.address, 4));
    assert(!sqlite3_exec(db, "ROLLBACK TO dual_stack; RELEASE dual_stack", NULL, NULL, NULL));
}

int main(void) {
    debug_config_init(); debug_set_level(DEBUG_LEVEL_WARN); debug_set_category_level(DEBUG_CATEGORY_CHAT_SYNC, DEBUG_LEVEL_DEBUG);
    size_t baseline = u_get_allocated_count(); utun_instance_set_tun_init_enabled(0);
    struct UASYNC* ua = uasync_create(); assert(ua);
    active = utun_instance_create_from_str(ua, "[global]\nmy_node_name=invite test\n[server: udp]\naddr=127.0.0.1:0\n"
        "type=public\n[ntp]\nenabled=no\n[chatserver]\ngroup_autoconnect=0\nstorage_autoload=0\n");
    assert(active && !utun_core_start(active) && !chat_service_start(active));
    expected_channel = chat_core_create_channel_auto(active, "invite test"); assert(expected_channel);
    check_lan(); check_preferred_address();
    const char* queries[] = {"SELECT p.ed25519_pubkey, (SELECT max", "SELECT family FROM node_addresses", "SELECT family,socket_id"};
    unsigned cases = 0;
    for (unsigned q = 0; q < 3; q++) for (enum fault point = PREPARE; point <= FINALIZE; point++) {
        if (!q && point == BIND) continue;
        target = queries[q]; fault = point; skip_steps = !q && point == STEP ? 1 : 0;
        assert(read_query(q, active, expected_channel) < 0 && fault == NONE);
        assert(read_query(q, active, expected_channel) >= 0); cases++;
    }
    target = queries[0]; fault = FINALIZE; uint8_t sentinel[32] = {77}, selected[32]; memcpy(selected, sentinel, sizeof(selected));
    assert(chat_invite_best_node(active, expected_channel, selected) < 0 && fault == NONE && !memcmp(selected, sentinel, 32));
    assert(!chat_invite_best_node(active, expected_channel, selected) && !memcmp(selected, active->my_ed25519_pubkey, 32));
    target = NULL;
    struct chat_invite_build* pending = chat_invite_build_link(active, expected_channel, 0, ready, NULL);
    assert(pending && !calls);
    for (unsigned i = 0; i < 100 && !calls; i++) uasync_poll(ua, 1);
    assert(calls == 1 && last_result == CHAT_JOIN_OK);
    pending = chat_invite_build_link(active, expected_channel, active->my_ed25519_pubkey, ready, NULL); assert(pending);
    chat_invite_build_cancel(pending); assert(calls == 2 && last_result == CHAT_JOIN_CANCELLED);
    assert(!chat_invite_build_link(active, expected_channel, (const uint8_t[32]){42}, ready, NULL));
    memcpy(selected, sentinel, 32); assert(chat_invite_best_node(NULL, expected_channel, selected) < 0 && !memcmp(selected, sentinel, 32));
    assert(chat_invite_best_node(active, 0, selected) < 0 && !memcmp(selected, sentinel, 32));
    utun_instance_destroy(active); active = NULL; uasync_poll(ua, 0);
    check_missing_endpoints(ua, 0);
    check_missing_endpoints(ua, 1);
    uasync_destroy(ua, 0);
    assert(u_get_allocated_count() == baseline);
    DEBUG_INFO(DEBUG_CATEGORY_CHAT_SYNC, "PASS invite:%u SQL fault/retries,atomic outputs,shared address projection,self ACK/cancel,invalid target", cases);
    return 0;
}
