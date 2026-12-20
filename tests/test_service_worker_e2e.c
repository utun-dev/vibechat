/* FILE/RW узлы: direct JOIN, приглашение A!=C, MEMBERS, сообщение и приглашение сервера через UDP. */
#include "utun_instance.h"
#include "chat/chat_channel.h"
#include "chat/chat_event.h"
#include "chat/chat_feedback.h"
#include "chat/chat_admin.h"
#include "chat/chat_admin_sync.h"
#include "chat/chat_leave.h"
#include "chat/chat_log_priv.h"
#include "chat/chat_member.h"
#include "chat/chat_poll.h"
#include "chat/chat_recovery.h"
#include "chat/chat_sync.h"
#include "chat/db_sync.h"
#include "chat/group_policy.h"
#include "chat/invite_build.h"
#include "chat/member_sync.h"
#include "db_storage.h"
#include "group/admin_replay.h"
#include "group/admin_state.h"
#include "group/group_protocol.h"
#include "group/member_log.h"
#include "radio/radio.h"
#include "stream/stream.h"
#include "routing_layer/topo_group.h"
#include "routing_layer/topo_group_connect.h"
#include "routing_layer/topo_node_sqlite.h"
#include "transport_layer/etcp.h"
#include "transport_layer/etcp_api.h"
#include "../lib/debug_config.h"
#include "../lib/json_flat.h"
#include "../lib/mem.h"
#include "../lib/u_async.h"
#include "test_net.h"
#include "test_utils.h"
#include <assert.h>
#include <openssl/evp.h>
#include <pthread.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#ifdef __linux__
static pthread_t loop;
static struct UASYNC* ua;
static uint64_t channel;
static char channel_text[65];
static char leave_channel[65];
static char replay_channel[65];
static unsigned sql_calls;
static int stream_listed, stream_empty, server_hidden, proof_join_rejected, journal_rejoined;
static int leave_joined, leave_rejoined, leave_queued, leave_confirmed, drop_leave_ack, leave_ack_dropped;
static int editor_delegate_joined, editor_target_rejoined, time_proof_join_rejected;
static int own_review_active, own_review_received, own_review_idle, own_review_blocked;
static char own_review_json[4096];
static int replay_joined, replay_rejoined;
static int policy_done;
static char policy_reply[512];
static int drop_admin_session, admin_session_dropped;
static db_async_done_fn admin_original_done;
struct node {
    struct UTUN_INSTANCE* inst;
    char directory[600], config[2400], crossed_channel[65];
    int core, chat, joined, join_code, received, crossed;
};
enum { NODE_COUNT = 4 };
static struct node nodes[NODE_COUNT];
static int reject_join_accept;
int __real_etcp_send(struct ETCP_CONN*, struct ll_entry*);
int __wrap_etcp_send(struct ETCP_CONN* conn, struct ll_entry* entry) {
    if (drop_leave_ack && entry && entry->dgram && entry->len == CHAT_SYNC_GROUP_SIZE + ADMIN_LOG_SIGNATURE_SIZE &&
        entry->dgram[0] == ETCP_ID_CHAT_SYNC && entry->dgram[CHAT_SYNC_TYPE_OFF] == CS_MSG_SELF_LEAVE_ACK) {
        drop_leave_ack = 0;
        leave_ack_dropped = 1;
        DEBUG_INFO(DEBUG_CATEGORY_GROUP, "self-leave E2E lost first ACK group=%s",
            sc_public_key_hex(entry->dgram + CHAT_SYNC_SCOPE_OFF, (char[65]){0}));
        queue_dgram_free(entry); queue_entry_free(entry);
        return 0;
    }
    return __real_etcp_send(conn, entry);
}
void __real_db_async_run(struct db_async*, const struct db_async_task*);
static void admin_done_after_session_loss(void* data, const struct db_async_result* result) {
    struct UTUN_INSTANCE* inst = nodes[3].inst;
    uint64_t group = topo_groups_channel_slot(inst->topo_groups, channel_text);
    for (unsigned i = 0; i < NODE_COUNT - 1; i++) chat_admin_sync_peer_down(inst, group, nodes[i].inst->my_ed25519_pubkey);
    DEBUG_INFO(DEBUG_CATEGORY_GROUP, "E2E admin sync session lost before publication group=%s status=%d", channel_text, result->status);
    admin_session_dropped = 1;
    admin_original_done(data, result);
}

void __wrap_db_async_run(struct db_async* worker, const struct db_async_task* task) {
    if (reject_join_accept && worker == nodes[1].inst->db_worker && !strcmp(task->name, "JOIN-accept")) {
        reject_join_accept = 0;
        struct db_async_result result = {.status=DB_ASYNC_FULL,.message="test: JOIN accept database queue full"};
        task->done(task->data, &result);
        task->cleanup(task->data);
        return;
    }
    if (drop_admin_session && worker == nodes[3].inst->db_worker && task->mode == DB_ASYNC_WRITE && !strcmp(task->name, "admin-sync")) {
        drop_admin_session = 0;
        struct db_async_task wrapped = *task;
        admin_original_done = wrapped.done;
        wrapped.done = admin_done_after_session_loss;
        __real_db_async_run(worker, &wrapped);
        return;
    }
    __real_db_async_run(worker, task);
}
int __real_sqlite3_prepare_v2(sqlite3*, const char*, int, sqlite3_stmt**, const char**);
int __wrap_sqlite3_prepare_v2(sqlite3* db, const char* sql, int bytes, sqlite3_stmt** st, const char** tail) {
    if (pthread_equal(loop, pthread_self())) DEBUG_ERROR(DEBUG_CATEGORY_CHAT_SYNC, "worker E2E forbidden loop SQL db=%p: %.500s", (void*)db, sql);
    assert(!pthread_equal(loop, pthread_self())); __atomic_add_fetch(&sql_calls, 1, __ATOMIC_RELAXED);
    return __real_sqlite3_prepare_v2(db, sql, bytes, st, tail);
}
int __real_sqlite3_exec(sqlite3*, const char*, int (*)(void*,int,char**,char**), void*, char**);
int __wrap_sqlite3_exec(sqlite3* db, const char* sql, int (*cb)(void*,int,char**,char**), void* arg, char** error) {
    assert(!pthread_equal(loop, pthread_self())); return __real_sqlite3_exec(db, sql, cb, arg, error);
}
int __real_sqlite3_get_table(sqlite3*, const char*, char***, int*, int*, char**);
int __wrap_sqlite3_get_table(sqlite3* db, const char* sql, char*** rows, int* count, int* columns, char** error) {
    assert(!pthread_equal(loop, pthread_self())); return __real_sqlite3_get_table(db, sql, rows, count, columns, error);
}
static void wait_flag(int* flag, const char* stage) {
    uint64_t until = get_time_us() + 30000000;
    while (!*flag && get_time_us() < until) uasync_poll(ua, 1);
    if (!*flag) DEBUG_ERROR(DEBUG_CATEGORY_CHAT_SYNC, "worker E2E timeout stage=%s", stage);
    assert(*flag);
}
static void core_ready(void* data, struct UTUN_INSTANCE* inst, const struct db_async_result* result) {
    struct node* node = data; assert(pthread_equal(loop, pthread_self()) && node->inst == inst && !result->status);
    assert(inst->database_ready && !inst->topo_sqlite_db && db_async_can_write(inst->db_worker)); node->core = 1;
}
static void chat_ready(void* data, const struct db_async_result* result) {
    struct node* node = data; assert(!result->status && node->inst->chat_started && !node->inst->topo_sqlite_db); node->chat = 1;
}
static void event(struct UTUN_INSTANCE* inst, int type, const uint8_t* data, int bytes) {
    struct node* node = NULL;
    for (unsigned i = 0; i < NODE_COUNT; i++) if (nodes[i].inst == inst) node = &nodes[i];
    assert(node);
    if (type == CHAT_EVT_OWN_REVIEW && node == &nodes[2] && own_review_active) {
        assert(data && bytes > 0 && (size_t)bytes < sizeof(own_review_json));
        memcpy(own_review_json, data, (size_t)bytes); own_review_json[bytes] = '\0';
        char state[16];
        assert(json_flat_get(own_review_json, "state", state, sizeof(state)) >= 0);
        if (!strcmp(state, "review")) own_review_received = 1;
        if (!strcmp(state, "idle")) own_review_idle = 1;
        if (!strcmp(state, "blocked")) own_review_blocked = 1;
        assert(strcmp(state, "error"));
    } else if (type == CHAT_EVT_CONNECT_RESULT) {
        uint64_t request; assert(bytes == CHAT_CONNECT_RESULT_SIZE);
        struct TOPO_GROUP* joined_group = topo_groups_find_wire(inst->topo_groups, data + CHAT_CONNECT_RESULT_GROUP_OFF);
        const char* joined_channel = joined_group ? joined_group->channel_id : "";
        memcpy(&node->join_code, data + CHAT_CONNECT_RESULT_CODE_OFF, 4); memcpy(&request, data + CHAT_CONNECT_RESULT_REQUEST_OFF, 8);
        DEBUG_INFO(DEBUG_CATEGORY_CHAT_SYNC, "worker E2E JOIN result node=%016llx request=%llu channel=%s code=%d",
            (unsigned long long)inst->node_id, (unsigned long long)request, joined_channel, node->join_code);
        if (!request) return; /* Входящий committed member отдельно уведомляет инвайтера без локального request. */
        if (request == 300) {
            assert(node == &nodes[0] && !strcmp(joined_channel, channel_text) && node->join_code == CHAT_CONNECT_LOCAL_SOCKETS_HIDDEN);
            assert(!server_hidden++);
        } else if (request == 501) {
            assert(node == &nodes[1] && node->join_code == CHAT_CONNECT_AUTH && !proof_join_rejected++);
        } else if (request == 502) {
            assert(node == &nodes[1] && !node->join_code && !strcmp(joined_channel, channel_text) && !journal_rejoined++);
        } else if (request == 503 || request == 506) {
            assert(node == &nodes[3] && !node->join_code && !strcmp(joined_channel, leave_channel));
            if (request == 503) assert(!leave_joined++);
            else assert(!leave_rejoined++);
        } else if (request == 507 || request == 508) {
            assert(!node->join_code && !strcmp(joined_channel, leave_channel));
            if (request == 507) { assert(node == &nodes[2] && !editor_delegate_joined++); }
            else { assert(node == &nodes[3] && !editor_target_rejoined++); }
        } else if (request == 509) {
            assert(node == &nodes[3] && node->join_code == CHAT_CONNECT_AUTH && !time_proof_join_rejected++);
        } else if (request == 504 || request == 505) {
            assert(node == &nodes[3] && !node->join_code && !strcmp(joined_channel, replay_channel));
            if (request == 504) assert(!replay_joined++);
            else assert(!replay_rejoined++);
        } else if (request == 200 + (uint64_t)(node - nodes)) {
            assert(!node->join_code && !strcmp(joined_channel, node->crossed_channel) && !node->crossed++);
        } else assert(!strcmp(joined_channel, channel_text) && request == 100 + (uint64_t)(node - nodes) && !node->joined++);
    } else if (type == CHAT_EVT_GROUP_LEAVE) {
        assert(node == &nodes[3] && bytes == 33 && !strcmp(sc_public_key_hex(data, (char[65]){0}), leave_channel));
        if (data[32] == CHAT_LEAVE_PENDING) leave_queued++;
        else { assert(data[32] == CHAT_LEAVE_CONFIRMED); leave_confirmed++; }
    } else if (type == CHAT_EVT_GROUP_POLICY_RESULT) {
        assert(node == &nodes[0] && bytes > 40 && (size_t)(bytes - 40) < sizeof(policy_reply));
        assert(!strcmp(sc_public_key_hex(data + 8, (char[65]){0}), channel_text));
        memcpy(policy_reply, data + 40, (size_t)(bytes - 40)); policy_reply[bytes - 40] = 0;
        assert(!policy_done++);
    } else if (type == CHAT_EVT_STREAM_SOURCES && node == &nodes[3]) {
        assert(bytes >= 35 && !strcmp(sc_public_key_hex(data, (char[65]){0}), channel_text) && data[32] == 1);
        if (bytes == 35) { assert(!memcmp(data + 33, "[]", 2)); stream_empty = 1; }
        else {
            char prefix[80]; int len = snprintf(prefix, sizeof(prefix), "[{\"id\":\"%s\"",
                sc_public_key_hex(nodes[0].inst->my_ed25519_pubkey, (char[65]){0}));
            assert(bytes - 33 >= len && !memcmp(data + 33, prefix, len)); stream_listed = 1;
        }
    } else if (type == CHAT_EVT_MSG_RECEIVED && bytes > 9 && data[0] == strlen(channel_text) &&
        !memcmp(data + 1, channel_text, data[0])) node->received++;
}
static void hex_key(char out[65], const uint8_t key[32]) {
    static const char digits[] = "0123456789abcdef";
    for (unsigned i = 0; i < 32; i++) { out[i * 2] = digits[key[i] >> 4]; out[i * 2 + 1] = digits[key[i] & 15]; }
    out[64] = 0;
}
static void start_node(struct node* node) {
    struct utun_config* parsed = parse_config_from_buf(node->config, strlen(node->config), "service worker E2E"); assert(parsed);
    node->inst = utun_instance_create_from_config_async(ua, parsed, core_ready, node); assert(node->inst);
    chat_event_set_handler(node->inst, event);
}
static void create_node(unsigned index, const char* root) {
    struct node* node = &nodes[index]; uint8_t device_x[32], device_seed[32]; assert(sc_identity_generate_config(device_x, device_seed) == SC_OK);
    char x[65], secret[65]; hex_key(x, device_x); hex_key(secret, device_seed);
    snprintf(node->directory, sizeof(node->directory), "%s/%u", root, index); assert(!mkdir(node->directory, 0700));
    snprintf(node->config, sizeof(node->config), "[global]\ndb_path=%s\nmy_node_name=Worker %u\nmy_public_key=%s\nmy_private_key=%s\n"
        "auto_sockets=no\n[allowed_keys]\nallow_all=yes\n[ntp]\nenabled=no\n"
        "[server:udp]\naddr=127.0.0.1:0\ntype=public\n[chatserver]\nmember_files_enabled=0\nstorage_autoload=0\n%s",
        node->directory, index, x, secret, index == 3 ?
        "group_autoconnect=0\nadd_key=5757575757575757575757575757575757575757575757575757575757575757\n" : "");
    start_node(node);
}
struct channel_reply { int done; struct chat_channel_result result; };
static void channel_created(void* data, const struct chat_channel_result* result) {
    struct channel_reply* reply = data; assert(!reply->done++); reply->result = *result;
}
struct link_reply { int done, result; char link[2048]; };
static void link_ready(void* data, int result, const char* link) {
    struct link_reply* reply = data; assert(!reply->done++); reply->result = result;
    if (link) { assert(strlen(link) < sizeof(reply->link)); strcpy(reply->link, link); }
}
static int pair_ready(unsigned left, unsigned right) {
    struct TOPO_GROUP* a = topo_groups_find(nodes[left].inst->topo_groups, channel);
    struct TOPO_GROUP* b = topo_groups_find(nodes[right].inst->topo_groups, channel);
    return a && b && topo_group_peer_ready(a, nodes[right].inst->node_id) && topo_group_peer_ready(b, nodes[left].inst->node_id);
}

struct journal_check {
    uint8_t group[32];
    struct admin_log_head head;
    uint8_t guest[32];
    struct admin_log_frame proof[2];
    int done;
};

static int read_journal_head(sqlite3* db, void* data) {
    struct journal_check* check = data;
    return admin_log_head(db, check->group, &check->head);
}

static void append_journal_record(sqlite3* db, struct journal_check* check, uint16_t action, const uint8_t* subject, const char* json) {
    sqlite3_stmt* statement = NULL;
    int rc = sqlite3_prepare_v2(db, "SELECT ed25519_privkey FROM channels WHERE ed25519_pubkey=?", -1, &statement, NULL);
    assert(rc == SQLITE_OK && sqlite3_bind_blob(statement, 1, check->group, 32, SQLITE_STATIC) == SQLITE_OK);
    assert(sqlite3_step(statement) == SQLITE_ROW && sqlite3_column_bytes(statement, 0) == 32);
    assert(read_journal_head(db, check) == SQLITE_OK && check->head.seq);
    struct admin_log_record record = {.seq=check->head.seq + 1, .prev_seq=check->head.seq,
        .timestamp=check->head.seq + 1, .action=action, .body=(const uint8_t*)json, .body_size=strlen(json)};
    memcpy(record.group, check->group, 32);
    memcpy(record.signer, check->group, 32);
    memcpy(record.prev_signature, check->head.signature, 64);
    if (subject) memcpy(record.subject, subject, 32);
    size_t size = ADMIN_LOG_HEADER_SIZE + record.body_size + ADMIN_LOG_SIGNATURE_SIZE;
    uint8_t* wire = u_malloc(size);
    assert(wire);
    assert(admin_log_sign(&record, sqlite3_column_blob(statement, 0), wire, &size) == SQLITE_OK);
    assert(sqlite3_finalize(statement) == SQLITE_OK);
    const struct admin_log_frame frame = {wire, size};
    int updated = 0;
    assert(admin_state_update(db, check->group, check->head.seq, &frame, 1, &updated) == SQLITE_OK && updated);
    assert(read_journal_head(db, check) == SQLITE_OK && check->head.seq == record.seq);
    u_free(wire);
}

static int append_large_journal_record(sqlite3* db, void* data) {
    char json[32768] = "{\"padding\":\"";
    size_t prefix = strlen(json);
    memset(json + prefix, 'x', sizeof(json) - prefix - 3);
    memcpy(json + sizeof(json) - 3, "\"}", 3);
    append_journal_record(db, data, ADMIN_LOG_GROUP_INFO, NULL, json);
    return SQLITE_OK;
}

static int prove_journal_guest_fork(sqlite3* db, void* data) {
    struct journal_check* check = data;
    sqlite3_stmt* statement = NULL;
    assert(sqlite3_prepare_v2(db, "SELECT json_object('kind',?1,'first',hex(?2),'second',hex(?3))", -1, &statement, NULL) == SQLITE_OK);
    assert(sqlite3_bind_int(statement, 1, ADMIN_LOG_PROOF_FORK) == SQLITE_OK);
    for (unsigned i = 0; i < 2; i++) assert(sqlite3_bind_blob(statement, 2 + (int)i, check->proof[i].data,
        (int)check->proof[i].size, SQLITE_STATIC) == SQLITE_OK);
    assert(sqlite3_step(statement) == SQLITE_ROW);
    append_journal_record(db, check, ADMIN_LOG_PROOF, check->guest, (const char*)sqlite3_column_text(statement, 0));
    assert(sqlite3_finalize(statement) == SQLITE_OK);
    return SQLITE_OK;
}

static void journal_checked(void* data, const struct db_async_result* result) {
    struct journal_check* check = data;
    assert(!result->status && !check->done++);
}

static void wait_journal_head(unsigned node, struct journal_check* check, uint64_t seq) {
    uint64_t until = get_time_us() + 10000000;
    do {
        check->done = 0;
        db_async_submit(nodes[node].inst->db_worker, "E2E journal head", DB_ASYNC_READ, read_journal_head, check, journal_checked);
        wait_flag(&check->done, "admin journal read");
        if (check->head.seq == seq) return;
        uasync_poll(ua, 20);
    } while (get_time_us() < until);
    DEBUG_ERROR(DEBUG_CATEGORY_GROUP, "worker E2E journal timeout node=%u wanted=%llu actual=%llu", node,
        (unsigned long long)seq, (unsigned long long)check->head.seq);
    assert(check->head.seq == seq);
}

static void check_admin_sync(void) {
    struct journal_check source = {0}, peer = {0};
    assert(!sc_hex_to_binary(channel_text, source.group, 32));
    memcpy(peer.group, source.group, 32);
    wait_journal_head(1, &peer, 2);
    db_async_submit(nodes[0].inst->db_worker, "E2E journal append", DB_ASYNC_WRITE, append_large_journal_record, &source, journal_checked);
    wait_flag(&source.done, "admin journal append");
    assert(source.head.seq == 3);
    chat_admin_sync_changed(nodes[0].inst, channel);
    wait_journal_head(1, &peer, 3);
    assert(!memcmp(source.head.signature, peer.head.signature, 64));

    struct UTUN_INSTANCE* inviter = nodes[0].inst;
    struct link_reply invitation = {0};
    assert(chat_invite_build_link(inviter, channel, inviter->my_ed25519_pubkey, link_ready, &invitation));
    wait_flag(&invitation.done, "repeat JOIN link");
    assert(!invitation.result && invitation.link[0]);
    assert(!chat_sync_join_link(nodes[1].inst, 502, invitation.link, strlen(invitation.link)));
    wait_flag(&journal_rejoined, "repeat JOIN after confirmed journal");
    wait_journal_head(0, &source, 4);
    wait_journal_head(1, &peer, 4);
    assert(!memcmp(source.head.signature, peer.head.signature, 64));
    uint64_t until = get_time_us() + 10000000;
    while (!pair_ready(0, 1) && get_time_us() < until) uasync_poll(ua, 1);
    assert(pair_ready(0, 1));
}

static void check_admin_sync_excluded(void) {
    struct journal_check source = {0}, peer = {0};
    assert(!sc_hex_to_binary(channel_text, source.group, 32));
    memcpy(peer.group, source.group, 32);
    struct UTUN_INSTANCE* guest = nodes[1].inst;
    memcpy(source.guest, guest->my_ed25519_pubkey, 32);
    uint8_t blocks[2][MEMBER_LOG_WIRE_MIN];
    for (unsigned i = 0; i < 2; i++) {
        uint8_t body = (uint8_t)(i + 1), hash[32];
        struct member_log_record record = {.seq=1, .time_us=1, .body=&body, .body_size=1};
        memcpy(record.group_ed, source.group, 32);
        memcpy(record.member, source.guest, 32);
        size_t size = sizeof(blocks[i]);
        assert(!member_log_encode(&record, blocks[i], &size));
        assert(EVP_Digest(blocks[i], size - 64, hash, NULL, EVP_sha256(), NULL) == 1);
        assert(sc_ed25519_sign(guest->my_ed25519_privkey, hash, sizeof(hash), blocks[i] + size - 64) == SC_OK);
        source.proof[i] = (struct admin_log_frame){blocks[i], size};
    }

    db_async_submit(nodes[0].inst->db_worker, "E2E current journal", DB_ASYNC_READ, read_journal_head, &source, journal_checked);
    wait_flag(&source.done, "current journal before proof");
    uint64_t previous = source.head.seq;
    wait_journal_head(1, &peer, previous);
    source.done = 0;
    db_async_submit(nodes[0].inst->db_worker, "E2E journal exclude", DB_ASYNC_WRITE, prove_journal_guest_fork, &source, journal_checked);
    wait_flag(&source.done, "admin journal exclude");
    assert(source.head.seq == previous + 1 && pair_ready(0, 1));
    drop_admin_session = 1;
    chat_admin_sync_changed(nodes[0].inst, channel);
    wait_flag(&admin_session_dropped, "proof write completed after session loss");
    assert(!group_policy_member_access(nodes[3].inst, channel_text, guest->node_id, 0));
    wait_journal_head(3, &peer, source.head.seq);
    assert(!memcmp(source.head.signature, peer.head.signature, 64));
    assert(!group_policy_member_access(nodes[3].inst, channel_text, guest->node_id, 0));
    assert(group_policy_member_access(nodes[3].inst, channel_text, nodes[2].inst->node_id, 0));
    struct journal_check excluded = {0};
    memcpy(excluded.group, source.group, 32);
    db_async_submit(guest->db_worker, "E2E excluded journal", DB_ASYNC_READ, read_journal_head, &excluded, journal_checked);
    wait_flag(&excluded.done, "excluded journal verify");
    assert(excluded.head.seq == previous);

    struct UTUN_INSTANCE* inviter = nodes[0].inst;
    struct link_reply invitation = {0};
    assert(chat_invite_build_link(inviter, channel, inviter->my_ed25519_pubkey, link_ready, &invitation));
    wait_flag(&invitation.done, "post-proof invite link");
    assert(!invitation.result && invitation.link[0]);
    assert(!chat_sync_join_link(guest, 501, invitation.link, strlen(invitation.link)));
    wait_flag(&proof_join_rejected, "JOIN refused by verified proof");
}

static void join(unsigned inviter, unsigned provider, unsigned joiner) {
    struct link_reply link = {0};
    assert(chat_invite_build_link(nodes[inviter].inst, channel, nodes[provider].inst->my_ed25519_pubkey, link_ready, &link));
    wait_flag(&link.done, "registered link"); assert(link.result == 0 && link.link[0]);
    assert(!chat_sync_join_link(nodes[joiner].inst, 100 + joiner, link.link, strlen(link.link)));
    memset(link.link, 0, sizeof(link.link)); wait_flag(&nodes[joiner].joined, "JOIN result"); assert(!nodes[joiner].join_code);
    uint64_t until = get_time_us() + 30000000;
    while (!pair_ready(provider, joiner) && get_time_us() < until) uasync_poll(ua, 1);
    if (!pair_ready(provider, joiner)) DEBUG_ERROR(DEBUG_CATEGORY_CHAT_SYNC,
        "worker E2E READY timeout inviter=%u provider=%u joiner=%u", inviter, provider, joiner);
    assert(pair_ready(provider, joiner));
    for (unsigned i = 0; i <= joiner; i++)
        assert(group_policy_member_access(nodes[i].inst, channel_text, nodes[joiner].inst->node_id, 0));
}

/* Встречные JOIN через общий ETCP и два независимых SQL worker. */
static void crossed_join(void) {
    uint64_t groups[2];
    struct link_reply links[2] = {{0}};
    for (unsigned i = 0; i < 2; i++) {
        struct channel_reply created = {0};
        chat_channel_create_auto_submit(nodes[i].inst, "Crossed worker JOIN", "chat", channel_created, &created);
        wait_flag(&created.done, "crossed join group commit"); assert(!created.result.status && created.result.committed);
        groups[i] = topo_groups_channel_slot(nodes[i].inst->topo_groups, created.result.channel); assert(groups[i]);
        strcpy(nodes[1 - i].crossed_channel, created.result.channel);
        assert(chat_invite_build_link(nodes[i].inst, groups[i], nodes[i].inst->my_ed25519_pubkey, link_ready, &links[i]));
    }
    assert(strcmp(nodes[0].crossed_channel, nodes[1].crossed_channel));
    for (unsigned i = 0; i < 2; i++) {
        wait_flag(&links[i].done, "crossed join link"); assert(!links[i].result && links[i].link[0]);
    }
    for (unsigned i = 0; i < 2; i++) {
        assert(!chat_sync_join_link(nodes[i].inst, 200 + i, links[1 - i].link, strlen(links[1 - i].link)));
        memset(links[1 - i].link, 0, sizeof(links[1 - i].link));
    }
    for (unsigned i = 0; i < 2; i++) {
        wait_flag(&nodes[i].crossed, "crossed JOIN result");
        assert(group_policy_member_access(nodes[1 - i].inst, nodes[i].crossed_channel, nodes[i].inst->node_id, 0));
    }
}
/* После реального JOIN подписка должна обновить и список участников, и маршрут голосовых кадров. */
static const uint8_t opus_frame[] = {0xf8, 0xff, 0xfe};
static void radio_frame(struct UTUN_INSTANCE* inst, uint64_t group, const uint8_t ed[32], uint16_t stream, uint16_t seq,
                        uint8_t fin, const uint8_t* opus, int len, void* arg) {
    (void)stream;
    int* received = arg;
    assert(inst == nodes[1].inst && group == channel && !memcmp(ed, nodes[0].inst->my_ed25519_pubkey, 32));
    assert(seq == *received && (fin ? seq == 1 : seq == 0));
    if (!fin) assert(len == sizeof(opus_frame) && !memcmp(opus, opus_frame, sizeof(opus_frame)));
    ++*received;
}
static void check_radio(void) {
    struct UTUN_INSTANCE *sender = nodes[0].inst, *listener = nodes[1].inst;
    int received = 0;
    radio_set_frame_cb(listener, radio_frame, &received);
    for (int on = 1; on >= 0; --on) {
        radio_set_active(listener, channel, on);
        uint64_t deadline = get_time_us() + 5000000;
        while (radio_subscribers(sender, channel) != on && get_time_us() < deadline) uasync_poll(ua, 1);
        struct chat_member_display member = {0}; memcpy(member.ed25519, listener->my_ed25519_pubkey, 32);
        assert(!chat_member_apply_live(sender, channel_text, &member));
        DEBUG_INFO(DEBUG_CATEGORY_RADIO, "worker E2E radio on=%d subscribers=%d member_flags=%u", on, radio_subscribers(sender, channel), member.flags);
        assert(radio_subscribers(sender, channel) == on && !!(member.flags & CHAT_MEMBER_FLAG_RADIO) == on);
        if (on) {
            assert(!radio_talk_begin(sender, channel) && !radio_talk_send(sender, channel, opus_frame, sizeof(opus_frame)));
            assert(!radio_talk_end(sender, channel));
            deadline = get_time_us() + 5000000;
            while (received < 2 && get_time_us() < deadline) uasync_poll(ua, 1);
            assert(received == 2);
        }
    }
    radio_set_frame_cb(listener, NULL, NULL);
}
/* Публикация и её профиль уже существуют до перезапуска получателя. Путь появляется после первого пустого снимка. */
static void check_restored_stream(void) {
    struct node* viewer = &nodes[3]; struct STREAM_HANDLE* publisher = NULL;
    assert(stream_publish_open(nodes[0].inst, channel, NULL, &publisher) == STREAM_OK);
    assert(stream_watch_sources(viewer->inst, channel, 0) == STREAM_OK);
    wait_flag(&stream_listed, "existing stream profile replicated");
    utun_instance_destroy(viewer->inst); viewer->core = viewer->chat = 0;
    start_node(viewer); wait_flag(&viewer->core, "restore viewer database"); assert(!utun_core_start(viewer->inst));
    chat_service_start_async(viewer->inst, chat_ready, viewer); wait_flag(&viewer->chat, "restore stream channel");
    stream_listed = stream_empty = 0; assert(stream_watch_sources(viewer->inst, channel, 0) == STREAM_OK);
    wait_flag(&stream_empty, "restored stream channel before route");
    struct TOPO_PEER_REQUEST* peer = NULL;
    assert(!topo_group_peer_open(topo_groups_find(viewer->inst->topo_groups, channel), nodes[0].inst->node_id, &peer));
    wait_flag(&stream_listed, "existing stream visible after route");
    stream_empty = 0; stream_close(publisher); wait_flag(&stream_empty, "existing stream ended");
    assert(stream_watch_sources(viewer->inst, 0, 0) == STREAM_OK); topo_group_peer_close(peer);
    DEBUG_INFO(DEBUG_CATEGORY_STREAM, "[PASS] restored channel discovered existing publisher on route arrival without selecting it again");
}
struct reply { int done; struct db_async_result result; };
static void changed(void* data, const struct db_async_result* result) {
    struct reply* reply = data; assert(!reply->done++); reply->result = *result;
}
struct endpoint_removal { uint8_t key[32]; int done; };
static int delete_local_endpoints(sqlite3* db, void* data) {
    struct endpoint_removal* removal = data;
    sqlite3_stmt* st = NULL;
    int rc = sqlite3_prepare_v2(db, "DELETE FROM node_addresses WHERE node_x=?", -1, &st, NULL);
    if (!rc) rc = sqlite3_bind_blob(st, 1, removal->key, sizeof(removal->key), SQLITE_STATIC);
    if (!rc) rc = sqlite3_step(st);
    int final = sqlite3_finalize(st);
    return rc == SQLITE_DONE ? final : rc;
}
static void endpoints_deleted(void* data, const struct db_async_result* result) {
    assert(!result->status); ((struct endpoint_removal*)data)->done = 1;
}
struct message_reply { int done; struct chat_message_result result; };
static void message_saved(void* data, const struct chat_message_result* result) {
    struct message_reply* reply = data; assert(!reply->done++); reply->result = *result;
}
struct message_probe { uint8_t id[32], author[32]; int done; };
static int probe_message(sqlite3* db, void* data) {
    struct message_probe* probe = data; char sql[256]; sqlite3_stmt* st = NULL;
    snprintf(sql, sizeof(sql), "SELECT accepted_key,data,length(author_signature) FROM chat_history WHERE group_id=x'%s' AND message_id=?", channel_text);
    int rc = sqlite3_prepare_v2(db, sql, -1, &st, NULL); if (!rc) rc = sqlite3_bind_blob(st, 1, probe->id, 32, SQLITE_STATIC);
    if (!rc) rc = sqlite3_step(st);
    assert(rc == SQLITE_ROW && sqlite3_column_bytes(st, 0) == 32 &&
        !memcmp(sqlite3_column_blob(st, 0), probe->author, 32) && sqlite3_column_int(st, 2) == 64);
    const char* text = (const char*)sqlite3_column_text(st, 1); assert(text && strstr(text, "FILE worker E2E"));
    return sqlite3_finalize(st);
}
static void message_probed(void* data, const struct db_async_result* result) {
    assert(!result->status); ((struct message_probe*)data)->done = 1;
}

static void check_invitation_revocation(void) {
    struct UTUN_INSTANCE* owner = nodes[0].inst;
    struct UTUN_INSTANCE* member = nodes[2].inst;
    for (int admitted = 0; admitted <= 1; admitted++) {
        struct reply role = {0};
        chat_core_save_member_async(owner, channel_text, nodes[1].inst->my_ed25519_pubkey, NULL,
            admitted ? "{\"admin\":\"yes\"}" : "{\"admin\":\"no\"}", changed, &role);
        wait_flag(&role.done, admitted ? "admin restoration" : "admin revocation");
        assert(!role.result.status);
        uint64_t until = get_time_us() + 10000000;
        while (group_policy_can_invite(nodes[1].inst, channel_text, nodes[1].inst->my_ed25519_pubkey) != admitted && get_time_us() < until)
            uasync_poll(ua, 1);
        assert(group_policy_can_invite(owner, channel_text, nodes[1].inst->my_ed25519_pubkey) == admitted);
        assert(group_policy_can_invite(nodes[1].inst, channel_text, nodes[1].inst->my_ed25519_pubkey) == admitted);
        assert(group_policy_member_access(owner, channel_text, member->node_id, 0));
        assert(group_policy_member_access(member, channel_text, member->node_id, 0));
        assert(group_policy_member_verified(member, channel_text, member->my_ed25519_pubkey));
    }
}

static void submit_policy(int verified, int chat_flags, const char* token) {
    struct group_policy_request* request = u_calloc(1, sizeof(*request) + sizeof("[]"));
    assert(request);
    request->inst = nodes[0].inst; request->id = 600 + verified;
    strcpy(request->group, channel_text); request->all_members = verified;
    if (chat_flags >= 0) { request->change_chat_flags = 1; request->chat_flags = (unsigned)chat_flags; }
    strcpy(request->keep, "[]");
    if (token) strcpy(request->token, token);
    policy_done = 0;
    group_policy_gui_command(request);
    wait_flag(&policy_done, "CHAT group policy command");
}

static void policy_token(char token[65]) {
    assert(strstr(policy_reply, "\"ok\":true") && strstr(policy_reply, "\"journal\":true") && strstr(policy_reply, "\"affected\":[]"));
    const char* value = strstr(policy_reply, "\"token\":\"");
    assert(value && strlen(value) >= 73 && value[73] == '"');
    memcpy(token, value + 9, 64); token[64] = 0;
}

static void check_verified_invitation_policy(void) {
    struct UTUN_INSTANCE* verified = nodes[2].inst;
    assert(!group_policy_can_invite(verified, channel_text, verified->my_ed25519_pubkey));
    struct reply verified_saved = {0};
    chat_core_save_member_async(nodes[0].inst, channel_text, verified->my_ed25519_pubkey, NULL,
        "{\"verified\":\"yes\"}", changed, &verified_saved);
    wait_flag(&verified_saved.done, "verified member saved through member editor");
    assert(!verified_saved.result.status);
    for (int allow = 1; allow >= 0; allow--) {
        submit_policy(allow, -1, NULL);
        char token[65]; policy_token(token);
        submit_policy(allow, -1, token);
        policy_token(token);
        assert(strstr(policy_reply, "\"applied\":true"));
        uint64_t until = get_time_us() + 10000000;
        while (group_policy_can_invite(verified, channel_text, verified->my_ed25519_pubkey) != allow && get_time_us() < until)
            uasync_poll(ua, 1);
        assert(group_policy_can_invite(verified, channel_text, verified->my_ed25519_pubkey) == allow);
        assert(!group_policy_can_invite(nodes[3].inst, channel_text, nodes[3].inst->my_ed25519_pubkey));
        assert(group_policy_member_access(verified, channel_text, verified->node_id, 0));
    }
    DEBUG_INFO(DEBUG_CATEGORY_GROUP, "[PASS] CHAT invitation policy applies only to new joins and distinguishes verified members");
}

struct content_rights_probe {
    const uint8_t* member;
    unsigned rights;
    enum chat_post_access access;
    struct reply reply;
};

static int read_content_rights(sqlite3* db, void* data) {
    struct content_rights_probe* probe = data;
    for (unsigned right = ADMIN_CHAT_WRITE; right <= ADMIN_CHAT_DELETE; right <<= 1) {
        uint8_t grant[32];
        int rc = admin_state_chat_grant(db, channel_text, probe->member, right, grant);
        if (!rc) probe->rights |= right;
        else if (rc != SQLITE_AUTH) return rc;
    }
    return chat_admin_post_access_read(db, channel_text, &probe->access);
}

static void content_rights_done(void* data, const struct db_async_result* result) {
    changed(&((struct content_rights_probe*)data)->reply, result);
}

static void assert_content_rights(unsigned peer, unsigned rights) {
    struct UTUN_INSTANCE* inst = nodes[peer].inst;
    struct content_rights_probe probe = {.member=inst->my_ed25519_pubkey};
    db_async_submit(inst->db_worker, "E2E committed CHAT permissions", DB_ASYNC_READ, read_content_rights, &probe, content_rights_done);
    wait_flag(&probe.reply.done, "read replicated CHAT permissions");
    assert(!probe.reply.result.status && probe.rights == rights);
    assert(group_policy_member_access(inst, channel_text, inst->node_id, 0));
    assert(probe.access == ((rights & ADMIN_CHAT_WRITE) ? CHAT_POST_ALLOWED : CHAT_POST_VERIFIED_ONLY));
}

static void check_content_policy(void) {
    struct journal_check source = {0}, peer = {0};
    assert(!sc_hex_to_binary(channel_text, source.group, 32));
    memcpy(peer.group, source.group, 32);
    submit_policy(0, -1, NULL);
    char old_token[65], token[65]; policy_token(old_token);
    assert(strstr(policy_reply, "\"chat_flags\":14"));
    submit_policy(0, ADMIN_POLICY_VERIFIED_WRITE, old_token);
    policy_token(token);
    assert(strcmp(old_token, token) && strstr(policy_reply, "\"applied\":true") && strstr(policy_reply, "\"chat_flags\":2"));
    db_async_submit(nodes[0].inst->db_worker, "E2E current CHAT policy", DB_ASYNC_READ, read_journal_head, &source, journal_checked);
    wait_flag(&source.done, "read signed CHAT policy head");
    wait_journal_head(1, &peer, source.head.seq);
    wait_journal_head(2, &peer, source.head.seq);
    assert_content_rights(1, 0);
    assert_content_rights(2, ADMIN_CHAT_WRITE);

    struct chat_msg_submit input = {.content_type="text", .data=(uint8_t*)"forbidden", .data_len=9};
    strcpy(input.channel_id, channel_text);
    struct message_reply refused = {0};
    chat_core_submit_message_async(nodes[1].inst, &input, message_saved, &refused);
    wait_flag(&refused.done, "unverified message refused");
    assert(refused.result.status && !refused.result.committed && refused.result.sqlite_code == SQLITE_AUTH);

    submit_policy(0, ADMIN_POLICY_EDIT_OWN | ADMIN_POLICY_DELETE_OWN, old_token);
    assert(strstr(policy_reply, "\"error\":\"conflict\""));
    submit_policy(0, ADMIN_POLICY_EDIT_OWN | ADMIN_POLICY_DELETE_OWN, token);
    policy_token(token);
    assert(strstr(policy_reply, "\"applied\":true") && strstr(policy_reply, "\"chat_flags\":12"));
    source.done = 0;
    db_async_submit(nodes[0].inst->db_worker, "E2E renewed CHAT permissions", DB_ASYNC_READ, read_journal_head, &source, journal_checked);
    wait_flag(&source.done, "read renewed CHAT policy head");
    wait_journal_head(1, &peer, source.head.seq);
    assert_content_rights(1, ADMIN_CHAT_WRITE | ADMIN_CHAT_EDIT | ADMIN_CHAT_DELETE);
    DEBUG_INFO(DEBUG_CATEGORY_GROUP, "[PASS] CHAT content policy replicates selective rights, keeps admission and rejects a stale update");
}

struct moderation_probe {
    struct journal_check journal;
    const uint8_t *id, *moderator;
    uint8_t revision[32];
    unsigned grant, revoke;
    int hidden;
    char text[128];
};

static int probe_moderated_message(sqlite3* db, void* data) {
    struct moderation_probe* probe = data;
    sqlite3_stmt* st = NULL;
    assert(!sqlite3_prepare_v2(db, "SELECT revision,hidden,json_extract(data,'$.d') FROM chat_messages"
        " WHERE group_id=?1 AND message_id=?2", -1, &st, NULL));
    assert(!sqlite3_bind_blob(st, 1, probe->journal.group, 32, SQLITE_STATIC));
    assert(!sqlite3_bind_blob(st, 2, probe->id, 32, SQLITE_STATIC));
    assert(sqlite3_step(st) == SQLITE_ROW && sqlite3_column_bytes(st, 0) == 32);
    memcpy(probe->revision, sqlite3_column_blob(st, 0), 32);
    probe->hidden = sqlite3_column_int(st, 1);
    snprintf(probe->text, sizeof(probe->text), "%s", sqlite3_column_text(st, 2));
    return sqlite3_finalize(st);
}

static int set_moderation_rights(sqlite3* db, void* data) {
    struct moderation_probe* probe = data;
    uint8_t seed[32];
    if (topo_node_sqlite_channel_get_priv(db, channel_text, seed)) return SQLITE_AUTH;
    int changed = 0;
    int rc = admin_state_rights_write(db, probe->journal.group, probe->journal.group, seed, probe->moderator,
        get_time_us(), probe->grant, probe->revoke, &changed);
    OPENSSL_cleanse(seed, sizeof(seed));
    assert(rc || changed);
    return rc ? rc : read_journal_head(db, &probe->journal);
}

static void test_moderation_request(unsigned node, const struct chat_msg_submit* request, int expected) {
    struct message_reply reply = {0};
    chat_core_submit_message_async(nodes[node].inst, request, message_saved, &reply);
    wait_flag(&reply.done, "moderation submission result");
    assert(reply.result.sqlite_code == expected && reply.result.committed == !expected);
}

static void check_message_moderation(const uint8_t message[32]) {
    struct moderation_probe probe = {.id=message,.moderator=nodes[2].inst->my_ed25519_pubkey};
    assert(!sc_hex_to_binary(channel_text, probe.journal.group, 32));
    struct journal_check peer = {0};
    memcpy(peer.group, probe.journal.group, 32);
    db_async_submit(nodes[0].inst->db_worker, "E2E moderation target", DB_ASYNC_READ, probe_moderated_message, &probe, journal_checked);
    wait_flag(&probe.journal.done, "before moderation");
    char text[] = "moderated \"text\"";
    struct chat_msg_submit request = {.data=(uint8_t*)text,.data_len=sizeof(text)-1};
    strcpy(request.channel_id, channel_text);
    memcpy(request.message_id, message, 32);
    memcpy(request.expected_revision, probe.revision, 32);
    memcpy(request.moderation_author, nodes[0].inst->my_ed25519_pubkey, 32);
    test_moderation_request(0, &request, SQLITE_AUTH);
    test_moderation_request(2, &request, SQLITE_AUTH);
    for (unsigned deleting = 0; deleting <= 1; deleting++) {
        probe.grant = deleting ? ADMIN_RIGHT_DELETE_MESSAGE : ADMIN_RIGHT_EDIT_MESSAGE;
        probe.revoke = deleting ? ADMIN_RIGHT_EDIT_MESSAGE : 0;
        probe.journal.done = 0;
        db_async_submit(nodes[0].inst->db_worker, "E2E moderation rights", DB_ASYNC_WRITE, set_moderation_rights, &probe, journal_checked);
        wait_flag(&probe.journal.done, "moderation permission saved");
        chat_admin_sync_changed(nodes[0].inst, channel);
        wait_journal_head(2, &peer, probe.journal.head.seq);
        if (deleting) {
            test_moderation_request(2, &request, SQLITE_AUTH);
            memcpy(request.expected_revision, probe.revision, 32);
            request.delete_message = 1;
            request.data_len = 0;
        }
        test_moderation_request(2, &request, SQLITE_OK);
        if (!deleting) test_moderation_request(2, &request, SQLITE_BUSY);
        const uint64_t expected_seq = probe.journal.head.seq + 1;
        wait_journal_head(0, &probe.journal, expected_seq);
        probe.journal.done = 0;
        db_async_submit(nodes[0].inst->db_worker, "E2E moderated view", DB_ASYNC_READ, probe_moderated_message, &probe, journal_checked);
        wait_flag(&probe.journal.done, "moderation replayed on author node");
        assert(probe.hidden == (int)deleting);
        assert(deleting || !strcmp(probe.text, text));
    }
    DEBUG_INFO(DEBUG_CATEGORY_GROUP, "[PASS] CHAT moderation through message submit, independent rights, stale revision and replica update");
}

struct leave_poll_reply {
    int done, status, committed, sqlite_code, pending;
    char message[65];
};

static void leave_poll_done(void* data, const struct chat_feedback_command_result* result) {
    struct leave_poll_reply* reply = data;
    assert(!reply->done++);
    reply->status = result->status;
    reply->committed = result->committed;
    reply->sqlite_code = result->sqlite_code;
    reply->pending = result->json && strstr(result->json, "\"pending\":true");
    if (result->committed) assert(!json_flat_get(result->json, "message_id", reply->message, sizeof(reply->message)));
}

static void check_initial_content_policy(void) {
    const unsigned guest = 1;
    struct UTUN_INSTANCE* inst = nodes[guest].inst;
    assert_content_rights(guest, ADMIN_CHAT_EDIT | ADMIN_CHAT_DELETE);
    struct chat_msg_submit message = {.content_type="text", .data=(uint8_t*)"denied by genesis", .data_len=17};
    strcpy(message.channel_id, channel_text);
    struct message_reply sent = {0};
    chat_core_submit_message_async(inst, &message, message_saved, &sent);
    wait_flag(&sent.done, "genesis refuses a message from an unverified member");
    assert(sent.result.sqlite_code == SQLITE_AUTH && !sent.result.committed);

    char command[384];
    snprintf(command, sizeof(command), "{\"cmd\":\"poll_create\",\"ch\":\"%s\",\"question\":\"Initial policy?\","
        "\"mode\":\"single\",\"options\":[\"Yes\",\"No\"]}", channel_text);
    struct leave_poll_reply poll = {0};
    chat_feedback_command_submit(nodes[0].inst, command, leave_poll_done, &poll);
    wait_flag(&poll.done, "verified owner creates a poll");
    assert(!poll.status && poll.committed);

    struct leave_poll_reply snapshot = {0};
    uint64_t deadline = get_time_us() + 10000000;
    snprintf(command, sizeof(command), "{\"cmd\":\"feedback\",\"ch\":\"%s\",\"message_id\":\"%s\"}", channel_text, poll.message);
    do {
        snapshot = (struct leave_poll_reply){0};
        chat_feedback_command_submit(inst, command, leave_poll_done, &snapshot);
        wait_flag(&snapshot.done, "unverified member reads the poll that the owner published");
        assert(!snapshot.status);
        if (!snapshot.pending) break;
        uasync_poll(ua, 20);
    } while (get_time_us() < deadline);
    assert(!snapshot.pending);

    const char* operations[] = {"react", "vote"};
    const char* fields[] = {"\"emoji\":0,\"on\":true", "\"choices\":[0]"};
    for (unsigned i = 0; i < sizeof(operations) / sizeof(operations[0]); i++) {
        snprintf(command, sizeof(command), "{\"cmd\":\"%s\",\"ch\":\"%s\",\"message_id\":\"%s\",%s}",
            operations[i], channel_text, poll.message, fields[i]);
        struct leave_poll_reply denied = {0};
        chat_feedback_command_submit(inst, command, leave_poll_done, &denied);
        wait_flag(&denied.done, "genesis refuses an interaction from an unverified member");
        assert(denied.status && denied.sqlite_code == SQLITE_AUTH && !denied.committed);
    }
    DEBUG_INFO(DEBUG_CATEGORY_CHAT_SYNC, "[PASS] unverified guest reads a poll but genesis denies messages, reactions and votes");
}

struct leave_history {
    uint8_t message[32];
    int done, messages, poll, votes, ready;
};

static int read_leave_history(sqlite3* db, void* data) {
    struct leave_history* history = data;
    sqlite3_stmt* stmt = NULL;
    const char* sql = "SELECT (SELECT count(*) FROM chat_messages WHERE group_id=c.ed25519_pubkey AND hidden=0),"
        " EXISTS(SELECT 1 FROM chat_messages WHERE group_id=c.ed25519_pubkey AND message_id=?2 AND hidden=0),"
        " coalesce((SELECT count FROM chat_totals WHERE group_id=c.ed25519_pubkey AND message_id=?2 AND kind=?3 AND option=0),0),"
        " EXISTS(SELECT 1 FROM chat_cache_ready WHERE group_id=c.ed25519_pubkey) FROM channels c WHERE c.channel_id=?1";
    assert(sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) == SQLITE_OK);
    assert(sqlite3_bind_text(stmt, 1, leave_channel, -1, SQLITE_STATIC) == SQLITE_OK);
    assert(sqlite3_bind_blob(stmt, 2, history->message, 32, SQLITE_STATIC) == SQLITE_OK);
    assert(sqlite3_bind_int(stmt, 3, CHAT_TOTAL_VOTERS) == SQLITE_OK);
    assert(sqlite3_step(stmt) == SQLITE_ROW);
    history->messages = sqlite3_column_int(stmt, 0);
    history->poll = sqlite3_column_int(stmt, 1);
    history->votes = sqlite3_column_int(stmt, 2);
    history->ready = sqlite3_column_int(stmt, 3);
    return sqlite3_finalize(stmt);
}

static void leave_history_done(void* data, const struct db_async_result* result) {
    struct leave_history* history = data;
    assert(!result->status && !history->done++);
}

static void wait_leave_history(struct node* node, struct leave_history* history, int messages, int poll, int votes, int ready) {
    uint64_t until = get_time_us() + 10000000;
    do {
        history->done = 0;
        db_async_submit(node->inst->db_worker, "E2E leave history", DB_ASYNC_READ, read_leave_history, history, leave_history_done);
        wait_flag(&history->done, "leave history snapshot");
        if (history->messages == messages && history->poll == poll && history->votes == votes && history->ready == ready) return;
        uasync_poll(ua, 20);
    } while (get_time_us() < until);
    DEBUG_ERROR(DEBUG_CATEGORY_CHAT_SYNC, "leave history ch=%s node=%016llx messages=%d poll=%d votes=%d ready=%d wanted=%d/%d/%d/%d",
        leave_channel, (unsigned long long)node->inst->node_id, history->messages, history->poll, history->votes, history->ready,
        messages, poll, votes, ready);
    assert(0);
}

static int clear_leave_cache(sqlite3* db, void* arg) {
    (void)arg;
    char* sql = sqlite3_mprintf("DELETE FROM chat_messages WHERE group_id=x'%q';"
        "DELETE FROM chat_cache_ready WHERE group_id=x'%q';", leave_channel, leave_channel);
    assert(sql);
    int rc = sqlite3_exec(db, sql, NULL, NULL, NULL);
    sqlite3_free(sql);
    return rc;
}

struct editor_probe {
    const uint8_t* target;
    struct chat_admin_member_view view;
    struct reply reply;
};

static int editor_read(sqlite3* db, void* data) {
    struct editor_probe* probe = data;
    return chat_admin_member_read(db, leave_channel, probe->target, &probe->view);
}

static void editor_read_done(void* data, const struct db_async_result* result) {
    struct editor_probe* probe = data;
    changed(&probe->reply, result);
}

static struct chat_admin_member_view wait_editor_view(struct node* actor, struct node* target, int can_exclude, int active) {
    struct editor_probe probe = {.target=target->inst->my_ed25519_pubkey};
    uint64_t until = get_time_us() + 10000000;
    do {
        probe.reply.done = 0;
        db_async_submit(actor->inst->db_worker, "E2E admin editor snapshot", DB_ASYNC_READ, editor_read, &probe, editor_read_done);
        wait_flag(&probe.reply.done, "administrative member snapshot");
        assert(!probe.reply.result.status);
        if (probe.view.can_exclude == can_exclude && probe.view.active == active) return probe.view;
        uasync_poll(ua, 1);
    } while (get_time_us() < until);
    DEBUG_ERROR(DEBUG_CATEGORY_GROUP, "member editor timeout actor=%016llx target=%016llx active=%d can_exclude=%d wanted=%d/%d",
        (unsigned long long)actor->inst->node_id, (unsigned long long)target->inst->node_id,
        probe.view.active, probe.view.can_exclude, active, can_exclude);
    abort();
}

static void editor_edit(struct node* actor, struct node* target, struct chat_admin_member_view view, unsigned rights, unsigned flags) {
    char join[129], json[360];
    hex_key(join, view.join); hex_key(join + 64, view.join + 32);
    snprintf(json, sizeof(json), "{\"admin_action\":\"edit\",\"join\":\"%s\",\"rights_from\":\"%u\",\"rights_to\":\"%u\","
        "\"flags_from\":\"%u\",\"flags_to\":\"%u\"}", join, view.rights, rights, view.flags, flags);
    struct reply reply = {0};
    chat_core_save_member_async(actor->inst, leave_channel, target->inst->my_ed25519_pubkey, NULL, json, changed, &reply);
    wait_flag(&reply.done, "signed member rights and properties");
    assert(!reply.result.status);
}

static void editor_exclude(struct node* actor, struct node* target, const char* json, int expected) {
    struct reply reply = {0};
    chat_core_save_member_async(actor->inst, leave_channel, target->inst->my_ed25519_pubkey, NULL, json, changed, &reply);
    wait_flag(&reply.done, "signed exclusion reply");
    assert(reply.result.sqlite_code == expected && !!reply.result.status == !!expected);
}

static void editor_join(struct node* owner, struct node* guest, uint64_t request, int* done) {
    uint64_t group = topo_groups_channel_slot(owner->inst->topo_groups, leave_channel);
    struct link_reply invite = {0};
    assert(chat_invite_build_link(owner->inst, group, owner->inst->my_ed25519_pubkey, link_ready, &invite));
    wait_flag(&invite.done, "administrative editor JOIN invitation");
    assert(!invite.result && !chat_sync_join_link(guest->inst, request, invite.link, strlen(invite.link)));
    wait_flag(done, "administrative editor JOIN");
}

static void check_admin_editor(struct node* owner, struct node* target, struct leave_history* history) {
    struct node* delegate = &nodes[2];
    editor_join(owner, delegate, 507, &editor_delegate_joined);
    struct chat_admin_member_view view = wait_editor_view(owner, delegate, 1, 1);
    const unsigned rights = ADMIN_RIGHT_EXCLUDE | ADMIN_RIGHT_VERIFY | ADMIN_RIGHT_INFRASTRUCTURE | ADMIN_RIGHT_ADD_ADMIN;
    editor_edit(owner, delegate, view, rights, view.flags);
    view = wait_editor_view(delegate, target, 1, 1);
    assert(view.grant == rights && !view.revoke);
    const unsigned flags = CHAT_ADMIN_VERIFIED | CHAT_ADMIN_SUPERNODE | CHAT_ADMIN_STORAGE;
    editor_edit(delegate, target, view, ADMIN_RIGHT_VERIFY, flags);
    assert(group_policy_member_role_key(delegate->inst, leave_channel, target->inst->my_ed25519_pubkey, GROUP_MEMBER_SUPERNODE) == 1);

    uint8_t group[32];
    struct journal_check head = {0};
    assert(!sc_hex_to_binary(leave_channel, group, sizeof(group))); memcpy(head.group, group, sizeof(group));
    wait_journal_head(0, &head, 8);
    view = wait_editor_view(owner, target, 1, 1);
    assert(view.rights == ADMIN_RIGHT_VERIFY && view.flags == flags);
    char join[129], json[192];
    hex_key(join, view.join); hex_key(join + 64, view.join + 32);
    snprintf(json, sizeof(json), "{\"admin_action\":\"exclude\",\"join\":\"%s\"}", join);
    view = wait_editor_view(owner, delegate, 1, 1);
    editor_edit(owner, delegate, view, rights & ~ADMIN_RIGHT_EXCLUDE, view.flags);
    wait_editor_view(delegate, target, 0, 1);
    editor_exclude(delegate, target, json, SQLITE_AUTH);
    editor_exclude(owner, target, json, SQLITE_OK);
    assert(!group_policy_member_access(owner->inst, leave_channel, target->inst->node_id, 0));
    wait_editor_view(delegate, target, 0, 0);
    assert(!group_policy_member_access(delegate->inst, leave_channel, target->inst->node_id, 0));
    wait_leave_history(owner, history, 2, 1, 1, 1);
    editor_join(owner, target, 508, &editor_target_rejoined);
    assert(group_policy_member_access(owner->inst, leave_channel, target->inst->node_id, 0));
    editor_exclude(owner, target, json, SQLITE_BUSY);
    assert(group_policy_member_access(owner->inst, leave_channel, target->inst->node_id, 0));
    DEBUG_INFO(DEBUG_CATEGORY_GROUP, "[PASS] signed member editor: delegation, revocation, exclusion, retained history and stale JOIN protection");
}

struct pending_proof_check {
    struct journal_check journal;
    uint8_t signer[32], subject_seed[32];
    uint64_t fault;
};

static int detect_time_violation(sqlite3* db, void* data) {
    struct pending_proof_check* check = data;
    const uint8_t* subject = check->journal.guest;
    struct member_log_head head;
    assert(!member_log_head(db, leave_channel, subject, &head) && head.seq && !head.blocked);
    struct member_log_record child;
    const uint8_t body[] = {CL_FEEDBACK}, empty[32] = {0};
    assert(!member_log_make(db, leave_channel, subject, head.time_us, empty, empty, body, sizeof(body), check->subject_seed, &child));
    child.time_us = head.time_us;
    uint8_t wire[MEMBER_LOG_WIRE_MAX], hash[32];
    size_t size = sizeof(wire);
    assert(!member_log_encode(&child, wire, &size));
    assert(EVP_Digest(wire, size - 64, hash, NULL, EVP_sha256(), NULL) == 1);
    assert(!sc_ed25519_sign(check->subject_seed, hash, sizeof(hash), wire + size - 64));
    int changes = 0;
    assert(!cl_accept(db, leave_channel, wire, size, 0, &changes) && (changes & CL_CHANGE_PROOF) && !(changes & CL_CHANGE_BLOCK));
    struct member_log_head valid;
    assert(!member_log_valid_head(db, leave_channel, subject, &valid, NULL) && valid.blocked && valid.seq == head.seq);
    check->fault = child.seq;
    return read_journal_head(db, &check->journal);
}

static int verify_published_proof(sqlite3* db, void* data) {
    struct pending_proof_check* check = data;
    uint8_t wire[ADMIN_LOG_ORIGINAL_FRAME_MAX];
    struct admin_log_frame frame = {wire, sizeof(wire)};
    struct admin_log_record proof;
    assert(!admin_log_get(db, check->journal.group, check->journal.head.seq, wire, &frame.size));
    assert(!admin_log_decode(&frame, check->journal.group, &proof));
    assert(proof.action == ADMIN_LOG_PROOF && !memcmp(proof.signer, check->signer, 32) && !memcmp(proof.subject, check->journal.guest, 32));
    uint64_t fault;
    assert(!admin_state_proof_cut(db, &proof, &fault) && fault == check->fault);
    struct admin_member_state member;
    assert(!admin_state_member(db, check->journal.group, check->journal.guest, &member));
    assert(member.banned && !member.active && member.invalid_from == fault);
    return SQLITE_OK;
}

static void check_pending_proof(struct node* witness, struct node* guest) {
    struct node* observer = &nodes[2];
    struct pending_proof_check proof = {0};
    assert(!sc_hex_to_binary(leave_channel, proof.journal.group, 32));
    memcpy(proof.journal.guest, guest->inst->my_ed25519_pubkey, 32);
    memcpy(proof.subject_seed, guest->inst->my_ed25519_privkey, 32);
    memcpy(proof.signer, witness->inst->my_ed25519_pubkey, 32);
    group_service_stop(witness->inst);
    witness->chat = 0;
    db_async_submit(witness->inst->db_worker, "E2E detect time violation", DB_ASYNC_WRITE, detect_time_violation, &proof, journal_checked);
    wait_flag(&proof.journal.done, "signed time violation stored while chat service is stopped");
    uint64_t expected = proof.journal.head.seq + 1;
    chat_service_start_async(witness->inst, chat_ready, witness);
    wait_flag(&witness->chat, "witness restarted with pending proof");
    wait_journal_head(0, &proof.journal, expected);
    assert(!group_policy_member_access(witness->inst, leave_channel, guest->inst->node_id, 0));
    /* После stop у группы новая сессия. Для доставки нужен допущенный наблюдатель. */
    struct TOPO_GROUP* group = topo_groups_find_channel(witness->inst->topo_groups, leave_channel);
    struct TOPO_PEER_REQUEST* request = NULL;
    uint64_t deadline = get_time_us() + 10000000;
    while (topo_group_peer_phase(request) != TOPO_PEER_READY && get_time_us() < deadline) {
        /* После разрыва старый запрос может быть отвязан от peer навсегда. Сохраняем общий срок и backoff группы. */
        if (request && topo_group_peer_phase(request) == TOPO_PEER_FAILED) {
            DEBUG_WARN(DEBUG_CATEGORY_GROUP, "proof observer disconnected after restart, reopening peer=%016llx",
                       (unsigned long long)observer->inst->node_id);
            topo_group_peer_close(request);
            request = NULL;
        }
        if (!request && !topo_group_connect_defer_join(group, observer->inst->my_keys.public_key))
            assert(!topo_group_peer_open_ed(group, observer->inst->my_ed25519_pubkey, &request));
        uasync_poll(ua, 10);
    }
    if (topo_group_peer_phase(request) != TOPO_PEER_READY) DEBUG_ERROR(DEBUG_CATEGORY_GROUP,
        "proof observer connection timeout channel=%s observer=%016llx phase=%d", leave_channel,
        (unsigned long long)observer->inst->node_id, topo_group_peer_phase(request));
    assert(topo_group_peer_phase(request) == TOPO_PEER_READY);
    wait_journal_head(2, &proof.journal, expected);
    proof.journal.done = 0;
    db_async_submit(observer->inst->db_worker, "E2E verify published proof", DB_ASYNC_READ, verify_published_proof, &proof, journal_checked);
    wait_flag(&proof.journal.done, "observer accepted signed proof");
    assert(!group_policy_member_access(observer->inst, leave_channel, guest->inst->node_id, 0));
    topo_group_peer_close(request);
    editor_join(witness, guest, 509, &time_proof_join_rejected);
    wait_journal_head(0, &proof.journal, expected);
    DEBUG_INFO(DEBUG_CATEGORY_GROUP, "[PASS] time proof published after restart, verified by another peer and refused fresh JOIN");
}

static void check_self_leave(void) {
    struct node* witness = &nodes[0];
    struct node* guest = &nodes[3];
    struct channel_reply created = {0};
    chat_channel_create_auto_with_policy_submit(witness->inst, "Leave worker E2E", "chat",
        (struct chat_initial_policy){.allow_unverified_write=1}, channel_created, &created);
    wait_flag(&created.done, "self-leave group commit");
    assert(!created.result.status && created.result.committed);
    strcpy(leave_channel, created.result.channel);
    uint64_t group = topo_groups_channel_slot(witness->inst->topo_groups, leave_channel);
    struct link_reply invitation = {0};
    assert(chat_invite_build_link(witness->inst, group, witness->inst->my_ed25519_pubkey, link_ready, &invitation));
    wait_flag(&invitation.done, "self-leave group invite");
    assert(!invitation.result && !chat_sync_join_link(guest->inst, 503, invitation.link, strlen(invitation.link)));
    wait_flag(&leave_joined, "self-leave group JOIN");
    uint64_t until = get_time_us() + 30000000;
    while (!db_sync_own_checked(guest->inst, leave_channel) && get_time_us() < until) uasync_poll(ua, 1);
    if (!db_sync_own_checked(guest->inst, leave_channel)) DEBUG_ERROR(DEBUG_CATEGORY_CHAT_SYNC, "self-leave journal check timed out ch=%s", leave_channel);
    assert(db_sync_own_checked(guest->inst, leave_channel));

    char command[384];
    snprintf(command, sizeof(command), "{\"cmd\":\"poll_create\",\"ch\":\"%s\",\"question\":\"Before leave?\","
        "\"mode\":\"single\",\"options\":[\"Yes\",\"No\"],\"allow_custom_answer\":false}", leave_channel);
    struct leave_poll_reply poll = {0};
    chat_feedback_command_submit(guest->inst, command, leave_poll_done, &poll);
    wait_flag(&poll.done, "poll created before leave");
    assert(!poll.status && poll.committed);
    struct leave_history history = {0};
    assert(!sc_hex_to_binary(poll.message, history.message, sizeof(history.message)));
    wait_leave_history(witness, &history, 1, 1, 0, 1);

    group_service_stop(witness->inst);
    witness->chat = 0;
    chat_leave_submit(guest->inst, leave_channel);
    wait_flag(&leave_queued, "offline self-leave saved");
    assert(!leave_confirmed && group_policy_member_access(guest->inst, leave_channel, guest->inst->node_id, 0));
    utun_instance_destroy(guest->inst);
    guest->core = guest->chat = 0;
    start_node(guest);
    wait_flag(&guest->core, "self-leave database restored");
    assert(!utun_core_start(guest->inst));
    chat_service_start_async(guest->inst, chat_ready, guest);
    wait_flag(&guest->chat, "self-leave sender restarted");

    drop_leave_ack = 1;
    chat_service_start_async(witness->inst, chat_ready, witness);
    wait_flag(&witness->chat, "self-leave witness restarted");
    wait_flag(&leave_ack_dropped, "first self-leave ACK lost");
    assert(!leave_confirmed && !group_policy_member_access(witness->inst, leave_channel, guest->inst->node_id, 0));
    wait_flag(&leave_confirmed, "persisted self-leave acknowledged");
    assert(!group_policy_member_access(witness->inst, leave_channel, guest->inst->node_id, 0));
    assert(!group_policy_member_access(guest->inst, leave_channel, guest->inst->node_id, 0));
    assert(topo_groups_find_channel(guest->inst->topo_groups, leave_channel));
    struct journal_check source = {0}, target = {0};
    assert(!sc_hex_to_binary(leave_channel, source.group, 32));
    memcpy(target.group, source.group, 32);
    wait_journal_head(0, &source, 3);
    wait_journal_head(3, &target, 3);
    assert(!memcmp(source.head.signature, target.head.signature, 64));
    struct chat_msg_submit message = {0};
    strcpy(message.channel_id, leave_channel);
    strcpy(message.content_type, "text");
    message.data = (const uint8_t*)"after leave";
    message.data_len = strlen((const char*)message.data);
    struct message_reply rejected = {0};
    chat_core_submit_message_async(guest->inst, &message, message_saved, &rejected);
    wait_flag(&rejected.done, "message refused after self-leave");
    assert(rejected.result.status && rejected.result.sqlite_code == SQLITE_AUTH && !rejected.result.committed);

    snprintf(command, sizeof(command), "{\"cmd\":\"vote\",\"ch\":\"%s\",\"message_id\":\"%s\",\"choices\":[0]}", leave_channel, poll.message);
    struct leave_poll_reply vote = {0};
    chat_feedback_command_submit(witness->inst, command, leave_poll_done, &vote);
    wait_flag(&vote.done, "vote after original author left");
    assert(!vote.status && vote.committed);
    struct message_reply sent = {0};
    chat_core_submit_message_async(witness->inst, &message, message_saved, &sent);
    wait_flag(&sent.done, "message created after guest left");
    assert(!sent.result.status && sent.result.committed);
    wait_leave_history(witness, &history, 2, 1, 1, 1);
    wait_leave_history(guest, &history, 1, 1, 0, 1);
    DEBUG_INFO(DEBUG_CATEGORY_CHAT_SYNC, "[PASS] lost admission freezes CHAT history while admitted peers still interact with the former author's poll");

    history.done = 0;
    db_async_submit(guest->inst->db_worker, "E2E missing leave cache", DB_ASYNC_WRITE, clear_leave_cache, &history, leave_history_done);
    wait_flag(&history.done, "remove derived rows while preserving signed history");
    wait_leave_history(guest, &history, 0, 0, 0, 0);
    struct link_reply again = {0};
    group = topo_groups_channel_slot(witness->inst->topo_groups, leave_channel);
    assert(chat_invite_build_link(witness->inst, group, witness->inst->my_ed25519_pubkey, link_ready, &again));
    wait_flag(&again.done, "fresh leave group invitation");
    assert(!again.result && !chat_sync_join_link(guest->inst, 506, again.link, strlen(again.link)));
    wait_flag(&leave_rejoined, "return to leave group");
    wait_leave_history(guest, &history, 2, 1, 1, 1);
    DEBUG_INFO(DEBUG_CATEGORY_CHAT_SYNC, "[PASS] confirmed JOIN restores the missing CHAT cache and resumes history synchronization");
    check_admin_editor(witness, guest, &history);
    check_pending_proof(witness, guest);
}

struct own_recovery_fixture {
    struct journal_check journal;
    struct member_log_head personal;
    uint8_t seed[32];
    unsigned attempt;
};

static int read_own_recovery_head(sqlite3* db, void* data) {
    struct own_recovery_fixture* f = data;
    assert(!member_log_head(db, leave_channel, f->journal.guest, &f->personal));
    return SQLITE_OK;
}

/* У соседа есть продолжение цепочки, отсутствующее в локальной копии восстановившегося участника. */
static int seed_recovered_action(sqlite3* db, void* data) {
    struct own_recovery_fixture* f = data;
    struct db_sync_record record = {.action=CL_CREATE,.timestamp=(uint64_t)time(NULL)*1000};
    char json[120];
    snprintf(json, sizeof(json), "{\"ct\":\"text/plain\",\"d\":\"Recovered test message %u\"}", f->attempt);
    record.data = json; record.size = strlen(json);
    record.revision.nonce[0] = (uint8_t)f->attempt;
    memcpy(record.author_ed, f->journal.guest, 32);
    assert(!admin_state_chat_grant(db, leave_channel, record.author_ed, ADMIN_CHAT_WRITE, record.revision.generation));
    assert(!chat_log_message(db, leave_channel, &record, f->seed, NULL));
    return read_own_recovery_head(db, f);
}

static void recovered_personal_head(struct node* node, struct own_recovery_fixture* f) {
    f->journal.done = 0;
    db_async_submit(node->inst->db_worker, "read own recovery head", DB_ASYNC_READ, read_own_recovery_head, f, journal_checked);
    wait_flag(&f->journal.done, "own recovery head");
}

static void restart_recovery_target(struct node* node) {
    utun_instance_destroy(node->inst);
    node->core = node->chat = 0;
    start_node(node);
    wait_flag(&node->core, "own recovery database reopened");
    assert(!utun_core_start(node->inst));
    chat_service_start_async(node->inst, chat_ready, node);
    wait_flag(&node->chat, "own recovery chat restarted");
}

static struct TOPO_PEER_REQUEST* connect_recovery_target(struct node* node, struct node* source) {
    struct CFG_CLIENT_LINK link = {.remote_addr=test_etcp_bound_socket(source->inst, "udp")->local_addr};
    struct CFG_CLIENT client = {.name="own recovery",.links=&link};
    hex_key(client.peer_public_key_hex, source->inst->my_keys.public_key);
    assert(!init_client_connections(node->inst, &client));
    struct TOPO_GROUP* group = topo_groups_find_channel(node->inst->topo_groups, leave_channel);
    struct TOPO_PEER_REQUEST* request = NULL;
    assert(!topo_group_peer_open_ed(group, source->inst->my_ed25519_pubkey, &request));
    return request;
}

static void decide_recovery(struct node* node, struct own_recovery_fixture* f, int action) {
    wait_flag(&own_review_received, "own signed action queued for decision");
    char preview[64], channel_id[65], first[24], through[24];
    snprintf(preview, sizeof(preview), "Recovered test message %u", f->attempt);
    assert(strstr(own_review_json, preview));
    assert(json_flat_get(own_review_json, "channel", channel_id, sizeof(channel_id)) >= 0 && !strcmp(channel_id, leave_channel));
    assert(json_flat_get(own_review_json, "first", first, sizeof(first)) >= 0);
    assert(json_flat_get(own_review_json, "through", through, sizeof(through)) >= 0);
    struct chat_review_request* request = u_calloc(1, sizeof(*request)); assert(request);
    request->inst = node->inst;
    strcpy(request->channel, channel_id);
    request->first = strtoull(first, NULL, 10);
    request->last = strtoull(through, NULL, 10);
    assert(request->first == f->personal.seq && request->last == f->personal.seq);
    request->action = action;
    chat_recovery_trampoline(request);
}

static void blocked_core_ready(void* data, struct UTUN_INSTANCE* inst, const struct db_async_result* result) {
    assert(result->status && result->sqlite_code == SQLITE_AUTH && inst->identity_compromised);
    *(int*)data = 1;
}

static void check_own_recovery(void) {
    struct node* source = &nodes[0];
    struct node* target = &nodes[2];
    struct own_recovery_fixture f = {0};
    memcpy(f.journal.guest, target->inst->my_ed25519_pubkey, 32);
    memcpy(f.seed, target->inst->my_ed25519_privkey, 32);
    recovered_personal_head(target, &f);
    struct member_log_head initial = f.personal;
    uint64_t until = get_time_us() + 10000000;
    do {
        recovered_personal_head(source, &f);
        if (f.personal.seq == initial.seq && !memcmp(f.personal.hash, initial.hash, 32)) break;
        uasync_poll(ua, 10);
    } while (get_time_us() < until);
    assert(f.personal.seq == initial.seq && !memcmp(f.personal.hash, initial.hash, 32));
    DEBUG_INFO(DEBUG_CATEGORY_CHAT_SYNC, "own recovery E2E starting ch=%s member=%s head=%llu", leave_channel,
        sc_public_key_hex(f.journal.guest, (char[65]){0}), (unsigned long long)initial.seq);

    own_review_active = 1;
    for (f.attempt = 1; f.attempt <= 2; f.attempt++) {
        group_service_stop(target->inst);
        f.journal.done = 0;
        db_async_submit(source->inst->db_worker, "seed remote own action", DB_ASYNC_WRITE, seed_recovered_action, &f, journal_checked);
        wait_flag(&f.journal.done, "remote own action committed");
        chat_log_changed(source->inst, leave_channel);
        own_review_received = 0;
        restart_recovery_target(target);
        struct TOPO_PEER_REQUEST* peer = connect_recovery_target(target, source);
        wait_flag(&own_review_received, "own tail fetched on READY");
        until = get_time_us() + 10000000;
        while (!db_sync_own_checked(target->inst, leave_channel) && get_time_us() < until) uasync_poll(ua, 2);
        assert(db_sync_own_checked(target->inst, leave_channel));
        topo_group_peer_close(peer);
        if (f.attempt == 1) {
            uint8_t text[] = "must wait for own review";
            struct chat_msg_submit request = {.data=text,.data_len=sizeof(text) - 1};
            strcpy(request.channel_id, leave_channel); strcpy(request.content_type, "text");
            struct message_reply sent = {0};
            chat_core_submit_message_async(target->inst, &request, message_saved, &sent);
            wait_flag(&sent.done, "own write blocked during review");
            assert(sent.result.status && sent.result.sqlite_code == SQLITE_BUSY && !sent.result.committed);
            own_review_received = 0;
            restart_recovery_target(target);
            own_review_idle = 0;
            decide_recovery(target, &f, CHAT_REVIEW_CONFIRM);
            wait_flag(&own_review_idle, "own review confirmation committed");
        } else {
            decide_recovery(target, &f, CHAT_REVIEW_REJECT);
            wait_flag(&own_review_blocked, "old identity blocked after decision");
        }
    }
    assert(!target->inst->running && target->inst->identity_compromised);
    assert(group_policy_member_access(source->inst, leave_channel, target->inst->node_id, 0));
    utun_instance_destroy(target->inst);
    struct utun_config* parsed = parse_config_from_buf(target->config, strlen(target->config), "blocked recovery identity");
    assert(parsed);
    int refused = 0;
    target->inst = utun_instance_create_from_config_async(ua, parsed, blocked_core_ready, &refused);
    assert(target->inst);
    wait_flag(&refused, "startup rejects the old key in the same database");
    DEBUG_INFO(DEBUG_CATEGORY_CHAT_SYNC, "[PASS] own journal recovered, review persisted, confirmed actions and blocked old identity after rejection");
}

struct replay_fork {
    struct journal_check journal;
    uint8_t founder[32], founder_seed[32], witness[32], witness_seed[32], departed[32], departed_seed[32];
    uint8_t winner[ADMIN_LEAVE_WIRE_SIZE];
    size_t winner_size;
};

static int replay_seed_subject(sqlite3* db, void* data) {
    struct replay_fork* f = data;
    struct admin_join_consent consent = {.attempt=600};
    assert(!admin_join_consent_sign(f->journal.group, f->founder, f->departed, f->departed_seed, &consent));
    int changed = 0;
    assert(!admin_state_join_write(db, f->journal.group, f->founder, f->founder_seed, f->departed, &consent, 1, &f->journal.head, &changed) && changed);
    return SQLITE_OK;
}

static int replay_choose_winner(sqlite3* db, void* data) {
    struct replay_fork* f = data;
    struct admin_member_state witness;
    assert(!admin_state_member(db, f->journal.group, f->witness, &witness) && witness.active);
    sqlite3_stmt* stmt = NULL;
    assert(sqlite3_prepare_v2(db, "SELECT json_object('join',hex(?))", -1, &stmt, NULL) == SQLITE_OK);
    assert(sqlite3_bind_blob(stmt, 1, witness.join, 64, SQLITE_STATIC) == SQLITE_OK && sqlite3_step(stmt) == SQLITE_ROW);
    append_journal_record(db, &f->journal, ADMIN_LOG_EXCLUDE, f->witness, (const char*)sqlite3_column_text(stmt, 0));
    assert(sqlite3_finalize(stmt) == SQLITE_OK);
    f->winner_size = sizeof(f->winner);
    return admin_log_get(db, f->journal.group, f->journal.head.seq, f->winner, &f->winner_size);
}

static int replay_defer_on_witness(sqlite3* db, void* data) {
    struct replay_fork* f = data;
    int changed = 0;
    uint8_t departure[ADMIN_LEAVE_WIRE_SIZE];
    const uint8_t* group = f->journal.group;
    assert(!admin_state_leave_sign(db, group, f->departed, f->departed_seed, 2, departure));
    assert(!admin_state_leave_write(db, group, f->departed, f->witness, f->witness_seed, 2, departure, &changed) && changed);
    const struct admin_log_frame winner = {f->winner,f->winner_size};
    assert(!admin_state_update(db, group, f->journal.head.seq - 1, &winner, 1, &changed) && changed);
    assert(!admin_state_replay(db, group, f->witness, f->witness_seed, 3, &changed) && !changed);
    return SQLITE_OK;
}

static void check_replay_after_join(void) {
    struct node* owner = &nodes[0];
    struct node* guest = &nodes[3];
    struct channel_reply created = {0};
    chat_channel_create_auto_submit(owner->inst, "Replay worker E2E", "chat", channel_created, &created);
    wait_flag(&created.done, "replay group commit");
    assert(!created.result.status && created.result.committed);
    strcpy(replay_channel, created.result.channel);
    for (unsigned pass = 0; pass < 2; pass++) {
        uint64_t group = topo_groups_channel_slot(owner->inst->topo_groups, replay_channel);
        struct link_reply invite = {0};
        assert(chat_invite_build_link(owner->inst, group, owner->inst->my_ed25519_pubkey, link_ready, &invite));
        wait_flag(&invite.done, "replay group invitation");
        assert(!invite.result && !chat_sync_join_link(guest->inst, 504 + pass, invite.link, strlen(invite.link)));
        if (pass) { wait_flag(&replay_rejoined, "replay after fresh JOIN"); break; }
        wait_flag(&replay_joined, "initial replay group JOIN");
        struct TOPO_GROUP* source = topo_groups_find(owner->inst->topo_groups, group);
        uint64_t until = get_time_us() + 10000000;
        while (!topo_group_peer_ready(source, guest->inst->node_id) && get_time_us() < until) uasync_poll(ua, 1);
        assert(topo_group_peer_ready(source, guest->inst->node_id));

        struct replay_fork f = {0};
        assert(!sc_hex_to_binary(replay_channel, f.journal.group, 32));
        uint8_t x[32], secret[32];
        assert(sc_identity_generate(x, secret, f.departed, f.departed_seed) == SC_OK);
        memcpy(f.founder, owner->inst->my_ed25519_pubkey, 32); memcpy(f.founder_seed, owner->inst->my_ed25519_privkey, 32);
        memcpy(f.witness, guest->inst->my_ed25519_pubkey, 32); memcpy(f.witness_seed, guest->inst->my_ed25519_privkey, 32);
        db_async_submit(owner->inst->db_worker, "replay subject", DB_ASYNC_WRITE, replay_seed_subject, &f, journal_checked);
        wait_flag(&f.journal.done, "replay subject commit");
        assert(f.journal.head.seq == 3);
        chat_admin_sync_changed(owner->inst, group);
        struct journal_check guest_head = {0};
        memcpy(guest_head.group, f.journal.group, 32);
        wait_journal_head(3, &guest_head, 3);

        f.journal.done = 0;
        db_async_submit(owner->inst->db_worker, "replay winning exclusion", DB_ASYNC_WRITE, replay_choose_winner, &f, journal_checked);
        wait_flag(&f.journal.done, "replay winning exclusion committed");
        f.journal.done = 0;
        db_async_submit(guest->inst->db_worker, "replay losing departure", DB_ASYNC_WRITE, replay_defer_on_witness, &f, journal_checked);
        wait_flag(&f.journal.done, "replay archived before loss of access");

        group_service_stop(owner->inst); owner->chat = 0;
        utun_instance_destroy(guest->inst); guest->core = guest->chat = 0;
        start_node(guest); wait_flag(&guest->core, "restore replay database");
        assert(!utun_core_start(guest->inst));
        chat_service_start_async(guest->inst, chat_ready, guest); wait_flag(&guest->chat, "restore excluded witness");
        chat_service_start_async(owner->inst, chat_ready, owner); wait_flag(&owner->chat, "restore replay source");
        assert(!group_policy_member_access(guest->inst, replay_channel, guest->inst->node_id, 0));
        assert(!group_policy_member_access(owner->inst, replay_channel, guest->inst->node_id, 0));
        wait_journal_head(3, &guest_head, 4);
    }
    struct journal_check local = {0}, remote = {0};
    assert(!sc_hex_to_binary(replay_channel, local.group, 32));
    memcpy(remote.group, local.group, 32);
    wait_journal_head(3, &local, 6);
    wait_journal_head(0, &remote, 6);
    assert(!memcmp(local.head.signature, remote.head.signature, 64));
}

int main(void) {
    loop = pthread_self(); debug_config_init(); debug_set_level(DEBUG_LEVEL_WARN);
    debug_set_category_level(DEBUG_CATEGORY_CHAT_SYNC, DEBUG_LEVEL_DEBUG);
    debug_set_category_level(DEBUG_CATEGORY_RADIO, DEBUG_LEVEL_INFO);
    debug_set_category_level(DEBUG_CATEGORY_STREAM, DEBUG_LEVEL_INFO);
    debug_set_category_level(DEBUG_CATEGORY_GROUP, DEBUG_LEVEL_DEBUG);
    debug_set_category_level(DEBUG_CATEGORY_MEMBER_SYNC, DEBUG_LEVEL_INFO); debug_set_category_level(DEBUG_CATEGORY_BGP, DEBUG_LEVEL_INFO);
    size_t before = u_get_allocated_count(); char root[] = "/tmp/utun-service-worker-XXXXXX"; assert(!test_mkdtemp(root));
    ua = uasync_create(); assert(ua);
    for (unsigned i = 0; i < NODE_COUNT; i++) create_node(i, root);
    for (unsigned i = 0; i < NODE_COUNT; i++) {
        wait_flag(&nodes[i].core, "core bootstrap"); assert(!utun_core_start(nodes[i].inst));
        chat_service_start_async(nodes[i].inst, chat_ready, &nodes[i]);
    }
    for (unsigned i = 0; i < NODE_COUNT; i++) wait_flag(&nodes[i].chat, "chat activation");
    struct channel_reply created = {0}; chat_channel_create_auto_submit(nodes[0].inst, "FILE worker E2E", "chat", channel_created, &created);
    wait_flag(&created.done, "group commit"); assert(!created.result.status && created.result.committed);
    channel = topo_groups_channel_slot(nodes[0].inst->topo_groups, created.result.channel); strcpy(channel_text, created.result.channel);
    reject_join_accept = 1;
    join(0, 0, 1);
    assert(!reject_join_accept);
    check_admin_sync();
    check_radio();
    char owner[MS_ADM_TAGS_MAX + 1] = "{\"admin\":\"yes\",\"padding\":\"";
    size_t prefix = strlen(owner), zeros = MS_ADM_TAGS_MAX - prefix - 64;
    memset(owner + prefix, 'x', zeros);
    memcpy(owner + prefix + zeros, "\"}", 3);
    struct reply granted = {0}; chat_core_save_member_async(nodes[0].inst, channel_text, nodes[1].inst->my_ed25519_pubkey, NULL,
        owner, changed, &granted); wait_flag(&granted.done, "admin grant"); assert(!granted.result.status);
    uint64_t until = get_time_us() + 30000000;
    while (group_policy_can_invite(nodes[1].inst, channel_text, nodes[1].inst->my_ed25519_pubkey) != 1 && get_time_us() < until) uasync_poll(ua, 1);
    assert(group_policy_can_invite(nodes[1].inst, channel_text, nodes[1].inst->my_ed25519_pubkey) == 1);
    join(1, 0, 2);
    char text[] = "FILE worker E2E message"; struct chat_msg_submit input = {0};
    strcpy(input.channel_id, channel_text); strcpy(input.content_type, "text"); input.data = (uint8_t*)text; input.data_len = strlen(text);
    struct message_reply sent = {0}; chat_core_submit_message_async(nodes[0].inst, &input, message_saved, &sent);
    memset(text, 'x', strlen(text)); wait_flag(&sent.done, "message commit"); assert(!sent.result.status && sent.result.committed);
    wait_flag(&nodes[2].received, "message delivery");
    struct message_probe probe = {0};
    memcpy(probe.author, nodes[0].inst->my_ed25519_pubkey, 32); memcpy(probe.id, sent.result.message_id, 32);
    db_async_submit(nodes[2].inst->db_worker, "E2E delivered message", DB_ASYNC_READ, probe_message, &probe, message_probed);
    wait_flag(&probe.done, "message SQL probe");
    check_initial_content_policy();
    /* Сервер впервые открывает NCD к отправителю, когда SERVER_JOIN_REQ уже пришёл по рабочему ETCP. */
    struct link_reply server_link = {0};
    assert(chat_server_link_start(nodes[3].inst, link_ready, &server_link));
    wait_flag(&server_link.done, "server link"); assert(!server_link.result && server_link.link[0]);
    assert(!chat_sync_offer_link(nodes[0].inst, 100, channel, server_link.link, strlen(server_link.link)));
    wait_flag(&nodes[0].joined, "server JOIN result"); assert(!nodes[0].join_code);
    until = get_time_us() + 30000000;
    while (!pair_ready(0, 3) && get_time_us() < until) uasync_poll(ua, 1);
    assert(pair_ready(0, 3));
    check_restored_stream();
    crossed_join();
    check_invitation_revocation();
    check_verified_invitation_policy();
    check_content_policy();
    check_message_moderation(sent.result.message_id);
    check_admin_sync_excluded();
    check_replay_after_join();
    check_self_leave();
    check_own_recovery();
    channel = topo_groups_channel_slot(nodes[0].inst->topo_groups, channel_text);
    struct UTUN_INSTANCE* inviter = nodes[0].inst;
    inviter->config->global.hide_my_sockets = 1;
    struct endpoint_removal hidden = {0};
    memcpy(hidden.key, inviter->my_keys.public_key, sizeof(hidden.key));
    db_async_submit(inviter->db_worker, "hide test endpoints", DB_ASYNC_WRITE, delete_local_endpoints,
        &hidden, endpoints_deleted);
    wait_flag(&hidden.done, "hide server inviter endpoints");
    assert(!chat_sync_offer_link(inviter, 300, channel, server_link.link, strlen(server_link.link)));
    memset(server_link.link, 0, sizeof(server_link.link));
    wait_flag(&server_hidden, "hidden sockets server JOIN result");
    for (unsigned i = 0; i < NODE_COUNT; i++) { utun_instance_destroy(nodes[i].inst); nodes[i].inst = NULL; }
    uasync_destroy(ua, 0);
    const char* directories[] = {"member_files/.uploads", "member_files", "dm_pending", "dm_media"};
    for (unsigned i = 0; i < NODE_COUNT; i++) {
        assert(!db_storage_clear(nodes[i].directory));
        for (unsigned j = 0; j < sizeof(directories) / sizeof(*directories); j++) {
            char path[700]; snprintf(path, sizeof(path), "%s/%s", nodes[i].directory, directories[j]); assert(!test_rmdir(path));
        }
        assert(!test_rmdir(nodes[i].directory));
    }
    assert(!test_rmdir(root)); if (u_get_allocated_count() != before) u_report_unfreed_blocks();
    assert(u_get_allocated_count() == before && __atomic_load_n(&sql_calls, __ATOMIC_RELAXED) > 100);
    puts("PASS FILE service workers: JOIN, replay after restart, self-leave recovery, role replication, admin journal paging, signed messages"); return 0;
}
#else
int main(void) { puts("SKIP strict worker SQL interception requires Linux linker wrapping"); return 0; }
#endif
