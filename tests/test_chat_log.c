/* Подписанные блоки CHAT: rollback, пропуски, revoke/возврат, распространение развилки. */
#include "../src/chat/chat_log_priv.h"
#include "../src/chat/chat_log_sync.c"
#include "../src/group/group_protocol.h"
#include "../src/group/admin_state.h"
#include "../src/db_schema.h"
#include "../src/chat/group_info.h"
#include "../src/attachments/manifest.h"
#include "../src/attachments/store.h"
#include "../lib/strbuf.h"
#include "test_membership.h"
#include "test_utils.h"
#include <assert.h>
#include <stdio.h>
#include <unistd.h>
#include <stdlib.h>
#define TEST_CHANNEL "bb5c672482b0dcca91a21a4ed63b15afde8aa1378da72cd01b349589d6e7dd6a"
static const uint8_t group_private[32] = {9};
static void sql(sqlite3* db, const char* query) {
    int rc = sqlite3_exec(db, query, NULL, NULL, NULL);
    if (rc) fprintf(stderr, "%s: %s\n", query, sqlite3_errmsg(db));
    assert(!rc);
}
static void public_key(const uint8_t seed[32], uint8_t key[32]) {
    EVP_PKEY* p = EVP_PKEY_new_raw_private_key(EVP_PKEY_ED25519, NULL, seed, 32);
    size_t n = 32;
    assert(p && EVP_PKEY_get_raw_public_key(p, key, &n) == 1);
    EVP_PKEY_free(p);
}
static void setup_channel(struct UTUN_INSTANCE* inst, struct UASYNC* ua, const char* channel) {
    memset(inst, 0, sizeof(*inst));
    inst->ua = ua;
    assert(!sc_identity_generate(inst->my_keys.public_key, inst->my_keys.private_key, inst->my_ed25519_pubkey, inst->my_ed25519_privkey));
    inst->node_id = sc_derive_node_id_from_pubkey(inst->my_keys.public_key);

    char path[768]; snprintf(path, sizeof(path), "%s/utun-chat-log-XXXXXX", getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp");
    int fd = mkstemp(path);
    assert(fd >= 0);
    close(fd);
    assert(!sqlite3_open(path, &inst->topo_sqlite_db));
    sql(inst->topo_sqlite_db, "PRAGMA journal_mode=WAL;PRAGMA synchronous=FULL");
    assert(!topo_node_sqlite_init(inst->topo_sqlite_db));
    uint8_t x[32], x_private[32], ed[32], signature[64];
    assert(!sc_identity_from_seed(group_private, x, x_private, ed));
    assert(!test_group_signature(channel, "journal", ed, x, ed, group_private, signature));
    assert(!topo_node_sqlite_channel_put(inst->topo_sqlite_db, channel, "journal", ed, x, NULL, ed, group_private, signature));
    assert(!member_sync_init(inst));
    assert(!chat_feedback_init(inst));
}
static void setup(struct UTUN_INSTANCE* inst, struct UASYNC* ua) { setup_channel(inst, ua, TEST_CHANNEL); }
static void dispose(struct UTUN_INSTANCE* inst) {
    char path[768];
    snprintf(path, sizeof(path), "%s", sqlite3_db_filename(inst->topo_sqlite_db, "main"));
    member_sync_destroy(inst);
    assert(!sqlite3_close(inst->topo_sqlite_db));
    unlink(path);
}
static void seed(struct UTUN_INSTANCE* dst, struct UTUN_INSTANCE* author) {
    assert(test_member_seed(dst, TEST_CHANNEL, author->my_keys.public_key, author->my_ed25519_pubkey, author->my_ed25519_privkey, group_private, "{}", NULL,
                            NULL) >= 0);
    char key[65], group[65];
    sc_public_key_hex(author->my_ed25519_pubkey, key);
    uint8_t ed[32]; public_key(group_private, ed);
    sc_public_key_hex(ed, group);
    sqlite3* db = dst->topo_sqlite_db;
    char* query = sqlite3_mprintf("BEGIN; INSERT OR IGNORE INTO group_admin_state VALUES(x'%s',1,x'%s',"
        "json_array(printf('%%0128d',0),1,1,0,0,0,0,0,0,0));", group, key);
    sql(db, query);
    sqlite3_free(query);
    for (unsigned right = ADMIN_CHAT_WRITE; right <= ADMIN_CHAT_DELETE; right <<= 1) {
        uint8_t input[33], grant[32];
        memcpy(input, author->my_ed25519_pubkey, 32);
        input[32] = right;
        assert(EVP_Digest(input, sizeof(input), grant, NULL, EVP_sha256(), NULL) == 1);
        query = sqlite3_mprintf("INSERT OR IGNORE INTO chat_grants(group_id,member_id,right,grant_id,opened,from_seq,from_hash)"
            " VALUES(x'%s',x'%s',%u,x'%s',1,0,zeroblob(32));", group, key, right, sc_public_key_hex(grant, (char[65]){0}));
        sql(db, query);
        sqlite3_free(query);
    }
    sql(db, "COMMIT");
}
static sqlite3_int64 number(sqlite3* db, const char* query) {
    sqlite3_stmt* st = NULL;
    assert(!sqlite3_prepare_v2(db, query, -1, &st, NULL) && sqlite3_step(st) == SQLITE_ROW);
    sqlite3_int64 n = sqlite3_column_int64(st, 0);
    assert(!sqlite3_finalize(st));
    return n;
}
struct journal_trace { int replay, clear_inventory, heads, scopes; };
static int trace_journal(unsigned event, void* arg, void* statement, void* expanded) {
    (void)expanded;
    assert(event == SQLITE_TRACE_STMT);
    struct journal_trace* trace = arg;
    const char* query = sqlite3_sql(statement);
    if (!query) return 0;
    trace->replay += !strncmp(query, "SELECT DISTINCT scope_id FROM member_log", sizeof("SELECT DISTINCT scope_id FROM member_log") - 1);
    trace->clear_inventory += !strncmp(query, "DELETE FROM chat_heads", sizeof("DELETE FROM chat_heads") - 1);
    trace->heads += !strncmp(query, "INSERT INTO chat_heads", sizeof("INSERT INTO chat_heads") - 1);
    trace->scopes += !strncmp(query, "SELECT revision,author_seq,hidden FROM chat_messages",
        sizeof("SELECT revision,author_seq,hidden FROM chat_messages") - 1);
    return 0;
}
static void trace_start(sqlite3* db, struct journal_trace* trace) {
    memset(trace, 0, sizeof(*trace));
    assert(!sqlite3_trace_v2(db, SQLITE_TRACE_STMT, trace_journal, trace));
}
static void trace_stop(sqlite3* db) {
    assert(!sqlite3_trace_v2(db, 0, NULL, NULL));
}
static void assert_full_rebuild_matches(sqlite3* db) {
    const char* tables[] = {"chat_heads", "chat_messages", "chat_reactions", "chat_poll_answers", "chat_totals", "chat_effects"};
    uint8_t before[MT_HASH_SIZE], after[MT_HASH_SIZE];
    char ns[70], query[256];
    snprintf(ns, sizeof(ns), "%u:%s", MT_DATA_CHAT_LOG, TEST_CHANNEL);
    assert(!merkle_tree_get(db, ns, 0, 0, before));
    sql(db, "BEGIN IMMEDIATE");
    for (unsigned i = 0; i < sizeof(tables) / sizeof(*tables); i++) {
        snprintf(query, sizeof(query), "CREATE TEMP TABLE saved_%u AS SELECT * FROM %s", i, tables[i]);
        sql(db, query);
    }
    assert(!chat_log_rebuild(db, TEST_CHANNEL) && !cl_reindex(db, TEST_CHANNEL));
    assert(!merkle_tree_get(db, ns, 0, 0, after) && !memcmp(before, after, sizeof(before)));
    for (unsigned i = 0; i < sizeof(tables) / sizeof(*tables); i++) {
        snprintf(query, sizeof(query), "SELECT count(*) FROM (SELECT * FROM %s EXCEPT SELECT * FROM saved_%u)", tables[i], i);
        assert(!number(db, query));
        snprintf(query, sizeof(query), "SELECT count(*) FROM (SELECT * FROM saved_%u EXCEPT SELECT * FROM %s)", i, tables[i]);
        assert(!number(db, query));
    }
    sql(db, "ROLLBACK");
}
static void message(struct UTUN_INSTANCE* author, struct db_sync_record* r, const char* text, int action) {
    static char json[4096];
    snprintf(json, sizeof(json), "{\"n\":%llu,\"ch\":\"" TEST_CHANNEL "\",\"ct\":\"text/plain\",\"d\":\"%s\"}", (unsigned long long)author->node_id, text);
    r->author = author->node_id;
    memcpy(r->author_ed, author->my_ed25519_pubkey, 32);
    r->timestamp = 100;
    r->data = json;
    r->size = strlen(json);
    r->action = action;
    r->revision.edited_at = action == CL_CREATE ? 0 : 200 + r->revision.ver;
    if (action == CL_CREATE) {
        memset(r->revision.nonce, 7, 16);
        assert(!admin_state_chat_grant(author->topo_sqlite_db, TEST_CHANNEL, r->author_ed, ADMIN_CHAT_WRITE, r->revision.generation));
    }
}
static void append_message(struct UTUN_INSTANCE* author, struct db_sync_record* r) {
    memcpy(r->author_ed, author->my_ed25519_pubkey, 32);
    sql(author->topo_sqlite_db, "BEGIN IMMEDIATE");
    assert(!chat_log_message(author->topo_sqlite_db, TEST_CHANNEL, r, author->my_ed25519_privkey, NULL));
    assert(!member_log_commit(author->topo_sqlite_db));
}
/* Как в Merkle, читаем только разные листья. */
static struct jl_pull* stage_heads(struct UTUN_INSTANCE* from, struct UTUN_INSTANCE* to) {
    sqlite3 *a = from->topo_sqlite_db, *b = to->topo_sqlite_db;
    sqlite3_stmt* st = NULL;
    sql(b, "BEGIN IMMEDIATE");
    void* state = NULL;
    assert(!jl_begin_write(b, TEST_CHANNEL, &state));
    sql(b, "COMMIT");
    assert(!sqlite3_prepare_v2(a, "SELECT DISTINCT bucket FROM chat_heads ORDER BY bucket DESC", -1, &st, NULL));
    while (sqlite3_step(st) == SQLITE_ROW) {
        uint64_t prefix = (uint64_t)sqlite3_column_int64(st, 0) << 39;
        uint8_t source_hash[32], dest_hash[32];
        assert(!merkle_sync_read_hash(from, MT_DATA_CHAT_LOG, TEST_CHANNEL, MT_MAX_LEVEL, prefix, source_hash));
        assert(!merkle_sync_read_hash(to, MT_DATA_CHAT_LOG, TEST_CHANNEL, MT_MAX_LEVEL, prefix, dest_hash));
        if (!memcmp(source_hash, dest_hash, 32)) continue;
        merkle_key_t after = {{0}}, next;
        int av = 0, more;
        do {
            uint8_t page[MT_PAGE_SIZE];
            size_t size = sizeof(page);
            assert(!jl_page_read(a, TEST_CHANNEL, MT_MAX_LEVEL, prefix, av, &after, page, &size, &next, &more));
            sql(b, "BEGIN IMMEDIATE");
            int result; assert(!jl_stage_write(b, state, MT_MAX_LEVEL, prefix, av, &after, &next, more, page, size, &result) && result == MT_OK);
            sql(b, "COMMIT");
            after = next;
            av = 1;
        } while (more);
    }
    assert(!sqlite3_finalize(st));
    return state;
}
static int transfer_until(struct UTUN_INSTANCE* from, struct UTUN_INSTANCE* to, int pause_on, unsigned* positions) {
    sqlite3 *a = from->topo_sqlite_db, *b = to->topo_sqlite_db;
    struct jl_pull* pull = stage_heads(from, to);
    int result = 0;
    for (unsigned rounds = 0;; rounds++) {
        assert(rounds < 100);
        sql(b, "BEGIN IMMEDIATE");
        int rc = jl_commit_write(b, pull);
        sql(b, rc ? "ROLLBACK" : "COMMIT");
        if (rc) {
            fprintf(stderr, "CHAT journal pull commit failed step=%u rc=%d\n", rounds, rc);
            result = -1;
            break;
        }
        int kind = pull->fetch.length ? pull->fetch.data[0] : 0;
        if (!kind || kind == pause_on) { result = kind; break; }
        if (positions && kind == CL_FETCH_POSITION) (*positions)++;
        struct merkle_sync_sql_request request = {.action=MT_SQL_SERVE_DEPENDENCY, .fetch=pull->fetch, .capacity=MT_PAGE_SIZE - MS_HEADER};
        strcpy(request.ns, TEST_CHANNEL);
        sql(a, "BEGIN");
        rc = jl_dependency_sql(a, &request);
        sql(a, rc ? "ROLLBACK" : "COMMIT");
        if (rc || !request.length) {
            fprintf(stderr, "CHAT dependency request failed kind=%d rc=%d result=%d\n", kind, rc, request.result);
            result = -1;
            break;
        }
        request.action = MT_SQL_APPLY_DEPENDENCY;
        request.pull = pull;
        sql(b, "BEGIN IMMEDIATE");
        rc = jl_dependency_sql(b, &request);
        sql(b, rc ? "ROLLBACK" : "COMMIT");
        if (rc) {
            fprintf(stderr, "CHAT dependency response refused kind=%d rc=%d result=%d\n", kind, rc, request.result);
            result = -1;
            break;
        }
    }
    sql(b, "BEGIN IMMEDIATE");
    assert(!jl_abort_write(b, pull));
    sql(b, "COMMIT");
    u_free(pull);
    return result;
}
static void transfer(struct UTUN_INSTANCE* from, struct UTUN_INSTANCE* to) {
    assert(!transfer_until(from, to, 0, NULL));
}

static void dependency_range(struct UASYNC* ua) {
    struct UTUN_INSTANCE source, receiver;
    setup(&source, ua); setup(&receiver, ua);
    seed(&source, &source); seed(&receiver, &source);
    struct db_sync_record record = {0};
    message(&source, &record, "first", CL_CREATE); append_message(&source, &record);
    message(&source, &record, "second", CL_EDIT); append_message(&source, &record);
    struct jl_pull* pull = stage_heads(&source, &receiver);
    sqlite3* db = receiver.topo_sqlite_db;
    sql(db, "BEGIN IMMEDIATE");
    assert(!jl_commit_write(db, pull) && pull->fetch.data[0] == CL_FETCH_TAIL);
    assert(cl_read64(pull->fetch.data + CL_SUBJECT) == 1 && cl_read64(pull->fetch.data + CL_SUBJECT + 8) == 2);
    sql(db, "COMMIT");
    message(&source, &record, "third", CL_EDIT); append_message(&source, &record);

    struct merkle_sync_sql_request request = {.action=MT_SQL_SERVE_DEPENDENCY, .fetch=pull->fetch, .capacity=MT_PAGE_SIZE - MS_HEADER};
    strcpy(request.ns, TEST_CHANNEL);
    cl_write64(request.fetch.data + CL_SUBJECT, 2);
    assert(!jl_dependency_work(&source, &request));
    request.action = MT_SQL_APPLY_DEPENDENCY; request.pull = pull; request.fetch = pull->fetch;
    assert(jl_dependency_work(&receiver, &request) && request.result == MT_ERR_DATA);
    assert(!number(db, "SELECT count(*) FROM member_log"));

    request.action = MT_SQL_SERVE_DEPENDENCY;
    assert(!jl_dependency_work(&source, &request));
    request.action = MT_SQL_APPLY_DEPENDENCY;
    assert(!jl_dependency_work(&receiver, &request) && number(db, "SELECT max(seq) FROM member_log") == 2);
    abort_pull(&receiver, pull);
    dispose(&source); dispose(&receiver);
    puts("PASS CHAT tail range: wrong first sequence rolls back; appended blocks preserve the requested prefix");
}
/* Две цепочки, две страницы инвентаря и один запрос. Повреждение второго блока
 * откатывает первый. При нехватке места ответ содержит только целый префикс. */
static void batch_ranges(struct UASYNC* ua) {
    struct UTUN_INSTANCE a, b, receiver;
    setup(&a, ua); setup(&b, ua); setup(&receiver, ua);
    seed(&a, &a); seed(&a, &b); seed(&b, &b);
    seed(&receiver, &a); seed(&receiver, &b);
    struct db_sync_record one = {0}, two = {0};
    message(&a, &one, "one", CL_CREATE); append_message(&a, &one);
    message(&b, &two, "two", CL_CREATE); append_message(&b, &two);
    transfer(&b, &a);

    sqlite3* db = receiver.topo_sqlite_db;
    struct merkle_sync_sql_request page = {.range_levels=MT_MAX_LEVEL, .capacity=CL_HEAD_SIZE + 2};
    strcpy(page.ns, TEST_CHANNEL);
    assert(!jl_begin_write(db, TEST_CHANNEL, &page.pull));
    assert(!jl_get_range(&a, &page) && page.more && page.length == page.capacity);
    page.range_levels--;
    page.prefix = merkle_sync_level_prefix(cl_read64(page.next.bytes), 1) ^ (UINT64_C(1) << 63);
    assert(stage(&receiver, &page) == MT_ERR_DATA);
    page.range_levels++; page.prefix = 0;
    assert(!stage(&receiver, &page));
    page.after_valid = 1; page.after = page.next;
    assert(stage(&receiver, &page) == MT_ERR_DATA);
    assert(!jl_get_range(&a, &page) && !page.more && page.length == page.capacity);
    assert(!stage(&receiver, &page) && commit(&receiver, page.pull) == MT_APPLY_PENDING);
    struct merkle_sync_sql_request r = {.action=MT_SQL_SERVE_DEPENDENCY, .capacity=MT_PAGE_SIZE - MS_HEADER};
    strcpy(r.ns, TEST_CHANNEL);
    r.fetch = *jl_dependency(page.pull);
    assert(r.fetch.length == 1 + 2 * CL_TAIL_RANGE_SIZE);
    /* Даже целое число диапазонов за границей буфера нужно отклонить до чтения полей. */
    r.fetch.length = 1 + (JL_MAX_RANGES + 1) * CL_TAIL_RANGE_SIZE;
    assert(jl_dependency_work(&a, &r) && r.result == MT_ERR_PROTOCOL);
    r.fetch = *jl_dependency(page.pull);
    r.fetch.length--;
    assert(jl_dependency_work(&a, &r) && r.result == MT_ERR_PROTOCOL);
    r.fetch.length++;
    uint8_t* second = r.fetch.data + 1 + CL_TAIL_RANGE_SIZE;
    cl_write64(second + JL_UPTO, 2);
    assert(jl_dependency_work(&a, &r) && r.result == MT_ERR_PROTOCOL);
    cl_write64(second + JL_ANCHOR, UINT64_MAX);
    assert(jl_dependency_work(&a, &r) && r.result == MT_ERR_PROTOCOL);
    cl_write64(second + JL_UPTO, 1);
    cl_write64(second + JL_ANCHOR, 1);
    second[JL_HASH] ^= 1;
    assert(jl_dependency_work(&a, &r) && r.result == MT_ERR_STALE);
    second[JL_HASH] ^= 1;
    assert(!jl_dependency_work(&a, &r));
    size_t first_end = 3 + r.data[1] * 256u + r.data[2];
    assert(first_end < r.length);
    r.action = MT_SQL_APPLY_DEPENDENCY; r.pull = page.pull;
    size_t full = r.length;
    r.length = first_end + 1; /* Оборвали длину первого блока следующего автора. */
    assert(jl_dependency_work(&receiver, &r) && r.result == MT_ERR_DATA);
    assert(!number(db, "SELECT count(*) FROM member_log"));
    r.length = full + 1; /* Лишние данные после всех диапазонов. */
    assert(jl_dependency_work(&receiver, &r) && r.result == MT_ERR_DATA);
    assert(!number(db, "SELECT count(*) FROM member_log"));
    r.length = full;
    r.data[first_end + 2 + MEMBER_LOG_MEMBER_OFFSET] ^= 1;
    assert(jl_dependency_work(&receiver, &r) && r.result == MT_ERR_DATA);
    assert(!number(db, "SELECT count(*) FROM member_log") && !number(db, "SELECT count(*) FROM chat_heads"));
    r.action = MT_SQL_SERVE_DEPENDENCY; r.capacity = first_end; r.changes = 0;
    assert(!jl_dependency_work(&a, &r) && r.length == first_end);
    r.action = MT_SQL_APPLY_DEPENDENCY;
    assert(!jl_dependency_work(&receiver, &r) && number(db, "SELECT count(*) FROM member_log") == 1);
    assert(commit(&receiver, page.pull) == MT_APPLY_PENDING);
    r.fetch = *jl_dependency(page.pull);
    assert(r.fetch.length == 1 + CL_TAIL_RANGE_SIZE);
    r.action = MT_SQL_SERVE_DEPENDENCY; r.capacity = MT_PAGE_SIZE - MS_HEADER;
    assert(!jl_dependency_work(&a, &r));
    r.action = MT_SQL_APPLY_DEPENDENCY;
    assert(!jl_dependency_work(&receiver, &r) && !commit(&receiver, page.pull));
    assert(number(db, "SELECT count(*) FROM chat_messages") == 2);
    abort_pull(&receiver, page.pull);
    dispose(&a); dispose(&b); dispose(&receiver);
    puts("PASS CHAT ranges: two pages, cursor and prefix, stale anchor, rollback, bounded reply and resume");
}

static void feedback(struct UTUN_INSTANCE* inst, const uint8_t message[32], const char* emoji, uint64_t expected) {
    struct member_sync_write_context ctx = {.self = inst->node_id, .now = 300000};
    memcpy(ctx.private_key, inst->my_ed25519_privkey, 32);
    memcpy(ctx.public_key, inst->my_ed25519_pubkey, 32);
    struct chat_feedback_record r = {.kind = CHAT_FEEDBACK_REACTION, .data_len = strlen(emoji)};
    memcpy(r.message_id, message, 32);
    memcpy(r.author_ed, inst->my_ed25519_pubkey, 32);
    if (r.data_len) {
        r.data_len = 2;
        r.data[0] = 1;
        r.data[1] = 0;
    }
    sql(inst->topo_sqlite_db, "BEGIN IMMEDIATE");
    assert(!chat_log_feedback(inst->topo_sqlite_db, &ctx, TEST_CHANNEL, &r, NULL));
    assert(!member_log_commit(inst->topo_sqlite_db) && r.ver == expected);
}

static void incremental_updates(struct UASYNC* ua) {
    struct UTUN_INSTANCE source, receiver;
    setup(&source, ua); setup(&receiver, ua);
    seed(&source, &source); seed(&receiver, &source); seed(&receiver, &receiver);
    sqlite3 *left = source.topo_sqlite_db, *right = receiver.topo_sqlite_db;
    struct db_sync_record r = {0}, other = {0};
    struct journal_trace trace;
    message(&receiver, &other, "unrelated", CL_CREATE); append_message(&receiver, &other);
    trace_start(left, &trace);
    message(&source, &r, "body", CL_CREATE); append_message(&source, &r);
    message(&source, &r, "edit", CL_EDIT); append_message(&source, &r);
    trace_stop(left);
    assert(trace.heads == 2 && trace.scopes == 2 && !trace.replay && !trace.clear_inventory);

    trace_start(right, &trace);
    transfer(&source, &receiver);
    trace_stop(right);
    assert(trace.heads == 2 && trace.scopes == 2 && !trace.replay && !trace.clear_inventory);
    assert(number(right, "SELECT updated AND initial FROM chat_effects WHERE version=2") == 1);
    assert(number(right, "SELECT count(*) FROM chat_history" " WHERE json_extract(data,'$.d')='unrelated'") == 1);

    feedback(&source, r.message_id, "ok", 3);
    struct net_job push = {.type=CHAT_LOG_PUSH, .size=MEMBER_LOG_WIRE_MAX};
    strcpy(push.group, TEST_CHANNEL);
    assert(member_log_get(left, TEST_CHANNEL, source.my_ed25519_pubkey, 3, push.input, &push.size) == 1);
    sql(right, "CREATE TEMP TRIGGER fail_head BEFORE UPDATE ON main.chat_heads BEGIN SELECT RAISE(ABORT,'test head write'); END");
    sql(right, "BEGIN IMMEDIATE");
    assert(net_work(right, &push) && !push.changes);
    sql(right, "ROLLBACK");
    assert(number(right, "SELECT max(seq) FROM member_log") == 2 && !number(right, "SELECT count(*) FROM chat_reactions"));
    sql(right, "DROP TRIGGER fail_head");

    trace_start(right, &trace);
    sql(right, "BEGIN IMMEDIATE");
    assert(!net_work(right, &push) && push.changes == CL_CHANGE_BLOCK);
    assert(!net_work(right, &push) && !push.changes);
    sql(right, "COMMIT");
    trace_stop(right);
    assert(trace.heads == 1 && trace.scopes == 0 && !trace.replay && !trace.clear_inventory);
    assert(number(right, "SELECT seq FROM chat_reactions") == 3);
    assert_full_rebuild_matches(right);
    dispose(&source); dispose(&receiver);
    puts("PASS CHAT incremental history: local, PUSH, and tail update only affected paths; rollback and full replay agree");
}

static void ack_framing(void) {
    uint8_t ack[41] = {0};
    assert(!journal_ack_valid(ack, 40));
    cl_write64(ack + 32, (uint64_t)INT64_MAX + 1);
    assert(!journal_ack_valid(ack, 40));
    cl_write64(ack + 32, INT64_MAX);
    assert(journal_ack_valid(ack, 40) && !journal_ack_valid(ack, 39) && !journal_ack_valid(ack, 41));
}
static unsigned history_events;
static uint8_t feedback_message[32];
static unsigned feedback_events;
static void feedback_event(struct UTUN_INSTANCE* inst, int type, const uint8_t* data, int size) {
    (void)inst;
    assert(type == CHAT_EVT_FEEDBACK_CHANGED && size == 98 && data[0] == 64 && data[97] == CHAT_FEEDBACK_REACTION);
    assert(!memcmp(data + 1, TEST_CHANNEL, 64) && !memcmp(data + 65, feedback_message, 32));
    feedback_events++;
}
static void message_and_feedback_checks(struct UASYNC* ua) {
    struct UTUN_INSTANCE a, b;
    setup(&a, ua); setup(&b, ua);
    seed(&a, &a); seed(&b, &a);
    sqlite3* db = a.topo_sqlite_db;
    struct db_sync_record r = {0};
    message(&a, &r, "original", CL_CREATE);
    r.data = "{\"ct\":\"text/plain\",\"d\":\"original\"}";
    r.size = strlen(r.data);
    append_message(&a, &r);
    const char* edits[] = {"{\"ct\":\"text/plain\"}", "{\"ct\":\"text/plain\",\"d\":{}}",
        "{\"ct\":\"text/plain\",\"d\":\"edited\",\"extra\":true}"};
    sql(db, "BEGIN IMMEDIATE");
    for (unsigned i = 0; i < sizeof(edits) / sizeof(*edits); i++) {
        uint8_t body[128] = {CL_EDIT}, wire[MEMBER_LOG_WIRE_MAX];
        size_t size = sizeof(wire), bytes = strlen(edits[i]);
        int added;
        struct member_log_record block;
        cl_write64(body + 1, r.timestamp);
        memcpy(body + 9, r.revision.nonce, 16);
        memcpy(body + 25, r.revision.generation, 32);
        memcpy(body + 57, edits[i], bytes);
        assert(!member_log_make(db, TEST_CHANNEL, a.my_ed25519_pubkey, 200000 + i, r.message_id, r.revision.generation,
            body, 57 + bytes, a.my_ed25519_privkey, &block));
        assert(!member_log_encode(&block, wire, &size));
        int valid = i == 2;
        assert(cl_accept(db, TEST_CHANNEL, wire, size, 1, &added) == (valid ? 0 : -SQLITE_MISMATCH) && added == valid);
    }
    sql(db, "COMMIT");
    feedback(&a, r.message_id, "ok", 3);
    feedback(&a, r.message_id, "", 4);
    transfer(&a, &b);
    assert(number(b.topo_sqlite_db, "SELECT ver FROM chat_history") == 1);
    assert(number(b.topo_sqlite_db, "SELECT json_extract(data,'$.d')='original' FROM chat_history") == 1);
    memcpy(feedback_message, r.message_id, 32);
    chat_event_set_handler(&b, feedback_event);
    for (uint64_t seq = 3; seq <= 4; seq++) {
        uint8_t wire[MEMBER_LOG_WIRE_MAX];
        size_t size = sizeof(wire);
        assert(member_log_get(db, TEST_CHANNEL, a.my_ed25519_pubkey, seq, wire, &size) == 1);
        publish_block(&b, TEST_CHANNEL, wire, size);
        assert(feedback_events == seq - 2);
    }
    dispose(&a); dispose(&b);
    puts("PASS CHAT message validation: reject malformed edit, retain unapplied valid edit, notify reaction and cancellation");
}

static void colliding_projections(struct UASYNC* ua) {
    struct UTUN_INSTANCE a, b, receiver;
    setup(&a, ua); setup(&b, ua); setup(&receiver, ua);
    seed(&a, &a); seed(&b, &b);
    seed(&receiver, &a); seed(&receiver, &b);
    sql(receiver.topo_sqlite_db, "UPDATE peers_" TEST_CHANNEL " SET node_id=17 WHERE record_state=0");
    struct db_sync_record r = {0};
    message(&a, &r, "two authors", CL_CREATE);
    append_message(&a, &r);
    feedback(&a, r.message_id, "ok", 2);
    feedback(&b, r.message_id, "ok", 1);
    transfer(&a, &receiver);
    transfer(&b, &receiver);
    sqlite3* db = receiver.topo_sqlite_db;
    assert(number(db, "SELECT count(*) FROM member_chains") == 2);
    assert(number(db, "SELECT count(DISTINCT author_ed) FROM chat_reactions" "") == 2);
    char projected[192];
    snprintf(projected, sizeof(projected), "SELECT count(*) FROM chat_history" " WHERE accepted_key=x'%s'",
        sc_public_key_hex(r.author_ed, (char[65]){0}));
    assert(number(db, projected) == 1);
    dispose(&a); dispose(&b); dispose(&receiver);
    puts("PASS CHAT journal: full signing keys keep independent chains and reactions despite a colliding local projection");
}

static void deleted_attachment_history(struct UASYNC* ua) {
    struct UTUN_INSTANCE a, b; setup(&a, ua); setup(&b, ua); seed(&a, &a); seed(&b, &a);
    uint8_t blocks[16] = {1}, signatures[64] = {0};
    struct media_index_result file = {.media_id={2}, .content_hash={3}, .file_size=1, .block_size=1,
        .num_blocks=1, .block_ids=blocks, .block_sigs=signatures};
    char* body = attachment_manifest_format("file", 4, &file, 0, 0, 0); assert(body);
    struct strbuf json = {0};
    assert(strbuf_addf(&json, "{\"n\":%llu,\"ch\":\"" TEST_CHANNEL "\",\"ct\":\"application/octet-stream\",\"d\":",
        (unsigned long long)a.node_id) >= 0 && !strbuf_add_json_string(&json, body) && strbuf_addf(&json, "}") >= 0);
    struct db_sync_record r = {.author=a.node_id, .timestamp=100, .action=CL_CREATE,
        .data=strbuf_str(&json), .size=json.len};
    r.revision.nonce[0] = 8;
    assert(!admin_state_chat_grant(a.topo_sqlite_db, TEST_CHANNEL, a.my_ed25519_pubkey, ADMIN_CHAT_WRITE, r.revision.generation));
    append_message(&a, &r); assert(attachment_store_public_read(a.topo_sqlite_db, TEST_CHANNEL, file.media_id) == 1);
    char tombstone[256];
    snprintf(tombstone, sizeof(tombstone), "{\"n\":%llu,\"ch\":\"" TEST_CHANNEL "\",\"ct\":\"text/plain\",\"d\":\"\",\"deleted\":1}",
        (unsigned long long)a.node_id);
    r.action = CL_DELETE; r.data = tombstone; r.size = strlen(tombstone); r.revision.edited_at = 200; append_message(&a, &r);
    transfer(&a, &b);
    sqlite3* db = b.topo_sqlite_db;
    assert(number(db, "SELECT count(*) FROM attachment_refs WHERE released=1") == 1);
    assert(attachment_store_public_read(db, TEST_CHANNEL, file.media_id) == 1);
    sql(db, "BEGIN IMMEDIATE;DELETE FROM attachment_refs;DELETE FROM attachment_objects");
    assert(!chat_log_rebuild(db, TEST_CHANNEL)); sql(db, "COMMIT");
    assert(number(db, "SELECT count(*) FROM attachment_refs WHERE released=1") == 1);
    assert(attachment_store_public_read(db, TEST_CHANNEL, file.media_id) == 1);
    assert(number(db, "SELECT json_extract(data,'$.deleted') FROM chat_history" "") == 1);
    strbuf_free(&json); u_free(body);

    /* Описание уже зарегистрированного объекта неизменно, даже если сообщение с другим описанием корректно. */
    file.content_hash[0] = 4;
    body = attachment_manifest_format("other", 5, &file, 0, 0, 0); assert(body);
    json = (struct strbuf){0};
    assert(strbuf_addf(&json, "{\"ct\":\"application/octet-stream\",\"d\":") >= 0 &&
        !strbuf_add_json_string(&json, body) && strbuf_addf(&json, "}") >= 0);
    r.action = CL_CREATE; r.data = strbuf_str(&json); r.size = json.len;
    r.revision.nonce[0] = 9; r.revision.edited_at = 0; r.timestamp = 300;
    append_message(&a, &r); transfer(&a, &b);
    assert(number(db, "SELECT count(*) FROM member_log") == 3);
    assert(number(db, "SELECT count(*) FROM chat_history") == 2);
    assert(number(db, "SELECT count(*) FROM attachment_refs") == 1);
    assert(number(db, "SELECT count(*) FROM attachment_objects WHERE substr(hash,1,1)=x'03'") == 1);
    strbuf_free(&json); u_free(body); dispose(&a); dispose(&b);
    puts("PASS CHAT attachment history: CREATE/DELETE sync and startup rebuild retain publication proof with released reference");
}

/* Принимающий SQL-путь PUSH и Merkle должны одинаково отличать ошибку записи от ошибки проекции. */
static void record_validation(struct UASYNC* ua) {
    struct UTUN_INSTANCE source, live, pull;
    setup(&source, ua); setup(&live, ua); setup(&pull, ua);
    seed(&source, &source); seed(&live, &source); seed(&pull, &source);
    sqlite3 *db = source.topo_sqlite_db, *live_db = live.topo_sqlite_db;
    struct db_sync_record record = {.timestamp = 100, .action = CL_CREATE};
    memcpy(record.author_ed, source.my_ed25519_pubkey, 32);
    assert(!admin_state_chat_grant(db, TEST_CHANNEL, record.author_ed, ADMIN_CHAT_WRITE, record.revision.generation));
    record.revision.nonce[0] = 1;
    assert(!db_sync_message_id(record.timestamp, record.author_ed, &record.revision, record.message_id));
    uint8_t body[57 + DB_SYNC_MESSAGE_MAX] = {CL_CREATE};
    cl_write64(body + 1, record.timestamp);
    memcpy(body + 9, record.revision.nonce, 16);
    memcpy(body + 25, record.revision.generation, 32);
    const char* data[] = {"{}", "{\"ct\":\"application/octet-stream\",\"d\":\"unrecognized manifest\"}"};
    struct net_job packet = {.type = CHAT_LOG_PUSH};
    strcpy(packet.group, TEST_CHANNEL);
    uint8_t root[32], unchanged[32];
    assert(!merkle_sync_read_hash(&live, MT_DATA_CHAT_LOG, TEST_CHANNEL, 0, 0, root));
    for (unsigned i = 0; i < 2; i++) {
        struct member_log_record block;
        size_t bytes = strlen(data[i]); memcpy(body + 57, data[i], bytes);
        sql(db, "BEGIN IMMEDIATE");
        assert(!member_log_make(db, TEST_CHANNEL, record.author_ed, record.timestamp * 1000, record.message_id, record.revision.generation,
            body, 57 + bytes, source.my_ed25519_privkey, &block));
        packet.size = sizeof(packet.input); assert(!member_log_encode(&block, packet.input, &packet.size));
        if (i) {
            assert(!cl_accept(db, TEST_CHANNEL, packet.input, packet.size, 0, NULL));
            sql(db, "COMMIT");
        } else sql(db, "ROLLBACK");
        sql(live_db, "BEGIN IMMEDIATE");
        int rc = net_work(live_db, &packet);
        assert(rc == (i ? SQLITE_OK : SQLITE_MISMATCH) && !packet.reply && packet.changes == (i ? CL_CHANGE_BLOCK : 0));
        sql(live_db, "COMMIT");
        assert(number(live_db, "SELECT count(*) FROM member_log") == i);
        assert(!number(live_db, "SELECT count(*) FROM chat_history"));
        if (!i) assert(!merkle_sync_read_hash(&live, MT_DATA_CHAT_LOG, TEST_CHANNEL, 0, 0, unchanged) && !memcmp(root, unchanged, 32));
    }
    memset(&record, 0, sizeof(record)); message(&source, &record, "next valid message", CL_CREATE); append_message(&source, &record);
    packet.size = sizeof(packet.input);
    assert(member_log_get(db, TEST_CHANNEL, source.my_ed25519_pubkey, 2, packet.input, &packet.size) == 1);
    sql(live_db, "BEGIN IMMEDIATE"); assert(!net_work(live_db, &packet) && packet.reply == CHAT_LOG_ACK); sql(live_db, "COMMIT");
    transfer(&source, &pull);
    assert(!merkle_sync_read_hash(&source, MT_DATA_CHAT_LOG, TEST_CHANNEL, 0, 0, root));
    struct UTUN_INSTANCE* replicas[] = {&live, &pull};
    for (unsigned i = 0; i < 2; i++) {
        struct UTUN_INSTANCE* replica = replicas[i];
        assert(!merkle_sync_read_hash(replica, MT_DATA_CHAT_LOG, TEST_CHANNEL, 0, 0, unchanged) && !memcmp(root, unchanged, 32));
        char path[768]; snprintf(path, sizeof(path), "%s", sqlite3_db_filename(replica->topo_sqlite_db, "main"));
        assert(!sqlite3_close(replica->topo_sqlite_db) && !sqlite3_open(path, &replica->topo_sqlite_db));
        sqlite3* rebuilt = replica->topo_sqlite_db;
        sql(rebuilt, "BEGIN IMMEDIATE;DELETE FROM chat_messages");
        assert(!chat_log_rebuild(rebuilt, TEST_CHANNEL)); sql(rebuilt, "COMMIT");
        assert(number(rebuilt, "SELECT max(head_seq) FROM member_chains") == 2);
        assert(number(rebuilt, "SELECT count(*) FROM chat_history") == 1);
        assert(number(rebuilt, "SELECT ver FROM chat_history") == 2);
        assert(!merkle_sync_read_hash(replica, MT_DATA_CHAT_LOG, TEST_CHANNEL, 0, 0, unchanged) && !memcmp(root, unchanged, 32));
    }
    dispose(&source); dispose(&live); dispose(&pull);
    puts("PASS CHAT validation: reject malformed action, retain unprojected manifest, continue and rebuild PUSH/Merkle history");
}

static int fork_proof_matches(sqlite3* db, const uint8_t author[32], uint64_t seq, const uint8_t first[32], const uint8_t second[32]) {
    uint8_t hashes[64];
    uint64_t fault = 0;
    int found = member_log_fault_hashes(db, TEST_CHANNEL, author, &fault, hashes);
    if (memcmp(first, second, 32) > 0) { const uint8_t* tmp = first; first = second; second = tmp; }
    return found == 1 && fault == seq && !memcmp(hashes, first, 32) && !memcmp(hashes + 32, second, 32);
}

struct fork_variant {
    uint8_t wire[MEMBER_LOG_WIRE_MAX];
    uint8_t hash[32];
    size_t size;
};
static int variant_cmp(const void* a, const void* b) {
    const struct fork_variant* left = a;
    const struct fork_variant* right = b;
    return memcmp(left->hash, right->hash, 32);
}
static void fork_variants(struct UTUN_INSTANCE* a, struct fork_variant* variants, unsigned count, uint64_t seq) {
    uint8_t body[] = {CL_FEEDBACK, CHAT_FEEDBACK_REACTION, 1, 0}, scope[32] = {1}, grant[32];
    assert(!admin_state_chat_grant(a->topo_sqlite_db, TEST_CHANNEL, a->my_ed25519_pubkey, ADMIN_CHAT_WRITE, grant));
    for (unsigned i = 0; i < count; i++) {
        struct member_log_record block;
        variants[i].size = sizeof(variants[i].wire);
        assert(!member_log_make(a->topo_sqlite_db, TEST_CHANNEL, a->my_ed25519_pubkey, seq * 1000000 + i, scope, grant, body,
            sizeof(body), a->my_ed25519_privkey, &block) && block.seq == seq);
        assert(!member_log_encode(&block, variants[i].wire, &variants[i].size));
        memcpy(variants[i].hash, block.hash, 32);
    }
    qsort(variants, count, sizeof(*variants), variant_cmp);
}

static char own_notice[2048];
static void own_event(struct UTUN_INSTANCE* inst, int type, const uint8_t* bytes, int size) {
    (void)inst;
    if (type != CHAT_EVT_OWN_REVIEW) return;
    assert(size > 0 && (size_t)size < sizeof(own_notice));
    memcpy(own_notice, bytes, size);
    own_notice[size] = '\0';
}

static void own_decision(struct UTUN_INSTANCE* inst, int action) {
    struct chat_review_request* request = u_calloc(1, sizeof(*request));
    assert(request);
    request->inst = inst;
    request->action = action;
    strcpy(request->channel, TEST_CHANNEL);
    request->first = request->last = 2;
    chat_recovery_trampoline(request);
}

/* У источника может быть только префикс, верное продолжение или другая подписанная ветвь. */
static void own_checkpoint(struct UASYNC* ua) {
    struct UTUN_INSTANCE a;
    setup(&a, ua);
    seed(&a, &a);
    sqlite3* db = a.topo_sqlite_db;
    const uint8_t* key = a.my_ed25519_pubkey;
    struct fork_variant first, branches[2], third;
    int changes, status;
    sql(db, "BEGIN IMMEDIATE");
    fork_variants(&a, &first, 1, 1);
    assert(!cl_accept(db, TEST_CHANNEL, first.wire, first.size, 1, &changes));
    fork_variants(&a, branches, 2, 2);
    char* fixture = sqlite3_mprintf("INSERT INTO local_identity(id,name,x25519_pubkey,ed25519_pubkey) VALUES(1,'self',zeroblob(32),x'%s');"
        "INSERT INTO chat_own_checkpoint(member_id,group_id,seq,hash,confirmed) SELECT member_id,group_id,2,x'%s',2 FROM member_chains",
        sc_public_key_hex(key, (char[65]){0}), sc_public_key_hex(branches[0].hash, (char[65]){0}));
    sql(db, fixture);
    sqlite3_free(fixture);
    assert(!chat_recovery_checkpoint(db, TEST_CHANNEL, 0));
    assert(number(db, "SELECT seq FROM chat_own_checkpoint") == 2);
    assert(!chat_recovery_checked(db, TEST_CHANNEL, &status) && status == SQLITE_BUSY_RECOVERY);
    sql(db, "COMMIT");
    char path[768];
    snprintf(path, sizeof(path), "%s", sqlite3_db_filename(db, "main"));
    assert(!sqlite3_close(db) && !sqlite3_open(path, &a.topo_sqlite_db));
    db = a.topo_sqlite_db;
    assert(chat_recovery_write_allowed(db, TEST_CHANNEL, key) == SQLITE_BUSY_RECOVERY);
    a.running = a.chat_content_started = 1;
    chat_event_set_handler(&a, own_event);

    sql(db, "BEGIN IMMEDIATE");
    assert(!cl_accept(db, TEST_CHANNEL, branches[0].wire, branches[0].size, 1, &changes));
    assert(!(changes & CL_CHANGE_REVIEW));
    assert(!chat_recovery_checked(db, TEST_CHANNEL, &status) && !status);
    assert(!chat_recovery_write_allowed(db, TEST_CHANNEL, key));
    assert(!cl_accept(db, TEST_CHANNEL, branches[1].wire, branches[1].size, 1, &changes));
    assert((changes & CL_CHANGE_PROOF) && (changes & CL_CHANGE_REVIEW));
    assert(fork_proof_matches(db, key, 2, branches[0].hash, branches[1].hash));
    assert(!chat_recovery_checked(db, TEST_CHANNEL, &status) && status == SQLITE_AUTH);
    sql(db, "ROLLBACK");
    assert(chat_recovery_write_allowed(db, TEST_CHANNEL, key) == SQLITE_BUSY_RECOVERY);

    sql(db, "BEGIN IMMEDIATE");
    assert(!cl_accept(db, TEST_CHANNEL, branches[1].wire, branches[1].size, 1, &changes));
    fork_variants(&a, &third, 1, 3);
    assert(!cl_accept(db, TEST_CHANNEL, third.wire, third.size, 1, &changes));
    assert(!chat_recovery_checkpoint(db, TEST_CHANNEL, 0));
    assert(number(db, "SELECT seq FROM chat_own_checkpoint") == 2);
    assert(chat_recovery_checked(db, TEST_CHANNEL, &status) == 1 && status == SQLITE_AUTH);
    sql(db, "COMMIT");
    chat_recovery_publish(&a);
    assert(strstr(own_notice, "\"conflict\":true") && strstr(own_notice, "\"first\":\"2\"") && strstr(own_notice, "\"actions\":[]"));
    own_decision(&a, CHAT_REVIEW_CONFIRM);
    assert(strstr(own_notice, "\"state\":\"error\""));
    own_decision(&a, CHAT_REVIEW_KEEP_KEY);
    assert(strstr(own_notice, "\"state\":\"idle\""));
    assert(!chat_recovery_check_key(db, key) && chat_recovery_write_allowed(db, TEST_CHANNEL, key) == SQLITE_AUTH);
    sql(db, "BEGIN IMMEDIATE");
    assert(!chat_recovery_checkpoint(db, TEST_CHANNEL, 1));
    assert(!chat_recovery_checked(db, TEST_CHANNEL, &status) && status == SQLITE_AUTH);
    sql(db, "COMMIT");
    assert(number(db, "SELECT acknowledged FROM chat_own_checkpoint") == 1);
    a.running = a.chat_content_started = 0;
    dispose(&a);
    puts("PASS CHAT own checkpoint: partial, restart, exact hash, rollback, proof, longer divergent branch, persistent group ban");
}

static int keep_test_block(void* context, const struct member_log_record* block) {
    (void)context;
    (void)block;
    return 0;
}

static void long_fork(struct UASYNC* ua) {
    struct UTUN_INSTANCE source, peer;
    setup(&source, ua);
    setup(&peer, ua);
    seed(&source, &source);
    seed(&peer, &source);
    sqlite3 *left = source.topo_sqlite_db, *right = peer.topo_sqlite_db;
    const uint8_t* author = source.my_ed25519_pubkey;
    uint8_t body[] = {CL_FEEDBACK, CHAT_FEEDBACK_REACTION, 1, 0}, scope[32] = {1}, grant[32];
    assert(!admin_state_chat_grant(left, TEST_CHANNEL, author, ADMIN_CHAT_WRITE, grant));
    sql(left, "BEGIN IMMEDIATE");
    sql(right, "BEGIN IMMEDIATE");
    for (uint64_t seq = 1; seq <= 512; seq++) {
        struct member_log_record block;
        assert(!member_log_make(left, TEST_CHANNEL, author, seq, scope, grant, body, sizeof(body), source.my_ed25519_privkey, &block));
        assert(member_log_accept(left, &block, author, keep_test_block, NULL) == 1);
        assert(member_log_accept(right, &block, author, keep_test_block, NULL) == 1);
    }
    struct fork_variant alternatives[2];
    fork_variants(&source, alternatives, 2, 513);
    assert(member_log_accept_wire(left, TEST_CHANNEL, author, alternatives[0].wire, alternatives[0].size, author, keep_test_block, NULL) == 1);
    assert(member_log_accept_wire(right, TEST_CHANNEL, author, alternatives[1].wire, alternatives[1].size, author, keep_test_block, NULL) == 1);
    struct member_log_record tail;
    assert(!member_log_make(left, TEST_CHANNEL, author, 999999999, scope, grant, body, sizeof(body), source.my_ed25519_privkey, &tail));
    assert(member_log_accept(left, &tail, author, keep_test_block, NULL) == 1);
    assert(!cl_reindex_author(left, TEST_CHANNEL, author) && !cl_reindex_author(right, TEST_CHANNEL, author));
    sql(left, "COMMIT");
    sql(right, "COMMIT");

    unsigned positions = 0;
    assert(!transfer_until(&source, &peer, 0, &positions));
    assert(positions == 11 && fork_proof_matches(right, author, 513, alternatives[0].hash, alternatives[1].hash));
    dispose(&source);
    dispose(&peer);
    puts("PASS CHAT long fork: 11 position requests after 512 common signed blocks");
}

static void fork_priorities(struct UASYNC* ua) {
    struct UTUN_INSTANCE a, b;
    setup(&a, ua); setup(&b, ua);
    seed(&a, &a); seed(&b, &a);
    sqlite3 *left = a.topo_sqlite_db, *right = b.topo_sqlite_db;
    const uint8_t* author = a.my_ed25519_pubkey;
    struct fork_variant early[4], late[2];
    int added;
    sql(left, "BEGIN IMMEDIATE");
    fork_variants(&a, early, 4, 1);
    assert(!cl_accept(left, TEST_CHANNEL, early[3].wire, early[3].size, 1, &added) && added == 1);
    fork_variants(&a, late, 2, 2);
    assert(member_log_prove(left, TEST_CHANNEL, author, late[0].wire, late[0].size, late[1].wire, late[1].size) == 1);
    assert(!cl_reindex(left, TEST_CHANNEL));
    sql(left, "COMMIT");
    sql(right, "BEGIN IMMEDIATE");
    assert(member_log_prove(right, TEST_CHANNEL, author, early[3].wire, early[3].size, early[2].wire, early[2].size) == 1);
    assert(!cl_reindex(right, TEST_CHANNEL));
    sql(right, "COMMIT");

    struct journal_trace trace;
    trace_start(left, &trace);
    transfer(&b, &a);
    trace_stop(left);
    assert(!trace.replay && !trace.clear_inventory && !trace.scopes);
    assert(fork_proof_matches(left, author, 1, early[2].hash, early[3].hash));
    sql(left, "BEGIN IMMEDIATE");
    assert(member_log_prove(left, TEST_CHANNEL, author, late[0].wire, late[0].size, late[1].wire, late[1].size) == 0);
    assert(!cl_accept(left, TEST_CHANNEL, early[0].wire, early[0].size, 1, &added) && added == CL_CHANGE_PROOF);
    sql(left, "COMMIT");
    sql(right, "BEGIN IMMEDIATE");
    assert(!cl_accept(right, TEST_CHANNEL, early[1].wire, early[1].size, 1, &added) && added == CL_CHANGE_PROOF);
    sql(right, "COMMIT");
    assert(fork_proof_matches(left, author, 1, early[0].hash, early[2].hash));
    assert(fork_proof_matches(right, author, 1, early[1].hash, early[2].hash));
    struct merkle_sync_sql_request old = {.action=MT_SQL_SERVE_DEPENDENCY, .capacity=MT_PAGE_SIZE - MS_HEADER};
    strcpy(old.ns, TEST_CHANNEL);
    old.fetch.length = CL_PROOF_QUERY_SIZE; old.fetch.data[0] = CL_FETCH_PROOF;
    memcpy(old.fetch.data + 1, author, 32); cl_write64(old.fetch.data + CL_SUBJECT, 1);
    memcpy(old.fetch.data + CL_SUBJECT + 8, early[2].hash, 32); memcpy(old.fetch.data + CL_SUBJECT + 40, early[3].hash, 32);
    old.fetch.data[CL_SUBJECT + 72] = ADMIN_LOG_PROOF_FORK;
    assert(jl_dependency_work(&b, &old) && old.result == MT_ERR_STALE && !old.length);

    trace_start(left, &trace);
    transfer(&b, &a);
    trace_stop(left);
    assert(trace.heads == 1 && !trace.replay && !trace.clear_inventory);
    transfer(&a, &b);
    assert(fork_proof_matches(left, author, 1, early[0].hash, early[1].hash));
    assert(fork_proof_matches(right, author, 1, early[0].hash, early[1].hash));
    struct member_log_head head;
    assert(!member_log_valid_head(left, TEST_CHANNEL, author, &head, NULL) && head.blocked && !head.seq);
    assert(!member_log_valid_head(right, TEST_CHANNEL, author, &head, NULL) && head.blocked && !head.seq);
    uint8_t a_root[32], b_root[32];
    assert(!merkle_sync_read_hash(&a, MT_DATA_CHAT_LOG, TEST_CHANNEL, 0, 0, a_root));
    assert(!merkle_sync_read_hash(&b, MT_DATA_CHAT_LOG, TEST_CHANNEL, 0, 0, b_root) && !memcmp(a_root, b_root, 32));
    dispose(&a); dispose(&b);
    puts("PASS CHAT fork priority: earliest sequence, two lowest hashes, propagation and equal Merkle roots");
}

static void time_proof_merkle(struct UASYNC* ua, uint64_t rollback_us) {
    struct UTUN_INSTANCE source, receiver;
    setup(&source, ua); setup(&receiver, ua);
    seed(&source, &source); seed(&receiver, &source);
    sqlite3 *left = source.topo_sqlite_db, *right = receiver.topo_sqlite_db;
    const uint8_t* author = source.my_ed25519_pubkey;
    const uint8_t message_id[32] = {1}, body[] = {CL_FEEDBACK};
    feedback(&source, message_id, "ok", 1);
    struct member_log_head head;
    assert(!member_log_head(left, TEST_CHANNEL, author, &head) && head.seq == 1 && head.time_us > rollback_us);
    struct member_log_record child;
    uint8_t wire[MEMBER_LOG_WIRE_MAX], hash[32];
    size_t size = sizeof(wire);
    sql(left, "BEGIN IMMEDIATE");
    assert(!member_log_make(left, TEST_CHANNEL, author, head.time_us, message_id, message_id, body, sizeof(body),
        source.my_ed25519_privkey, &child));
    child.time_us = head.time_us - rollback_us;
    assert(!member_log_encode(&child, wire, &size));
    assert(EVP_Digest(wire, size - 64, hash, NULL, EVP_sha256(), NULL) == 1);
    assert(!sc_ed25519_sign(source.my_ed25519_privkey, hash, sizeof(hash), wire + size - 64));
    int changes;
    assert(!cl_accept(left, TEST_CHANNEL, wire, size, 1, &changes) && changes == (CL_CHANGE_PROOF | CL_CHANGE_HISTORY));
    sql(left, "COMMIT");

    transfer(&source, &receiver);
    uint8_t hashes[64], root[32], replica_root[32];
    uint64_t fault;
    int kind;
    assert(member_log_fault_info(right, TEST_CHANNEL, author, &fault, hashes, &kind) == 1 && fault == 2 && kind == ADMIN_LOG_PROOF_TIME);
    assert(!member_log_valid_head(right, TEST_CHANNEL, author, &head, NULL) && head.blocked && head.seq == 1);
    assert(!merkle_sync_read_hash(&source, MT_DATA_CHAT_LOG, TEST_CHANNEL, 0, 0, root));
    assert(!merkle_sync_read_hash(&receiver, MT_DATA_CHAT_LOG, TEST_CHANNEL, 0, 0, replica_root) && !memcmp(root, replica_root, 32));
    dispose(&source); dispose(&receiver);
    printf("PASS CHAT time proof: %s timestamp, Merkle propagation and retained valid prefix\n", rollback_us ? "decreasing" : "equal");
}

/* При разной длине журналов узел должен заморозить цепочку и передать доказательство дальше. */
static int unequal_fork(struct UASYNC* ua, struct UTUN_INSTANCE* source, const uint8_t* alternate, size_t size) {
    struct UTUN_INSTANCE shorter;
    setup(&shorter, ua);
    seed(&shorter, source);
    sqlite3* db = shorter.topo_sqlite_db;
    const uint8_t* author = source->my_ed25519_pubkey;
    struct member_log_head head;
    struct member_log_record original, fork;
    uint8_t original_wire[MEMBER_LOG_WIRE_MAX];
    size_t original_size = sizeof(original_wire);
    assert(!member_log_head(source->topo_sqlite_db, TEST_CHANNEL, author, &head) && head.seq == 4);
    assert(member_log_get(source->topo_sqlite_db, TEST_CHANNEL, author, 3, original_wire, &original_size) == 1);
    assert(!member_log_decode_group(db, TEST_CHANNEL, original_wire, original_size, author, &original) && original.seq == 3);
    assert(!member_log_decode_group(db, TEST_CHANNEL, alternate, size, author, &fork) && fork.seq == 3);
    assert(memcmp(original.hash, fork.hash, 32));
    sql(db, "BEGIN IMMEDIATE");
    for (uint64_t seq = 1; seq <= 2; seq++) {
        uint8_t wire[MEMBER_LOG_WIRE_MAX];
        size_t bytes = sizeof(wire);
        int added;
        assert(member_log_get(source->topo_sqlite_db, TEST_CHANNEL, author, seq, wire, &bytes) == 1);
        assert(!cl_accept(db, TEST_CHANNEL, wire, bytes, 1, &added) && added == 1);
    }
    int added;
    assert(!cl_accept(db, TEST_CHANNEL, alternate, size, 1, &added) && added == 1);
    sql(db, "COMMIT");
    int first = transfer_until(source, &shorter, 0, NULL);
    int second = first ? transfer_until(source, &shorter, 0, NULL) : first;
    uint64_t fault;
    assert(!member_log_valid_head(db, TEST_CHANNEL, author, &head, &fault));
    sqlite3_int64 visible = number(db, "SELECT coalesce(max(ver),0) FROM chat_history");
    int proof = fork_proof_matches(db, author, 3, original.hash, fork.hash), forwarded = 0;
    if (proof) {
        struct UTUN_INSTANCE third;
        setup(&third, ua);
        seed(&third, source);
        struct member_log_head third_head;
        int transferred = transfer_until(&shorter, &third, 0, NULL);
        assert(!member_log_valid_head(third.topo_sqlite_db, TEST_CHANNEL, author, &third_head, NULL));
        forwarded = !transferred && third_head.blocked && third_head.seq == 2 &&
            fork_proof_matches(third.topo_sqlite_db, author, 3, original.hash, fork.hash);
        dispose(&third);
    }
    int ok = !second && head.blocked && fault == 3 && head.seq == 2 && visible == 1 && proof && forwarded;
    fprintf(ok ? stdout : stderr,
        "%s CHAT unequal fork: first=%d second=%d fault=%llu frozen=%d safe_head=%llu message_ver=%lld proof=%d forwarded=%d\n",
        ok ? "PASS" : "FAIL", first, second, (unsigned long long)fault, head.blocked, (unsigned long long)head.seq, (long long)visible, proof, forwarded);
    dispose(&shorter);
    return !ok;
}

/* Прерываем при первом запросе цепочки среза и начинаем новый pull с Merkle-сверки. */
static void invitation_audit(struct UASYNC* ua) {
    struct UTUN_INSTANCE member, replica;
    setup(&member, ua); setup(&replica, ua);
    member.group_started = 1;
    sql(member.topo_sqlite_db, "CREATE TRIGGER audit_fault BEFORE INSERT ON member_log BEGIN SELECT RAISE(ABORT,'audit unavailable'); END");
    seed(&member, &member); seed(&replica, &member);
    assert(topo_node_sqlite_member_allowed(member.topo_sqlite_db, TEST_CHANNEL, member.node_id));
    assert(number(member.topo_sqlite_db, "SELECT count(*) FROM member_log") == 0);
    sql(member.topo_sqlite_db, "DROP TRIGGER audit_fault");
    member_sync_audit_invitation(&member, TEST_CHANNEL, NULL);
    member_sync_audit_invitation(&member, TEST_CHANNEL, NULL);
    uint8_t wire[MEMBER_LOG_WIRE_MAX], group_ed[32], gx[32], join[64], json[MEMBER_SIGN_MSG_SIZE];
    size_t size = sizeof(wire); struct member_log_record block;
    assert(member_log_get(member.topo_sqlite_db, TEST_CHANNEL, member.my_ed25519_pubkey, 1, wire, &size) == 1);
    assert(!member_log_decode(wire, size, member.my_ed25519_pubkey, &block));
    assert(block.body_size > MEMBER_LOG_INVITATION_PREFIX && block.body[0] == MEMBER_LOG_INVITATION);
    assert(!topo_node_sqlite_channel_get(member.topo_sqlite_db, TEST_CHANNEL, NULL, 0, NULL, gx, group_ed, NULL));
    assert(!memcmp(block.body + 1, group_ed, 32));
    uint64_t stamp;
    assert(!topo_node_sqlite_member_get_join(member.topo_sqlite_db, TEST_CHANNEL, member.my_ed25519_pubkey, join, &stamp));
    int n = member_sync_build_sign_msg(TEST_CHANNEL, 0, member.my_keys.public_key, member.my_ed25519_pubkey,
        TEST_JOIN_ID(gx, group_ed, member.my_ed25519_pubkey, member.my_keys.public_key), stamp, json, sizeof(json));
    assert(n > 0 && block.body_size == MEMBER_LOG_INVITATION_PREFIX + (size_t)n && !memcmp(json, block.body + MEMBER_LOG_INVITATION_PREFIX, n));
    assert(!sc_ed25519_verify(group_ed, json, n, block.body + 33));
    uint8_t roots[2][32]; assert(!merkle_sync_read_hash(&member, MT_DATA_MEMBERS, TEST_CHANNEL, 0, 0, roots[0]));
    uint8_t envelope[MEMBER_LOG_INVITATION_PREFIX + MEMBER_SIGN_MSG_SIZE] = {MEMBER_LOG_INVITATION}, sig[2][64];
    memcpy(envelope + 1, group_ed, 32);
    for (unsigned i = 0; i < 2; i++) {
        n = member_sync_build_sign_msg(TEST_CHANNEL, 0, member.my_keys.public_key, member.my_ed25519_pubkey,
            TEST_JOIN_ID(gx, group_ed, member.my_ed25519_pubkey, member.my_keys.public_key), stamp+1+i,
            envelope + MEMBER_LOG_INVITATION_PREFIX, MEMBER_SIGN_MSG_SIZE);
        assert(n > 0 && !sc_ed25519_sign(group_private, envelope + MEMBER_LOG_INVITATION_PREFIX, n, sig[i]));
    }
    /* Второе приглашение гарантированно проиграет. Оба журналируются ровно один раз. */
    unsigned first = memcmp(sig[0], sig[1], 64) < 0 ? 0 : 1;
    for (unsigned pass = 0; pass < 4; pass++) {
        unsigned i = first ^ (pass & 1);
        assert(member_sync_put(&member, TEST_CHANNEL, member.my_keys.public_key, member.my_ed25519_pubkey, join,
            stamp+1+i, NULL, 0, NULL, NULL, NULL, 0, 0, sig[i]) >= 0);
    }
    assert(number(member.topo_sqlite_db, "SELECT count(*) FROM member_log WHERE substr(body,1,1)=x'05'") == 3);
    assert(!merkle_sync_read_hash(&member, MT_DATA_MEMBERS, TEST_CHANNEL, 0, 0, roots[1]));
    assert((memcmp(sig[first], block.body + 33, 64) < 0) == !!memcmp(roots[0], roots[1], 32));
    transfer(&member, &replica);
    assert(number(replica.topo_sqlite_db, "SELECT count(*) FROM member_log WHERE substr(body,1,1)=x'05'") == 3);
    assert(number(replica.topo_sqlite_db, "SELECT count(*) FROM chat_history" "") == 0);
    dispose(&member); dispose(&replica);
}
static void canonical_history_scope(struct UASYNC* ua) {
    struct UTUN_INSTANCE source, replica;
    setup(&source, ua); setup_channel(&replica, ua, TEST_CHANNEL);
    seed(&source, &source);
    seed(&replica, &source);
    struct db_sync_record record = {0};
    message(&source, &record, "same group", CL_CREATE);
    append_message(&source, &record);
    uint8_t wire[MEMBER_LOG_WIRE_MAX]; size_t size = sizeof(wire);
    assert(member_log_get(source.topo_sqlite_db, TEST_CHANNEL, source.my_ed25519_pubkey, 1, wire, &size) == 1);
    sqlite3* db = replica.topo_sqlite_db;
    int added = 0;
    sql(db, "BEGIN IMMEDIATE");
    assert(!cl_accept(db, TEST_CHANNEL, wire, size, 1, &added) && added == 1);
    sql(db, "COMMIT");
    assert(chat_log_message_check(db, TEST_CHANNEL, &record) == 1);
    assert(number(db, "SELECT count(*) FROM chat_history" " WHERE json_extract(data,'$.d')='same group'") == 1);
    dispose(&source); dispose(&replica);
    puts("PASS CHAT signed history resolves the same public key on both nodes");
}
static void moderation_fork(struct UASYNC* ua) {
    struct UTUN_INSTANCE author;
    setup(&author, ua);
    sqlite3* db = author.topo_sqlite_db;
    assert(test_member_seed(&author, TEST_CHANNEL, author.my_keys.public_key, author.my_ed25519_pubkey,
        author.my_ed25519_privkey, group_private, "{}", NULL, NULL) >= 0);
    uint8_t group[32], group_x[32], join[MEMBER_JOIN_MSG_SIZE], signature[64];
    assert(!sc_hex_to_binary(TEST_CHANNEL, group, 32));
    assert(!sc_identity_public_x("test group", group, group_x));
    assert(member_sync_build_join_msg(group_x, group, author.my_ed25519_pubkey, author.my_keys.public_key,
        join, sizeof(join)) == sizeof(join));
    assert(!sc_ed25519_sign(author.my_ed25519_privkey, join, sizeof(join), signature));
    sql(db, "BEGIN IMMEDIATE");
    assert(!admin_state_create(db, group, group_private, author.my_ed25519_pubkey, signature, 1, "{\"name\":\"journal\"}", NULL));
    uint8_t moderator[32], moderator_seed[32], x[32], secret[32];
    assert(!sc_identity_generate(x, secret, moderator, moderator_seed));
    struct admin_join_consent consent = {.attempt=1};
    struct admin_log_head joined;
    int rights_changed;
    assert(!admin_join_consent_sign(group, group, moderator, moderator_seed, &consent));
    assert(!admin_state_join_write(db, group, group, group_private, moderator, &consent, 2, &joined, &rights_changed) && rights_changed);
    assert(!admin_state_rights_write(db, group, group, group_private, moderator, 3,
        ADMIN_RIGHT_EDIT_MESSAGE | ADMIN_RIGHT_DELETE_MESSAGE, 0, &rights_changed) && rights_changed);
    sql(db, "COMMIT");
    struct db_sync_record message_record = {0};
    message(&author, &message_record, "original", CL_CREATE);
    append_message(&author, &message_record);

    struct admin_log_head genesis, head;
    assert(!admin_log_head(db, group, &genesis));
    head = genesis;
    uint8_t wire[2048];
    char json[180];
    const int actions[] = {ADMIN_LOG_MESSAGE_EDIT, ADMIN_LOG_MESSAGE_DELETE, ADMIN_LOG_GROUP_INFO};
    const uint8_t* seeds[] = {moderator_seed, moderator_seed, group_private};
    for (unsigned i = 0; i < sizeof(actions)/sizeof(actions[0]); i++) {
        if (i == 2) head = genesis;
        struct admin_log_record record = {.seq=head.seq+1,.prev_seq=head.seq,.timestamp=10+i,.action=actions[i]};
        memcpy(record.group, group, 32);
        memcpy(record.signer, i == 2 ? group : moderator, 32);
        memcpy(record.subject, author.my_ed25519_pubkey, 32);
        memcpy(record.prev_signature, head.signature, 64);
        snprintf(json, sizeof(json), "{\"message_id\":\"%s\",\"text\":\"moderated\"}",
            sc_public_key_hex(message_record.message_id, (char[65]){0}));
        if (i == 2) strcpy(json, "{\"name\":\"winning branch\"}");
        record.body = (const uint8_t*)json;
        record.body_size = strlen(json);
        size_t size = sizeof(wire);
        assert(!admin_log_sign(&record, seeds[i], wire, &size));
        struct admin_log_frame frame = {.data=wire,.size=size};
        sql(db, "BEGIN IMMEDIATE");
        int changed;
        assert(!admin_state_update(db, group, head.seq, &frame, 1, &changed) && changed);
        assert(!chat_log_apply_admin(db, TEST_CHANNEL, &changed) && changed);
        sql(db, "COMMIT");
        assert(!admin_log_head(db, group, &head));
        if (i == 0) {
            assert(number(db, "SELECT json_extract(data,'$.d')='moderated' FROM chat_history"));
            message(&author, &message_record, "author edit", CL_EDIT);
            append_message(&author, &message_record);
            assert(number(db, "SELECT json_extract(data,'$.d')='moderated' FROM chat_history"));
        } else if (i == 1) assert(number(db, "SELECT hidden FROM chat_history"));
        else assert(number(db, "SELECT hidden=0 AND json_extract(data,'$.d')='author edit' FROM chat_history"));
    }
    dispose(&author);
    puts("PASS CHAT moderation: author edit, moderator priority, deletion and rollback of the administrative branch");
}

int main(void) {
    debug_config_init();
    debug_set_level(DEBUG_LEVEL_WARN);
    debug_enable_console(1);
    struct UASYNC* ua = uasync_create();
    assert(ua);
    ack_framing();
    own_checkpoint(ua);
    invitation_audit(ua);
    canonical_history_scope(ua);
    struct UTUN_INSTANCE a, b, c;
    setup(&a, ua);
    setup(&b, ua);
    setup(&c, ua);
    seed(&a, &a);
    seed(&b, &a);
    seed(&c, &a);
    sqlite3* db = a.topo_sqlite_db;
    struct db_sync_record r = {0};
    message(&a, &r, "original", CL_CREATE);
    sql(db, "BEGIN IMMEDIATE");
    assert(!chat_log_message(db, TEST_CHANNEL, &r, a.my_ed25519_privkey, NULL));
    sql(db, "ROLLBACK");
    assert(!number(db, "SELECT count(*) FROM member_log") && !number(db, "SELECT count(*) FROM chat_heads"));
    append_message(&a, &r);
    assert(r.revision.ver == 1 && chat_log_message_check(db, TEST_CHANNEL, &r) == 1);
    feedback(&a, r.message_id, "ok", 2);
    transfer(&a, &b);
    transfer(&a, &b);
    assert(number(b.topo_sqlite_db, "SELECT ver FROM chat_history" "") == 1 && number(b.topo_sqlite_db, "SELECT seq FROM chat_reactions" "") == 2);
    message(&a, &r, "edited", CL_EDIT);
    append_message(&a, &r);
    assert(r.revision.ver == 3);
    feedback(&a, r.message_id, "", 4);
    message(&a, &r, "second edit", CL_EDIT);
    append_message(&a, &r);
    transfer(&a, &b);
    assert(number(b.topo_sqlite_db, "SELECT ver FROM chat_history") == 5);
    /* Две подписи seq=5 создаются без изменения сохранённого журнала. */
    uint8_t original[MEMBER_LOG_WIRE_MAX], alternative[MEMBER_LOG_WIRE_MAX], body[57 + DB_SYNC_MESSAGE_MAX], grant[32];
    size_t first_size = sizeof(original), second_size = sizeof(alternative);
    assert(member_log_get(db, TEST_CHANNEL, a.my_ed25519_pubkey, 5, original, &first_size) == 1);
    struct member_log_record fork;
    message(&a, &r, "fork", CL_EDIT);
    body[0] = CL_EDIT;
    cl_write64(body + 1, r.timestamp);
    memcpy(body + 9, r.revision.nonce, 16);
    memcpy(body + 25, r.revision.generation, 32);
    memcpy(body + 57, r.data, r.size);
    sql(db, "BEGIN IMMEDIATE");
    sql(db, "DELETE FROM member_log WHERE seq=5;UPDATE member_chains SET head_seq=4,head_hash=(SELECT block_hash FROM member_log WHERE seq=4)");
    assert(!admin_state_chat_grant(db, TEST_CHANNEL, a.my_ed25519_pubkey, ADMIN_CHAT_EDIT, grant));
    assert(!member_log_make(db, TEST_CHANNEL, a.my_ed25519_pubkey, 900000, r.message_id, grant, body, 57 + r.size, a.my_ed25519_privkey, &fork));
    assert(!member_log_encode(&fork, alternative, &second_size));
    sql(db, "ROLLBACK");
    sql(db, "BEGIN IMMEDIATE");
    int added = 0;
    assert(!cl_accept(db, TEST_CHANNEL, alternative, second_size, 1, &added));
    sql(db, "COMMIT");
    assert(number(db, "SELECT seq FROM member_faults") == 5 && number(db, "SELECT ver FROM chat_history") == 3);
    message(&a, &r, "after compromise", CL_EDIT);
    sql(db, "BEGIN IMMEDIATE");
    assert(chat_log_message(db, TEST_CHANNEL, &r, a.my_ed25519_privkey, NULL));
    sql(db, "ROLLBACK");
    transfer(&a, &b);
    transfer(&b, &c); /* C получает proof прежде отсутствовавшего префикса. */
    assert(number(c.topo_sqlite_db, "SELECT seq FROM member_faults") == 5 && number(c.topo_sqlite_db, "SELECT max(seq) FROM member_log") == 4);
    assert(number(c.topo_sqlite_db, "SELECT ver FROM chat_history") == 3);
    /* Реакция на ещё отсутствующее сообщение не останавливает линейную цепочку. */
    seed(&c, &c);
    uint8_t pending[32] = {99};
    feedback(&c, pending, "ok", 1);
    assert(number(c.topo_sqlite_db, "SELECT count(*) FROM chat_reactions") == 1);
    dispose(&a);
    dispose(&b);
    dispose(&c);
    fork_priorities(ua);
    time_proof_merkle(ua, 0);
    time_proof_merkle(ua, 1);
    long_fork(ua);
    dependency_range(ua);
    batch_ranges(ua);
    incremental_updates(ua);
    message_and_feedback_checks(ua);
    deleted_attachment_history(ua);
    record_validation(ua);
    colliding_projections(ua);
    moderation_fork(ua);
    uasync_destroy(ua, 1);
    puts("PASS CHAT journal baseline: atomic rollback, one sequence, head/tail sync, independent fork proof, pending target");
    return EXIT_SUCCESS;
}
