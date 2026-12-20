/* Два узла UDP и две файловые базы. При повторном JOIN отправляем команды прямо
 * в CONNECT_RESULT, до READY. Проверяем номера, хеши, порядок и отсутствие развилки. */
#include "chat_history_fixture.h"
#include "chat/chat_recovery.h"
#include "group/member_log.h"

static int deleted, sent, reviews;
static struct chat_message_result replies[2];
#define WAIT(condition) do { \
    uint64_t deadline = get_time_us() + 15000000; \
    while (!(condition) && get_time_us() < deadline) uasync_poll(ua, 2); \
    if (!(condition)) { fprintf(stderr, "rejoin timeout: %s\n", #condition); abort(); } \
} while (0)

static void resolved(void* ctx, int resume) {
    int* result = ctx;
    assert(!*result);
    *result = resume ? 1 : -1;
}

/* Две независимых READY-сессии. Повторы и запоздалые ответы не завершают соседнюю проверку. */
static void check_peers(struct UTUN_INSTANCE* node) {
    uint8_t a[32] = {1}, b[32] = {2};
    int result = 0;
    db_sync_own_begin(node, channel, a);
    db_sync_own_begin(node, channel, b);
    db_sync_own_begin(node, channel, b);
    assert(db_sync_own_defer(node, channel, resolved, &result) == 1);
    db_sync_own_finish(node, channel, a, SQLITE_OK);
    db_sync_own_finish(node, channel, a, SQLITE_OK);
    assert(!result && db_sync_own_syncing(node, channel));
    db_sync_own_finish(node, channel, b, SQLITE_OK);
    assert(result == 1 && db_sync_own_checked(node, channel));
    db_sync_own_peer_down(node, channel, a);
    assert(db_sync_own_checked(node, channel));
    db_sync_own_peer_down(node, channel, b);
    assert(!db_sync_own_checked(node, channel));

    result = 0;
    db_sync_own_begin(node, channel, b);
    assert(db_sync_own_defer(node, channel, resolved, &result) == 1);
    db_sync_own_finish(node, channel, a, SQLITE_OK);
    db_sync_own_finish(node, channel, b, SQLITE_BUSY_RECOVERY);
    assert(!result && db_sync_own_syncing(node, channel));
    db_sync_own_peer_down(node, channel, b);
    assert(result == -1 && !db_sync_own_checked(node, channel));

    result = 0;
    db_sync_own_begin(node, channel, a);
    assert(db_sync_own_defer(node, channel, resolved, &result) == 1);
    db_sync_own_finish(node, channel, a, SQLITE_BUSY);
    assert(!result && db_sync_own_checked(node, channel));
    db_sync_own_decision(node, channel, 0);
    assert(result == -1);
    db_sync_own_peer_down(node, channel, a);
    puts("PASS own journal: two peers, duplicate READY, late response, short chain, disconnect, conflict cancellation");
}

static struct member_log_head personal(int i) {
    struct member_log_head h = {0};
    assert(!member_log_head(view[i], channel, nodes[1]->my_ed25519_pubkey, &h));
    assert(!h.blocked);
    return h;
}

static void saved(void* ctx, const struct chat_message_result* r) {
    assert(sent < 2 && ctx == &replies[sent]);
    assert(!r->status && r->committed);
    replies[sent++] = *r;
}

static void send_text(int index, const char* text) {
    struct chat_msg_submit req = {.content_type="text", .data=(uint8_t*)text, .data_len=strlen(text)};
    strcpy(req.channel_id, channel);
    chat_core_submit_message_async(nodes[1], &req, saved, &replies[index]);
}

static void on_event(struct UTUN_INSTANCE* node, int type, const uint8_t* bytes, int size) {
    if (type == CHAT_EVT_CHANNEL_DELETED) deleted = 1;
    if (type == CHAT_EVT_CONNECT_RESULT) {
        event(node, type, bytes, size);
        assert(db_sync_own_syncing(node, channel) && !db_sync_own_checked(node, channel));
        if (deleted) {
            send_text(0, "queued first");
            send_text(1, "queued second");
        }
    }
    if (type == CHAT_EVT_OWN_REVIEW) {
        char buf[8192];
        assert(size > 0 && (size_t)size < sizeof(buf));
        memcpy(buf, bytes, size);
        buf[size] = '\0';
        if (strstr(buf, "\"state\":\"review\"")) {
            assert(strstr(buf, "\"conflict\":false") && strstr(buf, "missed "));
            reviews++;
        }
    }
}

static void join(int id) {
    joined = sent = deleted = 0;
    link_text[0] = 0;
    if (id > 1) {
        chat_core_delete_channel(nodes[1], channel);
        WAIT(deleted && !topo_groups_find_channel(nodes[1]->topo_groups, channel));
        assert(!count_rows(view[1], "SELECT count(*) FROM channels"));
        assert(!count_rows(view[1], "SELECT count(*) FROM member_log"));
        assert(!count_rows(view[1], "SELECT count(*) FROM member_chains"));
        assert(count_rows(view[1], "SELECT count(*) FROM chat_own_checkpoint WHERE confirmed=seq AND seq>0") == 1);
    }
    if (id == 3) {
        /* Имитируем восстановление из старой копии. Девять записей видны только источнику. */
        struct missed m = {.first=501, .count=9};
        memcpy(m.author, nodes[1]->my_ed25519_pubkey, 32);
        memcpy(m.seed, nodes[1]->my_ed25519_privkey, 32);
        db_async_submit(nodes[0]->db_worker, "rejoin own tail", DB_ASYNC_WRITE, write_missed, &m, missed_ready);
        wait_ready(&m.done);
        chat_log_changed(nodes[0], channel);
    }
    uint64_t gid = topo_groups_channel_slot(nodes[0]->topo_groups, channel);
    assert(chat_invite_build_link(nodes[0], gid, nodes[0]->my_ed25519_pubkey, invitation, NULL));
    WAIT(link_text[0]);
    assert(!chat_sync_join_link(nodes[1], id, link_text, strlen(link_text)));
    WAIT(joined);
}

static void confirm(uint64_t first, uint64_t last) {
    assert(!sent && count_rows(view[1], "SELECT first_seq FROM chat_own_review") == (int)first);
    struct chat_review_request* request = u_calloc(1, sizeof(*request));
    assert(request);
    request->inst = nodes[1];
    strcpy(request->channel, channel);
    request->action = CHAT_REVIEW_CONFIRM;
    request->first = first;
    request->last = last;
    chat_recovery_trampoline(request);
}

static void verify(struct member_log_head base) {
    WAIT(sent == 2);
    assert(replies[0].ver > base.seq && replies[1].ver == replies[0].ver + 1);
    assert(!count_rows(view[1], "SELECT count(*) FROM chat_own_checkpoint"));
    assert(!count_rows(view[1], "SELECT count(*) FROM chat_own_review"));
    struct member_log_head now = personal(1);
    assert(now.seq == replies[1].ver);
    WAIT(personal(0).seq == now.seq);
    for (int i = 0; i < 2; i++) {
        assert(!memcmp(personal(i).hash, now.hash, 32));
        assert(member_log_checkpoint(view[i], channel, nodes[1]->my_ed25519_pubkey, base.seq, base.hash) == 1);
        assert(!count_rows(view[i], "SELECT count(*) FROM member_faults"));
        assert(!count_rows(view[i], "SELECT count(*) FROM member_log m JOIN member_log p ON p.group_id=m.group_id"
            " AND p.member_id=m.member_id AND p.seq=m.seq-1 WHERE m.prev_hash!=p.block_hash"));
    }
    printf("PASS rejoin: verified=%llu queued=%llu,%llu matching heads, no forks\n",
        (unsigned long long)base.seq, (unsigned long long)replies[0].ver, (unsigned long long)replies[1].ver);
}

int main(int argc, char** argv) {
    debug_config_init();
    debug_set_level(DEBUG_LEVEL_WARN);
    debug_enable_console(1);
    if (getenv("UTUN_TEST_DEBUG")) debug_set_category_level(DEBUG_CATEGORY_CHAT_SYNC, DEBUG_LEVEL_DEBUG);
    ua = uasync_create();
    assert(ua);
    for (int i = 0; i < 2; i++) nodes[i] = create_node(i);
    int swap = (memcmp(nodes[0]->my_ed25519_pubkey, nodes[1]->my_ed25519_pubkey, 32) < 0) != (argc == 1 || atoi(argv[1]));
    if (swap) {
        struct UTUN_INSTANCE* tmp = nodes[0];
        nodes[0] = nodes[1];
        nodes[1] = tmp;
    }
    assert(group_core_create_auto_with_policy(nodes[0], "Return", "chat", (struct chat_initial_policy){.allow_unverified_write=1}));
    sqlite3_stmt* st = NULL;
    assert(!sqlite3_prepare_v2(nodes[0]->topo_sqlite_db, "SELECT channel_id FROM channels", -1, &st, NULL));
    assert(sqlite3_step(st) == SQLITE_ROW);
    strcpy(channel, (const char*)sqlite3_column_text(st, 0));
    sqlite3_finalize(st);
    for (int i = 0; i < 2; i++) reopen_worker(i, node_files[i ^ swap].config);
    check_peers(nodes[0]);
    chat_event_set_handler(nodes[1], on_event);
    join(1);
    WAIT(db_sync_own_checked(nodes[1], channel) && personal(1).seq > 0);
    send_text(0, "before deletion");
    WAIT(sent);
    struct member_log_head old = personal(1);
    WAIT(personal(0).seq == old.seq);
    assert(!memcmp(personal(0).hash, old.hash, 32));
    join(2);
    verify(old);
    assert(!reviews);
    old = personal(1);
    join(3);
    WAIT(reviews && db_sync_own_checked(nodes[1], channel));
    struct member_log_head remote = personal(0);
    assert(remote.seq == old.seq + 9 && !memcmp(personal(1).hash, remote.hash, 32));
    confirm(old.seq + 1, old.seq + 8);
    WAIT(count_rows(view[1], "SELECT first_seq FROM chat_own_review") == (int)remote.seq);
    confirm(remote.seq, remote.seq);
    verify(remote);
    for (int i = 0; i < 2; i++) {
        assert(!sqlite3_close(view[i]));
        utun_instance_destroy(nodes[i]);
    }
    uasync_poll(ua, 0);
    uasync_destroy(ua, 0);
    cleanup_nodes();
    return 0;
}
