#define MEDIA_TEST_CM
#include "media_delivery_fixture.h"
#include "../src/broadcast.h"
#include "../src/chat/chat_setting.h"
#include "../src/media_delivery/media_plan.h"
#include "../src/routing_layer/topo_node.h"

void broadcast_recv(struct TOPO_GROUP* group, struct ETCP_CONN* from, const uint8_t* payload, size_t length);

static void reset_query(void) {
    reset();
    char path[512]; snprintf(path, sizeof(path), "%s/media", directory);
    if (!access(path, F_OK)) REQUIRE(!test_remove_tree(path));
}

static void test_bounds_and_identity(void) {
    reset_query(); struct UTUN_INSTANCE* s = instance(SERVER); struct UTUN_INSTANCE* c = instance(CLIENT);
    struct media_index_result r = result(2); seed(s, &r, 2, 2, 0); start(c, &r);
    struct packet q = packets[0]; packet_count = 0;
    for (size_t n = 0; n < q.len; n++) { struct packet bad = q; bad.len = n; receive(s, &bad); REQUIRE(!packet_count); }
    struct packet bad = q; ((struct media_pkt_query*)bad.data)->num_blocks = MEDIA_QUERY_MAX_BLOCKS + 1;
    receive(s, &bad); REQUIRE(!packet_count);
    bad = q; ((struct media_pkt_query*)bad.data)->seek = 4;
    receive(s,&bad); REQUIRE(!packet_count);
    bad = q; bad.len++; receive(s, &bad); REQUIRE(!packet_count);
    receive(s, &q); struct packet good = take_packet();
    struct media_download snapshot = *download(c);
    struct media_download_block blocks[2]; memcpy(blocks, download(c)->blocks, sizeof(blocks));
    // Нулевой payload — локальное уведомление router о закрытии, а не QUERY_RESP.
    for (size_t n = 1; n < good.len; n++) {
        bad = good; bad.len = n; receive(c, &bad);
        REQUIRE(!memcmp(&snapshot, download(c), sizeof(snapshot)) && !memcmp(blocks, download(c)->blocks, sizeof(blocks)));
    }
    for (int mutation = 0; mutation < 15; mutation++) {
        bad = good;
        struct media_pkt_query_resp* header = (struct media_pkt_query_resp*)bad.data;
        struct media_pkt_query_resp_entry* e = (struct media_pkt_query_resp_entry*)(bad.data + MEDIA_QUERY_RESP_HDR_SIZE);
        switch (mutation) {
        case 0: bad.from++; break;
        case 1: bad.group++; break;
        case 2: header->media_id[0]++; break;
        case 3: header->request_id[0]++; break;
        case 4: header->num_blocks = 1; bad.len -= sizeof(*e); break;
        case 5: e[1].block_id[0]++; break; // Ошибка последней записи не меняет первую.
        case 6: memcpy(e[1].holders[1], e[1].holders[0], 32); break;
        case 7: media_test_public(CLIENT, e[1].holders[0]); break;
        case 8: e[1].num_holders = 5; break;
        case 9: header->status = MEDIA_QUERY_DB_ERROR; break;
        case 10: e[1].holders[2][0] = 1; break;
        case 11: bad.len++; break;
        case 12: e[1].hints = 4; break;
        case 13: e[1].lanes[2] = 1; break;
        case 14: e[1].hints = 1; break; // У линейного запроса нет режима CHECK.
        }
        receive(c, &bad);
        REQUIRE(!memcmp(&snapshot, download(c), sizeof(snapshot)) && !memcmp(blocks, download(c)->blocks, sizeof(blocks)));
    }
    receive(c, &good); REQUIRE(download(c)->inflight == 2 && download(c)->blocks[1].num_holders == 2);
    snapshot = *download(c); memcpy(blocks, download(c)->blocks, sizeof(blocks));
    receive(c, &good); REQUIRE(!memcmp(&snapshot, download(c), sizeof(snapshot)) && !memcmp(blocks, download(c)->blocks, sizeof(blocks)));
    destroy(c); destroy(s); media_index_result_free(&r); REQUIRE(done_count == 1 && done_err == -2);
    puts("QUERY bounds, atomic validation, identity and duplicate: PASS");
}

/* Одновременный поиск двух блоков. Адрес одной ветви встречается только
 * один раз за оборот даже при разном количестве назначенных ей полос. */
static void test_catalog_neighbors(void) {
    reset_query();
    struct UTUN_INSTANCE* s = instance(SERVER);
    REQUIRE(!sqlite3_exec(s->topo_sqlite_db, "UPDATE peers_" GROUP_KEY
        " SET adm_tags='{\"supernode\":\"yes\"}' WHERE node_id=fixture_node(256)", NULL, NULL, NULL));
    struct packet assignment = {.from=CLIENT,.to=SERVER,.group=GROUP,.len=sizeof(struct media_pkt_branch)};
    struct media_pkt_branch* branch = (void*)assignment.data;
    *branch = (struct media_pkt_branch){.subcmd=MEDIA_SUBCMD_BRANCH,.media_id={1},.block_id={2},.lanes=1};
    media_test_public(media_fixture_id(257),branch->peer);
    receive(s,&assignment);
    branch->lanes = 14;
    media_test_public(media_fixture_id(258),branch->peer);
    receive(s,&assignment);
    struct packet q = {.to=SERVER,.group=GROUP,.len=MEDIA_QUERY_HDR_SIZE+32};
    struct media_pkt_query* request = (void*)q.data;
    *request = (struct media_pkt_query){.subcmd=MEDIA_SUBCMD_QUERY,.media_id={1},.num_blocks=2,.seek=3};
    q.data[MEDIA_QUERY_HDR_SIZE] = 2;
    q.data[MEDIA_QUERY_HDR_SIZE+16] = 3;
    unsigned previous = 0;
    for (unsigned i = 0; i < 12; i++) {
        q.from = media_fixture_id(1000+i);
        request->request_id[0]++;
        receive(s,&q);
        struct packet answer = take_packet();
        const struct media_pkt_query_resp_entry* rows = (const void*)(answer.data+MEDIA_QUERY_RESP_HDR_SIZE);
        REQUIRE(answer.to == q.from && answer.len == MEDIA_QUERY_RESP_HDR_SIZE+2*sizeof(*rows));
        REQUIRE(rows[0].num_holders == (i ? 2 : 1) && rows[0].hints == (i ? 3 : 1));
        unsigned mask = rows[0].lanes[0];
        REQUIRE((mask == 1 || mask == 14) && mask != previous);
        REQUIRE(fixture_address(rows[0].holders[0]) == media_fixture_id(mask == 1 ? 257 : 258));
        previous = mask;
        REQUIRE(rows[1].num_holders == (i < 2 ? 0 : 2) && rows[1].hints == (i < 2 ? 0 : 3));
        if (i >= 2) {
            REQUIRE(fixture_address(rows[1].holders[0]) == media_fixture_id(999+i));
            REQUIRE(fixture_address(rows[1].holders[1]) == media_fixture_id(998+i));
        }
    }
    request->seek = 0;
    receive(s,&q);
    struct packet plain = take_packet();
    const struct media_pkt_query_resp_entry* rows = (const void*)(plain.data+MEDIA_QUERY_RESP_HDR_SIZE);
    REQUIRE(!rows[0].num_holders && !rows[1].num_holders && !s->md.tx.used_slots && !packet_count);
    destroy(s);
    puts("catalog: round robin per distinct branch, independent blocks, recent ring, no slot or persistent hint: PASS");
}

static void test_paging(void) {
    reset_query(); struct UTUN_INSTANCE* s = instance(SERVER); struct UTUN_INSTANCE* c = instance(CLIENT);
    struct media_index_result r = result(65); seed(s, &r, 65, 6, 0); start(c, &r);
    int covered = 0, replies = 0;
    while (packet_count) {
        struct packet p = answer(s);
        struct media_pkt_query_resp* header = (struct media_pkt_query_resp*)p.data;
        REQUIRE(header->status == MEDIA_QUERY_OK && p.len == MEDIA_QUERY_RESP_HDR_SIZE + header->num_blocks * sizeof(struct media_pkt_query_resp_entry) && header->num_blocks > 0);
        covered += header->num_blocks; replies++;
        receive(c, &p);
    }
    REQUIRE(covered == 65 && replies == 3 && query_count == 3 && !done_count);
    struct media_download* dl = download(c); REQUIRE(dl && dl->inflight == 4);
    for (int i = 0; i < 65; i++) {
        REQUIRE(dl->blocks[i].num_holders == 4);
        REQUIRE(dl->blocks[i].state == (i < dl->inflight ? MD_BLK_REQ : MD_BLK_WAIT));
    }
    destroy(c); destroy(s); media_index_result_free(&r); REQUIRE(done_count == 1);
    puts("65 blocks, 260 holder records, complete bounded batches: PASS");
}

static void test_first_byte_retry(void) {
    reset_query();
    struct UTUN_INSTANCE* s = instance(SERVER); struct UTUN_INSTANCE* c = instance(CLIENT);
    struct media_index_result r = result(2); seed(s, &r, 2, 1, 0); start(c, &r);
    struct packet response = answer(s); receive(c, &response);
    struct media_download* dl = download(c);
    REQUIRE(dl && dl->inflight == 1 && request_count == 1);
    struct media_download_block* b = dl->blocks;
    b->author_tried = 1;
    for (int attempt = 1; attempt <= 3; attempt++) {
        uint64_t now = get_time_tb();
        b->last_progress_tb = now - MEDIA_DL_STALL_TIMEOUT_TB;
        REQUIRE(!md_dl_check_stall(dl, now) && b->state == MD_BLK_REQ && b->attempts == attempt - 1);
        b->last_progress_tb = now - 3 * MEDIA_DL_STALL_TIMEOUT_TB;
        int rc = md_dl_check_stall(dl, now);
        REQUIRE(!rc && b->attempts == attempt && !b[1].attempts);
        if (attempt == 3) {
            REQUIRE(b->failed_holders == 1 && b->waiting_until > now && !dl->draining);
            REQUIRE(dl->inflight == 1 && request_count == 4 && b[1].state == MD_BLK_REQ);
            break;
        }
        REQUIRE(!dl->inflight && request_count == attempt);
        REQUIRE(!rc && b->state == MD_BLK_WAIT && b->retry_at_tb == now + (attempt == 1 ? 20000 : 50000));
        REQUIRE(!b->failed_holders && b->network_wait_tb == (uint64_t)attempt * 60000);
        b->holder_retry[0] = get_time_tb();
        REQUIRE(!md_dl_check_stall(dl, get_time_tb()) && dl->inflight == 1 && b->state == MD_BLK_REQ);
    }
    destroy(c); destroy(s); media_index_result_free(&r);
    puts("first byte: soft search, 6s timeout, 2/5s backoff prevents leapfrogging, third failure releases slot while waiting: PASS");
}

static void test_peer_limit(void) {
    reset_query();
    struct UTUN_INSTANCE* s = instance(SERVER); struct UTUN_INSTANCE* c = instance(CLIENT);
    REQUIRE(!chat_setting_set(c, "media_download_max_peers", "1"));
    struct media_index_result r = result(3); seed(s, &r, 3, 3, 0); start(c, &r);
    struct packet response = answer(s); receive(c, &response);
    for (int i = 0; i < 3; i++) {
        struct media_download* dl = download(c);
        REQUIRE(dl && dl->peer_limit == 1 && dl->inflight == 1 && request_count == i + 1);
        deliver_block(c, dl, i);
    }
    REQUIRE(!download(c) && done_count == 1 && !done_err);
    destroy(c); destroy(s); media_index_result_free(&r);
    puts("configured single source limit with three available peers: PASS");
}

static void test_busy_slot(void) {
    reset_query();
    struct UTUN_INSTANCE* s = instance(SERVER); struct UTUN_INSTANCE* c = instance(CLIENT);
    struct media_index_result r = result(6); seed(s, &r, 6, 1, 0); start(c, &r);
    struct packet response = answer(s); receive(c, &response);
    struct media_download* dl = download(c); REQUIRE(dl && dl->inflight == 1 && request_count == 1);
    struct media_download_block* block = &dl->blocks[0];
    block->author_tried = 1; // Остался ровно один держатель для перепроверки слота.
    struct packet busy = {.from=fixture_address(block->holders[0]), .to=CLIENT, .group=GROUP, .len=sizeof(struct media_pkt_block_overloaded)};
    struct media_pkt_block_overloaded* ov = (void*)busy.data;
    ov->subcmd = MEDIA_SUBCMD_BLOCK_OVERLOADED; ov->chunk = 0; ov->retry_after_ms = 30000;
    memcpy(ov->media_id, dl->media_id, 16); memcpy(ov->block_id, block->block_id, 16); memcpy(ov->transfer_id, block->transfer_id, 16);
    receive(c, &busy);
    REQUIRE(dl->inflight == 0 && request_count == 1 && block->state == MD_BLK_WAIT && !block->attempts);
    struct packet ready = {.from=busy.from, .to=CLIENT, .group=GROUP, .len=1, .data={MEDIA_SUBCMD_SLOT_READY}};
    receive(c, &ready); receive(c, &ready);
    for (int i = 0; i < 12; i++) uasync_poll(ua, 0);
    REQUIRE(dl->inflight == 1 && request_count == 2 && block->state == MD_BLK_REQ && !block->attempts);
    REQUIRE(memcmp(block->transfer_id, ov->transfer_id, 16));
    for (int i = 0; i < 6; i++) {
        dl = download(c); REQUIRE(dl && dl->inflight == 1 && dl->blocks[i].state == MD_BLK_REQ);
        deliver_block(c, dl, i);
    }
    REQUIRE(!download(c) && done_count == 1 && !done_err && request_count == 7);
    destroy(c); destroy(s); media_index_result_free(&r);
    puts("six blocks from one node, single retry on SLOT_READY and accepted transfers drained: PASS");
}

static void local_cancelled(void* arg, int status) {
    REQUIRE(status == -2); (*(int*)arg)++;
}

static void test_local_catalog(void) {
    reset_query();
    struct UTUN_INSTANCE* client = instance(CLIENT);
    REQUIRE(!sqlite3_exec(client->topo_sqlite_db, "UPDATE peers_" GROUP_KEY
        " SET adm_tags='{\"supernode\":\"yes\"}' WHERE node_id=fixture_node(512)", NULL, NULL, NULL));
    struct media_index_result file = result(2);
    seed(client, &file, 2, 2, 0);
    start(client, &file);
    uasync_poll(ua,0); uasync_poll(ua,0);
    struct media_download* dl = download(client);
    REQUIRE(dl && !query_count && dl->blocks[0].state == MD_BLK_REQ && dl->blocks[1].state == MD_BLK_REQ);
    REQUIRE(dl->blocks[0].num_holders == 2 && dl->blocks[1].num_holders == 2);
    REQUIRE(fixture_address(dl->blocks[0].holders[dl->blocks[0].holder_idx]) != SERVER);
    int cancelled = 0;
    REQUIRE(!media_download_start(client, GROUP, &file, dl->dest_path, directory, dl->author_pubkey, local_cancelled, &cancelled, NULL, NULL, 0));
    REQUIRE(!media_download_unsubscribe(client, GROUP, file.media_id, &cancelled) && cancelled == 1 && download(client) == dl);
    deliver_block(client, dl, 0);
    deliver_block(client, dl, 1);
    REQUIRE(done_count == 1 && !done_err && !query_count);
    destroy(client); media_index_result_free(&file);
    char path[512]; snprintf(path, sizeof(path), "%s/result.bin", directory); REQUIRE(!remove(path));
    puts("local supernode catalog supplies blocks after one shared request cancels, without remote QUERY or author: PASS");
}

static void test_holder_selection(void) {
    reset_query(); struct UTUN_INSTANCE* s = instance(SERVER); struct UTUN_INSTANCE* c = instance(CLIENT);
    struct media_index_result r = result(2); seed(s, &r, 2, 6, 0);
    /* Нулевой держатель запрещён схемой; для защиты QUERY от повреждённой БД отключаем CHECK только в стенде. */
    REQUIRE(sqlite3_exec(s->topo_sqlite_db, "PRAGMA ignore_check_constraints=ON", NULL, NULL, NULL) == SQLITE_OK);
    REQUIRE(sqlite3_exec(s->topo_sqlite_db,
        "UPDATE block_availability SET group_id='7000000000000000000000000000000000000000000000000000000000000001' WHERE holder=fixture_holder(1000);"
        "INSERT INTO block_availability(block_uuid,group_id,holder,chunk,timestamp,status,version,signature)"
        " SELECT block_uuid,'" GROUP_KEY "',fixture_holder(512),chunk,100,1,version,signature FROM block_availability WHERE holder=fixture_holder(1001);"
        "INSERT INTO block_availability(block_uuid,group_id,holder,chunk,timestamp,status,version,signature)"
        " SELECT block_uuid,'" GROUP_KEY "',zeroblob(32),chunk,100,1,version,signature FROM block_availability WHERE holder=fixture_holder(1001);",
        NULL, NULL, NULL) == SQLITE_OK);
    REQUIRE(!media_index_register_downloaded(s->topo_sqlite_db, r.media_id, r.block_ids, r.content_hash,
        GROUP_KEY, "own.bin", s->my_ed25519_pubkey, 2, 1, 0, 0));
    media_test_publish(s->topo_sqlite_db, GROUP, SERVER, &r);
    start(c, &r);
    struct packet query = packets[0];
    struct packet p = answer(s);
    struct media_pkt_query_resp_entry* entries = (struct media_pkt_query_resp_entry*)(p.data + MEDIA_QUERY_RESP_HDR_SIZE);
    REQUIRE(entries[0].num_holders == 4 && fixture_address(entries[0].holders[0]) == SERVER && entries[1].num_holders == 4);
    for (int i = 0; i < 4; i++) {
        uint64_t holder = fixture_address(entries[1].holders[i]); int known = 0;
        for (int slot = 1001; slot <= 1005; slot++) if (holder == media_fixture_id(slot)) known = 1;
        REQUIRE(known);
        if (i) REQUIRE(memcmp(entries[1].holders[i - 1], entries[1].holders[i], 32) < 0);
        if (i < 3) REQUIRE(!memcmp(entries[0].holders[i + 1], entries[1].holders[i], 32));
    }
    receive(s,&query);
    struct packet second = take_packet();
    const struct media_pkt_query_resp_entry* rotated = (const void*)(second.data+MEDIA_QUERY_RESP_HDR_SIZE);
    REQUIRE(second.len == p.len && second.data[0] == MEDIA_SUBCMD_QUERY_RESP);
    for (int i = 0; i < 2; i++) {
        REQUIRE(rotated[i].num_holders == 4);
        REQUIRE(!memcmp(rotated[i].holders,entries[i].holders+1,3*32));
        REQUIRE(memcmp(rotated[i].holders[3],entries[i].holders[0],32));
    }
    destroy(c); destroy(s); media_index_result_free(&r); REQUIRE(done_count == 1);
    puts("holder selection: own file, group scope, requester/zero exclusions before LIMIT: PASS");
}

/* Нулевые результаты ищутся дальше, в то время как найденные блоки уже скачиваются. */
static void test_partial_and_timeout(void) {
    reset_query(); struct UTUN_INSTANCE* s = instance(SERVER); struct UTUN_INSTANCE* c = instance(CLIENT);
    struct media_index_result r = result(2); seed(s, &r, 1, 1, 0); start(c, &r);
    struct media_download* dl = download(c); REQUIRE(dl);
    media_test_public(media_fixture_id(257), dl->super_nodes[1]); media_test_public(media_fixture_id(258), dl->super_nodes[2]); dl->super_count = 3;
    struct packet p = answer(s); receive(c, &p);
    REQUIRE(dl->blocks[0].state == MD_BLK_REQ && dl->blocks[1].num_holders == 0);
    REQUIRE(fixture_address(dl->query_peer) == media_fixture_id(257) && dl->query_count == 1 && dl->query_blocks[0] == 1);
    REQUIRE(fixture_address(dl->announce_peer) == SERVER && dl->inflight == 1 && !dl->blocks[1].author_tried);
    uint64_t deadline = dl->query_deadline_tb;
    dl->blocks[0].last_progress_tb = deadline - 1;
    REQUIRE(!md_dl_check_stall(dl, deadline));
    REQUIRE(fixture_address(dl->query_peer) == media_fixture_id(258) && dl->query_deadline_tb > deadline && dl->inflight == 1);
    REQUIRE(dl->blocks[0].attempts == 0 && fixture_address(dl->announce_peer) == SERVER);
    destroy(c); destroy(s); media_index_result_free(&r); REQUIRE(done_count == 1);
    puts("partial results and QUERY timeout during another block's progress: PASS");
}


static void test_peer_reuse_and_completion(void) {
    reset_query(); struct UTUN_INSTANCE* s = instance(SERVER); struct UTUN_INSTANCE* c = instance(CLIENT);
    REQUIRE(!chat_setting_set(c, "media_download_max_peers", "3"));
    struct media_index_result r = result(65); seed(s, &r, 65, 1, 13); start(c, &r);
    while (packet_count) { struct packet p = answer(s); receive(c, &p); }
    REQUIRE(download(c)->num_peers == 3 && download(c)->blocks[10].wait_reason == MD_WAIT_SLOT);
    int received = 0;
    while (download(c)) {
        struct media_download* dl = download(c); int bi = -1, inflight = 0;
        REQUIRE(dl->num_peers <= MD_MAX_PEERS && !done_count);
        for (int i = 0; i < dl->num_blocks; i++) {
            if (dl->blocks[i].state == MD_BLK_REQ) { bi = i; inflight++; }
            REQUIRE(dl->blocks[i].attempts == 0);
        }
        REQUIRE(bi >= 0 && inflight == dl->inflight && received < 65);
        deliver_block(c, dl, bi); received++;
    }
    REQUIRE(received == 65 && done_count == 1 && !done_err);
    char path[512]; snprintf(path, sizeof(path), "%s/result.bin", directory);
    FILE* f = fopen(path, "rb"); REQUIRE(f);
    for (int i = 0; i < 65; i++) REQUIRE(fgetc(f) == i);
    REQUIRE(fgetc(f) == EOF && !fclose(f));
    sqlite3_stmt* st = NULL;
    REQUIRE(sqlite3_prepare_v2(c->topo_sqlite_db, "SELECT COUNT(*) FROM media_files", -1, &st, NULL) == SQLITE_OK);
    REQUIRE(sqlite3_step(st) == SQLITE_ROW && sqlite3_column_int(st, 0) == 65); sqlite3_finalize(st);
    destroy(c); destroy(s); media_index_result_free(&r); REQUIRE(done_count == 1); remove(path);
    puts("65 blocks from 13 holders, peer slot reuse, file contents and registration: PASS");
}

/* Размер файла больше прежнего предела одного QUERY; в транспорт всё равно уходит только 32 ID. */
static void test_large_file_and_live_deadline(void) {
    reset_query(); struct UTUN_INSTANCE* c = instance(CLIENT);
    struct media_index_result large = result(4100); start(c, &large);
    REQUIRE(download(c) && download(c)->num_blocks == 4100 && download(c)->query_count == 32);
    REQUIRE(packet_count == 1 && packets[0].len == MEDIA_QUERY_HDR_SIZE + 32 * 16);
    destroy(c); media_index_result_free(&large); REQUIRE(done_count == 1);

    reset_query(); struct UTUN_INSTANCE* s = instance(SERVER); c = instance(CLIENT);
    c->md.query_timeout_tb = 1000; c->md.dl_stall_timeout_tb = 10000;
    struct media_index_result r = result(2); seed(s, &r, 1, 1, 0); start(c, &r);
    struct media_download* dl = download(c); REQUIRE(dl);
    media_test_public(media_fixture_id(257), dl->super_nodes[1]); dl->super_count = 2;
    struct packet p = answer(s); receive(c, &p);
    REQUIRE(fixture_address(dl->query_peer) == media_fixture_id(257) && dl->query_deadline_tb);
    struct packet chunk = {.from = media_fixture_id(1000), .to = CLIENT, .group = GROUP, .len = MEDIA_BLOCK_CHUNK_HDR_SIZE + 1};
    struct media_pkt_block_chunk* ch = (struct media_pkt_block_chunk*)chunk.data;
    ch->subcmd = MEDIA_SUBCMD_BLOCK_CHUNK; ch->data_len = 1;
    memcpy(ch->media_id, r.media_id, 16); memcpy(ch->block_id, r.block_ids, 16);
    memcpy(ch->transfer_id, dl->blocks[0].transfer_id, 16);
    uint64_t stop = get_time_tb() + 5000;
    while (dl->query_deadline_tb && get_time_tb() < stop) {
        receive(c, &chunk); uasync_poll(ua, 5); REQUIRE(download(c) == dl && !done_count);
    }
    REQUIRE(!dl->query_deadline_tb && dl->blocks[0].state == MD_BLK_RECV && !dl->blocks[0].attempts);
    uasync_poll(ua,0); uasync_poll(ua,0);
    REQUIRE(dl->blocks[1].state == MD_BLK_REQ && fixture_address(dl->blocks[1].holders[0]) == SERVER);
    destroy(c); destroy(s); media_index_result_free(&r); uasync_poll(ua, 20); REQUIRE(done_count == 1);
    puts("4100-block start and real QUERY watchdog during incoming chunks: PASS");
}

static int denied_reads, started_selects;
static int trace_query(unsigned event, void* arg, void* statement, void* sql) {
    (void)arg; (void)sql;
    if (event == SQLITE_TRACE_STMT && !strncmp(sqlite3_sql(statement), "SELECT holder FROM (", sizeof("SELECT holder FROM (") - 1))
        started_selects++;
    return 0;
}
static int deny_second_block(void* arg, int action, const char* table, const char* column, const char* db, const char* trigger) {
    (void)arg; (void)db; (void)trigger;
    if (action == SQLITE_READ && table && column && !strcmp(table, "block_availability") && !strcmp(column, "block_uuid"))
        if (started_selects) { denied_reads++; return SQLITE_DENY; }
    return SQLITE_OK;
}

static void test_failures_and_restart(void) {
    reset_query(); struct UTUN_INSTANCE* s = instance(SERVER); struct UTUN_INSTANCE* c = instance(CLIENT);
    struct media_index_result r = result(2); seed(s, &r, 2, 2, 0); start(c, &r);
    denied_reads = started_selects = 0;
    sqlite3_trace_v2(s->topo_sqlite_db, SQLITE_TRACE_STMT, trace_query, NULL);
    sqlite3_set_authorizer(s->topo_sqlite_db, deny_second_block, NULL);
    struct packet error = answer(s);
    struct media_pkt_query_resp* header = (struct media_pkt_query_resp*)error.data;
    REQUIRE(denied_reads == 1 && started_selects == 1 && header->status == MEDIA_QUERY_DB_ERROR
        && !header->num_blocks && error.len == MEDIA_QUERY_RESP_HDR_SIZE);
    sqlite3_set_authorizer(s->topo_sqlite_db, NULL, NULL);
    sqlite3_trace_v2(s->topo_sqlite_db, 0, NULL, NULL);
    struct media_download* dl = download(c);
    REQUIRE(!media_download_cancel(c, dl->media_id, NULL, 0) && done_count == 1);
    start(c, &r); dl = download(c); struct media_download snapshot = *dl;
    receive(c, &error); REQUIRE(!memcmp(&snapshot, dl, sizeof(snapshot)) && done_count == 1);
    fail_send = MEDIA_SUBCMD_QUERY_RESP;
    struct packet q = take_packet(); receive(s, &q); REQUIRE(!packet_count); fail_send = 0;
    REQUIRE(!media_download_cancel(c, dl->media_id, NULL, 0) && done_count == 2);
    fail_rng = 1; start(c, &r); fail_rng = 0;
    REQUIRE(!download(c) && done_count == 3 && done_err == -1 && !packet_count);
    fail_send = MEDIA_SUBCMD_QUERY; start(c, &r); fail_send = 0;
    dl = download(c); REQUIRE(dl && !dl->query_deadline_tb && dl->inflight == 1);
    destroy(c); destroy(s); media_index_result_free(&r); REQUIRE(done_count == 4);
    puts("SQL error after partial lookup, cancel/restart, stale response, RNG and send ownership: PASS");
}

/* Перехватываем настоящий подписанный пакет до отправки, сохраняя кеш UUID отправителя. */
static uint8_t wire[BROADCAST_UUID_SIZE + 2 + BROADCAST_MAX_DATA];
static size_t wire_len;
static unsigned broadcasts;
int __real_broadcast_send_uuid(struct TOPO_GROUP*, const uint8_t*, const uint8_t*, uint16_t);
int __wrap_broadcast_send_uuid(struct TOPO_GROUP* group, const uint8_t* id, const uint8_t* data, uint16_t len) {
    REQUIRE(len <= BROADCAST_MAX_DATA);
    memcpy(wire, id, BROADCAST_UUID_SIZE);
    wire[BROADCAST_UUID_SIZE] = len & 255;
    wire[BROADCAST_UUID_SIZE + 1] = len >> 8;
    memcpy(wire + BROADCAST_UUID_SIZE + 2, data, len);
    wire_len = BROADCAST_UUID_SIZE + 2 + len;
    broadcasts++;
    return __real_broadcast_send_uuid(group, id, data, len);
}

enum discovery_case { DISCOVERY_OFFLINE, DISCOVERY_STALL, DISCOVERY_ROUTE_LOSS };

static void test_discovery(enum discovery_case scenario) {
    reset_query();
    struct UTUN_INSTANCE* client = instance(CLIENT);
    struct UTUN_INSTANCE* holder = instance(media_fixture_id(1000));
    struct TOPO_GROUP* group = topo_groups_find(client->topo_groups, GROUP);
    struct TOPO_GROUP* holder_group = topo_groups_find(holder->topo_groups, GROUP);
    REQUIRE(!broadcast_init(group) && !broadcast_init(holder_group) && !media_delivery_group_init(holder_group));
    struct media_index_result file = result(2);
    media_test_publish(client->topo_sqlite_db, GROUP, SERVER, &file);
    media_test_publish(holder->topo_sqlite_db, GROUP, SERVER, &file);
    char copy[512], dest[512]; snprintf(copy, sizeof(copy), "%s/copy.bin", directory);
    snprintf(dest, sizeof(dest), "%s/result.bin", directory);
    FILE* out = fopen(copy, "wb"); REQUIRE(out && fputc(0, out) == 0 && fputc(1, out) == 1 && !fclose(out));
    REQUIRE(!media_index_set_base(holder->topo_sqlite_db, directory));
    REQUIRE(!media_index_commit(holder->topo_sqlite_db, &file, holder->my_ed25519_pubkey, NULL, GROUP_KEY, copy, directory));

    uint8_t author_ed[32]; media_test_public(SERVER, author_ed);
    struct TOPO_GROUP_NODE author = {.node_id=SERVER};
    struct ETCP_CONN author_conn = {.instance=client, .links_up=1};
    int author_online = scenario != DISCOVERY_OFFLINE;
    if (author_online) {
        uint32_t short_address; struct topo_hop hop = {0};
        REQUIRE(!topo_address_short(author_ed, &short_address));
        topo_address_attach(group, &author, author_ed, short_address);
        REQUIRE(!topo_group_add_path(&author, &author_conn, &hop, 1, 0));
    }
    REQUIRE(!media_download_start(client, GROUP, &file, dest, directory, author_ed, completed, NULL, NULL, NULL, 0));
    uasync_poll(ua, 0);
    struct media_download* dl = download(client); REQUIRE(dl && !done_count && !query_count);
    if (author_online) {
        REQUIRE(dl->discovery == MD_DISCOVERY_WAIT && request_count == 1);
        deliver_block(client, dl, 0);
        if (scenario == DISCOVERY_STALL) {
            dl->blocks[1].last_progress_tb -= 3 * MEDIA_DL_STALL_TIMEOUT_TB;
            REQUIRE(!md_dl_check_stall(dl, get_time_tb()));
        } else {
            author_conn.links_up = 0;
            media_download_route_changed(group, author_ed, TOPO_NODE_EVENT_REMOVE, NULL);
            REQUIRE(dl->pump_timer);
            uasync_poll(ua, 0);
        }
        REQUIRE(dl->blocks_validated == 1);
    } else REQUIRE(!request_count);
    REQUIRE(dl->discovery == MD_DISCOVERY_WAIT && dl->query_deadline_tb);

    capture_blocks = 1;
    struct media_discovery_request* request = (void*)(wire + BROADCAST_UUID_SIZE + 2);
    REQUIRE(request->count == 1 && !memcmp(request->request_id, dl->query_id, 16));
    wire[0] ^= 1; request->request_id[0] ^= 1;
    broadcast_recv(holder_group, NULL, wire, wire_len); REQUIRE(!packet_count);
    wire[0] ^= 1; request->request_id[0] ^= 1;
    struct ETCP_ROUTER_CONN* route = etcp_router_conn_get(holder, GROUP, CLIENT, ETCP_RT_ID_MEDIA_DELIVERY);
    REQUIRE(route);
    queue_set_threshold(route->send_q, 0, 0);
    struct ll_entry* occupied = queue_entry_new(0); REQUIRE(occupied && !queue_data_put(route->send_q, occupied));
    broadcast_recv(holder_group, NULL, wire, wire_len);
    broadcast_recv(holder_group, NULL, wire, wire_len);
    REQUIRE(packet_count == 1); // OFFER не ждёт свободного места в send_q.
    REQUIRE(queue_data_get(route->send_q) == occupied); queue_entry_free(occupied);
    uasync_poll(ua, 0);
    REQUIRE(packet_count == 1);
    struct packet reply = take_packet();
    REQUIRE(reply.data[0] == MEDIA_SUBCMD_DISCOVERY_OFFER && reply.to == CLIENT);
    struct packet wrong = reply;
    ((struct media_pkt_discovery_offer*)wrong.data)->available[0] |= 2;
    receive(client, &wrong); REQUIRE(!dl->discovery_count);
    uint64_t deadline = dl->query_deadline_tb;
    dl->query_deadline_tb = get_time_tb();
    receive(client, &reply); REQUIRE(!dl->discovery_count);
    dl->query_deadline_tb = deadline;
    REQUIRE(!sqlite3_exec(client->topo_sqlite_db, "UPDATE peers_" GROUP_KEY " SET admitted=0 WHERE node_id=fixture_node(1000)", NULL, NULL, NULL));
    receive(client, &reply); REQUIRE(!dl->discovery_count);
    REQUIRE(!sqlite3_exec(client->topo_sqlite_db, "UPDATE peers_" GROUP_KEY " SET admitted=1 WHERE node_id=fixture_node(1000)", NULL, NULL, NULL));
    if (!author_online) {
        wrong = reply; wrong.from = media_fixture_id(1001); receive(client, &wrong); uasync_poll(ua, 0);
        REQUIRE(dl->discovery_count == 1 && dl->inflight == 1);
    }
    receive(client, &reply); receive(client, &reply); uasync_poll(ua, 0);
    REQUIRE(dl->discovery_count == (author_online ? 1 : 2) && dl->inflight == (author_online ? 1 : 2));
    if (!author_online) {
        /* Первый ответивший оказался без данных; отказ переключает только его активный блок. */
        struct media_pkt_block_done refused = {.subcmd=MEDIA_SUBCMD_BLOCK_DONE,.status=MEDIA_BLOCK_UNAVAILABLE,.chunk=0};
        memcpy(refused.media_id, dl->media_id, 16); memcpy(refused.block_id, dl->blocks[0].block_id, 16);
        memcpy(refused.transfer_id, dl->blocks[0].transfer_id, 16);
        wrong.len = sizeof(refused); memcpy(wrong.data, &refused, sizeof(refused)); receive(client, &wrong);
        REQUIRE(dl->blocks[0].attempts == 1 && dl->blocks[0].holder_idx == 1);
    }
    deliver_block(client, dl, 1);
    if (!author_online) deliver_block(client, dl, 0);
    REQUIRE(done_count == 1 && !done_err && !download(client));
    receive(client, &reply); REQUIRE(done_count == 1);

    topo_address_detach(group, &author); topo_nodeq_clear_paths(&author);
    topo_group_remove_node_cbk(holder_group, media_download_route_changed, NULL);
    broadcast_destroy(group); broadcast_destroy(holder_group);
    destroy(client); destroy(holder); media_index_result_free(&file);
    REQUIRE(!remove(copy) && !remove(dest));
    const char* outcomes[] = {"offline author discovery, signed request, deduplication and membership: PASS",
        "author stall discovers a copy and keeps verified blocks: PASS",
        "BGP route loss discovers a copy and keeps verified blocks: PASS"};
    puts(outcomes[scenario]);
}

static struct media_download* queue_discovery(struct UTUN_INSTANCE* c, struct UTUN_INSTANCE* holder, unsigned id) {
    struct media_index_result file = result(1);
    file.media_id[0] = id;
    file.block_ids[15] = id;
    media_test_publish(c->topo_sqlite_db, GROUP, SERVER, &file);
    char path[512];
    if (holder) {
        snprintf(path, sizeof(path), "%s/copy-%u.bin", directory, id);
        FILE* out = fopen(path, "wb"); REQUIRE(out && fputc(0, out) == 0 && !fclose(out));
        media_test_publish(holder->topo_sqlite_db, GROUP, SERVER, &file);
        REQUIRE(!media_index_commit(holder->topo_sqlite_db, &file, holder->my_ed25519_pubkey, NULL, GROUP_KEY, path, directory));
    }
    snprintf(path, sizeof(path), "%s/batch-%u.bin", directory, id);
    uint8_t author[32]; media_test_public(SERVER, author);
    REQUIRE(!media_download_start(c, GROUP, &file, path, directory, author, completed, NULL, NULL, NULL, 0));
    media_index_result_free(&file);
    for (struct ll_entry* e = c->md.downloads->head; e; e = e->next) {
        struct media_download* dl = (void*)e->data;
        if (dl->media_id[0] == id) return dl;
    }
    REQUIRE(0); return NULL;
}

static void test_discovery_batch(void) {
    reset_query();
    struct UTUN_INSTANCE* c = instance(CLIENT);
    struct UTUN_INSTANCE* h = instance(media_fixture_id(1000));
    struct TOPO_GROUP* group = topo_groups_find(c->topo_groups, GROUP);
    struct TOPO_GROUP* holder = topo_groups_find(h->topo_groups, GROUP);
    REQUIRE(!broadcast_init(group) && !broadcast_init(holder) && !media_delivery_group_init(holder));
    REQUIRE(!media_index_set_base(h->topo_sqlite_db, directory));
    struct media_download* files[MEDIA_DISCOVERY_MAX_FILES];
    broadcasts = 0;
    for (unsigned i = 0; i < MEDIA_DISCOVERY_MAX_FILES; i++)
        files[i] = queue_discovery(c, i == 0 || i == 8 || i == MEDIA_DISCOVERY_MAX_FILES - 1 ? h : NULL, i + 1);
    REQUIRE(!broadcasts);
    uasync_poll(ua, 0);
    REQUIRE(broadcasts == 1 && MEDIA_DISCOVERY_MAX_FILES == 81 && wire_len + BROADCAST_PAYLOAD_OFF == 4088);
    struct media_discovery_request* request = (void*)(wire + BROADCAST_UUID_SIZE + 2);
    REQUIRE(request->count == MEDIA_DISCOVERY_MAX_FILES);
    for (unsigned i = 0; i < MEDIA_DISCOVERY_MAX_FILES; i++)
        REQUIRE(files[i]->discovery_index == i && !memcmp(files[i]->query_id, request->request_id, 16));

    capture_blocks = 1;
    broadcast_recv(holder, NULL, wire, wire_len);
    REQUIRE(packet_count == 1);
    struct packet reply = take_packet();
    const struct media_pkt_discovery_offer* offer = (const void*)reply.data;
    REQUIRE(reply.len == sizeof(*offer) && offer->available[0] == 1 && offer->available[1] == 1 && offer->available[10] == 1);
    REQUIRE(!media_download_cancel_group_object(c, GROUP, files[0]->media_id));
    receive(c, &reply); receive(c, &reply);
    REQUIRE(!files[1]->discovery_count && files[8]->discovery_count == 1 && files[80]->discovery_count == 1);
    for (int turn = 0; turn < 3; turn++) uasync_poll(ua,0);
    REQUIRE(request_count == 1 && files[8]->inflight && !files[80]->inflight);
    deliver_block(c, files[8], 0); for (int turn = 0; turn < 3; turn++) uasync_poll(ua,0);
    REQUIRE(files[80]->inflight && request_count == 2);
    deliver_block(c, files[80], 0);
    REQUIRE(done_count == 3 && !done_err);
    puts("discovery: 81 files in 4088 bytes, partial mask, cancellation, deduplication and slot handoff: PASS");
    broadcast_destroy(group); destroy(c);

    /* Как в test1: один держатель всех 16 файлов. Между блоками достаточно
     * обработки событий, без ожидания истечения окна и ручного вызова watchdog. */
    reset_query();
    c = instance(CLIENT);
    group = topo_groups_find(c->topo_groups, GROUP);
    REQUIRE(!broadcast_init(group));
    broadcasts = 0;
    for (unsigned i = 0; i < 16; i++) files[i] = queue_discovery(c, h, 100 + i);
    for (int turn = 0; turn < 3; turn++) uasync_poll(ua,0);
    REQUIRE(broadcasts == 1 && wire_len + BROADCAST_PAYLOAD_OFF == 968);
    capture_blocks = 1;
    broadcast_recv(holder, NULL, wire, wire_len);
    REQUIRE(packet_count == 1);
    reply = take_packet();
    REQUIRE(reply.data[0] == MEDIA_SUBCMD_DISCOVERY_OFFER && reply.len == 28);
    capture_blocks = 0;
    receive(c, &reply);
    for (unsigned i = 0; i < 16; i++) {
        for (int turn = 0; turn < 3; turn++) uasync_poll(ua,0);
        REQUIRE(request_count == i + 1 && files[i]->inflight && files[i]->discovery_count == 1);
        deliver_block(c, files[i], 0);
        REQUIRE(!done_err && done_count == i + 1);
    }
    REQUIRE(!download(c) && broadcasts == 1);
    puts("discovery: 16 files, one 968-byte broadcast, one 28-byte reply, 16 verified transfers: PASS");
    topo_group_remove_node_cbk(holder, media_download_route_changed, NULL);
    broadcast_destroy(group); broadcast_destroy(holder);
    destroy(c); destroy(h);
}

static void test_discovery_wakeup(void) {
    reset_query();
    struct UTUN_INSTANCE* c = instance(CLIENT);
    struct TOPO_GROUP* group = topo_groups_find(c->topo_groups, GROUP);
    REQUIRE(!broadcast_init(group));
    broadcasts = 0;
    struct media_download* first = queue_discovery(c, NULL, 1); uasync_poll(ua, 0);
    struct media_download* second = queue_discovery(c, NULL, 2); uasync_poll(ua, 0);
    struct media_download* third = queue_discovery(c, NULL, 3); uasync_poll(ua, 0);
    REQUIRE(broadcasts == 2 && third->discovery == MD_DISCOVERY_QUEUED);
    struct packet reply = {.from=media_fixture_id(1000), .to=CLIENT, .group=GROUP, .len=sizeof(struct media_pkt_discovery_offer)};
    struct media_pkt_discovery_offer* offer = (void*)reply.data;
    offer->subcmd = MEDIA_SUBCMD_DISCOVERY_OFFER;
    memcpy(offer->request_id, first->query_id, 16);
    offer->available[0] = 1;
    receive(c, &reply); uasync_poll(ua, 0);
    REQUIRE(broadcasts == 3 && first->discovery == MD_DISCOVERY_WAIT && third->discovery == MD_DISCOVERY_WAIT);
    REQUIRE(first->query_deadline_tb > get_time_tb() && first->inflight);
    struct media_download* fourth = queue_discovery(c, NULL, 4); uasync_poll(ua, 0);
    REQUIRE(broadcasts == 3 && fourth->discovery == MD_DISCOVERY_QUEUED);
    REQUIRE(!media_download_cancel_group_object(c, GROUP, second->media_id)); uasync_poll(ua, 0);
    REQUIRE(broadcasts == 4 && fourth->discovery == MD_DISCOVERY_WAIT);
    broadcast_destroy(group); destroy(c);
    puts("discovery: offer and cancellation release background window before timeout: PASS");
}

static struct media_download* enqueue_file(struct UTUN_INSTANCE* s, struct UTUN_INSTANCE* c, int id, int holders, uint64_t order) {
    struct media_index_result r = result(2);
    r.media_id[0] = id;
    for (int i = 0; i < r.num_blocks; i++) r.block_ids[i * 16 + 15] = id;
    seed(s, &r, r.num_blocks, holders, 0);
    media_test_publish(c->topo_sqlite_db, GROUP, SERVER, &r);
    char path[512]; snprintf(path, sizeof(path), "%s/queue-%d.bin", directory, id);
    uint8_t author[32]; media_test_public(SERVER, author);
    REQUIRE(!media_download_start(c, GROUP, &r, path, directory, author, completed, NULL, NULL, NULL, order));
    media_index_result_free(&r);
    struct packet response = answer(s); receive(c, &response);
    for (struct ll_entry* e = c->md.downloads->head; e; e = e->next) {
        struct media_download* dl = (void*)e->data;
        if (dl->media_id[0] == id) return dl;
    }
    REQUIRE(0); return NULL;
}

static void test_manual_queue(void) {
    reset_query();
    struct UTUN_INSTANCE* s = instance(SERVER); struct UTUN_INSTANCE* c = instance(CLIENT);
    REQUIRE(!sqlite3_exec(c->topo_sqlite_db, "UPDATE peers_" GROUP_KEY
        " SET adm_tags='{\"supernode\":\"yes\"}' WHERE node_id=fixture_node(256)", NULL, NULL, NULL));
    struct media_download* bg = enqueue_file(s, c, 1, 1, 0);
    struct media_download* first = enqueue_file(s, c, 2, 1, 1);
    struct media_download* second = enqueue_file(s, c, 3, 1, 2);
    struct media_download* alt = enqueue_file(s, c, 4, 2, 3);
    REQUIRE(bg->inflight == 1 && first->inflight == 1 && !second->inflight && alt->inflight == 1 && request_count == 3);
    REQUIRE(memcmp(bg->blocks[0].holders[0], alt->blocks[0].holders[alt->blocks[0].holder_idx], 32));
    deliver_block(c, bg, 0); uasync_poll(ua, 0);
    REQUIRE(!bg->inflight && first->inflight == 1 && !second->inflight);
    deliver_block(c, first, 0); uasync_poll(ua, 0);
    REQUIRE(!bg->inflight && first->inflight == 1 && !second->inflight);
    deliver_block(c, first, 1); uasync_poll(ua, 0);
    REQUIRE(!bg->inflight && second->inflight == 1 && done_count == 1);
    deliver_block(c, alt, 0); deliver_block(c, alt, 1);
    deliver_block(c, second, 0); deliver_block(c, second, 1); uasync_poll(ua, 0);
    REQUIRE(done_count == 3 && bg->inflight == 1);
    deliver_block(c, bg, 1);
    REQUIRE(!download(c) && done_count == 4 && !done_err && request_count == 8);
    bg = enqueue_file(s, c, 5, 1, 0);
    media_download_promote(c, GROUP, bg->media_id, NULL, 4);
    media_download_promote(c, GROUP, bg->media_id, NULL, 5);
    second = enqueue_file(s, c, 6, 1, 6); uasync_poll(ua, 0);
    REQUIRE(bg->manual_order == 4 && bg->inflight == 1 && !second->inflight && request_count == 9);
    deliver_block(c, bg, 0); deliver_block(c, bg, 1); uasync_poll(ua, 0);
    REQUIRE(second->inflight == 1);
    deliver_block(c, second, 0); deliver_block(c, second, 1);
    /* Обратный порядок завершения: ручной файл успевает целиком, пока идёт первый блок фона. */
    bg = enqueue_file(s, c, 7, 1, 0);
    first = enqueue_file(s, c, 8, 1, 7);
    second = enqueue_file(s, c, 9, 1, 8);
    REQUIRE(bg->inflight == 1 && first->inflight == 1 && !second->inflight);
    deliver_block(c, first, 0); deliver_block(c, first, 1); uasync_poll(ua, 0);
    uasync_poll(ua,0); uasync_poll(ua,0);
    REQUIRE(bg->inflight == 1 && second->inflight == 1 && request_count == 16);
    deliver_block(c, second, 0); deliver_block(c, second, 1); uasync_poll(ua, 0);
    REQUIRE(bg->inflight == 1 && request_count == 17);
    deliver_block(c, bg, 0); deliver_block(c, bg, 1);
    REQUIRE(!download(c) && done_count == 9 && !done_err && request_count == 18);
    destroy(c); destroy(s);
    puts("manual FIFO, second source, background resume and idempotent promotion: PASS");
}

enum catalog_case { NO_CATALOG, AUTHOR_CATALOG, LATE_CATALOG, ONLY_AUTHOR, AUTHOR_PLAN };

/* Каталог отсутствует, запаздывает или знает только автора. Сначала CHECK, затем
 * conn_mgr по предложенным полосам. Только после UP можно запрашивать тело. */
static void test_author_check(enum catalog_case scenario) {
    reset_query();
    struct UTUN_INSTANCE* client = instance(CLIENT);
    struct media_index_result file = result(1);
    file.file_size = file.block_size = MEDIA_STRIDE;
    struct TOPO_GROUP* group = topo_groups_find(client->topo_groups, GROUP);
    struct TOPO_GROUP_NODE author = {.node_id=SERVER};
    struct ETCP_CONN link = {.instance=client, .links_up=1};
    struct topo_hop hop = {0};
    uint8_t ed[32];
    uint32_t address;
    REQUIRE(!topo_address_short(media_test_public(SERVER, ed), &address));
    topo_address_attach(group, &author, ed, address);
    REQUIRE(!topo_group_add_path(&author, &link, &hop, 1, 0));
    int separate = scenario == ONLY_AUTHOR || scenario == LATE_CATALOG;
    // Отдельно проверяем обе последовательности, включая прежний поиск при выключенном планировщике.
    client->md.planner = !separate;
    if (separate || scenario == AUTHOR_PLAN)
        REQUIRE(!sqlite3_exec(client->topo_sqlite_db, "UPDATE peers_" GROUP_KEY
            " SET adm_tags='{\"supernode\":\"yes\"}' WHERE node_id=fixture_node(257)", NULL, NULL, NULL));
    unsigned opens = cm_opens;
    cm_hold = capture_blocks = 1;
    if (scenario == NO_CATALOG) {
        char path[512];
        snprintf(path, sizeof(path), "%s/result.bin", directory);
        media_test_publish(client->topo_sqlite_db, GROUP, SERVER, &file);
        REQUIRE(!media_download_start(client, GROUP, &file, path, directory, ed, completed, NULL, NULL, NULL, 0));
    } else start(client, &file);
    struct media_download* dl = download(client);
    REQUIRE(dl && dl->blocks->author_after && cm_opens == opens);
    REQUIRE(dl->super_count == (separate || scenario == AUTHOR_PLAN ? 2 : scenario == AUTHOR_CATALOG));
    if (separate) {
        struct packet query = take_packet();
        REQUIRE(query.to == media_fixture_id(257) && query.data[0] == MEDIA_SUBCMD_QUERY && !packet_count);
    }
    struct packet listing = {.from=media_fixture_id(257), .to=CLIENT, .group=GROUP,
                             .len=MEDIA_QUERY_RESP_HDR_SIZE + sizeof(struct media_pkt_query_resp_entry)};
    struct media_pkt_query_resp* catalog = (void*)listing.data;
    catalog->subcmd = MEDIA_SUBCMD_QUERY_RESP;
    catalog->num_blocks = 1;
    catalog->status = MEDIA_QUERY_OK;
    memcpy(catalog->media_id, file.media_id, 16);
    memcpy(catalog->request_id, dl->query_id, 16);
    struct media_pkt_query_resp_entry* entry = (void*)(listing.data+MEDIA_QUERY_RESP_HDR_SIZE);
    memcpy(entry->block_id, file.block_ids, 16);
    entry->num_holders = 1;
    memcpy(entry->holders[0], ed, 32);
    if (scenario == LATE_CATALOG) {
        dl->blocks->author_after = get_time_tb();
        REQUIRE(!md_dl_check_stall(dl, get_time_tb()));
    } else if (scenario == ONLY_AUTHOR) receive(client, &listing);
    REQUIRE(cm_opens == opens && !dl->inflight && packet_count == 1);
    struct packet check = take_packet();
    const struct media_pkt_block_req* req = (const void*)check.data;
    REQUIRE(check.to == SERVER && req->subcmd == MEDIA_SUBCMD_BLOCK_REQ && req->check == MEDIA_CHECK_AUTHOR && req->lanes == 255);
    if (scenario == LATE_CATALOG) receive(client, &listing);
    REQUIRE(!md_dl_check_stall(dl, get_time_tb()) && !packet_count && cm_opens == opens);
    struct packet answer = {.from=SERVER, .to=CLIENT, .group=GROUP, .len=sizeof(struct media_pkt_probe_reply)};
    struct media_pkt_probe_reply* ready = (void*)answer.data;
    ready->done.subcmd = MEDIA_SUBCMD_BLOCK_DONE;
    ready->done.status = MEDIA_BLOCK_READY;
    memcpy(ready->done.media_id, req->media_id, 16);
    memcpy(ready->done.block_id, req->block_id, 16);
    memcpy(ready->done.transfer_id, req->transfer_id, 16);
    if (scenario == NO_CATALOG) {
        // Пока автор только разослал первые предложения, адресов ветвей ещё нет.
        uint64_t before = get_time_tb();
        receive(client, &answer);
        struct media_download_block* b = dl->blocks;
        REQUIRE(b->candidates[0].until >= before+5000 && b->candidates[0].until <= get_time_tb()+5000);
        uasync_poll(ua, 0);
        REQUIRE(!packet_count && !dl->inflight && cm_opens == opens);
        b->candidates[0].until = b->search_at = b->retry_at_tb = get_time_tb();
        REQUIRE(!md_dl_check_stall(dl, get_time_tb()) && packet_count == 1 && cm_opens == opens);
        check = take_packet();
        REQUIRE(check.to == SERVER && req->check == MEDIA_CHECK_AUTHOR && memcmp(ready->done.transfer_id, req->transfer_id, 16));
        memcpy(ready->done.transfer_id, req->transfer_id, 16);
    }
    ready->complete = ready->available = 1;
    ready->offer = 3;
    if (scenario == AUTHOR_PLAN) {
        struct media_plan_leader leader = {.version=8};
        media_test_public(media_fixture_id(257),leader.peer);
        memcpy(answer.data+answer.len,&leader,sizeof(leader));
        answer.len += sizeof(leader);
    }
    receive(client, &answer);
    uasync_poll(ua, 0);
    if (scenario == AUTHOR_PLAN) {
        REQUIRE(dl->leader.version == 8 && dl->plan_session);
        struct packet status = take_packet();
        REQUIRE(status.to == media_fixture_id(257) && status.data[0] == MEDIA_SUBCMD_PLAN_STATUS);
        const struct media_plan_status* s = (const void*)status.data;
        REQUIRE(s->session == dl->plan_session && s->want == 252 && !(s->reserved & ~3));
    }
    REQUIRE(cm_opens == opens+1 && dl->inflight == 1 && !packet_count);
    cm_emit(cm_last, CONN_EVENT_UP);
    uasync_poll(ua, 0);
    struct packet data = take_packet();
    req = (const void*)data.data;
    REQUIRE(data.to == SERVER && req->subcmd == MEDIA_SUBCMD_BLOCK_REQ && !req->check && req->lanes == 3);
    cm_hold = capture_blocks = 0;
    topo_address_detach(group, &author);
    topo_nodeq_clear_paths(&author);
    destroy(client);
    media_index_result_free(&file);
    const char* names[] = {"no catalog", "author is supernode", "late catalog", "only author listed", "author-selected coordinator"};
    printf("%s, author CHECK before CM, UP before selected lanes: PASS\n", names[scenario]);
}

// Из-за очереди свежая проверка связи пришла сразу за устаревшей.
// Повтор той же регистрации и близкий снимок не требуют второй квитанции.
static void test_plan_heartbeat(void) {
    reset_query();
    capture_blocks = 1;
    struct UTUN_INSTANCE* s = instance(SERVER);
    s->md.planner = 1;
    REQUIRE(!sqlite3_exec(s->topo_sqlite_db, "UPDATE peers_" GROUP_KEY
        " SET adm_tags='{\"supernode\":\"yes\"}' WHERE node_id=fixture_node(256)", NULL, NULL, NULL));
    struct packet input = {.from=CLIENT,.to=SERVER,.group=GROUP,.len=sizeof(struct media_plan_status)};
    struct media_plan_status* status = (void*)input.data;
    *status = (struct media_plan_status){.subcmd=MEDIA_SUBCMD_PLAN_STATUS,.session=1,.serial=1,
        .key={.media={1},.block={2},.size=MEDIA_STRIDE},.want=255};
    uint64_t interval = MD_TREE_LEASE*100;
    uint64_t sent[] = {1,1,interval,interval+1};
    for (unsigned i = 0; i < 4; i++) {
        status->serial = sent[i];
        receive_wire(s,&input,1);
        uasync_poll(ua,0);
        if (i == 1 || i == 2) { REQUIRE(!packet_count); continue; }
        REQUIRE(packet_count == 1);
        struct packet answer = take_packet();
        const struct media_pkt_plan* ack = (const void*)answer.data;
        REQUIRE(answer.to == CLIENT && answer.len == MEDIA_PLAN_HEADER && ack->subcmd == MEDIA_SUBCMD_PLAN);
        REQUIRE(!ack->count && ack->report == sent[i] && ack->session == status->session);
    }
    capture_blocks = 0;
    destroy(s);
    puts("PLAN acknowledges a fresh heartbeat arriving right behind a delayed one without duplicate replies: PASS");
}

static void test_plan_control_only(void) {
    reset_query();
    struct UTUN_INSTANCE* c = instance(CLIENT);
    c->md.planner = 1;
    capture_blocks = 1;
    REQUIRE(!sqlite3_exec(c->topo_sqlite_db, "UPDATE peers_" GROUP_KEY
        " SET adm_tags='{\"supernode\":\"yes\"}' WHERE node_id=fixture_node(512)", NULL, NULL, NULL));
    struct media_index_result file = result(1);
    file.file_size = file.block_size = MEDIA_STRIDE;
    struct packet input = {.from=media_fixture_id(1003),.to=CLIENT,.group=GROUP,.len=sizeof(struct media_plan_status)};
    struct media_plan_status* status = (void*)input.data;
    *status = (struct media_plan_status){.subcmd=MEDIA_SUBCMD_PLAN_STATUS,.session=1,.serial=1,.key={.size=MEDIA_STRIDE},.want=255};
    memcpy(status->key.media,file.media_id,16);
    memcpy(status->key.block,file.block_ids,16);
    REQUIRE(md_plan_publish(&c->md,GROUP,c->my_ed25519_pubkey,status) < 0 && !packet_count && !c->md.trees);
    receive_wire(c,&input,1);
    uasync_poll(ua,0);
    REQUIRE(take_packet().data[0] == MEDIA_SUBCMD_PLAN && !packet_count);
    REQUIRE(md_plan_managing(&c->md,GROUP,file.media_id) && !md_plan_managing(&c->md,GROUP,(uint8_t[16]){4}));
    char path[512];
    snprintf(path,sizeof(path),"%s/result.bin",directory);
    unsigned opens = cm_opens;
    REQUIRE(media_download_start(c,GROUP,&file,path,directory,media_test_public(SERVER,(uint8_t[32]){0}),
                                 completed,NULL,NULL,NULL,0) < 0);
    REQUIRE(!download(c) && !done_count && !packet_count);
    struct packet ask = {.from=input.from,.to=CLIENT,.group=GROUP,.len=MEDIA_BLOCK_REQ_SIZE};
    struct media_pkt_block_req* req = (void*)ask.data;
    *req = (struct media_pkt_block_req){.subcmd=MEDIA_SUBCMD_RESERVE,.lanes=3,.negotiate=MEDIA_GRANT_PLAN};
    memcpy(req->media_id,file.media_id,16);
    memcpy(req->block_id,file.block_ids,16);
    REQUIRE(!media_index_generate_uuid(req->transfer_id));
    receive_wire(c,&ask,1);
    struct packet answer = take_packet();
    REQUIRE(answer.data[0] == MEDIA_SUBCMD_BLOCK_DONE && ((struct media_pkt_block_done*)answer.data)->status == MEDIA_BLOCK_UNAVAILABLE);
    REQUIRE(!packet_count && cm_opens == opens && !c->md.tx.used_slots && !c->md.future[0].deadline);
    // После завершения управления можно начать загрузку. Пока она идёт,
    // новая регистрация не может сделать загрузчик координатором.
    c->md.trees->touched = get_time_tb()-2*MD_TREE_STALE;
    REQUIRE(!md_plan_managing(&c->md,GROUP,file.media_id));
    start(c,&file);
    REQUIRE(download(c));
    status->serial++;
    receive_wire(c,&input,1);
    REQUIRE(!c->md.trees);
    capture_blocks = 0;
    destroy(c);
    media_index_result_free(&file);
    puts("Coordinator and file endpoint are mutually exclusive per attachment, including early RESERVE: PASS");
}

int main(void) {
    debug_config_init(); debug_set_level(DEBUG_LEVEL_ERROR);
    if (getenv("UTUN_TEST_DEBUG")) debug_set_category_level(DEBUG_CATEGORY_MEDIA, DEBUG_LEVEL_DEBUG);
    ua = uasync_create(); REQUIRE(ua);
    snprintf(directory, sizeof(directory), "/tmp/utun-query-XXXXXX"); REQUIRE(!test_mkdtemp(directory));
    test_plan_heartbeat();
    test_plan_control_only();
    test_author_check(NO_CATALOG); test_author_check(AUTHOR_CATALOG);
    test_author_check(LATE_CATALOG); test_author_check(ONLY_AUTHOR); test_author_check(AUTHOR_PLAN);
    test_bounds_and_identity(); test_catalog_neighbors(); test_paging(); test_busy_slot(); test_manual_queue(); test_first_byte_retry(); test_peer_limit();
    test_local_catalog(); test_holder_selection(); test_partial_and_timeout();
    test_peer_reuse_and_completion(); test_large_file_and_live_deadline(); test_failures_and_restart();
    test_discovery(DISCOVERY_OFFLINE); test_discovery(DISCOVERY_STALL); test_discovery(DISCOVERY_ROUTE_LOSS);
    test_discovery_batch(); test_discovery_wakeup();
    REQUIRE(!test_remove_tree(directory)); uasync_destroy(ua, 0);
    puts("media QUERY regressions: PASS"); return 0;
}
