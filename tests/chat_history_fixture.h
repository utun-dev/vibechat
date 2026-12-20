/* Общие функции сетевых тестов истории. После create_node можно перезапустить оба узла с
 * SQL worker через reopen_worker и проверять COMMIT через отдельные соединения view. */
#ifndef UTUN_TEST_CHAT_HISTORY_FIXTURE_H
#define UTUN_TEST_CHAT_HISTORY_FIXTURE_H
#include <time.h>
#include "chat_network_fixture.h"
#include "config_parser.h"
#include "chat/chat_sync.h"
#include "transport_layer/etcp_api.h"
#include "chat/invite_build.h"
#include "chat/invite_link.h"

/* Считаем только зафиксированные сообщения. Рабочее соединение SQLite из потока БД не используем. */
static sqlite3* view[2];

static void ready(void* arg, const struct db_async_result* result) {
    assert(!result->status);
    *(int*)arg = 1;
}

static void core_ready(void* arg, struct UTUN_INSTANCE* inst, const struct db_async_result* result) {
    assert(inst->database_ready && !inst->topo_sqlite_db && db_async_can_write(inst->db_worker));
    ready(arg, result);
}

static void wait_ready(int* flag) {
    uint64_t deadline = get_time_tb() + 300000;
    while (!*flag && get_time_tb() < deadline) uasync_poll(ua, 2);
    assert(*flag);
}

static void reopen_worker(int i, const char* config) {
    char path[1024];
    snprintf(path, sizeof(path), "%s", sqlite3_db_filename(nodes[i]->topo_sqlite_db, "main"));
    utun_instance_destroy(nodes[i]);
    struct utun_config* parsed = parse_config_from_buf(config, strlen(config), "chat history worker");
    assert(parsed);
    int core = 0, chat = 0;
    nodes[i] = utun_instance_create_from_config_async(ua, parsed, core_ready, &core);
    assert(nodes[i]);
    wait_ready(&core);
    assert(!utun_core_start(nodes[i]));
    chat_service_start_async(nodes[i], ready, &chat);
    wait_ready(&chat);
    assert(!sqlite3_open_v2(path, &view[i], SQLITE_OPEN_READONLY, NULL));
    assert(!sqlite3_busy_timeout(view[i], 1000));
}

static int count_rows(sqlite3* db, const char* query) {
    sqlite3_stmt* st = NULL;
    assert(!sqlite3_prepare_v2(db, query, -1, &st, NULL));
    assert(sqlite3_step(st) == SQLITE_ROW);
    int n = sqlite3_column_int(st, 0);
    assert(!sqlite3_finalize(st));
    return n;
}

static char link_text[INVITE_LINK_MAX];
static uint64_t joined;

static void invitation(void* arg, int result, const char* link) {
    (void)arg;
    assert(!result && link && strlen(link) < sizeof(link_text));
    strcpy(link_text, link);
}

static void event(struct UTUN_INSTANCE* inst, int type, const uint8_t* data, int size) {
    (void)inst;
    if (type != CHAT_EVT_CONNECT_RESULT) return;
    assert(size == CHAT_CONNECT_RESULT_SIZE);
    int rc;
    memcpy(&rc, data + CHAT_CONNECT_RESULT_CODE_OFF, sizeof(rc));
    if (rc) fprintf(stderr, "JOIN failed rc=%d\n", rc);
    assert(!rc);
    joined = get_time_tb();
}

/* Моделируем пропущенный PUSH без изменения состояния соединения. */
struct missed {
    int done, first, count;
    uint8_t author[32], seed[32];
};

static void missed_ready(void* data, const struct db_async_result* result) {
    struct missed* m = data;
    ready(&m->done, result);
}

static int write_missed(sqlite3* db, void* data) {
    struct missed* m = data;
    uint64_t base = (uint64_t)time(NULL) * 1000;
    for (int i = 0; i < m->count; i++) {
        int number = m->first + i;
        char json[128];
        snprintf(json, sizeof(json), "{\"ct\":\"text/plain\",\"d\":\"missed %d\"}", number);
        struct db_sync_record r = {.timestamp=base + number, .data=json, .size=strlen(json)};
        memcpy(r.author_ed, m->author, 32);
        r.revision.nonce[0] = (uint8_t)number;
        r.revision.nonce[1] = (uint8_t)(number >> 8);
        assert(!admin_state_chat_grant(db, channel, r.author_ed, ADMIN_CHAT_WRITE, r.revision.generation));
        assert(!chat_log_message(db, channel, &r, m->seed, NULL));
    }
    return SQLITE_OK;
}

static inline void offline_messages(struct UTUN_INSTANCE* node, int first, int count) {
    struct missed m = {.first=first, .count=count};
    memcpy(m.author, node->my_ed25519_pubkey, 32);
    memcpy(m.seed, node->my_ed25519_privkey, 32);
    if (db_async_can_write(node->db_worker)) {
        db_async_submit(node->db_worker, "history-missed", DB_ASYNC_WRITE, write_missed, &m, missed_ready);
        wait_ready(&m.done);
    } else {
        sqlite3* db = node->topo_sqlite_db;
        assert(!sqlite3_exec(db, "BEGIN IMMEDIATE", NULL, NULL, NULL));
        assert(!write_missed(db, &m));
        assert(!member_log_commit(db));
    }
}
#endif
