/* Приём и relay: реальные подписи/файлы/SQLite/очереди router, ошибки I/O и повторный вход из callbacks. */
#define MEDIA_TEST_CM
#include "media_delivery_fixture.h"
#include "../src/media_delivery/media_probe.h"
#include "../src/media_delivery/media_plan.h"
#include "../src/chat/member_sync.h"
#include "../src/media_async/media_async.h"
#include <errno.h>

enum io_fault { IO_NONE, IO_WRITE, IO_READ, IO_SEEK, IO_CLOSE, IO_FLUSH, IO_RENAME, IO_HASH };
static enum io_fault fault;
static int fault_skip, fault_hits;

static int fail_io(enum io_fault operation) {
    if (fault != operation) return 0;
    if (fault_skip > 0) { fault_skip--; return 0; }
    fault = IO_NONE; fault_hits++; errno = ENOSPC; return 1;
}

size_t __real_fwrite(const void*, size_t, size_t, FILE*);
size_t __wrap_fwrite(const void* bytes, size_t size, size_t count, FILE* file) {
    if (file != stdout && file != stderr && fail_io(IO_WRITE)) return 0;
    return __real_fwrite(bytes, size, count, file);
}
size_t __real_fread(void*, size_t, size_t, FILE*);
size_t __wrap_fread(void* bytes, size_t size, size_t count, FILE* file) {
    if (fail_io(IO_READ)) return 0;
    return __real_fread(bytes, size, count, file);
}
#ifdef __GLIBC__
size_t __real___fread_chk(void*, size_t, size_t, size_t, FILE*);
size_t __wrap___fread_chk(void* bytes, size_t capacity, size_t size, size_t count, FILE* file) {
    if (fail_io(IO_READ)) return 0;
    return __real___fread_chk(bytes, capacity, size, count, file);
}
#endif
int __real_fseeko(FILE*, off_t, int);
int __wrap_fseeko(FILE* file, off_t offset, int origin) {
    return fail_io(IO_SEEK) ? -1 : __real_fseeko(file, offset, origin);
}
int __real_fclose(FILE*);
int __wrap_fclose(FILE* file) {
    int failed = fail_io(IO_CLOSE), rc = __real_fclose(file);
    return failed ? EOF : rc; // Дескриптор закрывается и при моделируемой ошибке.
}
int __real_fflush(FILE*);
int __wrap_fflush(FILE* file) {
    return file && file != stdout && file != stderr && fail_io(IO_FLUSH) ? EOF : __real_fflush(file);
}
int __real_rename(const char*, const char*);
int __wrap_rename(const char* source, const char* destination) {
    return fail_io(IO_RENAME) ? -1 : __real_rename(source, destination);
}
int __real_ma_sha256_file(const char*, uint8_t[32]);
int __wrap_ma_sha256_file(const char* path, uint8_t hash[32]) {
    return fail_io(IO_HASH) ? -1 : __real_ma_sha256_file(path, hash);
}

struct fixture { struct UTUN_INSTANCE *server, *client; struct media_index_result metadata; };

static struct fixture ready(unsigned size) {
    reset(); fault = IO_NONE; fault_skip = fault_hits = 0;
    struct fixture f = {.server = instance(SERVER), .client = instance(CLIENT), .metadata = result(1)};
    f.metadata.file_size = f.metadata.block_size = size;
    uint8_t* bytes = u_malloc(size); REQUIRE(bytes);
    for (unsigned i = 0; i < size; i++) bytes[i] = (uint8_t)i;
    unsigned length;
    REQUIRE(sc_ed25519_sign(author_key, bytes, size, f.metadata.block_sigs) == SC_OK);
    REQUIRE(EVP_Digest(bytes, size, f.metadata.content_hash, &length, EVP_sha256(), NULL) == 1 && length == 32);
    u_free(bytes);
    seed(f.server, &f.metadata, 1, 2, 0); start(f.client, &f.metadata);
    struct packet response = answer(f.server); receive(f.client, &response);
    REQUIRE(download(f.client) && download(f.client)->blocks[0].state == (cm_hold ? MD_BLK_CONN : MD_BLK_REQ) && !packet_count);
    return f;
}

static void finish(struct fixture* f) {
    fault = IO_NONE; sent_hook = NULL; capture_blocks = 0;
    destroy(f->client); destroy(f->server); media_index_result_free(&f->metadata);
    char path[512]; snprintf(path, sizeof(path), "%s/result.bin", directory); remove(path);
    snprintf(path, sizeof(path), "%s/media", directory); if (!access(path, F_OK)) REQUIRE(!test_remove_tree(path));
}
static void poll_ready(void);

static struct packet chunk_packet(struct UTUN_INSTANCE* inst, uint32_t offset, uint16_t length) {
    struct media_download* dl = download(inst); REQUIRE(dl);
    struct media_download_block* b = &dl->blocks[0];
    struct packet p = {.from = fixture_address(b->holders[b->holder_idx]), .to = inst->node_id,
        .group = dl->group_id, .len = MEDIA_BLOCK_CHUNK_HDR_SIZE + length};
    REQUIRE(p.len <= sizeof(p.data));
    struct media_pkt_block_chunk* ch = (struct media_pkt_block_chunk*)p.data;
    ch->subcmd = MEDIA_SUBCMD_BLOCK_CHUNK; ch->offset = offset; ch->data_len = length;
    memcpy(ch->media_id, dl->media_id, 16); memcpy(ch->block_id, b->block_id, 16); memcpy(ch->transfer_id, b->transfer_id, 16);
    for (unsigned i = 0; i < length; i++) p.data[sizeof(*ch) + i] = (uint8_t)(offset + i);
    return p;
}

static struct packet done_packet(struct UTUN_INSTANCE* inst) {
    struct media_download* dl = download(inst); REQUIRE(dl);
    struct media_download_block* b = &dl->blocks[0];
    struct packet p = {.from = fixture_address(b->holders[b->holder_idx]), .to = inst->node_id, .group = dl->group_id, .len = MEDIA_BLOCK_DONE_SIZE};
    struct media_pkt_block_done* done = (struct media_pkt_block_done*)p.data;
    done->subcmd = MEDIA_SUBCMD_BLOCK_DONE; done->total_size = b->expected_size;
    memcpy(done->media_id, dl->media_id, 16); memcpy(done->block_id, b->block_id, 16); memcpy(done->transfer_id, b->transfer_id, 16);
    return p;
}

static void unchanged(struct UTUN_INSTANCE* inst, const struct packet* packet) {
    struct media_download* dl = download(inst), snapshot = *dl;
    struct media_download_block block = dl->blocks[0];
    receive(inst, packet);
    REQUIRE(download(inst) == dl && !memcmp(&snapshot, dl, sizeof(snapshot)) && !memcmp(&block, dl->blocks, sizeof(block)));
}

/* DATA с чужим UUID и уже перенесённой полосой не продлевают таймаут. */
static struct packet lane_packet(struct UTUN_INSTANCE* client, struct md_pull* w, uint32_t pos, uint16_t bytes) {
    struct packet p = chunk_packet(client, pos, bytes);
    p.from = fixture_address(download(client)->blocks->holders[w->holder]);
    memcpy(((struct media_pkt_block_chunk*)p.data)->transfer_id, w->id, 16);
    return p;
}

static unsigned one_lane(unsigned mask) {
    REQUIRE(mask && !(mask & (mask-1)));
    unsigned lane = 0;
    while (!(mask & (1u<<lane))) lane++;
    return lane;
}

static void confirm_source(struct UTUN_INSTANCE* client) {
    struct media_download* dl = download(client);
    struct md_pull* w = dl->checks;
    REQUIRE(w->checking && w->started && dl->blocks->primary.lanes == 255);
    struct packet offer = done_packet(client);
    offer.from = fixture_address(dl->blocks->holders[w->holder]);
    struct media_pkt_block_done* done = (void*)offer.data;
    offer.len = sizeof(struct media_pkt_probe_reply);
    ((struct media_pkt_probe_reply*)offer.data)->available = 1;
    done->status = MEDIA_BLOCK_READY;
    memcpy(done->transfer_id,w->id,16);
    for (unsigned i = 0; i < MEDIA_LANES; i++) done->ready[i] = md_lane_size(done->total_size,i);
    receive(client, &offer);
    REQUIRE(!w->started && dl->extra->started && memcmp(dl->extra->id,done->transfer_id,16));
    unchanged(client,&offer);
}

/* Отказ текущего узла оставляет выбор между новым адресом и измеренным путём. */
static void test_supplier_priority(void) {
    for (int variant = 0; variant < 4; variant++) {
        struct fixture f = ready(8*MEDIA_STRIDE);
        struct media_download* dl = download(f.client);
        struct media_download_block* b = dl->blocks;
        int old = b->holder_idx, unknown = 1-old, proven = b->num_holders++;
        media_test_public(media_fixture_id(1003),b->holders[proven]);
        b->rates[proven] = 100000;
        uint64_t now = get_time_tb();
        b->candidates[proven].useful_tb = variant == 2 ? 0 : now;
        if (variant == 1) {
            memcpy(dl->author_pubkey,b->holders[unknown],32);
            b->author_tried = 1;
            b->probes = 3;
        }
        if (variant == 3) b->candidates[proven].until = now+10000; // Нет нужной части.
        struct packet busy = {.from=fixture_address(b->holders[old]),.group=GROUP,.len=sizeof(struct media_pkt_block_overloaded)};
        struct media_pkt_block_overloaded* ov = (void*)busy.data;
        ov->subcmd = MEDIA_SUBCMD_BLOCK_OVERLOADED;
        memcpy(ov->media_id,dl->media_id,16);
        memcpy(ov->block_id,b->block_id,16);
        memcpy(ov->transfer_id,b->transfer_id,16);
        receive(f.client,&busy);
        REQUIRE(b->primary.started && b->holder_idx == (variant < 2 ? proven : unknown));
        finish(&f);
    }
    puts("recent supplier, author fallback, unknown speed and negative READY: PASS");
}

/* Сбой постановки нового запроса не должен отменять ещё работающий старый. */
static void test_failed_handoff(void) {
    struct fixture f = ready(8*MEDIA_STRIDE);
    struct media_download* dl = download(f.client);
    struct packet head = chunk_packet(f.client,0,4096);
    receive(f.client,&head);
    struct media_download_block* b = dl->blocks;
    struct md_pull* w = dl->checks;
    struct packet answer = done_packet(f.client);
    struct media_pkt_probe_reply* r = (void*)answer.data;
    answer.len = sizeof(*r);
    answer.from = fixture_address(b->holders[w->holder]);
    r->available = r->complete = 1;
    r->done.status = MEDIA_BLOCK_READY;
    memcpy(r->done.transfer_id,w->id,16);
    capture_blocks = 1;
    b->primary.last[1] -= 5000;
    fail_send = MEDIA_SUBCMD_BLOCK_REQ;
    receive(f.client,&answer);
    fail_send = 0;
    REQUIRE(packet_count == 1 && packets[0].data[0] == MEDIA_SUBCMD_RELEASE && dl->inflight == 1 && !dl->extra->started);
    REQUIRE(b->primary.started && b->primary.lanes == 255);
    finish(&f);
}

/* Быстрый узел может взять отставшую полосу при заполненном лимите.
 * После DONE следующая работа начинается по карте из ответа без новой пробы. */
static void test_reuse_supplier(void) {
    for (int completed = 0; completed <= 1; completed++) {
        struct fixture f = ready(4*MEDIA_STRIDE);
        struct media_download* dl = download(f.client);
        dl->peer_limit = 2;
        struct media_download_block* b = dl->blocks;
        struct packet head = chunk_packet(f.client,0,4096);
        receive(f.client,&head);
        b->primary.last[1] -= MEDIA_DL_STALL_TIMEOUT_TB;
        confirm_source(f.client);
        struct md_pull* w = dl->extra;
        int h = w->holder;
        REQUIRE(w->lanes == 2);
        for (int i = 0; i < (completed ? 4 : 1); i++) {
            struct packet data = lane_packet(f.client,w,4096+i*MEDIA_STRIDE,4096);
            receive(f.client,&data);
        }
        b->primary.last[2] -= MEDIA_DL_STALL_TIMEOUT_TB;
        if (completed) {
            struct packet end = done_packet(f.client);
            end.from = fixture_address(b->holders[h]);
            struct media_pkt_block_done* done = (void*)end.data;
            memcpy(done->transfer_id,w->id,16);
            done->ready[2] = 4096;
            receive(f.client,&end);
            REQUIRE(!w->started);
        } else {
            b->candidates[h].ready[2] = 4096;
            b->candidates[h].until = get_time_tb()+10000;
        }
        REQUIRE(!md_dl_check_stall(dl,get_time_tb()));
        struct md_pull* added = completed ? w : w+1;
        REQUIRE(added->started && added->holder == h && added->lanes == 4);
        REQUIRE(b->primary.lanes == 253 && dl->inflight == (completed ? 2 : 3));
        if (!completed) REQUIRE(w->started && w->lanes == 2 && memcmp(added->id,w->id,16));
        struct packet next = lane_packet(f.client,added,8192,4096);
        receive(f.client,&next);
        REQUIRE(b->received.bytes[2] == 4096 && b->primary.lanes == 249);
        media_download_peer_closed(f.client,GROUP,b->holders[h]);
        REQUIRE(!w->started && !added->started && dl->inflight == 1 && b->primary.started);
        finish(&f);
    }
    puts("supplier reuse at limit, DONE continuation and peer close: PASS");
}

/* Тайм-аут не оживляет старую карту и не портит свежий DONE, пришедший во время пробы. */
static void test_probe_expiry(void) {
    for (int fresh = 0; fresh <= 1; fresh++) {
        struct fixture f = ready(8*MEDIA_STRIDE);
        struct media_download* dl = download(f.client);
        struct media_download_block* b = dl->blocks;
        struct md_pull* w = dl->checks;
        REQUIRE(w->started && w->checking);
        struct md_candidate* c = b->candidates+w->holder;
        uint64_t now = get_time_tb();
        c->ready[1] = 4096;
        c->until = fresh ? now+10000 : now-1;
        b->primary.last[1] -= MEDIA_DL_STALL_TIMEOUT_TB;
        w->progress = now;
        REQUIRE(!md_dl_check_stall(dl,now));
        REQUIRE(!w->started && c->probe_retry >= now+40000);
        poll_ready();
        REQUIRE(!!dl->extra->started == fresh && b->primary.lanes == 255);
        REQUIRE(c->until <= now);
        finish(&f);
    }
    puts("probe timeout preserves independent READY/DONE expiry: PASS");
}

/* Переполнение счётчика, смена эпохи и следующие пакеты той же очереди. */
static void test_request_queue(void) {
    for (int reset_epoch = 0; reset_epoch <= 1; reset_epoch++) {
        struct fixture f = ready(8*MEDIA_STRIDE);
        struct media_download* dl = download(f.client);
        struct media_download_block* b = dl->blocks;
        int h = dl->checks->holder;
        struct ETCP_ROUTER_CONN* r = etcp_router_conn_get_key(f.client,GROUP,b->holders[h],ETCP_RT_ID_MEDIA_DELIVERY);
        REQUIRE(r && r->reset_id);
        struct md_candidate* c = b->candidates+h;
        c->request_epoch = r->reset_id;
        c->request_end = 0;
        r->tx_sent = UINT32_MAX;
        r->tx_seq = 2;
        c->ready[1] = 4096;
        c->until = get_time_tb()+10000;
        b->primary.last[1] -= MEDIA_DL_STALL_TIMEOUT_TB;
        REQUIRE(!md_dl_check_stall(dl,get_time_tb()));
        REQUIRE(c->deferred && !dl->extra->started && b->primary.lanes == 255);
        if (reset_epoch) r->reset_id++;
        else r->tx_sent = 0;
        REQUIRE(!md_dl_check_stall(dl,get_time_tb()));
        poll_ready();
        REQUIRE(!c->deferred && dl->extra->started && dl->extra->lanes == 2);
        finish(&f);
    }
    puts("queued request deferred until send or channel reset: PASS");
}

static void test_first_data_guard(void) {
    struct fixture f = ready(8*MEDIA_STRIDE);
    struct media_download* dl = download(f.client);
    struct media_download_block* b = dl->blocks;
    struct packet head = chunk_packet(f.client,0,4096);
    receive(f.client,&head);
    int h = dl->checks->holder;
    struct md_candidate* c = b->candidates+h;
    c->ready[1] = 4096;
    c->until = get_time_tb()+10000;
    REQUIRE(!md_dl_check_stall(dl,get_time_tb()));
    REQUIRE(!dl->extra->started && b->primary.lanes == 255);
    b->primary.last[1] -= 5000;
    cm_hold = 1;
    unsigned opened = cm_opens;
    REQUIRE(!md_dl_check_stall(dl,get_time_tb()));
    poll_ready();
    REQUIRE(cm_opens == opened+1 && dl->extra->connecting && b->primary.lanes == 255);
    struct CONN_MGR_HANDLE* extra_cm = cm_last;
    cm_emit(extra_cm,CONN_EVENT_UP);
    cm_hold = 0;
    poll_ready();
    REQUIRE(dl->extra->started && dl->extra->lanes == 2);
    b->primary.last[2] -= MEDIA_DL_STALL_TIMEOUT_TB;
    c->ready[2] = 4096;
    c->until = get_time_tb()+10000;
    REQUIRE(!md_dl_check_stall(dl,get_time_tb()));
    REQUIRE(!dl->extra[1].started && b->primary.lanes == 255);
    struct packet data = lane_packet(f.client,dl->extra,4096,4096);
    receive(f.client,&data);
    REQUIRE(!md_dl_check_stall(dl,get_time_tb()));
    REQUIRE(dl->extra[1].started && dl->extra[1].lanes == 4);
    cm_emit(extra_cm,CONN_EVENT_DOWN);
    poll_ready();
    REQUIRE(b->primary.started && !dl->extra[0].started && !dl->extra[1].started);
    finish(&f);
    puts("early parallel trial waits for useful DATA before taking a second stripe: PASS");
}

/* Медленная полоса регулярно получает DATA. Более быстрой отдаём её только
 * после измеримого опережения, без новой пробы и без свободного слота. */
static void test_lane_lag(void) {
    struct fixture f = ready(10*MEDIA_STRIDE);
    struct media_download* dl = download(f.client);
    dl->peer_limit = 2;
    struct media_download_block* b = dl->blocks;
    struct packet head = chunk_packet(f.client,0,4096);
    receive(f.client,&head);
    b->primary.last[1] -= 5000;
    confirm_source(f.client);
    struct md_pull* fast = dl->extra;
    REQUIRE(fast->lanes == 2);
    for (unsigned i = 0; i < 6; i++) {
        struct packet data = lane_packet(f.client,fast,4096+i*MEDIA_STRIDE,4096);
        receive(f.client,&data);
    }
    for (unsigned i = 0; i < 2; i++) {
        struct packet data = chunk_packet(f.client,8192+i*MEDIA_STRIDE,4096);
        receive(f.client,&data);
    }
    b->primary.started -= 6000;
    b->primary.interval[2] = 2000;
    b->candidates[fast->holder].first_tb = 400;
    fast->interval[1] = 1500;
    REQUIRE(!md_dl_check_stall(dl,get_time_tb()) && !dl->extra[1].started);
    fast->interval[1] = 500;
    REQUIRE(!md_dl_check_stall(dl,get_time_tb()));
    REQUIRE(dl->extra[1].started && dl->extra[1].holder == fast->holder && dl->extra[1].lanes == 4);
    REQUIRE(b->primary.lanes == 253 && dl->inflight == 3);
    struct packet next = lane_packet(f.client,dl->extra+1,8192+2*MEDIA_STRIDE,4096);
    receive(f.client,&next);
    REQUIRE(b->primary.lanes == 249);
    finish(&f);
    puts("lagging active stripe switches to a measured faster supplier: PASS");
}

/* Две проверки другой полосы ждут ответа. Из двух полос одного UUID стоит только первая. */
static void test_stalled_lane_search(int resumed, int busy) {
    struct fixture f = ready(8*MEDIA_STRIDE);
    struct media_download* dl = download(f.client);
    struct media_download_block* b = dl->blocks;
    struct packet head = chunk_packet(f.client,0,4096);
    receive(f.client,&head);
    poll_ready();
    REQUIRE(b->num_holders == 2 && dl->checks[0].started);
    for (int h = 2; h < 4; h++) media_test_public(media_fixture_id(1000+h),b->holders[h]);
    b->num_holders = 4;
    b->primary.lanes = 3;
    b->checked = 15;
    uint64_t now = get_time_tb();
    b->search_at = now+40000;
    dl->checks[0].lanes = 4;
    dl->checks[1] = (struct md_pull){.started=now,.progress=now+40000,.checking=1,.holder=2,.lanes=4};
    unsigned mask = 1u<<busy;
    b->primary.last[busy] = now-MEDIA_DL_STALL_TIMEOUT_TB+1000;
    b->primary.last[1-busy] = now;
    struct md_pull* w = dl->checks+2;
    REQUIRE(!md_dl_check_stall(dl,now) && !w->started);
    b->primary.last[busy] -= 1001;
    REQUIRE(!md_dl_check_stall(dl,get_time_tb()));
    REQUIRE(w->started && w->checking && w->holder == 3 && w->stalled && w->lanes == mask && dl->inflight == 1);
    REQUIRE(!md_dl_check_stall(dl,get_time_tb()) && !dl->checks[3].started && b->checked == 15);
    struct packet reply = done_packet(f.client);
    struct media_pkt_probe_reply* r = (void*)reply.data;
    reply.from = fixture_address(b->holders[3]);
    reply.len = sizeof(*r);
    r->done.status = MEDIA_BLOCK_READY;
    memcpy(r->done.transfer_id,w->id,16);
    if (busy) {
        media_test_public(media_fixture_id(1004),b->holders[4]);
        b->num_holders++;
        receive(f.client,&reply);
        REQUIRE(w->started && w->stalled && w->holder == 4 && w->lanes == mask);
        REQUIRE((w->visited & 8) && dl->inflight == 1 && b->primary.lanes == 3);
        reply.from = fixture_address(b->holders[4]);
        memcpy(r->done.transfer_id,w->id,16);
    }
    r->available = 1;
    r->offer = mask;
    r->done.ready[busy] = 3*MEDIA_PIECE_BYTES;
    if (resumed) {
        struct packet next = chunk_packet(f.client,MEDIA_STRIDE,4096);
        receive(f.client,&next);
    }
    receive(f.client,&reply);
    poll_ready();
    REQUIRE(!w->started && dl->checks[0].started && dl->checks[1].started);
    if (resumed) REQUIRE(!dl->extra->started && b->primary.lanes == 3);
    else REQUIRE(dl->extra->started && dl->extra->holder == 3+busy && dl->extra->lanes == mask && b->primary.lanes == 3 && dl->extra->previous);
    finish(&f);
    puts("stalled stripe: separate CHECK alongside free search, revalidate old progress before handoff: PASS");
}

/* Загрузка продвигается, нет свободной или простаивающей полосы.
 * Очередной обход отложен, одна проверка ещё в пути. */
static void test_periodic_search(void) {
    struct fixture f = ready(8*MEDIA_STRIDE);
    struct media_download* dl = download(f.client);
    struct media_download_block* b = dl->blocks;
    struct packet head = chunk_packet(f.client,0,4096);
    receive(f.client,&head);
    REQUIRE(b->num_holders == 2 && dl->checks[0].started);
    for (int h = 2; h < 4; h++) media_test_public(media_fixture_id(1000+h),b->holders[h]);
    b->num_holders = 4;
    b->checked = 15;
    uint64_t now = get_time_tb();
    b->search_at = now+40000;
    b->candidates[2].last_probe = now-20000;
    REQUIRE(!md_dl_check_stall(dl,now) && !dl->checks[1].started);
    REQUIRE(dl->compare_at > now && dl->compare_at <= get_time_tb()+10000);
    dl->compare_at = now;
    REQUIRE(!md_dl_check_stall(dl,now));
    REQUIRE(dl->checks[1].started && dl->checks[1].checking && dl->checks[1].holder == 3);
    REQUIRE(!dl->checks[2].started && dl->inflight == 1 && b->primary.lanes == 255);
    REQUIRE(!md_dl_check_stall(dl,get_time_tb()) && !dl->checks[2].started);
    dl->compare_at = now;
    REQUIRE(!md_dl_check_stall(dl,get_time_tb()));
    REQUIRE(dl->checks[2].started && dl->checks[2].holder == 2 && dl->inflight == 1);
    REQUIRE(!dl->checks[3].started && b->search_at == now+40000);
    finish(&f);
    puts("periodic comparison rotates idle candidates without duplicating pending checks or taking DATA slots: PASS");
}

/* Первое DATA пробы запускает замер. До этого основной путь мог уйти вперёд.
 * После старта оба поставщика продолжают от своих позиций. */
static void test_comparison_run(unsigned before, unsigned current, unsigned trial, int win) {
    struct fixture f = ready(8*MEDIA_STRIDE);
    struct media_download* dl = download(f.client);
    struct media_download_block* b = dl->blocks;
    dl->peer_limit = 2;
    dl->checks->periodic = 1;
    confirm_source(f.client);
    struct md_comparison* r = &dl->comparison;
    struct md_pull* w = dl->extra;
    REQUIRE(r->trial == w && !r->start && r->current == &b->primary && b->primary.lanes == 255);
    unsigned lane = r->lane, bit = 1u<<lane, off = lane*4096;
    REQUIRE(w->lanes == bit && dl->inflight == 2);
    for (unsigned i = 0; i < before; i++) {
        struct packet p = chunk_packet(f.client,off+i*MEDIA_STRIDE,4096);
        receive(f.client,&p);
    }
    REQUIRE(!r->start);
    struct packet head = lane_packet(f.client,w,off,4096);
    receive(f.client,&head);
    REQUIRE(r->start && r->deadline == r->start+2000);
    REQUIRE(r->base[0] == before*4096 && r->base[1] == 4096);
    REQUIRE(b->received.bytes[lane] == (before ? before : 1)*4096);
    if (win < 0) {
        media_download_peer_closed(f.client,GROUP,b->holders[w->holder]);
        REQUIRE(!r->trial && !w->started && b->primary.lanes == 255);
    } else {
        for (unsigned i = 1; i <= trial; i++) {
            struct packet p = lane_packet(f.client,w,off+i*MEDIA_STRIDE,4096);
            receive(f.client,&p);
        }
        for (unsigned i = 0; i < current; i++) {
            struct packet p = chunk_packet(f.client,off+(before+i)*MEDIA_STRIDE,4096);
            receive(f.client,&p);
        }
        unsigned end = before+current > 1+trial ? before+current : 1+trial;
        REQUIRE(b->received.bytes[lane] == end*4096 && dl->rx_bytes == end*4096);
        struct packet old_next = chunk_packet(f.client,off+end*MEDIA_STRIDE,4096);
        struct packet new_next = lane_packet(f.client,w,off+end*MEDIA_STRIDE,4096);
        r->deadline = get_time_tb();
        REQUIRE(!md_dl_check_stall(dl,get_time_tb()) && !r->trial);
        REQUIRE(!!w->started == win && b->primary.lanes == (win ? 255-bit : 255));
        REQUIRE(dl->inflight == 1+win);

        // Первая часть после решения уже в пути от обоих. Право записи есть только у победителя.
        unchanged(f.client,win ? &old_next : &new_next);
        receive(f.client,win ? &new_next : &old_next);
        REQUIRE(b->received.bytes[lane] == (end+1)*4096 && dl->rx_bytes == (end+1)*4096);
    }
    finish(&f);
}

static void test_comparison(void) {
    test_comparison_run(1,0,1,1);  // Кандидат быстрее.
    test_comparison_run(1,1,0,0);  // Основной быстрее.
    test_comparison_run(1,1,1,0);  // Полное равенство.
    test_comparison_run(1,0,0,-1); // Канал пробы закрылся.
    test_comparison_run(0,1,1,1);  // Две новые части, у основного один дубль.
    test_comparison_run(0,0,0,1);  // Единственная часть пришла от кандидата.
    test_comparison_run(0,1,0,0);  // Основной догнал кандидата.
    test_comparison_run(2,1,1,0);  // По одной части, основной всё ещё впереди.
    test_comparison_run(2,0,1,1);  // Кандидат быстрее и уже догнал.
    test_comparison_run(3,0,1,0);  // Кандидат быстрее, но не догнал.
    puts("DATA comparison starts on first packet, unique writes, rate, cursor, tie and disconnect: PASS");
}

/* До третьего разного соперника повтор не засчитывается. Пауза охватывает
 * и неизвестного прежде кандидата, но не мешает восстановлению после сбоя. */
static void test_comparison_pause(void) {
    for (int stalled = 0; stalled <= 1; stalled++) {
        struct fixture f = ready(8*MEDIA_STRIDE);
        struct media_download* dl = download(f.client);
        struct media_download_block* b = dl->blocks;
        struct packet head = chunk_packet(f.client,0,4096);
        receive(f.client,&head);
        int first = dl->checks->holder;
        for (int h = 2; h <= 4; h++) media_test_public(media_fixture_id(1000+h),b->holders[h]);
        b->num_holders = 5;
        int rivals[] = {first,2,first,3};
        for (int i = 0; i < 4; i++) {
            struct md_pull* check = dl->checks;
            check->holder = rivals[i];
            check->checking = check->periodic = 1;
            check->started = get_time_tb();
            check->progress = check->started+20000;
            check->id[0] = 50+i;
            confirm_source(f.client);
            REQUIRE(dl->comparison.trial);
            dl->comparison.deadline = get_time_tb();
            REQUIRE(!md_dl_check_stall(dl,get_time_tb()));
            REQUIRE(!dl->comparison.trial && dl->inflight == 1);
            REQUIRE(!!dl->stable_until == (i == 3));
        }
        REQUIRE(dl->stable_holder == b->primary.holder);
        dl->compare_at = get_time_tb();
        REQUIRE(!md_dl_check_stall(dl,get_time_tb()));
        REQUIRE(!dl->checks->started && dl->stable_until);
        if (stalled) b->candidates[b->primary.holder].useful_tb -= MEDIA_DL_STALL_TIMEOUT_TB;
        else dl->stable_until = get_time_tb();
        REQUIRE(!md_dl_check_stall(dl,get_time_tb()));
        REQUIRE(!dl->stable_until && dl->checks->started && dl->checks->periodic);
        finish(&f);
    }
    puts("three distinct rivals pause all periodic comparisons until expiry or stall: PASS");
}

static void test_full_supplier_search(void) {
    struct fixture f = ready(8*MEDIA_STRIDE);
    struct media_download* dl = download(f.client);
    struct media_download_block* b = dl->blocks;
    dl->peer_limit = 2;
    struct packet head = chunk_packet(f.client,0,4096);
    receive(f.client,&head);
    b->primary.last[1] -= MEDIA_DL_STALL_TIMEOUT_TB;
    confirm_source(f.client);
    struct md_pull* extra = dl->extra;
    struct packet data = lane_packet(f.client,extra,4096,4096);
    receive(f.client,&data);
    int h = b->num_holders++;
    media_test_public(media_fixture_id(1003),b->holders[h]);
    b->candidates[extra->holder].until = 0;
    b->checked = (UINT64_C(1)<<extra->holder) | (UINT64_C(1)<<b->primary.holder);
    b->primary.last[2] -= MEDIA_DL_STALL_TIMEOUT_TB;
    uint64_t now = get_time_tb();
    REQUIRE(!md_dl_check_stall(dl,now));
    // У основного поставщика замерла одна полоса. Третий пока не может взять работу.
    REQUIRE(!dl->checks[0].started && b->search_limited && b->search_at > now && dl->inflight == 2);
    REQUIRE(!md_dl_check_stall(dl,now) && !dl->checks[0].started);
    extra->last[1] -= MEDIA_DL_STALL_TIMEOUT_TB;
    REQUIRE(!md_dl_check_stall(dl,now));
    // Теперь целиком остановился второй поставщик. В тот же момент допускаем замену.
    int found = 0;
    for (int i = 0; i < MD_SEARCH_MAX; i++) found += dl->checks[i].started && dl->checks[i].holder == h;
    REQUIRE(found == 1 && dl->inflight == 2 && extra->started);
    finish(&f);
    puts("full supplier limit: partial stall waits, full stall probes immediately without cancellation: PASS");
}

static void test_supplier_replacement(void) {
    struct fixture f = ready(8*MEDIA_STRIDE);
    struct media_download* dl = download(f.client);
    struct media_download_block* b = dl->blocks;
    dl->peer_limit = 2;
    struct packet head = chunk_packet(f.client,0,4096);
    receive(f.client,&head);
    b->primary.last[1] -= MEDIA_DL_STALL_TIMEOUT_TB;
    confirm_source(f.client);
    struct md_pull* a = dl->extra;
    struct packet data = lane_packet(f.client,a,4096,4096);
    receive(f.client,&data);
    b->primary.last[2] -= MEDIA_DL_STALL_TIMEOUT_TB;
    REQUIRE(!md_dl_check_stall(dl,get_time_tb()));
    REQUIRE(a->lanes == 2 && a[1].lanes == 4 && a->holder == a[1].holder);
    struct packet next = lane_packet(f.client,a+1,8192,4096);
    receive(f.client,&next);
    a->last[1] -= MEDIA_DL_STALL_TIMEOUT_TB;
    a[1].last[2] -= MEDIA_DL_STALL_TIMEOUT_TB;
    int h = b->num_holders++;
    media_test_public(media_fixture_id(1003),b->holders[h]);
    struct md_candidate* c = b->candidates+h;
    c->ready[1] = 8192;
    c->until = get_time_tb()+10000;
    REQUIRE(!md_dl_check_stall(dl,get_time_tb()));
    REQUIRE(a->started && a[1].started && !a[2].started);
    c->ready[2] = 8192;
    fail_send = MEDIA_SUBCMD_BLOCK_REQ;
    REQUIRE(!md_dl_check_stall(dl,get_time_tb()));
    poll_ready();
    fail_send = 0;
    REQUIRE(a->started && a[1].started && !a[2].started && dl->inflight == 3);
    b->holder_retry[h] = 0;
    c->until = get_time_tb()+10000;
    REQUIRE(!md_dl_check_stall(dl,get_time_tb()));
    REQUIRE(a->started && a[1].started && a[2].started && a[2].lanes == 6);
    struct packet replacement = lane_packet(f.client,a+2,4096+MEDIA_STRIDE,4096);
    receive(f.client,&replacement);
    REQUIRE(!a->started && !a[1].started && a[2].started && a[2].lanes == 6);
    REQUIRE(a[2].holder == h && b->primary.lanes == 249 && dl->inflight == 2);
    finish(&f);
    puts("full supplier replacement requires all stalled lanes and successful new request: PASS");
}

/* A занят, B освободил слот на CHECK, но перенаправил при DATA. C рекомендует снова A. */
static void test_busy_chain(void) {
    struct fixture f = ready(8*MEDIA_STRIDE);
    struct media_download* dl = download(f.client);
    struct media_download_block* b = dl->blocks;
    struct md_pull* w = dl->checks;
    struct packet head = chunk_packet(f.client,0,4096);
    receive(f.client,&head);
    int first = w->holder;
    w->periodic = 1;
    b->probes = 2;
    struct packet busy = done_packet(f.client);
    busy.from = fixture_address(b->holders[first]);
    struct media_pkt_probe_reply* probe = (void*)busy.data;
    probe->done.status = MEDIA_BLOCK_READY;
    memcpy(probe->done.transfer_id,w->id,16);
    probe->count = 1;
    busy.len = sizeof(*probe)+sizeof(*probe->neighbors);
    media_test_public(media_fixture_id(1002),busy.data+sizeof(*probe));
    receive(f.client,&busy);
    REQUIRE(w->started && w->periodic && w->holder == 2 && dl->inflight == 1);
    REQUIRE(w->visited == (UINT64_C(1)<<first) && b->probes == 2);
    confirm_source(f.client);
    struct md_pull* trial = dl->comparison.trial;
    REQUIRE(trial && trial->holder == 2);
    struct packet redirect = done_packet(f.client);
    redirect.from = fixture_address(b->holders[2]);
    struct media_pkt_block_relay_full* r = (void*)redirect.data;
    *r = (struct media_pkt_block_relay_full){.subcmd=MEDIA_SUBCMD_BLOCK_RELAY_FULL,.num_relay_nodes=1};
    memcpy(r->media_id,dl->media_id,16);
    memcpy(r->block_id,b->block_id,16);
    memcpy(r->transfer_id,trial->id,16);
    redirect.len = sizeof(*r)+sizeof(*r->neighbors);
    media_test_public(media_fixture_id(1003),redirect.data+sizeof(*r));
    receive(f.client,&redirect);
    REQUIRE(!dl->comparison.trial && w->started && w->periodic && w->holder == 3);
    REQUIRE(!b->candidates[b->primary.holder].rivals && !dl->stable_until && b->probes == 2);
    // Даже после истечения кэша и паузы возврат по кругу запрещён.
    b->candidates[first].until = b->candidates[first].last_probe = 0;
    b->holder_retry[2] = b->candidates[2].last_probe = 0;
    busy.from = fixture_address(b->holders[3]);
    memcpy(probe->done.transfer_id,w->id,16);
    memcpy(busy.data+sizeof(*probe),b->holders[first],32);
    receive(f.client,&busy);
    REQUIRE(!w->started && b->probes == 2 && dl->inflight == 1 && b->primary.lanes == 255);
    finish(&f);
    puts("busy CHECK and DATA redirect continue immediately without counting a loss or revisiting peers: PASS");
}

/* Отказ не останавливает основной поток. Повторное предложение проверяется
 * по UUID и текущему прогрессу, новый REQ ждёт своего события UP. */
static void test_slot_resume(void) {
    struct fixture f = ready(8*MEDIA_STRIDE);
    struct media_download* dl = download(f.client);
    struct media_download_block* b = dl->blocks;
    struct md_pull* w = dl->checks;
    REQUIRE(w->started && (w->lanes & 2));
    int h = w->holder;
    struct packet msg = done_packet(f.client);
    msg.from = fixture_address(b->holders[h]);
    struct media_pkt_probe_reply* r = (void*)msg.data;
    msg.len = sizeof(*r);
    r->done.status = MEDIA_BLOCK_READY;
    memcpy(r->done.transfer_id,w->id,16);
    receive(f.client,&msg);
    struct md_candidate* c = b->candidates+h;
    REQUIRE(c->slot_until && !w->started && dl->inflight == 1);
    r->done.subcmd = MEDIA_SUBCMD_SLOT_READY;
    r->offer = 2;
    r->available = r->complete = 1;
    r->done.transfer_id[0] ^= 1;
    unchanged(f.client,&msg);
    r->done.transfer_id[0] ^= 1;
    uint64_t deadline = c->slot_until;
    c->slot_until = get_time_tb();
    unchanged(f.client,&msg);
    c->slot_until = deadline;
    struct packet data = chunk_packet(f.client,4096,4096);
    receive(f.client,&data);
    poll_ready();
    b->primary.lanes &= ~2u;
    capture_blocks = cm_hold = 1;
    unsigned opens = cm_opens;
    receive(f.client,&msg);
    unchanged(f.client,&msg);
    poll_ready();
    REQUIRE(dl->extra->connecting && !c->slot_lanes && cm_opens == opens+1 && !packet_count);
    cm_emit(cm_last,CONN_EVENT_UP);
    cm_hold = 0;
    poll_ready();
    REQUIRE(dl->extra->started && dl->extra->holder == h && dl->extra->lanes == 2 && dl->inflight == 2);
    REQUIRE(packet_count == 1 && packets[0].data[0] == MEDIA_SUBCMD_BLOCK_REQ);
    const struct media_pkt_block_req* req = (const void*)packets[0].data;
    REQUIRE(!req->check && req->from[1] == 4096 && req->lanes == 2 && memcmp(req->transfer_id,r->done.transfer_id,16));
    unchanged(f.client,&msg);
    finish(&f);
    puts("slot notice: fresh UUID, current cursor, no duplicate CHECK, waits for connection UP: PASS");
}

/* READY может устареть после GRANTED. Срок разрешения задаёт поставщик.
 * Повтор, чужой и поздний ответ не должны открывать лишние подключения. */
static void test_late_cm_offer(void) {
    for (int down = 0; down < 2; down++) {
        struct fixture f = ready(8*MEDIA_STRIDE);
        struct media_download* dl = download(f.client);
        struct media_download_block* b = dl->blocks;
        struct md_pull* first = dl->checks;
        REQUIRE(first->started && (first->lanes & 12) == 12);
        int h = first->holder;
        struct packet msg = done_packet(f.client);
        struct media_pkt_probe_reply* r = (void*)msg.data;
        msg.len = sizeof(*r);
        msg.from = fixture_address(b->holders[h]);
        r->done.status = MEDIA_BLOCK_READY;
        r->available = r->complete = 1;
        r->offer = 12;
        memcpy(r->done.transfer_id,first->id,16);
        b->primary.lanes &= ~12u;
        cm_raw_reservation = cm_hold = capture_blocks = 1;
        unsigned opens = cm_opens;
        receive_wire(f.client,&msg,1);
        poll_ready();
        REQUIRE(cm_opens == opens && packet_count == 1 && dl->extra->reserving);
        struct packet ask = take_packet();
        REQUIRE(ask.data[0] == MEDIA_SUBCMD_RESERVE);
        dl->extra->progress -= MEDIA_DL_STALL_TIMEOUT_TB;
        REQUIRE(!md_dl_check_stall(dl,get_time_tb()));
        REQUIRE(packet_count == 1 && !memcmp(take_packet().data,ask.data,ask.len));
        struct media_pkt_block_req* grant = (void*)ask.data;
        REQUIRE(grant->lanes == 12);
        ask.from = msg.from;
        grant->subcmd = MEDIA_SUBCMD_GRANTED;
        grant->slot[0] = 9;
        grant->lanes = 128;
        receive_wire(f.client,&ask,1);
        REQUIRE(cm_opens == opens && dl->extra->reserving);
        grant->lanes = 8;
        receive_wire(f.client,&ask,1);
        receive_wire(f.client,&ask,1);
        REQUIRE(cm_opens == opens+1 && dl->extra->connecting && dl->extra->lanes == 8 && !packet_count);
        struct CONN_MGR_HANDLE* handle = cm_last;
        b->candidates[h].until = get_time_tb()-1;
        b->checked = UINT64_MAX;
        b->search_at = get_time_tb()+30000;
        cm_emit(handle,CONN_EVENT_UP);
        if (down) cm_emit(handle,CONN_EVENT_DOWN);
        poll_ready();
        REQUIRE(packet_count == 1);
        struct packet out = take_packet();
        REQUIRE(out.data[0] == (down ? MEDIA_SUBCMD_RELEASE : MEDIA_SUBCMD_BLOCK_REQ));
        if (!down) {
            const struct media_pkt_block_req* req = (const void*)out.data;
            REQUIRE(req->lanes == 8 && req->slot[0] == 9 && !req->check);
        }
        receive_wire(f.client,&ask,1);
        REQUIRE(cm_opens == opens+1 && !packet_count);
        cm_raw_reservation = cm_hold = 0;
        finish(&f);
    }
    puts("RESERVE retry, partial GRANTED, stale READY, duplicate grant, UP and DOWN: PASS");
}

static void test_cm_race(void) {
    cm_hold = 1;
    struct fixture f = ready(8*MEDIA_STRIDE);
    struct media_download* dl = download(f.client);
    struct media_download_block* b = dl->blocks;
    struct CONN_MGR_HANDLE* primary = cm_last;
    REQUIRE(dl->checks->started && b->primary.lanes == 255 && b->primary.connecting);
    struct md_candidate* c = b->candidates+dl->checks->holder;
    for (int i = 0; i < MEDIA_LANES; i++) c->ready[i] = 4096;
    c->until = get_time_tb()+10000;
    REQUIRE(!md_dl_check_stall(dl,get_time_tb()) && cm_last == primary && !dl->extra->started);
    cm_emit(primary,CONN_EVENT_UP);
    poll_ready();
    REQUIRE(b->primary.lanes == 255 && b->state == MD_BLK_REQ && dl->inflight == 1);
    cm_hold = 0;
    finish(&f);
    puts("one reservation per lane during primary CM setup: PASS");
}

static void test_first_recipient(void) {
    struct fixture f = ready(8*MEDIA_STRIDE);
    struct media_download* dl = download(f.client);
    struct media_download_block* b = dl->blocks;
    // У первого получателя в момент старта есть только автор.
    REQUIRE(b->holder_idx == 0 && b->primary.started);
    memset(dl->checks,0,sizeof(dl->checks));
    b->num_holders = 1;
    b->candidates[1] = (struct md_candidate){0};
    b->checked = 1;
    dl->compare_at = get_time_tb();
    REQUIRE(!md_dl_check_stall(dl,get_time_tb()));
    struct md_pull* w = dl->checks;
    REQUIRE(w->started && w->checking && w->periodic && w->holder == 0 && dl->inflight == 1);
    struct packet reply = done_packet(f.client);
    struct media_pkt_probe_reply* probe = (void*)reply.data;
    probe->done.status = MEDIA_BLOCK_READY;
    memcpy(probe->done.transfer_id,w->id,16);
    probe->count = probe->available = probe->complete = 1;
    reply.len = sizeof(*probe)+sizeof(*probe->neighbors);
    media_test_public(media_fixture_id(1007),reply.data+sizeof(*probe));
    receive(f.client,&reply);
    REQUIRE(b->num_holders == 2 && w->started && w->holder == 1 && w->checking);
    REQUIRE(b->primary.lanes == 255 && dl->inflight == 1 && !dl->comparison.trial);
    finish(&f);
    puts("first recipient refreshes neighbors without reserving DATA and checks the new supplier immediately: PASS");
}

static void test_parallel_search(void) {
    struct fixture f = ready(8*MEDIA_STRIDE);
    struct media_download* dl = download(f.client);
    struct media_download_block* b = dl->blocks;
    dl->peer_limit = 1;
    REQUIRE(dl->checks->started && dl->inflight == 1);
    struct packet hints = done_packet(f.client);
    struct media_pkt_block_relay_full* r = (void*)hints.data;
    *r = (struct media_pkt_block_relay_full){.subcmd=MEDIA_SUBCMD_SOURCES,.num_relay_nodes=5};
    memcpy(r->media_id,dl->media_id,16);
    memcpy(r->block_id,b->block_id,16);
    memcpy(r->transfer_id,b->transfer_id,16);
    hints.len = sizeof(*r)+5*sizeof(*r->neighbors);
    for (unsigned i = 0; i < 5; i++) {
        media_test_public(media_fixture_id(1002+i),r->neighbors[i].peer);
        r->neighbors[i].lanes = 1;
        r->neighbors[i].parts[0] = i+1;
    }
    r->neighbors[4].parts[0] = 9;
    unchanged(f.client,&hints);
    r->neighbors[4].parts[0] = 5;
    r->neighbors[4].parts[1] = 1;
    unchanged(f.client,&hints);
    r->neighbors[4].parts[1] = 0;
    receive(f.client,&hints);
    poll_ready();
    REQUIRE(dl->checks[1].holder == 6 && b->candidates[6].hint_parts[0] == 5 && !b->candidates[6].ready[0]);
    REQUIRE(b->num_holders == 7 && dl->inflight == 1 && !dl->extra->started);
    for (int i = 0; i < MD_SEARCH_MAX; i++) {
        REQUIRE(dl->checks[i].started && dl->checks[i].checking);
        for (int j = 0; j < i; j++) REQUIRE(dl->checks[i].holder != dl->checks[j].holder);
    }
    struct packet reply = done_packet(f.client);
    struct media_pkt_probe_reply* probe = (void*)reply.data;
    reply.from = fixture_address(b->holders[dl->checks->holder]);
    probe->done.status = MEDIA_BLOCK_READY;
    memcpy(probe->done.transfer_id,dl->checks->id,16);
    probe->count = 2;
    reply.len = sizeof(*probe)+2*sizeof(*probe->neighbors);
    media_test_public(media_fixture_id(1007),reply.data+sizeof(*probe));
    memcpy(probe->neighbors[1].peer,b->holders[b->holder_idx],32);
    reply.len--;
    unchanged(f.client,&reply);
    reply.len++;
    receive(f.client,&reply);
    poll_ready();
    REQUIRE(dl->checks->started && dl->checks->holder == 7 && b->num_holders == 8 && dl->inflight == 1);
    unchanged(f.client,&reply);
    media_download_peer_closed(f.client,GROUP,b->holders[7]);
    REQUIRE(!dl->checks->started && dl->inflight == 1 && b->primary.started);
    finish(&f);
}

static void test_sparse_resume(void) {
    const unsigned size = 6*MEDIA_STRIDE+123;
    struct fixture f = ready(size);
    struct media_download* dl = download(f.client);
    dl->peer_limit = 2;
    struct media_download_block* b = dl->blocks;
    struct packet late = chunk_packet(f.client, 3*MEDIA_PIECE_BYTES, 8192);
    receive(f.client, &late);
    REQUIRE(!b->source->available && b->bytes_received == 8192 && b->source->map.bytes[3] == 4096);
    poll_ready();
    b->primary.last[0] -= 5000;
    confirm_source(f.client);
    struct md_pull* w = dl->extra;
    REQUIRE(dl->inflight == 2 && w->started && w->holder != b->holder_idx && w->previous && b->primary.lanes == 255);
    unsigned lane = one_lane(w->lanes);
    REQUIRE((w->lanes | b->primary.lanes) == 255);
    struct packet first = lane_packet(f.client, w, lane*MEDIA_PIECE_BYTES, 4096);
    receive(f.client, &first);
    struct packet second = lane_packet(f.client, w, lane*MEDIA_PIECE_BYTES+MEDIA_STRIDE, 4096);
    receive(f.client, &second);
    unchanged(f.client, &second);
    REQUIRE(!(w->lanes & b->primary.lanes) && b->bytes_received == 16384 && b->source->map.bytes[lane] == 8192);
    REQUIRE(media_download_cached_bytes(b->cache_path, ma_file_size(b->cache_path)) == 16384);
    destroy(f.client);
    REQUIRE(done_count == 1 && done_err == -2);
    reset(); f.client = instance(CLIENT); start(f.client, &f.metadata);
    struct packet response = answer(f.server); receive(f.client, &response);
    dl = download(f.client); REQUIRE(dl);
    b = dl->blocks;
    REQUIRE(b->bytes_received == 16384 && b->source->map.bytes[lane] == 8192 && b->source->map.bytes[3] == 4096);
    unchanged(f.client, &late);
    dl->peer_limit = 1;
    for (unsigned pos = 0; pos < size; pos += MEDIA_PIECE_BYTES) {
        unsigned i = pos / MEDIA_PIECE_BYTES % MEDIA_LANES;
        if (pos < md_lane_offset(i,b->received.bytes[i])) continue;
        struct packet data = chunk_packet(f.client, pos, size-pos < 4096 ? size-pos : 4096);
        receive(f.client, &data);
    }
    REQUIRE(b->bytes_received == size);
    poll_ready();
    REQUIRE(!download(f.client) && done_count == 1 && !done_err);
    finish(&f);
    puts("two sources, stripe stride, sparse restart, stale DATA, short tail and SHA-256: PASS");
}

static void test_lane_switch(void) {
    struct fixture f = ready(8*MEDIA_STRIDE);
    struct media_download* dl = download(f.client);
    dl->peer_limit = 2;
    struct media_download_block* b = dl->blocks;
    struct packet first = chunk_packet(f.client, 0, 8192);
    receive(f.client, &first);
    b->primary.last[1] -= MEDIA_DL_STALL_TIMEOUT_TB;
    poll_ready();
    b->primary.last[0] -= 5000;
    confirm_source(f.client);
    struct md_pull* w = dl->extra;
    REQUIRE(w->started && w->lanes == 2 && b->primary.lanes == 255);
    struct packet mixed = chunk_packet(f.client, MEDIA_STRIDE, 8192);
    receive(f.client, &mixed);
    REQUIRE(b->received.bytes[0] == 8192 && b->received.bytes[1] == 8192 && dl->rx_bytes == 16384);
    struct packet next = lane_packet(f.client, w, MEDIA_STRIDE+4096, 4096);
    receive(f.client, &next);
    unchanged(f.client, &mixed);
    // Прежний поставщик успел первым. Дубль с нового пути не завершает перенос.
    REQUIRE(b->received.bytes[1] == 8192 && dl->rx_bytes == 16384 && b->primary.lanes == 255 && w->previous);
    next = lane_packet(f.client,w,2*MEDIA_STRIDE+4096,4096);
    receive(f.client,&next);
    REQUIRE(b->received.bytes[1] == 12288 && dl->rx_bytes == 20480 && b->primary.lanes == 253 && !w->previous);
    struct packet gap = done_packet(f.client);
    gap.from = next.from;
    struct media_pkt_block_done* done = (void*)gap.data;
    memcpy(done->transfer_id,w->id,16);
    done->status = MEDIA_BLOCK_GAP;
    receive(f.client, &gap);
    REQUIRE(!w->started && b->holder_retry[w->holder] && b->primary.started);
    unchanged(f.client, &next);
    unchanged(f.client, &gap);
    finish(&f);
    puts("independent stripe handoff, mixed late DATA, gap and stale DONE: PASS");
}

static void test_last_lane(void) {
    struct fixture f = ready(2*MEDIA_STRIDE);
    struct media_download* dl = download(f.client);
    dl->peer_limit = 1;
    struct media_download_block* b = dl->blocks;
    for (unsigned i = 0; i < 15; i++) {
        struct packet p = chunk_packet(f.client, i*4096, 4096);
        receive(f.client, &p);
    }
    struct packet late = chunk_packet(f.client, 15*4096, 4096);
    b->primary.last[7] -= MEDIA_DL_STALL_TIMEOUT_TB;
    poll_ready();
    REQUIRE(dl->checks->started && dl->inflight == 1 && b->primary.started);
    confirm_source(f.client);
    REQUIRE(b->primary.started && dl->inflight == 2 && dl->extra->lanes == 128);
    struct packet tail = lane_packet(f.client, dl->extra, 15*4096, 4096);
    receive(f.client, &tail);
    receive(f.client, &late);
    poll_ready();
    REQUIRE(!download(f.client) && done_count == 1 && !done_err);
    finish(&f);
    puts("last missing stripe changes supplier without waiting for CANCEL, stale DATA ignored: PASS");
}

static void test_extra_busy(void) {
    struct fixture f = ready(6 * MEDIA_STRIDE);
    struct media_download* dl = download(f.client);
    dl->peer_limit = 2;
    struct media_download_block* b = dl->blocks;
    struct packet head = chunk_packet(f.client, 0, 8192);
    receive(f.client, &head);
    poll_ready();
    b->primary.last[0] -= 5000;
    confirm_source(f.client);
    struct md_pull* w = dl->extra;
    REQUIRE(w->started && dl->inflight == 2);
    int h = w->holder;
    struct packet busy = {.from = fixture_address(b->holders[h]), .group = GROUP, .len = sizeof(struct media_pkt_block_overloaded)};
    struct media_pkt_block_overloaded* ov = (void*)busy.data;
    ov->subcmd = MEDIA_SUBCMD_BLOCK_OVERLOADED; ov->retry_after_ms = 2500;
    memcpy(ov->media_id, dl->media_id, 16); memcpy(ov->block_id, b->block_id, 16); memcpy(ov->transfer_id, w->id, 16);
    receive(f.client, &busy);
    REQUIRE(!w->started && dl->inflight == 1 && b->primary.pos == 8192 && b->primary.started);
    REQUIRE(b->holder_busy[h] && b->holder_retry[h] > get_time_tb() && !b->timeouts[h] && !b->failed_holders);
    REQUIRE(!b->holder_busy[b->holder_idx]);
    unchanged(f.client, &busy);
    finish(&f);
    puts("busy extra peer releases its range without penalizing either source: PASS");
}

static void test_bad_multi_source(void) {
    const unsigned span = 3*MEDIA_STRIDE;
    struct fixture f = ready(2*span);
    struct media_download* dl = download(f.client);
    dl->peer_limit = 2;
    struct media_download_block* b = dl->blocks;
    struct packet head = chunk_packet(f.client, 0, 8192);
    head.data[MEDIA_BLOCK_CHUNK_HDR_SIZE] ^= 1;
    receive(f.client, &head);
    poll_ready();
    b->primary.last[0] -= 5000;
    confirm_source(f.client);
    struct md_pull* w = dl->extra;
    REQUIRE(w->started && w->lanes && w->previous && b->primary.lanes == 255);
    uint64_t other = fixture_address(b->holders[w->holder]);
    capture_blocks = 1;
    for (unsigned pos = 8192; pos < 2*span; pos += 4096) {
        unsigned lane = pos / 4096 % 8;
        struct packet p = lane_packet(f.client, w->lanes & (1u<<lane) ? w : &b->primary, pos, 4096);
        receive(f.client, &p);
    }
    poll_ready();
    REQUIRE(download(f.client) && !done_count && !b->bytes_received && b->primary.started && !b->primary.pos);
    uint64_t replacement = fixture_address(b->holders[b->holder_idx]);
    REQUIRE(replacement != other && replacement != head.from);
    int warned = 0;
    while (packet_count) {
        struct packet p = take_packet();
        if (p.data[0] == MEDIA_SUBCMD_BLOCK_BAD) warned |= p.to == other ? 2 : p.to == head.from ? 1 : 0;
    }
    REQUIRE(warned == 3 && !dl->blocks_validated);
    finish(&f);
    puts("invalid signature resets the entire sparse block and reports both contributing sources: PASS");
}

static void test_buffer_boundary(void) {
    struct fixture f = ready(MEDIA_IO_BATCH_BYTES + 512);
    struct media_download_block* b = download(f.client)->blocks;
    for (unsigned offset = 0; offset < MEDIA_IO_BATCH_BYTES; offset += 4096) {
        struct packet p = chunk_packet(f.client, offset, 4096);
        receive(f.client, &p);
        REQUIRE(b->source->available == offset + 4096);
    }
    REQUIRE(b->source->available == MEDIA_IO_BATCH_BYTES && b->bytes_received == MEDIA_IO_BATCH_BYTES);
    struct packet tail = chunk_packet(f.client, MEDIA_IO_BATCH_BYTES, 512), done = done_packet(f.client);
    receive(f.client, &tail);
    REQUIRE(b->bytes_received == b->expected_size && b->source->available == b->expected_size);
    receive(f.client, &done); poll_ready();
    REQUIRE(!download(f.client) && done_count == 1 && !done_err);
    finish(&f);
    puts("relay publishes each 4 KiB part and final short tail: PASS");
}

static void test_identity_and_bounds(void) {
    struct fixture f = ready(4);
    struct packet good = chunk_packet(f.client, 0, 2);
    for (int variant = 0; variant < 6; variant++) {
        struct packet bad = good;
        struct media_pkt_block_chunk* ch = (struct media_pkt_block_chunk*)bad.data;
        switch (variant) {
        case 0: bad.group++; break;
        case 1: bad.from++; break;
        case 2: ch->media_id[0]++; break;
        case 3: ch->block_id[0]++; break;
        case 4: ch->transfer_id[0]++; break;
        case 5: ch->chunk = UINT32_MAX; break;
        }
        unchanged(f.client, &bad);
    }
    // Нулевой payload зарезервирован router для уведомления о закрытии.
    for (size_t length = 1; length < MEDIA_BLOCK_CHUNK_HDR_SIZE; length++) {
        struct packet bad = good; bad.len = length; unchanged(f.client, &bad);
    }
    receive(f.client, &good); unchanged(f.client, &good);
    struct media_download_block* block = &download(f.client)->blocks[0];
    REQUIRE(block->source->available == 2 && block->bytes_received == 2);
    struct packet done = done_packet(f.client);
    for (size_t length = 1; length < done.len; length++) {
        struct packet bad = done; bad.len = length; unchanged(f.client, &bad);
    }
    for (int variant = 0; variant < 6; variant++) {
        struct packet bad = done;
        struct media_pkt_block_done* d = (struct media_pkt_block_done*)bad.data;
        switch (variant) {
        case 0: bad.group++; break;
        case 1: bad.from++; break;
        case 2: d->media_id[0]++; break;
        case 3: d->block_id[0]++; break;
        case 4: d->transfer_id[0]++; break;
        case 5: d->chunk++; break;
        }
        unchanged(f.client, &bad);
    }
    struct packet stale = {.from = good.from, .group = GROUP, .len = sizeof(struct media_pkt_block_overloaded)};
    struct media_pkt_block_overloaded* ov = (struct media_pkt_block_overloaded*)stale.data;
    ov->subcmd = MEDIA_SUBCMD_BLOCK_OVERLOADED; memcpy(ov->media_id, f.metadata.media_id, 16);
    memcpy(ov->block_id, f.metadata.block_ids, 16); memset(ov->transfer_id, 0xFF, 16); unchanged(f.client, &stale);
    struct packet redirect = {.from = good.from, .group = GROUP, .len = MEDIA_RELAY_FULL_HDR_SIZE + sizeof(struct media_alternative)};
    struct media_pkt_block_relay_full* full = (struct media_pkt_block_relay_full*)redirect.data;
    full->subcmd = MEDIA_SUBCMD_BLOCK_RELAY_FULL; full->num_relay_nodes = 1;
    memcpy(full->media_id, f.metadata.media_id, 16); memcpy(full->block_id, f.metadata.block_ids, 16);
    memcpy(full->transfer_id, download(f.client)->blocks[0].transfer_id, 16);
    media_test_public(media_fixture_id(0x300), redirect.data + sizeof(*full));
    for (size_t length = 1; length < redirect.len; length++) {
        struct packet bad = redirect; bad.len = length; unchanged(f.client, &bad);
    }
    stale = redirect; stale.len++; unchanged(f.client, &stale);
    stale = redirect; ((struct media_pkt_block_relay_full*)stale.data)->num_relay_nodes = UINT16_MAX;
    unchanged(f.client, &stale);
    stale = redirect; ((struct media_pkt_block_relay_full*)stale.data)->transfer_id[0]++; unchanged(f.client, &stale);
    finish(&f); REQUIRE(done_count == 1 && done_err == -2);
    puts("block identity, exact input bounds and duplicate without progress: PASS");
}

static void test_rejected_attempts(void) {
    for (int variant = 0; variant < 12; variant++) {
        struct fixture f = ready(4);
        struct media_download* dl = download(f.client);
        char previous[FILE_IO_PATH_MAX]; snprintf(previous, sizeof(previous), "%s", dl->blocks[0].source->storage.temporary);
        struct packet old_chunk = chunk_packet(f.client, 0, 2), old_done = done_packet(f.client);
        struct packet bad = chunk_packet(f.client, 0, 1);
        struct media_pkt_block_chunk* ch = (struct media_pkt_block_chunk*)bad.data;
        switch (variant) {
        case 0: bad.len--; break;
        case 1: bad.len++; break;
        case 2: ch->data_len = 0; bad.len = sizeof(*ch); break;
        case 3: ch->data_len = MEDIA_BLOCK_DATA_MAX + 1; bad.len = sizeof(*ch) + ch->data_len; break;
        case 4: ch->offset = 4; break;
        case 5: ch->offset = UINT32_MAX; break;
        case 6: ch->offset = 1; break;
        case 7: receive(f.client, &old_chunk); bad = chunk_packet(f.client, 1, 2); break;
        default: {
            if (variant != 8) {
                struct packet full = chunk_packet(f.client, 0, 4);
                if (variant == 11) full.data[MEDIA_BLOCK_CHUNK_HDR_SIZE] ^= 1;
                receive(f.client, &full);
            }
            bad = done_packet(f.client);
            struct media_pkt_block_done* d = (struct media_pkt_block_done*)bad.data;
            if (variant == 9) d->total_size--;
            if (variant == 10) d->status = 17;
        }
        }
        if (variant == 11) capture_blocks = 1;
        receive(f.client, &bad);
        if (variant == 9 || variant == 10) {
            poll_ready(); REQUIRE(!download(f.client) && done_count == 1 && !done_err);
            finish(&f); continue;
        }
        if (variant == 11) {
            REQUIRE(packet_count && packets[0].data[0] == MEDIA_SUBCMD_BLOCK_BAD);
            const struct media_pkt_cancel* report = (const void*)packets[0].data;
            REQUIRE(packets[0].to == old_done.from && !memcmp(report->transfer_id, ((struct media_pkt_block_done*)old_done.data)->transfer_id, 16));
        }
        dl = download(f.client); REQUIRE(dl && !done_count);
        struct media_download_block* b = &dl->blocks[0];
        uint32_t prefix = variant == 7 ? 2 : 0;
        REQUIRE(b->attempts == 1 && b->holder_idx == 1 && b->state == MD_BLK_REQ && b->bytes_received == prefix && b->request_offset == prefix);
        REQUIRE(!strcmp(previous, b->source->storage.temporary) && !access(previous, F_OK));
        unchanged(f.client, &old_chunk); unchanged(f.client, &old_done);
        old_chunk.from = fixture_address(b->holders[b->holder_idx]); unchanged(f.client, &old_chunk); // Старый UUID от текущего узла также запрещён.
        finish(&f);
    }
    puts("malformed packets preserve prefix, full bytes survive bad DONE, bad signatures notify and reset, old UUID ignored: PASS");
}

static void test_resume_after_restart(void) {
    for (int variant = 0; variant < 4; variant++) {
        struct fixture f = ready(4);
        unsigned saved = variant == 2 ? 4 : 2;
        struct packet partial = chunk_packet(f.client, 0, (uint16_t)saved);
        if (variant == 1) partial.data[MEDIA_BLOCK_CHUNK_HDR_SIZE] ^= 0x80;
        receive(f.client, &partial);
        REQUIRE(download(f.client)->blocks[0].source->available == saved);
        if (variant == 3) {
            // fwrite прошёл, fclose вернул ошибку. В файле для докачки должен остаться только первый префикс.
            struct packet tail = chunk_packet(f.client, saved, 4 - saved);
            fault = IO_CLOSE;
            receive(f.client, &tail);
            REQUIRE(fault_hits == 1 && !download(f.client) && done_count == 1 && done_err == -1);
        }
        destroy(f.client);
        REQUIRE(done_count == 1 && done_err == (variant == 3 ? -1 : -2));
        reset(); f.client = instance(CLIENT); start(f.client, &f.metadata);
        if (variant == 2) {
            REQUIRE(!query_count && !request_count && done_count == 1 && !done_err && !download(f.client));
        } else {
            struct packet response = answer(f.server); capture_blocks = 1; receive(f.client, &response);
            struct packet req = take_packet(); REQUIRE(req.data[0] == MEDIA_SUBCMD_BLOCK_REQ);
            REQUIRE(media_block_req_offset((const void*)req.data) == saved);
            struct packet tail = chunk_packet(f.client, saved, 4 - saved), done = done_packet(f.client);
            receive(f.client, &tail); receive(f.client, &done);
            if (variant == 1) {
                req = take_packet(); REQUIRE(req.data[0] == MEDIA_SUBCMD_BLOCK_BAD && req.to == tail.from);
                req = take_packet(); REQUIRE(req.data[0] == MEDIA_SUBCMD_BLOCK_REQ && req.to == tail.from);
                REQUIRE(!media_block_req_offset((const void*)req.data));
                struct packet whole = chunk_packet(f.client, 0, 4); done = done_packet(f.client);
                receive(f.client, &whole); receive(f.client, &done);
            }
            REQUIRE(done_count == 1 && !done_err && !download(f.client));
        }
        finish(&f);
    }
    puts("restart resumes committed prefix even after close failure, rejects bad data and reuses full block without DONE: PASS");
}

static void old_destination(struct UTUN_INSTANCE* inst) {
    FILE* file = fopen(download(inst)->dest_path, "wb");
    REQUIRE(file && fwrite("old", 1, 3, file) == 3 && !fclose(file));
}

static void require_old_destination(void) {
    char path[512]; snprintf(path, sizeof(path), "%s/result.bin", directory);
    FILE* file = fopen(path, "rb"); REQUIRE(file);
    REQUIRE(fgetc(file) == 'o' && fgetc(file) == 'l' && fgetc(file) == 'd' && fgetc(file) == EOF && !fclose(file));
}

static void test_io_failures(void) {
    for (int variant = 0; variant < 11; variant++) {
        struct fixture f = ready(4); old_destination(f.client);
        struct packet chunk = chunk_packet(f.client, 0, 4);
        struct packet done = done_packet(f.client);
        if (variant < 2) {
            fault = variant ? IO_SEEK : IO_WRITE; receive(f.client, &chunk);
        } else {
            receive(f.client, &chunk);
            const enum io_fault operations[] = {IO_READ, IO_CLOSE, IO_WRITE, IO_READ, IO_CLOSE, IO_CLOSE, IO_FLUSH, IO_RENAME, IO_HASH};
            fault = operations[variant - 2];
            if (variant == 5 || variant == 6) fault_skip = 1;
            if (variant == 7) fault_skip = 2;
            receive(f.client, &done);
        }
        if (fault_hits != 1 || download(f.client) || done_count != 1 || done_err != -1)
            DEBUG_ERROR(DEBUG_CATEGORY_DEBUG, "IO regression variant=%d fault=%d hits=%d remaining_skip=%d active=%p done=%d error=%d",
                        variant, fault, fault_hits, fault_skip, (void*)download(f.client), done_count, done_err);
        REQUIRE(fault_hits == 1 && !download(f.client) && done_count == 1 && done_err == -1);
        REQUIRE(!f.client->md.destinations && !f.client->md.block_sources->head);
        require_old_destination(); finish(&f);
    }
    for (int zero = 0; zero < 2; zero++) {
        struct fixture f = ready(4); old_destination(f.client);
        memset(download(f.client)->content_hash, zero ? 0 : 0x77, 32);
        struct packet chunk = chunk_packet(f.client, 0, 4); receive(f.client, &chunk);
        struct packet done = done_packet(f.client); receive(f.client, &done);
        REQUIRE(!download(f.client) && done_count == 1 && done_err == -3);
        require_old_destination(); finish(&f);
    }
    puts("seek/read/write/close/flush/hash/rename failures terminate once and preserve destination; zero hash checked: PASS");
}

struct cancel_context { struct fixture* fixture; int inside, callbacks, restart; };
static void cancelled(void* arg, int error) {
    struct cancel_context* ctx = arg;
    REQUIRE(!ctx->inside && error == -2 && !ctx->callbacks++);
    completed(NULL, error);
}
static void cancel_progress(void* arg, int done, int total) {
    struct cancel_context* ctx = arg;
    struct UTUN_INSTANCE* inst = ctx->fixture->client;
    ctx->inside = 1; REQUIRE(done == 1 && total == 1);
    REQUIRE(!media_download_cancel(inst, ctx->fixture->metadata.media_id, NULL, 0));
    REQUIRE(!download(inst) && !ctx->callbacks && !done_count);
    REQUIRE(media_download_cancel(inst, ctx->fixture->metadata.media_id, NULL, 0) == -1);
    if (ctx->restart) start(inst, &ctx->fixture->metadata);
    ctx->inside = 0;
}

static void test_reentrant_cancel(void) {
    for (int restart = 0; restart < 2; restart++) {
        struct fixture f = ready(1); old_destination(f.client);
        struct cancel_context ctx = {.fixture = &f, .restart = restart};
        struct media_download* dl = download(f.client);
        dl->listeners->progress = cancel_progress; dl->listeners->progress_arg = &ctx;
        dl->listeners->done = cancelled; dl->listeners->arg = &ctx;
        struct packet chunk = chunk_packet(f.client, 0, 1), done = done_packet(f.client);
        receive(f.client, &chunk); receive(f.client, &done);
        REQUIRE(ctx.callbacks == 1 && done_count == 1 + restart && done_err == -2);
        if (restart) {
            REQUIRE(!download(f.client) && query_count == 1 && request_count == 1);
            receive(f.client, &chunk); receive(f.client, &done); REQUIRE(done_count == 2);
        } else require_old_destination();
        finish(&f);
    }
    puts("cancel/repeated cancel/restart at final progress: callback ownership, old packets and reservation release: PASS");
}

static struct packet request_packet(struct media_download* dl, uint64_t peer) {
    struct packet p = {.from = peer, .group = dl->group_id, .len = MEDIA_BLOCK_REQ_SIZE};
    struct media_pkt_block_req* req = (struct media_pkt_block_req*)p.data;
    req->subcmd = MEDIA_SUBCMD_BLOCK_REQ;
    memcpy(req->media_id, dl->media_id, 16); memcpy(req->block_id, dl->blocks[0].block_id, 16);
    REQUIRE(!media_index_generate_uuid(req->transfer_id)); return p;
}

static struct packet cancellation(const struct packet* request) {
    const struct media_pkt_block_req* req = (const struct media_pkt_block_req*)request->data;
    struct packet p = {.from = request->from, .group = request->group, .len = sizeof(struct media_pkt_cancel)};
    struct media_pkt_cancel* cancel = (struct media_pkt_cancel*)p.data;
    cancel->subcmd = MEDIA_SUBCMD_CANCEL; cancel->chunk = req->chunk;
    memcpy(cancel->media_id, req->media_id, 16); memcpy(cancel->block_id, req->block_id, 16);
    memcpy(cancel->transfer_id, req->transfer_id, 16); return p;
}

static void occupy_slow_queue(struct UTUN_INSTANCE* inst, uint64_t group, uint64_t peer, int cmd) {
    if (peer != media_fixture_id(0x300) || cmd != MEDIA_SUBCMD_BLOCK_CHUNK) return;
    struct ETCP_ROUTER_CONN* conn = etcp_router_conn_get(inst, group, peer, ETCP_RT_ID_MEDIA_DELIVERY); REQUIRE(conn);
    struct ll_entry* entry = queue_entry_new(0); REQUIRE(entry);
    REQUIRE(!queue_data_put(conn->send_q, entry));
}

static void poll_ready(void) { for (int i = 0; i < 12; i++) uasync_poll(ua, 0); }

enum { RELAY_PREFIX = 2 * MEDIA_BLOCK_DATA_MAX, RELAY_SIZE = RELAY_PREFIX + 952 };

static void check_relay_packets(uint32_t bytes[2], int done[2]) {
    while (packet_count) {
        struct packet p = take_packet();
        if (p.to != media_fixture_id(0x300) && p.to != media_fixture_id(0x400)) continue;
        int peer = p.to == media_fixture_id(0x300) ? 0 : 1;
        if (p.data[0] == MEDIA_SUBCMD_BLOCK_CHUNK) {
            const struct media_pkt_block_chunk* ch = (const struct media_pkt_block_chunk*)p.data;
            REQUIRE(!done[peer] && ch->offset == bytes[peer] && p.len == sizeof(*ch) + ch->data_len);
            for (unsigned i = 0; i < ch->data_len; i++) REQUIRE(p.data[sizeof(*ch) + i] == (uint8_t)(bytes[peer] + i));
            bytes[peer] += ch->data_len;
        } else if (p.data[0] == MEDIA_SUBCMD_BLOCK_DONE) {
            const struct media_pkt_block_done* d = (const struct media_pkt_block_done*)p.data;
            REQUIRE(!done[peer]++ && d->status == MEDIA_BLOCK_OK && d->total_size == RELAY_SIZE && bytes[peer] == RELAY_SIZE);
        } else REQUIRE(0);
    }
}

/* Ответ на исходный REQ может сузить маску даже без рекомендаций. Входящая
 * отмена части выдачи не должна порождать встречный CANCEL или повторную запись. */
static void test_grant_release(void) {
    struct fixture f = ready(6*MEDIA_STRIDE);
    struct media_download* dl = download(f.client);
    struct media_download_block* b = dl->blocks;
    struct packet offer = done_packet(f.client);
    offer.len = MEDIA_RELAY_FULL_HDR_SIZE;
    struct media_pkt_block_relay_full* r = (void*)offer.data;
    *r = (struct media_pkt_block_relay_full){.subcmd=MEDIA_SUBCMD_SOURCES,.released=252};
    memcpy(r->media_id,dl->media_id,16);
    memcpy(r->block_id,b->block_id,16);
    REQUIRE(!media_index_generate_uuid(r->transfer_id));
    unchanged(f.client,&offer);
    memcpy(r->transfer_id,b->transfer_id,16);
    // Чужая полоса в подсказке делает ответ недействительным целиком.
    offer.len += sizeof(*r->neighbors);
    r->num_relay_nodes = 1;
    media_test_public(media_fixture_id(1003),offer.data+sizeof(*r));
    r->neighbors[0].lanes = 1;
    unchanged(f.client,&offer);
    REQUIRE(b->primary.lanes == 255);
    r->neighbors[0].lanes = r->num_relay_nodes = 0;
    offer.len -= sizeof(*r->neighbors);
    capture_blocks = 1;
    receive(f.client,&offer);
    REQUIRE(b->primary.lanes == 3 && !packet_count && dl->inflight == 1);
    struct packet data = chunk_packet(f.client,0,8192);
    receive(f.client,&data);
    REQUIRE(b->bytes_received == 8192);
    r->released = 1;
    receive(f.client,&offer);
    REQUIRE(b->primary.lanes == 2 && !packet_count && dl->inflight == 1);
    data = chunk_packet(f.client,MEDIA_STRIDE,8192);
    receive(f.client,&data);
    REQUIRE(b->bytes_received == 12288 && b->received.bytes[0] == 4096 && b->received.bytes[1] == 8192);
    finish(&f);
    puts("negotiated subset, stale release, independent withdrawal and mixed in-flight DATA: PASS");
}

/* CHECK, перенос и восстановление не обходят первую выдачу. Два реальных
 * получателя, короткий хвост, чужое и запоздалое подтверждения. */
static void test_author_seed(unsigned tail_size) {
    struct fixture f = ready(2*MEDIA_PIECE_BYTES+tail_size);
    struct media_download* dl = download(f.client);
    dl->peer_limit = 1;
    struct packet a = request_packet(dl,media_fixture_id(0x300));
    struct packet b = request_packet(dl,media_fixture_id(0x301));
    struct packet c = request_packet(dl,media_fixture_id(0x302));
    struct packet first = chunk_packet(f.client,0,8192), tail = chunk_packet(f.client,8192,tail_size), done = done_packet(f.client);
    receive(f.client,&first);
    receive(f.client,&tail);
    receive(f.client,&done);
    poll_ready();
    REQUIRE(done_count == 1 && !done_err);
    // В этой фикстуре автором становится локальный держатель зарегистрированного файла.
    REQUIRE(!sqlite3_exec(f.client->md.db,"UPDATE attachment_objects SET author=(SELECT holder FROM media_files LIMIT 1)",NULL,NULL,NULL));
    capture_blocks = 1;
    struct media_pkt_block_req *ra = (void*)a.data, *rb = (void*)b.data, *rc = (void*)c.data;
    ra->lanes = rb->lanes = 7;
    ra->negotiate = rb->negotiate = MEDIA_GRANT_FREE;
    receive(f.client,&a);
    REQUIRE(packet_count == 1 && last_grant.lanes == 3);
    REQUIRE(packets[0].data[0] == MEDIA_SUBCMD_BRANCH && packets[0].to == SERVER && packets[0].len == sizeof(struct media_pkt_branch));
    const struct media_pkt_branch* branch_a = (const void*)packets[0].data;
    REQUIRE(branch_a->lanes == 3 && fixture_address(branch_a->peer) == a.from);
    packet_count = 0;
    // В начале раздачи осталась одна свободная полоса. До REQ она должна
    // появиться только в одном READY. Остальные получают адрес первой ветви.
    unsigned opens = cm_opens;
    for (unsigned i = 0; i < 12; i++) {
        struct packet check = b;
        check.from = media_fixture_id(1000+i);
        struct media_pkt_block_req* ask = (void*)check.data;
        ask->check = 1;
        REQUIRE(!media_index_generate_uuid(ask->transfer_id));
        receive(f.client,&check);
        REQUIRE(packet_count == 1 && cm_opens == opens && f.client->md.tx.used_slots == 1);
        struct packet reply = take_packet();
        const struct media_pkt_probe_reply* ready = (const void*)reply.data;
        REQUIRE(ready->done.status == MEDIA_BLOCK_READY && ready->offer == (i ? 0 : 4) && ready->available == !i);
        REQUIRE(ready->count == 1 && ready->neighbors[0].lanes == 3 && fixture_address(ready->neighbors[0].peer) == a.from);
        REQUIRE(!ready->neighbors[0].parts[0] && !ready->neighbors[0].parts[1]);
    }
    // Служебное предложение другому узлу не резервирует DATA и не блокирует запрос.
    receive(f.client,&b);
    REQUIRE(packet_count == 3 && last_grant.lanes == 4 && packets[0].data[0] == MEDIA_SUBCMD_SOURCES);
    const struct media_pkt_block_relay_full* sibling = (const void*)packets[1].data;
    REQUIRE(packets[1].to == a.from && sibling->subcmd == MEDIA_SUBCMD_SOURCES && !sibling->released);
    REQUIRE(sibling->num_relay_nodes == 1 && sibling->neighbors[0].lanes == 4 && fixture_address(packets[1].data+sizeof(*sibling)) == b.from);
    REQUIRE(!memcmp(sibling->transfer_id,ra->transfer_id,16));
    struct packet assignment = packets[2];
    REQUIRE(assignment.data[0] == MEDIA_SUBCMD_BRANCH && assignment.to == SERVER && assignment.len == sizeof(struct media_pkt_branch));
    const struct media_pkt_branch* branch_b = (const void*)assignment.data;
    REQUIRE(branch_b->lanes == 4 && fixture_address(branch_b->peer) == b.from);
    packet_count = 0;
    rc->lanes = 1;
    receive(f.client,&c);
    REQUIRE(f.client->md.tx.used_slots == 2 && packet_count == 1 && packets[0].data[0] == MEDIA_SUBCMD_BLOCK_RELAY_FULL);
    const struct media_pkt_block_relay_full* r = (void*)packets[0].data;
    REQUIRE(r->num_relay_nodes == 1 && r->neighbors[0].lanes == 1 && fixture_address(packets[0].data+sizeof(*r)) == a.from);
    packet_count = 0;
    poll_ready();
    REQUIRE(!f.client->md.tx.used_slots && packet_count == 4);
    packet_count = 0;
    struct packet stored = cancellation(&a);
    struct media_pkt_cancel* ack = (void*)stored.data;
    ack->subcmd = MEDIA_SUBCMD_LANE_STORED;
    ack->lanes = 3;
    receive(f.client,&stored);
    stored = cancellation(&b);
    ack = (void*)stored.data;
    ack->subcmd = MEDIA_SUBCMD_LANE_STORED;
    ack->lanes = 4;
    stored.from = a.from;
    receive(f.client,&stored);
    stored.from = b.from;
    ack->transfer_id[0] ^= 1;
    receive(f.client,&stored);
    ack->transfer_id[0] ^= 1;
    rc->check = 1;
    rc->negotiate = MEDIA_GRANT_REPAIR;
    receive(f.client,&c);
    REQUIRE(packet_count == 1 && ((struct media_pkt_probe_reply*)packets[0].data)->available == (tail_size == 3));
    packet_count = 0;
    rc->lanes = 4;
    receive(f.client,&c);
    REQUIRE(packet_count == 1 && !((struct media_pkt_probe_reply*)packets[0].data)->available);
    packet_count = 0;
    // Автор уже освободил слот, но последняя часть потерялась. До точного
    // CANCEL запросы остальных по-прежнему направляются к первому получателю.
    struct packet cancel = cancellation(&b);
    struct media_pkt_cancel* can = (void*)cancel.data;
    cancel.from = a.from; receive(f.client,&cancel);
    cancel.from = b.from; can->transfer_id[0] ^= 1; receive(f.client,&cancel);
    can->transfer_id[0] ^= 1; can->lanes = 2; receive(f.client,&cancel);
    receive(f.client,&c);
    REQUIRE(packet_count == 1 && !((struct media_pkt_probe_reply*)packets[0].data)->available);
    packet_count = 0;
    can->lanes = tail_size == 3 ? 4 : 0;
    receive(f.client,&cancel);
    receive(f.client,&c);
    REQUIRE(packet_count == 1 && ((struct media_pkt_probe_reply*)packets[0].data)->offer == 4);
    packet_count = 0;
    // Пока новая выдача не началась, запоздавшая квитанция всё ещё действительна.
    rc->lanes = 1;
    receive(f.client,&stored);
    receive(f.client,&c);
    REQUIRE(packet_count == 1 && ((struct media_pkt_probe_reply*)packets[0].data)->offer == 1);
    rc->check = 0;
    REQUIRE(!media_index_generate_uuid(rc->transfer_id));
    receive(f.client,&c);
    REQUIRE(f.client->md.tx.used_slots == 1);
    finish(&f);
    puts("author seed: exact, repair, directed hint, receipt identity, short tail and repeat: PASS");
}

static void check_author_offer(struct UTUN_INSTANCE* author, struct packet* request, uint32_t from, int available) {
    struct media_pkt_block_req* req = (void*)request->data;
    req->from[0] = from;
    REQUIRE(!media_index_generate_uuid(req->transfer_id));
    receive(author,request);
    REQUIRE(packet_count == 1 && packets[0].len >= sizeof(struct media_pkt_probe_reply));
    const struct media_pkt_probe_reply* offer = (void*)packets[0].data;
    REQUIRE(offer->done.status == MEDIA_BLOCK_READY && offer->available == available && offer->offer == available);
    packet_count = 0;
}

/* Автор поставил в очередь только первую часть двухчастной полосы.
 * Быстрая докачка с нужной позиции и восстановление потерянного префикса. */
static void test_author_interrupted_lane(void) {
    struct fixture f = ready(2*MEDIA_STRIDE);
    struct media_download* dl = download(f.client);
    dl->peer_limit = 1;
    struct packet a = request_packet(dl,media_fixture_id(0x300));
    struct packet b = request_packet(dl,media_fixture_id(0x301));
    struct packet done = done_packet(f.client);
    for (unsigned pos = 0; pos < 2*MEDIA_STRIDE; pos += MEDIA_BLOCK_DATA_MAX) {
        struct packet data = chunk_packet(f.client,pos,MEDIA_BLOCK_DATA_MAX);
        receive(f.client,&data);
    }
    receive(f.client,&done);
    poll_ready();
    REQUIRE(done_count == 1 && !done_err);
    REQUIRE(!sqlite3_exec(f.client->md.db,"UPDATE attachment_objects SET author=(SELECT holder FROM media_files LIMIT 1)",NULL,NULL,NULL));
    struct media_pkt_block_req *ra = (void*)a.data, *rb = (void*)b.data;
    ra->lanes = rb->lanes = 1;
    rb->check = 1;
    rb->negotiate = MEDIA_GRANT_REPAIR;
    capture_blocks = 1;
    sent_hook = occupy_slow_queue;
    receive(f.client,&a);
    struct packet assignment = take_packet();
    REQUIRE(assignment.data[0] == MEDIA_SUBCMD_BRANCH && ((struct media_pkt_branch*)assignment.data)->lanes == 1);
    struct ETCP_ROUTER_CONN* slow = etcp_router_conn_get(f.client,GROUP,a.from,ETCP_RT_ID_MEDIA_DELIVERY);
    REQUIRE(slow);
    queue_set_threshold(slow->send_q,0,0);
    poll_ready();
    REQUIRE(packet_count == 1 && packets[0].data[0] == MEDIA_SUBCMD_BLOCK_CHUNK && f.client->md.tx.used_slots == 1);
    packet_count = 0;
    uint64_t deadline = get_time_tb()+MEDIA_DL_STALL_TIMEOUT_TB;
    check_author_offer(f.client,&b,0,0);
    check_author_offer(f.client,&b,MEDIA_PIECE_BYTES,0);
    struct packet cancel = cancellation(&a);
    receive(f.client,&cancel);
    REQUIRE(!f.client->md.tx.used_slots);
    check_author_offer(f.client,&b,0,0);
    check_author_offer(f.client,&b,MEDIA_PIECE_BYTES,1);
    while (get_time_tb() < deadline) uasync_poll(ua,10);
    check_author_offer(f.client,&b,0,1);
    struct ll_entry* entry = queue_data_get(slow->send_q);
    REQUIRE(entry);
    queue_entry_free(entry);
    finish(&f);
    puts("author partial lane: active and recent prefix protected, immediate tail resume, lost prefix recovery: PASS");
}

/* При равном числе адресатов предпочтительна более продвинутая полоса.
 * Сначала сравниваем две свободные, затем занятую со свободной. */
/* Освобождение выдачи зовёт только одного получателя. Снятие старой маски,
 * повторный CHECK и смена доступных данных не должны создавать ложные предложения. */
static void test_slot_notice(void) {
    struct fixture f = ready(4*MEDIA_STRIDE);
    struct media_download* dl = download(f.client);
    dl->peer_limit = 1;
    struct packet head = chunk_packet(f.client,0,8192);
    receive(f.client,&head);
    poll_ready();
    struct media_delivery_ctx* md = &f.client->md;
    md->tx.limit = 1;
    capture_blocks = 1;
    struct packet first = request_packet(dl,media_fixture_id(0x300));
    ((struct media_pkt_block_req*)first.data)->lanes = 1;
    receive(f.client,&first);
    REQUIRE(md->tx.used_slots == 1 && !packet_count);
    struct packet probe = request_packet(dl,media_fixture_id(0x301));
    struct media_pkt_block_req* r = (void*)probe.data;
    r->check = MEDIA_CHECK;
    r->lanes = 4;
    receive(f.client,&probe);
    REQUIRE(!md->slot_waiter_count);
    take_packet(); // Нет ни одной нужной части.
    r->lanes = 2;
    uint8_t expected[16];
    for (unsigned i = 0; i < 4; i++) {
        probe.from = media_fixture_id(i < 2 ? 0x301 : i == 2 ? 0x302 : 0x303);
        REQUIRE(!media_index_generate_uuid(r->transfer_id));
        receive(f.client,&probe);
        REQUIRE(packet_count == 1 && !((struct media_pkt_probe_reply*)packets[0].data)->available);
        take_packet();
        if (i == 2) memcpy(expected,r->transfer_id,16);
    }
    REQUIRE(md->tx.used_slots == 1 && md->slot_waiter_count == 3);
    md->slot_waiters[0].deadline = get_time_tb();
    struct packet cancel = cancellation(&first);
    receive(f.client,&cancel);
    REQUIRE(!md->tx.used_slots && md->slot_waiter_count == 1 && packet_count == 1);
    struct packet offer = take_packet();
    const struct media_pkt_probe_reply* out = (const void*)offer.data;
    REQUIRE(offer.len == sizeof(*out) && offer.to == media_fixture_id(0x302) && out->done.subcmd == MEDIA_SUBCMD_SLOT_READY);
    REQUIRE(out->available && out->offer == 2 && !out->count && !memcmp(out->done.transfer_id,expected,16) && out->done.ready[1] == 4096);
    // Получатель предложения не получает бронь. Раньше него может успеть другой.
    REQUIRE(!media_index_generate_uuid(((struct media_pkt_block_req*)first.data)->transfer_id));
    receive(f.client,&first);
    REQUIRE(md->tx.used_slots == 1);
    media_delivery_cancel_channel(f.client,GROUP);
    REQUIRE(!md->slot_waiter_count && !md->tx.used_slots);
    for (unsigned i = 0; i < packet_count; i++) REQUIRE(packets[i].data[0] != MEDIA_SUBCMD_SLOT_READY);
    finish(&f);
    puts("slot notice: one fresh waiter, no missing piece, duplicate or reservation: PASS");
}

static void test_relay_progress(void) {
    struct fixture f = ready(4*MEDIA_STRIDE);
    struct media_download* dl = download(f.client);
    dl->peer_limit = 1;
    for (unsigned i = 0; i < 3; i++) {
        struct packet data = chunk_packet(f.client,i ? (i == 1 ? 8192 : 8192+MEDIA_STRIDE) : 0,4096);
        receive(f.client,&data);
    }
    poll_ready();
    capture_blocks = 1;
    struct packet req = request_packet(dl,media_fixture_id(0x300));
    struct media_pkt_block_req* r = (void*)req.data;
    r->lanes = 5;
    r->negotiate = MEDIA_GRANT_FREE;
    receive(f.client,&req);
    REQUIRE(packet_count == 1 && last_grant.lanes == 4 && packets[0].data[0] == MEDIA_SUBCMD_SOURCES);
    packet_count = 0;
    req.from = media_fixture_id(0x301);
    REQUIRE(!media_index_generate_uuid(r->transfer_id));
    receive(f.client,&req);
    REQUIRE(packet_count == 1 && last_grant.lanes == 1 && packets[0].data[0] == MEDIA_SUBCMD_SOURCES);
    finish(&f);
    puts("relay grants: free first, then longest ready prefix: PASS");
}

/* Одновременные CHECK получают разные предложения без резервирования. Конкурирующие
 * REQ пересчитывают маску при фактическом открытии, освобождение немедленное. */
static void test_distribution(void) {
    struct fixture f = ready(6*MEDIA_STRIDE);
    struct media_download* dl = download(f.client);
    dl->peer_limit = 1;
    for (unsigned pos = 0; pos < 2*MEDIA_STRIDE; pos += 8192) {
        struct packet data = chunk_packet(f.client,pos,8192);
        receive(f.client,&data);
    }
    poll_ready();
    capture_blocks = 1;
    struct packet req[5];
    for (int i = 0; i < 5; i++) {
        req[i] = request_packet(dl,media_fixture_id(0x300 + i));
        struct media_pkt_block_req* r = (void*)req[i].data;
        r->check = 1;
        r->negotiate = MEDIA_GRANT_FREE;
        r->lanes = 255;
        receive(f.client,&req[i]);
        REQUIRE(!f.client->md.tx.used_slots && packet_count == 1);
        struct packet p = take_packet();
        struct media_pkt_probe_reply* check = (void*)p.data;
        REQUIRE(check->done.status == MEDIA_BLOCK_READY);
        if (i < 4) REQUIRE(check->available && check->offer == (3u << (2*i)));
        else REQUIRE(!check->available && !check->offer);
        r->check = 0;
        REQUIRE(!media_index_generate_uuid(r->transfer_id));
    }
    // Ограничение повторных советов оставляет доступными восстановление и обычные выдачи.
    struct packet repair = req[4];
    struct media_pkt_block_req* rr = (void*)repair.data;
    rr->check = 1;
    rr->negotiate = MEDIA_GRANT_REPAIR;
    REQUIRE(!media_index_generate_uuid(rr->transfer_id));
    receive(f.client,&repair);
    struct packet answer = take_packet();
    const struct media_pkt_probe_reply* recovery = (const void*)answer.data;
    REQUIRE(recovery->available && recovery->offer == 3 && !packet_count && !f.client->md.tx.used_slots);
    for (int i = 0; i < 5; i++) {
        receive(f.client,&req[i]);
        REQUIRE(packet_count == 1);
        struct packet p = take_packet();
        struct media_pkt_block_relay_full* reply = (void*)p.data;
        if (i < 4) {
            REQUIRE(reply->subcmd == MEDIA_SUBCMD_SOURCES && !reply->released && last_grant.lanes == (3 << (2*i)));
            REQUIRE(reply->num_relay_nodes == (i ? 2 : 1));
            if (!i) {
                REQUIRE(reply->neighbors[0].lanes == 252);
                REQUIRE(!memcmp(p.data+sizeof(*reply),dl->blocks->holders[dl->blocks->primary.holder],32));
            }
        } else {
            REQUIRE(reply->subcmd == MEDIA_SUBCMD_SOURCES && !reply->released && last_grant.lanes == 3);
            REQUIRE(f.client->md.tx.used_slots == 5);
            struct packet second = cancellation(req+i);
            receive(f.client,&second);
        }
    }
    REQUIRE(f.client->md.tx.used_slots == 4);
    poll_ready();
    unsigned seen = 0;
    while (packet_count) {
        struct packet p = take_packet();
        struct media_pkt_block_chunk* ch = (void*)p.data;
        REQUIRE(ch->subcmd == MEDIA_SUBCMD_BLOCK_CHUNK && ch->data_len == 8192);
        unsigned pair = 3u << (ch->offset / MEDIA_PIECE_BYTES);
        REQUIRE(!(seen & pair) && p.to == req[ch->offset % MEDIA_STRIDE / 8192].from);
        REQUIRE((pair & 255) || (seen & 255) == 255);
        seen |= pair;
    }
    REQUIRE(seen == 65535);
    struct packet cancel = cancellation(req);
    receive(f.client,&cancel);
    REQUIRE(f.client->md.tx.used_slots == 3);
    REQUIRE(!media_index_generate_uuid(((struct media_pkt_block_req*)req[4].data)->transfer_id));
    receive(f.client,req+4);
    REQUIRE(f.client->md.tx.used_slots == 4);
    struct packet p = take_packet();
    REQUIRE(p.data[0] == MEDIA_SUBCMD_SOURCES && last_grant.lanes == 3);
    for (int i = 1; i < 5; i++) {
        cancel = cancellation(req+i);
        receive(f.client,&cancel);
    }
    REQUIRE(!f.client->md.tx.used_slots);
    finish(&f);
    puts("negotiated fanout, optimistic probes, complementary masks and immediate reuse: PASS");
}

/* У ретранслятора одна ветвь на пару полос. Четверо получателей одновременно
 * восстанавливают её. Предложение второй выдачи не должно открывать гонку за ней. */
static void test_repair_burst(void) {
    struct fixture f = ready(6*MEDIA_STRIDE);
    struct media_download* dl = download(f.client);
    dl->peer_limit = 1;
    struct packet data = chunk_packet(f.client,0,8192);
    receive(f.client,&data);
    poll_ready();
    capture_blocks = 1;
    struct packet first = request_packet(dl,media_fixture_id(0x300));
    ((struct media_pkt_block_req*)first.data)->lanes = 3;
    receive(f.client,&first);
    REQUIRE(f.client->md.tx.used_slots == 1 && !packet_count);
    struct packet probe;
    for (unsigned i = 0; i < 4; i++) {
        probe = request_packet(dl,media_fixture_id(0x301+i));
        struct media_pkt_block_req* r = (void*)probe.data;
        r->check = MEDIA_CHECK;
        r->negotiate = MEDIA_GRANT_REPAIR;
        r->lanes = 3;
        receive(f.client,&probe);
        REQUIRE(f.client->md.tx.used_slots == 1 && packet_count == 1);
        struct packet answer = take_packet();
        const struct media_pkt_probe_reply* ready = (const void*)answer.data;
        REQUIRE(ready->done.status == MEDIA_BLOCK_READY && ready->count == 1);
        REQUIRE(ready->available == !i && ready->offer == (i ? 0 : 3));
    }
    // Уточнить состояние точной полосы и тут же запросить DATA всё ещё можно.
    struct media_pkt_block_req* r = (void*)probe.data;
    REQUIRE(!media_index_generate_uuid(r->transfer_id));
    r->negotiate = MEDIA_GRANT_EXACT;
    receive(f.client,&probe);
    REQUIRE(packet_count == 1 && ((struct media_pkt_probe_reply*)packets[0].data)->available);
    take_packet();
    r->check = MEDIA_REQUEST_DATA;
    r->negotiate = MEDIA_GRANT_REPAIR;
    REQUIRE(!media_index_generate_uuid(r->transfer_id));
    receive(f.client,&probe);
    REQUIRE(f.client->md.tx.used_slots == 2 && packet_count == 1 && packets[0].data[0] == MEDIA_SUBCMD_SOURCES);
    take_packet();
    struct packet cancel = cancellation(&probe);
    receive(f.client,&cancel);
    cancel = cancellation(&first);
    receive(f.client,&cancel);
    REQUIRE(!f.client->md.tx.used_slots);
    finish(&f);
    puts("repair CHECK burst, alternate branch and immediate DATA admission: PASS");
}

/* Два одинаковых запроса принимаются одновременно. Оба получают все готовые
 * части, но в первых пакетах на разных ветвях распространяются разные данные. */
static void test_fanout(void) {
    struct fixture f = ready(6*MEDIA_STRIDE);
    struct media_download* dl = download(f.client);
    dl->peer_limit = 1;
    for (unsigned pos = 0; pos < 2*MEDIA_STRIDE; pos += 8192) {
        struct packet data = chunk_packet(f.client,pos,8192);
        receive(f.client,&data);
    }
    poll_ready();
    REQUIRE(dl->blocks->source->available == 2*MEDIA_STRIDE);
    uint64_t peers[] = {media_fixture_id(0x300), media_fixture_id(0x400)};
    struct packet requests[2];
    capture_blocks = 1;
    for (int i = 0; i < 2; i++) {
        requests[i] = request_packet(dl,peers[i]);
        ((struct media_pkt_block_req*)requests[i].data)->lanes = 255;
        receive(f.client,&requests[i]);
    }
    REQUIRE(f.client->md.tx.used_slots == 2);
    poll_ready();
    unsigned seen[2] = {0}, first[2] = {0};
    int recommendations = 0;
    while (packet_count) {
        struct packet packet = take_packet();
        if (packet.data[0] == MEDIA_SUBCMD_SOURCES) {
            REQUIRE(packet.to == peers[1]);
            recommendations++;
            continue;
        }
        const struct media_pkt_block_chunk* ch = (void*)packet.data;
        REQUIRE(ch->subcmd == MEDIA_SUBCMD_BLOCK_CHUNK);
        int i = packet.to == peers[0] ? 0 : 1;
        REQUIRE(packet.to == peers[i] && ch->offset + ch->data_len <= 2*MEDIA_STRIDE);
        if (!seen[i]) first[i] = ch->offset;
        for (unsigned pos = ch->offset; pos < ch->offset+ch->data_len; pos += MEDIA_PIECE_BYTES) {
            unsigned bit = 1u << (pos / MEDIA_PIECE_BYTES);
            REQUIRE(!(seen[i] & bit));
            // Пока есть новые готовые части, вторая ветвь не должна повторять первую.
            if ((seen[0] | seen[1]) != 65535) REQUIRE(!(seen[1-i] & bit));
            seen[i] |= bit;
        }
    }
    REQUIRE(recommendations == 1 && first[0] != first[1]);
    REQUIRE(seen[0] == 65535 && seen[1] == 65535);
    for (int i = 0; i < 2; i++) {
        struct packet cancel = cancellation(requests+i);
        receive(f.client,&cancel);
    }
    REQUIRE(!f.client->md.tx.used_slots);
    finish(&f);
    puts("overlapping masks, distinct first DATA and fair delivery of all available parts: PASS");
}

/* Встречный CHECK даёт адрес кандидата, но не разрешение на DATA. */
static void test_inbound_candidate(void) {
    struct fixture f = ready(8*MEDIA_STRIDE);
    struct media_download* dl = download(f.client);
    struct media_download_block* b = dl->blocks;
    memset(dl->checks,0,sizeof(dl->checks));
    b->num_holders = 1;
    b->candidates[1] = (struct md_candidate){0};
    b->checked = 1;
    struct packet request = request_packet(dl,media_fixture_id(0x300));
    struct media_pkt_block_req* req = (void*)request.data;
    req->check = 1;
    req->lanes = 255;
    req->from[3] = MEDIA_PIECE_BYTES-1;
    receive(f.client,&request); poll_ready();
    REQUIRE(b->num_holders == 1 && !dl->checks->started);
    req->from[3] = MEDIA_PIECE_BYTES;
    receive(f.client,&request); poll_ready();
    REQUIRE(b->num_holders == 2 && dl->checks->started && dl->checks->holder == 1);
    REQUIRE(dl->checks->checking && !dl->extra->started && !b->candidates[1].until);
    REQUIRE(!f.client->md.tx.used_slots && dl->inflight == 1 && b->primary.lanes == 255);
    uint8_t id[16];
    memcpy(id,dl->checks->id,16);
    receive(f.client,&request); poll_ready();
    REQUIRE(b->num_holders == 2 && !memcmp(id,dl->checks->id,16) && !dl->checks[1].started);
    finish(&f);
    puts("inbound stripe cursor discovers a new peer once without trusting availability or reserving DATA: PASS");
}

/* Первая ветвь ушла после двух частей полосы 0 и одной части полосы 2.
 * На второй ветви выгоднее повторить одну часть и сразу продолжить полосу 2. */
static void test_stripe_catchup(void) {
    struct fixture f = ready(6*MEDIA_STRIDE);
    struct media_download* dl = download(f.client);
    dl->peer_limit = 1;
    struct packet head = chunk_packet(f.client,0,8192);
    struct packet third = chunk_packet(f.client,8192,4096);
    struct packet next = chunk_packet(f.client,MEDIA_STRIDE,4096);
    receive(f.client,&head); receive(f.client,&third); receive(f.client,&next);
    poll_ready();
    capture_blocks = 1;
    struct packet old = request_packet(dl,media_fixture_id(0x300));
    ((struct media_pkt_block_req*)old.data)->lanes = 5;
    receive(f.client,&old); poll_ready();
    REQUIRE(packet_count == 3);
    while (packet_count) take_packet();
    struct packet cancel = cancellation(&old);
    receive(f.client,&cancel);
    struct packet a = chunk_packet(f.client,2*MEDIA_STRIDE,4096);
    struct packet b = chunk_packet(f.client,MEDIA_STRIDE+8192,4096);
    receive(f.client,&a); receive(f.client,&b); poll_ready();
    struct packet other = request_packet(dl,media_fixture_id(0x400));
    ((struct media_pkt_block_req*)other.data)->lanes = 2;
    struct packet req = request_packet(dl,media_fixture_id(0x301));
    ((struct media_pkt_block_req*)req.data)->lanes = 5;
    receive(f.client,&other); receive(f.client,&req); poll_ready();
    unsigned expected[] = {8192, MEDIA_STRIDE+8192, 0, MEDIA_STRIDE, 2*MEDIA_STRIDE};
    unsigned n = 0;
    while (packet_count) {
        struct packet p = take_packet();
        if (p.to != req.from || p.data[0] != MEDIA_SUBCMD_BLOCK_CHUNK) continue;
        const struct media_pkt_block_chunk* ch = (void*)p.data;
        REQUIRE(n < 5 && ch->offset == expected[n] && ch->data_len == 4096);
        n++;
    }
    REQUIRE(n == 5);
    cancel = cancellation(&other); receive(f.client,&cancel);
    cancel = cancellation(&req); receive(f.client,&cancel);
    finish(&f);
    puts("relay resumes the closest new stripe after a downstream cancellation: PASS");
}

static void test_stripe_relay(void) {
    struct fixture f = ready(6*MEDIA_STRIDE);
    struct media_download* dl = download(f.client);
    dl->peer_limit = 1;
    for (unsigned i = 0; i < 3; i++) {
        struct packet p = chunk_packet(f.client, MEDIA_STRIDE*i+4096, 8192);
        receive(f.client,&p);
    }
    REQUIRE(!dl->blocks->source->available);
    capture_blocks = 1;
    struct packet request = request_packet(dl,media_fixture_id(0x300));
    struct media_pkt_block_req* req = (void*)request.data;
    req->lanes = 6; req->check = 1; req->from[1] = 4096;
    receive(f.client,&request); poll_ready();
    REQUIRE(!f.client->md.tx.used_slots && packet_count == 1);
    struct packet offer = take_packet();
    const struct media_pkt_block_done* done = (void*)offer.data;
    REQUIRE(done->subcmd == MEDIA_SUBCMD_BLOCK_DONE && done->status == MEDIA_BLOCK_READY && done->ready[1] == 12288);
    req->check = 0;
    REQUIRE(!media_index_generate_uuid(req->transfer_id));
    receive(f.client,&request);
    struct packet cancel = cancellation(&request);
    ((struct media_pkt_cancel*)cancel.data)->lanes = 4;
    receive(f.client,&cancel); poll_ready();
    REQUIRE(f.client->md.tx.used_slots == 1 && packet_count == 2);
    for (unsigned i = 1; i < 3; i++) {
        struct packet p = take_packet();
        const struct media_pkt_block_chunk* ch = (void*)p.data;
        REQUIRE(ch->subcmd == MEDIA_SUBCMD_BLOCK_CHUNK && ch->offset == i*MEDIA_STRIDE+4096 && ch->data_len == 4096);
    }
    cancel = cancellation(&request);
    receive(f.client,&cancel);
    REQUIRE(!f.client->md.tx.used_slots);
    finish(&f);
    puts("relay non-prefix stripe, control-only check, explicit start and partial cancellation: PASS");
}

static void expect_relay_data(uint32_t pos, uint32_t size) {
    struct packet p = take_packet();
    const struct media_pkt_block_chunk* ch = (const void*)p.data;
    REQUIRE(ch->subcmd == MEDIA_SUBCMD_BLOCK_CHUNK && ch->offset == pos && ch->data_len == size);
    REQUIRE(p.len == media_chunk_bytes(ch));
    for (unsigned i = 0; i < size; i++) REQUIRE(p.data[sizeof(*ch)+i] == (uint8_t)(pos+i));
}

static void test_piece_paths(void) {
    for (unsigned variant = 0; variant < 7; variant++) {
        struct fixture f = ready(4*MEDIA_STRIDE);
        struct media_download* dl = download(f.client);
        struct media_download_block* b = dl->blocks;
        dl->peer_limit = 1;
        struct packet head = chunk_packet(f.client,0,MEDIA_BLOCK_DATA_MAX);
        struct media_pkt_block_chunk* ch = (void*)head.data;
        ch->hops[0] = MEDIA_PATH_HOPS;
        ch->hops[1] = 2;
        uint32_t sender, local;
        REQUIRE(!topo_address_short(b->holders[b->primary.holder],&sender));
        REQUIRE(!topo_address_short(f.client->my_ed25519_pubkey,&local));
        struct media_lane_hop* path = (void*)(head.data+sizeof(*ch)+ch->data_len);
        for (unsigned i = 0; i < MEDIA_PATH_HOPS+2; i++)
            path[i] = (struct media_lane_hop){.node=100+i,.seconds=1770000000+i,.stamp=(3<<MEDIA_HOP_SLOTS)|17,.held_ms=25,.progress=3};
        path[15].node = path[17].node = sender;
        if (variant == 1) ch->hops[0]++;
        if (variant == 2) path[16].stamp = 1001;
        if (variant == 3) path[17].node ^= 1;
        if (variant == 5) path[16].progress = 5;
        if (variant == 6) path[17].progress = 0;
        head.len = media_chunk_bytes(ch)-(variant == 4);
        receive(f.client,&head);
        if (variant) {
            REQUIRE(!b->received.bytes[0] && !b->received.bytes[1]);
            finish(&f);
            continue;
        }
        REQUIRE(b->source->paths[0].count == 16 && b->source->paths[1].count == 3);
        struct md_lane_path* saved = b->source->paths;
        path[1].seconds++;
        receive(f.client,&head);
        REQUIRE(saved->hops[0].seconds == 1770000001);
        // Полоса 1 уже на второй части, хотя сосед ниже запросит первую.
        struct packet next = chunk_packet(f.client,MEDIA_STRIDE+MEDIA_PIECE_BYTES,MEDIA_PIECE_BYTES);
        struct media_pkt_block_chunk* ch2 = (void*)next.data;
        ch2->hops[0] = 2;
        path[16].seconds++;
        memcpy(next.data+sizeof(*ch2)+ch2->data_len,path+16,2*sizeof(*path));
        next.len = media_chunk_bytes(ch2);
        receive(f.client,&next);
        REQUIRE(b->received.bytes[1] == 2*MEDIA_PIECE_BYTES);
        poll_ready();
        struct packet request = request_packet(dl,media_fixture_id(0x300));
        ((struct media_pkt_block_req*)request.data)->lanes = 3;
        capture_blocks = 1;
        f.client->md.tx.limit = 4;
        f.client->md.tx.queue_sample = md_time_sample(130);
        f.client->md.tx.demand_until = get_time_us()+1000000;
        receive(f.client,&request);
        poll_ready();
        struct packet out = take_packet();
        const struct media_pkt_block_chunk* data = (const void*)out.data;
        REQUIRE(data->subcmd == MEDIA_SUBCMD_BLOCK_CHUNK && data->hops[0] == 16 && data->hops[1] == 3);
        REQUIRE(out.len == media_chunk_bytes(data) && data->data_len == MEDIA_BLOCK_DATA_MAX);
        const struct media_lane_hop* sent = (const void*)(out.data+sizeof(*data)+data->data_len);
        REQUIRE(sent[0].node == 101 && sent[14].node == sender && sent[15].node == local);
        REQUIRE(sent[16].node == 116 && sent[17].node == sender && sent[18].node == local);
        REQUIRE(sent[16].held_ms == 25 && sent[16].seconds == 1770000017);
        REQUIRE((sent[15].progress & MEDIA_HOP_PARTS) == 1 && (sent[18].progress & MEDIA_HOP_PARTS) == 2);
        REQUIRE((sent[15].progress >> MEDIA_HOP_USED & 15) == 1 && !sent[15].interval);
        REQUIRE(sizeof(*sent) == 16 && sent[15].tx_delay == md_time_sample(130));
        REQUIRE((sent[15].progress & MEDIA_HOP_DEMAND) && !(sent[15].progress & MEDIA_HOP_PRESSURE));
        REQUIRE((sent[15].stamp >> MEDIA_HOP_SLOTS) == 3 && (sent[18].stamp >> MEDIA_HOP_SLOTS) == 3);
        REQUIRE(!(sent[15].stamp & MEDIA_HOP_ORIGIN) && !(saved->hops[15].stamp >> MEDIA_HOP_SLOTS));
        REQUIRE(!memcmp(head.data+sizeof(*ch),out.data+sizeof(*data),data->data_len));
        finish(&f);
    }
    puts("lane histories: latest progress, distinct paths, 16-hop rotation, live slots, duplicate, malformed and truncated tails: PASS");
}

/* Выдача уже открыта. Соседняя часть может прийти как до, так и после освобождения очереди. */
static void test_relay_send_ready(void) {
    struct fixture f = ready(4*MEDIA_STRIDE);
    struct media_download* dl = download(f.client);
    dl->peer_limit = 1;
    struct packet head = chunk_packet(f.client,0,MEDIA_BLOCK_DATA_MAX);
    receive(f.client,&head);
    struct packet request = request_packet(dl,media_fixture_id(0x300));
    ((struct media_pkt_block_req*)request.data)->lanes = 3;
    capture_blocks = 1;
    receive(f.client,&request);
    poll_ready();
    expect_relay_data(0,MEDIA_BLOCK_DATA_MAX);
    REQUIRE(!packet_count);

    // Свободный выход. Первая часть уходит до прихода второй, обе без продвижения таймеров.
    for (unsigned i = 0; i < 2; i++) {
        unsigned pos = MEDIA_STRIDE+i*MEDIA_PIECE_BYTES;
        struct packet part = chunk_packet(f.client,pos,MEDIA_PIECE_BYTES);
        receive(f.client,&part);
        poll_ready();
        expect_relay_data(pos,MEDIA_PIECE_BYTES);
        REQUIRE(!packet_count);
    }

    // Пока выход занят, поступают обе части. После освобождения места они уходят одним DATA.
    struct ETCP_ROUTER_CONN* c = etcp_router_conn_get(f.client,GROUP,request.from,ETCP_RT_ID_MEDIA_DELIVERY);
    REQUIRE(c);
    queue_set_threshold(c->send_q,0,0);
    struct ll_entry* occupied = queue_entry_new(0);
    REQUIRE(occupied && !queue_data_put(c->send_q,occupied));
    for (unsigned i = 0; i < 2; i++) {
        struct packet part = chunk_packet(f.client,2*MEDIA_STRIDE+i*MEDIA_PIECE_BYTES,MEDIA_PIECE_BYTES);
        receive(f.client,&part);
        poll_ready();
        REQUIRE(!packet_count);
    }
    REQUIRE(queue_data_get(c->send_q) == occupied);
    queue_entry_free(occupied);
    poll_ready();
    expect_relay_data(2*MEDIA_STRIDE,MEDIA_BLOCK_DATA_MAX);
    REQUIRE(!packet_count);
    struct packet cancel = cancellation(&request);
    receive(f.client,&cancel);
    REQUIRE(!f.client->md.tx.used_slots);
    finish(&f);
    puts("open relay sends 4 KiB immediately and joins two ready parts when the queue drains: PASS");
}

static void test_growing_relay(void) {
    struct fixture f = ready(RELAY_SIZE); capture_blocks = 1; sent_hook = occupy_slow_queue;
    struct media_download* dl = download(f.client);
    struct media_block_source* source = dl->blocks[0].source;
    char temporary[FILE_IO_PATH_MAX]; snprintf(temporary, sizeof(temporary), "%s", source->storage.temporary);
    struct packet requests[2] = {request_packet(dl, media_fixture_id(0x300)), request_packet(dl, media_fixture_id(0x400))};
    receive(f.client, &requests[0]); receive(f.client, &requests[1]);
    REQUIRE(source->refs == 3); poll_ready(); REQUIRE(!packet_count);
    struct ETCP_ROUTER_CONN* slow = etcp_router_conn_get(f.client, GROUP, media_fixture_id(0x300), ETCP_RT_ID_MEDIA_DELIVERY);
    queue_set_threshold(slow->send_q, 0, 0);
    struct packet first = chunk_packet(f.client, 0, MEDIA_BLOCK_DATA_MAX); receive(f.client, &first);
    struct packet second = chunk_packet(f.client, MEDIA_BLOCK_DATA_MAX, MEDIA_BLOCK_DATA_MAX); receive(f.client, &second);
    REQUIRE(source->available == RELAY_PREFIX && dl->blocks[0].bytes_received == RELAY_PREFIX);
    poll_ready(); uint32_t bytes[2] = {0}; int done[2] = {0}; check_relay_packets(bytes, done);
    REQUIRE(bytes[0] == MEDIA_BLOCK_DATA_MAX && bytes[1] == RELAY_PREFIX && !done[0] && !done[1]);
    unchanged(f.client, &first); poll_ready(); REQUIRE(!packet_count && source->available == RELAY_PREFIX);
    struct packet tail = chunk_packet(f.client, RELAY_PREFIX, 952); receive(f.client, &tail);
    struct packet end = done_packet(f.client); receive(f.client, &end); poll_ready();
    REQUIRE(!download(f.client) && done_count == 1 && !done_err && !access(temporary, F_OK));
    poll_ready(); check_relay_packets(bytes, done); REQUIRE(done[1] == 1 && !done[0]);
    for (int i = 0; i < 2; i++) {
        struct ll_entry* entry = queue_data_get(slow->send_q); REQUIRE(entry); queue_entry_free(entry);
        poll_ready(); check_relay_packets(bytes, done); REQUIRE(!done[0] && !access(temporary, F_OK));
    }
    REQUIRE(bytes[0] == RELAY_SIZE);
    struct ll_entry* entry = queue_data_get(slow->send_q); REQUIRE(entry); queue_entry_free(entry);
    poll_ready(); check_relay_packets(bytes, done);
    REQUIRE(done[0] == 1 && access(temporary, F_OK) && !f.client->md.streams && !f.client->md.block_sources->head);
    finish(&f);
    puts("growing relay: independent offsets, real queue backpressure, duplicate, retained temp, DATA tail before DONE: PASS");
}

static void test_relay_cancel(void) {
    struct fixture f = ready(1); capture_blocks = 1;
    struct media_download* dl = download(f.client); struct media_block_source* source = dl->blocks[0].source;
    char temporary[FILE_IO_PATH_MAX]; snprintf(temporary, sizeof(temporary), "%s", source->storage.temporary);
    struct packet a = request_packet(dl, media_fixture_id(0x300)), b = request_packet(dl, media_fixture_id(0x400)), cancel = cancellation(&a);
    receive(f.client, &a); receive(f.client, &b); REQUIRE(source->refs == 3);
    receive(f.client, &a); REQUIRE(source->refs == 3); // Повтор запроса не создаёт новую выдачу.
    for (size_t length = 1; length < cancel.len; length++) {
        struct packet bad = cancel; bad.len = length; receive(f.client, &bad); REQUIRE(source->refs == 3);
    }
    struct packet bad = cancel; ((struct media_pkt_cancel*)bad.data)->transfer_id[0]++;
    receive(f.client, &bad); REQUIRE(source->refs == 3);
    bad = cancel; bad.group++; receive(f.client, &bad); REQUIRE(source->refs == 3);
    bad = cancel; bad.from++; receive(f.client, &bad); REQUIRE(source->refs == 3);
    receive(f.client, &cancel); REQUIRE(source->refs == 2);
    REQUIRE(!media_download_cancel(f.client, dl->media_id, NULL, 0)); REQUIRE(!access(temporary, F_OK));
    poll_ready(); int errors = 0;
    while (packet_count) {
        struct packet p = take_packet();
        if (p.to != media_fixture_id(0x400)) continue;
        REQUIRE(p.data[0] == MEDIA_SUBCMD_BLOCK_DONE && ((struct media_pkt_block_done*)p.data)->status == MEDIA_BLOCK_UNAVAILABLE);
        errors++;
    }
    REQUIRE(errors == 1 && !access(temporary, F_OK) && !f.client->md.streams && done_count == 1 && done_err == -2);
    finish(&f);
    puts("relay cancellation: exact attempt, idempotent request, sibling isolation and producer failure cleanup: PASS");
}

static void test_relay_generation(void) {
    {
        struct fixture f = ready(1);
        struct media_download* dl = download(f.client);
        struct media_block_source* old_source = dl->blocks[0].source;
        char old_path[FILE_IO_PATH_MAX]; snprintf(old_path, sizeof(old_path), "%s", old_source->storage.temporary);
        struct packet request = request_packet(dl, media_fixture_id(0x300)); receive(f.client, &request);
        struct ETCP_ROUTER_CONN* slow = etcp_router_conn_get(f.client, GROUP, media_fixture_id(0x300), ETCP_RT_ID_MEDIA_DELIVERY);
        queue_set_threshold(slow->send_q, 0, 0);
        struct ll_entry* pending = queue_entry_new(0); REQUIRE(pending && !queue_data_put(slow->send_q, pending));
        struct packet old_chunk = chunk_packet(f.client, 0, 1), old_done = done_packet(f.client);
        receive(f.client, &old_chunk); receive(f.client, &old_done); poll_ready();
        REQUIRE(!download(f.client) && old_source->refs == 1 && old_source->verified && !access(old_path, F_OK));
        start(f.client, &f.metadata);
        REQUIRE(!download(f.client) && done_count == 2 && !done_err && query_count == 1 && !old_source->indexed);
        receive(f.client, &old_chunk); receive(f.client, &old_done);
        capture_blocks = 1;
        pending = queue_data_get(slow->send_q); REQUIRE(pending); queue_entry_free(pending); poll_ready();
        REQUIRE(access(old_path, F_OK) && !f.client->md.streams && packet_count == 2);
        REQUIRE(packets[0].data[0] == MEDIA_SUBCMD_BLOCK_CHUNK && packets[1].data[0] == MEDIA_SUBCMD_BLOCK_DONE);
        REQUIRE(!memcmp(((struct media_pkt_block_chunk*)packets[0].data)->transfer_id,
            ((struct media_pkt_block_req*)request.data)->transfer_id, 16));
        REQUIRE(((struct media_pkt_block_done*)packets[1].data)->status == MEDIA_BLOCK_OK);
        REQUIRE(done_count == 2 && !done_err && !download(f.client));
        finish(&f);
    }
    puts("relay across restart: complete cache is reused and kept until the old stream drains: PASS");
}

static void test_destinations(void) {
    struct fixture f = ready(1); struct media_download* dl = download(f.client);
    char alias[1024]; snprintf(alias, sizeof(alias), "%s/./result.bin", directory);
    REQUIRE(!media_delivery_reserve(f.client, alias));
    struct media_index_result other = result(1); other.media_id[0]++;
    REQUIRE(media_download_start(f.client, GROUP, &other, alias, directory, media_test_public(SERVER, (uint8_t[32]){0}), completed, NULL, NULL, NULL, 0) == -1);
    REQUIRE(!done_count && download(f.client) == dl);
    REQUIRE(!media_download_cancel(f.client, dl->media_id, NULL, 0));
    struct media_destination* writer = media_delivery_reserve(f.client, alias); REQUIRE(writer);
    REQUIRE(media_download_start(f.client, GROUP, &other, alias, directory, media_test_public(SERVER, (uint8_t[32]){0}), completed, NULL, NULL, NULL, 0) == -1);
    media_delivery_release(f.client, writer); start(f.client, &other);
    REQUIRE(download(f.client)); media_index_result_free(&other); finish(&f);
    puts("normalized destination reservation is shared by incoming and outgoing writers and released on cancel: PASS");
}

static int deny_registration(void* arg, int action, const char* table, const char* column, const char* db, const char* trigger) {
    (void)arg; (void)column; (void)db; (void)trigger;
    return action == SQLITE_INSERT && !strcmp(table, "media_files") ? SQLITE_DENY : SQLITE_OK;
}

static void test_registration_failure_and_keys(void) {
    struct fixture f = ready(4); old_destination(f.client);
    struct packet chunk = chunk_packet(f.client, 0, 4); receive(f.client, &chunk);
    REQUIRE(!sqlite3_set_authorizer(f.client->topo_sqlite_db, deny_registration, NULL));
    struct packet done = done_packet(f.client); receive(f.client, &done);
    REQUIRE(!sqlite3_set_authorizer(f.client->topo_sqlite_db, NULL, NULL));
    REQUIRE(!download(f.client) && done_count == 1 && done_err == -1 && !f.client->md.destinations);
    char path[512]; snprintf(path, sizeof(path), "%s/result.bin", directory);
    uint8_t hash[32]; REQUIRE(!ma_sha256_file(path, hash) && !memcmp(hash, f.metadata.content_hash, 32));
    sqlite3_stmt* statement = NULL;
    REQUIRE(!sqlite3_prepare_v2(f.client->topo_sqlite_db,
        "SELECT (SELECT COUNT(*) FROM media_files),(SELECT COUNT(*) FROM media_preparations)", -1, &statement, NULL));
    REQUIRE(sqlite3_step(statement) == SQLITE_ROW && !sqlite3_column_int(statement, 0) && sqlite3_column_int(statement, 1) == 2);
    REQUIRE(!sqlite3_finalize(statement));
    for (int variant = 0; variant < 4; variant++) {
        const char* values[] = {"NULL", "zeroblob(31)", "zeroblob(33)", "x''"};
        char sql[256]; snprintf(sql, sizeof(sql), "UPDATE peers_" GROUP_KEY " SET ed25519_pubkey=%s WHERE node_id=fixture_node(256)", values[variant]);
        REQUIRE(!sqlite3_exec(f.client->topo_sqlite_db, sql, NULL, NULL, NULL));
        REQUIRE(media_download_start(f.client, GROUP, &f.metadata, path, directory, media_test_public(SERVER, (uint8_t[32]){0}), completed, NULL, NULL, NULL, 0) == -1);
        REQUIRE(done_count == 1 && !f.client->md.destinations);
    }
    finish(&f);
    puts("registration failure retains published/prepared file; missing and malformed author keys reject before callbacks: PASS");
}

/* Каждый DATA занимает очередь до следующего ручного шага. ACK за второе окно
 * задаёт исходную скорость, за третье — эффект паузы на соседнем канале. */
static void probe_send(struct UTUN_INSTANCE* inst, uint64_t group, uint64_t peer, int cmd) {
    if (cmd != MEDIA_SUBCMD_BLOCK_CHUNK) return;
    struct ETCP_ROUTER_CONN* c = etcp_router_conn_get(inst, group, peer, ETCP_RT_ID_MEDIA_DELIVERY);
    REQUIRE(c);
    c->tx_acked = ++c->tx_seq;
    struct ll_entry* entry = queue_entry_new(sizeof(uint64_t));
    REQUIRE(entry);
    uint64_t stamp = get_time_us() - 300000;
    memcpy(entry->data, &stamp, sizeof(stamp));
    REQUIRE(!queue_data_put(c->send_q, entry));
}

static void probe_step(struct ETCP_ROUTER_CONN* c) {
    struct ll_entry* e = queue_data_get(c->send_q);
    REQUIRE(e);
    queue_entry_free(e);
    poll_ready();
}

static void probe_tick(struct md_tx_control* tx) {
    uint64_t previous = tx->sampled, deadline = get_time_us() + 700000;
    while (tx->sampled == previous && get_time_us() < deadline) uasync_poll(ua, 2);
    REQUIRE(tx->sampled > previous);
}

static void advance_tx_seq(struct UTUN_INSTANCE* inst, uint64_t group, uint64_t peer, int cmd) {
    if (cmd != MEDIA_SUBCMD_BLOCK_CHUNK) return;
    struct ETCP_ROUTER_CONN* c = etcp_router_conn_get(inst,group,peer,ETCP_RT_ID_MEDIA_DELIVERY);
    REQUIRE(c);
    c->tx_seq++;
}

/* Обе ветви исчерпали кредит DATA. Задержка одного замера не должна резать
 * приём. При устойчивом дефиците потомки получают адрес до снятия входа. */
static void test_relay_pressure(int author) {
    struct fixture f = ready(9*MEDIA_STRIDE);
    struct media_download* dl = download(f.client);
    dl->peer_limit = 1;
    struct media_download_block* b = dl->blocks;
    struct md_tx_control* tx = &f.client->md.tx;
    if (author) memcpy(dl->author_pubkey,b->holders[b->primary.holder],32);
    tx->period_ms = 100;
    struct packet req[2];
    for (unsigned round = 0; round < 5; round++) {
        for (unsigned off = 0; off < MEDIA_STRIDE; off += 8192) {
            struct packet data = chunk_packet(f.client,round*MEDIA_STRIDE+off,8192);
            receive(f.client,&data);
        }
        poll_ready();
        if (!round) {
            sent_hook = advance_tx_seq;
            capture_blocks = 1;
            for (int i = 0; i < 2; i++) {
                req[i] = request_packet(dl,media_fixture_id(0x300+i));
                ((struct media_pkt_block_req*)req[i].data)->lanes = i ? 0xf0 : 0x0f;
                receive(f.client,&req[i]);
            }
            poll_ready();
            REQUIRE(tx->used_slots == 2);
            packet_count = 0;
        }
        probe_tick(tx);
        if (round < 4) REQUIRE(b->primary.lanes == 255 && !b->source->suspended && tx->used_slots == 2);
    }
    if (author) {
        REQUIRE(b->primary.lanes == 255 && !b->source->suspended && tx->used_slots == 2);
        finish(&f);
        puts("relay pressure preserves the author's input: PASS");
        return;
    }
    REQUIRE(b->primary.lanes == 128 && b->source->suspended == 127 && tx->used_slots == 1);
    unsigned redirects = 0, cancels = 0;
    while (packet_count) {
        struct packet p = take_packet();
        if (p.data[0] == MEDIA_SUBCMD_SOURCES) {
            struct media_pkt_block_relay_full* r = (void*)p.data;
            REQUIRE(r->num_relay_nodes == 1 && !memcmp(p.data+sizeof(*r),b->holders[b->primary.holder],32));
            REQUIRE(r->released == (p.to == req[0].from ? 15 : 112) && !cancels);
            redirects++;
        } else if (p.data[0] == MEDIA_SUBCMD_CANCEL) {
            REQUIRE(((struct media_pkt_cancel*)p.data)->lanes == 127 && redirects == 2);
            cancels++;
        }
    }
    REQUIRE(redirects == 2 && cancels == 1);
    struct packet cancel = cancellation(req+1);
    receive(f.client,&cancel);
    REQUIRE(!tx->used_slots);
    b->source->recover_tb = get_time_tb();
    REQUIRE(!md_dl_check_stall(dl,get_time_tb()) && !b->source->suspended);
    finish(&f);
    puts("sustained relay pressure, two downstream redirects before input cancellation and recovery: PASS");
}

/* Два независимых запроса одного получателя к одной полной копии блока. */
static struct fixture shared_pair(struct packet req[2], uint8_t first, uint8_t second) {
    struct fixture f = ready(4*MEDIA_STRIDE);
    struct media_download* dl = download(f.client);
    for (int i = 0; i < 2; i++) {
        req[i] = request_packet(dl,media_fixture_id(0x300));
        ((struct media_pkt_block_req*)req[i].data)->lanes = i ? second : first;
    }
    for (unsigned i = 0; i < 16; i++) {
        struct packet part = chunk_packet(f.client,i*8192,8192);
        receive(f.client,&part);
    }
    struct packet done = done_packet(f.client);
    receive(f.client,&done);
    poll_ready();
    REQUIRE(done_count == 1 && !done_err);
    sent_hook = advance_tx_seq;
    return f;
}

/* Приглашение действует только на текущем входе. У получателя нет
 * разрешения на REQ до READY автора и отдельного локального UP. */
static struct packet seed_invitation(struct media_download* dl) {
    struct media_download_block* b = dl->blocks;
    struct packet p = {.from=fixture_address(b->holders[b->primary.holder]),.group=GROUP,.len=sizeof(struct media_pkt_cancel)};
    struct media_pkt_cancel* msg = (void*)p.data;
    msg->subcmd = MEDIA_SUBCMD_SEED_HELP;
    msg->lanes = 1;
    memcpy(msg->media_id,dl->media_id,16);
    memcpy(msg->block_id,b->block_id,16);
    memcpy(msg->transfer_id,b->primary.id,16);
    return p;
}

static void test_priority_guide(int recovered) {
    struct fixture f = ready(8*MEDIA_STRIDE);
    struct media_download* dl = download(f.client);
    struct media_download_block* b = dl->blocks;
    dl->peer_limit = 1;
    struct packet head = chunk_packet(f.client,0,MEDIA_PIECE_BYTES);
    receive(f.client,&head);
    poll_ready();
    memset(dl->checks,0,sizeof(dl->checks));
    f.client->md.path_coordination = 2;
    b->alert_tb = get_time_tb();
    b->alert_lane = 1;
    b->alert_pos = b->received.bytes[0];
    memcpy(b->alert_old,b->primary.id,16);
    memcpy(b->alert_peer,dl->author_pubkey,32);
    REQUIRE(!media_index_generate_uuid(b->alert_id));
    struct packet msg = {.from=SERVER,.group=GROUP,.len=sizeof(struct media_pkt_path_guide)};
    struct media_pkt_path_guide* r = (void*)msg.data;
    r->query.subcmd = MEDIA_SUBCMD_PATH_GUIDE;
    r->query.lanes = r->candidate.lanes = 1;
    memcpy(r->query.media_id,dl->media_id,16);
    memcpy(r->query.block_id,b->block_id,16);
    memcpy(r->query.transfer_id,b->alert_id,16);
    r->candidate.parts[0] = 4;
    media_test_public(media_fixture_id(1003),r->candidate.peer);
    capture_blocks = cm_hold = 1;
    unsigned opens = cm_opens;
    r->query.transfer_id[1] ^= 1;
    unchanged(f.client,&msg);
    r->query.transfer_id[1] ^= 1;
    msg.from = media_fixture_id(1006);
    unchanged(f.client,&msg);
    msg.from = SERVER;
    receive(f.client,&msg);
    REQUIRE(cm_opens == opens+1 && b->primary.lanes == 255 && dl->extra->connecting && !packet_count);
    if (recovered) {
        struct packet late = chunk_packet(f.client,MEDIA_STRIDE,MEDIA_PIECE_BYTES);
        receive(f.client,&late);
        REQUIRE(b->received.bytes[0] == 2*MEDIA_PIECE_BYTES);
    }
    cm_emit(cm_last,CONN_EVENT_UP);
    cm_hold = 0;
    poll_ready();
    if (!recovered) {
        REQUIRE(b->primary.lanes == 255 && dl->extra->started);
        struct packet part = lane_packet(f.client,dl->extra,MEDIA_STRIDE,4096);
        receive(f.client,&part);
    }
    int sent = 0, cancelled = 0;
    while (packet_count) {
        struct packet out = take_packet();
        if (out.data[0] == MEDIA_SUBCMD_BLOCK_REQ) {
            const struct media_pkt_block_req* req = (void*)out.data;
            if (req->check) continue;
            REQUIRE(out.to == media_fixture_id(1003) && req->negotiate == MEDIA_GRANT_GUIDED);
            REQUIRE(req->lanes == 1 && req->from[0] == MEDIA_PIECE_BYTES && !memcmp(req->transfer_id,b->alert_id,16));
            sent++;
        } else if (out.data[0] == MEDIA_SUBCMD_CANCEL) {
            REQUIRE(sent == 1 && ((struct media_pkt_cancel*)out.data)->lanes == 1);
            cancelled++;
        }
    }
    REQUIRE(sent == !recovered && cancelled == !recovered && b->primary.lanes == (recovered ? 255 : 254));
    finish(&f);
    puts("priority guide checks authority, UUID, CM UP and recovery before cancelling only the stalled lane: PASS");
}

static void test_priority_grant(void) {
    struct fixture f = ready(4*MEDIA_STRIDE);
    struct media_download* dl = download(f.client);
    dl->peer_limit = 1;
    struct packet head = chunk_packet(f.client,0,MEDIA_BLOCK_DATA_MAX);
    receive(f.client,&head);
    poll_ready();
    f.client->md.path_coordination = 2;
    f.client->md.tx.limit = 1;
    struct packet busy = request_packet(dl,media_fixture_id(0x301));
    ((struct media_pkt_block_req*)busy.data)->lanes = 2;
    receive(f.client,&busy);
    poll_ready();
    REQUIRE(f.client->md.tx.used_slots == 1);
    struct packet req = request_packet(dl,media_fixture_id(0x300));
    struct media_pkt_block_req* w = (void*)req.data;
    w->lanes = 1;
    w->negotiate = MEDIA_GRANT_GUIDED;
    struct packet msg = cancellation(&req);
    struct media_pkt_path_query* q = (void*)msg.data;
    msg.len = sizeof(*q);
    q->query.subcmd = MEDIA_SUBCMD_PATH_QUERY;
    q->query.lanes = 1;
    media_test_public(req.from,q->receiver);
    capture_blocks = 1;
    receive(f.client,&msg); // Обычный участник.
    REQUIRE(!packet_count);
    msg.from = SERVER;
    receive(f.client,&msg);
    REQUIRE(packet_count == 1 && f.client->md.tx.used_slots == 1);
    struct packet reply = take_packet();
    const struct media_pkt_path_state* state = (const void*)reply.data;
    REQUIRE(state->query.subcmd == MEDIA_SUBCMD_PATH_STATE && state->count == 1);
    REQUIRE((state->hops[0].progress & MEDIA_HOP_PARTS) == 1 && !(state->hops[0].stamp >> MEDIA_HOP_SLOTS));
    w->transfer_id[0] ^= 1;
    receive(f.client,&req);
    w->transfer_id[0] ^= 1;
    REQUIRE(f.client->md.tx.used_slots == 1);
    packet_count = 0;
    cm_hold = 1;
    receive(f.client,&req);
    REQUIRE(f.client->md.tx.used_slots == 2);
    while (packet_count) REQUIRE(take_packet().data[0] == MEDIA_SUBCMD_SOURCES);
    cm_emit(cm_last,CONN_EVENT_UP);
    cm_hold = 0;
    poll_ready();
    expect_relay_data(0,MEDIA_PIECE_BYTES);
    struct packet cancel = cancellation(&req);
    receive(f.client,&cancel);
    REQUIRE(f.client->md.tx.used_slots == 1);
    receive(f.client,&req);
    REQUIRE(f.client->md.tx.used_slots == 1);
    finish(&f);
    puts("priority grant is single use, bound to coordinator, receiver, lane and UUID, up before DATA: PASS");
}

static void test_seed_invitation(void) {
    struct fixture f = ready(8*MEDIA_STRIDE);
    struct media_download* dl = download(f.client);
    struct media_download_block* b = dl->blocks;
    struct packet first = chunk_packet(f.client,0,MEDIA_PIECE_BYTES);
    receive(f.client,&first);
    poll_ready();
    int h = 1-b->primary.holder;
    memcpy(dl->author_pubkey,b->holders[h],32);
    memset(dl->checks,0,sizeof(dl->checks));
    b->candidates[h] = (struct md_candidate){0};
    struct packet msg = seed_invitation(dl);
    struct media_pkt_cancel* hint = (void*)msg.data;
    capture_blocks = 1;
    unsigned opens = cm_opens;
    uint64_t relay = msg.from;
    receive(f.client,&msg); // Ретранслятор не может получить привилегии автора.
    msg.from = fixture_address(dl->author_pubkey);
    hint->transfer_id[0] ^= 1;
    receive(f.client,&msg);
    hint->transfer_id[0] ^= 1;
    hint->lanes = 3;
    receive(f.client,&msg);
    hint->lanes = 1;
    dl->peer_limit = 1;
    REQUIRE(!packet_count);
    for (unsigned i = 0; i < f.client->md.search_width; i++) {
        dl->checks[i] = (struct md_pull){.started=get_time_tb(),.progress=get_time_tb()+20000,.holder=b->primary.holder};
    }
    receive(f.client,&msg);
    REQUIRE(!packet_count && b->primary.invited == 1);
    memset(dl->checks,0,sizeof(dl->checks));
    poll_ready();
    receive(f.client,&msg);
    REQUIRE(packet_count == 1 && dl->inflight == 1 && cm_opens == opens);
    struct packet check = take_packet();
    const struct media_pkt_block_req* ask = (void*)check.data;
    REQUIRE(check.to == fixture_address(dl->author_pubkey) && ask->check == MEDIA_CHECK_AUTHOR && ask->lanes == 1);
    REQUIRE(ask->from[0] == MEDIA_PIECE_BYTES && !ask->seed_move);
    struct packet answer = done_packet(f.client);
    answer.from = check.to;
    struct media_pkt_probe_reply* ready = (void*)answer.data;
    answer.len = sizeof(*ready);
    memcpy(ready->done.transfer_id,ask->transfer_id,16);
    ready->done.status = MEDIA_BLOCK_READY;
    ready->available = ready->complete = ready->offer = 1;
    ready->seed_move = 42;
    cm_hold = 1;
    receive(f.client,&answer);
    REQUIRE(cm_opens == opens+1 && b->primary.lanes == 255 && dl->extra->connecting);
    struct packet late = chunk_packet(f.client,MEDIA_STRIDE,MEDIA_PIECE_BYTES);
    receive(f.client,&late);
    REQUIRE(b->received.bytes[0] == 2*MEDIA_PIECE_BYTES);
    cm_emit(cm_last,CONN_EVENT_UP);
    cm_hold = 0;
    poll_ready();
    REQUIRE(b->primary.lanes == 255 && dl->extra->started && dl->extra->lanes == 1);
    struct packet next = lane_packet(f.client,dl->extra,2*MEDIA_STRIDE,4096);
    receive(f.client,&next);
    REQUIRE(b->primary.lanes == 254);
    int sent = 0, cancelled = 0;
    while (packet_count) {
        struct packet out = take_packet();
        if (out.data[0] == MEDIA_SUBCMD_BLOCK_REQ) {
            const struct media_pkt_block_req* req = (void*)out.data;
            if (req->check) continue;
            REQUIRE(out.to == check.to && req->seed_move == 42 && req->negotiate == MEDIA_GRANT_EXACT);
            REQUIRE(req->lanes == 1 && req->from[0] == 2*MEDIA_PIECE_BYTES);
            sent++;
        } else if (out.data[0] == MEDIA_SUBCMD_CANCEL) {
            REQUIRE(sent == 1 && out.to == relay && ((struct media_pkt_cancel*)out.data)->lanes == 1);
            cancelled++;
        }
    }
    REQUIRE(sent == 1 && cancelled == 1);
    finish(&f);
    puts("direct author invitation waits for CHECK, exceeds full supplier limit only after UP and preserves sibling lanes: PASS");
}

/* B сообщает A только о пересечении входа A → B и выдачи B → C.
 * Поддерживаем оба порядка появления связей. */
static void test_seed_child(int late_parent) {
    struct fixture f = ready(8*MEDIA_STRIDE);
    struct media_download* dl = download(f.client);
    struct media_download_block* b = dl->blocks;
    dl->peer_limit = 1;
    int h = b->primary.holder;
    memcpy(dl->author_pubkey,b->holders[late_parent ? 1-h : h],32);
    struct packet part = chunk_packet(f.client,0,MEDIA_BLOCK_DATA_MAX);
    receive(f.client,&part);
    poll_ready();
    struct packet req = request_packet(dl,media_fixture_id(0x300));
    struct media_pkt_block_req* ask = (void*)req.data;
    ask->lanes = 3;
    capture_blocks = 1;
    receive(f.client,&req);
    if (late_parent) {
        REQUIRE(!packet_count);
        memcpy(dl->author_pubkey,b->holders[h],32);
        b->primary.pos = 0;
        struct packet data = chunk_packet(f.client,MEDIA_STRIDE,MEDIA_PIECE_BYTES);
        receive(f.client,&data);
    }
    REQUIRE(packet_count == 1);
    struct packet p = take_packet();
    const struct media_pkt_seed_child* note = (const void*)p.data;
    REQUIRE(p.to == fixture_address(dl->author_pubkey) && p.len == sizeof(*note));
    REQUIRE(note->parent.subcmd == MEDIA_SUBCMD_SEED_CHILD && note->parent.lanes == 3 && !note->remove);
    REQUIRE(!memcmp(note->parent.transfer_id,b->primary.id,16) && !memcmp(note->id,ask->transfer_id,16));
    REQUIRE(fixture_address(note->peer) == req.from);
    struct packet cancel = cancellation(&req);
    for (unsigned i = 0; i < 2; i++) {
        ((struct media_pkt_cancel*)cancel.data)->lanes = 1u<<i;
        receive(f.client,&cancel);
        REQUIRE(packet_count == 1);
        p = take_packet();
        REQUIRE(note->parent.subcmd == MEDIA_SUBCMD_SEED_CHILD && note->parent.lanes == (1u<<i) && note->remove);
    }
    REQUIRE(!f.client->md.tx.used_slots);
    finish(&f);
    puts("seed registration and partial withdrawal follow the active transfer IDs: PASS");
}

static struct packet seed_registration(const struct packet* old, uint64_t child, uint32_t at) {
    struct packet p = cancellation(old);
    p.len = sizeof(struct media_pkt_seed_child);
    struct media_pkt_seed_child* r = (void*)p.data;
    r->parent.subcmd = MEDIA_SUBCMD_SEED_CHILD;
    r->parent.lanes = 1;
    media_test_public(child,r->peer);
    REQUIRE(!media_index_generate_uuid(r->id));
    r->acked[0] = at;
    return p;
}

/* Отмена первой выдачи до срабатывания таймера. После удаления старого
 * UUID автор уже не сможет найти прямых получателей этой ветви. */
static void test_seed_cancel_invite(void) {
    struct packet req[2];
    struct fixture f = shared_pair(req,3,1);
    REQUIRE(!sqlite3_exec(f.client->md.db,"UPDATE attachment_objects SET author=(SELECT holder FROM media_files LIMIT 1)",NULL,NULL,NULL));
    capture_blocks = 1;
    receive(f.client,req);
    poll_ready();
    REQUIRE(f.client->md.tx.used_slots == 1);
    packet_count = 0;
    req[1].from = media_fixture_id(0x301);
    struct media_pkt_block_req* ask = (void*)req[1].data;
    ask->check = MEDIA_CHECK_AUTHOR;
    ask->negotiate = MEDIA_GRANT_EXACT;
    struct packet child = seed_registration(req,req[1].from,MEDIA_PIECE_BYTES);
    struct packet spare = seed_registration(req,media_fixture_id(0x302),0);
    ((struct media_pkt_seed_child*)child.data)->parent.lanes = 3;
    receive(f.client,&spare);
    receive(f.client,&child);
    struct packet cancel = cancellation(req);
    struct media_pkt_cancel* msg = (void*)cancel.data;
    msg->lanes = 1;
    msg->transfer_id[0] ^= 1;
    receive(f.client,&cancel);
    REQUIRE(!packet_count);
    check_author_offer(f.client,req+1,0,0);
    msg->transfer_id[0] ^= 1;
    receive(f.client,&cancel);
    REQUIRE(packet_count == 1 && f.client->md.tx.used_slots == 1);
    struct packet invite = take_packet();
    const struct media_pkt_cancel* hint = (void*)invite.data;
    REQUIRE(invite.to == req[1].from && hint->subcmd == MEDIA_SUBCMD_SEED_HELP && hint->lanes == 1);
    REQUIRE(!memcmp(hint->transfer_id,((struct media_pkt_seed_child*)child.data)->id,16));
    receive(f.client,&cancel);
    REQUIRE(!packet_count);
    check_author_offer(f.client,req+1,0,1);
    msg->lanes = 0;
    receive(f.client,&cancel);
    REQUIRE(packet_count == 1 && !f.client->md.tx.used_slots);
    invite = take_packet();
    REQUIRE(invite.to == req[1].from && hint->subcmd == MEDIA_SUBCMD_SEED_HELP && hint->lanes == 2);
    receive(f.client,&cancel);
    REQUIRE(!packet_count);
    finish(&f);
    puts("author cancellation: invite furthest child for each abandoned stripe once, before deleting branch: PASS");
}

/* Старый получатель двух полос остановился после первого DATA. Приглашение и
 * CHECK не отбирают вход. Для смены нужен ACK за границей старой очереди. */
enum seed_outcome { SEED_COMMIT, SEED_RETRY, SEED_PROGRESS, SEED_CANCEL, SEED_TIMEOUT, SEED_LOST };

static void test_seed_move(enum seed_outcome outcome) {
    int commit = outcome == SEED_COMMIT || outcome == SEED_RETRY || outcome == SEED_PROGRESS;
    struct packet req[2];
    struct fixture f = shared_pair(req,3,1);
    REQUIRE(!sqlite3_exec(f.client->md.db,"UPDATE attachment_objects SET author=(SELECT holder FROM media_files LIMIT 1)",NULL,NULL,NULL));
    req[1].from = media_fixture_id(0x301);
    struct media_pkt_block_req* ask = (void*)req[1].data;
    ask->check = MEDIA_CHECK_AUTHOR;
    struct md_tx_control* tx = &f.client->md.tx;
    capture_blocks = 1;
    receive(f.client,req);
    poll_ready();
    struct ETCP_ROUTER_CONN* slow = etcp_router_conn_get(f.client,GROUP,req[0].from,ETCP_RT_ID_MEDIA_DELIVERY);
    REQUIRE(slow && slow->tx_seq == 1 && tx->used_slots == 1);
    struct CONN_MGR_HANDLE* original_cm = cm_last;
    packet_count = 0;
    probe_tick(tx);
    REQUIRE(!packet_count);
    check_author_offer(f.client,req+1,0,0);
    struct packet child = seed_registration(req,req[1].from,MEDIA_PIECE_BYTES);
    struct packet spare = seed_registration(req,media_fixture_id(0x302),0);
    struct packet withdrawn = seed_registration(req,media_fixture_id(0x303),2*MEDIA_PIECE_BYTES);
    if (commit) ((struct media_pkt_seed_child*)child.data)->parent.lanes = 3;
    receive(f.client,&spare);
    receive(f.client,&withdrawn);
    ((struct media_pkt_seed_child*)withdrawn.data)->remove = 1;
    receive(f.client,&withdrawn);
    struct packet stale_child = seed_registration(req,media_fixture_id(0x304),3*MEDIA_PIECE_BYTES);
    ((struct media_pkt_seed_child*)stale_child.data)->parent.transfer_id[0] ^= 1;
    receive(f.client,&stale_child);
    receive(f.client,&child);
    REQUIRE(!packet_count);
    for (unsigned i = 0; i < 5 && !packet_count; i++) probe_tick(tx);
    REQUIRE(packet_count == 1);
    struct packet invite = take_packet();
    const struct media_pkt_cancel* help = (void*)invite.data;
    REQUIRE(help->subcmd == MEDIA_SUBCMD_SEED_HELP && help->lanes == 1 && invite.to == req[1].from);
    REQUIRE(!memcmp(help->transfer_id,((const struct media_pkt_seed_child*)child.data)->id,16));
    unsigned opens = cm_opens;
    tx->limit = 1;
    check_author_offer(f.client,req+1,0,0);
    tx->limit = 2;
    receive(f.client,req+1);
    struct packet reply = take_packet();
    const struct media_pkt_probe_reply* ready = (void*)reply.data;
    REQUIRE(ready->available && ready->offer == 1 && ready->seed_move && tx->used_slots == 1 && cm_opens == opens);
    ask->check = 0;
    ask->negotiate = MEDIA_GRANT_EXACT;
    ask->seed_move = ready->seed_move;
    REQUIRE(!media_index_generate_uuid(ask->transfer_id));
    struct packet stale = req[1];
    ((struct media_pkt_block_req*)stale.data)->seed_move++;
    receive(f.client,&stale);
    stale.from = media_fixture_id(0x302);
    ((struct media_pkt_block_req*)stale.data)->seed_move--;
    receive(f.client,&stale);
    REQUIRE(tx->used_slots == 1 && cm_opens == opens);
    packet_count = 0;
    cm_hold = 1;
    receive(f.client,req+1);
    poll_ready();
    REQUIRE(tx->used_slots == 2 && cm_opens == opens+1);
    for (int k = 0; k < packet_count; k++) REQUIRE(packets[k].data[0] != MEDIA_SUBCMD_BLOCK_CHUNK);
    packet_count = 0;
    cm_emit(cm_last,CONN_EVENT_UP);
    cm_hold = 0;
    poll_ready();
    struct ETCP_ROUTER_CONN* next = etcp_router_conn_get(f.client,GROUP,req[1].from,ETCP_RT_ID_MEDIA_DELIVERY);
    REQUIRE(next && next->tx_seq == 2 && packet_count == 3);
    struct packet assignment = take_packet();
    const struct media_pkt_seed_link* link = (void*)assignment.data;
    REQUIRE(assignment.len == sizeof(*link) && assignment.to == req[1].from && link->request.subcmd == MEDIA_SUBCMD_SEED_PREPARE);
    REQUIRE(link->request.lanes == 1 && fixture_address(link->peer) == req[0].from && link->frontier == MEDIA_PIECE_BYTES);
    REQUIRE(!memcmp(link->previous,((struct media_pkt_block_req*)req[0].data)->transfer_id,16));
    REQUIRE(!memcmp(link->incoming,ask->transfer_id,16));
    expect_relay_data(0,MEDIA_PIECE_BYTES);
    expect_relay_data(MEDIA_STRIDE,MEDIA_PIECE_BYTES);
    // ACK догоняющего префикса и ACK первой новой части разделены 1,2 с.
    // С начала переноса прошло больше 2 с, но ни одного простоя на 2 с не было.
    if (outcome == SEED_PROGRESS) {
        uint64_t before_ack = get_time_us()+1100000;
        while (get_time_us() < before_ack) uasync_poll(ua,2);
    }
    next->tx_acked = 1;
    uint64_t deadline = get_time_us()+(outcome == SEED_PROGRESS ? 1200000 : 260000);
    while (get_time_us() < deadline) uasync_poll(ua,2);
    REQUIRE(!packet_count && tx->used_slots == 2);
    if (outcome == SEED_CANCEL || outcome == SEED_TIMEOUT) {
        if (outcome == SEED_CANCEL) {
            struct packet cancel = cancellation(req+1);
            receive(f.client,&cancel);
        } else {
            // До паузы старый путь уже молчал 2 с. Время проверки замены
            // не должно довести его до таймаута до первого нового ACK.
            deadline = get_time_us()+2400000;
            while (tx->used_slots == 2 && get_time_us() < deadline) uasync_poll(ua,2);
            deadline = get_time_us()+80000;
            while (get_time_us() < deadline) uasync_poll(ua,2);
            REQUIRE(packet_count == 1 && packets[0].to == req[1].from && packets[0].data[0] != MEDIA_SUBCMD_BLOCK_CHUNK);
            packet_count = 0;
        }
        REQUIRE(tx->used_slots == 1);
        slow->tx_acked = 1;
        deadline = get_time_us()+400000;
        while (!packet_count && get_time_us() < deadline) uasync_poll(ua,2);
        expect_relay_data(MEDIA_STRIDE,MEDIA_BLOCK_DATA_MAX);
    } else {
        if (outcome == SEED_LOST) {
            cm_emit(original_cm,CONN_EVENT_DOWN);
            REQUIRE(tx->used_slots == 1);
        }
        if (outcome == SEED_RETRY) fail_send = MEDIA_SUBCMD_SEED_COMMIT;
        next->tx_acked = 2;
        deadline = get_time_us()+400000;
        while (!packet_count && get_time_us() < deadline) uasync_poll(ua,2);
        fail_send = 0;
        REQUIRE(packet_count);
        if (commit) {
            struct packet release = take_packet();
            struct media_pkt_seed_link* r = (void*)release.data;
            REQUIRE(release.len == sizeof(*r) && release.to == req[0].from);
            REQUIRE(r->request.subcmd == (outcome == SEED_RETRY ? MEDIA_SUBCMD_SEED_READY : MEDIA_SUBCMD_SEED_COMMIT));
            REQUIRE(fixture_address(r->peer) == req[1].from && r->request.lanes == 1 && r->frontier == link->frontier);
            REQUIRE(!memcmp(r->request.transfer_id,link->request.transfer_id,16) && !memcmp(r->previous,link->previous,16));
            // Соседняя полоса уже простаивает. Новый цикл таймера не нужен.
            struct packet second = take_packet();
            const struct media_pkt_cancel* hint = (void*)second.data;
            REQUIRE(second.to == req[1].from && hint->subcmd == MEDIA_SUBCMD_SEED_HELP && hint->lanes == 2);
            REQUIRE(!memcmp(hint->transfer_id,help->transfer_id,16));
        }
        poll_ready();
        expect_relay_data(2*MEDIA_STRIDE,MEDIA_PIECE_BYTES);
        expect_relay_data(3*MEDIA_STRIDE,MEDIA_PIECE_BYTES);
        REQUIRE(packet_count == 1 && packets[0].data[0] == MEDIA_SUBCMD_BLOCK_DONE);
        packet_count = 0;
        if (commit) {
            slow->tx_acked = 1;
            deadline = get_time_us()+400000;
            while (!packet_count && get_time_us() < deadline) uasync_poll(ua,2);
            expect_relay_data(MEDIA_STRIDE+MEDIA_PIECE_BYTES,MEDIA_PIECE_BYTES);
        } else REQUIRE(!tx->used_slots);
    }
    finish(&f);
    puts(outcome == SEED_CANCEL ? "seed move cancellation resumes both lanes: PASS" :
         outcome == SEED_TIMEOUT ? "seed move timeout resumes both lanes: PASS" :
         outcome == SEED_PROGRESS ? "seed move survives a slow catch-up with current lane ACKs: PASS" :
         outcome == SEED_RETRY ? "seed commit send failure retries the same assignment by datagram: PASS" :
         outcome == SEED_LOST ? "seed move survives loss of previous receiver: PASS" :
         "seed move after new ACK, remaining lane continues: PASS");
}

/* Один UUID. После одиночной полосы 0 в окне есть место только для первой части пары 2+3. */
static void test_single_turn(uint32_t from) {
    struct packet req[2];
    struct fixture f = shared_pair(req,0x0d,0);
    ((struct media_pkt_block_req*)req[0].data)->from[2] = from;
    capture_blocks = 1;
    receive(f.client,&req[0]);
    poll_ready();
    struct ETCP_ROUTER_CONN* c = etcp_router_conn_get(f.client,GROUP,req[0].from,ETCP_RT_ID_MEDIA_DELIVERY);
    REQUIRE(c && !c->tx_acked && c->tx_seq == 2 && packet_count == 2);
    expect_relay_data(0,MEDIA_PIECE_BYTES);
    expect_relay_data(2*MEDIA_PIECE_BYTES+from,MEDIA_PIECE_BYTES-from);
    c->tx_acked++;
    uint64_t deadline = get_time_us()+300000;
    while (!packet_count && get_time_us() < deadline) uasync_poll(ua,2);
    expect_relay_data(3*MEDIA_PIECE_BYTES,MEDIA_PIECE_BYTES);
    REQUIRE(!packet_count);
    struct packet cancel = cancellation(req);
    receive(f.client,&cancel);
    REQUIRE(!f.client->md.tx.used_slots);
    finish(&f);
    puts("single request sends first part of a ready pair without waiting for space for both: PASS");
}

/* ACK за одну часть не должен навсегда отдавать очередь запросу без склейки. */
static void test_shared_turn(void) {
    struct packet req[2];
    struct fixture f = shared_pair(req,1,12);
    receive(f.client,&req[0]);
    poll_ready();
    struct ETCP_ROUTER_CONN* c = etcp_router_conn_get(f.client,GROUP,req[0].from,ETCP_RT_ID_MEDIA_DELIVERY);
    REQUIRE(c && c->tx_seq == 2 && !c->tx_acked);
    memcpy(((struct media_pkt_block_req*)req[1].data)->slot,last_grant.slot,16);
    receive(f.client,&req[1]);
    poll_ready();
    REQUIRE(c->tx_seq == 2 && f.client->md.tx.used_slots == 1);
    capture_blocks = 1;
    const unsigned offsets[] = {2*MEDIA_PIECE_BYTES, 2*MEDIA_STRIDE, 3*MEDIA_PIECE_BYTES};
    for (unsigned i = 0; i < 3; i++) {
        c->tx_acked++;
        uint64_t deadline = get_time_us()+300000;
        while (!packet_count && get_time_us() < deadline) uasync_poll(ua,2);
        poll_ready();
        REQUIRE(packet_count == 1 && c->tx_seq == c->tx_acked+2);
        const struct media_pkt_block_chunk* ch = (const void*)packets[0].data;
        const struct media_pkt_block_req* r = (const void*)req[i == 1 ? 0 : 1].data;
        REQUIRE(ch->subcmd == MEDIA_SUBCMD_BLOCK_CHUNK && ch->data_len == MEDIA_PIECE_BYTES);
        REQUIRE(!memcmp(ch->transfer_id,r->transfer_id,16));
        REQUIRE(ch->offset == offsets[i]);
        packet_count = 0;
    }
    struct packet cancel = cancellation(&req[0]);
    receive(f.client,&cancel);
    c->tx_acked = c->tx_seq;
    uint64_t deadline = get_time_us()+300000;
    while (!packet_count && get_time_us() < deadline) uasync_poll(ua,2);
    REQUIRE(packet_count == 1 && ((struct media_pkt_block_chunk*)packets[0].data)->data_len == MEDIA_BLOCK_DATA_MAX);
    cancel = cancellation(&req[1]);
    receive(f.client,&cancel);
    REQUIRE(!f.client->md.tx.used_slots);
    finish(&f);
    puts("shared slot alternates requests on single-piece ACK, merges again after cancel: PASS");
}

static void test_shared_credit(int author) {
    struct packet req[2];
    struct fixture f = shared_pair(req,0x55,0xaa);
    if (author)
        REQUIRE(!sqlite3_exec(f.client->md.db,"UPDATE attachment_objects SET author=(SELECT holder FROM media_files LIMIT 1)",NULL,NULL,NULL));
    unsigned before_cm = cm_opens;
    receive(f.client,&req[0]);
    memcpy(((struct media_pkt_block_req*)req[1].data)->slot,last_grant.slot,16);
    receive(f.client,&req[1]);
    REQUIRE(cm_opens == before_cm + 1);
    struct ETCP_ROUTER_CONN* c = etcp_router_conn_get(f.client,GROUP,req[0].from,ETCP_RT_ID_MEDIA_DELIVERY);
    REQUIRE(c);
    poll_ready();
    // Оба UUID делят стартовый запас. Маски 0x55 и 0xaa исключают склейку соседних частей.
    const unsigned initial = 2;
    REQUIRE(c->tx_seq == initial && f.client->md.tx.used_slots == 1);
    c->tx_acked = initial;
    // Автор может опередить очередной ACK на два DATA после первого подтверждения.
    unsigned credit = author ? 4 : 2;
    uint64_t deadline = get_time_us()+500000;
    while (c->tx_seq < initial+credit && get_time_us() < deadline) uasync_poll(ua,2);
    poll_ready();
    REQUIRE(c->tx_seq == initial+credit);
    // 40 КиБ за полсекунды при RTT 100 мс дают ещё четыре части поверх занятых 8 КиБ.
    uint64_t now = get_time_us();
    route_tx_meter_reset(&c->delivery,now-600000);
    REQUIRE(!route_tx_meter_ack(&c->delivery,now-100000,40960));
    c->rtt = 1000;
    deadline = now+300000;
    while (c->tx_seq < initial+6 && get_time_us() < deadline) uasync_poll(ua,2);
    poll_ready();
    REQUIRE(c->tx_seq == initial+6 && c->tx_acked == initial);
    // RTT очереди 2 с не должен увеличить прибавку сверх подтверждённых 40 КиБ.
    c->rtt = 20000;
    deadline = get_time_us()+200000;
    while (c->tx_seq < initial+12 && get_time_us() < deadline) uasync_poll(ua,2);
    poll_ready();
    REQUIRE(c->tx_seq == initial+12 && c->tx_acked == initial);
    // ACK старого канала не увеличивает стартовое окно нового.
    c->reset_id++;
    c->tx_seq = c->tx_acked = c->rtt = 0;
    route_tx_meter_reset(&c->delivery,get_time_us());
    deadline = get_time_us()+300000;
    while (c->tx_seq < initial && get_time_us() < deadline) uasync_poll(ua,2);
    poll_ready();
    REQUIRE(c->tx_seq == initial && !c->tx_acked);
    struct packet cancel = cancellation(&req[0]);
    receive(f.client,&cancel);
    cancel = cancellation(&req[1]);
    receive(f.client,&cancel);
    REQUIRE(!f.client->md.tx.used_slots);
    finish(&f);
    puts(author ? "author window after first ACK, shared limit per receiver: PASS" :
                  "shared DATA window for two UUIDs, ACK recovery and cancel: PASS");
}

static void test_tx_probe(int replace) {
    struct fixture f = ready(65536);
    struct media_download* dl = download(f.client);
    struct packet req[2] = {request_packet(dl, media_fixture_id(0x300)), request_packet(dl, media_fixture_id(0x301))};
    for (unsigned i = 0; i < 8; i++) {
        struct packet part = chunk_packet(f.client, i*8192, 8192);
        receive(f.client, &part);
    }
    struct packet done = done_packet(f.client);
    receive(f.client, &done); poll_ready();
    REQUIRE(done_count == 1 && !done_err);
    struct md_tx_control* tx = &f.client->md.tx;
    tx->period_ms = 250;
    sent_hook = probe_send;
    struct ETCP_ROUTER_CONN* c[2];
    for (unsigned i = 0; i < 2; i++) {
        receive(f.client, &req[i]);
        c[i] = etcp_router_conn_get(f.client, GROUP, req[i].from, ETCP_RT_ID_MEDIA_DELIVERY);
        REQUIRE(c[i]);
        c[i]->peer_reset_id = 1;
        queue_set_threshold(c[i]->send_q, 0, 0);
    }
    poll_ready();
    probe_tick(tx);
    for (unsigned i = 0; i < 2; i++) {
        probe_step(c[i]);
        probe_step(c[i]);
    }
    probe_tick(tx);
    REQUIRE(tx->used_slots == 2 && tx->probing);
    probe_step(c[0]);
    probe_step(c[1]);
    int live = c[0]->send_q->count ? 0 : 1;
    REQUIRE(!c[1-live]->send_q->count && c[live]->send_q->count == 1);
    for (int i = 1; i < (replace ? 4 : 2); i++) probe_step(c[live]);
    probe_tick(tx);
    poll_ready();
    REQUIRE(!tx->probing && tx->used_slots == (replace ? 1 : 2) && tx->limit == (replace ? 1 : MEDIA_INDEXED_TX_SLOTS));
    REQUIRE(c[1-live]->send_q->count == (replace ? 0 : 1));
    finish(&f);
    puts(replace ? "TX probe: only paused stream evicted: PASS" : "TX probe: no gain, same stream resumed: PASS");
}

/* Четыре слота автора несут по две полосы. После подтверждения записи всех
 * полос тот же рост задержки должен снова разрешать сокращение повторов. */
static void test_author_probe(unsigned mode) {
    struct fixture f = ready(8*MEDIA_STRIDE);
    struct media_download* dl = download(f.client);
    struct packet req[4];
    for (unsigned i = 0; i < 4; i++) {
        req[i] = request_packet(dl,media_fixture_id(0x300+i));
        ((struct media_pkt_block_req*)req[i].data)->lanes = 3u << (2*i);
    }
    for (unsigned pos = 0; pos < 8*MEDIA_STRIDE; pos += MEDIA_BLOCK_DATA_MAX) {
        struct packet data = chunk_packet(f.client,pos,MEDIA_BLOCK_DATA_MAX);
        receive(f.client,&data);
    }
    struct packet done = done_packet(f.client);
    receive(f.client,&done);
    poll_ready();
    REQUIRE(done_count == 1 && !done_err);
    REQUIRE(!sqlite3_exec(f.client->md.db,"UPDATE attachment_objects SET author=(SELECT holder FROM media_files LIMIT 1)",NULL,NULL,NULL));
    struct md_tx_control* tx = &f.client->md.tx;
    tx->period_ms = 250;
    tx->mode = mode;
    sent_hook = probe_send;
    for (int repeat = 0; repeat <= 1; repeat++) {
        struct ETCP_ROUTER_CONN* c[4];
        for (unsigned i = 0; i < 4; i++) {
            struct media_pkt_block_req* ask = (void*)req[i].data;
            REQUIRE(!media_index_generate_uuid(ask->transfer_id));
            receive(f.client,&req[i]);
            REQUIRE(tx->used_slots == i+1 && last_grant.lanes == ask->lanes);
            c[i] = etcp_router_conn_get(f.client,GROUP,req[i].from,ETCP_RT_ID_MEDIA_DELIVERY);
            REQUIRE(c[i]);
            c[i]->peer_reset_id = 1;
            queue_set_threshold(c[i]->send_q,0,0);
        }
        poll_ready();
        probe_tick(tx);
        for (unsigned i = 0; i < 4; i++) {
            probe_step(c[i]);
            probe_step(c[i]);
        }
        probe_tick(tx);
        if (repeat) {
            REQUIRE(mode == 2 ? tx->used_slots == 3 && tx->limit == 3 : tx->probing && tx->used_slots == 4);
            break;
        }
        // На старом коде три оставшиеся выдачи полностью компенсируют паузу
        // четвёртой. Локально выгодное сокращение оставляет две полосы без DATA.
        for (unsigned i = 0; i < 4; i++) {
            probe_step(c[i]);
            if (!c[i]->send_q->count) continue;
            probe_step(c[i]);
            probe_step(c[i]);
        }
        probe_tick(tx);
        REQUIRE(!tx->probing && tx->used_slots == 4 && tx->limit == MEDIA_INDEXED_TX_SLOTS);
        for (unsigned i = 0; i < 4; i++) {
            for (unsigned j = 0; j < 3; j++) probe_step(c[i]);
            REQUIRE(!c[i]->send_q->count);
            struct packet stored = cancellation(&req[i]);
            struct media_pkt_cancel* ack = (void*)stored.data;
            ack->subcmd = MEDIA_SUBCMD_LANE_STORED;
            ack->lanes = 3u << (2*i);
            receive(f.client,&stored);
        }
        REQUIRE(!tx->used_slots);
    }
    finish(&f);
    puts("author protects every first stripe under load and allows reducing confirmed repeats: PASS");
}

static void test_relay_limit_and_idle(void) {
    struct fixture f = ready(1); capture_blocks = 1;
    struct media_download* dl = download(f.client); struct media_block_source* source = dl->blocks[0].source;
    REQUIRE(f.client->md.tx.limit == MEDIA_INDEXED_TX_SLOTS);
    f.client->md.tx.limit = MD_MAX_RELAY_DOWNSTREAM;
    uint8_t slot[16];
    for (int i = 0; i < MD_MAX_RELAY_DOWNSTREAM; i++) {
        struct packet request = request_packet(dl, media_fixture_id(0x300 + i)); receive(f.client, &request);
        if (!i) memcpy(slot,last_grant.slot,16);
    }
    REQUIRE(source->refs == 1 + MD_MAX_RELAY_DOWNSTREAM && !f.client->md.active_streams);
    struct packet same = request_packet(dl, media_fixture_id(0x300));
    memcpy(((struct media_pkt_block_req*)same.data)->slot,slot,16);
    receive(f.client, &same);
    REQUIRE(source->refs == 2 + MD_MAX_RELAY_DOWNSTREAM && f.client->md.tx.used_slots == MD_MAX_RELAY_DOWNSTREAM);
    struct packet cancel = cancellation(&same);
    receive(f.client, &cancel);
    REQUIRE(source->refs == 1 + MD_MAX_RELAY_DOWNSTREAM && f.client->md.tx.used_slots == MD_MAX_RELAY_DOWNSTREAM);
    struct packet overflow = request_packet(dl, media_fixture_id(0x900)); receive(f.client, &overflow);
    REQUIRE(packet_count == 1 && packets[0].data[0] == MEDIA_SUBCMD_BLOCK_RELAY_FULL);
    const struct media_pkt_block_relay_full* full = (const struct media_pkt_block_relay_full*)packets[0].data;
    REQUIRE(full->num_relay_nodes == MD_MAX_RELAY_DOWNSTREAM && packets[0].len == sizeof(*full) + MD_MAX_RELAY_DOWNSTREAM * sizeof(*full->neighbors));
    REQUIRE(!memcmp(full->transfer_id, ((struct media_pkt_block_req*)overflow.data)->transfer_id, 16));
    packet_count = 0;
    struct media_pkt_block_req* req = (void*)overflow.data;
    req->lanes = req->check = 1;
    // В общий круг с пятью активными получателями входит одна полная копия.
    struct TOPO_GROUP* group = topo_groups_find(f.client->topo_groups,GROUP);
    struct TOPO_GROUP_NODE node = {.node_id=media_fixture_id(1004)};
    struct ETCP_CONN conn = {.instance=f.client,.links_up=1};
    struct topo_hop hop = {0};
    uint8_t key[32];
    uint32_t address;
    media_test_public(node.node_id,key);
    REQUIRE(!topo_address_short(key,&address));
    topo_address_attach(group,&node,key,address);
    REQUIRE(!topo_group_add_path(&node,&conn,&hop,1,0));
    struct packet status = {.from=node.node_id,.to=CLIENT,.group=GROUP,.len=sizeof(struct media_pkt_status)};
    struct media_pkt_status* msg = (void*)status.data;
    msg->subcmd = MEDIA_SUBCMD_STATUS;
    memcpy(msg->media_id,dl->media_id,16);
    msg->blocks = msg->ready[0] = 1;
    receive(f.client,&status);
    uint8_t seen[MD_MAX_RELAY_DOWNSTREAM+1][32], next[32];
    int complete = 0;
    for (int i = 0; i <= MD_MAX_RELAY_DOWNSTREAM; i++) {
        REQUIRE(!media_index_generate_uuid(req->transfer_id));
        receive(f.client,&overflow);
        REQUIRE(packet_count == 1 && f.client->md.tx.used_slots == MD_MAX_RELAY_DOWNSTREAM);
        struct packet answer = take_packet();
        struct media_pkt_probe_reply* probe = (void*)answer.data;
        REQUIRE(probe->done.status == MEDIA_BLOCK_READY && !probe->available && probe->count == 2);
        memcpy(seen[i],answer.data+sizeof(*probe),32);
        if (!memcmp(seen[i],key,32)) {
            REQUIRE(probe->neighbors[0].parts[0] == UINT16_MAX);
            complete++;
        }
        if (i) REQUIRE(!memcmp(next,seen[i],32));
        for (int j = 0; j < i; j++) REQUIRE(memcmp(seen[i],seen[j],32));
        memcpy(next,probe->neighbors[1].peer,32);
    }
    REQUIRE(complete == 1 && !memcmp(next,seen[0],32) && source->refs == 1+MD_MAX_RELAY_DOWNSTREAM);
    topo_address_detach(group,&node);
    topo_nodeq_clear_paths(&node);
    f.client->md.dl_stall_timeout_tb = 1000;
    uint64_t deadline = get_time_tb() + 5000;
    while (f.client->md.streams && get_time_tb() < deadline) uasync_poll(ua, 5);
    REQUIRE(!f.client->md.streams && source->refs == 1 && download(f.client) == dl && !done_count);
    finish(&f);
    puts("relay admission permits five readers, echoes redirect attempt and releases idle readers: PASS");
}

/* Сетевой обмен вручную, без автоматического согласия второй стороны. */
/* Вход к ретранслятору пока только запрошен. Повторный запрос соседа
 * не открывает CM. После GRANTED и двух UP нет DATA до записи на диск. */
static void test_plan_relay(void) {
    struct fixture f = ready(4*MEDIA_STRIDE);
    struct media_download* dl = download(f.client);
    struct media_delivery_ctx* md = &f.client->md;
    struct md_pull* in = &dl->blocks->primary;
    REQUIRE(!dl->plan_session && in->started && in->lanes == 255);
    dl->plan_session = 1;
    dl->plan_start = get_time_tb()+MD_TREE_LEASE;
    in->reserving = 1;
    cm_hold = capture_blocks = 1;
    unsigned opens = cm_opens;
    struct packet ask = request_packet(dl,media_fixture_id(0x302));
    struct media_pkt_block_req* req = (void*)ask.data;
    req->subcmd = MEDIA_SUBCMD_RESERVE;
    req->lanes = 3;
    req->negotiate = MEDIA_GRANT_PLAN;
    receive_wire(f.client,&ask,1);
    receive_wire(f.client,&ask,1);
    REQUIRE(!packet_count && !md->tx.used_slots && cm_opens == opens);
    struct packet release = cancellation(&ask);
    release.data[0] = MEDIA_SUBCMD_RELEASE;
    receive_wire(f.client,&release,1);
    receive_wire(f.client,&ask,1);
    REQUIRE(!media_index_generate_uuid(req->transfer_id));
    receive_wire(f.client,&ask,1);
    in->reserving = 0;
    md_plan_resume(md,GROUP,dl->media_id,0);
    REQUIRE(packet_count == 1 && md->reservations && md->tx.used_slots == 1 && cm_opens == opens+1);
    struct packet grant = take_packet();
    const struct media_pkt_block_req* got = (const void*)grant.data;
    REQUIRE(got->subcmd == MEDIA_SUBCMD_GRANTED && got->lanes == 3 && !memcmp(got->transfer_id,req->transfer_id,16));
    req->subcmd = MEDIA_SUBCMD_BLOCK_REQ;
    memcpy(req->slot,got->slot,16);
    receive_wire(f.client,&ask,0);
    REQUIRE(!md->streams && md->reservations && !packet_count);
    cm_emit(cm_last,CONN_EVENT_UP);
    REQUIRE(md->streams && !md->reservations);
    uint64_t until = get_time_tb()+5500;
    while (get_time_tb() < until) uasync_poll(ua,5);
    REQUIRE(!packet_count && md->streams);
    struct packet head = chunk_packet(f.client,0,4096);
    receive(f.client,&head);
    until = get_time_tb()+5000;
    while (!packet_count && get_time_tb() < until) uasync_poll(ua,2);
    int sent = 0;
    while (packet_count) {
        struct packet p = take_packet();
        if (p.data[0] == MEDIA_SUBCMD_BLOCK_CHUNK) {
            REQUIRE(((const struct media_pkt_block_chunk*)p.data)->data_len == MEDIA_PIECE_BYTES);
            sent++;
        }
    }
    REQUIRE(sent == 1);
    cm_hold = 0;
    finish(&f);
    puts("Planned relay: deferred reserve, cancel, replay, two UP and first written part after 550ms: PASS");
}

/* Два пакета в одном обороте uasync дополняют друг друга. Подтверждение
 * запрашивается немедленно, а истёкшее или чужое назначение ничего не меняет. */
static void test_plan_messages(void) {
    struct fixture f = ready(4*MEDIA_STRIDE);
    struct media_download* dl = download(f.client);
    struct media_download_block* b = dl->blocks;
    REQUIRE(!sqlite3_exec(f.client->topo_sqlite_db, "UPDATE peers_" GROUP_KEY
        " SET adm_tags='{\"supernode\":\"yes\"}' WHERE node_id=fixture_node(1007)", NULL, NULL, NULL));
    media_test_public(media_fixture_id(1007),dl->leader.peer);
    dl->plan_start = get_time_tb()+MD_TREE_LEASE;
    dl->plan_session = 47;
    b->primary.lanes = 3;
    struct media_pkt_plan plan = {.subcmd=MEDIA_SUBCMD_PLAN,.session=46,.serial=1,.count=1,.key={.size=b->expected_size}};
    size_t bytes = MEDIA_PLAN_HEADER+sizeof(*plan.edges);
    memcpy(plan.key.media,dl->media_id,16);
    memcpy(plan.key.block,b->block_id,16);
    b->plan_sent = get_time_tb();
    b->reported.serial = get_time_us();
    plan.report = b->reported.serial;
    plan.edges[0].lanes = 12;
    media_test_public(media_fixture_id(1003),plan.edges[0].peer);
    media_download_plan(f.client,GROUP,dl->leader.peer,&plan,bytes);
    REQUIRE(!b->offers.count);
    plan.session++;
    media_download_plan(f.client,GROUP,plan.edges[0].peer,&plan,bytes);
    REQUIRE(!b->offers.count);
    // Задержанный ответ не перезапускает срок и не затрагивает уже начатую передачу.
    uint8_t active[16];
    memcpy(active,b->primary.id,16);
    plan.report += 10000000;
    media_download_plan(f.client,GROUP,dl->leader.peer,&plan,bytes);
    REQUIRE(!b->offers.count && !dl->plan_last);
    plan.report = b->reported.serial-MD_TREE_LEASE*100;
    media_download_plan(f.client,GROUP,dl->leader.peer,&plan,bytes);
    REQUIRE(!b->offers.count && !dl->plan_local && !dl->plan_last);
    REQUIRE(!memcmp(active,b->primary.id,16) && dl->inflight == 1);
    plan.serial++;
    plan.report = b->reported.serial-250000;
    media_download_plan(f.client,GROUP,dl->leader.peer,&plan,bytes);
    REQUIRE(b->offers.count == 1 && dl->plan_last && b->plan_until[0] == plan.report/100+MD_TREE_LEASE);
    REQUIRE(!memcmp(active,b->primary.id,16));
    puts("Plan age: invalid and late echoes ignored, fresh advice retains original deadline: PASS");
    media_test_public(media_fixture_id(1004),plan.edges[0].peer);
    plan.edges[0].lanes = 48;
    // Устаревший совет заменить уже закрытую выдачу. Обе полосы
    // свободны и должны пройти обычный резерв без отмены текущего входа.
    plan.edges[0].repair = 48;
    media_download_plan(f.client,GROUP,dl->leader.peer,&plan,bytes);
    REQUIRE(b->offers.count == 1 && b->offers.edges[0].lanes == 12);
    plan.serial++;
    media_download_plan(f.client,GROUP,dl->leader.peer,&plan,bytes);
    REQUIRE(b->offers.count == 2);
    cm_raw_reservation = capture_blocks = 1;
    unsigned opens = cm_opens;
    REQUIRE(!md_dl_check_stall(dl,get_time_tb()));
    unsigned mask = 0;
    while (packet_count) {
        struct packet p = take_packet();
        if (p.data[0] != MEDIA_SUBCMD_RESERVE) continue;
        const struct media_pkt_block_req* req = (const void*)p.data;
        REQUIRE(req->negotiate == MEDIA_GRANT_PLAN && !(mask & req->lanes));
        mask |= req->lanes;
    }
    REQUIRE(mask == 60 && b->primary.lanes == 3 && dl->inflight == 3 && opens == cm_opens);
    // У того же поставщика запрошены дополнительные полосы до первого
    // DATA. Новый план не продлевает срок оставшейся части старого совета.
    plan.serial++;
    plan.edges[0].lanes = 192;
    plan.edges[0].repair = 0;
    media_download_plan(f.client,GROUP,dl->leader.peer,&plan,bytes);
    REQUIRE(!md_dl_check_stall(dl,get_time_tb()));
    REQUIRE(b->plan_wait == 192 && b->offers.count == 1 && dl->inflight == 3 && cm_opens == opens);
    uint64_t original = b->plan_until[0];
    plan.serial++;
    plan.edges[0].lanes = 64;
    media_download_plan(f.client,GROUP,dl->leader.peer,&plan,bytes);
    REQUIRE(b->offers.count == 2 && b->offers.edges[1].lanes == 128 && b->plan_until[1] == original);
    b->plan_until[1] = get_time_tb();
    REQUIRE(!md_dl_check_stall(dl,get_time_tb()));
    REQUIRE(b->plan_wait == 64 && b->offers.count == 1 && dl->inflight == 3 && cm_opens == opens);
    b->plan_until[0] = get_time_tb();
    REQUIRE(!md_dl_check_stall(dl,get_time_tb()));
    REQUIRE(!b->offers.count && !b->plan_wait && dl->inflight == 3 && cm_opens == opens);
    // Маркер автора работает только для свободных полос и только один раз в пакете.
    plan.serial++;
    plan.edges[0] = (struct media_plan_edge){.lanes=64,.repair=64};
    media_download_plan(f.client,GROUP,dl->leader.peer,&plan,bytes);
    REQUIRE(!b->offers.count);
    plan.edges[0].repair = 0;
    plan.count = 2;
    plan.edges[1].lanes = 128;
    media_download_plan(f.client,GROUP,dl->leader.peer,&plan,bytes+sizeof(*plan.edges));
    REQUIRE(!b->offers.count);
    plan.count = 1;
    media_download_plan(f.client,GROUP,dl->leader.peer,&plan,bytes);
    REQUIRE(b->offers.count == 1 && !memcmp(b->offers.edges[0].peer,dl->author_pubkey,32));
    REQUIRE(!memcmp(active,b->primary.id,16) && cm_opens == opens);
    cm_raw_reservation = 0;
    finish(&f);
    puts("Plan session, issuer, serial, combined datagrams, repair of released lanes via ordinary reserve: PASS");
}

static void test_plan_modes(void) {
    struct fixture f = ready(8*MEDIA_STRIDE);
    struct media_download* dl = download(f.client);
    struct media_download_block* b = dl->blocks;
    uint64_t now = get_time_tb();
    REQUIRE(!sqlite3_exec(f.client->topo_sqlite_db, "UPDATE peers_" GROUP_KEY
        " SET adm_tags='{\"supernode\":\"yes\"}' WHERE node_id=fixture_node(1007)", NULL, NULL, NULL));
    dl->network_start_tb = now-MD_TREE_STALE;
    dl->plan_start = now+10000;
    dl->plan_session = 1;
    media_test_public(media_fixture_id(1007),dl->leader.peer);
    b->plan_reply = b->plan_sent = dl->plan_last = now;
    b->primary.lanes = 3;
    // ready() уже отправил одну пробу до включения координатора.
    REQUIRE(dl->checks[0].started && !dl->checks[1].started);
    dl->checks[0].lanes = 3;
    media_test_public(media_fixture_id(1003),b->holders[b->num_holders++]);
    uint8_t active[16];
    memcpy(active,b->primary.id,16);
    REQUIRE(!md_dl_check_stall(dl,now));
    REQUIRE(dl->checks[0].started && !dl->checks[1].started && dl->inflight == 1);
    dl->plan_last = now-MD_TREE_STALE;
    REQUIRE(!md_dl_check_stall(dl,now));
    REQUIRE(dl->plan_local && dl->plan_session != 1 && b->reported.serial && b->reported.session == dl->plan_session);
    REQUIRE(!md_dl_check_stall(dl,get_time_tb()));
    REQUIRE(dl->checks[1].started && dl->inflight == 1);
    struct media_pkt_plan ack = {.subcmd=MEDIA_SUBCMD_PLAN,.key=b->reported.key,.session=1,.serial=1,.report=b->reported.serial};
    media_download_plan(f.client,GROUP,dl->leader.peer,&ack,MEDIA_PLAN_HEADER);
    REQUIRE(dl->plan_local && dl->checks[1].started);
    ack.session = dl->plan_session;
    media_download_plan(f.client,GROUP,dl->leader.peer,&ack,MEDIA_PLAN_HEADER);
    REQUIRE(!dl->plan_local && dl->plan_last && !dl->checks[0].started && !dl->checks[1].started);
    REQUIRE(!md_dl_check_stall(dl,get_time_tb()));
    REQUIRE(b->primary.started && !memcmp(active,b->primary.id,16) && dl->inflight == 1 && !dl->checks[0].started);
    finish(&f);
    puts("Plan timeout and recovery: only local mode probes, old reply ignored, same DATA UUID throughout: PASS");
}

static void test_plan_fallback(void) {
    struct fixture f = ready(4*MEDIA_STRIDE);
    struct media_download* dl = download(f.client);
    struct md_pull* w = &dl->blocks->primary;
    REQUIRE(!dl->plan_session && w->started && dl->inflight == 1);
    uint8_t id[16];
    memcpy(id,w->id,16);
    uint64_t now = get_time_tb();
    dl->plan_session = 42;
    media_test_public(media_fixture_id(0x302),dl->leader.peer);
    dl->plan_last = now-MD_TREE_STALE;
    dl->plan_start = now-1;
    REQUIRE(!md_dl_check_stall(dl,now));
    REQUIRE(!dl->plan_session && w->started && !memcmp(id,w->id,16) && dl->inflight == 1);
    struct packet head = chunk_packet(f.client,0,4096);
    receive(f.client,&head);
    REQUIRE(w->pos == 4096);
    finish(&f);
    puts("No coordinator and heartbeat loss: autonomous transfer retains UUID and accepts DATA: PASS");
}

static void test_reservations(void) {
    struct fixture f = ready(4*MEDIA_STRIDE);
    struct media_download* dl = download(f.client);
    struct media_delivery_ctx* md = &f.client->md;
    dl->peer_limit = 1;
    struct packet head = chunk_packet(f.client,0,8192);
    receive(f.client,&head);
    poll_ready();
    md->tx.limit = 1;
    cm_hold = capture_blocks = 1;
    unsigned opens = cm_opens;
    struct packet ask = request_packet(dl,media_fixture_id(0x302));
    struct media_pkt_block_req* req = (void*)ask.data;
    req->lanes = 3;
    receive_wire(f.client,&ask,1); // Тело через датаграмму запрещено.
    REQUIRE(!packet_count && !md->tx.used_slots && cm_opens == opens);
    receive_wire(f.client,&ask,0); // Обычный BLOCK_REQ без слота.
    REQUIRE(packet_count == 1 && !md->tx.used_slots && cm_opens == opens);
    packet_count = 0;
    req->subcmd = MEDIA_SUBCMD_RESERVE;
    fail_send = MEDIA_SUBCMD_GRANTED;
    receive_wire(f.client,&ask,1);
    REQUIRE(!md->reservations && !md->tx.used_slots && cm_opens == opens);
    fail_send = 0;
    REQUIRE(!media_index_generate_uuid(req->transfer_id));
    receive_wire(f.client,&ask,1);
    REQUIRE(md->reservations && md->tx.used_slots == 1 && !md->streams && cm_opens == opens+1);
    struct packet grant = take_packet();
    REQUIRE(grant.data[0] == MEDIA_SUBCMD_GRANTED && !packet_count);
    struct CONN_MGR_HANDLE* handle = cm_last;
    receive_wire(f.client,&ask,1); // Потеряли GRANTED, повтор без второго слота и подключения.
    REQUIRE(packet_count == 1 && !memcmp(take_packet().data,grant.data,grant.len) && cm_opens == opens+1);
    struct packet contender = request_packet(dl,media_fixture_id(0x303));
    struct media_pkt_block_req* other = (void*)contender.data;
    other->subcmd = MEDIA_SUBCMD_RESERVE;
    other->lanes = 3;
    receive_wire(f.client,&contender,1);
    REQUIRE(packet_count == 1 && take_packet().data[0] != MEDIA_SUBCMD_GRANTED && cm_opens == opens+1);
    struct packet confirm = ask;
    struct media_pkt_block_req* accepted = (void*)confirm.data;
    accepted->subcmd = MEDIA_SUBCMD_BLOCK_REQ;
    memcpy(accepted->slot,((struct media_pkt_block_req*)grant.data)->slot,16);
    cm_emit(handle,CONN_EVENT_UP);
    poll_ready();
    REQUIRE(!md->streams && !packet_count && md->reservations);
    struct packet release = cancellation(&ask);
    release.data[0] = MEDIA_SUBCMD_RELEASE;
    receive_wire(f.client,&release,1);
    REQUIRE(!md->reservations && !md->streams && !md->tx.used_slots);
    packet_count = 0; // При освобождении мог уйти SLOT_READY.
    receive_wire(f.client,&ask,1);
    REQUIRE(!packet_count && !md->tx.used_slots && cm_opens == opens+1);
    REQUIRE(!media_index_generate_uuid(req->transfer_id));
    receive_wire(f.client,&ask,1);
    grant = take_packet();
    REQUIRE(grant.data[0] == MEDIA_SUBCMD_GRANTED && md->reservations && cm_opens == opens+2);
    receive_wire(f.client,&confirm,0); // Позднее подтверждение старого слота.
    REQUIRE(packet_count == 1 && !md->streams && md->reservations);
    packet_count = 0;
    memcpy(accepted->transfer_id,req->transfer_id,16);
    REQUIRE(memcmp(accepted->slot,((struct media_pkt_block_req*)grant.data)->slot,16));
    memcpy(accepted->slot,((struct media_pkt_block_req*)grant.data)->slot,16);
    accepted->lanes = 1;
    receive_wire(f.client,&confirm,0);
    REQUIRE(!md->streams && md->reservations && !packet_count);
    release = cancellation(&ask);
    release.data[0] = MEDIA_SUBCMD_RELEASE;
    receive_wire(f.client,&release,1);
    REQUIRE(md->reservations); // После BLOCK_REQ нужна надёжная отмена.
    cm_emit(cm_last,CONN_EVENT_UP);
    REQUIRE(!md->reservations && md->streams && md->tx.used_slots == 1);
    struct packet cancel = cancellation(&ask);
    receive_wire(f.client,&cancel,0);
    REQUIRE(!md->tx.used_slots && !md->streams);
    packet_count = 0;
    REQUIRE(!media_index_generate_uuid(req->transfer_id));
    release = cancellation(&ask);
    release.data[0] = MEDIA_SUBCMD_RELEASE;
    receive_wire(f.client,&release,1);
    receive_wire(f.client,&ask,1);
    REQUIRE(!md->reservations && !packet_count && cm_opens == opens+2);
    cm_hold = 0;
    finish(&f);
    puts("RESERVE admission, lost grant, replay, stale token, cancelled attempts and both UP orders: PASS");
}

/* Единственный поставщик не отвечает даже на повтор. */
static void test_lost_reserve(void) {
    reset();
    struct fixture f = {.server=instance(SERVER),.client=instance(CLIENT),.metadata=result(1)};
    seed(f.server,&f.metadata,1,1,0);
    start(f.client,&f.metadata);
    struct packet response = answer(f.server);
    cm_raw_reservation = capture_blocks = 1;
    unsigned opens = cm_opens;
    receive_wire(f.client,&response,1);
    struct media_download* dl = download(f.client);
    REQUIRE(dl && dl->blocks->primary.reserving && dl->blocks->num_holders == 1 && cm_opens == opens);
    struct packet ask = take_packet();
    REQUIRE(ask.data[0] == MEDIA_SUBCMD_RESERVE);
    struct media_download_block* b = dl->blocks;
    b->primary.progress -= MEDIA_DL_STALL_TIMEOUT_TB;
    REQUIRE(!md_dl_check_stall(dl,get_time_tb()));
    REQUIRE(packet_count == 1 && !memcmp(take_packet().data,ask.data,ask.len));
    b->last_progress_tb -= 2*MEDIA_DL_STALL_TIMEOUT_TB;
    REQUIRE(!md_dl_check_stall(dl,get_time_tb()));
    const struct media_pkt_block_req* original = (const void*)ask.data;
    REQUIRE(b->attempts == 1 && cm_opens == opens);
    if (b->state == MD_BLK_CONN) REQUIRE(memcmp(original->transfer_id,b->transfer_id,16));
    struct packet grant = ask;
    grant.from = ask.to;
    grant.data[0] = MEDIA_SUBCMD_GRANTED;
    ((struct media_pkt_block_req*)grant.data)->slot[0] = 9;
    receive_wire(f.client,&grant,1);
    REQUIRE(cm_opens == opens && !request_count);
    cm_raw_reservation = 0;
    finish(&f);
    puts("single holder: both RESERVE packets lost, timeout, late GRANTED ignored without opening CM: PASS");

    reset();
    f = (struct fixture){.server=instance(SERVER),.client=instance(CLIENT),.metadata=result(1)};
    seed(f.server,&f.metadata,1,1,0);
    start(f.client,&f.metadata);
    response = answer(f.server);
    cm_hold = 1;
    receive(f.client,&response);
    dl = download(f.client);
    REQUIRE(dl && dl->blocks->primary.connecting && dl->blocks->num_holders == 1 && !request_count);
    b = dl->blocks;
    uint8_t prior[16];
    memcpy(prior,b->transfer_id,16);
    b->last_progress_tb -= MEDIA_RESERVE_TTL_TB;
    REQUIRE(!md_dl_check_stall(dl,get_time_tb()));
    REQUIRE(b->attempts == 1 && !request_count);
    if (b->state == MD_BLK_CONN) REQUIRE(memcmp(prior,b->transfer_id,16));
    cm_hold = 0;
    finish(&f);
    puts("single holder: no UP before reservation expiry, attempt released without DATA: PASS");
}

/* Потеря ответа и отмены не удерживает слот бесконечно. */
static void test_lost_release(void) {
    struct fixture f = ready(4);
    struct packet ask = request_packet(download(f.client),media_fixture_id(0x302));
    struct packet chunk = chunk_packet(f.client,0,4), done = done_packet(f.client);
    receive(f.client,&chunk);
    receive(f.client,&done);
    REQUIRE(done_count == 1 && !done_err);
    ask.data[0] = MEDIA_SUBCMD_RESERVE;
    capture_blocks = 1;
    receive_wire(f.client,&ask,1);
    struct packet grant = take_packet();
    REQUIRE(grant.data[0] == MEDIA_SUBCMD_GRANTED && f.client->md.reservations);
    uint64_t deadline = get_time_tb()+70000;
    while (f.client->md.reservations && get_time_tb() < deadline) uasync_poll(ua,10);
    REQUIRE(!f.client->md.reservations && !f.client->md.streams && !f.client->md.tx.used_slots && !packet_count);
    receive_wire(f.client,&ask,1);
    REQUIRE(!f.client->md.reservations && !packet_count);
    finish(&f);
    puts("lost GRANTED and RELEASE: expiry, reclaimed slot and ignored late retry: PASS");
}

/* При готовом router задерживаем CM на каждой стороне независимо. */
static void test_cm_barrier(void) {
    reset();
    struct fixture f = {.server=instance(SERVER),.client=instance(CLIENT),.metadata=result(1)};
    seed(f.server,&f.metadata,1,1,0);
    start(f.client,&f.metadata);
    struct packet response = answer(f.server);
    cm_hold = 1;
    receive(f.client,&response);
    struct media_download* dl = download(f.client);
    struct CONN_MGR_HANDLE* rx = cm_last;
    poll_ready();
    REQUIRE(dl && dl->blocks->state == MD_BLK_CONN && !request_count);
    cm_emit(rx,CONN_EVENT_UP);
    poll_ready();
    REQUIRE(dl->blocks->state == MD_BLK_REQ && request_count == 1);
    struct packet chunk = chunk_packet(f.client,0,1);
    cm_emit(rx,CONN_EVENT_DOWN);
    receive(f.client,&chunk);
    REQUIRE(!dl->blocks->bytes_received && !dl->blocks->source->available);
    finish(&f);
    cm_hold = 0;

    f = ready(4);
    struct packet req = request_packet(download(f.client),media_fixture_id(0x300));
    chunk = chunk_packet(f.client,0,4);
    struct packet done = done_packet(f.client);
    receive(f.client,&chunk); receive(f.client,&done);
    REQUIRE(done_count == 1 && !done_err);
    cm_hold = capture_blocks = cm_fail = 1;
    receive(f.client,&req);
    poll_ready();
    REQUIRE(!f.client->md.tx.used_slots && packet_count == 1 && packets[0].data[0] != MEDIA_SUBCMD_BLOCK_CHUNK);
    packet_count = cm_fail = 0;
    REQUIRE(!media_index_generate_uuid(((struct media_pkt_block_req*)req.data)->transfer_id));
    receive(f.client,&req);
    poll_ready();
    REQUIRE(f.client->md.tx.used_slots == 1 && !packet_count);
    cm_emit(cm_last,CONN_EVENT_UP);
    cm_emit(cm_last,CONN_EVENT_DOWN);
    poll_ready();
    REQUIRE(!f.client->md.tx.used_slots && !packet_count);
    REQUIRE(!media_index_generate_uuid(((struct media_pkt_block_req*)req.data)->transfer_id));
    receive(f.client,&req);
    REQUIRE(!packet_count);
    cm_emit(cm_last,CONN_EVENT_UP);
    poll_ready();
    REQUIRE(packet_count && packets[0].data[0] == MEDIA_SUBCMD_BLOCK_CHUNK);
    cm_hold = 0;
    finish(&f);
    puts("CM barrier on RX and TX, DOWN before queued DATA: PASS");
}

static void test_indexed_source(void) {
    for (int variant = 0; variant < 4; variant++) {
        struct fixture f = ready(4);
        struct media_download* dl = download(f.client);
        f.client->md.tx.limit = 3; // Проверяем перенаправление именно четвёртого получателя.
        struct packet requests[4];
        for (int i = 0; i < 4; i++) requests[i] = request_packet(dl, media_fixture_id(0x300 + i));
        struct packet chunk = chunk_packet(f.client, 0, 4), done = done_packet(f.client);
        receive(f.client, &chunk); receive(f.client, &done); REQUIRE(done_count == 1 && !done_err);
        capture_blocks = 1;
        receive(f.client, &requests[0]); REQUIRE(f.client->md.active_streams == 1);
        if (variant) {
            const enum io_fault operations[] = {IO_NONE, IO_READ, IO_SEEK, IO_CLOSE};
            fault = operations[variant]; poll_ready(); REQUIRE(fault_hits == 1 && !f.client->md.active_streams);
            REQUIRE(!f.client->md.streams && !f.client->md.file_loads->head && packet_count == 1);
            REQUIRE(packets[0].data[0] == MEDIA_SUBCMD_BLOCK_DONE
                && ((struct media_pkt_block_done*)packets[0].data)->status == MEDIA_BLOCK_UNAVAILABLE);
        } else {
            receive(f.client, &requests[0]); REQUIRE(f.client->md.active_streams == 1);
            receive(f.client, &requests[1]); receive(f.client, &requests[2]); receive(f.client, &requests[3]);
            REQUIRE(f.client->md.active_streams == 3 && packet_count == 1 && packets[0].data[0] == MEDIA_SUBCMD_BLOCK_RELAY_FULL);
            const struct media_pkt_block_relay_full* full = (const struct media_pkt_block_relay_full*)packets[0].data;
            REQUIRE(full->num_relay_nodes == 3 && !memcmp(full->transfer_id,
                ((struct media_pkt_block_req*)requests[3].data)->transfer_id, 16));
            struct packet busy = requests[3];
            struct media_pkt_block_req* busy_req = (void*)busy.data;
            busy_req->block_id[0]++; receive(f.client, &busy);
            busy_req->block_id[0]++; REQUIRE(!media_index_generate_uuid(busy_req->transfer_id)); receive(f.client, &busy);
            REQUIRE(packet_count == 3 && packets[1].data[0] == MEDIA_SUBCMD_BLOCK_OVERLOADED
                && packets[2].data[0] == MEDIA_SUBCMD_BLOCK_OVERLOADED && f.client->md.slot_waiter_count == 1);
            struct ETCP_ROUTER_CONN* waiting = etcp_router_conn_get(f.client, GROUP, busy.from, ETCP_RT_ID_MEDIA_DELIVERY);
            REQUIRE(waiting);
            queue_set_threshold(waiting->send_q, 0, 0);
            queue_set_waiter_defer(waiting->send_q, 0); // Освобождаем очередь до первого pump остальных выдач.
            struct ll_entry* occupied = queue_entry_new(0); REQUIRE(occupied && !queue_data_put(waiting->send_q, occupied));
            struct packet cancel = cancellation(&requests[2]); receive(f.client, &cancel);
            REQUIRE(packet_count == 4 && !f.client->md.slot_waiter_count);
            REQUIRE(queue_data_get(waiting->send_q) == occupied); queue_entry_free(occupied);
            REQUIRE(packet_count == 4 && packets[3].to == busy.from && packets[3].len == 1
                && packets[3].data[0] == MEDIA_SUBCMD_SLOT_READY && !f.client->md.slot_waiter_count);
            struct md_file_load* load = md_file_load_find(&f.client->md, f.metadata.media_id);
            REQUIRE(f.client->md.active_streams == 2 && load->active_downloads == 2
                && fixture_address(load->downloader_keys[0]) == media_fixture_id(0x300) && fixture_address(load->downloader_keys[1]) == media_fixture_id(0x301));
            cancel = cancellation(&requests[0]); receive(f.client, &cancel);
            REQUIRE(packet_count == 4 && load->active_downloads == 1 && fixture_address(load->downloader_keys[0]) == media_fixture_id(0x301));
            receive(f.client, &requests[3]); REQUIRE(f.client->md.active_streams == 2);
            media_delivery_cancel_channel(f.client, GROUP);
            REQUIRE(!f.client->md.streams && !f.client->md.active_streams && !f.client->md.file_loads->head);
            poll_ready(); REQUIRE(packet_count == 4); // Отменённые pump не отправили DATA/DONE.
            REQUIRE(!media_index_generate_uuid(((struct media_pkt_block_req*)requests[3].data)->transfer_id));
            media_block_req_set_offset((void*)requests[3].data, 2);
            receive(f.client, &requests[3]); poll_ready();
            REQUIRE(packet_count == 6 && packets[4].data[0] == MEDIA_SUBCMD_BLOCK_CHUNK && packets[5].data[0] == MEDIA_SUBCMD_BLOCK_DONE);
            const struct media_pkt_block_chunk* tail = (const void*)packets[4].data;
            REQUIRE(tail->offset == 2 && tail->data_len == 2 && packets[4].data[sizeof(*tail)] == 2 && packets[4].data[sizeof(*tail) + 1] == 3);
        }
        char path[512]; snprintf(path, sizeof(path), "%s/result.bin", directory);
        uint8_t hash[32]; REQUIRE(!ma_sha256_file(path, hash) && !memcmp(hash, f.metadata.content_hash, 32));
        finish(&f);
    }
    puts("indexed source: idempotency, source admission/redirect, exact cancellation counters and TX I/O failures: PASS");
}

static int count_membership_queries(unsigned type, void* arg, void* statement, void* sql) {
    (void)statement; (void)sql;
    if (type == SQLITE_TRACE_STMT) (*(unsigned*)arg)++;
    return 0;
}

static void test_membership_revocation(void) {
    struct fixture f = ready(4); capture_blocks = 1;
    struct media_download* dl = download(f.client);
    struct media_block_source* source = dl->blocks[0].source;
    struct packet a = request_packet(dl, media_fixture_id(0x300)), b = request_packet(dl, media_fixture_id(0x400));
    receive(f.client, &a); receive(f.client, &b); REQUIRE(source->refs == 3);
    uint64_t peer = media_fixture_id(0x300);
    media_test_group(f.client, 222, &peer, 1);
    struct ETCP_ROUTER_CONN* neighbour = etcp_router_conn_get(f.client, 222, peer, ETCP_RT_ID_MEDIA_DELIVERY);
    REQUIRE(neighbour && etcp_router_conn_get(f.client, GROUP, peer, ETCP_RT_ID_MEDIA_DELIVERY));
    /* В RAM-стенде проверка допуска читает SQLite. Изменение маршрута не должно запускать обход каналов. */
    struct TOPO_GROUP* group = topo_groups_find(f.client->topo_groups, GROUP);
    REQUIRE(group && !group->node_cbks && !member_sync_subscribe_group(f.client, group));
    struct topo_node_cbk_entry* cb = group->node_cbks;
    uint8_t ed[32]; media_test_public(peer, ed);
    unsigned queries = 0;
    REQUIRE(sqlite3_trace_v2(f.client->md.db, SQLITE_TRACE_STMT, count_membership_queries, &queries) == SQLITE_OK);
    cb->fn(group, ed, TOPO_NODE_EVENT_REMOVE, cb->arg);
    cb->fn(group, ed, TOPO_NODE_EVENT_UPDATE, cb->arg);
    REQUIRE(!queries && source->refs == 3 && !neighbour->closed);
    topo_group_remove_node_cbk(group, cb->fn, cb->arg);
    REQUIRE(sqlite3_exec(f.client->md.db, "UPDATE peers_" GROUP_KEY " SET admitted=0 WHERE node_id=fixture_node(768)", NULL, NULL, NULL) == SQLITE_OK);
    queries = 0;
    member_sync_notify_props(f.client, group->channel_id, ed);
    REQUIRE(queries && sqlite3_trace_v2(f.client->md.db, 0, NULL, NULL) == SQLITE_OK);
    REQUIRE(source->refs == 2 && !neighbour->closed && !etcp_router_conn_get(f.client, GROUP, peer, ETCP_RT_ID_MEDIA_DELIVERY));
    REQUIRE(topo_group_chat_allowed(f.client, 222, peer) && !topo_group_chat_allowed(f.client, GROUP, peer));
    // Каждый признак неактивного членства запрещает и исходящий запрос, и новый канал.
    const char* changes[] = {"admitted=1,source=1", "source=0,deleted=1", "deleted=0,admitted=0"};
    for (unsigned i = 0; i < sizeof(changes) / sizeof(changes[0]); i++) {
        char sql[192]; snprintf(sql, sizeof(sql), "UPDATE peers_" GROUP_KEY " SET %s WHERE node_id=fixture_node(768)", changes[i]);
        REQUIRE(sqlite3_exec(f.client->md.db, sql, NULL, NULL, NULL) == SQLITE_OK);
        REQUIRE(!topo_group_chat_allowed(f.client, GROUP, peer));
        REQUIRE(md_send_key(f.client, GROUP, media_test_public(peer, (uint8_t[32]){0}), a.data, a.len, 1) == -1 && !packet_count);
    }
    uint64_t holder = fixture_address(dl->blocks[0].holders[dl->blocks[0].holder_idx]);
    REQUIRE(etcp_router_conn_get(f.client, GROUP, holder, ETCP_RT_ID_MEDIA_DELIVERY));
    char sql[192]; snprintf(sql, sizeof(sql), "UPDATE peers_" GROUP_KEY " SET admitted=0 WHERE node_id=%lld", (long long)holder);
    REQUIRE(sqlite3_exec(f.client->md.db, sql, NULL, NULL, NULL) == SQLITE_OK);
    etcp_router_revalidate_group(f.client, GROUP); poll_ready();
    dl = download(f.client);
    REQUIRE(dl && !done_count && fixture_address(dl->blocks[0].holders[dl->blocks[0].holder_idx]) != holder && !neighbour->closed);
    while (packet_count) { struct packet p = take_packet(); REQUIRE(p.to != holder && p.to != peer); }
    // Стенд перехватывает send до router; моделируем созданный реальной отправкой канал нового держателя.
    REQUIRE(etcp_router_conn_get_key(f.client, GROUP, dl->blocks[0].holders[dl->blocks[0].holder_idx], ETCP_RT_ID_MEDIA_DELIVERY));
    REQUIRE(sqlite3_exec(f.client->md.db, "UPDATE peers_" GROUP_KEY " SET deleted=1 WHERE node_id=fixture_node(512)", NULL, NULL, NULL) == SQLITE_OK);
    REQUIRE(etcp_router_conn_get(f.client, GROUP, media_fixture_id(0x400), ETCP_RT_ID_MEDIA_DELIVERY) == NULL);
    etcp_router_revalidate_group(f.client, GROUP); poll_ready();
    REQUIRE(!download(f.client) && done_count == 1 && done_err == -3 && !f.client->md.streams && !neighbour->closed);
    finish(&f);
    puts("membership revoke: stop relay, reject inactive peers, fail over holder, stop self, preserve neighbour: PASS");
}

static void test_service_group_scope(void) {
    reset(); struct UTUN_INSTANCE* inst = instance(SERVER);
    uint64_t peer = CLIENT, group = 222; uint8_t key[40];
    memcpy(key, &group, sizeof(group)); media_test_public(peer, key + sizeof(group));
    media_test_group(inst, 222, &peer, 1);
    struct packet p = {.from = peer, .group = GROUP, .len = sizeof(struct media_pkt_serve_reg)};
    struct media_pkt_serve_reg* reg = (void*)p.data;
    reg->subcmd = MEDIA_SUBCMD_SERVE_REG; media_test_group_key(222, reg->group_ed);
    receive(inst, &p); REQUIRE(!inst->md.served_nodes);
    media_test_group_key(GROUP, reg->group_ed); receive(inst, &p);
    p.group = 222; media_test_group_key(222, reg->group_ed); receive(inst, &p);
    REQUIRE(inst->md.served_nodes->count == 2 && queue_find_data_by_index(inst->md.served_nodes, key));
    struct media_pkt_serve_leave* leave = (void*)p.data;
    p.group = GROUP; p.len = sizeof(*leave); leave->subcmd = MEDIA_SUBCMD_SERVE_LEAVE; media_test_group_key(222, leave->group_ed);
    receive(inst, &p); REQUIRE(inst->md.served_nodes->count == 2);
    media_test_group_key(GROUP, leave->group_ed); receive(inst, &p);
    REQUIRE(inst->md.served_nodes->count == 1 && queue_find_data_by_index(inst->md.served_nodes, key));
    REQUIRE(etcp_router_conn_get(inst, 222, peer, ETCP_RT_ID_MEDIA_DELIVERY));
    REQUIRE(sqlite3_exec(inst->md.db, "UPDATE peers_" GROUP2_KEY " SET admitted=0 WHERE node_id=fixture_node(512)", NULL, NULL, NULL) == SQLITE_OK);
    etcp_router_revalidate_group(inst, 222); REQUIRE(!inst->md.served_nodes->count);
    destroy(inst);
    puts("SERVE_REG/LEAVE: signed envelope group, independent registrations and revoke cleanup: PASS");
}

/* До первого DATA строится всё дерево. Повторный снимок не создаёт
 * второе назначение. Ни один путь не должен упираться в потомка. */
static void test_plan_reseed(void) {
    struct md_tree* t = u_calloc(1,sizeof(*t));
    REQUIRE(t);
    t->key.size = MEDIA_STRIDE*4;
    uint64_t now = 100000;
    // Потеряли GRANTED для 0,1. Остальные полосы уже у автора в работе.
    for (unsigned j = 0; j < 5; j++) {
        uint8_t key[32] = {j+1};
        struct media_plan_status s = {.session=1,.serial=1,.want=3,.rx_full=j==0};
        if (j == 4) s.root = s.reserved = 252;
        REQUIRE(md_tree_report(t,key,&s,now) == 1);
    }
    md_tree_build(t,now);
    for (unsigned j = 0; j < t->count; j++) REQUIRE(!t->peers[j].out.count);
    unsigned prev = 0;
    for (unsigned round = 0; round < 2; round++) {
        now += MD_TREE_LEASE;
        for (unsigned j = 0; j < t->count; j++) {
            struct media_plan_status s = t->peers[j].status;
            s.serial++;
            REQUIRE(md_tree_report(t,t->peers[j].key,&s,now) == 1);
        }
        md_tree_build(t,now);
        unsigned grants = 0;
        for (unsigned j = 0; j < t->count; j++) {
            const struct media_pkt_plan* plan = &t->peers[j].out;
            if (!plan->count) continue;
            REQUIRE(j && j != prev && plan->count == 1 && plan->edges[0].lanes == 3 && !plan->edges[0].repair);
            REQUIRE(!memcmp(plan->edges[0].peer,(uint8_t[32]){0},32));
            grants++;
            prev = j;
        }
        REQUIRE(grants == 1);
        md_tree_build(t,now+1);
        for (unsigned j = 0; j < t->count; j++) REQUIRE(!t->peers[j].out.count);
    }
    // Резерв исчез. Одна полоса успела дойти целиком, а вторая даже не стартовала.
    struct md_tree_peer* p = t->peers+prev;
    struct media_plan_status s = p->status;
    s.root |= 3;
    s.reserved |= 3;
    s.want = 0;
    s.serial++;
    REQUIRE(md_tree_report(t,p->key,&s,now+2) == 1);
    md_tree_build(t,now+2);
    for (unsigned j = 0; j < t->count; j++) REQUIRE(!t->peers[j].out.count);
    s.root &= ~3;
    s.reserved &= ~3;
    s.parts[0] = 4;
    s.want = 2;
    s.serial++;
    REQUIRE(md_tree_report(t,p->key,&s,now+3) == 1);
    md_tree_build(t,now+3);
    unsigned grants = 0;
    for (unsigned j = 0; j < t->count; j++) {
        const struct media_pkt_plan* plan = &t->peers[j].out;
        if (!plan->count) continue;
        REQUIRE(plan->count == 1 && plan->edges[0].lanes == 2);
        grants++;
    }
    REQUIRE(grants == 1);
    // При обрыве после DATA остаток запрашивает узел с самым длинным префиксом.
    // Остальные могут по-прежнему брать уже записанные части у него.
    now += MD_TREE_LEASE+4;
    for (unsigned j = 0; j < t->count; j++) {
        s = t->peers[j].status;
        s.serial++;
        s.parts[1] = j == 3 ? 3 : 1;
        s.free_slots = 2;
        REQUIRE(md_tree_report(t,t->peers[j].key,&s,now) == 1);
    }
    md_tree_build(t,now);
    REQUIRE(t->peers[3].out.count && t->peers[3].out.edges[0].lanes == 2);
    REQUIRE(!memcmp(t->peers[3].out.edges[0].peer,(uint8_t[32]){0},32));
    for (unsigned j = 0; j < t->count; j++)
        for (unsigned k = 0; j != 3 && k < t->peers[j].out.count; k++)
            REQUIRE(memcmp(t->peers[j].out.edges[k].peer,(uint8_t[32]){0},32));
    u_free(t);
    puts("Plan reseed: lost GRANTED, single rotating request, lost root and completed lane: PASS");
}

static void test_media_plan(void) {
    struct md_plan_watch watch = {0};
    struct media_plan_lag lag;
    REQUIRE(!md_plan_observe(&watch,2,2,1,10000,&lag));
    REQUIRE(!md_plan_observe(&watch,2,5,2,15000,&lag));
    REQUIRE(md_plan_observe(&watch,2,8,3,20000,&lag));
    REQUIRE(lag.mask == 4 && lag.growth == 4 && lag.span_ms == 1000 && !lag.idle_ms);
    REQUIRE(!md_plan_observe(&watch,2,8,8,25000,&lag));
    for (unsigned j = 0; j < 4; j++) REQUIRE(!md_plan_observe(&watch,2,9,8,30000+5000*j,&lag));
    REQUIRE(md_plan_observe(&watch,2,9,8,50000,&lag) && lag.idle_ms == 2000 && !lag.growth);
    REQUIRE(!md_plan_observe(&watch,2,9,9,55000,&lag));
    REQUIRE(!md_plan_observe(&watch,2,10,9,60000,&lag));
    REQUIRE(!md_plan_observe(&watch,2,10,9,90000,&lag));
    puts("Lag: continued growth, frozen single part, recovery and timer gap: PASS");

    struct md_tree* t = u_calloc(1,sizeof(*t));
    REQUIRE(t);
    uint64_t now = 100000;
    for (unsigned j = 0; j < 99; j++) {
        uint8_t key[32] = {j+1};
        unsigned mask = j < 4 ? 3u<<(2*j) : 0;
        struct media_plan_status s = {.session=1,.serial=1,.root=mask,.reserved=mask,.want=255^mask,.free_slots=5};
        REQUIRE(md_tree_report(t,key,&s,now) == 1);
        REQUIRE(!md_tree_report(t,key,&s,now+1));
    }
    md_tree_build(t,now);
    unsigned peak = 0, assigned = 0;
    for (unsigned j = 0; j < t->count; j++) {
        const struct md_tree_peer* p = t->peers+j;
        REQUIRE(p->pending <= p->status.free_slots);
        for (unsigned i = 0; i < MEDIA_LANES; i++) {
            REQUIRE(p->load[i] <= 2);
            if (p->assigned[i]) assigned++;
            unsigned hops = 0, at = j;
            while (!(t->peers[at].status.root & (1u<<i))) {
                unsigned next = t->peers[at].assigned[i];
                REQUIRE(next && next <= t->count && ++hops < t->count);
                at = next-1;
            }
            if (hops > peak) peak = hops;
        }
    }
    REQUIRE(assigned == 98*MEDIA_LANES && peak <= 9);
    unsigned issued = 0;
    for (unsigned j = 0; j < t->count; j++) issued += t->peers[j].out.count;
    REQUIRE(issued > 0 && issued < assigned/2);
    md_tree_build(t,now+10);
    for (unsigned j = 0; j < t->count; j++) REQUIRE(!t->peers[j].out.count);
    md_tree_build(t,now+MD_TREE_STALE);
    for (unsigned j = 0; j < t->count; j++) REQUIRE(!t->peers[j].out.count && !t->peers[j].clients);
    printf("Plan for 99 recipients before DATA, assigned=%u peak=%u, stale and duplicate reports: PASS\n",assigned,peak);

    // У 3 уже есть выдача от 2. Добавление второй полосы не требует нового слота.
    memset(t,0,sizeof(*t));
    for (unsigned j = 0; j < 3; j++) {
        uint8_t key[32] = {j+1};
        struct media_plan_status status = {.session=1,.serial=1,.root=3,.reserved=3,.free_slots=1};
        if (j == 2) {
            status.root = 0;
            status.reserved = 1;
            status.parent[0][0] = 2;
            status.want = 2;
        }
        REQUIRE(md_tree_report(t,key,&status,now) == 1);
    }
    md_tree_build(t,now);
    REQUIRE(t->peers[2].assigned[1] == 2 && t->peers[1].clients == 1 && !t->peers[1].pending);
    REQUIRE(t->peers[2].out.count == 1 && t->peers[2].out.edges[0].lanes == 2);
    REQUIRE(t->peers[2].out.report == t->peers[2].status.serial && t->peers[2].until[1] == now+MD_TREE_LEASE);
    puts("Equal-depth supplier reuses existing slot without extra reservation in plan: PASS");

    // Уведомление от 2 относится только к направлению 2 -> 3 и полосе 0.
    t->peers[1].status.lag = (struct media_plan_lag){.child={3},.mask=1,.ready=3,.acked=1,.idle_ms=2000};
    md_tree_build(t,now);
    REQUIRE(t->peers[2].slow == 1);
    t->peers[2].status.parts[0] = 2;
    md_tree_build(t,now);
    REQUIRE(!t->peers[2].slow);
    t->peers[2].status.parts[0] = 1;
    t->peers[2].status.parent[0][0] = 1;
    md_tree_build(t,now);
    REQUIRE(!t->peers[2].slow);
    t->peers[2].status.parent[0][0] = 2;
    md_tree_build(t,now+MD_TREE_LEASE);
    REQUIRE(!t->peers[2].slow && !t->peers[2].out.count && !t->peers[2].assigned[1]);
    REQUIRE(t->peers[2].actual[0] == 2);
    struct media_plan_status again = t->peers[2].status;
    again.serial++;
    REQUIRE(md_tree_report(t,t->peers[2].key,&again,now+MD_TREE_LEASE+1) == 1);
    md_tree_build(t,now+MD_TREE_LEASE+1);
    REQUIRE(t->peers[2].out.count && t->peers[2].out.report == again.serial);
    puts("Direction-specific signal expires on progress, changed parent or time: PASS");

    // У 3 больше данных, но его вход завис. Пока доступен 4, предлагаем
    // его для ремонта у 5. Если 4 занят, единственный путь через 3 сохраняется.
    for (unsigned busy = 0; busy <= 1; busy++) {
        memset(t,0,sizeof(*t));
        for (unsigned j = 0; j < 5; j++) {
            uint8_t key[32] = {j+1};
            struct media_plan_status status = {.session=1,.serial=1,.reserved=1,.root=1};
            if (j == 0) status.lag = (struct media_plan_lag){.child={3},.mask=1,.ready=20,.acked=10,.idle_ms=2300};
            if (j >= 2) {
                status.root = 0;
                status.parent[0][0] = j == 4 ? 2 : 1;
                status.parts[0] = j == 2 ? 10 : j == 3 ? 5 : 1;
                status.free_slots = j == 2 || (j == 3 && !busy);
            }
            if (j == 4) status.repair = 1;
            REQUIRE(md_tree_report(t,key,&status,now) == 1);
        }
        md_tree_build(t,now);
        REQUIRE(t->peers[4].assigned[0] == (busy ? 3 : 4));
        REQUIRE(t->peers[4].actual[0] == 2 && t->peers[2].actual[0] == 1);
    }
    puts("Lag affects the candidate order, preserves the only available path: PASS");

    // У 3 исчерпаны входы, обе полосы у 1. Для одного бита места нет,
    // для замены всей пары есть, при этом старый вход продолжает работать.
    memset(t,0,sizeof(*t));
    for (unsigned j = 0; j < 3; j++) {
        uint8_t key[32] = {j+1};
        struct media_plan_status status = {.session=1,.serial=1,.root=3,.reserved=3,.free_slots=2,.parts={5,5}};
        if (j == 2) {
            status.root = 0;
            status.parts[0] = status.parts[1] = 1;
            status.parent[0][0] = status.parent[1][0] = 1;
            status.rx_full = status.repair = 1;
        }
        REQUIRE(md_tree_report(t,key,&status,now) == 1);
    }
    md_tree_build(t,now);
    REQUIRE(!t->peers[2].out.count);
    t->peers[2].status.repair = 3;
    md_tree_build(t,now+1);
    REQUIRE(t->peers[2].out.count == 1 && t->peers[2].out.edges[0].repair == 3);
    REQUIRE(t->peers[2].actual[0] == 1 && t->peers[2].actual[1] == 1 && t->peers[2].assigned[0] == 2);
    puts("Full receiver accepts whole-pair replacement without dropping current supplier: PASS");

    // У 2 тормозит вход 1. У 3 больше всего частей, но он получает их от 2.
    // 4 занят, остаётся 5. Замена у 2 не меняет связь 2 -> 3.
    memset(t,0,sizeof(*t));
    for (unsigned j = 0; j < 5; j++) {
        uint8_t key[32] = {j+1};
        struct media_plan_status s = {.session=2,.serial=1,.reserved=3,.root=3,.free_slots=3};
        if (j == 1 || j == 2) { s.parent[0][0] = j; s.root = 2; }
        if (j == 1) s.repair = 1;
        if (j == 3) s.free_slots = 0;
        s.parts[0] = j == 2 ? 19 : j+1;
        REQUIRE(md_tree_report(t,key,&s,now) == 1);
    }
    md_tree_build(t,now);
    struct md_tree_peer* q = t->peers+1;
    REQUIRE(q->actual[0] == 1 && q->assigned[0] == 5 && q->out.count == 1);
    REQUIRE(q->out.edges[0].lanes == 1 && q->out.edges[0].repair == 1 && !q->assigned[1]);
    REQUIRE(t->peers[2].actual[0] == 2 && !t->peers[2].out.count);
    struct media_plan_status s = q->status;
    s.serial++;
    s.parent[0][0] = 5;
    s.repair = 0;
    REQUIRE(md_tree_report(t,q->key,&s,now+1) == 1);
    md_tree_build(t,now+2);
    REQUIRE(!q->assigned[0] && q->actual[0] == 5 && !q->out.count && t->peers[2].actual[0] == 2);
    u_free(t);
    puts("Single-edge repair excludes descendants and full suppliers, retains children: PASS");
}

int main(void) {
    debug_config_init(); debug_set_level(DEBUG_LEVEL_ERROR);
    if (getenv("UTUN_TEST_DEBUG")) debug_set_category_level(DEBUG_CATEGORY_MEDIA, DEBUG_LEVEL_DEBUG);
    /* Настоящий ключ с первым байтом 00: все успешные сценарии обязаны проверить его подпись. */
    uint8_t x[32], secret[32], public[32]; REQUIRE(!sc_identity_from_seed(author_key, x, secret, public) && !public[0]);
    ua = uasync_create(); REQUIRE(ua);
    test_plan_reseed();
    test_media_plan();
    snprintf(directory, sizeof(directory), "/tmp/utun-blocks-XXXXXX"); REQUIRE(!test_mkdtemp(directory));
    double k;
    REQUIRE(md_probe_decide(20000, 80000, 500000, 0, 100000, 500000, 80, &k) == MD_PROBE_DROP && k == 100);
    REQUIRE(md_probe_decide(20000, 80000, 500000, 0, 82000, 500000, 80, &k) == MD_PROBE_RESUME && k == 10);
    REQUIRE(md_probe_decide(20000, 80000, 500000, 4001, 100000, 500000, 80, &k) == MD_PROBE_INVALID);
    REQUIRE(md_probe_decide(20000, 80000, 500000, 2000, 48000, 250000, 80, &k) == MD_PROBE_DROP && k == 80);
    REQUIRE(md_probe_decide(8192, 80000, 500000, 0, 100000, 500000, 80, &k) == MD_PROBE_INVALID);
    puts("TX probe gain, no gain, residual, duration and sample floor: PASS");
    struct md_piece_map acked = {0};
    md_ack_range(&acked,7*4096,9*4096);
    REQUIRE(acked.bytes[7] == 4096 && !acked.bytes[0]);
    md_ack_range(&acked,0,4096);
    md_ack_range(&acked,7*4096,9*4096);
    md_ack_range(&acked,7*4096,9*4096);
    REQUIRE(acked.bytes[7] == 4096 && acked.bytes[0] == 8192);
    REQUIRE(!md_seed_ready(900,1000) && md_seed_ready(901,1000) && !md_seed_ready(0,0));
    test_plan_relay(); test_plan_messages(); test_plan_modes(); test_plan_fallback();
    test_reservations(); test_lost_reserve(); test_indexed_source(); test_membership_revocation(); test_service_group_scope();
    test_failed_handoff(); test_reuse_supplier();
    const uint32_t demand[8] = {8192,8192,8192,8192};
    REQUIRE(md_shed_mask(demand,15,16384) == 3);
    REQUIRE(md_shed_mask(demand,15,24576) == 7);
    REQUIRE(md_shed_mask(demand,15,32768) == 7 && !md_shed_mask(demand,1,1));
    REQUIRE(md_shed_mask((uint32_t[8]){4096,8192,4096},7,8192) == 2);
    test_supplier_priority(); test_probe_expiry(); test_request_queue(); test_first_data_guard(); test_lane_lag(); test_periodic_search();
    test_stalled_lane_search(0,0); test_stalled_lane_search(1,0); test_stalled_lane_search(0,1);
    test_comparison(); test_comparison_pause(); test_full_supplier_search(); test_supplier_replacement();
    test_busy_chain(); test_slot_notice(); test_slot_resume(); test_first_recipient(); test_cm_race(); test_late_cm_offer();
    test_parallel_search(); test_lane_switch(); test_last_lane();
    test_sparse_resume(); test_extra_busy(); test_bad_multi_source();
    test_buffer_boundary(); test_identity_and_bounds(); test_rejected_attempts(); test_resume_after_restart(); test_io_failures(); test_reentrant_cancel();
    test_cm_barrier(); test_shared_credit(0); test_shared_credit(1); test_single_turn(0); test_single_turn(1555); test_shared_turn();
    test_relay_pressure(0); test_relay_pressure(1); test_tx_probe(0); test_tx_probe(1);
    test_author_probe(0); test_author_probe(2);
    test_seed_child(0); test_seed_child(1); test_seed_invitation();
    test_priority_guide(0); test_priority_guide(1); test_priority_grant();
    test_seed_cancel_invite();
    test_seed_move(SEED_COMMIT); test_seed_move(SEED_RETRY); test_seed_move(SEED_PROGRESS);
    test_seed_move(SEED_CANCEL); test_seed_move(SEED_TIMEOUT); test_seed_move(SEED_LOST);
    test_grant_release(); test_author_seed(1808); test_author_seed(3); test_author_interrupted_lane();
    test_relay_progress(); test_distribution(); test_repair_burst(); test_fanout(); test_inbound_candidate(); test_stripe_catchup();
    test_stripe_relay(); test_piece_paths(); test_relay_send_ready(); test_growing_relay(); test_relay_cancel(); test_relay_generation(); test_destinations();
    test_registration_failure_and_keys(); test_relay_limit_and_idle();
    test_lost_release();
    REQUIRE(!test_remove_tree(directory)); uasync_destroy(ua, 0);
    puts("media block regressions: PASS"); return 0;
}
