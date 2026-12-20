/* С нуля получаем журнал CHAT по UDP. Новый участник входит по приглашению.
 * ./test_chat_history_network [1 — первым читает источник, 0 — клиент] [задержка кадра CHAT в одну сторону, мс] [длина серии одного автора, 96..4096].
 * UTUN_TEST_HISTORY_RW=1 запускает оба узла с фоновым потоком записи после подготовки истории.
 * UTUN_TEST_DEBUG=1 включает трассу Merkle и прогресс history с момента вызова JOIN. */
#include "chat_history_fixture.h"

enum { MEMBERS = 100, MESSAGES = 300 };

static void prepare_history(const uint8_t owner[32]) {
    sqlite3* db = nodes[0]->topo_sqlite_db;
    uint64_t base = (uint64_t)time(NULL) * 1000;
    /* 3 самых активных автора входят в число 30 активных. Остальные 70 пишут по одному разу. */
    int j = 0;
    for (int i = 0; i < MEMBERS; i++) {
        uint8_t x[32], priv[32], ed[32], seed[32];
        if (!i) {
            memcpy(ed, nodes[0]->my_ed25519_pubkey, 32);
            memcpy(seed, nodes[0]->my_ed25519_privkey, 32);
        } else {
            assert(!sc_identity_generate(x, priv, ed, seed));
            assert(!test_admin_admit_member(db, channel, owner, ed, seed, i + 1));
            assert(test_member_seed(nodes[0], channel, x, ed, seed, owner, "{}", NULL, NULL) >= 0);
        }
        int messages = i < 2 ? 32 : i == 2 ? 31 : i < 30 ? 5 : 1;
        assert(!sqlite3_exec(db, "BEGIN IMMEDIATE", NULL, NULL, NULL));
        for (int k = 0; k < messages; k++, j++) {
            char json[128];
            snprintf(json, sizeof(json), "{\"ct\":\"text/plain\",\"d\":\"History message %03d from member %d\"}", j, i);
            struct db_sync_record r = {.timestamp = base + j, .data = json, .size = strlen(json)};
            memcpy(r.author_ed, ed, 32);
            r.revision.nonce[0] = k + 1;
            assert(!admin_state_chat_grant(db, channel, ed, ADMIN_CHAT_WRITE, r.revision.generation));
            assert(!chat_log_message(db, channel, &r, seed, NULL));
        }
        assert(!member_log_commit(db));
    }
    char query[160];
    snprintf(query, sizeof(query), "SELECT count(*) FROM peers_%s WHERE admitted=1 AND record_state=0", channel);
    assert(count_rows(db, query) == MEMBERS);
    assert(count_rows(db, "SELECT count(*) FROM chat_messages") == MESSAGES);
    assert(!count_rows(nodes[1]->topo_sqlite_db, "SELECT count(*) FROM chat_messages"));
}

/* Задержка только для CHAT_LOG после сборки ETCP, включая оба направления.
 * Пакеты JOIN и MEMBERS проходят без дополнительной задержки. */
static etcp_recv_fn receive;
static int delay_ms, pending;
static unsigned queries[2], empty_pages, dependencies, bytes;
static uint64_t started, first_reply, done, activity;

/* Таймеры с близкими сроками могут сработать в другом порядке. Выдаём кадры FIFO,
 * сохраняя задержку и для следующего раунда, начавшегося до доставки DONE. */
struct delivery {
    struct delivery* next;
    struct ll_entry* entry;
};
static struct direction {
    struct delivery *head, *tail;
    int dst;
} directions[2] = {{.dst=0}, {.dst=1}};

static void deliver(void* arg) {
    struct direction* pipe = arg;
    struct delivery* d = pipe->head;
    pipe->head = d->next;
    if (!pipe->head) pipe->tail = NULL;
    int src = 1 - pipe->dst;
    struct ETCP_CONN* conn = instance_find_conn(nodes[pipe->dst], nodes[src]->node_id);
    assert(conn);
    struct ll_entry* e = d->entry;
    activity = get_time_tb();
    int type = e->dgram[MS_TYPE_OFF];
    if (!done) {
        bytes += e->len;
        if (type == MS_QUERY) queries[src]++;
        if (type == MS_PAGE && e->len == MS_HEADER + MT_KEY_SIZE + 1) empty_pages++;
        if (type == MS_DEP_QUERY) dependencies++;
        if (type == MS_DEP_REPLY && !first_reply) first_reply = activity;
    }
    receive(conn, e);
    if (type == MS_DONE && !done) done = get_time_tb();
    pending--;
    u_free(d);
}

static void observe(struct ETCP_CONN* conn, struct ll_entry* entry) {
    assert(entry->len >= MS_HEADER);
    if (entry->dgram[MS_DATASET_OFF] != MT_DATA_CHAT_LOG) {
        receive(conn, entry);
        return;
    }
    activity = get_time_tb();
    if (!started) started = activity;
    struct direction* pipe = &directions[conn->instance == nodes[1]];
    struct delivery* d = u_calloc(1, sizeof(*d));
    assert(d);
    d->entry = entry;
    if (pipe->tail) pipe->tail->next = d;
    else pipe->head = d;
    pipe->tail = d;
    pending++;
    if (delay_ms) assert(uasync_set_timeout(ua, 10 * delay_ms, pipe, deliver, "history-delay"));
    else deliver(pipe);
}

static void equal_history(int expected) {
    uint8_t root[2][MT_HASH_SIZE];
    char tree[70];
    snprintf(tree, sizeof(tree), "%u:%s", MT_DATA_CHAT_LOG, channel);
    for (int i = 0; i < 2; i++) {
        assert(count_rows(view[i], "SELECT count(*) FROM chat_messages") == expected);
        assert(!merkle_tree_get(view[i], tree, 0, 0, root[i]));
    }
    assert(!memcmp(root[0], root[1], MT_HASH_SIZE));
}

static void incremental(int changes, int expected) {
    queries[0] = queries[1] = dependencies = empty_pages = bytes = 0;
    done = started = first_reply = 0;
    struct ETCP_CONN* conn = instance_find_conn(nodes[0], nodes[1]->node_id);
    uint64_t start = get_time_tb();
    assert(conn && !merkle_sync_start(nodes[0], MT_DATA_CHAT_LOG, conn, channel, NULL, NULL));
    uint64_t deadline = start + 900000;
    while ((!done || pending || get_time_tb() - activity < 1000) && get_time_tb() < deadline) uasync_poll(ua, 5);
    assert(done && !pending);
    equal_history(expected);
    printf("incremental changes=%d queries=%u/%u dependencies=%u bytes=%u reply_ms=%.1f done_ms=%.1f\n",
        changes, queries[0], queries[1], dependencies, bytes, first_reply ? (first_reply-start)/10. : 0., (done-start)/10.);
    assert(!empty_pages);
    if (changes <= 2) {
        assert(dependencies == (unsigned)changes);
        assert(queries[0] + queries[1] <= 2u + changes * 4u);
    } else {
        /* В ответ помещается не менее 40 коротких блоков. Последняя страница может быть неполной. */
        assert(first_reply && dependencies <= ((unsigned)changes + 39) / 40);
        assert(queries[0] + queries[1] <= 6);
    }
}

int main(int argc, char** argv) {
    int source_leads = argc > 1 ? atoi(argv[1]) : 1;
    delay_ms = argc > 2 ? atoi(argv[2]) : 0;
    assert((source_leads == 0 || source_leads == 1) && delay_ms >= 0 && delay_ms <= 50);
    int burst = argc > 3 ? atoi(argv[3]) : 96;
    assert(burst >= 96 && burst <= 4096);
    debug_config_init();
    debug_set_level(DEBUG_LEVEL_WARN);
    debug_enable_console(1);
    if (getenv("UTUN_TEST_DEBUG")) debug_set_category_level(DEBUG_CATEGORY_MEMBER_SYNC, DEBUG_LEVEL_DEBUG);
    ua = uasync_create();
    assert(ua);
    int worker = getenv("UTUN_TEST_HISTORY_RW") != NULL;
    for (int i = 0; i < 2; i++) nodes[i] = create_node(i);
    int swap = (memcmp(nodes[0]->my_ed25519_pubkey, nodes[1]->my_ed25519_pubkey, 32) < 0) != source_leads;
    if (swap) {
        struct UTUN_INSTANCE* tmp = nodes[0];
        nodes[0] = nodes[1];
        nodes[1] = tmp;
    }
    assert(group_core_create_auto_with_policy(nodes[0], "History", "chat", (struct chat_initial_policy){.allow_unverified_write=1}));
    sqlite3_stmt* st = NULL;
    assert(!sqlite3_prepare_v2(nodes[0]->topo_sqlite_db, "SELECT channel_id FROM channels", -1, &st, NULL));
    assert(sqlite3_step(st) == SQLITE_ROW);
    snprintf(channel, sizeof(channel), "%s", sqlite3_column_text(st, 0));
    sqlite3_finalize(st);
    uint8_t owner[32];
    assert(!topo_node_sqlite_channel_get_priv(nodes[0]->topo_sqlite_db, channel, owner));
    prepare_history(owner);
    assert(!count_rows(nodes[1]->topo_sqlite_db, "SELECT count(*) FROM channels"));
    for (int i = 0; i < 2; i++) {
        if (worker) reopen_worker(i, node_files[i ^ swap].config);
        else view[i] = nodes[i]->topo_sqlite_db;
    }
    uint64_t gid = topo_groups_channel_slot(nodes[0]->topo_groups, channel);
    assert(chat_invite_build_link(nodes[0], gid, nodes[0]->my_ed25519_pubkey, invitation, NULL));
    uint64_t deadline = get_time_tb() + 60000;
    while (!link_text[0] && get_time_tb() < deadline) uasync_poll(ua, 5);
    assert(link_text[0]);
    receive = nodes[0]->api_bindings.callbacks[ETCP_ID_MEMBER_SYNC];
    assert(receive && receive == nodes[1]->api_bindings.callbacks[ETCP_ID_MEMBER_SYNC]);
    for (int i = 0; i < 2; i++) assert(!etcp_bind(nodes[i], ETCP_ID_MEMBER_SYNC, observe));
    chat_event_set_handler(nodes[1], event);
    uint64_t start = get_time_tb(), first = 0;
    assert(!chat_sync_join_link(nodes[1], 1, link_text, strlen(link_text)));
    int rows = 0;
    uint64_t last = 0;
    while ((!done || pending || !last) && get_time_tb() - start < 1800000) {
        uasync_poll(ua, 5);
        if (!first_reply || last) continue;
        int current = count_rows(view[1], "SELECT count(*) FROM chat_messages");
        if (current == rows) continue;
        rows = current;
        uint64_t now = get_time_tb();
        if (!first) first = now;
        if (rows == MESSAGES) last = now;
        if (getenv("UTUN_TEST_DEBUG")) fprintf(stderr, "history ms=%.1f rows=%d\n", (now-start)/10., rows);
    }
    if (!joined || !last || !done) fprintf(stderr, "history timeout joined=%d rows=%d queries=%u/%u dependencies=%u done=%d\n",
        !!joined, rows, queries[0], queries[1], dependencies, !!done);
    assert(joined && last && done && !pending);
    /* После первой сверки клиент подписывает квитанцию вступления. Дожидаемся её у источника
     * и окончания обмена, прежде чем сравнивать корни и закрывать соединение. */
    deadline = get_time_tb() + 100000;
    while (get_time_tb() < deadline) {
        uasync_poll(ua, 5);
        if (pending || get_time_tb() - activity < 1000) continue;
        if (count_rows(view[0], "SELECT count(*) FROM chat_heads") == MEMBERS + 1) break;
    }
    assert(!pending && count_rows(view[0], "SELECT count(*) FROM chat_heads") == MEMBERS + 1);
    char peers[160];
    snprintf(peers, sizeof(peers), "SELECT count(*) FROM peers_%s WHERE admitted=1 AND record_state=0", channel);
    assert(count_rows(view[1], peers) == MEMBERS + 1);
    assert(count_rows(view[1], "SELECT count(DISTINCT author_ed) FROM chat_messages") == MEMBERS);
    equal_history(MESSAGES);
    assert(!empty_pages && queries[0] + queries[1] == 3);
    assert(dependencies && dependencies <= 16);
    printf("members=%d rows=%d leader=%s delay_ms=%d join_ms=%.1f chat_ms=%.1f reply_ms=%.1f first_ms=%.1f last_ms=%.1f done_ms=%.1f "
           "queries=%u/%u empty=%u dependencies=%u bytes=%u worker=%d\n",
        MEMBERS, rows, source_leads ? "source" : "receiver", delay_ms, (joined-start)/10., (started-start)/10., (first_reply-start)/10.,
        (first-start)/10., (last-start)/10., (done-start)/10., queries[0], queries[1], empty_pages, dependencies, bytes, worker);
    incremental(0, MESSAGES);
    offline_messages(nodes[0], 1, 1);
    incremental(1, MESSAGES + 1);
    offline_messages(nodes[0], 2, 1);
    offline_messages(nodes[1], 3, 1);
    incremental(2, MESSAGES + 3);
    offline_messages(nodes[0], 4, burst);
    incremental(burst, MESSAGES + 3 + burst);
    for (int i = 0; i < 2; i++) {
        if (worker) assert(!sqlite3_close(view[i]));
        utun_instance_destroy(nodes[i]);
    }
    uasync_poll(ua, 0);
    uasync_destroy(ua, 0);
    cleanup_nodes();
    return 0;
}
