/* Настоящие очереди/таймеры ETCP; управляемые часы, перехват только передачи и отказа аллокации. */
#include <stdlib.h>
#include <string.h>
#include <limits.h>
#include "etcp.h"
#include "etcp_api.h"
#include "etcp_bbr.h"
#include "etcp_adaptive.h"
#include "etcp_loadbalancer.h"
#include "etcp_rs.h"
#include "etcp_session.h"
#include "config_parser.h"
#include "utun_instance.h"
#include "test_clock.h"
#include "topo_node_rtt.h"
#include "../lib/mem.h"
#include "../lib/strbuf.h"

#define CHECK(x) do { if (!(x)) { DEBUG_ERROR(DEBUG_CATEGORY_GENERAL, "FAIL %s:%d: %s", __func__, __LINE__, #x); exit(1); } } while (0)
static struct UASYNC* ua;
static struct UTUN_INSTANCE inst;
static struct utun_config cfg;
static struct ETCP_CONN* conn;
static struct ETCP_LINK *a, *b;
static unsigned sends, fail_alloc, fail_send, fail_tx_timer, bbr_calls, saw_cwnd_limited, saw_app_limited;
static unsigned fail_shaper_timer;
static unsigned fail_rto_timer;
static unsigned close_rtt_callback;
static unsigned pacer_clock_active, capture_shaper, shaper_arm_count, pacer_ready_count, pacer_ready_action;
static uint64_t pacer_now_tb;
static uint64_t captured_shaper_deadline;
static timeout_callback_t captured_shaper_callback;
static void* captured_shaper_arg;
static unsigned fail_rx_data, fail_rx_fragment, fail_ack_entry;
static struct ETCP_LINK* last_sent_link;
static unsigned last_sent_request, last_sent_payload, last_sent_acks;
static unsigned mock_udp, last_line_bytes;
static struct bbr_rate_sample last_sample;
static uint32_t last_mss;
static unsigned fail_rx_message_at, fail_tx_inflight, fail_normalizer_timer, fail_normalizer_waiter, fail_session_timer_at;
static unsigned no_alloc, unexpected_alloc, fail_rng, session_sends, received, receive_action;
static uint8_t received_values[8];
static unsigned ack_clock_active, capture_ack_timer, fail_ack_timer;
static uint64_t ack_now_us;
static unsigned mock_send_delay_us;
static int advance_after_choice;
static timeout_callback_t captured_ack_callback;
static void* captured_ack_arg;
static timeout_callback_t captured_rto_callback;

/* На время синхронной проверки pacer фиксируем обе шкалы; до дедлайна остаётся неполный TB. */
uint64_t __real_get_time_tb(void);
uint64_t __wrap_get_time_tb(void) {
    if (ack_clock_active) return ack_now_us / 100;
    return pacer_clock_active ? pacer_now_tb : __real_get_time_tb();
}

uint64_t __real_get_time_us(void);
uint64_t __wrap_get_time_us(void) {
    if (advance_after_choice && a->timeline.chosen) {
        advance_after_choice = 0;
        ack_now_us++;
    }
    if (ack_clock_active) return ack_now_us;
    return pacer_clock_active ? pacer_now_tb * 100 + 37 : __real_get_time_us();
}

void __real_topo_node_ping_update_rtt(struct TOPO_GROUPS*, const uint8_t*, uint16_t);
void __wrap_topo_node_ping_update_rtt(struct TOPO_GROUPS* groups, const uint8_t x[32], uint16_t rtt) {
    if (close_rtt_callback) { close_rtt_callback = 0; etcp_connection_close(conn); return; }
    __real_topo_node_ping_update_rtt(groups,x,rtt);
}

void* __real_uasync_call_soon(struct UASYNC*, void*, timeout_callback_t);
void* __wrap_uasync_call_soon(struct UASYNC* loop, void* arg, timeout_callback_t callback) {
    if (fail_normalizer_timer && conn && arg == conn->normalizer) { fail_normalizer_timer--; return NULL; }
    if (fail_normalizer_waiter && conn && arg == &conn->normalizer->input_waiter_handle) {
        fail_normalizer_waiter--; return NULL;
    }
    if (fail_tx_timer && arg == conn) { fail_tx_timer--; return NULL; }
    return __real_uasync_call_soon(loop, arg, callback);
}

void* __real_uasync_set_timeout(struct UASYNC*, int, void*, timeout_callback_t, const char*);
void* __wrap_uasync_set_timeout(struct UASYNC* loop, int delay, void* arg, timeout_callback_t callback, const char* name) {
    if (fail_rto_timer && !strcmp(name,"etcp_attempt_rto")) { fail_rto_timer--; return NULL; }
    if (ack_clock_active && !strcmp(name, "etcp_attempt_rto")) captured_rto_callback = callback;
    if (capture_ack_timer && !strcmp(name, "etcp_ack_resp")) { captured_ack_callback = callback; captured_ack_arg = arg; }
    if (fail_ack_timer && !strcmp(name, "etcp_ack_resp")) { fail_ack_timer--; return NULL; }
    if (fail_session_timer_at && !strcmp(name, "etcp_session") && !--fail_session_timer_at) return NULL;
    if (fail_tx_timer && !strcmp(name, "etcp_tx")) { fail_tx_timer--; return NULL; }
    return __real_uasync_set_timeout(loop, delay, arg, callback, name);
}

void* __real_uasync_set_timeout_at_us(struct UASYNC*, uint64_t, void*, timeout_callback_t, const char*);
void* __wrap_uasync_set_timeout_at_us(struct UASYNC* loop, uint64_t due, void* arg, timeout_callback_t callback, const char* name) {
    if (capture_shaper && !strcmp(name, "etcp_shaper")) {
        shaper_arm_count++; captured_shaper_deadline = due;
        captured_shaper_callback = callback; captured_shaper_arg = arg;
    }
    if (fail_shaper_timer && !strcmp(name, "etcp_shaper")) { fail_shaper_timer--; return NULL; }
    return __real_uasync_set_timeout_at_us(loop, due, arg, callback, name);
}

int __wrap_etcp_encrypt_send(struct ETCP_DGRAM* pkt) {
    if (pkt->data_len == ETCP_SESSION_CONTROL_SIZE && pkt->data[0] >= ETCP_SESSION_HELLO &&
        pkt->data[0] <= ETCP_SESSION_CONFIRM) { session_sends++; return pkt->data_len; }
    CHECK(conn->tx_running && pkt->link && pkt->link->initialized && pkt->link->link_status);
    sends++;
    last_sent_link = pkt->link; last_sent_request = pkt->ack_request; last_sent_payload = pkt->payload_len;
    last_sent_acks = pkt->ack_count;
    if (mock_udp) {
        pkt->line_bytes = etcp_ethernet_line_bytes(IP_UDP_OVERHEAD_V4 + SC_ENCRYPT_OVERHEAD + pkt->data_len);
        last_line_bytes = pkt->line_bytes;
    }
    if (fail_send) { fail_send--; return -1; }
    if (mock_send_delay_us) ack_now_us += mock_send_delay_us;
    return pkt->data_len;
}

void* __real_memory_pool_alloc_impl(struct memory_pool* pool, const char* location);
void* __wrap_memory_pool_alloc_impl(struct memory_pool* pool, const char* location) {
    if (no_alloc) { unexpected_alloc++; return NULL; }
    if (fail_tx_inflight && conn && pool == conn->inflight_pool) { fail_tx_inflight--; return NULL; }
    if (pool == inst.data_pool && fail_rx_data) { fail_rx_data--; return NULL; }
    if (fail_rx_fragment && conn && pool == conn->io_pool) { fail_rx_fragment--; return NULL; }
    if (pool == inst.ack_pool && fail_ack_entry) { fail_ack_entry--; return NULL; }
    if (pool == inst.pkt_pool && fail_alloc) { fail_alloc--; return NULL; }
    return __real_memory_pool_alloc_impl(pool, location);
}

struct ll_entry* __real_ll_alloc_lldgram(uint16_t);
struct ll_entry* __wrap_ll_alloc_lldgram(uint16_t len) {
    if (fail_rx_message_at && !--fail_rx_message_at) return NULL;
    return __real_ll_alloc_lldgram(len);
}
void* __real_u_malloc_impl(uint32_t, const char*);
void* __wrap_u_malloc_impl(uint32_t size, const char* where) {
    if (no_alloc) { unexpected_alloc++; return NULL; }
    if (fail_normalizer_waiter && strstr(where, "ll_queue.c:")) { fail_normalizer_waiter--; return NULL; }
    return __real_u_malloc_impl(size, where);
}
void* __real_u_calloc_impl(uint32_t, uint32_t, const char*);
void* __wrap_u_calloc_impl(uint32_t count, uint32_t size, const char* where) {
    if (no_alloc) { unexpected_alloc++; return NULL; }
    return __real_u_calloc_impl(count, size, where);
}
void* __real_u_realloc_impl(void*, uint32_t, const char*);
void* __wrap_u_realloc_impl(void* ptr, uint32_t size, const char* where) {
    if (no_alloc) { unexpected_alloc++; return NULL; }
    return __real_u_realloc_impl(ptr, size, where);
}
int __real_random_bytes(uint8_t*, size_t);
int __wrap_random_bytes(uint8_t* data, size_t len) {
    if (fail_rng) { fail_rng--; return -1; }
    return __real_random_bytes(data, len);
}

void __real_bbr_main(struct bbr*, const struct bbr_rate_sample*, uint32_t*, uint32_t*, uint32_t, uint32_t, int);
void __wrap_bbr_main(struct bbr* model, const struct bbr_rate_sample* sample, uint32_t* cwnd,
                    uint32_t* pacing, uint32_t mss, uint32_t inflight, int limited) {
    bbr_calls++; saw_cwnd_limited |= !!limited; saw_app_limited |= !!sample->is_app_limited;
    last_sample = *sample;
    last_mss = mss;
    __real_bbr_main(model, sample, cwnd, pacing, mss, inflight, limited);
}

/* Счётчики сверяются с содержимым очередей, а не с ожидаемыми результатами самого алгоритма. */
static void check_accounting(void) {
    uint32_t attempts = 0;
    for (struct ETCP_LINK* l = conn->links; l; l = l->next) {
        uint32_t bytes = 0, packets = 0, retries = 0;
        for (struct ll_entry* e = l->attempts->head; e; e = e->next) { bytes += e->len; packets++; }
        for (struct ll_entry* e = conn->input_send_q->head; e; e = e->next)
            retries += ((struct INFLIGHT_PACKET*)e)->last_link == l;
        CHECK(l->queued_retries == retries);
        CHECK(!l->retry_due_us || (retries && (l->retrans_timer || conn->close_requested)));
        CHECK(l->inflight_bytes == bytes && l->inflight_packets == packets);
        attempts += packets;
    }
    CHECK(conn->active_attempts == attempts);
    struct ll_queue* logical_queues[] = {conn->input_send_q, conn->input_wait_ack};
    for (unsigned i = 0; i < 2; i++) for (struct ll_entry* e = logical_queues[i]->head; e; e = e->next) {
        struct INFLIGHT_PACKET* packet = (struct INFLIGHT_PACKET*)e;
        unsigned active = 0;
        for (struct ETCP_LINK* link = conn->links; link; link = link->next)
            for (struct ll_entry* entry = link->attempts->head; entry; entry = entry->next)
                active += ((struct ETCP_TX_ATTEMPT*)entry)->seq == packet->seq;
        CHECK(packet->active_attempts == active);
        CHECK(packet->state == (i ? INFLIGHT_STATE_WAIT_ACK : INFLIGHT_STATE_WAIT_SEND));
    }
    CHECK(conn->unacked_bytes == conn->input_send_q->total_bytes + conn->input_wait_ack->total_bytes);
}

static void setup(void) {
    memset(&inst, 0, sizeof(inst)); memset(&cfg, 0, sizeof(cfg));
    sends = fail_alloc = fail_send = fail_tx_timer = bbr_calls = saw_cwnd_limited = saw_app_limited = 0;
    fail_shaper_timer = 0;
    fail_rto_timer = 0;
    close_rtt_callback = 0;
    pacer_clock_active = capture_shaper = shaper_arm_count = pacer_ready_count = pacer_ready_action = 0;
    captured_shaper_deadline = 0; captured_shaper_callback = NULL; captured_shaper_arg = NULL;
    fail_rx_data = fail_rx_fragment = fail_ack_entry = 0;
    fail_rx_message_at = fail_tx_inflight = fail_normalizer_timer = fail_normalizer_waiter = fail_session_timer_at = 0;
    no_alloc = unexpected_alloc = fail_rng = session_sends = received = receive_action = 0;
    memset(received_values, 0, sizeof(received_values));
    ack_clock_active = capture_ack_timer = fail_ack_timer = 0;
    captured_ack_callback = NULL; captured_ack_arg = NULL;
    captured_rto_callback = NULL;
    last_sent_link = NULL; last_sent_request = last_sent_payload = last_sent_acks = 0;
    mock_udp = last_line_bytes = 0;
    ua = uasync_create(); CHECK(ua);
    inst.ua = ua; inst.node_id = 1; inst.config = &cfg; cfg.global.bbr_max_cwnd = INFLIGHT_LIM_DEFAULT;
    inst.connections = queue_new(ua, 16, offsetof(struct conn_queue_entry, x25519), SC_PUBKEY_SIZE, "windows");
    inst.pkt_pool = memory_pool_init(sizeof(struct ETCP_DGRAM) + PACKET_DATA_SIZE, "window_packets");
    inst.data_pool = memory_pool_init(PACKET_DATA_SIZE, "window_data");
    inst.ack_pool = memory_pool_init(sizeof(struct ACK_PACKET), "window_acks");
    CHECK(inst.connections && inst.pkt_pool && inst.data_pool && inst.ack_pool);
    conn = etcp_connection_create(&inst, "windows"); CHECK(conn);
    conn->crypto_ctx.peer_public_key[0] = 2; conn->peer_node_id = 2; conn->links_up = 1;
    etcp_conn_ready(conn);
    a = u_calloc(1, sizeof(*a)); b = u_calloc(1, sizeof(*b)); CHECK(a && b);
    a->next = b; conn->links = a;
    unsigned id = 0;
    for (struct ETCP_LINK* l = a; l; l = l->next) {
        l->etcp = conn; l->local_link_id = l->remote_link_id = ++id; l->initialized = l->link_status = 1;
        l->mtu = 1280; l->remote_addr.ss_family = AF_INET; l->inflight_lim_bytes = 65536;
        l->rtt_last = 1; CHECK(etcp_tx_link_init(l) == 0);
    }
    etcp_conn_on_inflight_lim_changed(conn);
}

static void teardown(void) {
    ack_clock_active = 0;
    check_accounting();
    topo_node_rtt_stop(&inst);
    etcp_connection_close(conn); conn = NULL;
    uasync_poll(ua, 0);
    queue_free(inst.connections);
    memory_pool_destroy(inst.pkt_pool); memory_pool_destroy(inst.data_pool); memory_pool_destroy(inst.ack_pool);
    uasync_poll(ua, 0);
    CHECK(ua->timer_alloc_count == ua->timer_free_count);
    uasync_destroy(ua, 0);
}

/* Вход отправителя уже после normalizer: фрагмент остаётся в реальной indexed send_q. */
static struct INFLIGHT_PACKET* enqueue(unsigned len) {
    struct INFLIGHT_PACKET* p = (struct INFLIGHT_PACKET*)queue_entry_new_from_pool(conn->inflight_pool); CHECK(p);
    p->seq = conn->next_tx_id++; p->state = INFLIGHT_STATE_WAIT_SEND;
    p->ll.len = len; p->ll.dgram = memory_pool_alloc(inst.data_pool); p->ll.dgram_pool = inst.data_pool;
    CHECK(p->ll.dgram); memset(p->ll.dgram, 0x5a, len);
    conn->unacked_bytes += len;
    CHECK(queue_data_put_with_index(conn->input_send_q, &p->ll) == 0);
    etcp_conn_wake_sender(conn);
    return p;
}

static struct ETCP_DGRAM* request(void) {
    struct ETCP_DGRAM* pkt = etcp_request_pkt(conn);
    if (pkt) etcp_tx_complete(pkt, 1); // ручной стенд принимает подготовленный пакет без сетевого send
    check_accounting();
    return pkt;
}

/* Wire/window-тесты моделируют уже ожидающий ACK, не меняя часы и не запуская sender через uasync. */
static void mature_acks(struct ETCP_LINK* link) {
    for (struct ll_entry* e = link->ack_q->head; e; e = e->next)
        ((struct ACK_PACKET*)e)->received_at_us = get_time_us() - ETCP_ACK_DELAY_US;
}

static void fill(struct ETCP_LINK* target, unsigned count, unsigned len) {
    int up_a = a->link_status, up_b = b->link_status;
    a->link_status = target == a; b->link_status = target == b;
    for (unsigned i = 0; i < count; i++) {
        enqueue(len);
        struct ETCP_DGRAM* pkt = request(); CHECK(pkt && pkt->link == target);
        memory_pool_free(inst.pkt_pool, pkt);
    }
    a->link_status = up_a; b->link_status = up_b;
}

static void ack(uint32_t seq) {
    struct INFLIGHT_PACKET* packet = (struct INFLIGHT_PACKET*)queue_find_data_by_index(conn->input_wait_ack, &seq);
    if (!packet) packet = (struct INFLIGHT_PACKET*)queue_find_data_by_index(conn->input_send_q, &seq);
    if (packet && packet->last_link) etcp_tx_ack(packet->last_link, seq, packet->last_attempt_id, 0, 0, 0);
    else etcp_ack_recv(conn, seq);
    check_accounting();
}
static struct ETCP_TX_ATTEMPT* last_attempt(struct INFLIGHT_PACKET* packet) {
    return (struct ETCP_TX_ATTEMPT*)queue_find_data_by_index(packet->last_link->attempts, &packet->last_attempt_id);
}
static void ack_all(void) {
    while (conn->input_wait_ack->head) ack(((struct INFLIGHT_PACKET*)conn->input_wait_ack->head)->seq);
}

/* Ждём наблюдаемое событие, а не точную границу миллисекундного таймера uasync. */
static void wait_sends(unsigned expected) {
    uint64_t end = get_time_tb() + 20000;
    while (sends < expected && get_time_tb() < end) test_clock_poll(ua, 1);
    DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "TX observed=%u expected=%u send_q=%d wait_ack=%d", sends, expected,
        conn->input_send_q->count, conn->input_wait_ack->count);
    CHECK(sends == expected); check_accounting();
}

/* В полном пути свободное окно другого линка не разрешает DATA через заполненный. */
static void selection(void) {
    setup(); fill(a, 8, 1024); fill(b, 16, 1024); a->inflight_lim_bytes = 8192;
    enqueue(512);
    struct ETCP_DGRAM* pkt = request(); CHECK(pkt && pkt->link == b);
    CHECK(a->inflight_bytes == 8192 && b->inflight_bytes == 16896);
    memory_pool_free(inst.pkt_pool, pkt);
    teardown();
}

static void boundaries_ack_burst(void) {
    setup(); b->link_status = 0; a->inflight_lim_bytes = 8192;
    fill(a, 7, 1024); enqueue(1024);
    struct ETCP_DGRAM* pkt = request(); CHECK(pkt && a->inflight_bytes == 8192);
    memory_pool_free(inst.pkt_pool, pkt);
    struct INFLIGHT_PACKET* waiting = enqueue(1); CHECK(!request() && a->cwnd_limited);
    struct ACK_PACKET* confirmation = (struct ACK_PACKET*)queue_entry_new_from_pool(inst.ack_pool); CHECK(confirmation);
    confirmation->seq = 777;
    confirmation->attempt_id = etcp_tx_attempt_id(777, 1);
    CHECK(queue_data_put_with_index(a->ack_q, &confirmation->ll) == 0);
    pkt = request(); CHECK(pkt && pkt->data[0] == ETCP_SECTION_ACK && pkt->data[1] == 1);
    CHECK(waiting == (struct INFLIGHT_PACKET*)conn->input_send_q->head && a->inflight_bytes == 8192);
    memory_pool_free(inst.pkt_pool, pkt);
    a->burst_active = 1; a->burst_count = 2;
    for (int i = 0; i < 2; i++) {
        pkt = request(); CHECK(pkt && pkt->data[ETCP_ACK_BASE_SIZE] == ETCP_SECTION_MEAS_TS &&
            (pkt->data[ETCP_ACK_BASE_SIZE + 3] & MEAS_FLAG_IS_FILLER));
        CHECK(a->inflight_bytes == 8192 && conn->input_send_q->head == &waiting->ll);
        memory_pool_free(inst.pkt_pool, pkt);
    }
    CHECK(!a->burst_active);
    teardown();
}

/* RTO освобождает окно; поздний ACK удаляет ожидающий retry, затем остальные повторы переходят A -> B. */
static void late_ack_and_migration(void) {
    setup(); fill(a, 8, 1024); enqueue(600);
    a->link_status = b->link_status = 0;
    test_clock_run_for(ua, 120);
    check_accounting(); CHECK(!conn->input_wait_ack->count && !a->inflight_bytes);
    ack(1); ack(1); CHECK(!a->inflight_bytes);
    b->link_status = 1; etcp_link_update_inflight_lim(b, 8192);
    wait_sends(8);
    CHECK(!conn->input_send_q->count && b->inflight_bytes == 7768 && sends == 8);
    for (struct ll_entry* e = conn->input_wait_ack->head; e; e = e->next)
        CHECK(((struct INFLIGHT_PACKET*)e)->last_link == b);
    ack_all(); teardown();
}

static void lost_ack_and_shrink(void) {
    setup(); b->link_status = 0; a->inflight_lim_bytes = 16384; fill(a, 16, 1024);
    etcp_link_update_inflight_lim(a, 8192);
    enqueue(1024); CHECK(!request() && a->inflight_bytes == 16384);
    wait_sends(8);
    check_accounting(); CHECK(sends == 8 && a->inflight_bytes == 8192 && conn->input_send_q->count == 9);
    ack_all(); wait_sends(16);
    CHECK(sends == 16 && a->inflight_bytes == 8192 && conn->input_send_q->count == 1);
    ack_all(); wait_sends(17); ack_all();
    CHECK(!conn->unacked_bytes && !conn->input_send_q->count);
    teardown();
}

static void grow_and_session(void) {
    setup(); b->link_status = 0; a->inflight_lim_bytes = 8192; fill(a, 8, 1024); enqueue(100);
    CHECK(!request());
    uint64_t allocated = ua->timer_alloc_count;
    test_clock_run_for(ua, 20); CHECK(!sends && ua->timer_alloc_count - allocated < 4);
    etcp_link_update_inflight_lim(a, 16384); wait_sends(1);
    CHECK(sends == 1 && a->inflight_bytes == 8292); ack_all();
    conn->initialized = 0; conn->session_required = conn->reinit_pending = 1;
    enqueue(100); CHECK(!request()); test_clock_run_for(ua, 10); CHECK(sends == 1);
    conn->session_required = 0; etcp_conn_ready(conn); wait_sends(2);
    CHECK(sends == 2 && conn->input_wait_ack->count == 1);
    ack_all(); teardown();
}

static void allocation_and_send_failure(void) {
    setup(); b->link_status = 0; enqueue(100); fail_alloc = 1;
    test_clock_run_for(ua, 20);
    CHECK(!sends && conn->input_send_q->count == 1 && !a->inflight_bytes && conn->tx_token && conn->tx_delayed);
    fail_send = 1; wait_sends(1);
    CHECK(sends == 1 && conn->input_send_q->count == 1 && !a->inflight_bytes);
    wait_sends(2);
    ack_all(); teardown();
}

static void removed_link_and_bbr(void) {
    setup(); fill(a, 1, 1024);
    etcp_link_close(a); a = NULL;
    ack(1); CHECK(!conn->unacked_bytes);
    b->bbr = u_calloc(1, sizeof(*b->bbr)); CHECK(b->bbr); bbr_init(b->bbr);
    b->inflight_lim_bytes = 8192;
    for (int i = 0; i < 7; i++) enqueue(1024);
    for (int i = 0; i < 7; i++) {
        struct ETCP_DGRAM* pkt = request(); CHECK(pkt); memory_pool_free(inst.pkt_pool, pkt);
    }
    enqueue(1025); CHECK(!request() && b->cwnd_limited && b->inflight_bytes < b->inflight_lim_bytes);
    // Первый ACK относится к отправке при наличии ожидающих данных: она не app_limited.
    struct INFLIGHT_PACKET* first = (struct INFLIGHT_PACKET*)conn->input_wait_ack->head;
    CHECK(!last_attempt(first)->is_app_limited);
    ack(first->seq); CHECK(bbr_calls == 1 && saw_cwnd_limited && !saw_app_limited);
    teardown();
}

static void shaper_ready(void* arg) {
    struct ETCP_LINK* link = arg;
    link->shaper_timer = NULL;
    loadbalancer_link_ready(link);
}

/* Реальный RTO: границы, округление, начальный jitter и выбор DATA/KA RTT; без подмены обработчика таймера. */
static void retransmission_timeout(void) {
    const struct { uint32_t rtt_us, jitter_us; uint16_t ka_rtt_tb; uint32_t expected_us; } cases[] = {
        {0, 0, 0, 1000000}, {0, UINT32_MAX, 0, 1000000}, {2000, 1000, 0, 10000},
        {20000, 0, 0, 27000}, {20000, 7500, 0, 38250}, {200000, 10000, 0, 258000},
        {600000, 100000, 0, 873000}, {1000000, 0, 0, 1203000}, {UINT32_MAX, UINT32_MAX, 0, UINT32_MAX},
        {2000000, 0, 0, 2403000}, {2000000, 200000, 0, 2703000},
        {5833, 0, 0, 10000}, {5834, 0, 0, 10001}, {20001, 1, 0, 27003},
        {20000, 10000, 0, 42000}, {200000, 100000, 0, 393000},
        {0, 0, 200, 27000}, {20000, 0, 6000, 723000}, {0, 0, UINT16_MAX, 7867200},
        {20000, 0, 1000, 123000}, {20000, 7500, 1000, 134250},
        {200000, 0, 200, 243000}, {20000, 0, 1, 27000}, {20000, 0, UINT16_MAX, 7867200},
        {830832, 0, 0, 999999}, {830833, 0, 0, 1000000}, {830834, 0, 0, 1000001}
    };
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        setup(); b->link_status = 0;
        conn->max_link_rtt_tb = UINT16_MAX; conn->jitter = UINT16_MAX; // Общие/чужие метрики не участвуют в RTO этого пути.
        a->rtt_last = cases[i].ka_rtt_tb; a->data_rtt_us = cases[i].rtt_us; a->data_jitter_us = cases[i].jitter_us;
        CHECK(etcp_tx_rto_us(a) == cases[i].expected_us);
        if (cases[i].expected_us == UINT32_MAX) { teardown(); continue; } // Проверка насыщения, без ожидания часа.
        fill(a, 1, 100);
        struct INFLIGHT_PACKET* packet = (struct INFLIGHT_PACKET*)conn->input_wait_ack->head;
        uint64_t sent = last_attempt(packet)->sent_at_us, deadline = sent + cases[i].expected_us + 100000;
        unsigned expected_tb = (cases[i].expected_us + 99) / 100;
        // Блокируем только новую передачу: статус UP и настоящий retrans-таймер сохраняются.
        a->shaper_timer = uasync_set_timeout(ua, expected_tb + 10000, a, shaper_ready, "test_rto_shaper");
        CHECK(a->shaper_timer);
        while (packet->state == INFLIGHT_STATE_WAIT_ACK && get_time_us() < deadline) test_clock_poll(ua, 10);
        uint64_t elapsed = get_time_us() - sent;
        DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "RTO: DATA_RTT_us=%u jitter_us=%u KA_RTT_tb=%u expected_us=%u observed_us=%llu state=%u",
            cases[i].rtt_us, cases[i].jitter_us, cases[i].ka_rtt_tb, cases[i].expected_us, (unsigned long long)elapsed, packet->state);
        CHECK(packet->state == INFLIGHT_STATE_WAIT_SEND && elapsed >= cases[i].expected_us && elapsed <= cases[i].expected_us + 100000);
        CHECK(!sends && !a->inflight_bytes && conn->input_send_q->count == 1 && conn->unacked_bytes == 100);
        check_accounting(); ack(packet->seq); teardown();
    }
}

static void pacing_reset_close(void) {
    setup(); b->link_status = 0;
    a->shaper_timer = uasync_set_timeout(ua, 20, a, shaper_ready, "test_shaper"); CHECK(a->shaper_timer);
    enqueue(100); CHECK(!request());
    wait_sends(1); ack_all();
    enqueue(100); CHECK(conn->tx_token);
    etcp_conn_reinit_id(conn, "queued sender reset", conn->reset_id);
    CHECK(!conn->tx_token && !conn->unacked_bytes && conn->reinit_pending);
    etcp_conn_ready(conn);
    enqueue(100); CHECK(conn->tx_token);
    CHECK(etcp_conn_ref_take(conn) == 0);
    etcp_connection_close(conn); CHECK(conn->state == 2 && !conn->tx_token);
    etcp_conn_ref_free(conn);
    teardown();
}

/* Смена ставки пересчитывает долг, а не оставляет таймер от прежней скорости. */
static void pacing_rate_changes(void) {
    setup(); b->link_status = 0; a->data_rtt_us = 1000000;
    etcp_loadbalancer_set_pacing_rate(a, 100);
    enqueue(1000); wait_sends(1); enqueue(500);
    uint64_t debt = a->shaper_load_time_tb - get_time_tb();
    DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Pacing below 1Kbit/s: rate=%u debt_tb=%llu", a->bbr_pacing_rate, (unsigned long long)debt);
    CHECK(a->shaper_timer && a->bbr_pacing_rate == 100 && debt >= 99000 && debt <= 103000);
    etcp_loadbalancer_set_pacing_rate(a, 1000000);
    CHECK(a->shaper_load_time_tb <= get_time_tb() + 20);
    wait_sends(2); ack_all(); teardown();

    setup(); b->link_status = 0; a->data_rtt_us = 1000000;
    etcp_loadbalancer_set_pacing_rate(a, 500000); // 1000 DATA-байтов оставляют долг даже после кредита 1мс.
    enqueue(1000); wait_sends(1); enqueue(500);
    etcp_loadbalancer_set_pacing_rate(a, 100);
    CHECK(a->shaper_timer && a->shaper_load_time_tb > get_time_tb() + 1000);
    test_clock_run_for(ua, 200); CHECK(sends == 1 && conn->input_send_q->count == 1);
    etcp_loadbalancer_set_pacing_rate(a, 0);
    CHECK(!a->shaper_timer && !a->shaper_sub_nanotime);
    wait_sends(2); ack_all(); teardown();
}

static void pacing_timer_failure(void) {
    setup(); CHECK(etcp_conn_ref_take(conn) == 0); b->link_status = 0;
    etcp_loadbalancer_set_pacing_rate(a, 100); fail_shaper_timer = 1;
    enqueue(100); uasync_drain_immediate(ua);
    CHECK(!fail_shaper_timer && conn->state == 2 && !conn->links);
    etcp_conn_ref_free(conn); teardown();
}

/* Миллисекундное округление таймеров не должно превращать 1MB/s в 0.5MB/s. */
static void pacing_continuity(void) {
    setup(); b->link_status = 0; a->data_rtt_us = 1000000;
    etcp_loadbalancer_set_pacing_rate(a, 1000000);
    uint64_t started = get_time_tb();
    for (unsigned i = 0; i < 50; i++) enqueue(1000);
    wait_sends(50);
    uint64_t elapsed = get_time_tb() - started;
    DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Pacing continuity: DATA=50000 rate=1000000 elapsed_tb=%llu", (unsigned long long)elapsed);
    CHECK(elapsed >= 450 && elapsed <= 650);
    ack_all(); teardown();
}

/* Ставка BBR измеряется в DATA B/s: большой piggyback ACK не должен уменьшать допустимую скорость DATA. */
static void pacing_data_units(void) {
    setup(); b->link_status = 0;
    etcp_loadbalancer_set_pacing_rate(a, 100000);
    uint64_t started = get_time_tb();
    for (unsigned i = 0; i < 50; i++) {
        while (!loadbalancer_link_can_send(a)) test_clock_poll(ua, 10);
        struct ETCP_DGRAM* pkt = memory_pool_alloc(inst.pkt_pool); CHECK(pkt);
        memset(pkt, 0, sizeof(*pkt)); pkt->link = a; pkt->payload_len = 100; pkt->data_len = 1000;
        conn->tx_running = 1; CHECK(etcp_loadbalancer_send(pkt) >= 0); conn->tx_running = 0;
    }
    uint64_t elapsed = get_time_tb() - started;
    DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Pacing DATA units: DATA=5000 encoded=50000 rate=100000 elapsed_tb=%llu",
        (unsigned long long)elapsed);
    CHECK(elapsed >= 450 && elapsed <= 650);
    teardown();
}

/* Изолируем pacer от cwnd: передача настоящего dgram, без логической попытки и сетевого I/O. */
static void send_pacer_data(unsigned bytes) {
    struct ETCP_DGRAM* pkt = memory_pool_alloc(inst.pkt_pool); CHECK(pkt);
    memset(pkt, 0, sizeof(*pkt)); pkt->link = a; pkt->payload_len = bytes; pkt->data_len = 1000;
    conn->tx_running = 1; CHECK(etcp_loadbalancer_send(pkt) >= 0); conn->tx_running = 0;
}

static void pacer_ready_notify(struct ETCP_CONN* ready) {
    CHECK(ready == conn && !a->shaper_timer);
    pacer_ready_count++;
    DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Pacer ready: callbacks=%u action=%u", pacer_ready_count, pacer_ready_action);
    if (pacer_ready_action == 1) etcp_conn_reinit_id(conn, "pacer readiness reset", conn->reset_id);
    else if (pacer_ready_action == 2) etcp_connection_close(conn);
}

/* Используем настоящий callback, предварительно отменив его реальный таймер: нет фиктивных handles. */
static void invoke_pacer_at(uint64_t now_tb) {
    CHECK(pacer_clock_active && a->shaper_timer && captured_shaper_callback && captured_shaper_arg == a);
    timeout_callback_t callback = captured_shaper_callback;
    void* arg = captured_shaper_arg;
    uasync_cancel_timeout(ua, a->shaper_timer);
    pacer_now_tb = now_tb;
    callback(arg);
}

/* Первый разрешённый TB не зависит от дроби, фазы текущего TB или размера относительного int. */
static void pacing_first_ready(void) {
    const struct { uint64_t debt, delay; } cases[] = {
        {9,0}, {10,1}, {11,2}, {30,21},
        {(uint64_t)INT_MAX + 9,INT_MAX}, {(uint64_t)INT_MAX + 10,(uint64_t)INT_MAX + 1}
    };
    const uint64_t fractions[] = {0, 1, SUB_MODULO-1};
    for (unsigned i = 0; i < sizeof(cases)/sizeof(cases[0]); i++) {
        for (unsigned f = 0; f < sizeof(fractions)/sizeof(fractions[0]); f++) {
            setup(); b->link_status = 0; conn->link_ready_for_send_fn = pacer_ready_notify;
            pacer_now_tb = __real_get_time_tb(); pacer_clock_active = capture_shaper = 1;
            uint64_t start = pacer_now_tb;
            etcp_loadbalancer_set_pacing_rate(a, 10000); // Один DATA-байт занимает ровно 1TB.
            a->shaper_load_time_tb = start + cases[i].debt - 1;
            a->shaper_sub_nanotime = fractions[f];
            send_pacer_data(1);
            uint64_t expected = cases[i].delay ? (start + cases[i].delay) * 100 : 0;
            DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Pacer first-ready: debt_tb=%llu fraction=%llu deadline_us=%llu expected_us=%llu",
                (unsigned long long)cases[i].debt, (unsigned long long)fractions[f],
                (unsigned long long)captured_shaper_deadline, (unsigned long long)expected);
            CHECK(a->shaper_load_time_tb == start + cases[i].debt && a->shaper_sub_nanotime == fractions[f]);
            if (cases[i].delay) {
                CHECK(a->shaper_timer && shaper_arm_count == 1 && captured_shaper_deadline == expected);
                CHECK(!loadbalancer_link_can_send(a));
                invoke_pacer_at(start + cases[i].debt - SHAPER_BURST_DELAY_TB);
                CHECK(a->shaper_timer && captured_shaper_deadline == expected && !pacer_ready_count);
                CHECK(!loadbalancer_link_can_send(a));
                invoke_pacer_at(start + cases[i].debt - SHAPER_BURST_DELAY_TB + 1);
                CHECK(!a->shaper_timer && pacer_ready_count == 1 && loadbalancer_link_can_send(a));
                CHECK(a->shaper_load_time_tb == start + cases[i].debt && a->shaper_sub_nanotime == fractions[f]);
            } else CHECK(!a->shaper_timer && !shaper_arm_count && loadbalancer_link_can_send(a));
            pacer_clock_active = capture_shaper = 0;
            teardown();
        }
    }
}

/* Поздний callback не превращает простой в неограниченный burst; окно не ограничивает эту проверку. */
static void pacing_late_wakeup(void) {
    setup(); b->link_status = 0; conn->link_ready_for_send_fn = pacer_ready_notify;
    pacer_now_tb = __real_get_time_tb(); pacer_clock_active = capture_shaper = 1;
    uint64_t start = pacer_now_tb;
    etcp_loadbalancer_set_pacing_rate(a, 1000000);
    send_pacer_data(1000); CHECK(a->shaper_timer);
    invoke_pacer_at(start + 1000); // Callback опоздал на 100мс, а разрешённый кредит остаётся 1мс.
    CHECK(pacer_ready_count == 1 && loadbalancer_link_can_send(a));
    unsigned before = sends;
    while (loadbalancer_link_can_send(a)) {
        CHECK(sends-before < 10);
        send_pacer_data(1000);
    }
    DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Pacer late wake: stall_tb=1000 immediate_DATA=%u credit_tb=%llu",
               sends-before, (unsigned long long)SHAPER_BURST_DELAY_TB);
    CHECK(sends-before == 2 && a->shaper_timer);
    pacer_clock_active = capture_shaper = 0;
    teardown();
}

/* Отказ повторной установки таймера закрывает соединение, не уведомляя о фиктивной готовности. */
static void pacing_rearm_failure(void) {
    setup(); b->link_status = 0; CHECK(etcp_conn_ref_take(conn) == 0);
    conn->link_ready_for_send_fn = pacer_ready_notify;
    pacer_now_tb = __real_get_time_tb(); pacer_clock_active = capture_shaper = 1;
    uint64_t start = pacer_now_tb;
    etcp_loadbalancer_set_pacing_rate(a, 10000);
    a->shaper_load_time_tb = start + 99;
    send_pacer_data(1); CHECK(a->shaper_timer);
    fail_shaper_timer = 1;
    invoke_pacer_at(start + 90);
    CHECK(!fail_shaper_timer && !pacer_ready_count && conn->close_requested);
    pacer_clock_active = capture_shaper = 0;
    uasync_drain_immediate(ua);
    CHECK(conn->state == 2 && !conn->links);
    etcp_conn_ref_free(conn); teardown();
}

/* Реальный dispatch таймера: готовность может синхронно сбросить сессию или освободить физический линк. */
static void pacing_ready_lifecycle(void) {
    for (unsigned action = 1; action <= 2; action++) {
        setup(); b->link_status = 0; CHECK(etcp_conn_ref_take(conn) == 0);
        conn->link_ready_for_send_fn = pacer_ready_notify; pacer_ready_action = action;
        etcp_loadbalancer_set_pacing_rate(a, 100000);
        send_pacer_data(1000); CHECK(a->shaper_timer);
        uint64_t end = get_time_us() + 1000000;
        while (!pacer_ready_count && get_time_us() < end) test_clock_poll(ua, 10);
        CHECK(pacer_ready_count == 1);
        DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Pacer callback result: action=%u state=%u initialized=%u reinit=%u session=%u links=%d",
            action, conn->state, conn->initialized, conn->reinit_pending, conn->session_required, conn->links != NULL);
        if (action == 1) CHECK(conn->reinit_pending && !conn->initialized && conn->reinit_count == 1 && conn->links);
        else CHECK(conn->state == 2 && !conn->links);
        test_clock_run_for(ua, 40); CHECK(pacer_ready_count == 1);
        etcp_conn_ref_free(conn); teardown();
    }
}

/* Физические копии уже доставленных seq также занимают бюджет, пока не придёт собственный ACK. */
static void attempt_memory_limits(void) {
    setup();
    a->inflight_lim_bytes = b->inflight_lim_bytes = MAX_INFLIGHT_SIZE * 4;
    for (unsigned path = 0; path < 2; path++) {
        struct ETCP_LINK* link = path ? b : a;
        for (unsigned i = 0; i < MAX_INFLIGHT_SIZE; i++) {
            struct INFLIGHT_PACKET* packet = enqueue(1);
            struct ETCP_TX_ATTEMPT* attempt = etcp_tx_prepare(link, packet); CHECK(attempt);
            struct ETCP_DGRAM pkt = { .link = link, .attempt = attempt };
            etcp_tx_complete(&pkt, 1); etcp_ack_recv(conn, packet->seq);
        }
        CHECK(link->attempts->count == MAX_INFLIGHT_SIZE);
    }
    CHECK(conn->active_attempts == 2 * MAX_INFLIGHT_SIZE);
    struct INFLIGHT_PACKET* pending = enqueue(1);
    CHECK(!etcp_loadbalancer_select_link(conn, 1, NULL));
    CHECK(!etcp_tx_prepare(a, pending));
    struct ETCP_TX_ATTEMPT old = *(struct ETCP_TX_ATTEMPT*)a->attempts->head;
    etcp_tx_ack(a, old.seq, old.attempt_id, UINT32_MAX, 0, 0);
    CHECK(etcp_loadbalancer_select_link(conn, 1, NULL) == a);
    CHECK(conn->active_attempts == 2 * MAX_INFLIGHT_SIZE - 1);
    for (unsigned i = 0; i < MAX_INFLIGHT_SIZE; i++) CHECK(etcp_tx_queue_ack(a, i+1, etcp_tx_attempt_id(i+1, 1)) == 0);
    CHECK(etcp_tx_queue_ack(a, MAX_INFLIGHT_SIZE+1, etcp_tx_attempt_id(MAX_INFLIGHT_SIZE+1, 1)) < 0);
    CHECK(a->ack_q->count == MAX_INFLIGHT_SIZE);
    DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Attempt limits: physical=%u path=%d ACK=%d ready_seq=%u",
        conn->active_attempts, a->attempts->count, a->ack_q->count, pending->seq);
    teardown();
}

/* Отправитель не превращает pending transport в UP до первого INIT/подтверждения сессии. */
static void initial_readiness(void) {
    setup(); conn->state = 0; conn->initialized = conn->links_up = conn->tx_state = 0;
    conn->session_required = 1; enqueue(100);
    test_clock_run_for(ua, 20);
    CHECK(!conn->tx_state && !sends && !conn->links_up);
    conn->link_ready_for_send_fn(conn); CHECK(!conn->links_up);
    conn->session_required = 0; etcp_conn_ready(conn); wait_sends(1);
    CHECK(conn->state == 1 && conn->links_up && conn->initialized);
    ack_all(); teardown();
}

static void config_limits(void) {
    static const char defaults[] = "[global]\n";
    struct utun_config* cfg_default = parse_config_from_buf(defaults, sizeof(defaults) - 1, "window_default");
    CHECK(cfg_default && cfg_default->global.bbr_max_cwnd == 8 * 1024 * 1024);
    DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "BBR window configured default=%d bytes", cfg_default->global.bbr_max_cwnd);
    free_config(cfg_default);
    const char* values[] = {"0", "8191", "-1", "2147483648", "999999999999999999999", "abc", "8192x",
        "8192", "32767", "32768", "65536", "1048576", "8388608", "2147483647"};
    for (unsigned i = 0; i < sizeof(values) / sizeof(values[0]); i++) {
        char text[128]; snprintf(text, sizeof(text), "[global]\nbbr_max_cwnd=%s\n", values[i]);
        struct utun_config* parsed = parse_config_from_buf(text, strlen(text), "window_config");
        CHECK((parsed != NULL) == (i >= 9));
        if (parsed) CHECK(parsed->global.bbr_max_cwnd == atoi(values[i]));
        free_config(parsed);
    }
}

/* Отказ TX-таймера закрывает транспорт после выхода из вызывающего стека, без UAF очереди/линков. */
static void timer_failure(void) {
    setup(); CHECK(!conn->tx_token && etcp_conn_ref_take(conn) == 0);
    fail_tx_timer = 1; enqueue(100);
    CHECK(conn->close_requested && conn->close_token && conn->state != 2 && conn->links);
    uasync_drain_immediate(ua);
    CHECK(conn->state == 2 && !conn->tx_token && !conn->links);
    etcp_conn_ref_free(conn); teardown();
}

static void immediate_send(void) {
    setup(); enqueue(100);
    CHECK(conn->tx_token && !conn->tx_delayed);
    uasync_drain_immediate(ua);
    CHECK(sends == 1 && conn->input_wait_ack->count == 1);
    ack_all(); teardown();
}

/* При 10 000 Б/с байт линии занимает ровно один TB. ACK ждут общий шейпер, но не свободное окно DATA. */
static void ack_shared_pacing(void) {
    setup(); b->link_status = 0; a->inflight_lim_bytes = 100;
    pacer_now_tb = __real_get_time_tb(); pacer_clock_active = capture_shaper = mock_udp = 1;
    etcp_loadbalancer_set_pacing_rate(a, 10000);
    uint64_t debt = pacer_now_tb;
    enqueue(100); uasync_drain_immediate(ua);
    CHECK(sends == 1 && a->inflight_bytes == 100 && last_line_bytes > 100 && !last_sent_acks);
    debt += last_line_bytes;
    CHECK(a->shaper_timer && a->shaper_load_time_tb == debt && !etcp_loadbalancer_select_link(conn, 0, NULL));

    // Пока передаётся DATA, накапливаются два подтверждения. Отдельного таймера на занятом пути нет.
    for (unsigned seq = 7; seq <= 8; seq++) CHECK(!etcp_tx_queue_ack(a, seq, etcp_tx_attempt_id(seq, 1)));
    mature_acks(a); etcp_conn_schedule_ack(conn); uasync_drain_immediate(ua);
    CHECK(sends == 1 && a->ack_q->count == 2 && !conn->ack_resp_timer && !conn->tx_token && !etcp_request_pkt(conn));
    // Срок другого пути не теряется за просроченной группой на первом.
    b->link_status = 1;
    CHECK(!etcp_tx_queue_ack(b, 9, etcp_tx_attempt_id(9, 1)));
    etcp_conn_schedule_ack(conn);
    CHECK(conn->ack_resp_timer && conn->ack_resp_deadline_us == get_time_us() + ETCP_ACK_DELAY_US);
    CHECK(etcp_loadbalancer_select_link(conn, 0, NULL) == b);
    mature_acks(b); etcp_conn_schedule_ack(conn); uasync_drain_immediate(ua);
    CHECK(sends == 2 && last_sent_link == b && last_sent_acks == 1 && a->ack_q->count == 2);
    b->link_status = 0;

    // Только callback шейпера. Обе записи уходят вместе при полном окне и пустой очереди DATA.
    invoke_pacer_at(captured_shaper_deadline / 100); uasync_drain_immediate(ua);
    CHECK(sends == 3 && last_sent_link == a && !last_sent_payload && last_sent_acks == 2 && !a->ack_q->count);
    CHECK(last_line_bytes >= 84 && a->inflight_bytes == 100 && a->inflight_packets == 1);
    debt += last_line_bytes;
    CHECK(a->shaper_timer && a->shaper_load_time_tb == debt && !a->shaper_sub_nanotime);

    // Обратная проверка. Отдельный ACK задерживает DATA. Следующая запись едет вместе с DATA без двойного списания.
    ack_all();
    CHECK(!etcp_tx_queue_ack(a, 10, etcp_tx_attempt_id(10, 1)));
    enqueue(100); uasync_drain_immediate(ua);
    CHECK(sends == 3 && conn->input_send_q->count == 1 && a->ack_q->count == 1);
    invoke_pacer_at(captured_shaper_deadline / 100); uasync_drain_immediate(ua);
    CHECK(sends == 4 && last_sent_payload == 100 && last_sent_acks == 1 && a->inflight_bytes == 100);
    debt += last_line_bytes;
    CHECK(a->shaper_timer && a->shaper_load_time_tb == debt && !a->shaper_sub_nanotime);
    ack_all();

    // Отказ транспорта не списывает байты и не удаляет ACK.
    invoke_pacer_at(captured_shaper_deadline / 100);
    CHECK(!etcp_tx_queue_ack(a, 11, etcp_tx_attempt_id(11, 1)));
    mature_acks(a);
    struct ETCP_DGRAM* pkt = etcp_request_pkt(conn); CHECK(pkt && pkt->ack_count == 1 && !pkt->payload_len);
    fail_send = conn->tx_running = 1; CHECK(etcp_loadbalancer_send(pkt) < 0); conn->tx_running = 0;
    CHECK(a->ack_q->count == 1 && !a->shaper_timer && a->shaper_load_time_tb == debt);
    DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Shared pacing: grouped=2 piggyback=1 rejected=1 pending=%u debt_tb=%llu",
        a->ack_q->count, (unsigned long long)(debt-pacer_now_tb));
    pacer_clock_active = capture_shaper = 0;
    teardown();
}

/* ACK одной пачки приходят в один tick: скорость определяется доставкой всей группы, а не промежутком между ACK. */
static void bbr_delivery_clock(void) {
    setup(); b->link_status = 0; a->data_rtt_us = 20000;
    a->bbr = u_calloc(1, sizeof(*a->bbr)); CHECK(a->bbr); bbr_init(a->bbr);
    fill(a, 8, 1000);
    uint64_t sent_tb = get_time_tb();
    test_clock_run_for(ua, 200);
    for (unsigned seq = 1; seq <= 8; seq++) {
        ack(seq);
        uint64_t elapsed_us = (get_time_tb() - sent_tb) * 100;
        DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Delivery sample: seq=%u delivered=%u acked=%u interval_us=%u flight_us=%llu",
            seq, last_sample.delivered, last_sample.acked_bytes, last_sample.interval_us, (unsigned long long)elapsed_us);
        CHECK(last_sample.delivered == seq * 1000 && last_sample.acked_bytes == 1000);
        CHECK(last_sample.interval_us >= 19000 && last_sample.interval_us <= elapsed_us + 1000);
    }
    CHECK(a->bbr->delivered == 8000);
    teardown();
}

/* На линке без штатного UDP модель и транспорт используют одно рабочее окно. */
static void bbr_probe_window(void) {
    setup(); b->link_status = 0; a->data_rtt_us = 1000000;
    etcp_update_mtu(conn);
    uint32_t minimum = BBR_CWND_MIN_TARGET * conn->normalizer->frag_size;
    a->rtt_last = 100;
    a->bbr = u_calloc(1, sizeof(*a->bbr)); CHECK(a->bbr);
    a->bbr->now_tb = 10000; bbr_init(a->bbr);
    a->bbr->mode = BBR_PROBE_BW; a->bbr->full_bw_reached = 1; a->bbr->cycle_idx = BBR_BW_PROBE_CRUISE;
    a->bbr->min_rtt_us = a->bbr->probe_rtt_min_us = 10000;
    a->bbr->bw_hi[0] = BW_UNIT / 10; a->bbr->now_tb += BBR_PROBE_RTT_WIN_MS * 10 + 1;
    fill(a, 8, 1000); test_clock_run_for(ua, 200); ack(1);
    DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "PROBE_RTT transport: DATA_MSS=%u model_MSS=%u window=%u expected=%u",
        conn->normalizer->frag_size, last_mss, a->inflight_lim_bytes, minimum);
    CHECK(last_mss == conn->normalizer->frag_size && a->inflight_lim_bytes == minimum && minimum < INFLIGHT_LIM_MIN);
    struct INFLIGHT_PACKET* probe = enqueue(1000); CHECK(!request());
    ack(2); ack(3); ack(4); CHECK(a->bbr->probe_rtt_hold_deadline_tb);
    ack(5); // оставшиеся 3000 байт и новый фрагмент целиком помещаются в 4388
    struct ETCP_DGRAM* pkt = request(); CHECK(pkt && last_attempt(probe)->is_app_limited);
    memory_pool_free(inst.pkt_pool, pkt);
    test_clock_run_for(ua, 10); a->bbr->now_tb += BBR_PROBE_RTT_MS * 10;
    ack(probe->seq); CHECK(a->bbr->mode == BBR_PROBE_BW);
    uint32_t window = a->inflight_lim_bytes;
    etcp_link_update_inflight_lim(a, 0); CHECK(a->inflight_lim_bytes == window);
    etcp_link_update_inflight_lim(a, UINT32_MAX); CHECK(a->inflight_lim_bytes == conn->max_inflight);
    ack_all(); teardown();
}

static void udp_bbr_separate_flight_limit(void) {
    setup(); b->link_status = 0;
    struct ETCP_SOCKET socket = {0};
    a->bbr = u_calloc(1, sizeof(*a->bbr)); CHECK(a->bbr);
    a->bbr->now_tb = 10000; bbr_init(a->bbr);
    a->bbr->mode = BBR_PROBE_BW; a->bbr->full_bw_reached = 1; a->bbr->cycle_idx = BBR_BW_PROBE_CRUISE;
    a->bbr->min_rtt_us = a->bbr->probe_rtt_min_us = 200000;
    a->bbr->udp.safe_rate = 30000; a->bbr->udp.safe_cwnd = 12000; a->bbr->bw_hi[0] = BW_UNIT / 8;
    a->bbr->now_tb += BBR_PROBE_RTT_WIN_MS * 10 + 1;
    ack_now_us = get_time_us(); ack_clock_active = 1;
    fill(a, 8, 1000); ack_now_us += 200000;
    a->conn = &socket; ack(1);
    DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "UDP PROBE_RTT limits: min_rtt_us=%u model_cwnd=%u nominal=%u flight=%u/%u pacing=%u/%u",
        a->bbr->min_rtt_us, a->bbr_model_cwnd, a->bbr_nominal_cwnd, a->inflight_bytes, a->inflight_lim_bytes,
        a->bbr_model_pacing, a->bbr_pacing_rate);
    CHECK(a->bbr->mode == BBR_PROBE_RTT && !a->bbr->probe_rtt_hold_deadline_tb);
    CHECK(a->bbr_nominal_cwnd == 32768 && a->bbr_pacing_rate == 62500 && a->bbr_model_pacing == 30000);
    CHECK(a->inflight_lim_bytes == 6000 && a->inflight_bytes == 7000 && a->bbr_model_cwnd == 12500);
    CHECK(etcp_loadbalancer_select_link(conn, 0, NULL) == a && !etcp_loadbalancer_select_link(conn, 1000, NULL));
    CHECK(!etcp_tx_queue_ack(a, 50, etcp_tx_attempt_id(50, 1)));
    mature_acks(a);
    struct ETCP_DGRAM* pkt = request(); CHECK(pkt && pkt->link == a && !pkt->payload_len);
    memory_pool_free(inst.pkt_pool, pkt);
    ack(2);
    CHECK(a->bbr->probe_rtt_hold_deadline_tb && a->inflight_bytes == 6000 && a->inflight_lim_bytes == 6000);
    ack(3);
    CHECK(etcp_loadbalancer_select_link(conn, 1000, NULL) == a);
    struct INFLIGHT_PACKET* next = enqueue(1000);
    pkt = request(); CHECK(pkt && last_attempt(next)->is_app_limited);
    memory_pool_free(inst.pkt_pool, pkt);
    ack_now_us += 200000; a->bbr->now_tb += BBR_PROBE_RTT_MS * 10; ack(next->seq);
    CHECK(a->bbr->mode == BBR_PROBE_BW && a->bbr_pacing_rate == 62500 && a->inflight_lim_bytes == 6000);
    a->conn = NULL; ack_all(); teardown();
}

// Начало и конец раунда могут пройти через разные ветви пути. При малой подаче
// смена задержки на 30 мс не означает перегрузку. При реальном отставании RX нужен DRAIN.
static void udp_adaptive_samples(struct ETCP_LINK* link) {
    struct adaptive_path* u = link->adaptive;
    struct adaptive_decision decision;
    static const struct {
        unsigned gap, jitter, slow;
    } cases[] = {
        {20000, 0, 0},      // Низкая подача. RX близок к TX, хотя ниже опоры.
        {9000, 17000, 0},   // Два маршрута. Скачок укладывается в обычный разброс двух точек.
        {5000, 60000, 1},   // Рост очереди испортил оценку джиттера. Промедление больше базового RTT.
    };
    for (unsigned n = 0; n < sizeof(cases)/sizeof(cases[0]); n++) {
        etcp_tx_link_reset(link, 0);
        unsigned slow = cases[n].slow;
        link->bbr->min_rtt_us = 50000;
        link->data_jitter_valid = !!cases[n].jitter;
        link->data_jitter_us = cases[n].jitter;
        for (unsigned i = 0; i <= 4; i++) {
            uint32_t rtt = 50000 + (slow ? i*22500 : i == 4 ? 30000 : 0);
            struct adaptive_group g = {.count=1, .loaded=900, .acked=900, .delivered=900, .min_rtt_us=rtt, .max_rtt_us=rtt};
            g.sent_us = 100000 + cases[n].gap*i;
            g.tx = (struct adaptive_tx){.serial=i+1, .paid=1000*(i+1), .line_bytes=1000};
            g.end.rx_point = (struct bbr_rx_point){.time_us=g.sent_us+rtt, .bytes=g.tx.paid};
            const char* action = adaptive_ack(u, link, &g, &decision);
            CHECK(!!action == (i == 4));
        }
        CHECK(decision.sample.rx_us == 4*cases[n].gap + (slow ? 90000 : 30000) && decision.sample.paired_bytes == 4000);
        CHECK(decision.overload == slow && link->bbr->udp.draining == slow);
        CHECK(slow ? link->bbr_pacing_rate < 125000 : link->bbr_pacing_rate == 125000);
    }

    // У пятой точки нет соответствующего TX. Замер ждёт пару, но не дольше второго интервала фильтра.
    for (unsigned paired = 0; paired < 2; paired++) {
        etcp_tx_link_reset(link, 0);
        link->bbr->min_rtt_us = 50000;
        unsigned end = paired ? 5 : 7;
        for (unsigned i = 0; i <= end; i++) {
            struct adaptive_group g = {.count=1, .loaded=900, .acked=900, .delivered=900, .min_rtt_us=50000, .max_rtt_us=50000};
            g.sent_us = 100000 + 12000*i;
            if (i < 4 || (paired && i == end)) g.tx = (struct adaptive_tx){.serial=i+1, .paid=1000*(i+1), .line_bytes=1000};
            g.end.rx_point = (struct bbr_rx_point){.time_us=g.sent_us+50000, .bytes=1000*(i+1)};
            const char* action = adaptive_ack(u, link, &g, &decision);
            CHECK(!!action == (i == end));
        }
        CHECK(decision.sample.rx_us == end*12000 && !!decision.sample.tx == paired);
    }

    // До подтверждения спада рост джиттера не должен поднимать окно. При редкой подаче
    // приём не отстаёт от отправки и обычная поправка на джиттер остаётся доступной.
    for (int drop = 0; drop <= 1; drop++) {
        etcp_tx_link_reset(link, 0);
        struct bbr_udp_probe* p = &link->bbr->udp;
        link->bbr->min_rtt_us = p->baseline_us = 200000;
        link->data_jitter_valid = 1;
        link->data_jitter_us = 25000;
        u->policy = ADAPTIVE_SPEED;
        u->before = p->safe_rate = 1000000;
        u->epoch_tb = p->started_tb;
        u->round = (struct adaptive_round){.span_us=40000, .min_rtt_us=UINT32_MAX, .queue_us=UINT32_MAX};
        uint32_t prior = p->safe_cwnd = 170*link->etcp->normalizer->frag_size;
        for (unsigned i = 0; i <= 4; i++) {
            uint32_t rtt = 200000 + (drop ? 9000*i : 0);
            struct adaptive_group g = {.count=1, .loaded=900, .acked=900, .delivered=900, .min_rtt_us=rtt, .max_rtt_us=rtt};
            g.sent_us = 100000 + (drop ? 1000 : 10000)*i;
            g.tx = (struct adaptive_tx){.serial=i+1, .paid=1000*(i+1), .line_bytes=1000};
            g.end.rx_point = (struct bbr_rx_point){.time_us=g.sent_us+rtt, .bytes=g.tx.paid};
            const char* action = adaptive_ack(u, link, &g, &decision);
            CHECK(!!action == (i == 4));
        }
        DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Adaptive jitter drop=%d TX=%u RX=%u window=%u->%u",
            drop, decision.sample.tx, decision.sample.rx, prior, p->safe_cwnd);
        CHECK(!p->draining && p->safe_rate == 1000000 && !!u->low == drop);
        CHECK(drop ? p->safe_cwnd == prior : p->safe_cwnd > prior);
    }
    // При неполной подаче и ожидании окна проверяем прежнюю опору отдельно от разгрузки.
    enum { WAITED, LOADED, STRETCH, DIFFERENT, PARTIAL, JITTER, FASTER_RX };
    for (unsigned n = WAITED; n <= FASTER_RX; n++) {
        etcp_tx_link_reset(link, 0);
        int wait = n != LOADED && n != PARTIAL && n != FASTER_RX, stretch = n == STRETCH, different = n == DIFFERENT;
        struct bbr_udp_probe* p = &link->bbr->udp;
        link->bbr->min_rtt_us = p->baseline_us = 150000;
        link->data_jitter_valid = 1;
        link->data_jitter_us = 1000;
        u->policy = ADAPTIVE_LATENCY;
        u->before = p->safe_rate = 310000;
        u->epoch_tb = p->started_tb;
        u->queue_us = 2500;
        if (n == JITTER || n == FASTER_RX) u->stall_us = get_time_us()-1;
        u->round = (struct adaptive_round){.span_us=40000, .min_rtt_us=UINT32_MAX, .queue_us=UINT32_MAX};
        const char* action = NULL;
        for (unsigned i = 0; i <= 4; i++) {
            uint32_t rtt = 156000 + (stretch ? 5000*i : 0);
            if (n == JITTER && i == 4) rtt += 80000;
            // Минимум задержки вырос относительно прошлого раунда, но внутри раунда DATA догоняют TX.
            if (n == FASTER_RX) rtt = 172000-2000*i;
            struct adaptive_group g = {.count=1, .loaded=900, .acked=900, .delivered=900, .min_rtt_us=rtt, .max_rtt_us=rtt};
            if (n == PARTIAL && !i) g.loaded = 0;
            g.sent_us = 100000 + 16000*i;
            g.tx = (struct adaptive_tx){.serial=i+1, .paid=1000*(i+1), .line_bytes=1000, .window_us=wait ? 13000*i : 0};
            g.end.rx_point = (struct bbr_rx_point){.time_us=g.sent_us+rtt, .bytes=g.tx.paid+(different ? i : 0)};
            g.end.forward = (struct bbr_forward_sample){.delay_us=rtt-150000, .marks=BBR_FWD_VALID};
            if (n == JITTER) g.end.forward.delay_us = rtt-156000;
            if (n == FASTER_RX && !i) g.max_rtt_us = 218000;
            action = adaptive_ack(u, link, &g, &decision);
            CHECK(!!action == (i == 4));
        }
        DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Adaptive window wait=%d stretch=%d different=%d action=%s RX=%u safe=%u drain=%u",
            wait, stretch, different, action ? action : "-", decision.sample.rx, p->safe_rate, p->drain_rate);
        if (n == JITTER || n == FASTER_RX) {
            if (n == FASTER_RX) CHECK(decision.sample.rx > decision.sample.tx && !decision.sample.window_us);
            CHECK(action && !strcmp(action, "recovery") && !u->stall_us && !decision.overload && p->safe_rate == 310000);
            continue;
        }
        CHECK(p->draining && action && (!strcmp(action, "window-drain") == (n == WAITED)));
        CHECK(!strcmp(action, "low-tx-drain") == (n == PARTIAL));
        CHECK(p->safe_rate == (n == WAITED || n == PARTIAL ? 310000 : decision.sample.rx) && p->drain_rate == p->safe_rate*4/5);
    }
    etcp_tx_link_reset(link, 0);
    DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Adaptive UDP route delay, real overload and bounded TX pairing PASS");
}

// Своевременные старые DATA разрешают вернуть окно, но не заканчивают проверку.
static void udp_adaptive_prior_ack(struct ETCP_LINK* link) {
    struct adaptive_path* u = link->adaptive;
    struct bbr_udp_probe* p = &link->bbr->udp;
    uint32_t mss = link->etcp->normalizer->frag_size;
    etcp_tx_link_reset(link, 0);
    u->policy = ADAPTIVE_LATENCY;
    link->bbr->min_rtt_us = p->baseline_us = 100000;
    p->safe_rate = 400000;
    p->safe_cwnd = 36*mss;
    link->tx_stalled = 1;
    link->tx_stalled_since_us = get_time_us()-1000;
    CHECK(adaptive_stall(u, link) && link->inflight_lim_bytes == mss);
    u->jitter_us = 1000;
    uint32_t next = link->etcp->rx_ack_till + 1;
    struct adaptive_original* head = &u->history[next % ADAPTIVE_TX_HISTORY];
    uint64_t epoch = link->tx_link_serial & ~UINT64_C(0xffffffff);
    // Первый ответ, две DATA, дырка, опоздавший ACK, высокий RTT, ещё три обычных подтверждения.
    const unsigned clean[] = {0, 1, 2, 0, 0, 0, 1, 2, 3};
    for (unsigned i = 0; i < sizeof(clean)/sizeof(*clean); i++) {
        head->id = i == 3 ? etcp_tx_attempt_id(next, 1) : 0;
        head->tx.serial = epoch+1;
        link->ack_timing.local_send_us = u->stall_us - 10000 + 1000*i;
        struct bbr_rate_sample s = {.acked_bytes=mss, .rtt_us=i == 5 ? 105001 : 105000,
            .data_to_ack_us=u->stall_rto_us + (i == 4), .rx_point={.time_us=200000+i*1000, .bytes=(i+1)*mss}};
        struct adaptive_group g = {.highest=epoch+2+i};
        adaptive_collect(&g, u, link, &s, 0);
        CHECK(g.timely == (i == 4 || i == 5 ? 0 : mss) && !g.acked && !g.end.rx_point.time_us);
        etcp_tx_ack_finish(link, &g, 1);
        CHECK(u->prior_bytes == clean[i]*mss && adaptive_waiting(u, link));
        CHECK(!u->round.intervals && !u->recovered_bytes && p->safe_rate == 400000 && !p->deadline_tb);
        CHECK(link->inflight_lim_bytes == (clean[i] == 3 ? p->safe_cwnd : (4+i)*mss));
    }
    DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Adaptive pre-stall ACKs: missing, late, noisy and timely DATA PASS");
    etcp_tx_link_reset(link, 0);
}

// Скорость выхода из очереди видна ещё до открытия окна. Нужны задержка DATA и три MSS между точками RX.
static void udp_adaptive_release(struct ETCP_LINK* link) {
    struct adaptive_path* u = link->adaptive;
    struct bbr_udp_probe* p = &link->bbr->udp;
    uint32_t mss = link->etcp->normalizer->frag_size;
    enum { NARROW, FAST, REVERSE, UNKNOWN, SPARSE, PACED, PARTIAL, EARLY, SPEED };
    for (unsigned test = NARROW; test <= SPEED; test++) {
        etcp_tx_link_reset(link, 0);
        u->policy = test == SPEED ? ADAPTIVE_SPEED : ADAPTIVE_LATENCY;
        link->bbr->min_rtt_us = p->baseline_us = 100000;
        p->safe_rate = 400000;
        p->safe_cwnd = 36*mss;
        link->tx_stalled = 1;
        link->tx_stalled_since_us = get_time_us()-1000;
        CHECK(adaptive_stall(u, link) && !u->release.peak_Bps);
        link->ack_timing.local_send_us = u->stall_us - 10000;
        // Вторая точка ещё короткая. После достаточной серии повтор той же точки и более медленный отрезок.
        uint32_t gap = test == SPARSE ? 100000 : (test == FAST || test == PACED) ? 5000 : 20000;
        uint32_t times[] = {0, gap/2, gap, gap, 3*gap};
        uint32_t bytes[] = {mss, 3*mss, 4*mss, 4*mss, 7*mss};
        for (unsigned i = 0; i < sizeof(times)/sizeof(*times); i++) {
            link->ack_timing.peer_receive_us = 200000+times[i]-(test == EARLY);
            if (test == PACED) link->ack_timing.local_send_us = u->stall_us-100000+times[i];
            if (test == PARTIAL) link->ack_timing.local_send_us = u->stall_us-100000+times[i]*2/3;
            struct adaptive_group g = {.highest=i+1};
            struct bbr_rate_sample s = {.acked_bytes=mss, .rtt_us=180000, .data_to_ack_us=180000,
                .rel_tt_us=(int64_t)link->ack_timing.peer_receive_us-link->ack_timing.local_send_us,
                .rx_point={.time_us=200000+times[i], .bytes=bytes[i]},
                .forward={.marks=test == UNKNOWN ? 0 : BBR_FWD_VALID, .delay_us=test == REVERSE ? 0 : 80000}};
            adaptive_collect(&g, u, link, &s, 0);
            CHECK(!g.acked && !g.timely && !g.end.rx_point.time_us);
            etcp_tx_ack_finish(link, &g, 1);
            uint32_t peak = i >= 2 && (test == NARROW || test == FAST) ? 3000000ULL*mss/gap : 0;
            CHECK(u->release.peak_Bps == peak && p->safe_rate == 400000 && u->stall_us);
            CHECK(link->bbr_model_pacing == (peak && peak < 400000 ? peak : 400000));
        }
        link->tx_stalled = 0;
        link->tx_stalled_since_us = 0;
        struct adaptive_group fresh = {.count=3, .acked=3*mss, .delivered=3*mss, .min_rtt_us=100000, .max_rtt_us=100000};
        etcp_tx_ack_finish(link, &fresh, 1);
        CHECK(!u->stall_us && p->safe_rate == (test == NARROW ? 150*mss : 400000));
        CHECK(link->bbr_model_pacing == p->safe_rate && link->inflight_lim_bytes == p->safe_cwnd);
        if (test == NARROW) CHECK(p->safe_cwnd < 36*mss && p->next_tb >= p->started_tb+1990);
        else CHECK(p->safe_cwnd == 36*mss && !p->next_tb);
    }
    etcp_tx_link_reset(link, 0);
    DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Adaptive release rate, queued DATA, repeated RX, ACK delay, sparse and paced DATA, group boundary, Speed PASS");
}

// Модель первого окна после потери ACK. DATA оплачены по размеру на линии, часы пира сдвинуты.
static void udp_adaptive_recovery_pair(struct ETCP_LINK* link) {
    struct adaptive_path* u = link->adaptive;
    struct bbr_udp_probe* p = &link->bbr->udp;
    uint32_t mss = link->etcp->normalizer->frag_size;
    enum { GROUP, SPLIT, NORMAL_RTT, JITTER, IDLE, RETRY, OLD, REORDER, NO_POINT, UNCHANGED, SHORT, PRIOR,
           OVERTAKE, SPARSE_TX, SMALL_FIRST, FAST_FIRST, FAST_LAST, NEW_SERIES, SPEED };
    for (unsigned test = GROUP; test <= SPEED; test++) {
        etcp_tx_link_reset(link, 0);
        u->policy = test == SPEED ? ADAPTIVE_SPEED : ADAPTIVE_LATENCY;
        link->bbr->min_rtt_us = p->baseline_us = 100000;
        p->safe_rate = 2400000;
        p->safe_cwnd = 200*mss;
        link->tx_stalled = 1;
        link->tx_stalled_since_us = get_time_us()-1000;
        CHECK(adaptive_stall(u, link));
        link->tx_stalled = 0;
        link->tx_stalled_since_us = 0;
        if (test == PRIOR) u->release.peak_Bps = 1200000;
        uint64_t start = get_time_us(), received = 600000;
        struct adaptive_group g = {0};
        uint32_t paid = 0;
        unsigned count = test == NEW_SERIES ? 5 : test == FAST_FIRST || test == FAST_LAST ? 4 : 3;
        for (unsigned i = 0; i < count; i++) {
            uint32_t line = i == 1 ? 1100 : 1200;
            if (test == SMALL_FIRST && !i) line = 120;
            uint32_t spacing = test == UNCHANGED ? line/2 : line;
            if (test == SHORT) spacing = 200;
            if (test == JITTER && i == 2) spacing += 300;
            // Два одинаковых медленных интервала внутри быстрой серии могут быть случайными.
            // Проверяем быстрый интервал до и после пары, а также сброс наблюдения после простоя.
            if (((test == FAST_FIRST || test == NEW_SERIES) && i == 1) || (test == FAST_LAST && i == 3)) spacing = 550;
            if (test == NEW_SERIES && i == 2) spacing = 60000;
            if (i) received += spacing;
            if (test == REORDER && i == 2) received = 601000;
            uint64_t sent = start + i*(test == IDLE ? 2000 : 300);
            if (test == OLD && i == 0) sent = u->stall_us-1;
            if (test == NEW_SERIES && i >= 2) sent += 60000;
            unsigned seq = 100+i;
            if (test == OVERTAKE || test == SPARSE_TX) {
                // Соседи на приёме пришли в порядке 5, 2, 9. У отправителя между ними несколько полных пакетов.
                unsigned index = i == 0 ? 5 : i == 1 ? 2 : 9;
                seq = 100 + index;
                sent = start + index*(test == OVERTAKE ? 500 : 1600);
                paid = index*1200;
            }
            uint64_t id = etcp_tx_attempt_id(seq, 1);
            link->ack_timing = (struct ETCP_ACK_TIMING){.attempt_id=id, .local_send_us=sent, .peer_receive_us=received};
            paid += line;
            if (test != RETRY || i != 1)
                u->history[seq] = (struct adaptive_original){.id=id, .tx={.paid=paid, .line_bytes=line}};
            struct bbr_rate_sample s = {.acked_bytes=mss, .acked_line=line, .rtt_us=test == NORMAL_RTT ? 101000 : 110000,
                .forward_sent_tb=sent/100, .data_to_ack_us=113000};
            if (test != NO_POINT) s.rx_point = (struct bbr_rx_point){.time_us=received+3000, .bytes=(i+1)*1200};
            adaptive_collect(&g, u, link, &s, 0);
            if (i < 2) CHECK(!g.burst_Bps);
            if (test == FAST_LAST && i == 2) CHECK(g.burst_Bps == 1000000);
            if (test == SPLIT && i < 2) {
                etcp_tx_ack_finish(link, &g, 1);
                CHECK(u->stall_us && p->safe_rate == 2400000);
                g = (struct adaptive_group){0};
            }
        }
        int narrow = test == GROUP || test == SPLIT || test == NORMAL_RTT || test == OVERTAKE || test == NEW_SERIES;
        CHECK(g.burst_Bps == (narrow || test == NO_POINT ? 1000000 : 0));
        etcp_tx_ack_finish(link, &g, 1);
        CHECK(!!u->stall_us == !narrow);
        CHECK(p->safe_rate == (narrow ? 1000000 : 2400000));
        if (narrow) CHECK(p->safe_cwnd < 200*mss && p->next_tb >= p->started_tb+1990);
        DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Adaptive recovery pair test=%u estimate_Bps=%u pace_Bps=%u PASS",
            test, g.burst_Bps, p->safe_rate);
    }
    etcp_tx_link_reset(link, 0);
}

// После истечения пробы приходят ACK старых DATA, но очередь и счётчик RX у пира свежие.
// Каждый отчёт покрывает две DATA. Повтор той же точки в группе не создаёт ещё один интервал.
static void udp_adaptive_burst_drain(struct ETCP_LINK* link) {
    struct adaptive_path* u = link->adaptive;
    struct bbr_udp_probe* p = &link->bbr->udp;
    uint32_t mss = link->etcp->normalizer->frag_size;
    enum { DROP, IDLE, MILD, NO_QUEUE, NO_MARK, NOISE, GAP, STALE, UNEVEN, UNLOADED, LATENCY };
    for (unsigned test = DROP; test <= LATENCY; test++) {
        etcp_tx_link_reset(link, 0);
        u->policy = test == LATENCY ? ADAPTIVE_LATENCY : ADAPTIVE_SPEED;
        link->bbr->min_rtt_us = p->baseline_us = 200000;
        p->safe_rate = 1200000;
        p->safe_cwnd = 200*mss;
        p->started_tb = get_time_tb();
        u->jitter_us = test == NOISE ? 3000 : 0;
        for (unsigned i = 0; i < 3; i++) {
            struct adaptive_group g = {0};
            uint64_t received = 600000 + 10000*i;
            if (test == UNEVEN && i == 2) received += 4000;
            uint64_t sent = 100000 + (test == IDLE ? 10000 : 2000)*i;
            link->ack_timing = (struct ETCP_ACK_TIMING){.local_send_us=sent, .peer_receive_us=received};
            struct bbr_rate_sample s = {.acked_bytes=mss, .acked_line=1200, .rtt_us=220000,
                .forward_sent_tb=p->started_tb-1, .data_pending=test != UNLOADED, .is_app_limited=test == GAP && i == 1,
                .rx_point={.time_us=received, .bytes=(i+1)*(test == MILD ? 4800 : 2400)},
                .forward={.marks=test == NO_MARK ? 0 : BBR_FWD_VALID, .delay_us=test == NO_QUEUE ? 1000 : 14000}};
            if (test == STALE && i == 2) u->seen = s.rx_point;
            adaptive_collect(&g, u, link, &s, 0);
            adaptive_collect(&g, u, link, &s, 0);
            int drain = test == DROP && i == 2;
            CHECK(!g.acked && g.burst_Bps == (drain ? 240000 : 0));
            etcp_tx_ack_finish(link, &g, 1);
            CHECK(!!p->draining == drain && p->safe_rate == (drain ? 240000 : 1200000));
            if (drain) CHECK(p->drain_rate == 192000 && p->safe_cwnd < 200*mss && !u->spacing.rx_us);
        }
        DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Adaptive burst drain test=%u pace_Bps=%u draining=%d PASS",
            test, p->safe_rate, p->draining);
    }
    etcp_tx_link_reset(link, 0);
}

// Без подтверждённой очереди решение о темпе принимаем по новой серии.
static void udp_adaptive_recovery(struct ETCP_LINK* link) {
    struct adaptive_path* u = link->adaptive;
    struct bbr_udp_probe* p = &link->bbr->udp;
    uint32_t mss = link->etcp->normalizer->frag_size;
    enum { NORMAL, LOADED, DRAINED, NO_QUEUE, NO_PAIR, NO_TREND, NO_PROBE };
    for (unsigned test = NORMAL; test <= NO_PROBE; test++) {
        int slow = test != NORMAL;
        etcp_tx_link_reset(link, 0);
        link->bbr->min_rtt_us = p->baseline_us = 100000;
        p->safe_rate = 400000;
        p->safe_cwnd = 36*mss;
        link->tx_stalled = 1;
        link->tx_stalled_since_us = get_time_us()-1000;
        CHECK(adaptive_stall(u, link) && link->inflight_lim_bytes == mss);
        struct adaptive_group answer = {0};
        etcp_tx_ack_finish(link, &answer, 0);
        CHECK(!u->check_us && link->inflight_lim_bytes == mss);
        // На втором проходе первый ACK пришёл после списания попытки по RTO.
        answer = (struct adaptive_group){.count=!slow, .delivered=slow ? 0 : mss, .highest=1};
        etcp_tx_ack_finish(link, &answer, 1);
        CHECK(link->inflight_lim_bytes == 4*mss && p->safe_rate == 400000 && !u->round.last.time_us);
        answer = (struct adaptive_group){.count=1, .delivered=mss};
        etcp_tx_ack_finish(link, &answer, 0);
        CHECK(link->inflight_lim_bytes == 4*mss);
        answer.highest = 2;
        etcp_tx_ack_finish(link, &answer, 1);
        CHECK(link->inflight_lim_bytes == 5*mss && u->stall_us && !u->round.intervals);
        link->tx_stalled = 0;
        link->tx_stalled_since_us = 0;
        uint64_t start = get_time_us();
        if (!slow) {
            // До полного замера скорости нет ни одной пары TX/RX. Медленный ACK внутри группы сбрасывает серию.
            u->policy = ADAPTIVE_LATENCY;
            u->jitter_us = 1000;
            uint32_t sizes[] = {2*mss, mss, 2*mss, mss-1, 1};
            for (unsigned i = 0; i < 5; i++) {
                struct adaptive_group g = {.count=2, .acked=sizes[i], .delivered=sizes[i], .sent_us=start+i*1000,
                    .min_rtt_us=100000, .max_rtt_us=i == 1 ? 105001 : 105000};
                g.end.rx_point = (struct bbr_rx_point){.time_us=g.sent_us+100000, .bytes=(i+1)*2*mss};
                etcp_tx_ack_finish(link, &g, 1);
                CHECK(!!u->stall_us == (i < 4));
                if (i == 1) CHECK(!u->recovered_bytes);
            }
            CHECK(!u->round.intervals && link->inflight_lim_bytes == p->safe_cwnd);
            CHECK(u->round.weight_pm == 1000 && !u->round.fit.count && u->epoch_tb == p->started_tb);
        } else {
            // Отправитель уже опустошил очередь. Для снижения темпа нужны независимые признаки на прямом пути.
            int drained = test >= DRAINED;
            u->till_probe = drained && test != NO_PROBE;
            if (drained) {
                u->policy = ADAPTIVE_LATENCY;
                u->timing = (struct ETCP_ACK_TIMING){.attempt_id=1, .local_send_us=start, .local_ack_us=start+100000,
                    .peer_receive_us=start+50000, .peer_ack_us=start+50000};
            }
            for (unsigned i = 0; i <= 4; i++) {
                uint32_t rtt = 100000 + i*50000;
                struct adaptive_group g = {.count=1, .acked=900, .loaded=900, .delivered=900, .min_rtt_us=rtt, .max_rtt_us=rtt};
                g.sent_us = start + i*25000;
                if (drained) {
                    g.loaded = 0;
                    g.recovery_bytes = 900;
                    g.recovery_rtt_us = rtt;
                    g.end.forward.marks = BBR_FWD_VALID;
                    g.end.forward.delay_us = test == NO_QUEUE ? 0 : 20000+i*50000;
                    uint64_t rx = g.sent_us + 50000 + (test == NO_TREND ? 0 : i*50000);
                    link->ack_timing = (struct ETCP_ACK_TIMING){.attempt_id=i+1, .local_send_us=g.sent_us, .local_ack_us=g.sent_us+rtt,
                        .peer_receive_us=rx, .peer_ack_us=rx};
                }
                g.tx = (struct adaptive_tx){.serial=i+3, .paid=1000*(i+1), .line_bytes=1000, .window_us=i*21000};
                g.end.rx_point = (struct bbr_rx_point){.time_us=g.sent_us+rtt, .bytes=g.tx.paid + (test == NO_PAIR ? i : 0)};
                etcp_tx_ack_finish(link, &g, 1);
                CHECK(!!u->stall_us == (i < 4 || test > DRAINED));
            }
        }
        CHECK(p->safe_rate == (test == LOADED || test == DRAINED ? 13333 : 400000));
        if (!slow) CHECK(link->inflight_lim_bytes > 10*mss);
        DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Adaptive recovery test=%u rate_Bps=%u cap=%u PASS",
            test, p->safe_rate, link->inflight_lim_bytes);
    }
    etcp_tx_link_reset(link, 0);
}

// При решении о торможении уже отправлено 16 DATA, приняты только первые пять.
// По поздним ACK проверяем известную полосу 1 Мбит/с. Контроль нового темпа начинается с DATA 17.
static void udp_adaptive_tail(struct ETCP_LINK* link) {
    struct adaptive_path* u = link->adaptive;
    struct bbr_udp_probe* p = &link->bbr->udp;
    enum { QUEUED, FLAT, SPIKE, LOSS, LAST_MISSING, MIXED_ACK, EXPIRED, SWITCH };
    for (unsigned test = QUEUED; test <= SWITCH; test++) {
        etcp_tx_link_reset(link, 0);
        uint64_t start = get_time_us();
        ack_clock_active = 1;
        ack_now_us = start;
        p->baseline_us = link->bbr->min_rtt_us = u->feedback_us = 200000;
        p->step_rate = 156250;
        p->step_cwnd = p->safe_cwnd;
        p->deadline_tb = get_time_tb()+10000;
        u->epoch_tb = p->started_tb;
        u->at_limit = 1;
        u->rise_us = 15000;
        u->rise_tb = get_time_tb();
        u->round = (struct adaptive_round){.need_tx=1, .response_us=200000, .noise_us=300, .span_us=15000,
            .hypothesis_Bps=125000, .min_rtt_us=UINT32_MAX, .queue_us=UINT32_MAX};
        link->tx_link_serial = 16;
        struct adaptive_group g = {0};
        for (unsigned i = 1; i <= 17; i++) {
            if ((test == LOSS && i == 10) || (test == LAST_MISSING && i == 16)) continue;
            uint64_t tx = start + (i == 17 ? 260000 : 8000*i);
            uint64_t rx = start + 100000 + 10000*i;
            if ((test == FLAT || test == SPIKE) && i > 5) rx -= 2000*(i-5);
            if (test == SPIKE && i == 16) rx += 6000;
            if (i == 17) rx = tx+100000;
            uint64_t bytes = 1250*i - (test == LOSS && i > 10 ? 1250 : 0);
            uint64_t id = (uint64_t)i << 16;
            u->history[i] = (struct adaptive_original){id, {.serial=i, .paid=1250*i, .line_bytes=1250}};
            link->forward_feedback_serial = i;
            link->ack_timing = (struct ETCP_ACK_TIMING){.local_send_us=tx, .peer_receive_us=rx, .attempt_id=id};
            ack_now_us = rx + 100000 + (test == EXPIRED && i > 5 ? BBR_RX_HISTORY_US : 0);
            struct bbr_rate_sample s = {.forward_sent_tb=tx/100, .acked_line=1250, .acked_bytes=1000, .data_pending=1,
                .rtt_us=200000, .data_to_ack_us=200000, .rel_tt_us=rx-tx, .rx_point={.time_us=rx, .bytes=bytes}};
            if (test == MIXED_ACK && i == 16) s.rx_point = (struct bbr_rx_point){.time_us=start+360000, .bytes=1250*17};
            adaptive_collect(&g, u, link, &s, 0);
            if (test == MIXED_ACK && i == 16) continue;
            if (i == 17) CHECK(!g.tail && g.acked == 1000 && g.tx.serial == 17);
            etcp_tx_ack_finish(link, &g, 1);
            g = (struct adaptive_group){0};
            if (i == 5) {
                CHECK(u->tail.through == 16 && !p->deadline_tb && p->safe_rate == 123750);
                if (test == SWITCH) {
                    etcp_rs_set_stream_limits(conn, etcp_rs_stream_default());
                    CHECK(!u->tail.through && !u->tail.ceiling_Bps);
                    etcp_rs_set_stream_limits(conn, (struct etcp_rs_limits){0});
                    break;
                }
            }
            if (i > 5) CHECK(!p->draining && !p->deadline_tb && p->safe_rate == 123750 && link->bbr_pacing_rate == 123750);
        }
        if (test == SWITCH) { ack_clock_active = 0; continue; }
        int valid = test == QUEUED || test == LAST_MISSING || test == MIXED_ACK;
        DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Adaptive tail case=%u intervals=%u rise_us=%u margin_us=%u estimate_Bps=%u expected_Bps=%u",
            test, u->tail.round.intervals, u->tail.round.fit.rise_us, u->tail.round.fit.margin_us, u->tail.ceiling_Bps, valid ? 125000 : 0);
        CHECK(!u->tail.through && u->tail.confirmed == valid && u->tail.ceiling_Bps == (valid ? 125000 : 0));
        CHECK(u->round.tx_begin.serial == 17 && !u->round.intervals);
        if (valid) {
            ack_now_us = u->tail.until_us + 1;
            etcp_tx_ack_finish(link, &(struct adaptive_group){.count=1}, 0);
            CHECK(!u->tail.ceiling_Bps);
        }
        ack_clock_active = 0;
    }
    etcp_tx_link_reset(link, 0);
}

// Одинаковые первые 40 мс прямого пути. Затем задержка либо сразу возвращается, либо продолжает расти.
// Контрольный вариант с очередью с самого начала должен затормозить без дополнительного ожидания.
static void udp_adaptive_noise(struct ETCP_LINK* link) {
    struct adaptive_path* u = link->adaptive;
    struct bbr_udp_probe* p = &link->bbr->udp;
    enum { SPIKE, RISE, QUEUED };
    for (unsigned test = SPIKE; test <= QUEUED; test++) {
        etcp_tx_link_reset(link, 0);
        uint64_t start = get_time_us(), deadline = start/100 + 10000;
        ack_clock_active = 1; ack_now_us = start;
        p->baseline_us = link->bbr->min_rtt_us = u->feedback_us = 200000;
        p->step_rate = 140000;
        p->safe_rate = u->from_Bps = 115000;
        p->step_cwnd = p->safe_cwnd;
        p->deadline_tb = deadline;
        u->epoch_tb = p->started_tb;
        u->rise_us = 15000;
        u->rise_tb = start/100;
        u->round = (struct adaptive_round){.need_tx=1, .response_us=200000, .noise_us=3000, .span_us=40000,
            .hypothesis_Bps=p->safe_rate, .min_rtt_us=UINT32_MAX, .queue_us=UINT32_MAX, .weight_pm=1000};
        struct adaptive_decision decision;
        const char* action = NULL;
        // На восьмом интервале рост уже больше джиттера, но после вычета погрешности ещё укладывается в него.
        unsigned last = test == SPIKE ? 6 : test == QUEUED ? 5 : 9;
        for (unsigned i = 0; i <= last; i++) {
            uint32_t delay = test == SPIKE && i == last ? 0 : 400*i;
            struct adaptive_group g = {.count=1, .loaded=900, .acked=900, .delivered=900, .min_rtt_us=200000, .max_rtt_us=200000+delay};
            g.sent_us = start + 8000*i;
            g.tx = (struct adaptive_tx){.serial=i+1, .paid=1000*(i+1), .line_bytes=1000};
            g.end.forward.marks = BBR_FWD_VALID;
            g.end.forward.delay_us = test == QUEUED ? 4000 : 0;
            g.end.rel_tt_us = delay;
            g.end.rx_point = (struct bbr_rx_point){.time_us=g.sent_us+100000+delay, .bytes=g.tx.paid};
            ack_now_us = g.sent_us + 200000 + delay;
            action = adaptive_ack(u, link, &g, &decision);
            if (i >= 5 && i < last) {
                CHECK(action && !strcmp(action, "flow-noise"));
                CHECK(!u->at_limit && p->safe_rate == 115000 && p->deadline_tb == deadline && u->round.brake_pm);
            }
        }
        DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Adaptive slope case=%u action=%s at_limit=%u safe_Bps=%u",
            test, action ? action : "none", u->at_limit, p->safe_rate);
        CHECK(action && !strcmp(action, test == SPIKE ? "flow-rise" : "flow-brake"));
        CHECK(test == SPIKE ? (!u->at_limit && p->safe_rate > 115000) : (u->at_limit && !p->deadline_tb));
        ack_clock_active = 0;
    }
    etcp_tx_link_reset(link, 0);
}

// За 40 мс набежало 2,8 мс прямой задержки. До опоры не дошли, либо очередь осталась, либо подали всю опору.
static void udp_adaptive_low_tx(struct ETCP_LINK* link) {
    struct adaptive_path* u = link->adaptive;
    struct bbr_udp_probe* p = &link->bbr->udp;
    enum { LOW_TX, QUEUED, FULL_TX };
    for (unsigned test = LOW_TX; test <= FULL_TX; test++) {
        etcp_tx_link_reset(link, 0);
        uint64_t start = get_time_us();
        ack_clock_active = 1; ack_now_us = start;
        p->baseline_us = link->bbr->min_rtt_us = u->feedback_us = 20000;
        p->safe_rate = u->from_Bps = 125000;
        p->step_rate = 130000;
        p->step_cwnd = p->safe_cwnd;
        p->deadline_tb = start/100 + 1000;
        u->epoch_tb = p->started_tb;
        u->at_limit = 1;
        u->rise_us = 15000;
        u->rise_tb = start/100;
        u->round = (struct adaptive_round){.need_tx=1, .response_us=20000, .noise_us=1000, .span_us=40000,
            .hypothesis_Bps=p->safe_rate, .min_rtt_us=UINT32_MAX, .queue_us=UINT32_MAX};
        struct adaptive_decision decision;
        const char* action = NULL;
        unsigned bytes = test == FULL_TX ? 1250 : 1000;
        for (unsigned i = 0; i <= 4; i++) {
            struct adaptive_group g = {.count=1, .loaded=900, .acked=900, .delivered=900, .min_rtt_us=20000, .max_rtt_us=20000+700*i};
            g.sent_us = start + 10000*i;
            g.tx = (struct adaptive_tx){.serial=i+1, .paid=bytes*(i+1), .line_bytes=bytes};
            g.end.forward.marks = BBR_FWD_VALID;
            g.end.forward.delay_us = test == QUEUED ? 4000 : 0;
            g.end.rx_point = (struct bbr_rx_point){.time_us=g.sent_us+10000+700*i, .bytes=g.tx.paid};
            ack_now_us = g.sent_us + 20000 + 700*i;
            action = adaptive_ack(u, link, &g, &decision);
        }
        DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Adaptive supply case=%u action=%s safe_Bps=%u", test, action ? action : "none", p->safe_rate);
        CHECK(action && !strcmp(action, test == LOW_TX ? "low-tx" : "delay-limit"));
        CHECK(!p->deadline_tb && (test == LOW_TX ? p->safe_rate == 125000 : p->safe_rate < 125000));
        ack_clock_active = 0;
    }
    etcp_tx_link_reset(link, 0);
}

// Одинаковая прибавка +4% сначала возвращает доставку к известному пределу, затем выводит выше него.
static void udp_adaptive_ceiling(struct ETCP_LINK* link) {
    struct adaptive_path* u = link->adaptive;
    struct bbr_udp_probe* p = &link->bbr->udp;
    for (unsigned expand = 0; expand < 2; expand++) {
        etcp_tx_link_reset(link, 0);
        uint64_t start = get_time_us();
        uint32_t bytes = expand ? 1300 : 1250;
        uint32_t target = bytes*100;
        ack_clock_active = 1;
        p->baseline_us = link->bbr->min_rtt_us = u->feedback_us = 200000;
        p->step_rate = target;
        p->safe_rate = u->from_Bps = target*100/104;
        p->step_cwnd = p->safe_cwnd;
        p->deadline_tb = start/100 + 10000;
        u->epoch_tb = p->started_tb;
        u->at_limit = 1;
        u->tail.ceiling_Bps = 125000;
        u->tail.until_us = start + BBR_RX_HISTORY_US;
        u->rise_us = 15000;
        u->rise_tb = start/100;
        u->round = (struct adaptive_round){.need_tx=1, .response_us=200000, .noise_us=300, .span_us=15000,
            .hypothesis_Bps=p->safe_rate, .min_rtt_us=UINT32_MAX, .queue_us=UINT32_MAX, .weight_pm=1000};
        struct adaptive_decision decision;
        const char* action = NULL;
        for (unsigned i = 1; i <= 5; i++) {
            struct adaptive_group g = {.count=1, .loaded=900, .acked=900, .delivered=900, .min_rtt_us=200000, .max_rtt_us=200000};
            g.sent_us = start + 10000*i;
            g.tx = (struct adaptive_tx){.serial=i, .paid=bytes*i, .line_bytes=bytes};
            g.end.rx_point = (struct bbr_rx_point){.time_us=g.sent_us+100000, .bytes=g.tx.paid};
            ack_now_us = g.sent_us + 200000;
            action = adaptive_ack(u, link, &g, &decision);
        }
        DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Adaptive ceiling target_Bps=%u safe_Bps=%u next_Bps=%u action=%s at_limit=%u",
            target, p->safe_rate, p->step_rate, action ? action : "none", u->at_limit);
        CHECK(action && !strcmp(action, "flow-rise"));
        CHECK(p->safe_rate == target && u->at_limit == !expand);
        CHECK(p->deadline_tb && p->step_rate > target);
        CHECK(expand ? p->step_rate > target*110/100 : p->step_rate == target*104/100);
        ack_clock_active = 0;
    }
    etcp_tx_link_reset(link, 0);
}

// Исходное окно мало для 150 мс. По первым трём DATA открываем его только на ровном пути.
// Порог шума проверяем на реальных метках попыток, без подстановки готовой оценки.
static void udp_adaptive_initial_window(struct ETCP_LINK* link) {
    struct adaptive_path* u = link->adaptive;
    struct bbr_udp_probe* p = &link->bbr->udp;
    uint32_t mss = conn->normalizer->frag_size;
    uint32_t target = conn->max_inflight;
    enum { NORMAL, PARTIAL, NOISY, SPEED };
    etcp_rs_set_stream_limits(conn, etcp_rs_stream_default());
    for (unsigned test = NORMAL; test <= SPEED; test++) {
        if (test == SPEED) etcp_rs_set_stream_limits(conn, (struct etcp_rs_limits){0});
        etcp_tx_link_reset(link, 0);
        uint64_t start = get_time_us();
        ack_clock_active = 1;
        link->bbr->min_rtt_us = 150000;
        uint64_t epoch = p->started_tb;
        // На третьем ACK до полного окна не хватает байта. К четвёртому часть данных уже в ETCP.
        etcp_tx_set_stream_queue(conn, test == PARTIAL ? target - 1 : target);
        for (unsigned i = 0; i < (test == PARTIAL ? 4 : 3); i++) {
            if (i == 3) {
                CHECK(p->started_tb == epoch && u->round.intervals == 2);
                etcp_tx_set_stream_queue(conn, target - 512);
                CHECK(!conn->normalizer->pending);
                conn->normalizer->pending = ll_alloc_lldgram(1024);
                CHECK(conn->normalizer->pending);
                conn->normalizer->pending->len = 1024;
                conn->normalizer->pending_in_ptr = 512;
            }
            struct adaptive_group g = {0};
            struct adaptive_decision decision = {0};
            uint64_t tx = start + i*10000;
            uint32_t delay = 75000 + (i == 2 ? 4000 + (test == NOISY) : 0);
            ack_now_us = tx + delay + 75000;
            link->forward_feedback_serial = i+1;
            link->ack_timing = (struct ETCP_ACK_TIMING){.attempt_id=i+1, .local_send_us=tx, .peer_receive_us=tx+delay,
                .local_ack_us=ack_now_us, .forward_clock_us=delay};
            struct bbr_rate_sample s = {.forward_sent_tb=tx/100, .acked_line=1000, .acked_bytes=900, .rtt_us=delay+75000,
                .rx_point={.time_us=tx+delay, .bytes=1000*(i+1)}};
            adaptive_collect(&g, u, link, &s, 0);
            CHECK(!adaptive_ack(u, link, &g, &decision));
            CHECK(p->safe_rate == 125000 && !p->deadline_tb);
            if (i < 2 || (i == 2 && test != NORMAL)) CHECK(p->safe_cwnd == 4*mss);
        }
        if (test == PARTIAL) {
            CHECK(p->safe_cwnd == target && p->started_tb == get_time_tb() && !u->round.intervals);
            queue_dgram_free(conn->normalizer->pending);
            queue_entry_free(conn->normalizer->pending);
            conn->normalizer->pending = NULL;
            conn->normalizer->pending_in_ptr = 0;
        }
        if (test == NORMAL) {
            CHECK(p->safe_cwnd > 4*mss && p->started_tb == get_time_tb() && !u->round.intervals);
            target = p->safe_cwnd;
            // Даже если ACK шли каждые 2 мс, у пира остаётся право собрать группу за 1/8 RTT.
            u->feedback_us = 150000;
            u->gap_us = 2000;
            u->next.step_pm = 250;
            struct ETCP_TX_ATTEMPT a = {.sent_at_us=ack_now_us, .link_serial=4, .ll.len=mss};
            adaptive_sent(u, link, 1200, &a);
            CHECK(p->deadline_tb == get_time_tb() + (6*18750 + 150000 + 10000)/100);
            ack_now_us += 20000;
            a.sent_at_us = ack_now_us;
            a.link_serial++;
            adaptive_sent(u, link, 1200, &a);
            CHECK(p->deadline_tb == p->started_tb + (6*18750 + 150000 + 10000)/100);
        }
        DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Adaptive initial window case=%u DATA=%u large=%u pace_Bps=%u",
            test, p->safe_cwnd, u->variation.large, p->safe_rate);
        ack_clock_active = 0;
    }
    etcp_tx_link_reset(link, 0);
}

// Обычный видеокадр после паузы. У пяти записей последнего ACK общая граница RX,
// но отдельные времена доставки. Средняя подача за раунд ниже опоры.
static void udp_adaptive_video_burst(struct ETCP_LINK* link) {
    struct adaptive_path* u = link->adaptive;
    struct bbr_udp_probe* p = &link->bbr->udp;
    enum { NORMAL, GAP, SLOW_RX, SLOW_TX, QUEUED, HIGH_RTT, NOISY, COOLDOWN, RECENT_ACK, LIMIT, SPEED };
    etcp_rs_set_stream_limits(conn, etcp_rs_stream_default());
    for (unsigned test = NORMAL; test <= SPEED; test++) {
        if (test == SPEED) etcp_rs_set_stream_limits(conn, (struct etcp_rs_limits){0});
        etcp_tx_link_reset(link, 0);
        uint64_t start = get_time_us();
        ack_clock_active = 1;
        p->baseline_us = link->bbr->min_rtt_us = u->feedback_us = 50000;
        u->epoch_tb = p->started_tb;
        u->round = (struct adaptive_round){.min_rtt_us=UINT32_MAX, .queue_us=UINT32_MAX, .span_us=40000};
        link->data_rtt_us = test == HIGH_RTT ? 55000 : 50000;
        link->data_jitter_valid = 1;
        link->data_jitter_us = test == NOISY ? 4000 : 0;
        u->at_limit = test == LIMIT;
        if (test == COOLDOWN) p->next_tb = start/100 + 3000;
        if (test == RECENT_ACK) u->repeat_ack_us = start;
        struct adaptive_decision decision = {0};
        const char* action = NULL;
        for (unsigned i = 0; i <= 4; i++) {
            struct adaptive_group g = {0};
            unsigned count = i == 4 ? ADAPTIVE_TRAIN_PACKETS : 1;
            uint32_t tx = test == SLOW_TX ? 9000 : 6000;
            uint32_t rx = test == SLOW_RX ? 9000 : 6000;
            for (unsigned j = 0; j < count; j++) {
                link->forward_feedback_serial = i + j + 1 + (test == GAP && j >= 2);
                link->ack_timing.local_send_us = start + i*20000 + j*tx;
                link->ack_timing.peer_receive_us = start + i*20000 + 25000 + j*rx;
                struct bbr_rate_sample s = {.forward_sent_tb=link->ack_timing.local_send_us/100,
                    .acked_line=1000, .acked_bytes=900, .rtt_us=50000, .is_app_limited=1};
                s.forward.marks = BBR_FWD_VALID;
                s.forward.delay_us = test == QUEUED ? 5000 : 0;
                s.rx_point = (struct bbr_rx_point){.bytes=1000*(i+count), .time_us=start+i*20000+25000+(count-1)*rx};
                adaptive_collect(&g, u, link, &s, 0);
            }
            g.tx = (struct adaptive_tx){.serial=link->forward_feedback_serial, .paid=g.end.rx_point.bytes, .line_bytes=1000};
            ack_now_us = g.sent_us + 50000;
            action = adaptive_ack(u, link, &g, &decision);
        }
        DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Adaptive video burst case=%u action=%s peak_Bps=%u safe_Bps=%u",
            test, action ? action : "none", decision.round.peak_Bps, p->safe_rate);
        CHECK(action && !p->deadline_tb && p->safe_rate == (test == NORMAL ? 140625 : 125000));
        if (test == NORMAL) {
            CHECK(!strcmp(action, "series-gain") && decision.round.peak_Bps == 166666);
            CHECK(p->next_tb == get_time_tb() + 500);
        }
        if (test == GAP || test == LIMIT || test == SPEED) CHECK(!decision.round.peak_Bps);
        ack_clock_active = 0;
    }
    etcp_tx_link_reset(link, 0);
}

// На ровном дальнем пути серия занимает четыре дополнительных интервала. Общий счётчик RX
// в пачке ACK не заменяет время прихода отдельных DATA. Следующая проба ещё должна подтвердить темп.
static void udp_adaptive_train(struct ETCP_LINK* link) {
    struct adaptive_path* u = link->adaptive;
    struct bbr_udp_probe* p = &link->bbr->udp;
    uint32_t mss = link->etcp->normalizer->frag_size;
    enum { NORMAL, COMPRESSED, MISSING, SAME_TIME, NARROW, POLICY, TIMEOUT, NOISY, LOCAL };
    for (unsigned test = NORMAL; test <= LOCAL; test++) {
        etcp_tx_link_reset(link, 0);
        uint32_t rtt = test == LOCAL ? 20000 : 200000;
        link->bbr->min_rtt_us = rtt;
        u->variation.count = 32;
        u->variation.changes = test == NOISY ? 20 : 0;
        for (unsigned i = 1; i <= 3; i++) {
            struct adaptive_group g = {.count=1, .acked=900, .delivered=900, .min_rtt_us=rtt, .max_rtt_us=rtt};
            g.sent_us = 20000*i;
            g.tx = (struct adaptive_tx){.serial=i, .paid=1000*i, .line_bytes=1000};
            g.end.rx_point = (struct bbr_rx_point){.time_us=g.sent_us+rtt, .bytes=g.tx.paid};
            etcp_tx_ack_finish(link, &g, 1);
        }
        CHECK((u->next.kind == GROW_TRAIN) == (test != NOISY && test != LOCAL));
        if (test == NOISY || test == LOCAL) continue;
        uint64_t start = get_time_us();
        uint32_t window = link->inflight_lim_bytes;
        struct ETCP_TX_ATTEMPT a = {.sent_at_us=start, .ll.len=mss, .is_app_limited=1, .link_serial=4};
        adaptive_sent(u, link, 1200, &a);
        CHECK(!p->deadline_tb && link->bbr_pacing_rate == 125000);
        a.is_app_limited = 0;
        for (unsigned i = 0; i < ADAPTIVE_TRAIN_PACKETS; i++) {
            a.link_serial = 5+i;
            adaptive_sent(u, link, i == 4 ? 800 : 1200, &a);
            CHECK(p->deadline_tb && p->safe_rate == 125000);
            if (i == 0 && test == POLICY) {
                etcp_rs_set_stream_limits(conn, etcp_rs_stream_default());
                CHECK(!p->deadline_tb && !u->round.train.first && link->bbr_pacing_rate == 125000);
                etcp_rs_set_stream_limits(conn, (struct etcp_rs_limits){0});
                break;
            }
            if (i == 0 && test == TIMEOUT) {
                uint64_t now = get_time_tb();
                CHECK(link->forward_timer && p->deadline_tb > now && p->deadline_tb - now <= 5000);
                test_clock_run_for(ua, (int)(p->deadline_tb - now) + 10);
                CHECK(!p->deadline_tb && link->bbr_pacing_rate == 125000 && link->inflight_lim_bytes == window);
                break;
            }
            CHECK(link->bbr_pacing_rate == (i == 4 ? 125000 : ADAPTIVE_TRAIN_GAIN*125000));
            CHECK(link->inflight_lim_bytes == (i == 4 ? window : window+4*mss));
        }
        if (test == POLICY || test == TIMEOUT) continue;
        struct adaptive_group group = {0};
        for (unsigned i = 0; i < ADAPTIVE_TRAIN_PACKETS; i++) {
            if (test == MISSING && i == 2) continue;
            uint32_t delta = test == NARROW ? 8800 : test == COMPRESSED ? 300 : 1100;
            link->forward_feedback_serial = 5+i;
            link->ack_timing.local_send_us = start + i*(test == COMPRESSED ? 1500 : 600);
            link->ack_timing.peer_receive_us = 1000000 + (test == SAME_TIME ? 0 : delta*i);
            struct bbr_rate_sample sample = {.forward_sent_tb=start/100, .acked_line=i == 4 ? 800 : 1200, .acked_bytes=600};
            sample.rx_point = (struct bbr_rx_point){.bytes=10000, .time_us=1000000+delta*4};
            adaptive_collect(&group, u, link, &sample, 0);
        }
        etcp_tx_ack_finish(link, &group, 1);
        CHECK(!p->deadline_tb && p->safe_rate == 125000 && link->inflight_lim_bytes == window);
        CHECK(u->next.step_pm == (test == NORMAL ? 6680 : test == COMPRESSED ? 5144 : 0));
        CHECK((u->next.kind == GROW_VERIFY_LIMIT) == (test == NORMAL || test == COMPRESSED));
        CHECK(!!u->at_limit == (test == NARROW));
    }
    etcp_tx_link_reset(link, 0);
    DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Adaptive train pacing, grouped ACK, mixed frames, missing DATA, timeout and policy switch PASS");
}

// Настоящее создание UDP-линка без подмены регулятора. Переключение STREAM не должно стирать измеренную полосу.
// На одинаковых границах DATA проверяем, что рост прямой очереди отличим от задержки окна и нехватки данных.
static void udp_adaptive_falling_rate(struct ETCP_LINK* link) {
    enum { FALL, NOISY, NO_PAIR, NO_DEMAND, ROUTE, FLAT, SPEED_GAP, SPEED_QUEUE, WINDOW_FALL, WINDOW_ROUTE, APP_LIMITED };
    struct adaptive_path* u = link->adaptive;
    struct bbr_udp_probe* p = &link->bbr->udp;
    etcp_rs_set_stream_limits(conn, etcp_rs_stream_default());
    for (unsigned test = FALL; test <= APP_LIMITED; test++) {
        if (test == SPEED_GAP) etcp_rs_set_stream_limits(conn, (struct etcp_rs_limits){0});
        etcp_tx_link_reset(link, 0);
        int speed = test >= SPEED_GAP;
        CHECK(u->policy == (speed ? ADAPTIVE_SPEED : ADAPTIVE_LATENCY));
        p->baseline_us = link->bbr->min_rtt_us = u->feedback_us = 50000;
        u->before = u->prior_tx = p->safe_rate;
        u->variation.count = 32;
        u->variation.changes = test == NOISY ? 24 : 0;
        uint32_t floor_us = test == ROUTE ? 50000 : test >= SPEED_QUEUE ? 15000 : test == SPEED_GAP ? 9000 : 0;
        int sparse = test >= WINDOW_FALL;
        uint32_t bytes = sparse ? 1170 : 1250;
        u->at_limit = speed;
        u->queue_us = floor_us;
        u->round.span_us = 0;
        struct adaptive_decision decision;
        const char* action = NULL;
        for (unsigned i = 0; i <= 4; i++) {
            uint32_t q = floor_us + (test == ROUTE || test == FLAT || test == WINDOW_ROUTE ? 0 : (sparse ? 200 : 1000)*i);
            struct adaptive_group g = {.count=1, .loaded=test == NO_DEMAND ? 0 : 900, .acked=900, .delivered=900};
            g.sent_us = 100000 + (test == ROUTE ? 20000 : 10000)*i;
            g.tx = (struct adaptive_tx){.serial=i+1, .paid=bytes*(i+1), .line_bytes=bytes,
                .window_us=test == ROUTE ? 10000*i : test == WINDOW_FALL || test == WINDOW_ROUTE ? 3000*i : 0};
            g.end.rx_point = (struct bbr_rx_point){.time_us=g.sent_us+25000+q, .bytes=g.tx.paid + (test == NO_PAIR ? i*10 : 0)};
            g.end.forward.marks = BBR_FWD_VALID;
            g.end.forward.delay_us = q;
            g.end.rel_tt_us = q;
            g.min_rtt_us = g.max_rtt_us = 50000+q;
            action = adaptive_ack(u, link, &g, &decision);
            if (sparse && action) break; // На ровных метках достаточно двух интервалов.
            CHECK(!!action == (i == 4));
        }
        DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Adaptive falling rate case=%u action=%s safe_Bps=%u step_pm=%u rise_us=%u margin_us=%u",
            test, action, p->safe_rate, u->next.step_pm, decision.round.fit.rise_us, decision.round.fit.margin_us);
        CHECK(!!decision.round.weight_pm == (!speed && test != NOISY));
        CHECK(!strcmp(action, "latency-limit") == (test == FALL));
        CHECK(!strcmp(action, "falling-limit") == (test == SPEED_QUEUE));
        CHECK(!strcmp(action, "window-falling") == (test == WINDOW_FALL));
        if (test == WINDOW_FALL) {
            CHECK(p->safe_rate == 114705*99/100 && !u->test_window && !u->next.step_pm);
        } else if (test == FALL || test == SPEED_QUEUE) {
            CHECK(p->safe_rate == 113636*(speed ? 99 : 98)/100);
            CHECK(u->at_limit && !p->deadline_tb && p->next_tb && !u->next.step_pm);
        } else CHECK(p->safe_rate == 125000);
        if (test == ROUTE || test == WINDOW_ROUTE) CHECK(!strcmp(action, "check-baseline"));
        if (test == NO_DEMAND) CHECK(!u->next.step_pm);
    }
    etcp_tx_link_reset(link, 0);
}

// Время RX отделяет рост прямой очереди от опоздания ACK. Старое ограничение окна не переносим на новое.
static void udp_adaptive_supply(struct ETCP_LINK* link) {
    struct adaptive_path* u = link->adaptive;
    struct bbr_udp_probe* p = &link->bbr->udp;
    uint32_t mss = link->etcp->normalizer->frag_size;
    enum { OLD_WINDOW, VIDEO_WINDOW, FULL_WINDOW, LONG_RTT, RESTORED, FORWARD, BACKWARD };
    for (unsigned test = OLD_WINDOW; test <= BACKWARD; test++) {
        etcp_tx_link_reset(link, 0);
        uint64_t start = get_time_us();
        ack_clock_active = 1; ack_now_us = start;
        int window = test <= LONG_RTT;
        if (test == VIDEO_WINDOW) u->policy = ADAPTIVE_LATENCY;
        uint32_t rtt = test == LONG_RTT ? 70000 : 50000;
        p->baseline_us = link->bbr->min_rtt_us = u->feedback_us = 50000;
        p->safe_rate = 125000;
        u->before = u->prior_tx = test == RESTORED ? 100000 : p->safe_rate;
        u->at_limit = test == RESTORED;
        if (!window) {
            p->step_rate = 150000;
            p->step_cwnd = p->safe_cwnd;
            p->deadline_tb = start/100 + 10000;
        }
        u->epoch_tb = p->started_tb;
        u->round = (struct adaptive_round){.span_us=32000, .min_rtt_us=UINT32_MAX, .queue_us=UINT32_MAX};
        struct adaptive_decision decision;
        const char* action = NULL;
        for (unsigned i = 0; i <= 4; i++) {
            uint32_t delay = window ? 0 : (test == RESTORED ? 1600 : 600)*i;
            uint32_t bytes = window ? 800 : 1200;
            struct adaptive_group g = {.count=1, .loaded=bytes, .acked=bytes, .delivered=bytes, .min_rtt_us=rtt, .max_rtt_us=rtt+delay};
            g.sent_us = start + 8000*i;
            g.tx = (struct adaptive_tx){.serial=i+1, .paid=bytes*(i+1), .line_bytes=bytes,
                .window_bytes=(test == OLD_WINDOW || test == VIDEO_WINDOW ? 4 : 8)*mss, .window_us=window ? 2000*i : 0};
            g.end.forward.marks = BBR_FWD_VALID;
            g.end.forward.delay_us = test == BACKWARD ? 0 : delay;
            g.end.rx_point = (struct bbr_rx_point){.time_us=g.sent_us+25000+g.end.forward.delay_us, .bytes=g.tx.paid};
            ack_now_us = g.sent_us + rtt + delay;
            action = adaptive_ack(u, link, &g, &decision);
            CHECK(!!action == (i == 4));
        }
        DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Adaptive supply case=%u action=%s TX=%u RX=%u safe_Bps=%u limit=%u window=%u test=%u",
            test, action, decision.sample.tx, decision.sample.rx, p->safe_rate, u->at_limit, p->safe_cwnd, u->test_window);
        if (test == LONG_RTT) {
            CHECK(!strcmp(action, "check-baseline") && p->baseline_us == 50000);
            CHECK(u->candidate_us == rtt && u->round.span_us == rtt && !u->round.quick);
        } else if (window) {
            CHECK(p->safe_cwnd == 8*mss && decision.sample.window_us == 8000);
            CHECK(!strcmp(action, test == OLD_WINDOW ? "plan-rise" : "plan-window"));
            CHECK(!!u->test_window == (test != OLD_WINDOW));
        } else if (test == RESTORED) CHECK(u->at_limit && p->safe_rate == 125000 && !u->next.step_pm);
        else {
            CHECK(p->safe_rate == decision.sample.rx && u->at_limit == (test == FORWARD));
            CHECK(u->next.step_pm && (test == FORWARD ? u->next.step_pm <= 80 : u->next.step_pm > 80));
        }
        ack_clock_active = 0;
    }
    etcp_tx_link_reset(link, 0);
}

enum window_supply { WINDOW_IDLE, WINDOW_LIMITED, WINDOW_NOISY, WINDOW_UNBLOCKED, WINDOW_SLOW_RX, WINDOW_QUEUED, WINDOW_BOTTLENECK };

// Один раунд свежих исходных DATA. При задержке ACK часы приёма DATA продолжают идти в темпе TX.
static const char* window_round(struct ETCP_LINK* link, unsigned round, uint32_t rtt, uint32_t spacing, enum window_supply supply) {
    uint64_t start = ack_now_us + 100;
    struct adaptive_decision d;
    for (unsigned i = 0; i <= 4; i++) {
        unsigned serial = 10*round + i + 1;
        uint64_t sent = start + i*(uint64_t)spacing;
        uint32_t delay = supply == WINDOW_NOISY && i ? 1383201 : rtt;
        int limited = supply == WINDOW_LIMITED || supply == WINDOW_SLOW_RX;
        struct adaptive_group g = {.count=1, .loaded=supply == WINDOW_IDLE ? 0 : 1084, .acked=1084, .delivered=1084,
            .limited=limited, .min_rtt_us=delay, .max_rtt_us=delay, .feedback_us=delay, .sent_us=sent};
        g.tx = (struct adaptive_tx){.serial=serial, .paid=1254*serial, .line_bytes=1254, .window_bytes=link->inflight_lim_bytes,
            .window_us=limited ? (uint64_t)i*spacing*9/10 : 0};
        g.end.forward.marks = BBR_FWD_VALID;
        if (supply == WINDOW_QUEUED || supply == WINDOW_BOTTLENECK) g.end.forward.delay_us = 18000;
        g.end.rx_point = (struct bbr_rx_point){.time_us=sent+100, .bytes=g.tx.paid};
        if (supply == WINDOW_SLOW_RX) g.end.rx_point.time_us += i*spacing/2;
        if (supply == WINDOW_BOTTLENECK) g.end.rx_point.time_us += i*spacing/8;
        ack_now_us = sent+delay;
        const char* action = adaptive_ack(link->adaptive, link, &g, &d);
        if (action) return action;
    }
    DEBUG_ERROR(DEBUG_CATEGORY_DEBUG, "No window decision round=%u rtt=%u spacing=%u", round, rtt, spacing);
    return "incomplete";
}

// Новый путь n11 → n17. Исходный RTT уже включает очередь, приложение отправляет редкие DATA.
static void udp_adaptive_queued_start(struct ETCP_LINK* link) {
    struct bbr_udp_probe* p = &link->bbr->udp;
    for (unsigned video = 0; video < 2; ++video) {
        etcp_tx_link_reset(link, 0);
        ack_now_us = get_time_us();
        ack_clock_active = 1;
        link->adaptive->policy = video ? ADAPTIVE_LATENCY : ADAPTIVE_SPEED;
        link->bbr->min_rtt_us = 831534;
        uint32_t prior = p->safe_cwnd;
        for (unsigned round = 0; round < 3; round++) {
            const char* action = window_round(link, round, 831534, 300000, WINDOW_IDLE);
            DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "window start video=%u action=%s base_us=%u prior=%u accepted=%u",
                video, action, p->baseline_us, prior, p->safe_cwnd);
            CHECK(!strcmp(action, "no-demand") && p->baseline_us == 831534);
            CHECK(p->safe_cwnd <= prior && link->inflight_lim_bytes <= prior);
        }
        // n17 → n11. Приложение уже подаёт DATA, но окно их не задерживало, RTT различается вдвое.
        link->data_jitter_valid = 1;
        link->data_jitter_us = 262132;
        const char* action = window_round(link, 3, 649425, 330000, WINDOW_NOISY);
        DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "window noisy video=%u action=%s prior=%u accepted=%u", video, action, prior, p->safe_cwnd);
        CHECK(!strcmp(action, "low-delivery") && p->safe_cwnd <= prior && link->inflight_lim_bytes <= prior);
        ack_clock_active = 0;
    }
    etcp_tx_link_reset(link, 0);
}

// После паузы одинаковый низкий RX при разных причинах. Темп сохраняем только при ожидании окна и ровном RX.
static void udp_adaptive_window_recovery(struct ETCP_LINK* link) {
    struct adaptive_path* u = link->adaptive;
    struct bbr_udp_probe* p = &link->bbr->udp;
    const enum window_supply cases[] = {WINDOW_LIMITED, WINDOW_UNBLOCKED, WINDOW_SLOW_RX};
    for (unsigned i = 0; i < sizeof(cases)/sizeof(cases[0]); ++i) {
        etcp_tx_link_reset(link, 0);
        ack_now_us = get_time_us();
        ack_clock_active = 1;
        p->safe_rate = 120000;
        link->bbr->min_rtt_us = p->baseline_us = 13000;
        u->stall_us = ack_now_us-1;
        u->credit = p->safe_cwnd;
        const char* action = window_round(link, 0, 661000, 170000, cases[i]);
        DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "window recovery case=%u action=%s TX=%u RX=%u pace=%u",
            i, action, u->prior_tx, u->before, p->safe_rate);
        CHECK(!strcmp(action, "recovery") && !u->stall_us);
        CHECK(p->safe_rate == (cases[i] == WINDOW_LIMITED ? 120000 : 8000));
        CHECK(link->inflight_lim_bytes <= 4*link->etcp->normalizer->frag_size);
        ack_clock_active = 0;
    }
    // После снятия паузы ACK темп вернулся, но запас сверх BDP удерживает постоянную очередь (11.1).
    for (unsigned queued = 0; queued <= 1; queued++) {
        etcp_tx_link_reset(link, 0);
        ack_now_us = get_time_us();
        ack_clock_active = 1;
        link->bbr->min_rtt_us = p->baseline_us = 40000;
        u->policy = ADAPTIVE_LATENCY;
        u->before = u->prior_tx = p->safe_rate = 125400;
        u->queue_us = queued ? 18000 : 0;
        u->extra = 2*link->etcp->normalizer->frag_size;
        p->safe_cwnd = 8*link->etcp->normalizer->frag_size;
        const char* action = window_round(link, 0, queued ? 58000 : 40000, 10000, queued ? WINDOW_QUEUED : WINDOW_UNBLOCKED);
        DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Adaptive restored window queued=%u action=%s extra_B=%u safe=%u", queued, action, u->extra, p->safe_rate);
        CHECK(p->safe_rate == 125400 && (u->extra == 0) == queued);
        if (queued) {
            // С дополнительным окном TX достиг опоры, но выросла только задержка.
            struct ETCP_TX_ATTEMPT a = {.sent_at_us=ack_now_us, .link_serial=11, .ll.len=1084};
            u->next = (struct adaptive_growth){0};
            u->test_window = p->safe_cwnd + 1084;
            adaptive_sent(u, link, 1254, &a);
            CHECK(p->deadline_tb && p->step_rate == p->safe_rate);
            action = window_round(link, 1, 58000, 10000, WINDOW_BOTTLENECK);
            DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Adaptive window bottleneck action=%s TX=%u RX=%u safe=%u",
                action, u->prior_tx, u->before, p->safe_rate);
            CHECK(!strcmp(action, "latency-limit") && p->safe_rate <= u->before && u->before < 125400);
        }
        ack_clock_active = 0;
    }
    etcp_tx_link_reset(link, 0);
}

// Случай n03 → n05. Нагрузка на обратном пути сдвинула ACK на сотни мс при прежнем темпе DATA.
static void udp_adaptive_window_proof(struct ETCP_LINK* link) {
    struct adaptive_path* u = link->adaptive;
    struct bbr_udp_probe* p = &link->bbr->udp;
    uint32_t mss = link->etcp->normalizer->frag_size;
    enum { GAIN, FLAT, IDLE, SHORTER, EXPIRED };
    for (unsigned mode = GAIN; mode <= EXPIRED; mode++) {
        etcp_tx_link_reset(link, 0);
        ack_now_us = get_time_us();
        ack_clock_active = 1;
        link->bbr->line_overhead = 170;
        link->bbr->min_rtt_us = p->baseline_us = 209;
        u->feedback_us = 209;
        u->before = u->prior_tx = 11479;
        p->safe_rate = 465000;
        p->safe_cwnd = 3*mss;
        link->data_jitter_valid = 1;
        link->data_jitter_us = 52699;
        CHECK(!strcmp(window_round(link, 0, 544617, 150000, WINDOW_LIMITED), "check-baseline"));
        link->data_jitter_us = 93517;
        CHECK(!strcmp(window_round(link, 1, 635271, 220000, WINDOW_LIMITED), "plan-window"));
        uint32_t probe = u->test_window, prior = p->safe_cwnd;
        CHECK(u->test_us == 635271 && probe > prior && probe <= 2*prior);
        struct ETCP_TX_ATTEMPT a = {.sent_at_us=ack_now_us, .link_serial=21, .ll.len=mss};
        adaptive_sent(u, link, 1254, &a);
        CHECK(p->deadline_tb && p->step_rate == p->safe_rate && link->inflight_lim_bytes == probe);
        // Запоздалый оригинал с высоким RTT не должен подтвердить новую пробу.
        struct adaptive_group stale = {0};
        struct bbr_rate_sample old = {.forward_sent_tb=p->started_tb-1, .acked_bytes=mss, .rtt_us=700000,
            .rx_point={.time_us=ack_now_us, .bytes=25080}};
        adaptive_collect(&stale, u, link, &old, 1);
        CHECK(!stale.acked && !stale.end.rx_point.time_us);
        if (mode == EXPIRED) {
            uint32_t cwnd, rate;
            ack_now_us = p->deadline_tb*100;
            CHECK(adaptive_expire(link->bbr, &cwnd, &rate) && cwnd == prior && rate == p->safe_rate);
        } else {
            link->data_jitter_us = 15669;
            uint32_t rtt = mode == SHORTER ? 100000 : 730658;
            const char* action = window_round(link, 2, rtt, mode == FLAT ? 220000 : 116650, mode == IDLE ? WINDOW_IDLE : WINDOW_LIMITED);
            if (mode == SHORTER) CHECK(!u->window_rtt_us);
            DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "window proof mode=%u action=%s base_us=209->%u prior=%u tested=%u accepted=%u rx=%u",
                mode, action, p->baseline_us, prior, probe, p->safe_cwnd, u->before);
            CHECK(!strcmp(action, mode == GAIN ? "window-accepted" : "window-rejected"));
            CHECK(link->inflight_lim_bytes == (mode == GAIN ? probe : prior));
        }
        CHECK(p->baseline_us == 209 && !p->deadline_tb);
        // Ни тихий раунд, ни изменение джиттера не должны заново открыть расчётное окно большого RTT.
        CHECK(!strcmp(window_round(link, 3, 780000, 200000, WINDOW_IDLE), "no-demand"));
        CHECK(link->inflight_lim_bytes <= (mode == GAIN ? probe : prior));
        if (mode == GAIN) {
            CHECK(u->window_rtt_us == 635271);
            // Даже новая проба темпа имеет ограниченное окно. Быстрый ACK закрывает лишнее место до конца раунда.
            u->next = (struct adaptive_growth){.step_pm=100};
            a.sent_at_us = ack_now_us;
            a.link_serial = 41;
            adaptive_sent(u, link, 1254, &a);
            CHECK(p->deadline_tb && p->step_rate > p->safe_rate && p->step_cwnd > probe && p->step_cwnd <= 2*probe);
            struct adaptive_group quick = {.count=1, .acked=mss, .min_rtt_us=209, .max_rtt_us=209, .feedback_us=209};
            struct adaptive_decision d;
            ack_now_us += 209;
            CHECK(!adaptive_ack(u, link, &quick, &d) && !u->window_rtt_us);
            CHECK(p->safe_cwnd <= prior && link->inflight_lim_bytes < probe);
        }
        ack_clock_active = 0;
    }
    etcp_tx_link_reset(link, 0);
}

static void udp_adaptive_controller(void) {
    setup();
    struct ETCP_SOCKET udp = {.mtu=1280};
    udp.links_queue = queue_new(ua, 16, offsetof(struct link_queue_entry, key), LINK_ADDR_KEY_SIZE, "adaptive_udp");
    CHECK(udp.links_queue);
    struct sockaddr_storage remote = {.ss_family=AF_INET};
    struct ETCP_LINK* link = etcp_link_new(conn, &udp, &remote, 1);
    CHECK(link && link->adaptive && !link->bbr->bootstrap_active);
    struct adaptive_path* u = link->adaptive;
    struct bbr_udp_probe* p = &link->bbr->udp;
    uint32_t mss = conn->normalizer->frag_size;
    CHECK(u->policy == ADAPTIVE_SPEED && u->model == MODEL_AUTO);
    CHECK(link->inflight_lim_bytes == 4*mss && link->bbr_pacing_rate == 125000);
    CHECK(bbr_diagnostic_phase(link->bbr) == BBR_DIAG_CRUISE);

    udp_adaptive_tail(link);
    udp_adaptive_ceiling(link);
    udp_adaptive_noise(link);
    udp_adaptive_low_tx(link);
    udp_adaptive_supply(link);
    udp_adaptive_queued_start(link);
    udp_adaptive_window_proof(link);
    udp_adaptive_window_recovery(link);
    udp_adaptive_falling_rate(link);
    udp_adaptive_train(link);
    udp_adaptive_initial_window(link);
    udp_adaptive_video_burst(link);
    // С первым полным кадром за 20 мс темп не меняется. За 2 мс уже подтверждены 500 КБ/с.
    struct adaptive_decision decision;
    struct adaptive_group g = {.count=1, .acked=900, .delivered=900, .min_rtt_us=20000, .max_rtt_us=20000};
    g.end.acked_line = 1000;
    link->bbr->min_rtt_us = g.end.rtt_us = 20000;
    CHECK(!adaptive_ack(u, link, &g, &decision) && link->bbr_pacing_rate == 125000);
    link->bbr->min_rtt_us = g.min_rtt_us = g.max_rtt_us = g.end.rtt_us = 2000;
    CHECK(!adaptive_ack(u, link, &g, &decision) && link->bbr_pacing_rate == 500000);
    u->feedback_us = 2000;
    link->bbr->min_rtt_us = g.min_rtt_us = g.max_rtt_us = g.end.rtt_us = 500;
    CHECK(!adaptive_ack(u, link, &g, &decision) && link->bbr_pacing_rate == 500000);

    p->safe_rate = 12500; p->safe_cwnd = 2*mss;
    p->step_rate = 25000; p->step_cwnd = 3*mss;
    p->deadline_tb = get_time_tb() + 10000;
    etcp_tx_apply_bbr_step(link, p->step_cwnd, p->step_rate, link->bbr->diag_seq);
    CHECK(link->forward_timer && link->bbr_pacing_rate == 25000 && link->inflight_lim_bytes == 3*mss);
    etcp_rs_set_stream_limits(conn, etcp_rs_stream_default());
    CHECK(u->policy == ADAPTIVE_LATENCY && !p->deadline_tb && !link->forward_timer);
    CHECK(link->bbr_pacing_rate == 12500 && link->inflight_lim_bytes == 2*mss);
    etcp_rs_set_budget(conn, (struct etcp_rs_budget){.limited=1});
    CHECK(u->policy == ADAPTIVE_LATENCY);
    udp_adaptive_samples(link);
    udp_adaptive_prior_ack(link);
    udp_adaptive_release(link);
    udp_adaptive_recovery_pair(link);
    udp_adaptive_burst_drain(link);
    udp_adaptive_recovery(link);
    // После переноса последнего повтора на другой путь проверка ещё в полёте. ACK разрешён, новая DATA ждёт.
    a->link_status = b->link_status = 0;
    link->initialized = link->link_status = link->tx_stalled = 1;
    link->tx_stalled_since_us = u->stall_us = get_time_us();
    u->check_us = u->stall_us + 10000;
    link->inflight_packets = 1;
    link->inflight_bytes = 100;
    CHECK(!etcp_loadbalancer_select_link(conn, 100, NULL));
    CHECK(etcp_loadbalancer_select_link(conn, 0, NULL) == link);
    link->inflight_packets = link->inflight_bytes = 0;
    enqueue(100);
    // Даже при позднем возврате send ответ пира мог уже прийти. Оборот начинается до вызова транспорта.
    struct ETCP_DGRAM* pkt = etcp_request_pkt(conn);
    CHECK(pkt && pkt->link == link && pkt->payload_len == 100 && pkt->attempt);
    struct ETCP_TX_ATTEMPT* attempt = pkt->attempt;
    CHECK(!attempt->sent_at_us);
    uint64_t submitted = get_time_us();
    ack_now_us = submitted;
    ack_clock_active = 1;
    mock_send_delay_us = 500;
    conn->tx_running = 1;
    CHECK(etcp_loadbalancer_send(pkt) >= 0);
    conn->tx_running = 0;
    CHECK(!u->check_us && ack_now_us == submitted + mock_send_delay_us && attempt->sent_at_us == submitted);
    DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Adaptive UDP send took %u us, confirmed TX timestamp precedes transport return", mock_send_delay_us);
    mock_send_delay_us = ack_clock_active = 0;
    check_accounting();
    ack_all();
    link->initialized = link->link_status = 0;
    a->link_status = b->link_status = 1;
    u->check_us = u->paid = 1;
    u->history[1].id = 42;
    etcp_tx_link_reset(link, 0);
    CHECK(u->policy == ADAPTIVE_LATENCY && !u->stall_us && !u->check_us && !u->paid && !u->history[1].id);
    CHECK(link->inflight_lim_bytes == 4*mss && link->bbr_pacing_rate == 125000);
    etcp_rs_set_stream_limits(conn, (struct etcp_rs_limits){0});
    CHECK(u->policy == ADAPTIVE_SPEED);
    DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Adaptive UDP startup window=%u pace=%u STREAM switch, probe rollback and reset PASS",
        link->inflight_lim_bytes, link->bbr_pacing_rate);
    etcp_link_close(link);
    CHECK(!udp.links_queue->count);
    queue_free(udp.links_queue);
    teardown();
}

/* Размер STCP-кадра 65535 не является размером DATA-фрагмента и не задаёт начальное окно. */
static void tcp_initial_window(void) {
    setup();
    struct ETCP_LINK* link = etcp_link_new(conn, NULL, NULL, 1); CHECK(link && link->is_tcp && !link->adaptive);
    DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "STCP initial window: frame=%u DATA_MSS=%u window=%u", link->mtu,
        conn->normalizer->frag_size, link->inflight_lim_bytes);
    CHECK(link->inflight_lim_bytes == BBR_BOOTSTRAP_CWND_BYTES && link->bbr_pacing_rate == BBR_BOOTSTRAP_BYTES_PER_SEC);
    CHECK(link->bbr->init_cwnd == BBR_CWND_MIN_TARGET);
    conn->max_inflight = 32000;
    etcp_tx_link_reset(link, 0);
    CHECK(link->inflight_lim_bytes == 32000 && link->bbr_pacing_rate == BBR_BOOTSTRAP_BYTES_PER_SEC);
    CHECK(link->bbr->bootstrap_active && link->bbr->min_rtt_us == UINT32_MAX);
    teardown();
}

static void enable_models(void) {
    for (struct ETCP_LINK* link = conn->links; link; link = link->next) {
        link->bbr = u_calloc(1, sizeof(*link->bbr)); CHECK(link->bbr);
        bbr_init(link->bbr); link->bbr->link_id = link->local_link_id;
    }
}

// Три близкие DATA. При молчании ждём третьего срока, а явный GAP и ACK обрабатываем сразу.
static void grouped_data_rto(void) {
    enum { TOGETHER, ACK_FIRST, GAP_FIRST, LAST, TWO, DISTANT, ACTIVE, OVERTAKEN, SPEED, RETRY, FLOOR, SHORT };
    for (unsigned test = TOGETHER; test <= SHORT; test++) {
        setup(); enable_models(); b->link_status = 0;
        a->data_rtt_us = test == SHORT ? 50000 : 150000;
        if (test == FLOOR) a->single_path_rto_min_us = 100000;
        ack_clock_active = 1;
        ack_now_us = UINT64_C(5000000000);
        unsigned count = test == LAST ? 1 : test == TWO ? 2 : 3;
        for (unsigned i = 0; i < count; i++) {
            if (i) ack_now_us += i == 1 ? 4000 : test == DISTANT ? 17000 : 15000;
            fill(a, 1, 100);
        }
        CHECK(!adaptive_init(a));
        struct adaptive_path* u = a->adaptive;
        u->policy = test == SPEED ? ADAPTIVE_SPEED : ADAPTIVE_LATENCY;
        struct ETCP_TX_ATTEMPT* first = (struct ETCP_TX_ATTEMPT*)a->attempts->head;
        uint64_t serial = first->link_serial;
        if (test == RETRY) first->is_retry = 1;
        if (test == OVERTAKEN) u->order.highest = serial + 1;
        u->gap_us = 5000;
        u->jitter_us = 1000;
        uint64_t due = a->retrans_deadline_us;
        u->answer_us = due - (test == ACTIVE ? 3000 : 40000);
        ack_now_us = due;
        CHECK(captured_rto_callback && a->retrans_timer);
        uasync_cancel_timeout(ua, a->retrans_timer);
        captured_rto_callback(a);
        DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Grouped DATA RTO test=%u pending=%u expired=%llu due_us=%llu next_us=%llu",
            test, a->inflight_packets, (unsigned long long)conn->diagnostic_rtos, (unsigned long long)due,
            (unsigned long long)a->retrans_deadline_us);
        if (test <= GAP_FIRST) {
            CHECK(a->retrans_timer && a->retrans_deadline_us == due+19000 && !conn->diagnostic_rtos && !a->queued_retries);
            unsigned allocated = ua->timer_alloc_count;
            ack_now_us += 5000;
            etcp_tx_update_rto(a);
            CHECK(a->retrans_deadline_us == due+19000 && ua->timer_alloc_count == allocated);
            if (test == TOGETHER) {
                ack_now_us = a->retrans_deadline_us;
                uasync_cancel_timeout(ua, a->retrans_timer);
                captured_rto_callback(a);
                CHECK(a->tx_stalled && conn->diagnostic_rtos == 3 && a->queued_retries == 3 && !a->inflight_packets);
            } else if (test == ACK_FIRST) {
                ack(1);
                CHECK(!a->queued_retries && a->inflight_packets == 2 && !conn->diagnostic_rtos);
            } else {
                etcp_tx_gap(a, serial, (uint8_t[]){1}, 1);
                CHECK(a->queued_retries == 1 && !a->retry_due_us && conn->diagnostic_fast_losses == 1);
            }
        } else CHECK(conn->diagnostic_rtos == 1 && a->queued_retries == 1 && !a->tx_stalled);
        for (unsigned seq = test == ACK_FIRST ? 2 : 1; seq <= count; seq++) ack(seq);
        CHECK(!a->retrans_timer && !a->queued_retries && !conn->unacked_bytes);
        teardown();
    }
}

/* На границе RTO порядок событий меняет пригодность замера, но DATA подтверждается ровно один раз. */
static void ack_on_rto_deadline(void) {
    for (unsigned timer_first = 0; timer_first <= 1; timer_first++) {
        setup(); enable_models(); b->link_status = 0;
        a->data_rtt_us = 20000; a->rtt_last = 200;
        ack_now_us = get_time_us(); ack_clock_active = 1;
        fill(a, 1, 1000);
        const struct INFLIGHT_PACKET* packet = (struct INFLIGHT_PACKET*)conn->input_wait_ack->head;
        uint32_t seq = packet->seq;
        uint64_t id = packet->last_attempt_id;
        CHECK(captured_rto_callback && a->retrans_timer && a->retrans_deadline_us > ack_now_us);
        ack_now_us = a->retrans_deadline_us;
        if (timer_first) {
            // Снять настоящий таймер перед синхронным вызовом, как делает очередь uasync.
            uasync_cancel_timeout(ua, a->retrans_timer);
            captured_rto_callback(a);
            CHECK(!a->retrans_timer && conn->input_send_q->count == 1 && conn->unacked_bytes == 1000);
        }
        etcp_tx_ack(a, seq, id, 0, 0, 0);
        etcp_tx_ack(a, seq, id, 0, 0, 0);
        CHECK(!a->retrans_timer && !a->inflight_packets && !conn->unacked_bytes && !conn->input_send_q->count);
        CHECK(conn->diagnostic_acked_bytes == 1000 && conn->ack_packets_count == 1 && !sends);
        CHECK(conn->diagnostic_rtos == timer_first && bbr_calls == 1-timer_first);
        DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "ACK at deadline first=%s delivered=1000 rtos=%u bbr_samples=%u",
            timer_first ? "RTO" : "ACK", timer_first, (unsigned)bbr_calls);
        teardown();
    }
}

/* Последний пакет без новых DATA. После серии RTO шейпер остаётся единственной причиной пробуждения. */
static void stalled_tail_wakeup(void) {
    for (unsigned late_ack = 0; late_ack <= 1; late_ack++) {
        setup(); b->link_status = 0;
        fill(a, 1, 100);
        const struct INFLIGHT_PACKET* tail = (struct INFLIGHT_PACKET*)conn->input_wait_ack->head;
        uint32_t seq = tail->seq;
        uint64_t original = tail->last_attempt_id;
        wait_sends(ETCP_TX_STALL_THRESHOLD-1);
        a->shaper_timer = uasync_set_timeout(ua, 1000, a, shaper_ready, "test_stalled_tail");
        CHECK(a->shaper_timer);
        test_clock_run_for(ua, 200);
        CHECK(a->tx_stalled && !a->inflight_packets && !a->retrans_timer && conn->input_send_q->count == 1);
        CHECK(conn->diagnostic_rtos == ETCP_TX_STALL_THRESHOLD && conn->unacked_bytes == 100);
        if (late_ack) {
            etcp_tx_ack(a, seq, original, 0, 0, 0);
            test_clock_run_for(ua, 1000);
            CHECK(!a->shaper_timer && sends == ETCP_TX_STALL_THRESHOLD-1);
        } else {
            wait_sends(ETCP_TX_STALL_THRESHOLD);
            CHECK(!a->shaper_timer && last_sent_link == a && last_sent_payload && a->inflight_packets == 1);
            ack(seq);
            CHECK(!a->tx_stalled);
        }
        CHECK(conn->diagnostic_acked_bytes == 100 && !conn->unacked_bytes && !conn->input_send_q->count);
        DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Stalled tail seq=%u late_original=%u retries=%u delivered=100", seq, late_ack, sends);
        teardown();
    }
}

/* Скачок RTT не уничтожает попытку до прихода ACK; уже назначенный ранний таймер проверяет новый RTO. */
static void rto_path_rtt_growth(void) {
    const struct { uint16_t ka_rtt_tb; unsigned wait_tb; } cases[] = {{1000, 1000}, {20000, 15000}};
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        setup(); enable_models(); b->link_status = 0;
        a->data_rtt_us = 20000; a->rtt_last = 200;
        fill(a,1,1000);
        struct INFLIGHT_PACKET* packet = (struct INFLIGHT_PACKET*)conn->input_wait_ack->head;
        uint32_t seq = packet->seq; uint64_t id = packet->last_attempt_id;
        a->rtt_last = cases[i].ka_rtt_tb;
        test_clock_run_for(ua,cases[i].wait_tb);
        DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "RTO after path RTT growth: DATA_us=%u KA_us=%u RTO_us=%u attempts=%u retries=%u stalled=%u",
            a->data_rtt_us,a->rtt_last*100,etcp_tx_rto_us(a),a->inflight_packets,conn->retransmissions_count,a->tx_stalled);
        CHECK(queue_find_data_by_index(a->attempts,&id) && !conn->retransmissions_count && !a->tx_stalled);
        etcp_tx_ack(a,seq,id,0,0,0);
        CHECK(a->data_rtt_us > 20000 && bbr_calls == 1 && last_sample.rtt_us >= cases[i].wait_tb * 100);
        CHECK(a->acked_packets == 1 && !a->inflight_bytes && !conn->unacked_bytes);
        teardown();
    }
}

/* Timestamp сокращает срок без DATA/ACK; проверяем OOM и close из уведомления RTT внутри RX. */
static void rto_timestamp_rearm(void) {
    for (unsigned mode = 0; mode < 3; mode++) {
        setup(); b->link_status = 0; a->data_rtt_us = 20000; a->rtt_last = 1000;
        ack_now_us = get_time_us(); ack_clock_active = 1;
        fill(a,1,1000);
        uint64_t old_deadline = a->retrans_deadline_us;
        CHECK(old_deadline == ack_now_us+123000);
        struct ETCP_DGRAM* pkt = memory_pool_alloc(inst.pkt_pool); CHECK(pkt);
        pkt->link = a; pkt->data_len = 5; memset(pkt->data,0,5); pkt->data[0] = ETCP_SECTION_TIMESTAMP;
        uint16_t ret = get_current_timestamp()-200;
        pkt->data[1] = ret; pkt->data[2] = ret>>8;
        fail_rto_timer = mode == 1; close_rtt_callback = mode == 2;
        etcp_conn_input(pkt);
        if (mode) CHECK(conn->close_requested && !conn->callbacks_running && !fail_rto_timer && !close_rtt_callback);
        else {
            DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Timestamp RTO rearm: RTO_us=%u old_deadline=%llu new_deadline=%llu expected=%llu",
                etcp_tx_rto_us(a),(unsigned long long)old_deadline,(unsigned long long)a->retrans_deadline_us,
                (unsigned long long)(ack_now_us+27000));
            CHECK(a->rtt_last == 200 && a->retrans_deadline_us == ack_now_us+27000);
            CHECK(!a->acked_packets && !bbr_calls && a->inflight_packets == 1);
        }
        teardown();
    }
}

static void receive_till(struct ETCP_LINK* link, uint32_t till, int query) {
    struct ETCP_DGRAM* pkt = memory_pool_alloc(inst.pkt_pool); CHECK(pkt);
    pkt->link = link; pkt->data_len = ETCP_ACK_BASE_SIZE + query;
    memset(pkt->data, 0, pkt->data_len); pkt->data[0] = ETCP_SECTION_ACK;
    for (unsigned i = 0; i < 4; i++) pkt->data[2 + i] = till >> (8 * i);
    if (query) pkt->data[ETCP_ACK_BASE_SIZE] = ETCP_SECTION_ACK_REQUEST;
    etcp_conn_input(pkt); check_accounting();
}

/* Дождаться настоящего RTO без запуска повторной отправки. Дальше у пути нет ни попыток, ни таймеров. */
static void expire_tail(unsigned count) {
    setup(); b->link_status = 0;
    fill(a, count, 100);
    conn->initialized = 0; test_clock_run_for(ua, 150); conn->initialized = 1;
    CHECK(a->queued_retries == count && !a->inflight_packets && !a->retrans_timer && !conn->tx_token && !sends);
    check_accounting();
}

/* Только таймер пути может возобновить передачу. Отказ send и занятый шейпер сохраняют обычную семантику. */
static void deferred_tail_wakeup(void) {
    for (unsigned mode = 0; mode < 3; mode++) {
        expire_tail(1);
        uint64_t due = get_time_us() + 20000;
        etcp_tx_defer_retries(a, due);
        CHECK(a->retrans_timer && a->retrans_deadline_us == due && !request());
        uint64_t allocated = ua->timer_alloc_count;
        test_clock_run_for(ua, 50);
        CHECK(!sends && !conn->tx_token && ua->timer_alloc_count == allocated);
        if (mode == 1) fail_send = 1;
        if (mode == 2) {
            a->shaper_timer = uasync_set_timeout(ua, 500, a, shaper_ready, "test_deferred_shaper");
            CHECK(a->shaper_timer);
            test_clock_run_for(ua, 250);
            CHECK(!sends && !a->retry_due_us && !a->retrans_timer && a->shaper_timer && !conn->tx_token);
        }
        wait_sends(1);
        CHECK(get_time_us() >= due && !a->retry_due_us && last_sent_link == a && last_sent_payload == 100);
        if (mode == 1) {
            CHECK(!a->inflight_packets && !a->retrans_timer && a->queued_retries == 1 && conn->tx_token);
            wait_sends(2);
        }
        CHECK(a->inflight_packets == 1 && !a->queued_retries && conn->diagnostic_retries == 1);
        ack(1);
        CHECK(!a->retrans_timer && !conn->unacked_bytes && conn->diagnostic_acked_bytes == 100);
        DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Deferred tail delivered after 20ms gate, attempts=%u send_error=%d shaper=%d",
            sends, mode == 1, mode == 2);
        teardown();
    }
}

/* Порядок ACK и таймера в одном такте не влияет на логическую доставку. Проверяем также ACK_TILL и дубли. */
static void deferred_tail_ack(void) {
    for (unsigned timer_first = 0; timer_first <= 1; timer_first++) {
        expire_tail(2);
        ack_now_us = get_time_us(); ack_clock_active = 1;
        uint64_t due = ack_now_us + 20000;
        etcp_tx_defer_retries(a, due);
        CHECK(captured_rto_callback && a->retrans_timer);
        void* timer = a->retrans_timer;
        for (unsigned i = 0; i < 5; i++) {
            ack_now_us += 3000;
            receive_till(a, 1, 0);
            etcp_tx_defer_retries(a, ack_now_us + 20000);
            CHECK(a->queued_retries == 1 && a->retry_due_us == due && a->retrans_timer == timer && !request());
        }
        ack_now_us = due;
        if (timer_first) {
            uasync_cancel_timeout(ua, a->retrans_timer);
            captured_rto_callback(a);
            CHECK(!a->retry_due_us && !a->retrans_timer && a->queued_retries == 1);
        }
        ack(2);
        CHECK(!a->retry_due_us && !a->retrans_timer && !a->retrans_deadline_us && !a->queued_retries);
        ack_clock_active = 0; test_clock_run_for(ua, 250);
        CHECK(!sends && conn->diagnostic_acked_bytes == 200 && conn->diagnostic_rtos == 2);
        teardown();
    }
}

/* При совместном ожидании RTO новой DATA и допуска старой срабатывает ближайший срок. */
static void deferred_retry_and_rto(void) {
    expire_tail(1);
    ack_now_us = get_time_us(); ack_clock_active = 1;
    uint64_t due = ack_now_us + 40000;
    etcp_tx_defer_retries(a, due);
    fill(a, 1, 100);
    CHECK(a->retry_due_us == due && a->retrans_deadline_us == ack_now_us + 10000);
    ack_now_us = a->retrans_deadline_us;
    uasync_cancel_timeout(ua, a->retrans_timer); captured_rto_callback(a);
    CHECK(a->queued_retries == 2 && !a->inflight_packets && a->retrans_deadline_us == due);
    CHECK(etcp_tx_queue_ack(a, 99, etcp_tx_attempt_id(99, 1)) == 0);
    mature_acks(a);
    struct ETCP_DGRAM* pkt = request(); CHECK(pkt && pkt->link == a && !pkt->payload_len);
    memory_pool_free(inst.pkt_pool, pkt);
    fill(a, 1, 100);
    etcp_tx_defer_retries(a, ack_now_us + 5000);
    CHECK(a->retrans_deadline_us == ack_now_us + 5000);
    ack_now_us = a->retrans_deadline_us;
    uasync_cancel_timeout(ua, a->retrans_timer); captured_rto_callback(a);
    CHECK(!a->retry_due_us && a->retrans_deadline_us == ack_now_us + 5000 && a->inflight_packets == 1);
    CHECK(a->queued_retries == 2 && conn->diagnostic_rtos == 2);
    ack(1); ack(2); ack(3); teardown();
}

/* Задержка одного пути не блокирует запасной и не переносится на новое поколение пути или сессии. */
static void deferred_retry_lifecycle(void) {
    expire_tail(1);
    etcp_tx_defer_retries(a, get_time_us() + 100000);
    b->link_status = 1;
    struct ETCP_DGRAM* pkt = request(); CHECK(pkt && pkt->link == b && pkt->payload_len == 100);
    memory_pool_free(inst.pkt_pool, pkt);
    CHECK(!a->retry_due_us && !a->retrans_timer && !a->queued_retries && b->inflight_packets == 1);
    ack_all(); teardown();

    expire_tail(1);
    etcp_tx_defer_retries(a, get_time_us() + 100000);
    etcp_tx_link_reset(a, 1);
    CHECK(!a->retry_due_us && !a->retrans_timer && a->queued_retries == 1 && conn->tx_token);
    wait_sends(1); ack_all(); teardown();

    expire_tail(1);
    etcp_tx_defer_retries(a, get_time_us() + 100000);
    etcp_conn_reset(conn);
    CHECK(!a->retry_due_us && !a->retrans_timer && !a->queued_retries && !conn->unacked_bytes);
    teardown();

    expire_tail(1);
    etcp_tx_defer_retries(a, get_time_us() + 100000);
    b->link_status = 1;
    etcp_link_close(a); a = NULL;
    wait_sends(1); CHECK(last_sent_link == b); ack_all(); teardown();

    expire_tail(1);
    fail_rto_timer = 1;
    etcp_tx_defer_retries(a, get_time_us() + 100000);
    CHECK(conn->close_requested && !fail_rto_timer && !a->retrans_timer && !a->retrans_deadline_us);
    teardown();
}

/* Адресный запрос ждёт слота и pacing. Срочный ACK на соседнем пути выходит раньше. */
static void deferred_retry_probe(void) {
    expire_tail(1);
    ack_now_us = get_time_us(); ack_clock_active = 1;
    a->retry_probe = 1;
    etcp_tx_defer_retries(a, ack_now_us + 5000);
    CHECK(!request());
    ack_now_us += 5000;
    uasync_cancel_timeout(ua, a->retrans_timer); captured_rto_callback(a);
    a->shaper_timer = uasync_set_timeout(ua, 500, a, shaper_ready, "test_probe_pacing");
    CHECK(a->shaper_timer && !request());
    uasync_cancel_timeout(ua, a->shaper_timer); a->shaper_timer = NULL;
    b->link_status = b->ack_reply_pending = 1;
    b->inflight_lim_bytes = 1;
    struct ETCP_DGRAM* pkt = request();
    CHECK(pkt && pkt->link == b && !pkt->ack_request && !pkt->retry_probe && a->retry_probe);
    memory_pool_free(inst.pkt_pool, pkt);
    pkt = etcp_request_pkt(conn);
    CHECK(pkt && pkt->link == a && pkt->retry_probe && pkt->ack_request && !pkt->attempt);
    etcp_tx_complete(pkt, 0); memory_pool_free(inst.pkt_pool, pkt);
    CHECK(a->retry_probe && !a->inflight_packets && a->queued_retries == 1);
    pkt = request();
    CHECK(pkt && pkt->link == a && pkt->retry_probe && pkt->ack_request && !pkt->payload_len);
    CHECK(pkt->data[ETCP_ACK_BASE_SIZE] == ETCP_SECTION_ACK_REQUEST);
    memory_pool_free(inst.pkt_pool, pkt);
    CHECK(!a->retry_probe && a->queued_retries == 1 && !conn->diagnostic_retries);
    a->retry_probe = 1;
    etcp_tx_defer_retries(a, ack_now_us + 10000);
    receive_till(a, 0, 0);
    CHECK(a->retry_probe && a->retry_due_us && conn->unacked_bytes == 100);
    receive_till(a, 1, 0);
    CHECK(!a->retry_probe && !a->retry_due_us && !a->retrans_timer && !conn->unacked_bytes);
    teardown();
}

static void test_write_le(uint8_t* dest, uint64_t value, unsigned bytes) {
    for (unsigned i = 0; i < bytes; i++) dest[i] = value >> (8 * i);
}

static uint64_t test_serial(unsigned generation, unsigned slot, uint32_t number) {
    return ((uint64_t)generation << 40) | ((uint64_t)slot << 32) | number;
}

static void receive_serial(struct ETCP_LINK* link, uint32_t seq, uint64_t id, uint64_t serial) {
    struct ETCP_DGRAM* pkt = memory_pool_alloc(inst.pkt_pool); CHECK(pkt);
    pkt->link = link; pkt->data_len = ETCP_PAYLOAD_HEADER_SIZE + 1;
    memset(pkt->data, 0, pkt->data_len); pkt->data[0] = ETCP_SECTION_PAYLOAD;
    test_write_le(pkt->data + 1, seq, 4); test_write_le(pkt->data + 5, id, 2); test_write_le(pkt->data + 7, serial, 8);
    pkt->data[ETCP_PAYLOAD_HEADER_SIZE] = 0x5a;
    etcp_conn_input(pkt);
}

static void receive_fragment(struct ETCP_LINK* link, uint32_t seq, uint64_t id) {
    receive_serial(link, seq, id, test_serial(1, link->remote_link_id, link->rx_order.highest + 1));
}

/* Повтор обходит ещё UP-канал, даже если у него меньше inflight; общий RR не определяет курсор пакета. */
static void retry_rotation(void) {
    setup(); fill(a, 1, 100); fill(b, 1, 1000); b->data_rtt_us = 1000000;
    conn->initialized = 0; test_clock_run_for(ua, 120); conn->initialized = 1;
    CHECK(a->link_status && b->link_status && !a->inflight_bytes && b->inflight_bytes == 1000);
    conn->last_rr_link = b;
    struct ETCP_DGRAM* pkt = request(); CHECK(pkt && pkt->link == b);
    memory_pool_free(inst.pkt_pool, pkt); ack_all(); teardown();

    setup();
    struct ETCP_LINK* c = u_calloc(1, sizeof(*c)); CHECK(c);
    c->etcp = conn; c->local_link_id = 3; c->initialized = c->link_status = 1;
    c->mtu = 1280; c->remote_addr.ss_family = AF_INET; c->rtt_last = 1; c->inflight_lim_bytes = 65536;
    CHECK(etcp_tx_link_init(c) == 0); b->next = c;
    fill(a, 1, 100);
    struct ETCP_LINK* expected[] = {b, c, a};
    for (unsigned i = 0; i < 3; i++) {
        conn->initialized = 0; test_clock_run_for(ua, 120); conn->initialized = 1;
        conn->last_rr_link = expected[i]; // посторонний выбор/ACK меняет общий RR, но не порядок повторов
        pkt = request(); CHECK(pkt && pkt->link == expected[i]);
        DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Retry rotation: step=%u selected=%u", i, pkt->link->local_link_id);
        memory_pool_free(inst.pkt_pool, pkt);
    }
    ack_all(); teardown();
}

/* Готовый прежний путь не обходит занятую UP-альтернативу; ждём её события без новой попытки/RTO. */
static void retry_waits_for_alternative(void) {
    setup(); fill(a, 1, 100);
    conn->initialized = 0; test_clock_run_for(ua, 120); conn->initialized = 1;
    struct INFLIGHT_PACKET* packet = (struct INFLIGHT_PACKET*)conn->input_send_q->head;
    CHECK(packet && packet->last_link == a && !packet->active_attempts && packet->attempt_count == 1);
    b->shaper_timer = uasync_set_timeout(ua, 300, b, shaper_ready, "test_retry_alternative"); CHECK(b->shaper_timer);
    DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Retry must wait: seq=%u previous=%u ready=1 alternative=%u pacing_blocked=1",
        packet->seq, a->local_link_id, b->local_link_id);
    CHECK(!request());
    uint64_t allocated = ua->timer_alloc_count;
    test_clock_run_for(ua, 5);
    CHECK(!sends && packet->attempt_count == 1 && !packet->active_attempts && !a->retrans_timer && !b->retrans_timer);
    CHECK(packet->state == INFLIGHT_STATE_WAIT_SEND && packet->last_link == a && ua->timer_alloc_count == allocated);
    CHECK(etcp_tx_queue_ack(a, 99, etcp_tx_attempt_id(99, 1)) == 0);
    mature_acks(a);
    struct ETCP_DGRAM* pkt = request(); CHECK(pkt && pkt->link == a && !pkt->payload_len && !pkt->attempt);
    memory_pool_free(inst.pkt_pool, pkt);
    a->burst_active = 1; a->burst_count = 1;
    pkt = request(); CHECK(pkt && pkt->link == a && pkt->burst_packet && !pkt->payload_len && !pkt->attempt);
    memory_pool_free(inst.pkt_pool, pkt);
    CHECK(packet->last_link == a && packet->attempt_count == 1 && !packet->active_attempts);
    wait_sends(1); CHECK(last_sent_link == b && packet->last_link == b && packet->attempt_count == 2);
    DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Retry resumed: seq=%u selected=%u attempts=%u", packet->seq, b->local_link_id, packet->attempt_count);
    ack_all(); teardown();

    setup(); fill(a, 1, 100); fill(b, 1, 100); b->data_rtt_us = 1000000; b->inflight_lim_bytes = 100;
    conn->initialized = 0; test_clock_run_for(ua, 120); conn->initialized = 1;
    packet = (struct INFLIGHT_PACKET*)conn->input_send_q->head;
    CHECK(packet && packet->last_link == a && !request());
    CHECK(a->inflight_bytes == 0 && b->inflight_bytes == 100 && !packet->active_attempts && packet->attempt_count == 1);
    ack(2); wait_sends(1); CHECK(last_sent_link == b && packet->last_link == b);
    ack_all(); teardown();
}

/* Потеря последней альтернативы будит отправителя; поздний ACK убирает ожидающий повтор. */
static void retry_alternative_lifecycle(void) {
    setup(); fill(a, 1, 100); b->inflight_lim_bytes = 1;
    conn->initialized = 0; test_clock_run_for(ua, 120); conn->initialized = 1;
    CHECK(!request() && !conn->tx_token);
    b->link_status = 0; etcp_on_link_down(conn, b);
    CHECK(conn->tx_token); uasync_drain_immediate(ua);
    CHECK(sends == 1 && last_sent_link == a); ack_all(); teardown();

    setup(); fill(a, 1, 100); b->inflight_lim_bytes = 1;
    conn->initialized = 0; test_clock_run_for(ua, 120); conn->initialized = 1;
    CHECK(!request());
    etcp_link_close(b); b = NULL;
    uasync_drain_immediate(ua); CHECK(sends == 1 && last_sent_link == a && conn->links == a && !a->next);
    ack_all(); teardown();

    setup(); fill(a, 1, 100);
    conn->initialized = 0; test_clock_run_for(ua, 120); conn->initialized = 1;
    struct INFLIGHT_PACKET* packet = (struct INFLIGHT_PACKET*)conn->input_send_q->head;
    CHECK(packet); uint32_t seq = packet->seq; uint64_t old_id = packet->last_attempt_id;
    b->shaper_timer = uasync_set_timeout(ua, 300, b, shaper_ready, "test_retry_late_ack"); CHECK(b->shaper_timer);
    CHECK(!request()); etcp_tx_ack(a, seq, old_id, 0, 0, 0);
    test_clock_run_for(ua, 40); CHECK(!sends && !conn->unacked_bytes && !conn->active_attempts && !conn->input_send_q->count);
    teardown();

    setup(); fill(a, 1, 100);
    conn->initialized = 0; test_clock_run_for(ua, 120); conn->initialized = 1;
    b->initialized = 0;
    struct ETCP_DGRAM* pkt = request(); CHECK(pkt && pkt->link == a);
    memory_pool_free(inst.pkt_pool, pkt); ack_all(); teardown();
}

/* Заблокированный повтор не держит следующие DATA; среди готовых пакетов повтор имеет приоритет. */
static void send_queue_scan(void) {
    setup(); fill(a, 1, 100);
    conn->initialized = 0; test_clock_run_for(ua, 120); conn->initialized = 1;
    struct INFLIGHT_PACKET* blocked = (struct INFLIGHT_PACKET*)conn->input_send_q->head; CHECK(blocked);
    b->inflight_lim_bytes = 1;
    struct INFLIGHT_PACKET* fresh = enqueue(80);
    struct ETCP_DGRAM* pkt = request();
    DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Send scan: blocked=%u fresh=%u selected=%u", blocked->seq, fresh->seq,
        pkt && pkt->attempt ? pkt->attempt->seq : fresh->last_link ? fresh->seq : 0);
    CHECK(pkt && pkt->link == a && fresh->state == INFLIGHT_STATE_WAIT_ACK && blocked->state == INFLIGHT_STATE_WAIT_SEND);
    CHECK(blocked->attempt_count == 1 && !blocked->active_attempts);
    memory_pool_free(inst.pkt_pool, pkt); ack_all(); teardown();

    setup(); fill(a, 1, 100); fill(b, 1, 100);
    a->data_rtt_us = 10000; b->data_rtt_us = 20000;
    conn->initialized = 0; test_clock_run_for(ua, 400); conn->initialized = 1;
    blocked = (struct INFLIGHT_PACKET*)queue_find_data_by_index(conn->input_send_q, &(uint32_t){1});
    struct INFLIGHT_PACKET* later = (struct INFLIGHT_PACKET*)queue_find_data_by_index(conn->input_send_q, &(uint32_t){2});
    CHECK(blocked && later && conn->input_send_q->head == &blocked->ll);
    b->inflight_lim_bytes = 1;
    pkt = request(); CHECK(pkt && pkt->link == a && later->last_link == a && blocked->state == INFLIGHT_STATE_WAIT_SEND);
    memory_pool_free(inst.pkt_pool, pkt); ack_all(); teardown();

    setup(); fill(a, 1, 100); fresh = enqueue(80);
    conn->initialized = 0; test_clock_run_for(ua, 120); conn->initialized = 1;
    CHECK(conn->input_send_q->head == &fresh->ll);
    pkt = request(); CHECK(pkt && pkt->link == b && fresh->state == INFLIGHT_STATE_WAIT_SEND);
    memory_pool_free(inst.pkt_pool, pkt);
    pkt = request(); CHECK(pkt && fresh->state == INFLIGHT_STATE_WAIT_ACK);
    memory_pool_free(inst.pkt_pool, pkt); ack_all(); teardown();

    setup(); fill(a, 1, 100);
    conn->initialized = 0; test_clock_run_for(ua, 120); conn->initialized = 1;
    fresh = enqueue(80); a->burst_active = 1; a->burst_count = 1;
    pkt = request(); CHECK(pkt && pkt->link == a && pkt->burst_packet && !pkt->payload_len);
    memory_pool_free(inst.pkt_pool, pkt); CHECK(fresh->state == INFLIGHT_STATE_WAIT_SEND);
    pkt = request(); CHECK(pkt && pkt->link == b && fresh->state == INFLIGHT_STATE_WAIT_SEND);
    memory_pool_free(inst.pkt_pool, pkt);
    pkt = request(); CHECK(pkt && fresh->state == INFLIGHT_STATE_WAIT_ACK);
    memory_pool_free(inst.pkt_pool, pkt); ack_all(); teardown();

    setup(); fill(a, 256, 100);
    conn->initialized = 0; test_clock_run_for(ua, 120); conn->initialized = 1;
    b->inflight_lim_bytes = 1; fresh = enqueue(80);
    uint64_t started = get_time_us(); pkt = request();
    DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Send scan: blocked_prefix=256 elapsed_us=%llu", (unsigned long long)(get_time_us() - started));
    CHECK(pkt && pkt->link == a && fresh->state == INFLIGHT_STATE_WAIT_ACK && conn->input_send_q->count == 256);
    memory_pool_free(inst.pkt_pool, pkt); ack_all(); teardown();
}

static void queued_input_fragment(unsigned len) {
    struct ETCP_FRAGMENT* fragment = (struct ETCP_FRAGMENT*)queue_entry_new_from_pool(conn->io_pool); CHECK(fragment);
    fragment->ll.dgram = memory_pool_alloc(inst.data_pool); CHECK(fragment->ll.dgram);
    fragment->ll.dgram_pool = inst.data_pool; fragment->ll.len = len; memset(fragment->ll.dgram, 0x5a, len);
    conn->input_queue->callback_suspended = 1;
    CHECK(queue_data_put(conn->input_queue, &fragment->ll) == 0);
}

/* Полностью заблокированная send_q не мешает подгрузке, но общий лимит и смена эпохи сохраняются. */
static void send_queue_input_admission(void) {
    setup(); fill(a, 1, 100);
    conn->initialized = 0; test_clock_run_for(ua, 120); conn->initialized = 1;
    b->inflight_lim_bytes = 1; queued_input_fragment(80);
    CHECK(conn->input_queue->count == 1 && conn->input_send_q->count == 1);
    struct ETCP_DGRAM* pkt = request(); CHECK(pkt && pkt->link == a && pkt->payload_len == 80);
    CHECK(!conn->input_queue->count && conn->input_send_q->count == 1 && conn->input_wait_ack->count == 1);
    memory_pool_free(inst.pkt_pool, pkt); ack_all(); teardown();

    setup(); fill(a, 1, 100);
    conn->initialized = 0; test_clock_run_for(ua, 120); conn->initialized = 1;
    b->inflight_lim_bytes = 1; conn->optimal_inflight = 100; queued_input_fragment(80);
    CHECK(!request() && conn->input_queue->count == 1 && conn->next_tx_id == 2 && conn->unacked_bytes == 100);
    ack(1); pkt = request(); CHECK(pkt && pkt->payload_len == 80 && !conn->input_queue->count);
    memory_pool_free(inst.pkt_pool, pkt); ack_all(); teardown();

    setup(); fill(a, 1, 100);
    conn->initialized = 0; test_clock_run_for(ua, 120); conn->initialized = 1;
    b->inflight_lim_bytes = 1; queued_input_fragment(80); fail_tx_inflight = 1;
    uint32_t reset = conn->reset_count;
    CHECK(!request() && !fail_tx_inflight && conn->reset_count != reset && conn->reinit_pending);
    CHECK(!conn->unacked_bytes && !conn->active_attempts && !conn->input_send_q->count && !conn->input_queue->count);
    teardown();

    // Спрос есть и при полном окне, и при остатке меньше фрагмента, и после уменьшения окна.
    const uint32_t limits[] = {4250, 4000, 3750};
    for (unsigned i = 0; i < sizeof(limits)/sizeof(*limits); i++) {
        setup(); b->link_status = 0; b->inflight_lim_bytes = 0; a->inflight_lim_bytes = 4250;
        etcp_conn_on_inflight_lim_changed(conn); enable_models(); fill(a, 4, 1000);
        a->inflight_lim_bytes = limits[i]; etcp_conn_on_inflight_lim_changed(conn);
        queued_input_fragment(1000);
        CHECK(!request() && !conn->input_send_q->count && conn->input_queue->count == 1);
        DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Admission window pressure: flight=%u window=%u fragment=1000 limited=%u",
            a->inflight_bytes, conn->optimal_inflight, a->cwnd_limited);
        CHECK(conn->unacked_bytes == 4000 && a->inflight_bytes == 4000 && a->cwnd_limited);
        ack(1); CHECK(bbr_calls == 1 && saw_cwnd_limited);
        ack_all(); teardown();
    }
}

static struct ETCP_LINK* add_test_link(uint8_t id) {
    struct ETCP_LINK* link = u_calloc(1, sizeof(*link)); CHECK(link);
    link->etcp = conn; link->local_link_id = id; link->initialized = link->link_status = 1;
    link->mtu = 1280; link->remote_addr.ss_family = AF_INET; link->rtt_last = 1; link->inflight_lim_bytes = 65536;
    CHECK(etcp_tx_link_init(link) == 0);
    struct ETCP_LINK* tail = conn->links;
    while (tail->next) tail = tail->next;
    tail->next = link; etcp_conn_on_inflight_lim_changed(conn);
    return link;
}

/* Не возвращаемся в B после B->C, пока не опробован A; неудавшийся send не расходует новый обход. */
static void retry_full_round_history(void) {
    setup(); struct ETCP_LINK* c = add_test_link(255);
    fill(b, 1, 100);
    struct INFLIGHT_PACKET* packet = (struct INFLIGHT_PACKET*)conn->input_wait_ack->head; CHECK(packet);
    conn->initialized = 0; test_clock_run_for(ua, 120); conn->initialized = 1;
    struct ETCP_DGRAM* pkt = request(); CHECK(pkt && pkt->link == c); memory_pool_free(inst.pkt_pool, pkt);
    CHECK(etcp_packet_link_used(packet, b->local_link_id) && etcp_packet_link_used(packet, c->local_link_id));
    conn->initialized = 0; test_clock_run_for(ua, 120); conn->initialized = 1;
    a->inflight_lim_bytes = 1;
    uint8_t history[ETCP_LINK_HISTORY_BYTES]; memcpy(history, packet->used_links, sizeof(history));
    struct ETCP_LINK* previous_rr = conn->last_rr_link;
    for (unsigned i = 0; i < 3; i++) CHECK(!request());
    CHECK(packet->attempt_count == 2 && !memcmp(history, packet->used_links, sizeof(history)) && conn->last_rr_link == previous_rr);
    struct INFLIGHT_PACKET* fresh = enqueue(80); uint32_t fresh_seq = fresh->seq;
    pkt = request(); CHECK(pkt && fresh->state == INFLIGHT_STATE_WAIT_ACK && packet->state == INFLIGHT_STATE_WAIT_SEND);
    memory_pool_free(inst.pkt_pool, pkt); ack(fresh_seq);
    etcp_link_update_inflight_lim(a, 100);
    pkt = request(); CHECK(pkt && pkt->link == a); memory_pool_free(inst.pkt_pool, pkt);
    CHECK(etcp_packet_link_used(packet, a->local_link_id) && etcp_packet_link_used(packet, b->local_link_id));
    CHECK(etcp_packet_link_used(packet, c->local_link_id));
    conn->initialized = 0; test_clock_run_for(ua, 120); conn->initialized = 1;
    memcpy(history, packet->used_links, sizeof(history)); previous_rr = conn->last_rr_link;
    pkt = etcp_request_pkt(conn); CHECK(pkt && pkt->link == b);
    etcp_tx_complete(pkt, 0); memory_pool_free(inst.pkt_pool, pkt);
    CHECK(!memcmp(history, packet->used_links, sizeof(history)) && conn->last_rr_link == previous_rr);
    pkt = request(); CHECK(pkt && pkt->link == b); memory_pool_free(inst.pkt_pool, pkt);
    CHECK(etcp_packet_link_used(packet, b->local_link_id) && !etcp_packet_link_used(packet, a->local_link_id));
    CHECK(!etcp_packet_link_used(packet, c->local_link_id));
    ack_all(); teardown();
}

struct reused_slot { uint8_t id; struct ETCP_LINK* replacement; };
static void recreate_link_from_close(struct ETCP_CONN* owner, struct ETCP_LINK* link, int old_state, int old_status, void* arg) {
    (void)old_state; (void)old_status;
    struct reused_slot* slot = arg;
    if (owner != conn || !link->closing || link->local_link_id != slot->id || slot->replacement) return;
    conn->last_assigned_link_id = slot->id - 1;
    int id = etcp_find_free_local_link_id(conn); CHECK(id == slot->id);
    slot->replacement = add_test_link((uint8_t)id);
}

/* Callback удаления вправе немедленно создать новый линк с тем же wire ID; история старого слота уже снята. */
static void retry_history_slot_reuse(void) {
    setup(); struct ETCP_LINK* c = add_test_link(255);
    fill(b, 1, 100);
    struct INFLIGHT_PACKET* packet = (struct INFLIGHT_PACKET*)conn->input_wait_ack->head; CHECK(packet);
    conn->initialized = 0; test_clock_run_for(ua, 120); conn->initialized = 1;
    struct ETCP_DGRAM* pkt = request(); CHECK(pkt && pkt->link == c); memory_pool_free(inst.pkt_pool, pkt);
    struct reused_slot slot = {.id=b->local_link_id};
    etcp_add_link_status_cbk(&inst, recreate_link_from_close, &slot);
    etcp_link_close(b); b = NULL;
    etcp_remove_link_status_cbk(&inst, recreate_link_from_close, &slot);
    CHECK(slot.replacement && packet->last_link == c && !etcp_packet_link_used(packet, slot.id));
    CHECK(etcp_packet_link_used(packet, c->local_link_id));
    conn->initialized = 0; test_clock_run_for(ua, 120); conn->initialized = 1;
    pkt = request(); CHECK(pkt && pkt->link == slot.replacement); memory_pool_free(inst.pkt_pool, pkt);
    CHECK(etcp_packet_link_used(packet, slot.id) && !etcp_packet_link_used(packet, a->local_link_id));
    ack_all(); teardown();
}

/* Три потери могут быть обнаружены одним вызовом таймера; старые ACK не доказывают восстановление. */
static void fast_stall_progress(void) {
    setup(); fill(a, 2, 100);
    conn->initialized = 0; test_clock_run_for(ua, 120); conn->initialized = 1;
    CHECK(a->data_rto_streak == 2 && !a->tx_stalled);
    etcp_ack_recv(conn, 1); etcp_ack_recv(conn, 2);
    fill(a, 1, 100);
    conn->initialized = 0; test_clock_run_for(ua, 120); conn->initialized = 1;
    CHECK(a->data_rto_streak == ETCP_TX_STALL_THRESHOLD && a->tx_stalled && a->tx_stalled_since_us);
    struct INFLIGHT_PACKET* packet = (struct INFLIGHT_PACKET*)conn->input_send_q->head; CHECK(packet);
    etcp_tx_ack(a, packet->seq, packet->last_attempt_id, 0, 0, 0);
    CHECK(a->tx_stalled && !conn->unacked_bytes);
    packet = enqueue(100); uint32_t seq = packet->seq;
    b->link_status = 0;
    struct ETCP_DGRAM* pkt = request(); CHECK(pkt && pkt->link == a); memory_pool_free(inst.pkt_pool, pkt);
    uint64_t id = packet->last_attempt_id;
    etcp_tx_ack(b, seq, id, 0, 0, 0); CHECK(a->tx_stalled && a->inflight_bytes == 100);
    etcp_tx_ack(a, seq, id, 0, 0, 0); CHECK(!a->tx_stalled && !a->data_rto_streak && !a->inflight_bytes);
    b->link_status = 1; teardown();

    setup(); b->link_status = 0; a->data_rtt_us = 100000;
    fill(a, 3, 100); conn->initialized = 0; test_clock_run_for(ua, 300); conn->initialized = 1;
    fill(a, 1, 100);
    packet = (struct INFLIGHT_PACKET*)queue_find_data_by_index(conn->input_wait_ack, &(uint32_t){4}); CHECK(packet);
    id = packet->last_attempt_id;
    conn->initialized = 0; test_clock_run_for(ua, 1000); conn->initialized = 1;
    CHECK(a->tx_stalled && a->attempts->count == 1 && last_attempt(packet)->sent_at_us < a->tx_stalled_since_us);
    etcp_tx_ack(a, 4, id, 0, 0, 0); CHECK(a->tx_stalled && a->data_rto_streak == ETCP_TX_STALL_THRESHOLD);
    for (seq = 1; seq <= 3; seq++) etcp_ack_recv(conn, seq);
    packet = enqueue(100); pkt = request(); CHECK(pkt); memory_pool_free(inst.pkt_pool, pkt);
    ack(packet->seq); CHECK(!a->tx_stalled && !a->data_rto_streak); teardown();
}

static void receive_path_control(struct ETCP_LINK* link, uint8_t section, uint64_t id) {
    struct ETCP_DGRAM* pkt = memory_pool_alloc(inst.pkt_pool); CHECK(pkt);
    pkt->link = link; pkt->data_len = ETCP_ACK_BASE_SIZE + ETCP_PATH_SECTION_SIZE;
    memset(pkt->data, 0, pkt->data_len); pkt->data[0] = ETCP_SECTION_ACK;
    pkt->data[ETCP_ACK_BASE_SIZE] = section;
    test_write_le(pkt->data + ETCP_ACK_BASE_SIZE + 1, id, 8);
    etcp_conn_input(pkt); check_accounting();
}

// Одна серия таймаутов создаёт только подозрение. Эхо разрешает одну принятую отправку.
// Чужое, старое и повторное эхо, ACK_TILL и отказ send не должны подменить физическую доставку.
static void path_check_lifecycle(void) {
    setup(); enable_models();
    ack_clock_active = 1; ack_now_us = UINT64_C(5000000000);
    fill(a, 3, 100);
    CHECK(!adaptive_init(a));
    ack_now_us = a->retrans_deadline_us;
    uasync_cancel_timeout(ua, a->retrans_timer); captured_rto_callback(a);
    CHECK(a->path_check.since_us && !a->tx_stalled && !a->adaptive->rto_backoff_us && a->queued_retries == 3);
    struct ETCP_DGRAM* pkt = etcp_request_pkt(conn);
    CHECK(pkt && pkt->link == a && pkt->path_check && !pkt->attempt);
    uint64_t rejected = pkt->path_check;
    etcp_tx_complete(pkt, 0); memory_pool_free(inst.pkt_pool, pkt);
    CHECK(!a->path_check.id && !a->retrans_timer);
    pkt = request(); CHECK(pkt && pkt->link == a && pkt->path_check && pkt->path_check != rejected);
    uint64_t id = pkt->path_check;
    memory_pool_free(inst.pkt_pool, pkt);
    CHECK(a->path_check.id == id && a->retrans_timer);
    receive_path_control(a, ETCP_SECTION_PATH_ECHO, rejected);
    receive_path_control(b, ETCP_SECTION_PATH_ECHO, id);
    receive_till(a, 3, 0);
    CHECK(!conn->unacked_bytes && a->path_check.id == id && !a->path_check.granted && !b->path_check.granted);
    ack_now_us = a->path_check.due_us;
    receive_path_control(a, ETCP_SECTION_PATH_ECHO, id);
    CHECK(!a->path_check.granted);
    uasync_cancel_timeout(ua, a->retrans_timer); captured_rto_callback(a);
    CHECK(!a->retrans_timer && !request() && a->path_check.misses == 1);
    struct INFLIGHT_PACKET* next = enqueue(100);
    pkt = request(); CHECK(pkt && pkt->path_check && pkt->path_check != id);
    id = pkt->path_check; memory_pool_free(inst.pkt_pool, pkt);
    receive_path_control(a, ETCP_SECTION_PATH_ECHO, id);
    CHECK(!a->path_check.id && a->path_check.granted && !a->path_check.misses);
    conn->last_rr_link = b;
    pkt = etcp_request_pkt(conn); CHECK(pkt && pkt->attempt && pkt->link == a);
    etcp_tx_complete(pkt, 0); memory_pool_free(inst.pkt_pool, pkt);
    CHECK(a->path_check.granted && !a->path_check.trial);
    pkt = request(); CHECK(pkt && pkt->payload_len == 100 && pkt->link == a);
    memory_pool_free(inst.pkt_pool, pkt);
    CHECK(!a->path_check.granted && a->path_check.trial == a->tx_link_serial);
    receive_path_control(a, ETCP_SECTION_PATH_ECHO, id);
    CHECK(!a->path_check.granted && etcp_loadbalancer_select_link(conn, 100, NULL) == b);
    ack(next->seq);
    CHECK(!a->path_check.since_us && !a->data_rto_streak && a->data_ack_us);
    teardown();
}

// Даже очень позднее пробуждение означает пропуск одного запроса. Для малого
// окна отдельно проверяем границу серии из 12 пакетов, включая сами запросы.
static void path_check_miss_budget(void) {
    for (unsigned count = 3; count <= 10; count += 7) {
        setup(); enable_models();
        ack_clock_active = 1; ack_now_us = UINT64_C(5000000000);
        fill(a, count, 100);
        CHECK(!adaptive_init(a));
        ack_now_us = a->retrans_deadline_us + 500000;
        uasync_cancel_timeout(ua, a->retrans_timer); captured_rto_callback(a);
        CHECK(!a->tx_stalled && a->path_check.since_us && a->data_rto_streak == count);
        unsigned limit = count == 3 ? 10 : 4;
        for (unsigned i = 1; i <= limit; i++) {
            struct ETCP_DGRAM* pkt = request();
            CHECK(pkt && pkt->link == a && pkt->path_check && !pkt->attempt);
            memory_pool_free(inst.pkt_pool, pkt);
            CHECK(a->retrans_timer && a->path_check.due_us >= ack_now_us + 200000);
            ack_now_us = a->path_check.due_us + (i == 1 ? 2000000 : 0);
            uasync_cancel_timeout(ua, a->retrans_timer); captured_rto_callback(a);
            CHECK(a->path_check.misses == i && a->tx_stalled == (i == limit));
            CHECK(!a->adaptive->rto_backoff_us && a->queued_retries == count);
        }
        DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Path confirmed silent after %u DATA timeouts and %u distinct checks", count, limit);
        teardown();
    }
}

static void path_check_reset(void) {
    setup(); enable_models(); CHECK(!adaptive_init(a));
    receive_path_control(a, ETCP_SECTION_PATH_CHECK, 123);
    CHECK(a->path_echo == 123 && !b->path_echo);
    enqueue(100);
    struct ETCP_DGRAM* pkt = etcp_request_pkt(conn);
    CHECK(pkt && pkt->path_echo == 123 && pkt->attempt && pkt->link == a);
    etcp_tx_complete(pkt, 0); memory_pool_free(inst.pkt_pool, pkt);
    CHECK(a->path_echo == 123);
    pkt = request(); CHECK(pkt && pkt->path_echo == 123 && pkt->payload_len == 100 && !a->path_echo);
    memory_pool_free(inst.pkt_pool, pkt); ack_all();
    a->data_rto_streak = ETCP_TX_STALL_THRESHOLD;
    enqueue(100); pkt = request(); CHECK(pkt && pkt->path_check);
    uint64_t id = pkt->path_check;
    memory_pool_free(inst.pkt_pool, pkt);
    CHECK(etcp_loadbalancer_select_link(conn, 100, NULL) == b);
    b->link_status = 0;
    CHECK(etcp_loadbalancer_select_link(conn, 100, NULL) == a);
    b->link_status = 1;
    b->inflight_lim_bytes = 99;
    CHECK(etcp_loadbalancer_select_link(conn, 100, NULL) == a);
    b->inflight_lim_bytes = 65536;
    etcp_tx_link_reset(a, 0);
    CHECK(!a->path_check.since_us && !a->retrans_timer && !a->path_echo);
    a->data_rto_streak = ETCP_TX_STALL_THRESHOLD;
    pkt = request(); CHECK(pkt && pkt->path_check && pkt->path_check != id);
    memory_pool_free(inst.pkt_pool, pkt);
    receive_path_control(a, ETCP_SECTION_PATH_ECHO, id);
    CHECK(!a->path_check.granted);
    etcp_on_link_down(conn, a);
    CHECK(!a->path_check.since_us && !a->retrans_timer);
    teardown();
}

static void stalled_retry_selection(void) {
    setup(); fill(a, 3, 100);
    conn->initialized = 0; test_clock_run_for(ua, 120); conn->initialized = 1;
    CHECK(a->tx_stalled && !b->tx_stalled);
    for (uint32_t seq = 1; seq <= 3; seq++) etcp_ack_recv(conn, seq);
    fill(b, 1, 100);
    conn->initialized = 0; test_clock_run_for(ua, 120); conn->initialized = 1;
    struct INFLIGHT_PACKET* packet = (struct INFLIGHT_PACKET*)conn->input_send_q->head; CHECK(packet);
    b->inflight_lim_bytes = 1; CHECK(!request());
    struct INFLIGHT_PACKET* fresh = enqueue(80); uint32_t fresh_seq = fresh->seq;
    struct ETCP_DGRAM* pkt = request(); CHECK(pkt && pkt->link == a && fresh->state == INFLIGHT_STATE_WAIT_ACK);
    memory_pool_free(inst.pkt_pool, pkt); CHECK(a->tx_stalled);
    etcp_link_update_inflight_lim(b, 100);
    pkt = request(); CHECK(pkt && pkt->link == b && packet->last_link == b && a->tx_stalled);
    memory_pool_free(inst.pkt_pool, pkt);
    ack(fresh_seq); CHECK(!a->tx_stalled); ack_all(); teardown();

    setup(); fill(a, 3, 100); fill(b, 3, 100);
    conn->initialized = 0; test_clock_run_for(ua, 120); conn->initialized = 1;
    CHECK(a->tx_stalled && b->tx_stalled);
    packet = (struct INFLIGHT_PACKET*)conn->input_send_q->head; CHECK(packet);
    struct ETCP_LINK* fallback = packet->last_link == a ? b : a;
    struct ETCP_LINK* other = fallback == a ? b : a;
    pkt = request(); CHECK(pkt && pkt->payload_len && pkt->link == fallback);
    memory_pool_free(inst.pkt_pool, pkt); ack_all();
    CHECK(!fallback->tx_stalled); etcp_tx_link_reset(other, 0); CHECK(!other->tx_stalled && !other->data_rto_streak);
    teardown();
}

static void abort_input_admission(struct ll_queue* q, void* arg) {
    (void)q;
    unsigned action = (unsigned)(uintptr_t)arg;
    if (action == 1) etcp_conn_reinit_id(conn, "input admission callback", conn->reset_id);
    else if (action == 2) etcp_connection_close(conn);
    else { etcp_link_close(b); b = NULL; }
}

/* queue_data_get вызывает waiter синхронно: reset/close прекращают старый проход, удалённый burst не переиспользуется. */
static void input_admission_callbacks(void) {
    for (unsigned action = 1; action <= 3; action++) {
        setup(); fill(a, 1, 100);
        conn->initialized = 0; test_clock_run_for(ua, 120); conn->initialized = 1;
        b->inflight_lim_bytes = 1; queued_input_fragment(80); CHECK(etcp_conn_ref_take(conn) == 0);
        if (action == 3) { b->burst_active = 1; b->burst_count = 1; }
        struct queue_waiter_handle waiter = {0};
        queue_set_waiter_defer(conn->input_queue, 0);
        CHECK(queue_waiter_wait(conn->input_queue, &waiter, abort_input_admission, (void*)(uintptr_t)action) == 0);
        struct ETCP_DGRAM* pkt = request();
        CHECK(!waiter.internal && !conn->input_queue->count);
        if (action == 1) CHECK(!pkt && conn->reinit_pending && !conn->unacked_bytes);
        if (action == 2) CHECK(!pkt && conn->state == 2 && conn->unacked_bytes == 100 && conn->input_send_q->count == 1);
        if (action == 3) {
            CHECK(pkt && pkt->link == a && !a->next); memory_pool_free(inst.pkt_pool, pkt);
            pkt = request(); CHECK(pkt && pkt->link == a); memory_pool_free(inst.pkt_pool, pkt); ack_all();
        }
        etcp_conn_ref_free(conn); teardown();
    }
}

/* Поздняя копия и общий till не освобождают окно/не обучают модель другого канала. */
static void independent_attempt_acks(void) {
    setup(); enable_models(); fill(a, 1, 100);
    struct INFLIGHT_PACKET* packet = (struct INFLIGHT_PACKET*)conn->input_wait_ack->head;
    uint64_t old_id = packet->last_attempt_id;
    conn->initialized = 0; test_clock_run_for(ua, 120); conn->initialized = 1;
    struct ETCP_DGRAM* pkt = request(); CHECK(pkt && pkt->link == b);
    memory_pool_free(inst.pkt_pool, pkt);
    packet = (struct INFLIGHT_PACKET*)conn->input_wait_ack->head; uint64_t new_id = packet->last_attempt_id;
    CHECK(old_id != new_id && !a->inflight_bytes && b->inflight_bytes == 100);
    etcp_tx_ack(a, packet->seq, old_id, 0, 0, 0);
    CHECK(!conn->unacked_bytes && conn->ack_packets_count == 1 && b->inflight_bytes == 100);
    CHECK(!a->bbr->delivered && !b->bbr->delivered);
    etcp_tx_ack(b, 1, new_id, 0, 0, 0); etcp_tx_ack(b, 1, new_id, 0, 0, 0);
    CHECK(!b->inflight_bytes && b->bbr->delivered == 100 && conn->ack_packets_count == 1);
    check_accounting(); teardown();

    setup(); enable_models(); fill(a, 1, 100);
    packet = (struct INFLIGHT_PACKET*)conn->input_wait_ack->head; old_id = packet->last_attempt_id;
    receive_till(b, 1, 0);
    CHECK(!conn->unacked_bytes && a->inflight_bytes == 100 && !a->bbr->delivered && !b->bbr->delivered);
    etcp_tx_ack(a, 1, old_id, 0, 0, 0); CHECK(!a->inflight_bytes && a->bbr->delivered == 100);
    teardown();

    setup(); enable_models(); fill(a, ETCP_TX_STALL_THRESHOLD + 1, 100);
    receive_till(b, ETCP_TX_STALL_THRESHOLD, 0);
    CHECK(conn->unacked_bytes == 100 && a->inflight_bytes == (ETCP_TX_STALL_THRESHOLD + 1) * 100 && !conn->diagnostic_rto_acked);
    conn->initialized = 0; /* Проверяем классификацию RTO до отправки повторной попытки. */
    test_clock_run_for(ua, 120);
    CHECK(!a->inflight_bytes && conn->diagnostic_rtos == ETCP_TX_STALL_THRESHOLD + 1);
    CHECK(conn->diagnostic_rto_acked == ETCP_TX_STALL_THRESHOLD && conn->diagnostic_rto_acked_bytes == ETCP_TX_STALL_THRESHOLD * 100);
    CHECK(conn->input_send_q->count == 1 && conn->unacked_bytes == 100 && !conn->diagnostic_retries);
    CHECK(a->bbr_lost_bytes_since_ack == 100 && a->bbr->loss_in_round);
    CHECK(a->timeline.loss_rto == 1 && !a->timeline.retries);
    CHECK(a->data_rto_streak == 1 && !a->tx_stalled && !a->bbr->delivered && !a->delivered_bytes);
    DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "RTO diagnostics: neutral bytes=%llu BBR loss bytes=%u streak=%u pending_retry=%u",
        (unsigned long long)conn->diagnostic_rto_acked_bytes, a->bbr_lost_bytes_since_ack, a->data_rto_streak, conn->input_send_q->count);
    teardown();

    setup(); enable_models(); fill(a, 1, 100);
    packet = (struct INFLIGHT_PACKET*)queue_data_get(conn->input_wait_ack); old_id = packet->last_attempt_id;
    packet->state = INFLIGHT_STATE_WAIT_SEND; CHECK(queue_data_put_with_index(conn->input_send_q, &packet->ll) == 0);
    packet->last_link->queued_retries++; // Искусственно оставляем первую попытку активной, минуя штатное списание.
    pkt = request(); CHECK(pkt && pkt->link == b && packet->active_attempts == 2);
    memory_pool_free(inst.pkt_pool, pkt); new_id = packet->last_attempt_id;
    etcp_tx_ack(a, 1, old_id, 0, 0, 0);
    CHECK(!conn->unacked_bytes && !a->inflight_bytes && b->inflight_bytes == 100);
    CHECK(a->bbr->delivered == 100 && !b->bbr->delivered);
    etcp_tx_ack(b, 1, new_id, 0, 0, 0); CHECK(b->bbr->delivered == 100 && conn->ack_packets_count == 1);
    check_accounting(); teardown();
}

/* Посторонний wake не снимает задержку ACK; точные границы проверяются без опроса uasync при ручных часах. */
static void ack_absolute_deadline(void) {
    setup(); conn->got_initial_pkt = 1;
    ack_now_us = get_time_us(); ack_clock_active = capture_ack_timer = 1;
    receive_fragment(a, 2, 1); CHECK(a->ack_q->count == 1 && conn->ack_resp_timer);
    etcp_conn_wake_sender(conn);
    struct ETCP_DGRAM* pkt = request();
    DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "ACK deadline: age_us=0 queued=%d sent_early=%u", a->ack_q->count, pkt != NULL);
    CHECK(!pkt && a->ack_q->count == 1);
    ack_now_us += 1999; CHECK(!request() && a->ack_q->count == 1);
    ack_now_us++; pkt = request(); CHECK(pkt && pkt->link == a && pkt->data[1] == 1);
    memory_pool_free(inst.pkt_pool, pkt); CHECK(!a->ack_q->count && !conn->ack_resp_timer);
    teardown();
}

static void ack_piggyback_deadlines(void) {
    setup(); conn->got_initial_pkt = 1;
    ack_now_us = get_time_us(); ack_clock_active = capture_ack_timer = 1;
    uint64_t begin = ack_now_us;
    receive_fragment(a, 2, 1); ack_now_us += 1000; receive_fragment(b, 3, 1);
    CHECK(conn->ack_resp_deadline_us == begin + ETCP_ACK_DELAY_US);
    enqueue(100);
    struct ETCP_DGRAM* pkt = request(); CHECK(pkt && pkt->link == a && pkt->payload_len && pkt->data[1] == 1);
    memory_pool_free(inst.pkt_pool, pkt); CHECK(!a->ack_q->count && b->ack_q->count == 1);
    CHECK(conn->ack_resp_timer && conn->ack_resp_deadline_us == begin + 3000);
    ack_now_us = begin + 2000; CHECK(!request());
    ack_now_us = begin + 2999; CHECK(!request());
    ack_now_us++; pkt = request(); CHECK(pkt && pkt->link == b && !pkt->payload_len && pkt->data[1] == 1);
    memory_pool_free(inst.pkt_pool, pkt); CHECK(!conn->ack_resp_timer && !conn->ack_resp_deadline_us);
    ack_all(); teardown();
}

/* Частичный piggyback меняет голову: прежний deadline больше не делает молодой ACK готовым. */
static void ack_partial_piggyback(void) {
    setup(); conn->got_initial_pkt = 1; b->link_status = 0;
    ack_now_us = get_time_us(); ack_clock_active = capture_ack_timer = 1;
    uint64_t begin = ack_now_us;
    receive_fragment(a, 2, 1); ack_now_us += 500; receive_fragment(a, 3, 1);
    unsigned max_body = a->mtu - WIRE_OVERHEAD(AF_INET);
    enqueue(max_body - ETCP_PAYLOAD_HEADER_SIZE - etcp_ack_compact_size(1));
    ack_now_us = begin + 1999;
    struct ETCP_DGRAM* pkt = request(); CHECK(pkt && pkt->payload_len && pkt->data[1] == 1 && a->ack_q->count == 1);
    memory_pool_free(inst.pkt_pool, pkt); CHECK(conn->ack_resp_deadline_us == begin + 2500);
    timeout_callback_t callback = captured_ack_callback; void* arg = captured_ack_arg;
    ack_now_us = begin + 2000; uasync_cancel_timeout(ua, conn->ack_resp_timer); callback(arg);
    CHECK(conn->ack_resp_timer && conn->ack_resp_deadline_us == begin + 2500 && !request());
    ack_now_us = begin + 2100; receive_fragment(a, 4, 1);
    CHECK(conn->ack_resp_deadline_us == begin + 2500);
    ack_now_us = begin + 2500; pkt = request(); CHECK(pkt && !pkt->payload_len && pkt->data[1] == 2);
    memory_pool_free(inst.pkt_pool, pkt); CHECK(!a->ack_q->count && !conn->ack_resp_timer);
    ack_all(); teardown();

    // Полный формат вместил бы один ACK. В компактный входят три, четвёртый после пропуска ждёт следующую DATA.
    setup(); conn->got_initial_pkt = 1; b->link_status = 0;
    ack_now_us = get_time_us(); ack_clock_active = 1;
    for (unsigned seq = 2; seq <= 6; seq++) {
        if (seq != 5) CHECK(!etcp_tx_queue_ack(a, seq, etcp_tx_attempt_id(seq, 1)));
    }
    a->rx_data_bytes = 4000; a->rx_data_time_us = ack_now_us;
    enqueue(max_body - ETCP_PAYLOAD_HEADER_SIZE - etcp_ack_section_size(1));
    pkt = request();
    CHECK(pkt && pkt->payload_len && pkt->data[1] == 3 && a->ack_q->count == 1 && pkt->data_len <= max_body);
    CHECK((pkt->data[ETCP_ACK_MARKS_AT] & ETCP_ACK_COMPACT) && etcp_ack_read_item(pkt->data, 2).seq == 4);
    memory_pool_free(inst.pkt_pool, pkt);
    enqueue(100);
    pkt = request();
    CHECK(pkt && pkt->payload_len && pkt->data[1] == 1 && etcp_ack_read_item(pkt->data, 0).seq == 6);
    memory_pool_free(inst.pkt_pool, pkt); CHECK(!a->ack_q->count);
    ack_all(); teardown();
}

/* Новый RX между timer и отложенным sender не запускает для старой головы очередные 2мс. */
static void ack_timer_interleaving(void) {
    setup(); conn->got_initial_pkt = 1;
    ack_now_us = get_time_us(); ack_clock_active = capture_ack_timer = 1;
    uint64_t begin = ack_now_us;
    receive_fragment(a, 2, 1);
    timeout_callback_t callback = captured_ack_callback; void* arg = captured_ack_arg;
    ack_now_us += ETCP_ACK_DELAY_US;
    uasync_cancel_timeout(ua, conn->ack_resp_timer); callback(arg);
    CHECK(!conn->ack_resp_timer && conn->tx_token);
    receive_fragment(a, 3, 1); CHECK(!conn->ack_resp_timer && conn->tx_token);
    struct ETCP_DGRAM* pkt = request(); CHECK(pkt && pkt->data[1] == 2 && !pkt->payload_len);
    uint32_t delay = etcp_ack_read_item(pkt->data, 0).delay_us;
    CHECK(delay == ETCP_ACK_DELAY_US && ack_now_us == begin + ETCP_ACK_DELAY_US);
    memory_pool_free(inst.pkt_pool, pkt); teardown();
}

static void ack_urgent_and_oom(void) {
    for (unsigned mode = 0; mode < 2; mode++) {
        setup(); conn->got_initial_pkt = 1;
        ack_now_us = get_time_us(); ack_clock_active = 1;
        fail_ack_timer = mode;
        receive_fragment(a, 2, 1);
        if (!mode) receive_till(a, 0, 1);
        CHECK(a->ack_reply_pending && !fail_ack_timer);
        CHECK(((struct ACK_PACKET*)a->ack_q->head)->received_at_us == ack_now_us);
        struct ETCP_DGRAM* pkt = request(); CHECK(pkt && pkt->data[1] == 1 && !pkt->payload_len);
        memory_pool_free(inst.pkt_pool, pkt);
        CHECK(!a->ack_reply_pending && !conn->ack_resp_timer && !conn->ack_resp_deadline_us);
        teardown();
    }
}

static void ack_partial_frame_and_lifecycle(void) {
    setup(); ack_now_us = get_time_us(); ack_clock_active = 1;
    for (unsigned n = 0; n < 200; n++) CHECK(etcp_tx_queue_ack(a, 100+n, etcp_tx_attempt_id(100+n, 1)) == 0);
    ack_now_us += ETCP_ACK_DELAY_US;
    struct ETCP_DGRAM* pkt = request(); CHECK(pkt && pkt->data[1] && a->ack_q->count);
    memory_pool_free(inst.pkt_pool, pkt); CHECK(!conn->ack_resp_timer);
    pkt = request(); CHECK(pkt && pkt->data[1] && !a->ack_q->count);
    memory_pool_free(inst.pkt_pool, pkt); teardown();

    setup(); ack_now_us = get_time_us(); ack_clock_active = 1;
    conn->ack_till_deadline_us = ack_now_us + ETCP_ACK_DELAY_US; conn->last_delivered_id = 17;
    CHECK(!request() && conn->ack_resp_timer);
    ack_now_us += ETCP_ACK_DELAY_US;
    pkt = request(); CHECK(pkt && !pkt->data[1] && pkt->data[2] == 17);
    memory_pool_free(inst.pkt_pool, pkt); CHECK(!conn->ack_till_deadline_us && !conn->ack_resp_timer);
    CHECK(etcp_tx_queue_ack(a, 99, etcp_tx_attempt_id(99, 1)) == 0); CHECK(!request() && conn->ack_resp_timer);
    etcp_conn_reset(conn); CHECK(!conn->ack_resp_timer && !conn->ack_resp_deadline_us && !conn->ack_till_deadline_us);
    teardown();
}

static void ack_sender_failure(void) {
    setup(); conn->got_initial_pkt = 1; CHECK(etcp_conn_ref_take(conn) == 0);
    ack_now_us = get_time_us(); ack_clock_active = capture_ack_timer = 1;
    receive_fragment(a, 2, 1);
    timeout_callback_t callback = captured_ack_callback; void* arg = captured_ack_arg;
    ack_now_us += ETCP_ACK_DELAY_US; fail_tx_timer = 1;
    uasync_cancel_timeout(ua, conn->ack_resp_timer); callback(arg);
    CHECK(!fail_tx_timer && conn->close_requested && !conn->ack_resp_timer);
    ack_clock_active = 0; uasync_drain_immediate(ua);
    CHECK(conn->state == 2 && !conn->links && !conn->ack_resp_deadline_us && !conn->ack_till_deadline_us);
    etcp_conn_ref_free(conn); teardown();
}

/* DOWN не мешает срокам других путей; UP возвращает старые ACK сразу. Удаление головы не оставляет чужой deadline. */
static void ack_link_lifecycle(void) {
    for (unsigned remove = 0; remove < 2; remove++) {
        setup(); conn->got_initial_pkt = 1;
        ack_now_us = get_time_us(); ack_clock_active = 1;
        uint64_t begin = ack_now_us;
        receive_fragment(a, 2, 1); ack_now_us += 1000; receive_fragment(b, 3, 1);
        if (remove) { etcp_link_close(a); a = NULL; }
        else a->link_status = 0;
        ack_now_us = begin + 2000; CHECK(!request() && conn->ack_resp_deadline_us == begin + 3000);
        ack_now_us = begin + 3000;
        struct ETCP_DGRAM* pkt = request(); CHECK(pkt && pkt->link == b && pkt->data[1] == 1);
        memory_pool_free(inst.pkt_pool, pkt); CHECK(!conn->ack_resp_timer);
        if (!remove) {
            a->link_status = 1; etcp_conn_wake_sender(conn);
            pkt = request(); CHECK(pkt && pkt->link == a && pkt->data[1] == 1);
            memory_pool_free(inst.pkt_pool, pkt);
        }
        teardown();
    }
}

/* Готовый DATA другого пути не должен обходить уже наступивший срок ACK. */
static void ack_due_other_link(void) {
    setup(); conn->got_initial_pkt = 1;
    ack_now_us = get_time_us(); ack_clock_active = 1;
    receive_fragment(b, 2, 1); b->inflight_lim_bytes = 1;
    ack_now_us += ETCP_ACK_DELAY_US;
    struct INFLIGHT_PACKET* fresh = enqueue(100);
    struct ETCP_DGRAM* pkt = request();
    CHECK(pkt && pkt->link == b && !pkt->payload_len && pkt->data[1] == 1 && fresh->state == INFLIGHT_STATE_WAIT_SEND);
    memory_pool_free(inst.pkt_pool, pkt);
    pkt = request(); CHECK(pkt && pkt->link == a && pkt->payload_len == 100);
    memory_pool_free(inst.pkt_pool, pkt); ack_all(); teardown();
}

/* RX-clock оценивает полосу; RTT/KA и ACK-delay используют момент обработки после очереди транспорта. */
static void transport_dispatch_clocks(void) {
    setup(); b->link_status = 0; conn->got_initial_pkt = 1; enable_models();
    ack_now_us = get_time_us(); ack_clock_active = 1;
    fill(a, 1, 1000);
    struct INFLIGHT_PACKET* packet = (struct INFLIGHT_PACKET*)conn->input_wait_ack->head;
    struct ETCP_TX_ATTEMPT* attempt = last_attempt(packet);
    uint64_t sent = attempt->sent_at_us;
    unsigned ack_size = etcp_ack_section_size(1);
    struct ETCP_DGRAM* pkt = memory_pool_alloc(inst.pkt_pool); CHECK(pkt);
    memset(pkt, 0, sizeof(*pkt) + ack_size + 5);
    ack_now_us = sent + 8000;
    pkt->link = a; pkt->received_us = sent + 5000; pkt->data_len = ack_size + 5;
    pkt->data[0] = ETCP_SECTION_ACK; pkt->data[1] = 1;
    for (unsigned i = 0; i < 4; i++) pkt->data[ETCP_ACK_BASE_SIZE + i] = packet->seq >> (8 * i);
    for (unsigned i = 0; i < 2; i++) pkt->data[ETCP_ACK_BASE_SIZE + 4 + i] = attempt->attempt_id >> (8 * i);
    pkt->data[ETCP_ACK_BASE_SIZE + 6] = 2000 & 255; pkt->data[ETCP_ACK_BASE_SIZE + 7] = 2000 >> 8;
    test_write_le(pkt->data + ETCP_ACK_BASE_SIZE + ETCP_ACK_ENTRY_SIZE + 16, sent + 4000, 8);
    pkt->data[ack_size] = ETCP_SECTION_TIMESTAMP;
    uint16_t timestamp = (uint16_t)(sent / 100);
    pkt->data[ack_size + 1] = timestamp; pkt->data[ack_size + 2] = timestamp >> 8;
    etcp_conn_input(pkt);
    CHECK(last_sample.rtt_us == 6000 && a->data_rtt_us == 6000 && a->rtt_last == 80);
    CHECK(!conn->unacked_bytes && !a->inflight_bytes);

    uint64_t socket_us = ack_now_us - 3000;
    pkt = memory_pool_alloc(inst.pkt_pool); CHECK(pkt);
    memset(pkt, 0, sizeof(*pkt) + ETCP_PAYLOAD_HEADER_SIZE + 1);
    pkt->link = a; pkt->udp_read_us = pkt->received_us = socket_us; pkt->data_len = ETCP_PAYLOAD_HEADER_SIZE + 1;
    pkt->data[0] = ETCP_SECTION_PAYLOAD; pkt->data[1] = 2; pkt->data[5] = 1;
    test_write_le(pkt->data + 7, test_serial(1, a->remote_link_id, 1), 8);
    pkt->data[ETCP_PAYLOAD_HEADER_SIZE] = 0x5a;
    struct ETCP_SOCKET udp = {0}; a->conn = &udp;
    etcp_conn_input(pkt);
    CHECK(a->data_history && a->data_history->origin_us == socket_us && !a->data_history->receive_us[1]);
    a->conn = NULL;
    CHECK(a->rx_data_bytes == 1 && a->rx_data_time_us == socket_us);
    CHECK(a->last_recv_local_time == ack_now_us / 100 && a->ack_q->count == 1);
    CHECK(((struct ACK_PACKET*)a->ack_q->head)->received_at_us == ack_now_us);
    CHECK(!request()); ack_now_us += ETCP_ACK_DELAY_US;
    pkt = request(); CHECK(pkt && pkt->data[1] == 1);
    uint32_t delay = etcp_ack_read_item(pkt->data, 0).delay_us;
    CHECK(delay == ETCP_ACK_DELAY_US && a->rx_data_time_us == socket_us);
    DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Transport clocks: dispatch_us=3000 DATA_RTT_us=%u KA_RTT_us=%u ACK_delay_us=%u RX_us=%llu",
        a->data_rtt_us, a->rtt_last * 100, delay, (unsigned long long)a->rx_data_time_us);
    memory_pool_free(inst.pkt_pool, pkt); teardown();
}

static void receive_admission_and_path_acks(void) {
    setup(); conn->got_initial_pkt = 1;
    fail_rx_data = 1; receive_fragment(a, 2, 1);
    CHECK(!fail_rx_data && !conn->recv_q->count && !a->ack_q->count && !conn->last_delivered_id);
    CHECK(!a->rx_data_bytes && !a->rx_data_time_us);
    fail_rx_fragment = 1; receive_fragment(a, 2, 2);
    CHECK(!fail_rx_fragment && !conn->recv_q->count && !a->ack_q->count);
    CHECK(!a->rx_data_bytes && !a->rx_data_time_us);
    queue_set_size_limit(conn->recv_q, 0); receive_fragment(a, 2, 3);
    CHECK(!conn->recv_q->count && !a->ack_q->count); queue_set_size_limit(conn->recv_q, -1);
    CHECK(!a->rx_data_bytes && !a->rx_data_time_us);
    receive_fragment(b, 2, 4);
    CHECK(conn->recv_q->count == 1 && b->ack_q->count == 1 && !a->ack_q->count);
    CHECK(b->rx_data_bytes == 1 && b->rx_data_time_us && !a->rx_data_bytes);
    receive_fragment(a, 2, 5);
    CHECK(conn->recv_q->count == 1 && a->ack_q->count == 1 && b->ack_q->count == 1);
    fail_ack_entry = 1; receive_fragment(a, 3, 6);
    CHECK(!fail_ack_entry && conn->recv_q->count == 2 && a->ack_q->count == 1);
    receive_fragment(b, 3, 7); CHECK(conn->recv_q->count == 2 && b->ack_q->count == 2);
    CHECK(a->rx_data_bytes == 2 && b->rx_data_bytes == 2);
    CHECK(conn->diagnostic_rx_span_peak == 3 && !conn->diagnostic_rx_window_drops);
    receive_fragment(a, MAX_INFLIGHT_SIZE + 1, 8);
    CHECK(conn->diagnostic_rx_span_peak == 3 && conn->diagnostic_rx_window_drops == 1 && conn->recv_q->count == 2);
    teardown();
}

/* Обратная очередь растягивает ACK, но не меняет темп DATA; send-интервал защищает от сжатия RX clock. */
static void receiver_delivery_clock(void) {
    const struct { uint32_t ack_us, send_us; uint64_t rx_bytes, rx_us; unsigned anchor; uint32_t expected; } cases[] = {
        {20000,2000,1000,5000,1,5000}, {100000,2000,1000,5000,1,5000},
        {100000,8000,1000,5000,1,8000}, {100000,2000,5000,1000,1,2000},
        {20000,2000,0,0,1,20000}, {20000,2000,1000,0,1,20000},
        {20000,2000,1000,5000,0,20000}
    };
    for (unsigned i = 0; i < sizeof(cases)/sizeof(cases[0]); i++) {
        setup(); b->link_status = 0; a->data_rtt_us = 1000000;
        ack_now_us = get_time_us(); ack_clock_active = 1;
        enable_models(); fill(a,1,1);
        a->peer_rx_paced_bytes = 10000; a->peer_rx_paced_time_us = 1000000;
        struct INFLIGHT_PACKET* packet = enqueue(1000);
        struct ETCP_DGRAM* pkt = request(); CHECK(pkt && pkt->link == a); memory_pool_free(inst.pkt_pool,pkt);
        struct ETCP_TX_ATTEMPT* attempt = last_attempt(packet);
        attempt->delivered_time_us = ack_now_us-cases[i].ack_us;
        attempt->sent_at_us = ack_now_us-5000; attempt->first_tx_us = attempt->sent_at_us-cases[i].send_us;
        if (!cases[i].anchor) attempt->peer_rx_bytes_at_send = attempt->peer_rx_time_at_send = 0;
        uint64_t bytes = cases[i].rx_bytes ? 10000+cases[i].rx_bytes : 0;
        uint64_t time = cases[i].rx_bytes ? 1000000+cases[i].rx_us : 0;
        etcp_tx_ack(a,packet->seq,packet->last_attempt_id,0,bytes,time);
        CHECK(last_sample.delivered == 1000 && last_sample.acked_bytes == 1000);
        CHECK(last_sample.interval_us == cases[i].expected && last_sample.rtt_us == 5000);
        CHECK(a->bbr->min_rtt_us == 5000 && !b->delivered_bytes);
        DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Delivery clock: case=%u ACK_us=%u send_us=%u RX=%llu/%llu anchor=%u sample=%u/%u",
            i,cases[i].ack_us,cases[i].send_us,(unsigned long long)cases[i].rx_bytes,
            (unsigned long long)cases[i].rx_us,cases[i].anchor,last_sample.delivered,last_sample.interval_us);
        teardown();
    }
}

/* Реальный ACK handler: RX clock независим, арифметика округляется вверх без переполнения. */
static void receiver_bandwidth_bounds(void) {
    const struct { uint32_t delivered, local_us; uint64_t rx_bytes, rx_us; uint32_t expected; } cases[] = {
        {170502,150732,170502,186359,186359}, {1000,10000,3000,40001,13334},
        {1000,20000,5000,10000,2000}, {UINT32_MAX,10000,UINT32_MAX,UINT32_MAX,UINT32_MAX},
        {UINT32_MAX,10000,1,UINT32_MAX,0}, {1000,10000,1,(uint64_t)UINT32_MAX+1,0}
    };
    for (unsigned i = 0; i < sizeof(cases)/sizeof(cases[0]); i++) {
        setup(); b->link_status = 0; a->data_rtt_us = 1000000;
        a->bbr = u_calloc(1, sizeof(*a->bbr)); CHECK(a->bbr); bbr_init(a->bbr);
        fill(a,1,1); // Первая неподтверждённая попытка удерживает flight, пока фиксируется база следующей.
        a->peer_rx_paced_bytes = UINT64_C(1)<<60;
        a->peer_rx_paced_time_us = UINT64_C(1)<<61;
        struct INFLIGHT_PACKET* packet = enqueue(1000);
        struct ETCP_DGRAM* pkt = request(); CHECK(pkt && pkt->link == a); memory_pool_free(inst.pkt_pool,pkt);
        struct ETCP_TX_ATTEMPT* attempt = last_attempt(packet);
        attempt->delivered_at_send = 10000;
        if (!i) attempt->paced_bytes = 1132;
        a->delivered_bytes = 10000 + (uint64_t)cases[i].delivered - attempt->paced_bytes;
        a->bbr->delivered = (uint32_t)a->delivered_bytes;
        uint64_t now = get_time_us();
        attempt->delivered_time_us = now-cases[i].local_us;
        attempt->sent_at_us = attempt->first_tx_us = now-5000;
        a->data_rtt_us = 0;
        etcp_tx_ack(a,packet->seq,packet->last_attempt_id,0,
            (UINT64_C(1)<<60)+cases[i].rx_bytes,(UINT64_C(1)<<61)+cases[i].rx_us);
        CHECK(last_sample.delivered == cases[i].delivered && last_sample.acked_bytes == 1000);
        CHECK(last_sample.acked_line == (i ? 1000 : 1132) && a->bbr->delivered == (uint32_t)a->delivered_bytes);
        CHECK(last_sample.interval_us == cases[i].expected);
        if (last_sample.interval_us) CHECK((uint64_t)last_sample.delivered*cases[i].rx_us <=
            (uint64_t)last_sample.interval_us*cases[i].rx_bytes);
        CHECK(a->bbr->min_rtt_us == last_sample.rtt_us && a->data_rtt_us == last_sample.rtt_us);
        DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Receiver rate bound: case=%u sample=%u/%u RX=%llu/%llu RTT_us=%u",
            i,last_sample.delivered,last_sample.interval_us,(unsigned long long)cases[i].rx_bytes,
            (unsigned long long)cases[i].rx_us,last_sample.rtt_us);
        check_accounting(); teardown();
    }
}

/* Переставленные, повторные и чужие ACK не откатывают точку пути; после простоя база начинается заново. */
/* Два последовательных рейса по одному DATA. Очередь, путь и свежесть подтверждения проверяются независимо. */
static void receiver_single_window(void) {
    enum { BACKLOG, NO_BACKLOG, IDLE, OTHER_PATH, RETRY, OLD_POINT, MISSING_DATA, OPEN_WINDOW, QUEUED_PATH };
    for (unsigned scenario = BACKLOG; scenario <= QUEUED_PATH; ++scenario) {
        struct ETCP_SOCKET udp = {0};
        struct bbr_forward_sample forward = {.marks = BBR_FWD_VALID | BBR_FWD_DRAINED};
        setup(); enable_models(); conn->got_initial_pkt = 1;
        ack_now_us = get_time_us(); ack_clock_active = 1;
        struct INFLIGHT_PACKET* next = enqueue(1000);
        for (unsigned n = 0; n < 2; ++n) {
            struct ETCP_LINK* path = n && scenario == OTHER_PATH ? b : a;
            a->link_status = path == a; b->link_status = path == b;
            if (n && !next) next = enqueue(1000);
            if (n && scenario == IDLE) ack_now_us += 1000000;
            struct ETCP_DGRAM* pkt = request(); CHECK(pkt && pkt->link == path);
            memory_pool_free(inst.pkt_pool, pkt);
            uint32_t seq = next->seq;
            uint64_t id = next->last_attempt_id;
            if (n && scenario == RETRY) last_attempt(next)->is_retry = 1;
            next = !n && scenario == NO_BACKLOG ? NULL : enqueue(1000);
            struct bbr* model = path->bbr;
            model->mode = BBR_PROBE_BW; model->cycle_idx = BBR_BW_PROBE_CRUISE; model->full_bw_reached = 1;
            model->min_rtt_us = model->probe_rtt_min_us = 20000;
            model->udp.safe_cwnd = 10000; model->udp.safe_rate = 50000;
            path->inflight_lim_bytes = scenario == OPEN_WINDOW ? 2000 : 1500;
            path->conn = &udp;
            ack_now_us += 20000;
            if (n && scenario == QUEUED_PATH) forward.marks = BBR_FWD_VALID | BBR_FWD_QUEUE;
            unsigned bytes = n && scenario == MISSING_DATA ? 3000 : 1000 + n * 1000;
            unsigned peer = n && scenario != OLD_POINT ? 125000 : 100000;
            etcp_tx_ack_at(path, seq, id, 0, bytes, peer, peer, ack_now_us, &forward);
            path->conn = NULL;
            CHECK(last_sample.interval_us == 20000);
            CHECK(last_sample.forward_rate == (n && scenario == BACKLOG ? 40000u : 0u));
            CHECK(last_sample.rx_source == (n && scenario == BACKLOG ? BBR_RX_QUEUED_SINGLE : BBR_RX_FLIGHT));
        }
        teardown();
    }
}

/* Шейпер успевает опустошить flight до следующей отправки. DATA разного размера, часы TX и RX независимы. */
static void receiver_paced_pair(void) {
    enum { CLEAN, COMPRESSED, APP_PAUSE, LATE_SEND, OTHER_LINK, RETRY, RX_GAP, REORDER, NOISY, NO_TX_INTERVAL,
        RECOVERY, RECOVERY_COMPRESSED, RECOVERY_LATE };
    for (unsigned scenario = CLEAN; scenario <= RECOVERY_LATE; scenario++) {
        int recovery = scenario >= RECOVERY;
        setup(); enable_models(); conn->got_initial_pkt = 1;
        struct ETCP_SOCKET udp = {0};
        struct bbr_forward_sample forward = {.marks = BBR_FWD_VALID | BBR_FWD_DRAINED, .multiple_data = 1};
        ack_clock_active = 1; ack_now_us = UINT64_C(5000000000);
        enqueue(800);
        if (scenario != APP_PAUSE) { enqueue(400); enqueue(400); }
        for (unsigned n = 0; n < 2; n++) {
            struct ETCP_LINK* path = n && scenario == OTHER_LINK ? b : a;
            a->link_status = path == a; b->link_status = path == b;
            if (n && scenario == APP_PAUSE) { enqueue(400); enqueue(400); }
            if (n) ack_now_us = UINT64_C(5000000000) + (scenario == LATE_SEND || scenario == RECOVERY_LATE ? 30000 : 6000);
            path->bbr->mode = BBR_PROBE_BW; path->bbr->cycle_idx = BBR_BW_PROBE_CRUISE;
            path->bbr->min_rtt_us = path->bbr->probe_rtt_min_us = 2000;
            path->bbr->min_rtt_stamp_tb = path->bbr->probe_rtt_min_stamp_tb = ack_now_us / 100;
            path->bbr->udp.paced_recovery = recovery;
            path->bbr->udp.safe_cwnd = 4000; path->bbr->udp.safe_rate = 150000;
            struct ETCP_DGRAM* pkt = request(); CHECK(pkt && pkt->attempt == NULL && pkt->link == path);
            memory_pool_free(inst.pkt_pool, pkt);
            struct INFLIGHT_PACKET* data = (struct INFLIGHT_PACKET*)conn->input_wait_ack->head;
            if (n && scenario == RETRY) last_attempt(data)->is_retry = 1;
            if (n && scenario == NO_TX_INTERVAL) last_attempt(data)->sent_at_us = UINT64_C(5000000000);
            path->conn = &udp;
            if (!n) path->shaper_load_time_tb = (ack_now_us + 6000) / 100;
            ack_now_us += 2000;
            if (n && scenario == NOISY) forward.marks |= BBR_FWD_NOISY;
            uint32_t rx_us = !n || scenario == REORDER ? 100000 : scenario == COMPRESSED || scenario == RECOVERY_COMPRESSED ? 101000 : 104000;
            // У DATA разные размеры и разные заголовки. На TX интервал задаёт первый пакет, на RX второй.
            last_attempt(data)->paced_bytes = n ? 530 : 900;
            uint32_t bytes = !n ? 900 : scenario == RX_GAP ? 1630 : 1430;
            etcp_tx_ack_at(path, data->seq, data->last_attempt_id, 0, bytes, rx_us, rx_us, ack_now_us, &forward);
            uint32_t expected = n && (scenario == CLEAN || scenario == RECOVERY) ? 132500 :
                n && (scenario == COMPRESSED || scenario == RECOVERY_COMPRESSED) ? 150000 : 0;
            DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Paced pair case=%u DATA=%u measured_Bps=%u expected_Bps=%u source=%s queued=%u app_limited=%u "
                "serial=%llu next_seq=%u deadline_us=%llu", scenario, n, last_sample.forward_rate, expected,
                bbr_rx_source_name(&last_sample), last_sample.data_pending, last_sample.is_app_limited, (unsigned long long)path->window_rx.serial,
                path->window_rx.next_seq, (unsigned long long)path->window_rx.resume_until_us);
            CHECK(last_sample.forward_rate == expected);
            CHECK(last_sample.rx_source == (!expected ? BBR_RX_FLIGHT : recovery ? BBR_RX_PACED : BBR_RX_PACED_PAIR));
            path->conn = NULL;
        }
        teardown();
    }
}

/* Один проверочный пакет на UDP-пути. Секция RS целиком занимает bytes байт шейпера. */
static void receive_parity(struct ETCP_LINK* link, uint64_t base, unsigned bytes, uint64_t socket_us) {
    struct ETCP_DGRAM* pkt = memory_pool_alloc(inst.pkt_pool); CHECK(pkt);
    memset(pkt, 0, sizeof(*pkt));
    pkt->link = link; pkt->received_us = pkt->udp_read_us = socket_us;
    pkt->data_len = ETCP_ACK_BASE_SIZE + bytes;
    memset(pkt->data, 0, pkt->data_len); pkt->data[0] = ETCP_SECTION_ACK;
    uint8_t* block = pkt->data + ETCP_ACK_BASE_SIZE;
    block[0] = ETCP_SECTION_RS_BLOCK; block[1] = 8; block[2] = 9; block[3] = 1;
    test_write_le(block + 4, bytes - ETCP_RS_HEADER_SIZE, 2); test_write_le(block + 6, base, 8);
    etcp_conn_input(pkt);
}

/* Принятые parity и DATA оплачивают общую полосу. Только DATA создаёт точный ACK и освобождает окно. */
static void receiver_parity_point(void) {
    setup(); enable_models(); b->link_status = 0; conn->got_initial_pkt = 1;
    struct ETCP_SOCKET udp = {0}; a->conn = &udp;
    ack_clock_active = 1; ack_now_us = UINT64_C(5000000000);
    fill(a, 1, 400);
    struct INFLIGHT_PACKET* packet = (struct INFLIGHT_PACKET*)conn->input_wait_ack->head;
    uint64_t base = test_serial(1, a->remote_link_id, 1);
    etcp_forward_ref(a, 1100, ack_now_us);
    for (unsigned i = 0; i < 7; i++) {
        ack_now_us += 4000;
        etcp_forward_data(a, base + i, (uint16_t)(ack_now_us / 100), ack_now_us);
    }
    struct ETCP_TX_ATTEMPT* attempt = last_attempt(packet);
    attempt->peer_rx_bytes_at_send = 1000; attempt->peer_rx_time_at_send = ack_now_us - 10000;
    a->rx_data_bytes = 1400; a->rx_data_time_us = ack_now_us - 1000;
    receive_parity(a, base, 100, ack_now_us);
    CHECK(a->rx_parity_bytes == 100 && a->rx_parity_time_us == ack_now_us);
    CHECK(a->rx_data_bytes == 1400 && a->rx_data_time_us == ack_now_us - 1000);
    CHECK(!a->ack_q->count && !b->rx_parity_bytes && a->inflight_bytes == 400 && !bbr_calls);
    CHECK(!etcp_tx_queue_ack(a, packet->seq, packet->last_attempt_id));
    ack_now_us += ETCP_ACK_DELAY_US;
    struct ETCP_DGRAM* pkt = request(); CHECK(pkt && pkt->data[1] == 1);
    ack_now_us += 1000; etcp_conn_input(pkt);
    CHECK(bbr_calls == 1 && last_sample.rx_point.bytes == 1500 && last_sample.rx_point.time_us == a->rx_parity_time_us);
    CHECK(last_sample.forward_rate == 50000 && last_sample.acked_bytes == 400 && a->acked_bytes == 400);
    CHECK(!a->inflight_bytes && !conn->unacked_bytes);
    DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "BBR RX verified DATA=400 parity=100 interval_us=10000 rate_Bps=%u", last_sample.forward_rate);
    etcp_tx_link_reset(a, 1);
    CHECK(!a->rx_parity_time_us && !a->rx_parity_bytes && !a->peer_rx_paced_bytes && !a->peer_rx_paced_time_us);
    a->rx_data_bytes = UINT64_MAX - 99;
    receive_parity(a, base, 100, ack_now_us);
    CHECK(conn->close_requested && !conn->callbacks_running && !a->rx_parity_bytes);
    a->conn = NULL; teardown();
}

static void receiver_point_lifecycle(void) {
    setup(); b->link_status = 0; a->data_rtt_us = 1000000; enable_models();
    fill(a,1,1);
    a->peer_rx_paced_bytes = 10000; a->peer_rx_paced_time_us = 1000000;
    struct INFLIGHT_PACKET* packets[3]; uint32_t seq[3]; uint64_t ids[3];
    for (unsigned i = 0; i < 3; i++) {
        packets[i] = enqueue(1000); seq[i] = packets[i]->seq;
        struct ETCP_DGRAM* pkt = request(); CHECK(pkt); memory_pool_free(inst.pkt_pool,pkt);
        ids[i] = packets[i]->last_attempt_id;
        last_attempt(packets[i])->delivered_time_us = get_time_us()-10000;
    }
    const unsigned order[] = {2,0,1};
    for (unsigned j = 0; j < 3; j++) {
        unsigned i = order[j];
        etcp_tx_ack(a,seq[i],ids[i],0,11000+1000*i,1020000+20000*i);
        CHECK(a->peer_rx_paced_bytes == 13000 && a->peer_rx_paced_time_us == 1060000);
        CHECK(!b->peer_rx_paced_bytes && last_sample.interval_us >= (j+1)*20000);
    }
    unsigned calls = bbr_calls;
    etcp_tx_ack(a,seq[2],ids[2],0,UINT64_MAX,UINT64_MAX);
    etcp_tx_ack(a,999,UINT64_MAX,0,UINT64_MAX,UINT64_MAX);
    struct INFLIGHT_PACKET* anchor = (struct INFLIGHT_PACKET*)conn->input_wait_ack->head;
    CHECK(anchor && anchor->seq == 1);
    etcp_tx_ack(a,999,anchor->last_attempt_id,0,UINT64_MAX,UINT64_MAX);
    CHECK(bbr_calls == calls && a->peer_rx_paced_bytes == 13000 && a->peer_rx_paced_time_us == 1060000);
    const uint64_t invalid[][2] = {{14000,0},{0,1070000},{14000,1050000},{12000,1070000},{13000,1070000}};
    for (unsigned i = 0; i < sizeof(invalid)/sizeof(invalid[0]); i++) {
        struct INFLIGHT_PACKET* packet = enqueue(1000);
        struct ETCP_DGRAM* pkt = request(); CHECK(pkt); memory_pool_free(inst.pkt_pool,pkt);
        last_attempt(packet)->delivered_time_us = get_time_us()-10000;
        etcp_tx_ack(a,packet->seq,packet->last_attempt_id,0,invalid[i][0],invalid[i][1]);
        CHECK(a->peer_rx_paced_bytes == 13000 && a->peer_rx_paced_time_us == 1060000);
        CHECK(last_sample.interval_us >= 10000);
    }
    ack_all(); CHECK(!a->inflight_packets);
    struct INFLIGHT_PACKET* first = enqueue(1000);
    struct ETCP_DGRAM* pkt = request(); CHECK(pkt); memory_pool_free(inst.pkt_pool,pkt);
    CHECK(!a->peer_rx_paced_time_us && !last_attempt(first)->peer_rx_time_at_send);
    struct INFLIGHT_PACKET* second = enqueue(1000);
    pkt = request(); CHECK(pkt); memory_pool_free(inst.pkt_pool,pkt);
    last_attempt(first)->delivered_time_us = get_time_us()-10000;
    uint64_t after_idle = UINT64_C(3600)*1000000;
    etcp_tx_ack(a,first->seq,first->last_attempt_id,0,14000,after_idle);
    CHECK(last_sample.interval_us >= 10000 && last_sample.interval_us < 1000000);
    struct INFLIGHT_PACKET* third = enqueue(1000);
    pkt = request(); CHECK(pkt); memory_pool_free(inst.pkt_pool,pkt);
    CHECK(last_attempt(third)->peer_rx_time_at_send == after_idle);
    last_attempt(third)->delivered_time_us = get_time_us()-10000;
    etcp_tx_ack(a,third->seq,third->last_attempt_id,0,15000,after_idle+20000);
    CHECK(last_sample.interval_us == 20000);
    CHECK(second->active_attempts == 1);
    a->rx_data_bytes = 55; a->rx_data_time_us = 99;
    etcp_tx_link_reset(a,1);
    CHECK(!a->rx_data_bytes && !a->rx_data_time_us && !a->peer_rx_paced_bytes && !a->peer_rx_paced_time_us);
    check_accounting(); teardown();
}

/* Точка приёма занимает место только с положительными ACK; проверяем обе стороны границы MTU. */
static void receiver_point_wire(void) {
    setup(); b->link_status = 0; conn->got_initial_pkt = 1;
    receive_fragment(a,2,101); receive_fragment(a,2,101);
    CHECK(a->rx_data_bytes == 2 && a->ack_q->count == 1 && conn->recv_q->count == 1);
    a->rx_data_bytes = UINT64_C(0xfedcba9876543210); a->rx_data_time_us = UINT64_C(0x0011223344556677);
    const uint8_t expected[] = {0x10,0x32,0x54,0x76,0x98,0xba,0xdc,0xfe,0x77,0x66,0x55,0x44,0x33,0x22,0x11,0x00};
    mature_acks(a);
    struct ETCP_DGRAM* pkt = request(); CHECK(pkt && pkt->data[1] == 1 && !pkt->payload_len);
    CHECK(pkt->data_len == etcp_ack_section_size(1) && !memcmp(pkt->data+ETCP_ACK_BASE_SIZE+ETCP_ACK_ENTRY_SIZE,expected,16));
    memory_pool_free(inst.pkt_pool,pkt);
    receive_till(a,0,1); pkt = request(); CHECK(pkt && !pkt->data[1] && pkt->data_len == ETCP_ACK_BASE_SIZE);
    memory_pool_free(inst.pkt_pool,pkt);
    a->rx_data_bytes = 2; a->rx_data_time_us = get_time_us();
    unsigned max_body = a->mtu-WIRE_OVERHEAD(AF_INET);
    for (unsigned space = ETCP_ACK_ENTRY_SIZE+ETCP_ACK_RX_POINT_SIZE-1; space <= ETCP_ACK_ENTRY_SIZE+ETCP_ACK_RX_POINT_SIZE; space++) {
        receive_fragment(a,3+space,200+space);
        struct INFLIGHT_PACKET* packet = enqueue(max_body-ETCP_ACK_BASE_SIZE-ETCP_PAYLOAD_HEADER_SIZE-space);
        uint32_t seq = packet->seq;
        pkt = request(); CHECK(pkt && pkt->payload_len && pkt->data_len <= max_body);
        if (space == ETCP_ACK_ENTRY_SIZE+ETCP_ACK_RX_POINT_SIZE) CHECK(pkt->data[1] == 1 && pkt->data_len == max_body);
        else CHECK(!pkt->data[1] && a->ack_q->count == 1);
        memory_pool_free(inst.pkt_pool,pkt);
        if (a->ack_q->count) {
            mature_acks(a);
            pkt = request(); CHECK(pkt && pkt->data[1] == 1 && !pkt->payload_len);
            memory_pool_free(inst.pkt_pool,pkt);
        }
        ack(seq);
    }
    for (unsigned i = 100; i < 300; i++) receive_fragment(a,i,1000+i);
    mature_acks(a);
    unsigned count = (max_body-ETCP_ACK_BASE_SIZE-ETCP_ACK_RX_POINT_SIZE)/ETCP_ACK_ENTRY_SIZE;
    pkt = request(); CHECK(pkt && pkt->data[1] == count && pkt->data_len <= max_body && a->ack_q->count == 200-(int)count);
    memory_pool_free(inst.pkt_pool,pkt);
    pkt = request(); CHECK(pkt && pkt->data[1] == 200-count && !a->ack_q->count); memory_pool_free(inst.pkt_pool,pkt);
    teardown();
}

/* Усечённый feedback не подтверждает даже корректный entry, не трогает BW и не читает хвост буфера. */
static void receiver_point_truncated(void) {
    setup(); b->link_status = 0; enable_models();
    struct INFLIGHT_PACKET* packet = enqueue(1000);
    struct ETCP_DGRAM* sent = request(); CHECK(sent); memory_pool_free(inst.pkt_pool,sent);
    uint32_t seq = packet->seq; uint64_t id = packet->last_attempt_id;
    unsigned calls = bbr_calls, size = etcp_ack_section_size(1);
    for (unsigned len = ETCP_ACK_BASE_SIZE; len <= size; len++) {
        struct ETCP_DGRAM* pkt = memory_pool_alloc(inst.pkt_pool); CHECK(pkt);
        pkt->link = a; pkt->data_len = len; memset(pkt->data,0,size); pkt->data[0] = ETCP_SECTION_ACK; pkt->data[1] = 1;
        for (unsigned i = 0; i < 4; i++) pkt->data[ETCP_ACK_BASE_SIZE+i] = seq >> (8*i);
        for (unsigned i = 0; i < 2; i++) pkt->data[ETCP_ACK_BASE_SIZE+4+i] = id >> (8*i);
        pkt->data[ETCP_ACK_BASE_SIZE+ETCP_ACK_ENTRY_SIZE] = 1;
        pkt->data[ETCP_ACK_BASE_SIZE+ETCP_ACK_ENTRY_SIZE+8] = 1;
        etcp_conn_input(pkt);
        if (len < size) CHECK(a->inflight_bytes == 1000 && conn->unacked_bytes == 1000 && bbr_calls == calls);
        else CHECK(!a->inflight_bytes && !conn->unacked_bytes && bbr_calls == calls+1);
    }
    teardown();
    setup(); conn->got_initial_pkt = 1; a->rx_data_bytes = UINT64_MAX;
    receive_fragment(a,2,1); CHECK(conn->close_requested && !conn->callbacks_running && !a->ack_q->count);
    teardown();
}

static void peer_window_queries(void) {
    setup(); conn->last_delivered_id = 9; conn->last_rr_link = b;
    receive_till(b, 0, 1);
    struct ETCP_DGRAM* pkt = request(); CHECK(pkt && pkt->link == b && !pkt->payload_len && pkt->data[2] == 9);
    memory_pool_free(inst.pkt_pool, pkt); CHECK(!b->ack_reply_pending && !request()); teardown();

    setup(); conn->next_tx_id = MAX_INFLIGHT_SIZE + 1;
    struct ETCP_FRAGMENT* fragment = (struct ETCP_FRAGMENT*)queue_entry_new_from_pool(conn->io_pool); CHECK(fragment);
    fragment->ll.len = 1; fragment->ll.dgram = memory_pool_alloc(inst.data_pool); CHECK(fragment->ll.dgram);
    fragment->ll.dgram_pool = inst.data_pool;
    CHECK(queue_data_put(conn->input_queue, &fragment->ll) == 0 && conn->ack_window_timer && conn->diagnostic_peer_window_blocks == 1);
    wait_sends(1); CHECK(last_sent_request && !last_sent_payload && last_sent_link);
    receive_till(last_sent_link, MAX_INFLIGHT_SIZE, 0);
    uasync_drain_immediate(ua); // queue_resume_callback выполняется через call_soon
    DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Peer window reply: next=%u till=%u query_timer=%d input=%d send=%d callback_pending=%d",
        conn->next_tx_id, conn->rx_ack_till, !!conn->ack_window_timer, conn->input_queue->count,
        conn->input_send_q->count, !!conn->input_queue->callback_suspended);
    CHECK(!conn->ack_window_timer && !conn->input_queue->count && conn->unacked_bytes == 1);
    CHECK(conn->input_send_q->count + conn->input_wait_ack->count == 1);
    teardown();
}

static void normalizer_receive(struct ETCP_CONN* c, struct ll_entry* entry) {
    CHECK(entry->len == 2 && entry->dgram[0] == 253 && received < sizeof(received_values));
    received_values[received++] = entry->dgram[1];
    queue_dgram_free(entry); queue_entry_free(entry);
    if (receive_action == 1) etcp_conn_reinit_id(c, "callback reset", c->reset_id + 1);
    if (receive_action == 2) etcp_connection_close(c);
}

static void receive_messages(struct ETCP_LINK* link, uint32_t seq, unsigned count) {
    CHECK(count && count <= 3);
    struct ETCP_DGRAM* pkt = memory_pool_alloc(inst.pkt_pool); CHECK(pkt);
    memset(pkt, 0, sizeof(*pkt)); pkt->link = link; pkt->data_len = ETCP_PAYLOAD_HEADER_SIZE + 4 * count;
    pkt->data[0] = ETCP_SECTION_PAYLOAD;
    for (unsigned i = 0; i < 4; i++) pkt->data[1+i] = seq >> (8*i);
    pkt->data[5] = (uint8_t)seq;
    test_write_le(pkt->data + 7, test_serial(1, link->remote_link_id, link->rx_order.highest + 1), 8);
    for (unsigned i = 0; i < count; i++) {
        unsigned offset = ETCP_PAYLOAD_HEADER_SIZE + 4*i;
        pkt->data[offset] = 2; pkt->data[offset+2] = 253; pkt->data[offset+3] = 0x20+i;
    }
    etcp_conn_input(pkt);
}

static void ack_group_deadline(void) {
    setup(); conn->got_initial_pkt = 1;
    ack_now_us = get_time_us(); ack_clock_active = capture_ack_timer = 1;
    uint64_t begin = ack_now_us;
    a->ack_group = 3; a->ack_hold_us = 12000;
    // Шейпер освободится раньше срока группы. ACK_TILL сохраняет её срок, даже если на приёме путь был занят.
    b->link_status = 0;
    a->shaper_timer = uasync_set_timeout(ua, 40, a, shaper_ready, "test_group_pacing"); CHECK(a->shaper_timer);
    receive_messages(a, 1, 1);
    CHECK(conn->ack_resp_deadline_us == begin + 12000 && conn->ack_till_deadline_us == begin + 12000);
    uasync_cancel_timeout(ua, a->shaper_timer); a->shaper_timer = NULL;
    b->link_status = 1;
    ack_now_us += 4000; a->ack_group = 8; a->ack_hold_us = 20000;
    receive_messages(a, 2, 1);
    CHECK(!request() && conn->ack_resp_deadline_us == begin + 12000);
    receive_messages(a, 3, 1);
    struct ETCP_DGRAM* pkt = request();
    CHECK(pkt && pkt->link == a && pkt->data[1] == 3 && !conn->ack_till_deadline_us && !conn->ack_resp_timer);
    memory_pool_free(inst.pkt_pool, pkt);
    receive_messages(a, 4, 1);
    CHECK(conn->ack_resp_deadline_us == ack_now_us + 20000);
    // Быстрый второй путь может продвинуть общую границу, сохраняя срок точных ACK первого.
    receive_messages(b, 5, 1);
    ack_now_us += ETCP_ACK_DELAY_US;
    pkt = request(); CHECK(pkt && pkt->link == b && pkt->data[1] == 1 && !conn->ack_till_deadline_us);
    memory_pool_free(inst.pkt_pool, pkt);
    ack_now_us = begin + 23999; CHECK(!request());
    ack_now_us++; pkt = request(); CHECK(pkt && pkt->link == a && pkt->data[1] == 1);
    memory_pool_free(inst.pkt_pool, pkt);
    receive_messages(a, 6, 1); a->ack_reply_pending = 1;
    pkt = request(); CHECK(pkt && pkt->link == a && pkt->data[1] == 1);
    memory_pool_free(inst.pkt_pool, pkt);
    etcp_tx_link_reset(a, 0); CHECK(!a->ack_group && !a->ack_hold_us);
    DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "ACK groups: fixed first deadline, full batch, alternate path, urgent reply and reset PASS");
    teardown();
}

static void confirm_test_session(void) {
    etcp_session_cancel(conn); conn->session_required = 0; etcp_conn_ready(conn);
}

static void normalizer_rx_oom(void) {
    for (unsigned nth = 1; nth <= 2; nth++) {
        setup(); CHECK(etcp_bind(&inst, 253, normalizer_receive) == 0);
        uint64_t epoch = conn->reset_id;
        fail_rx_message_at = nth; receive_messages(a, 1, 3);
        CHECK(!fail_rx_message_at && received == nth-1 && conn->reset_id != epoch);
        CHECK(conn->reinit_pending && conn->session_required && conn->session_timer && !conn->initialized);
        CHECK(!conn->last_delivered_id && !conn->recv_q->count && !conn->output_queue->count && !a->ack_q->count);
        CHECK(!conn->normalizer->recvpart && !conn->normalizer->output->count && !conn->active_attempts);
        CHECK(a->link_status && b->link_status && conn->links_up);
        confirm_test_session(); receive_messages(a, 1, 1);
        CHECK(received == nth && received_values[nth-1] == 0x20 && !conn->reinit_pending);
        teardown();
    }
}

static void normalizer_tx_oom(void) {
    for (unsigned fault = 0; fault < 6; fault++) {
        setup(); uint64_t epoch = conn->reset_id;
        struct ll_entry* entry = ll_alloc_lldgram(64); CHECK(entry); entry->len = 64; memset(entry->dgram, 253, 64);
        if (fault == 0) fail_rx_data = 1;
        if (fault == 1) fail_rx_fragment = 1;
        if (fault == 2) fail_tx_inflight = 1;
        if (fault == 3) fail_normalizer_timer = 1;
        if (fault == 4) {
            conn->input_queue->callback_suspended = 1;
            struct ll_entry* busy = ll_alloc_lldgram(1); CHECK(busy); busy->len = 1;
            CHECK(queue_data_put(conn->input_queue, busy) == 0); fail_normalizer_waiter = 1;
        }
        if (fault == 5) queue_set_size_limit(conn->input_queue, 0);
        CHECK(etcp_send(conn, entry) == 0); uasync_drain_immediate(ua);
        DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Normalizer TX fault=%u reset=%u pending=%u timer=%d DATA_sends=%u",
            fault, conn->reset_count, conn->reinit_pending, !!conn->session_timer, sends);
        CHECK(conn->reset_id != epoch && conn->reinit_pending && conn->session_timer);
        CHECK(!conn->unacked_bytes && !conn->active_attempts && !conn->input_queue->count && !sends);
        CHECK(!conn->normalizer->input->count && !conn->normalizer->data && !conn->normalizer->flush_timer);
        CHECK(!fail_rx_data && !fail_rx_fragment && !fail_tx_inflight && !fail_normalizer_timer && !fail_normalizer_waiter);
        queue_set_size_limit(conn->input_queue, -1); confirm_test_session();
        entry = ll_alloc_lldgram(16); CHECK(entry); entry->len = 16; memset(entry->dgram, 253, 16);
        CHECK(etcp_send(conn, entry) == 0); wait_sends(1); ack_all(); teardown();
    }
}

static void normalizer_callback_abort(void) {
    for (unsigned deferred = 0; deferred < 2; deferred++) for (unsigned action = 1; action <= 2; action++) {
        setup(); CHECK(etcp_conn_ref_take(conn) == 0); CHECK(etcp_bind(&inst, 253, normalizer_receive) == 0);
        queue_set_callback_defer(conn->normalizer->output, deferred); receive_action = action;
        receive_messages(a, 1, 2); uasync_drain_immediate(ua);
        CHECK(received == 1 && received_values[0] == 0x20 && !conn->callbacks_running);
        if (action == 1) CHECK(conn->reinit_pending && !conn->last_delivered_id && !conn->normalizer->output->count);
        else CHECK(conn->state == 2 && !conn->normalizer && !conn->links);
        etcp_conn_ref_free(conn); teardown();
    }
}

static void ignored_queue_callback(struct ll_queue* q, void* arg) { (void)q; ++*(unsigned*)arg; }

static void reset_without_allocation(void) {
    setup(); fill(a, 1, 64); unsigned notifications = 0;
    struct ll_queue* queues[] = {conn->input_queue, conn->output_queue, conn->recv_q};
    for (unsigned i = 0; i < 3; i++) {
        queue_set_callback(queues[i], NULL, NULL);
        struct ETCP_FRAGMENT* frag = (struct ETCP_FRAGMENT*)queue_entry_new_from_pool(conn->io_pool); CHECK(frag);
        frag->seq = 4+i; frag->ll.len = 8; frag->ll.dgram = memory_pool_alloc(inst.data_pool); CHECK(frag->ll.dgram);
        frag->ll.dgram_pool = inst.data_pool;
        CHECK((i == 2 ? queue_data_put_with_index(queues[i], &frag->ll) : queue_data_put(queues[i], &frag->ll)) == 0);
    }
    struct PKTNORM* pn = conn->normalizer;
    queue_set_callback(pn->input, NULL, NULL); queue_set_callback(pn->output, NULL, NULL);
    CHECK(queue_data_put(pn->input, ll_alloc_lldgram(10)) == 0);
    CHECK(queue_data_put(pn->output, ll_alloc_lldgram(12)) == 0);
    CHECK(queue_waiter_wait(conn->input_queue, &pn->input_waiter_handle, ignored_queue_callback, &notifications) == 0);
    queue_set_empty_callback(pn->input, ignored_queue_callback, &notifications);
    queue_set_on_get(pn->input, ignored_queue_callback, &notifications);
    pn->data = memory_pool_alloc(inst.data_pool); CHECK(pn->data); pn->data_ptr = 20;
    pn->recvpart = ll_alloc_lldgram(32); CHECK(pn->recvpart); pn->recvpart->len = 3;
    no_alloc = 1; etcp_conn_reset(conn); no_alloc = 0;
    CHECK(!unexpected_alloc && !conn->active_attempts && !conn->unacked_bytes && !conn->input_wait_ack->count);
    CHECK(!pn->data && !pn->recvpart && !pn->input->count && !pn->output->count && !pn->input_waiter_handle.internal);
    uasync_drain_immediate(ua); CHECK(!notifications); teardown();
}

static void restart_allocation_failures(void) {
    for (unsigned fault = 0; fault < 4; fault++) {
        setup(); CHECK(etcp_conn_ref_take(conn) == 0);
        if (fault < 2) fail_session_timer_at = fault + 1;
        if (fault == 2) fail_rng = 1;
        etcp_conn_fatal_reinit(conn, "restart fault injection");
        if (fault == 1) test_clock_next_timer(ua);
        if (fault == 3) {
            uint64_t epoch = conn->reset_id; fail_alloc = 1;
            test_clock_next_timer(ua); CHECK(!fail_alloc && conn->session_timer && !session_sends);
            test_clock_next_timer(ua); CHECK(session_sends == 2 && conn->reset_id == epoch && !conn->close_requested);
        } else {
            CHECK(conn->close_requested && !fail_session_timer_at && !fail_rng);
            uasync_drain_immediate(ua); CHECK(conn->state == 2 && !conn->session_timer);
        }
        etcp_conn_ref_free(conn); teardown();
    }
}

/* Проходит настоящий wire decoder: номер может совпадать у разных seq, нулевой запрещён. */
static void receive_attempt_number(struct ETCP_LINK* link, uint32_t seq, uint16_t number) {
    struct ETCP_DGRAM* pkt = memory_pool_alloc(inst.pkt_pool); CHECK(pkt);
    pkt->link = link; pkt->data_len = etcp_ack_section_size(1);
    memset(pkt->data,0,pkt->data_len); pkt->data[0] = ETCP_SECTION_ACK; pkt->data[1] = 1;
    for (unsigned i = 0; i < 4; i++) pkt->data[ETCP_ACK_BASE_SIZE+i] = seq >> (8*i);
    pkt->data[ETCP_ACK_BASE_SIZE+4] = number; pkt->data[ETCP_ACK_BASE_SIZE+5] = number >> 8;
    etcp_conn_input(pkt); check_accounting();
}

// Общий ACK без списка допускает пробу только при закрытии всех DATA на единственном пути.
static void udp_till_probe(void) {
    enum { COMPLETE, PARTIAL, DUPLICATE, OTHER_PATH, OLD_EPOCH, SPEED };
    for (unsigned test = COMPLETE; test <= SPEED; test++) {
        setup(); enable_models();
        struct ETCP_SOCKET udp = {0};
        a->conn = &udp;
        CHECK(!adaptive_init(a));
        etcp_tx_link_reset(a, 0);
        struct adaptive_path* u = a->adaptive;
        uint32_t mss = conn->normalizer->frag_size;
        u->policy = test == SPEED ? ADAPTIVE_SPEED : ADAPTIVE_LATENCY;
        a->bbr->min_rtt_us = a->bbr->udp.baseline_us = 100000;
        a->bbr->udp.safe_cwnd = 12*mss;
        a->bbr->udp.safe_rate = 400000;
        ack_now_us = get_time_us(); ack_clock_active = 1;
        fill(a, 1, 100);
        if (test == PARTIAL) { ack_now_us += 5000; fill(a, 1, 100); }
        if (test != OTHER_PATH) a->next = NULL;
        ack_now_us += 150000;
        a->tx_stalled = 1; a->tx_stalled_since_us = ack_now_us;
        CHECK(adaptive_stall(u, a) && a->inflight_lim_bytes == mss);
        if (test == OLD_EPOCH) u->history[1].tx.serial ^= UINT64_C(1) << 40;
        if (test == DUPLICATE) { etcp_ack_recv(conn, 1); conn->rx_ack_till = 1; }
        uint64_t progress = u->progress_us;
        ack_now_us += 20000;
        struct ETCP_DGRAM* pkt = memory_pool_alloc(inst.pkt_pool); CHECK(pkt);
        pkt->link = a; pkt->data_len = ETCP_ACK_BASE_SIZE;
        memset(pkt->data, 0, pkt->data_len); pkt->data[0] = ETCP_SECTION_ACK;
        test_write_le(pkt->data + 2, 1, 4);
        etcp_conn_input(pkt);
        CHECK(conn->rx_ack_till == 1 && u->till_probe == (test == COMPLETE));
        CHECK(a->inflight_lim_bytes == (test == COMPLETE ? 4 : 1)*mss && a->bbr_model_pacing == 400000);
        CHECK(adaptive_waiting(u, a) && u->progress_us == progress && !u->recovered_bytes);
        a->next = b;
        ack_all();
        a->conn = NULL; teardown();
    }
    DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Adaptive ACK_TILL probe: complete, partial, duplicate, multipath, epoch and policy PASS");
}

// ACK второй DATA обогнал первую. Для скорости первая точка устарела, индивидуальный RTT обеих DATA точен.
static void udp_reordered_recovery_rtt(void) {
    setup(); enable_models();
    struct ETCP_SOCKET udp = {0};
    a->conn = &udp;
    CHECK(!adaptive_init(a));
    etcp_tx_link_reset(a, 0);
    uint32_t mss = conn->normalizer->frag_size;
    struct adaptive_path* u = a->adaptive;
    a->bbr->min_rtt_us = a->bbr->udp.baseline_us = 100000;
    a->bbr->udp.safe_cwnd = 12*mss;
    a->bbr->udp.safe_rate = 400000;
    ack_now_us = get_time_us(); ack_clock_active = 1;
    a->tx_stalled = 1; a->tx_stalled_since_us = ack_now_us;
    CHECK(adaptive_stall(u, a));
    u->till_probe = 1;
    ack_now_us += 1000;
    fill(a, 1, 100);
    ack_now_us += 1000;
    fill(a, 1, 100);
    struct adaptive_group g = {0};
    struct bbr_forward_sample forward = {0};
    ack_now_us += 100000;
    uint64_t created = ack_now_us - 49000;
    for (unsigned seq = 2; seq; seq--)
        etcp_tx_ack_entry(a, seq, etcp_tx_attempt_id(seq, 1), 1000, 200, created-1000, created, ack_now_us, &forward, &g);
    CHECK(g.count == 2 && g.delivered == 200 && g.acked == 100 && g.max_rtt_us == 99000);
    CHECK(g.recovery_bytes == 200 && g.recovery_rtt_us == 100000);
    etcp_tx_ack_finish(a, &g, 1);
    CHECK(u->recovered_bytes == 200 && u->stall_us);
    a->conn = NULL; teardown();
    DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Adaptive reordered ACKs: two RTT samples, one rate sample PASS");
}

// На узком обратном пути первая группа теряется. Дожидаемся следующей без выхода за срок RTO.
static void udp_grouped_ack_rto(void) {
    for (unsigned missing = 0; missing < 2; missing++) {
        setup(); enable_models(); b->link_status = 0;
        struct ETCP_SOCKET udp = {0}; a->conn = &udp;
        CHECK(!adaptive_init(a));
        etcp_tx_link_reset(a, 0);
        ack_now_us = get_time_us(); ack_clock_active = 1;
        a->rtt_last = 0;
        a->adaptive->hold_us = 50000;
        CHECK(etcp_tx_rto_us(a) == 1000000);
        a->data_rtt_us = 23000;
        CHECK(etcp_tx_rto_us(a) == 30600); // Группировка на таком RTT отключена.
        a->data_rtt_us = 200001; a->data_jitter_us = 1;
        CHECK(etcp_tx_rto_us(a) == 243003); // 20 мс на группу укладываются в обычный запас.
        a->data_rtt_us = 150000; a->data_jitter_us = 0;
        a->adaptive->hold_us = 15000;
        CHECK(etcp_tx_rto_us(a) == 183000);
        fill(a, 1, 1000);
        uint64_t start = ack_now_us;
        CHECK(captured_rto_callback && a->retrans_timer && a->retrans_deadline_us == start+183000);
        a->adaptive->hold_us = 50000;
        CHECK(etcp_tx_rto_us(a) == 190500 && a->data_rtt_us == 150000); // Удержание ограничено 1/8 RTT.
        ack_now_us = a->retrans_deadline_us;
        uasync_cancel_timeout(ua, a->retrans_timer);
        captured_rto_callback(a);
        CHECK(!conn->diagnostic_rtos && a->inflight_packets == 1 && a->retrans_deadline_us == start+190500);
        ack_now_us = a->retrans_deadline_us - 1;
        if (missing) {
            ack_now_us++;
            uasync_cancel_timeout(ua, a->retrans_timer);
            captured_rto_callback(a);
            CHECK(!a->retrans_timer && conn->input_send_q->count == 1 && !a->inflight_packets);
        }
        ack(1);
        CHECK(!conn->unacked_bytes && !a->retrans_timer && conn->diagnostic_rtos == missing);
        DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Grouped ACK RTO 183000->190500 us, next group missing=%u PASS", missing);
        a->conn = NULL; teardown();
    }
}

/* Очередь начинается с небольшой DATA, за ней три повтора, которые пока не входят в окно.
 * Граница молчания проходит после выбора DATA, но до конца просмотра повторов. */
static void udp_silence_during_scan(void) {
    setup(); enable_models(); b->link_status = 0;
    struct ETCP_SOCKET udp = {0}; a->conn = &udp;
    CHECK(!adaptive_init(a));
    etcp_tx_link_reset(a, 0);
    ack_now_us = get_time_us(); ack_clock_active = 1;
    a->rtt_last = 0; a->data_rtt_us = 4000;
    for (unsigned i = 0; i < 4; i++) {
        if (i == 3) ack_now_us += 1000;
        struct ETCP_DGRAM pkt = {.link = a, .attempt = etcp_tx_prepare(a, enqueue(i == 3 ? 100 : 500))};
        CHECK(pkt.attempt);
        etcp_tx_complete(&pkt, 1);
    }
    struct INFLIGHT_PACKET* fresh = enqueue(50);
    ack_now_us = a->retrans_deadline_us;
    uasync_cancel_timeout(ua, a->retrans_timer); captured_rto_callback(a);
    CHECK(a->tx_stalled && a->queued_retries == 3 && a->inflight_packets == 1 && conn->input_send_q->head == &fresh->ll);
    a->inflight_lim_bytes = 200;
    a->adaptive->answer_us = ack_now_us - 99;
    a->adaptive->gap_us = 100;
    a->timeline.chosen = 0;
    advance_after_choice = 1;
    struct ETCP_DGRAM* pkt = etcp_request_pkt(conn);
    DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Silence during send scan DATA=%u queued=%u flight=%u check_in_us=%llu",
        pkt ? pkt->payload_len : 0, a->queued_retries, a->inflight_packets,
        (unsigned long long)(a->adaptive->check_us ? a->adaptive->check_us - ack_now_us : 0));
    CHECK(!advance_after_choice && pkt && pkt->attempt && pkt->attempt->seq == fresh->seq && !a->adaptive->check_us);
    etcp_tx_complete(pkt, 1);
    memory_pool_free(inst.pkt_pool, pkt);
    CHECK(!request() && a->adaptive->check_us == ack_now_us + 5000 && a->retry_due_us == a->adaptive->check_us);
    ack_all();
    for (unsigned seq = 1; seq <= 3; seq++) ack(seq);
    a->conn = NULL; teardown();
}

// Срок раннего повтора уже назначен, но до него включилась защита от молчания.
static void udp_silence_with_timer(void) {
    expire_tail(3); enable_models();
    struct ETCP_SOCKET udp = {0}; a->conn = &udp;
    CHECK(!adaptive_init(a));
    etcp_tx_link_start_bbr(a);
    ack_now_us = get_time_us(); ack_clock_active = 1;
    etcp_tx_defer_retries(a, ack_now_us + 1000);
    enqueue(50);
    struct ETCP_DGRAM* pkt = request();
    DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Silence with deferred retry DATA=%u queued=%u probe=%u check_in_us=%llu",
        pkt ? pkt->payload_len : 0, a->queued_retries, a->retry_probe, (unsigned long long)(a->adaptive->check_us - ack_now_us));
    CHECK(!pkt && a->retry_probe && a->adaptive->check_us == ack_now_us + 5000 && a->retry_due_us == ack_now_us + 1000);
    ack_now_us += 1000;
    uasync_cancel_timeout(ua, a->retrans_timer); captured_rto_callback(a);
    CHECK(!request() && a->retry_due_us == ack_now_us + 4000);
    ack_now_us += 4000;
    uasync_cancel_timeout(ua, a->retrans_timer); captured_rto_callback(a);
    pkt = request();
    CHECK(pkt && pkt->payload_len == 100 && a->inflight_packets == 1 && a->queued_retries == 2);
    memory_pool_free(inst.pkt_pool, pkt);
    ack_all();
    for (unsigned seq = 1; seq <= 4; seq++) ack(seq);
    a->conn = NULL; teardown();
}

/* Четыре одновременных RTO дают один шаг. Новая отправка без ответа даёт следующий.
 * Ответ на проверку ускоряет таймер, но сам по себе не подтверждает DATA. */
static void udp_silent_rto(void) {
    const uint32_t waits[] = {10000, 40000, 160000, 640000, 2560000, 3000000, 3000000};
    for (unsigned probe = 0; probe < 2; probe++) {
        setup(); enable_models(); b->link_status = 0;
        struct ETCP_SOCKET udp = {0}; a->conn = &udp;
        CHECK(!adaptive_init(a));
        etcp_tx_link_reset(a, 0);
        ack_now_us = get_time_us(); ack_clock_active = 1;
        a->rtt_last = 0; a->data_rtt_us = 4000;
        // Передаём одной пачкой в обход pacing, чтобы у всех попыток был одинаковый срок.
        for (unsigned i = 0; i < 4; i++) {
            struct ETCP_DGRAM pkt = {.link = a, .attempt = etcp_tx_prepare(a, enqueue(500))};
            CHECK(pkt.attempt);
            etcp_tx_complete(&pkt, 1);
        }
        for (unsigned i = 0; i + 1 < sizeof(waits)/sizeof(waits[0]); i++) {
            uint64_t deadline = ack_now_us + waits[i];
            if (i) {
                // Проверка связи использует тот же таймер и срабатывает раньше срока DATA.
                CHECK(a->retry_due_us == ack_now_us + (i == 1 ? 10000 : 20000));
                CHECK(a->retrans_timer && a->retrans_deadline_us == a->retry_due_us);
                ack_now_us = a->retrans_deadline_us;
                uasync_cancel_timeout(ua, a->retrans_timer); captured_rto_callback(a);
                CHECK(!a->retry_due_us && a->inflight_packets == 1 && conn->diagnostic_rtos == 3 + i);
            }
            DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Silent UDP step=%u DATA deadline=%llu expected=%llu RTO=%u", i,
                (unsigned long long)a->retrans_deadline_us, (unsigned long long)deadline, etcp_tx_rto_us(a));
            CHECK(captured_rto_callback && a->retrans_timer && a->retrans_deadline_us == deadline);
            ack_now_us = deadline;
            uasync_cancel_timeout(ua, a->retrans_timer); captured_rto_callback(a);
            CHECK(a->tx_stalled && conn->diagnostic_rtos == 4 + i && a->queued_retries == 4);
            CHECK(etcp_tx_rto_us(a) == waits[i+1] && a->data_rtt_us == 4000 && etcp_tx_rto_us(b) == 10000);
            CHECK(etcp_tx_base_rto_us(a) == 10000 && etcp_rs_budget_us(a) == 14000);
            if (!i) CHECK(adaptive_stall(a->adaptive, a) && a->adaptive->stall_rto_us == 10000);
            struct INFLIGHT_PACKET* head = (struct INFLIGHT_PACKET*)conn->input_send_q->head;
            struct ETCP_DGRAM pkt = {.link = a, .attempt = etcp_tx_prepare(a, head)};
            CHECK(pkt.attempt);
            etcp_tx_complete(&pkt, 1);
        }
        a->data_rtt_us = 3000000;
        CHECK(etcp_tx_rto_us(a) == 3603000); // Ограничен только добавочный срок.
        a->data_rtt_us = 4000;
        ack_now_us += 4000;
        if (probe) {
            struct adaptive_group empty = {0};
            CHECK(a->adaptive->check_us && a->retrans_deadline_us == ack_now_us + 16000);
            etcp_tx_ack_finish(a, &empty, 0);
            CHECK(a->tx_stalled && a->inflight_packets == 1 && !a->adaptive->progress_us);
            CHECK(etcp_tx_rto_us(a) == 10000 && a->retrans_deadline_us == ack_now_us + 6000);
        }
        ack_all();
        CHECK(!a->adaptive->rto_backoff_us && !a->tx_stalled && !a->inflight_packets);
        for (unsigned seq = 1; seq <= 4; seq++) ack(seq);
        CHECK(!a->retrans_timer && !a->queued_retries);
        DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Silent UDP RTO 10..3000 ms, resumed by %s PASS", probe ? "probe" : "DATA ACK");
        a->conn = NULL; teardown();
    }
}

/* Удержание ACK временно увеличивает RTO без изменения сетевого RTT. */
static void udp_jitter_rto(void) {
    setup(); b->link_status = 0; conn->got_initial_pkt = 1; enable_models();
    struct ETCP_SOCKET udp = {0};
    a->conn = &udp;
    ack_now_us = get_time_us(); ack_clock_active = 1;
    fill(a, 1, 1000);
    struct INFLIGHT_PACKET* packet = (struct INFLIGHT_PACKET*)conn->input_wait_ack->head;
    ack_now_us += 11500;
    etcp_tx_ack_at(a, packet->seq, packet->last_attempt_id, 9000, 0, 0, ack_now_us - 1300, ack_now_us, NULL);
    CHECK(a->data_rtt_us == 2500 && etcp_tx_rto_us(a) == 13500);
    ack_now_us += 100000;
    CHECK(etcp_tx_rto_us(a) == 12500);
    ack_now_us += 250000;
    CHECK(etcp_tx_rto_us(a) == 10000);
    DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "UDP jitter RTO feedback=11500 hold=9000 RTT=2500 RTO=13500->12500->10000");
    a->conn = NULL; teardown();

    // При чередовании RTT 40/70 мс быстрые ACK приходят пачкой до следующих медленных.
    setup(); b->link_status = 0; conn->got_initial_pkt = 1; a->conn = &udp;
    ack_now_us = get_time_us(); ack_clock_active = 1;
    const unsigned delays[] = {40000, 76000, 40000, 2000};
    for (unsigned batch = 0; batch < 4; batch++) {
        if (batch == 1) ack_now_us += 4000000; // Стартовый запас уже исчерпан, должен работать измеренный пик.
        fill(a, batch < 2 ? 1 : 48, 100);
        ack_now_us += delays[batch];
        while (conn->input_wait_ack->head) {
            packet = (struct INFLIGHT_PACKET*)conn->input_wait_ack->head;
            etcp_tx_ack_at(a, packet->seq, packet->last_attempt_id, 0, 0, 0, ack_now_us - 1000, ack_now_us, NULL);
        }
        DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "UDP RTO batch=%u ack_budget_us=%u srtt_us=%u jitter_us=%u floor_us=%u RTO_us=%u",
            batch, delays[batch], a->data_rtt_us, a->data_jitter_us, a->data_rto_floor_us, etcp_tx_rto_us(a));
        if (batch == 0) CHECK(etcp_tx_rto_us(a) >= 76000);
        if (batch == 2) CHECK(a->data_rtt_us < 41000 && etcp_tx_rto_us(a) >= 76000);
        if (batch == 3) CHECK(etcp_tx_rto_us(a) <= 20000);
    }
    a->conn = NULL; teardown();
}

// Один пропуск и повтор не должны разворачивать обе длинные серии. К встречной DATA по-прежнему
// прикрепляем всё, что помещается. При отказе отправки очередь остаётся неизменной.
static void ack_split_series(void) {
    enum { STANDALONE, PIGGYBACK, SHORT, IPV6 };
    for (unsigned test = STANDALONE; test <= IPV6; test++) {
        setup(); enable_models(); b->link_status = 0; conn->got_initial_pkt = 1;
        struct ETCP_SOCKET udp = {0}; a->conn = &udp;
        CHECK(!adaptive_init(a));
        etcp_tx_link_reset(a, 0);
        if (test == IPV6) a->remote_addr.ss_family = AF_INET6;
        ack_clock_active = 1;
        ack_now_us = UINT64_C(5000000000);
        // 20 смежных записей окупают дополнительный IPv4 ACK, для IPv6 нужно больше.
        unsigned head = test == SHORT ? 19 : 20;
        unsigned tail = test == SHORT || test == IPV6 ? 0 : 25;
        unsigned count = head+5+tail;
        for (unsigned i = 0; i < count; i++) {
            uint32_t seq = i+1+(i >= head);
            CHECK(!etcp_tx_queue_ack(a, seq, etcp_tx_attempt_id(seq, i == head+4 ? 2 : 1)));
            ack_now_us++;
        }
        a->rx_data_bytes = 123456;
        a->rx_data_time_us = ack_now_us;
        ack_now_us += ETCP_ACK_DELAY_US;
        if (test == PIGGYBACK) enqueue(100);
        else {
            struct ETCP_DGRAM* failed = etcp_request_pkt(conn);
            CHECK(failed && failed->ack_count == (test == STANDALONE ? head : count));
            etcp_tx_complete(failed, 0);
            memory_pool_free(inst.pkt_pool, failed);
            CHECK(a->ack_q->count == (int)count);
        }
        unsigned done = 0;
        for (unsigned part = 0; done < count; part++) {
            struct ETCP_DGRAM* pkt = request();
            unsigned n = test != STANDALONE ? count : part == 0 ? head : part == 1 ? 5 : tail;
            CHECK(pkt && !!pkt->payload_len == (test == PIGGYBACK) && pkt->data[1] == n && pkt->ack_count == n);
            CHECK(!!(pkt->data[ETCP_ACK_MARKS_AT] & ETCP_ACK_COMPACT) == (test == STANDALONE && part != 1));
            CHECK(etcp_ack_wire_size(pkt->data) <= pkt->data_len && pkt->data_len + WIRE_OVERHEAD(a->remote_addr.ss_family) <= a->mtu);
            struct etcp_ack_point point;
            CHECK(etcp_ack_read_point(pkt->data, &point) && point.time_us == a->rx_data_time_us && point.bytes == a->rx_data_bytes);
            for (unsigned i = 0; i < n; i++, done++) {
                struct etcp_ack_item item = etcp_ack_read_item(pkt->data, i);
                CHECK(item.seq == done+1+(done >= head) && item.attempt == (done == head+4 ? 2 : 1));
                CHECK(item.delay_us == ETCP_ACK_DELAY_US + count-done);
            }
            memory_pool_free(inst.pkt_pool, pkt);
            CHECK(a->ack_q->count == (int)(count-done));
        }
        if (test == PIGGYBACK) ack_all();
        DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "ACK split case=%u entries=%u ordered, exact and committed once PASS", test, done);
        a->conn = NULL; teardown();
    }
}

// Две границы в 16 бит проверяем независимо. При смене формата сохраняются все записи и точная попытка.
static void ack_compact_boundaries(void) {
    enum { WRAP, LONG_WAIT, OLD_POINT, GAP, RETRY, REPAIRED };
    for (unsigned test = WRAP; test <= REPAIRED; test++) {
        setup(); b->link_status = 0; conn->got_initial_pkt = 1;
        ack_clock_active = 1; ack_now_us = UINT64_C(5000000000);
        uint32_t seq = test == GAP ? 1 : 0;
        unsigned attempt = test == RETRY ? 2 : 1;
        CHECK(!etcp_tx_queue_ack(a, UINT32_MAX, etcp_tx_attempt_id(UINT32_MAX, 1)));
        uint64_t id = etcp_tx_attempt_id(seq, attempt);
        CHECK(!(test == REPAIRED ? etcp_tx_queue_rs_ack(a, seq, id) : etcp_tx_queue_ack(a, seq, id)));
        uint32_t wait = UINT16_MAX + (test == LONG_WAIT);
        ack_now_us += wait;
        a->rx_data_bytes = UINT64_C(5000000001);
        a->rx_data_time_us = ack_now_us - UINT16_MAX - (test == OLD_POINT);
        struct ETCP_DGRAM* pkt = request();
        CHECK(pkt && pkt->data[1] == 2 && !a->ack_q->count);
        CHECK(!!(pkt->data[ETCP_ACK_MARKS_AT] & ETCP_ACK_COMPACT) == (test == WRAP));
        CHECK(pkt->data_len == (test == WRAP ? etcp_ack_compact_size(2) : etcp_ack_section_size(2)));
        struct etcp_ack_point point;
        CHECK(etcp_ack_read_point(pkt->data, &point) && point.bytes == a->rx_data_bytes);
        CHECK(point.time_us == a->rx_data_time_us && point.created_us == ack_now_us);
        struct etcp_ack_item first = etcp_ack_read_item(pkt->data, 0), second = etcp_ack_read_item(pkt->data, 1);
        CHECK(first.seq == UINT32_MAX && first.attempt == 1 && first.delay_us == wait);
        CHECK(second.seq == seq && second.attempt == attempt && second.delay_us == (test == REPAIRED ? ETCP_ACK_RS_RECOVERED : wait));
        DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "ACK boundaries case=%u size=%u delay_us=%u seq=%u attempt=%u",
            test, (unsigned)pkt->data_len, second.delay_us, second.seq, second.attempt);
        memory_pool_free(inst.pkt_pool, pkt); teardown();
    }
}

/* Один ACK snapshot точно восстанавливает оба приёма, включая времена далеко за оборотом старых uint16 clocks. */
static void ack_timing_batch(void) {
    setup(); b->link_status = 0; conn->got_initial_pkt = 1;
    ack_clock_active = 1; ack_now_us = UINT64_C(5000000000);
    uint64_t first = ack_now_us;
    receive_fragment(a,2,1); ack_now_us += 1234;
    receive_fragment(a,3,1); ack_now_us += ETCP_ACK_DELAY_US;
    struct ETCP_DGRAM* pkt = request(); CHECK(pkt && pkt->data[1] == 2);
    CHECK((pkt->data[ETCP_ACK_MARKS_AT] & ETCP_ACK_COMPACT) && pkt->data_len == etcp_ack_compact_size(2));
    struct etcp_ack_point point;
    CHECK(etcp_ack_read_point(pkt->data, &point) && point.time_us == a->rx_data_time_us && point.created_us == ack_now_us);
    uint64_t created = point.created_us;
    for (unsigned n = 0; n < 2; n++) {
        struct etcp_ack_item item = etcp_ack_read_item(pkt->data, n);
        CHECK(item.seq == 2+n && item.attempt == 1 && created - item.delay_us == first + n * 1234);
    }
    DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "ACK timing batch: snapshot=%llu first=%llu second=%llu exact",
        (unsigned long long)created, (unsigned long long)first, (unsigned long long)(first+1234));
    memory_pool_free(inst.pkt_pool,pkt); teardown();
}

/* Полный wire-ACK: асимметрия направлений сохраняется независимо от смещения часов; malformed time не ломает доставку. */
static void ack_timing_clocks(void) {
    const int64_t offsets[] = {INT64_C(3000000000), -INT64_C(3000000000)};
    for (unsigned k = 0; k < 2; k++) {
        struct ETCP_ACK_TIMING previous = {0};
        for (unsigned direction = 0; direction < 2; direction++) {
            setup(); b->link_status = 0; conn->got_initial_pkt = 1; enable_models();
            ack_clock_active = 1; ack_now_us = UINT64_C(5000000000);
            fill(a,1,1000);
            struct INFLIGHT_PACKET* packet = (struct INFLIGHT_PACKET*)conn->input_wait_ack->head;
            struct ETCP_TX_ATTEMPT* attempt = last_attempt(packet);
            uint32_t seq = packet->seq; uint64_t id = attempt->attempt_id, sent = attempt->sent_at_us;
            uint32_t forward = direction ? 100000 : 10000, backward = direction ? 10000 : 100000;
            uint64_t peer_data = (int64_t)sent + offsets[k] + forward, peer_ack = peer_data + 2000;
            ack_now_us = sent + forward + 2000 + backward;
            for (unsigned duplicate = 0; duplicate < 2; duplicate++) {
                struct ETCP_DGRAM* pkt = memory_pool_alloc(inst.pkt_pool); CHECK(pkt);
                unsigned size = etcp_ack_section_size(1); memset(pkt,0,sizeof(*pkt)+size);
                pkt->link = a; pkt->data_len = size; pkt->received_us = ack_now_us-1000;
                pkt->data[0] = ETCP_SECTION_ACK; pkt->data[1] = 1;
                uint8_t* entry = pkt->data + ETCP_ACK_BASE_SIZE;
                for (unsigned i = 0; i < 4; i++) { entry[i] = seq >> (8*i); entry[6+i] = 2000 >> (8*i); }
                entry[4] = id; entry[5] = id >> 8;
                uint8_t* point = entry + ETCP_ACK_ENTRY_SIZE;
                for (unsigned i = 0; i < 8; i++) {
                    point[i] = UINT64_C(1000) >> (8*i); point[8+i] = (peer_data-3000) >> (8*i);
                    point[16+i] = (peer_ack + duplicate * 1000) >> (8*i);
                }
                etcp_conn_input(pkt);
                CHECK(a->ack_timing.attempt_id == id && a->ack_timing.local_send_us == sent && a->ack_timing.local_ack_us == ack_now_us);
                CHECK(a->ack_timing.peer_receive_us == peer_data && a->ack_timing.peer_ack_us == peer_ack);
                CHECK(a->ack_timing.forward_clock_us == offsets[k]+forward && a->ack_timing.backward_clock_us == (int64_t)backward-offsets[k]);
                CHECK(a->ack_timing.forward_clock_us + a->ack_timing.backward_clock_us == 110000);
                CHECK(bbr_calls == 1 && last_sample.rtt_us == 110000 && !a->inflight_bytes && !conn->unacked_bytes);
            }
            if (direction) {
                CHECK(a->ack_timing.forward_clock_us-previous.forward_clock_us == 90000);
                CHECK(a->ack_timing.backward_clock_us-previous.backward_clock_us == -90000);
            }
            previous = a->ack_timing;
            const uint64_t invalid[] = {1000, UINT64_MAX, 0};
            for (unsigned n = 0; n < sizeof(invalid)/sizeof(invalid[0]); n++) {
                fill(a,1,1000); packet = (struct INFLIGHT_PACKET*)conn->input_wait_ack->head;
                ack_now_us += 10000;
                etcp_tx_ack_at(a,packet->seq,packet->last_attempt_id,2000,0,0,invalid[n],ack_now_us,NULL);
                CHECK(!memcmp(&a->ack_timing,&previous,sizeof(previous)) && !a->inflight_bytes && !conn->unacked_bytes);
                CHECK(!last_sample.rtt_us && a->data_rtt_us == 110000);
            }
            DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "ACK clocks: offset=%lld forward=%u backward=%u deltas=%lld/%lld RTT=%u valid, duplicate/malformed checked",
                (long long)offsets[k],forward,backward,(long long)previous.forward_clock_us,
                (long long)previous.backward_clock_us,110000u);
            etcp_tx_link_reset(a,0); CHECK(!a->ack_timing.attempt_id && !a->ack_timing.local_ack_us);
            teardown();
        }
    }
}

/* Независимые часы: постоянный offset и ±6с/сутки у каждого узла. Таймеры между точками не опрашиваем. */
static uint64_t drift_clock(uint64_t physical_us, int64_t offset_us, int direction) {
    return INT64_C(5000000000) + (int64_t)physical_us + offset_us + direction * (int64_t)(physical_us / 14400);
}

static void ack_timing_drift(void) {
    unsigned pairs = 0; uint32_t max_error = 0;
    for (int offset_sign = -1; offset_sign <= 1; offset_sign += 2)
    for (int drift_sign = -1; drift_sign <= 1; drift_sign += 2)
    for (unsigned day = 0; day < 2; day++)
    for (unsigned interval = 100000; interval <= 1000000; interval *= 10)
    for (unsigned change = 0; change < 3; change++) {
        setup(); b->link_status = 0; conn->got_initial_pkt = 1; enable_models(); ack_clock_active = 1;
        struct ETCP_ACK_TIMING points[2];
        for (unsigned n = 0; n < 2; n++) {
            uint64_t physical = day * UINT64_C(86400000000) + (uint64_t)n * interval;
            uint32_t forward = 10000 + (n && change == 1 ? 50000 : 0);
            uint32_t backward = 10000 + (n && change == 2 ? 50000 : 0);
            ack_now_us = drift_clock(physical,0,drift_sign);
            fill(a,1,1000);
            struct INFLIGHT_PACKET* packet = (struct INFLIGHT_PACKET*)conn->input_wait_ack->head;
            uint32_t seq = packet->seq; uint64_t id = packet->last_attempt_id, sent = ack_now_us;
            uint64_t peer_receive = drift_clock(physical+forward,offset_sign*INT64_C(3000000000),-drift_sign);
            ack_now_us = peer_receive;
            CHECK(etcp_tx_queue_ack(a,seq,id) == 0);
            ack_now_us = drift_clock(physical+forward+2000,offset_sign*INT64_C(3000000000),-drift_sign);
            uint64_t peer_ack = ack_now_us;
            a->ack_reply_pending = 1;
            struct ETCP_DGRAM* pkt = request(); CHECK(pkt && pkt->data[1] == 1);
            pkt->data_len = etcp_ack_wire_size(pkt->data); // Проверяем ACK без соседних control-секций.
            ack_now_us = drift_clock(physical+forward+2000+backward,0,drift_sign);
            pkt->received_us = ack_now_us; etcp_conn_input(pkt);
            points[n] = a->ack_timing;
            CHECK(points[n].attempt_id == id && points[n].local_send_us == sent && points[n].local_ack_us == ack_now_us);
            CHECK(points[n].peer_receive_us == peer_receive && points[n].peer_ack_us == peer_ack);
            CHECK(!a->inflight_bytes && !conn->unacked_bytes);
        }
        struct ETCP_ACK_TREND trend;
        CHECK(etcp_ack_timing_trend(&points[0],&points[1],2000000,ETCP_ACK_CLOCK_DRIFT_PPM,&trend));
        CHECK(llabs(trend.forward_delta_us - (change == 1 ? 50000 : 0)) <= trend.clock_error_us);
        CHECK(llabs(trend.backward_delta_us - (change == 2 ? 50000 : 0)) <= trend.clock_error_us);
        if (!change) {
            CHECK(llabs(trend.forward_delta_us) <= trend.clock_error_us && llabs(trend.backward_delta_us) <= trend.clock_error_us);
        } else CHECK(llabs(change == 1 ? trend.forward_delta_us : trend.backward_delta_us) > trend.clock_error_us);
        if (trend.clock_error_us > max_error) max_error = trend.clock_error_us;
        CHECK(!etcp_ack_timing_trend(&points[1],&points[1],2000000,ETCP_ACK_CLOCK_DRIFT_PPM,&trend) && !trend.interval_us);
        CHECK(!etcp_ack_timing_trend(&points[1],&points[0],2000000,ETCP_ACK_CLOCK_DRIFT_PPM,&trend));
        CHECK(!etcp_ack_timing_trend(&points[0],&points[1],interval/2,ETCP_ACK_CLOCK_DRIFT_PPM,&trend));
        struct ETCP_ACK_TIMING reordered = points[1]; reordered.peer_receive_us = points[0].peer_receive_us-1;
        CHECK(!etcp_ack_timing_trend(&points[0],&reordered,2000000,ETCP_ACK_CLOCK_DRIFT_PPM,&trend));
        pairs++; teardown();
    }
    DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "ACK drift: %u pairs offset=+/-3000s node_drift=+/-6s/day age=0/24h "
        "interval=100/1000ms max_error_us=%u; stable path and +50ms DATA/ACK changes distinguished", pairs, max_error);
}

static void compact_attempt_identity(void) {
    setup(); enable_models(); fill(a,2,100); b->link_status = 0;
    struct INFLIGHT_PACKET* first = (struct INFLIGHT_PACKET*)conn->input_wait_ack->head;
    struct INFLIGHT_PACKET* second = (struct INFLIGHT_PACKET*)first->ll.next;
    CHECK(first && second && first->seq == 1 && second->seq == 2);
    CHECK(first->last_attempt_id == etcp_tx_attempt_id(1,1) && second->last_attempt_id == etcp_tx_attempt_id(2,1));
    CHECK(last_attempt(first)->seq == 1 && last_attempt(second)->seq == 2 && a->attempts->count == 2);
    conn->got_initial_pkt = 1;
    receive_fragment(a,2,1); receive_fragment(a,3,1); receive_fragment(a,2,1);
    CHECK(a->ack_q->count == 2 && a->rx_data_bytes == 3);
    mature_acks(a);
    struct ETCP_DGRAM* pkt = request(); CHECK(pkt && !pkt->payload_len && pkt->data[1] == 2);
    const uint8_t first_seq[] = {2,0,0,0};
    CHECK((pkt->data[ETCP_ACK_MARKS_AT] & ETCP_ACK_COMPACT) && !memcmp(pkt->data+ETCP_ACK_BASE_SIZE, first_seq, sizeof(first_seq)));
    CHECK(etcp_ack_read_item(pkt->data, 1).seq == 3 && etcp_ack_read_item(pkt->data, 1).attempt == 1);
    CHECK(pkt->data_len == etcp_ack_compact_size(2)); memory_pool_free(inst.pkt_pool,pkt);
    receive_attempt_number(a,1,0); CHECK(a->inflight_bytes == 200 && conn->unacked_bytes == 200 && !a->bbr->delivered);
    receive_attempt_number(b,1,1); CHECK(a->inflight_bytes == 200 && conn->input_wait_ack->count == 1);
    CHECK(conn->unacked_bytes == 100 && !a->bbr->delivered && !b->bbr->delivered);
    receive_attempt_number(a,1,1); CHECK(a->inflight_bytes == 100 && a->bbr->delivered == 100 && !b->bbr->delivered);
    receive_attempt_number(a,1,1); CHECK(a->inflight_bytes == 100 && a->bbr->delivered == 100);
    receive_attempt_number(a,2,1); CHECK(!a->inflight_bytes && !conn->unacked_bytes && a->bbr->delivered == 200);
    DEBUG_INFO(DEBUG_CATEGORY_DEBUG,"Compact attempts: same number on different seq stays isolated; zero/foreign/duplicate ACK checked");
    teardown();
}

/* Номер расходуется даже при отказе send; 65535 передаётся полностью, следующая попытка меняет эпоху. */
static void compact_attempt_exhaustion(void) {
    setup(); b->link_status = 0;
    struct INFLIGHT_PACKET* packet = enqueue(1);
    struct ETCP_DGRAM* pkt = etcp_request_pkt(conn); CHECK(pkt && pkt->attempt);
    CHECK(pkt->attempt->attempt_id == etcp_tx_attempt_id(1,1));
    uint64_t serial = pkt->attempt->link_serial;
    etcp_tx_complete(pkt,0); memory_pool_free(inst.pkt_pool,pkt);
    CHECK(packet->attempt_count == 1 && !packet->last_attempt_id && !packet->send_count && !a->inflight_packets);
    pkt = request(); CHECK(pkt && packet->attempt_count == 2 && packet->last_attempt_id == etcp_tx_attempt_id(1,2));
    CHECK(serial == a->tx_link_serial && (uint32_t)serial == 1);
    memory_pool_free(inst.pkt_pool,pkt); ack_all();
    packet = enqueue(1); packet->attempt_count = UINT16_MAX-1;
    pkt = request(); CHECK(pkt && packet->attempt_count == UINT16_MAX);
    const uint8_t last_data[] = {ETCP_SECTION_PAYLOAD,2,0,0,0,255,255,2,0,0,0,1,1,0,0,0x5a};
    CHECK(pkt->data_len == ETCP_ACK_BASE_SIZE+sizeof(last_data));
    CHECK(!memcmp(pkt->data+ETCP_ACK_BASE_SIZE,last_data,sizeof(last_data)));
    CHECK(packet->last_attempt_id == etcp_tx_attempt_id(2,UINT16_MAX)); memory_pool_free(inst.pkt_pool,pkt);
    conn->initialized = 0; test_clock_run_for(ua,120); conn->initialized = 1;
    CHECK(!a->inflight_packets && packet->state == INFLIGHT_STATE_WAIT_SEND);
    uint64_t epoch = conn->reset_id;
    CHECK(!request() && conn->reset_id != epoch && conn->reinit_pending && conn->session_required);
    CHECK(!conn->active_attempts && !conn->unacked_bytes && !conn->input_send_q->count && !conn->input_wait_ack->count);
    confirm_test_session(); packet = enqueue(1); pkt = request(); CHECK(pkt);
    CHECK(packet->seq == 1 && packet->attempt_count == 1 && packet->last_attempt_id == etcp_tx_attempt_id(1,1));
    memory_pool_free(inst.pkt_pool,pkt); ack_all(); teardown();
}

/* Полный круг seq также не должен повторять пару в прежней эпохе, даже с первым номером попытки. */
static void compact_sequence_exhaustion(void) {
    setup(); b->link_status = 0;
    conn->next_tx_id = UINT32_MAX; conn->rx_ack_till = UINT32_MAX-1;
    const uint8_t normalized[] = {1,0,253};
    CHECK(etcp_int_send(conn,normalized,sizeof(normalized)) == 0 && !conn->next_tx_id);
    struct ETCP_DGRAM* pkt = request(); CHECK(pkt);
    CHECK(pkt->attempt == NULL && a->attempts->count == 1);
    struct ETCP_TX_ATTEMPT* attempt = (struct ETCP_TX_ATTEMPT*)a->attempts->head;
    CHECK(attempt->seq == UINT32_MAX && attempt->attempt_id == etcp_tx_attempt_id(UINT32_MAX,1));
    memory_pool_free(inst.pkt_pool,pkt);
    uint64_t epoch = conn->reset_id;
    CHECK(etcp_int_send(conn,normalized,sizeof(normalized)) == 0);
    CHECK(conn->input_queue->count == 1); a->burst_active = 1;
    CHECK(!request()); // input_queue callback выполняется при следующем проходе отправителя.
    CHECK(conn->reset_id != epoch && conn->reinit_pending && conn->session_required && conn->next_tx_id == 1);
    CHECK(!conn->active_attempts && !conn->unacked_bytes && !conn->input_queue->count);
    confirm_test_session(); teardown();
}

static void link_order_window(void) {
    setup();
    struct ETCP_LINK_ORDER* order = &a->rx_order;
    uint64_t stream = test_serial(1, a->remote_link_id, 0);
    etcp_rx_note_data(a, stream + 10);
    etcp_rx_note_data(a, stream + 15); CHECK(order->pending == 4);
    struct ETCP_DGRAM* pkt = request(); CHECK(pkt && pkt->commit_gap && order->gap_history[0].bytes);
    memory_pool_free(inst.pkt_pool, pkt);
    for (unsigned i = 11; i < 15; i++) etcp_rx_note_data(a, stream + i);
    etcp_rx_note_data(a, stream + 11);
    CHECK(order->reordered == 4 && order->samples == 6 && !order->pending && !order->gap_history[0].bytes);
    for (unsigned i = 1; i <= ETCP_LINK_ORDER_WINDOW - 4; i++) etcp_rx_note_data(a, stream + 15 + i);
    CHECK(order->reordered == 4 && order->samples == ETCP_LINK_ORDER_WINDOW);
    etcp_rx_note_data(a, stream + 15 + ETCP_LINK_ORDER_WINDOW - 2);
    CHECK(order->reordered == 3 && order->pending == 1 && !b->rx_order.samples);
    etcp_rx_note_data(a, stream + 15 + ETCP_LINK_ORDER_WINDOW - 3);
    CHECK(order->reordered == 3 && !order->pending);

    uint32_t next = order->highest + ETCP_LINK_SEEN_WINDOW;
    etcp_rx_note_data(a, stream + next);
    unsigned samples = order->next_sample;
    etcp_rx_note_data(a, stream + next - ETCP_LINK_SEEN_WINDOW);
    CHECK(order->next_sample == samples && !order->pending);
    etcp_rx_note_data(a, stream + next - ETCP_LINK_SEEN_WINDOW + 1);
    CHECK(order->next_sample == (samples + 1) % ETCP_LINK_ORDER_WINDOW);
    etcp_rx_note_data(a, test_serial(2, a->remote_link_id, 100));
    etcp_rx_note_data(a, stream + next + 1);
    CHECK(order->samples == 1 && order->highest == 100 && !order->reordered && !order->pending);
    etcp_rx_set_remote_link_id(a, 3);
    CHECK(!order->samples && !order->stream);
    etcp_rx_note_data(a, test_serial(2, 1, 101)); CHECK(!order->samples);
    etcp_rx_note_data(a, test_serial(1, 3, 1)); CHECK(order->samples == 1);
    etcp_conn_reset(conn);
    CHECK(!order->stream && !order->samples && !order->pending);
    teardown();
}

static void check_loss_sample(const struct ETCP_LOSS_SAMPLE* sample, uint64_t end, unsigned lost, unsigned max_run) {
    CHECK(sample && sample->end_serial == end && sample->lost == lost && sample->max_run == max_run);
}

/* Порядок прихода, настоящий ремонт и неремонтируемый пропуск дают три разных исхода, без двойного учёта. */
static void link_rx_loss_counters(void) {
    setup();
    uint64_t stream = test_serial(1, a->remote_link_id, 0), t = 100000;
    etcp_rx_note_data_at(a, stream + 1, t);
    etcp_rx_note_rs_repair(a, stream + 3, t + 1000); // RS успел до появления продвижения физического highest.
    etcp_rx_note_data_at(a, stream + 5, t + 2000);
    etcp_rx_note_data_at(a, stream + 2, t + 3000); // Перестановка, а не потеря.
    etcp_rx_note_rs_repair(a, stream + 3, t + 4000);
    etcp_rx_loss_stats_flush(a, t + ETCP_RS_RX_TTL_US);
    CHECK(a->diagnostic_rx_repaired == 1 && !a->diagnostic_rx_unrepaired);
    etcp_rx_loss_stats_flush(a, t + ETCP_RS_RX_TTL_US + 25000);
    CHECK(a->diagnostic_rx_repaired == 1 && a->diagnostic_rx_unrepaired == 1);
    etcp_rx_note_rs_repair(a, stream + 4, t + ETCP_RS_RX_TTL_US + 25001); // Исход уже посчитан красным.
    etcp_rx_note_data_at(a, stream + 7, t + ETCP_RS_RX_TTL_US + 25002);
    etcp_rx_set_remote_link_id(a, a->remote_link_id + 1); // Закрывает ещё ожидавший пропуск #6.
    CHECK(a->diagnostic_rx_repaired == 1 && a->diagnostic_rx_unrepaired == 2);
    CHECK(conn->diagnostic_rx_repaired == 1 && conn->diagnostic_rx_unrepaired == 2);
    stream = test_serial(2, b->remote_link_id, 0);
    etcp_rx_note_data_at(b, stream + 1, t); etcp_rx_note_data_at(b, stream + 3, t + 1);
    etcp_rx_note_data_at(b, stream + ETCP_LINK_SEEN_WINDOW + 3, t + 2);
    CHECK(b->diagnostic_rx_unrepaired == 1); // #2 вытеснен, новый диапазон пока не созрел.
    etcp_rx_loss_stats_flush(b, t + ETCP_RS_RX_TTL_US + 25000);
    CHECK(b->diagnostic_rx_unrepaired == ETCP_LINK_SEEN_WINDOW);
    CHECK(conn->diagnostic_rx_unrepaired == 2 + ETCP_LINK_SEEN_WINDOW);
    teardown();
}

static void link_loss_measurement(void) {
    const unsigned w = ETCP_LOSS_WINDOW_PACKETS;
    if (w < 8) return; // Сценарий использует несколько серий внутри одного окна.
    setup();
    a->data_rtt_us = 24000; // Допуск 10 мс.
    uint64_t stream = test_serial(1, a->remote_link_id, 0), t = 100000;
    for (unsigned i = 1; i <= w; i++) {
        if (i != 2 && i != 4 && i != 5) etcp_rx_note_data_at(a, stream + i, t);
    }
    CHECK(!etcp_rx_loss_peek(a, 0));
    etcp_rx_note_data_at(a, stream + 2, t + 9999);
    CHECK(!etcp_rx_loss_peek(a, 0));
    etcp_rx_note_data_at(a, stream + 4, t + 10000);
    check_loss_sample(etcp_rx_loss_peek(a, 0), stream + w, 2, 2);
    CHECK(etcp_rx_loss_peek(a, 0)->mask[0] == ((1u << 3) | (1u << 4)));
    etcp_rx_note_data_at(a, stream + 5, t + 10001);
    etcp_rx_note_data_at(a, stream + 2, t + 10002); // Дубль не меняет время первого приёма.
    check_loss_sample(etcp_rx_loss_peek(a, 0), stream + w, 2, 2);

    etcp_rx_note_data_at(a, stream + 2 * w + 1, t + 20000);
    CHECK(!etcp_rx_loss_peek(a, 1));
    etcp_rx_note_data_at(a, stream + 2 * w + 2, t + 30000);
    unsigned last = ETCP_LOSS_HISTORY_SIZE > 1;
    check_loss_sample(etcp_rx_loss_peek(a, last), stream + 2 * w, w, w);
    etcp_rx_note_data_at(a, stream + 2 * w + 3, t + 100000); // Неполное окно не закрывается от времени.
    CHECK(!etcp_rx_loss_peek(a, last + 1) && !etcp_rx_loss_peek(b, 0));
    etcp_rx_set_remote_link_id(a, 3);
    CHECK(!etcp_rx_loss_peek(a, 0));

    stream = test_serial(2, a->remote_link_id, 0); t += 200000;
    for (unsigned i = 1; i < 2 * w; i++) {
        if (i != w - 1 && i != w && i != w + 1) etcp_rx_note_data_at(a, stream + i, t);
    }
    etcp_rx_note_data_at(a, stream + 2 * w, t + 10000);
    check_loss_sample(etcp_rx_loss_peek(a, 0), stream + w, 2, 2);
    etcp_rx_note_data_at(a, stream + 2 * w + 1, t + 20000);
    check_loss_sample(etcp_rx_loss_peek(a, last), stream + 2 * w, 1, 1);
    teardown();
}

static void link_loss_feedback(void) {
    setup();
    const unsigned w = ETCP_LOSS_WINDOW_PACKETS, depth = ETCP_LOSS_HISTORY_SIZE;
    uint8_t zero[ETCP_LOSS_MASK_BYTES] = {0}, all[ETCP_LOSS_MASK_BYTES] = {0};
    for (unsigned i = 0; i < w; i++) all[i / 8] |= 1u << (i % 8);
    uint64_t stream = test_serial(1, a->local_link_id, 0);
    a->tx_link_serial = stream + (uint64_t)(depth + 3) * w;
    for (unsigned block = 1; block <= 2; block++) {
        for (unsigned i = 1; i <= w; i++) etcp_rx_note_data_at(a, stream + (block - 1) * w + i, block * 10000);
        check_loss_sample(etcp_rx_loss_peek(a, 0), stream + block * w, 0, 0);
        CHECK(!etcp_request_pkt(conn)); // Один лишь готовый отчёт не запускает sender.
        CHECK(!etcp_tx_queue_ack(a, block, etcp_tx_attempt_id(block, 1))); mature_acks(a);
        struct ETCP_DGRAM* pkt = etcp_request_pkt(conn);
        CHECK(pkt && pkt->link == a && pkt->ack_count == 1 && pkt->loss_report_count == 1);
        unsigned offset = etcp_ack_wire_size(pkt->data);
        CHECK(pkt->data[offset] == ETCP_SECTION_LOSS_REPORT);
        CHECK(etcp_loss_report_section_size(pkt->data + offset, pkt->data_len - offset) ==
            ETCP_LOSS_REPORT_HEADER_SIZE + ETCP_LOSS_REPORT_ENTRY_SIZE);
        if (block == 1) {
            etcp_tx_complete(pkt, 0); memory_pool_free(inst.pkt_pool, pkt);
            CHECK(etcp_rx_loss_peek(a, 0)); // Отказ передачи не снимает отчёт из головы.
            pkt = request(); CHECK(pkt && pkt->loss_report_count == 1);
            memory_pool_free(inst.pkt_pool, pkt); // Потеря после принятия транспортом.
            CHECK(!a->loss_history_count && !a->loss_history_next);
        } else {
            etcp_tx_complete(pkt, 1);
            etcp_conn_input(pkt);
            CHECK(a->loss_history_count == 1 && !b->loss_history_count);
            check_loss_sample(&a->loss_history[0], stream + 2 * w, 0, 0);
        }
        CHECK(!etcp_rx_loss_peek(a, 0));
    }
    CHECK(!etcp_tx_loss_record(a, stream + w, 0, 0, zero) && !etcp_tx_loss_record(a, stream + 2 * w, 0, 0, zero));
    CHECK(!etcp_tx_loss_record(a, test_serial(2, a->local_link_id, w), 0, 0, zero));
    CHECK(!etcp_tx_loss_record(a, stream + (uint64_t)(depth + 4) * w, 0, 0, zero));
    CHECK(!etcp_tx_loss_record(a, stream + 3 * w, 0, 1, zero));
    for (unsigned block = 3; block <= depth + 2; block++)
        CHECK(etcp_tx_loss_record(a, stream + block * w, w, w, all));
    CHECK(a->loss_history_count == depth && a->loss_history_next == 1 % depth);
    check_loss_sample(&a->loss_history[0], stream + (depth + 2) * w, w, w);
    etcp_conn_reset(conn);
    CHECK(!a->loss_history_count && !a->loss_history_next && !etcp_rx_loss_peek(a, 0));
    CHECK(!etcp_tx_loss_record(a, stream + 2 * w, 0, 0, zero));
    teardown();
}

static void link_loss_batch_and_retry(void) {
    setup(); conn->got_initial_pkt = 1;
    const unsigned w = ETCP_LOSS_WINDOW_PACKETS;
    unsigned count = ETCP_LOSS_HISTORY_SIZE > 1 ? 2 : 1;
    uint64_t stream = test_serial(1, a->local_link_id, 0);
    a->tx_link_serial = stream + 2 * w; a->rtt_last = 0;
    ack_clock_active = 1; ack_now_us = 100000;
    receive_serial(a, 2, 2, stream + 2); // Повтор того же логического seq приходит первым.
    ack_now_us += 3999;
    receive_serial(a, 2, 1, stream + 1);
    CHECK(conn->recv_q->count == 1 && a->ack_q->count == 2);
    for (unsigned i = 3; i <= 2 * w; i++) etcp_rx_note_data_at(a, stream + i, ack_now_us);
    mature_acks(a);
    struct ETCP_DGRAM* pkt = request();
    CHECK(pkt && pkt->loss_report_count == count && pkt->ack_count == 2);
    struct ETCP_DGRAM* bad = memory_pool_alloc(inst.pkt_pool); CHECK(bad);
    memset(bad, 0, sizeof(*bad)); bad->link = a;
    bad->data_len = etcp_ack_wire_size(pkt->data) + ETCP_LOSS_REPORT_HEADER_SIZE + count * ETCP_LOSS_REPORT_ENTRY_SIZE - 1;
    memcpy(bad->data, pkt->data, bad->data_len);
    etcp_conn_input(bad); CHECK(!a->loss_history_count && !a->loss_history_next);
    etcp_conn_input(pkt);
    CHECK(a->loss_history_count == count);
    for (unsigned i = 0; i < count; i++) check_loss_sample(&a->loss_history[i], stream + (3 - count + i) * w, 0, 0);
    teardown();
}

static void gap_wire_and_boundaries(void) {
    setup(); conn->got_initial_pkt = 1;
    uint64_t stream = test_serial(1, a->remote_link_id, 0);
    receive_serial(a, 2, 1, stream + 20);
    receive_serial(a, 3, 1, stream + 53); CHECK(a->rx_order.pending == 32);
    receive_serial(a, 4, 1, stream + 56); CHECK(a->rx_order.pending == 34);
    receive_serial(a, 5, 1, stream + 90); CHECK(a->rx_order.pending == 34);
    receive_serial(a, 6, 1, stream + 54); CHECK(a->rx_order.pending == 33);
    receive_serial(a, 7, 1, stream + 89); CHECK(a->rx_order.pending == 33);
    a->shaper_timer = (void*)1;
    CHECK(!etcp_request_pkt(conn) && a->rx_order.pending == 33 && a->ack_q->count == 6);
    a->shaper_timer = NULL; a->burst_active = 1;
    struct ETCP_DGRAM* pkt = etcp_request_pkt(conn);
    CHECK(pkt && pkt->link == a && pkt->commit_gap && !pkt->burst_packet && !pkt->payload_len && pkt->ack_count == 6);
    const uint8_t expected[] = {ETCP_SECTION_GAP, 21,0,0,0,1,1,0,0,5, 255,255,255,255,4};
    CHECK(!memcmp(pkt->data + etcp_ack_wire_size(pkt->data), expected, sizeof(expected)));
    etcp_tx_complete(pkt, 0); memory_pool_free(inst.pkt_pool, pkt);
    CHECK(a->rx_order.pending == 33 && a->ack_q->count == 6);
    pkt = request(); CHECK(pkt && pkt->commit_gap && !a->rx_order.pending && !a->ack_q->count);
    memory_pool_free(inst.pkt_pool, pkt);
    a->burst_active = 0; a->shaper_timer = NULL;
    receive_serial(a, 8, 1, stream + 91); CHECK(!a->rx_order.pending);
    teardown();
}

static void check_gap_bitmap(const struct ETCP_DGRAM* pkt, uint64_t first, uint8_t bitmap_byte) {
    CHECK(pkt);
    unsigned offset = pkt->commit_gap ? pkt->commit_gap : etcp_ack_wire_size(pkt->data);
    uint8_t gap[] = {ETCP_SECTION_GAP, 0,0,0,0,0,0,0,0, 1, bitmap_byte};
    test_write_le(gap + 1, first, 8);
    CHECK(pkt->data_len >= offset + sizeof(gap) && !memcmp(pkt->data + offset, gap, sizeof(gap)));
}

/* Один пропуск на границе паузы: поздний DATA снимает GAP. Внутри потока и при двух потерях реакция немедленная. */
static void gap_after_pause(void) {
    setup(); b->link_status = 0;
    struct ETCP_SOCKET udp = {0}; a->conn = &udp;
    uint64_t base = test_serial(1, a->remote_link_id, 0);
    ack_now_us = get_time_us(); ack_clock_active = 1;
    etcp_forward_ref(a, 200000, ack_now_us);
    const unsigned ids[] = {1, 3, 2, 5, 7, 10};
    const unsigned gaps[] = {0, 110000, 1000, 110000, 1000, 110000};
    for (unsigned i = 0; i < sizeof(ids) / sizeof(ids[0]); ++i) {
        ack_now_us += gaps[i];
        etcp_forward_data(a, base + ids[i], ack_now_us / 100, ack_now_us);
        etcp_rx_note_data_at(a, base + ids[i], ack_now_us);
        if (!i) continue;
        if (i == 1 || i == 3) {
            CHECK(a->rx_order.pending == 1 && a->rx_order.gap_due_us == ack_now_us + ETCP_ACK_DELAY_US);
            CHECK(!request() && conn->ack_resp_deadline_us == a->rx_order.gap_due_us);
            if (i == 1) continue;
            ack_now_us += ETCP_ACK_DELAY_US - 1; CHECK(!request()); ack_now_us++;
        }
        if (i == 2) { CHECK(!a->rx_order.pending && !request() && !conn->ack_resp_timer); continue; }
        struct ETCP_DGRAM* pkt = request(); CHECK(pkt && pkt->commit_gap);
        check_gap_bitmap(pkt, base + (i == 3 ? 4 : i == 4 ? 6 : 8), i == 5 ? 3 : 1);
        memory_pool_free(inst.pkt_pool, pkt);
    }
    a->conn = NULL; teardown();
}

// Редкий обгон на ровном пути. Проверяем срок первой дыры, отмену и отсутствие задержки при явной серии потерь.
static void gap_rare_reordering(void) {
    enum { LATE, DROPPED, NO_LAG, SHORT_RTT, STALE, FIRST, MULTIPLE, SLOW, NOISY };
    for (unsigned test = LATE; test <= NOISY; test++) {
        setup(); b->link_status = 0;
        struct ETCP_SOCKET udp = {0}; a->conn = &udp;
        uint64_t base = test_serial(1, a->remote_link_id, 0);
        ack_clock_active = 1; ack_now_us = UINT64_C(5000000000);
        etcp_forward_ref(a, test == SHORT_RTT ? 10000 : 150000, ack_now_us);
        etcp_rx_note_data(a, base+1);
        etcp_rx_note_data(a, base+(test == FIRST ? 2 : 3));
        etcp_rx_note_data(a, base+(test == FIRST ? 3 : 2));
        CHECK(!a->rx_order.pending && a->rx_order.reordered == (test != FIRST));
        struct ETCP_DATA_HISTORY* h = a->data_history = u_calloc(1, sizeof(*h));
        CHECK(h);
        h->head = base+3; h->profile_samples = 64;
        h->shape = test == NOISY ? ETCP_JITTER_RANDOM : ETCP_JITTER_LOW;
        h->profile_us = test == STALE ? ack_now_us-1000000 : ack_now_us;
        h->last_lag_us = test == SLOW ? 8000 : test == NO_LAG ? 0 : 1500;
        h->reorder_us = 6000;
        etcp_rx_note_data(a, base+(test == MULTIPLE ? 6 : 5));
        DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Rare reordering test=%u pending=%u due_us=%llu now_us=%llu",
            test, a->rx_order.pending, (unsigned long long)a->rx_order.gap_due_us, (unsigned long long)ack_now_us);
        if (test == LATE || test == DROPPED) {
            CHECK(a->rx_order.gap_due_us == ack_now_us+2500 && !request() && conn->ack_resp_timer);
            ack_now_us += 2499;
            if (test == LATE) etcp_rx_note_data(a, base+4);
            CHECK(!request());
            ack_now_us++;
        }
        struct ETCP_DGRAM* pkt = request();
        if (test == LATE) CHECK(!pkt && !a->rx_order.pending && !conn->ack_resp_timer);
        else {
            check_gap_bitmap(pkt, base+4, test == MULTIPLE ? 3 : 1);
            memory_pool_free(inst.pkt_pool, pkt);
        }
        a->conn = NULL; teardown();
    }
}

// На длинном пути частые короткие обгоны не должны скрывать реальную потерю до RTO.
static void gap_short_reordering(void) {
    setup(); b->link_status = 0;
    struct ETCP_SOCKET udp = {0}; a->conn = &udp;
    uint64_t base = test_serial(1, a->remote_link_id, 0);
    ack_now_us = get_time_us(); ack_clock_active = 1;
    etcp_forward_ref(a, 150000, ack_now_us);
    etcp_rx_note_data(a, base+1);
    for (unsigned n = 3; n <= 9; n += 2) {
        etcp_rx_note_data(a, base+n);
        etcp_rx_note_data(a, base+n-1);
    }
    CHECK(a->rx_order.reordered == ETCP_LINK_REORDER_LIMIT && !a->rx_order.pending && !a->data_history);
    struct ETCP_DATA_HISTORY* h = a->data_history = u_calloc(1, sizeof(*h));
    CHECK(h);
    h->head = base+9; h->profile_samples = 64; h->shape = ETCP_JITTER_LOW;
    h->profile_us = ack_now_us; h->reorder_us = 3000; h->last_lag_us = 4000;
    etcp_rx_note_data(a, base+11);
    CHECK(a->rx_order.pending == 1 && a->rx_order.gap_due_us == ack_now_us+5000 && !request());
    ack_now_us += 4999;
    etcp_rx_note_data(a, base+10);
    CHECK(!a->rx_order.pending && !request() && !conn->ack_resp_timer);
    h->reorder_us = 5000;
    etcp_rx_note_data(a, base+13);
    uint64_t due = ack_now_us+6000;
    ack_now_us += 2000;
    etcp_rx_note_data(a, base+15);
    CHECK(a->rx_order.pending == 1 && a->rx_order.gap_due_us == due);
    ack_now_us = due-1; CHECK(!request()); ack_now_us++;
    struct ETCP_DGRAM* pkt = request();
    check_gap_bitmap(pkt, base+12, 1);
    memory_pool_free(inst.pkt_pool, pkt);
    etcp_rx_note_data(a, base+17);
    CHECK(a->rx_order.pending == 1);
    etcp_rx_cancel_gap(a, base+16);
    CHECK(!a->rx_order.pending);
    // Два пропуска подряд. За один срок закрывается только первый, запрашиваем второй.
    etcp_rx_note_data(a, base+20);
    due = ack_now_us+6000;
    CHECK(a->rx_order.pending == 2 && a->rx_order.gap_due_us == due && !request());
    ack_now_us = due-1;
    etcp_rx_note_data(a, base+18);
    CHECK(a->rx_order.pending == 1 && a->rx_order.gap_due_us == due && !request());
    ack_now_us = due;
    pkt = request();
    check_gap_bitmap(pkt, base+19, 1);
    memory_pool_free(inst.pkt_pool, pkt);
    CHECK(!a->rx_order.pending);
    h->lag_us = 7000;
    etcp_rx_note_data(a, base+22); CHECK(!a->rx_order.pending);
    h->lag_us = 0; h->shape = ETCP_JITTER_LEVELS;
    etcp_rx_note_data(a, base+24); CHECK(!a->rx_order.pending);
    h->shape = ETCP_JITTER_LOW;
    etcp_forward_ref(a, 8000, ack_now_us);
    etcp_rx_note_data(a, base+26); CHECK(!a->rx_order.pending);
    // Само ожидание (6 мс) укладывается в 7 мс, с запасом на отправку запроса (9 мс) уже нет.
    etcp_forward_ref(a, 35000, ack_now_us);
    etcp_rx_note_data(a, base+29); CHECK(!a->rx_order.pending);
    etcp_forward_ref(a, 150000, ack_now_us);
    etcp_rx_note_data(a, base+31+ETCP_LINK_MAX_GAP); CHECK(!a->rx_order.pending);
    ack_now_us += 1000000;
    etcp_rx_note_data(a, base+34+ETCP_LINK_MAX_GAP); CHECK(!a->rx_order.pending);
    DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Delayed GAP: single and grouped loss, late DATA, RS, reordering, short RTT and stale history PASS");
    a->conn = NULL; teardown();
}

static void gap_repeat_limit(void) {
    setup(); b->link_status = 0;
    uint64_t stream = test_serial(1, a->remote_link_id, 0);
    etcp_rx_note_data(a, stream + 20);
    for (unsigned n = 22; n <= 24; n += 2) {
        etcp_rx_note_data(a, stream + n);
        struct ETCP_DGRAM* pkt = request();
        check_gap_bitmap(pkt, stream + n - 1, 1);
        CHECK(pkt->commit_gap && !pkt->gap_repeat_mask);
        memory_pool_free(inst.pkt_pool, pkt);
    }
    CHECK(a->rx_order.gap_history[0].first == 23 && a->rx_order.gap_history[1].first == 21);
    CHECK(!request()); // История ждёт следующую обычную отправку.

    enqueue(100);
    CHECK(!etcp_tx_queue_ack(a, 50, etcp_tx_attempt_id(50, 1)));
    struct ETCP_DGRAM* pkt = etcp_request_pkt(conn);
    check_gap_bitmap(pkt, stream + 21, 5);
    CHECK(pkt->payload_len == 100 && pkt->ack_count == 1 && !pkt->commit_gap && pkt->gap_repeat_mask == 3);
    etcp_tx_complete(pkt, 0); memory_pool_free(inst.pkt_pool, pkt);
    CHECK(a->rx_order.gap_history[0].sends == 1 && a->rx_order.gap_history[1].sends == 1 && a->ack_q->count == 1);
    for (unsigned n = 2; n <= ETCP_GAP_MAX_SENDS; n++) {
        if (n > 2) enqueue(100);
        pkt = request(); check_gap_bitmap(pkt, stream + 21, 5); CHECK(pkt->payload_len == 100 && pkt->gap_repeat_mask == 3);
        memory_pool_free(inst.pkt_pool, pkt);
        CHECK(a->rx_order.gap_history[0].sends == n && a->rx_order.gap_history[1].sends == n);
        ack_all();
    }
    enqueue(100); pkt = request(); CHECK(pkt && !pkt->gap_repeat_mask && !pkt->commit_gap);
    memory_pool_free(inst.pkt_pool, pkt); ack_all(); teardown();
}

static void gap_repeat_mtu_and_history(void) {
    setup(); b->link_status = 0;
    uint64_t stream = test_serial(1, a->remote_link_id, 0);
    a->mtu = ETCP_MIN_UDP_MTU(AF_INET);
    etcp_rx_note_data(a, stream + 20); etcp_rx_note_data(a, stream + 22);
    struct ETCP_DGRAM* pkt = request(); CHECK(pkt && pkt->commit_gap); memory_pool_free(inst.pkt_pool, pkt);
    etcp_rx_note_data(a, stream + 599); etcp_rx_note_data(a, stream + 601);
    pkt = request(); CHECK(pkt && pkt->commit_gap); memory_pool_free(inst.pkt_pool, pkt);

    CHECK(!etcp_tx_queue_ack(a, 50, etcp_tx_attempt_id(50, 1))); mature_acks(a);
    pkt = request(); check_gap_bitmap(pkt, stream + 600, 1);
    CHECK(!pkt->payload_len && pkt->ack_count == 1 && pkt->gap_repeat_mask == 1);
    memory_pool_free(inst.pkt_pool, pkt);
    CHECK(a->rx_order.gap_history[0].sends == 2 && a->rx_order.gap_history[1].sends == 1);

    etcp_rx_note_data(a, stream + 603);
    pkt = request(); CHECK(pkt && pkt->commit_gap); memory_pool_free(inst.pkt_pool, pkt);
    CHECK(a->rx_order.gap_history[0].first == 602 && a->rx_order.gap_history[1].first == 600);
    etcp_rx_note_data(a, stream + 600);
    CHECK(!etcp_tx_queue_ack(a, 51, etcp_tx_attempt_id(51, 1))); mature_acks(a);
    pkt = request(); check_gap_bitmap(pkt, stream + 602, 1);
    CHECK(pkt->ack_count == 1 && pkt->gap_repeat_mask == 1); memory_pool_free(inst.pkt_pool, pkt);

    CHECK(!etcp_tx_queue_ack(a, 52, etcp_tx_attempt_id(52, 1)));
    enqueue(a->mtu - WIRE_OVERHEAD(AF_INET) - ETCP_PAYLOAD_HEADER_SIZE - etcp_ack_section_size(1));
    pkt = request(); CHECK(pkt && pkt->payload_len && pkt->ack_count == 1 && !pkt->gap_repeat_mask);
    memory_pool_free(inst.pkt_pool, pkt); ack_all();
    etcp_rx_note_data(a, stream + 602 + ETCP_LINK_ORDER_WINDOW + 1);
    enqueue(10); pkt = request(); CHECK(pkt && !pkt->gap_repeat_mask); memory_pool_free(inst.pkt_pool, pkt); ack_all();
    etcp_conn_reset(conn);
    CHECK(!a->rx_order.gap_history[0].bytes && !a->rx_order.gap_history[1].bytes);
    teardown();
}

static void receive_gap(struct ETCP_LINK* link, uint32_t till, uint64_t first, const uint8_t* mask, unsigned bytes) {
    struct ETCP_DGRAM* pkt = memory_pool_alloc(inst.pkt_pool); CHECK(pkt);
    unsigned offset = ETCP_ACK_BASE_SIZE;
    pkt->link = link; pkt->data_len = offset + ETCP_GAP_HEADER_SIZE + bytes;
    memset(pkt->data, 0, pkt->data_len); pkt->data[0] = ETCP_SECTION_ACK;
    test_write_le(pkt->data + 2, till, 4);
    pkt->data[offset] = ETCP_SECTION_GAP;
    test_write_le(pkt->data + offset + 1, first, 8); pkt->data[offset + 9] = bytes;
    memcpy(pkt->data + offset + ETCP_GAP_HEADER_SIZE, mask, bytes);
    etcp_conn_input(pkt); check_accounting();
}

static unsigned repeat_wire(uint8_t* out, uint64_t first, unsigned span, int runs, const uint8_t* body, unsigned bytes) {
    out[0] = ETCP_SECTION_ACK_REPEAT; test_write_le(out + 1, first, 8);
    test_write_le(out + 9, span, 2); out[11] = (runs ? 0x80 : 0) | bytes;
    memcpy(out + ETCP_ACK_REPEAT_HEADER_SIZE, body, bytes);
    return ETCP_ACK_REPEAT_HEADER_SIZE + bytes;
}

static void ack_repeat_codec(void) {
    uint64_t first = test_serial(1, 1, 510);
    uint8_t section[ETCP_ACK_REPEAT_HEADER_SIZE + 64];
    unsigned size = repeat_wire(section, first, 100, 1, (const uint8_t[]){40, 2, 58}, 3);
    CHECK(etcp_ack_repeat_section_size(section, size) == size && !etcp_ack_repeat_section_size(section, size - 1));
    section[14] = 59; CHECK(!etcp_ack_repeat_section_size(section, size));
    size = repeat_wire(section, first, 40, 1, (const uint8_t[]){39, 1}, 2);
    CHECK(!etcp_ack_repeat_section_size(section, size));
    size = repeat_wire(section, first, 255, 1, (const uint8_t[]){255}, 1);
    CHECK(etcp_ack_repeat_section_size(section, size) == size);
    size = repeat_wire(section, first, 256, 1, (const uint8_t[]){0, 0, 1}, 3);
    CHECK(etcp_ack_repeat_section_size(section, size) == size);
    section[13] = 255; section[14] = 0; CHECK(!etcp_ack_repeat_section_size(section, size));
    size = repeat_wire(section, first, 512, 1, (const uint8_t[]){0, 0, 2}, 3);
    CHECK(etcp_ack_repeat_section_size(section, size) == size);
    size = repeat_wire(section, first, 9, 0, (const uint8_t[]){0x55, 1}, 2);
    CHECK(etcp_ack_repeat_section_size(section, size) == size);
    section[13] = 3; CHECK(!etcp_ack_repeat_section_size(section, size));
    section[13] = 0; CHECK(!etcp_ack_repeat_section_size(section, size));
    section[13] = 1; section[12] = 0x54; CHECK(!etcp_ack_repeat_section_size(section, size));
    size = repeat_wire(section, test_serial(1, 1, UINT32_MAX), 2, 0, (const uint8_t[]){3}, 1);
    CHECK(!etcp_ack_repeat_section_size(section, size));
}

static void ack_repeat_tx(void) {
    struct ETCP_SOCKET udp = {0};
    setup(); enable_models(); a->conn = b->conn = &udp;
    fill(a, 4, 100); fill(b, 1, 100); b->data_rtt_us = 1000000;
    uint64_t first = a->tx_link_serial - 3, clock = a->last_ack_time_us;
    uint8_t section[ETCP_ACK_REPEAT_HEADER_SIZE + 1];
    unsigned len = repeat_wire(section, first, 3, 0, (const uint8_t[]){5}, 1);
    CHECK(etcp_ack_repeat_apply(b, section, len) == len && b->inflight_packets == 1);
    CHECK(etcp_ack_repeat_apply(a, section, len - 1) == 0 && a->inflight_packets == 4);
    repeat_wire(section, first + 4, 1, 0, (const uint8_t[]){1}, 1);
    CHECK(etcp_ack_repeat_apply(a, section, len) == len && a->inflight_packets == 4);
    repeat_wire(section, first, 3, 0, (const uint8_t[]){5}, 1);
    a->bbr_lost_bytes_since_ack = 7; a->tx_stalled = 1; a->tx_stalled_since_us = get_time_us() + 1;

    struct ETCP_DGRAM* pkt = memory_pool_alloc(inst.pkt_pool); CHECK(pkt);
    pkt->link = a; pkt->data_len = ETCP_ACK_BASE_SIZE + len + ETCP_GAP_HEADER_SIZE + 1;
    memset(pkt->data, 0, pkt->data_len); pkt->data[0] = ETCP_SECTION_ACK;
    memcpy(pkt->data + ETCP_ACK_BASE_SIZE, section, len);
    unsigned gap = ETCP_ACK_BASE_SIZE + len;
    pkt->data[gap] = ETCP_SECTION_GAP; test_write_le(pkt->data + gap + 1, first, 8);
    pkt->data[gap + 9] = pkt->data[gap + 10] = 1;
    etcp_conn_input(pkt); check_accounting();
    CHECK(a->inflight_packets == 2 && b->inflight_packets == 1 && conn->unacked_bytes == 300 && !conn->diagnostic_fast_losses);
    CHECK(conn->diagnostic_ack_repeat_acks == 2 && conn->diagnostic_ack_repeat_acked_bytes == 200 && a->acked_packets == 2);
    CHECK(!bbr_calls && !a->bbr->delivered && !a->delivered_bytes && a->last_ack_time_us == clock && a->bbr_lost_bytes_since_ack == 7);
    CHECK(a->tx_stalled); a->tx_stalled_since_us = 1;
    len = repeat_wire(section, first + 3, 1, 0, (const uint8_t[]){1}, 1);
    CHECK(etcp_ack_repeat_apply(a, section, len) == len && !a->tx_stalled && a->inflight_packets == 1);
    CHECK(etcp_ack_repeat_apply(a, section, len) == len && conn->diagnostic_ack_repeat_acks == 3);
    etcp_tx_ack(a, 2, etcp_tx_attempt_id(2, 1), 0, 0, 0);
    CHECK(bbr_calls == 1 && a->bbr->delivered == 100 && !a->inflight_packets && !b->bbr->delivered);
    fill(a, 1, 100);
    pkt = memory_pool_alloc(inst.pkt_pool); CHECK(pkt);
    unsigned offset = etcp_ack_section_size(1);
    pkt->link = a; pkt->data_len = offset + len;
    memset(pkt->data, 0, pkt->data_len); pkt->data[0] = ETCP_SECTION_ACK; pkt->data[1] = 1;
    test_write_le(pkt->data + ETCP_ACK_BASE_SIZE, 6, 4); pkt->data[ETCP_ACK_BASE_SIZE + 4] = 1;
    repeat_wire(pkt->data + offset, a->tx_link_serial, 1, 0, (const uint8_t[]){1}, 1);
    etcp_conn_input(pkt);
    CHECK(bbr_calls == 2 && a->bbr->delivered == 200 && conn->diagnostic_ack_repeat_acks == 3 && !a->inflight_packets);
    a->conn = b->conn = NULL; teardown();

    setup(); a->conn = &udp;
    fill(a, 1, 100); first = a->tx_link_serial; a->tx_link_serial += 511;
    fill(a, 1, 100); CHECK(a->tx_link_serial == first + 512); // Коллизия на 512 требует расширения.
    len = repeat_wire(section, first, 1, 0, (const uint8_t[]){1}, 1);
    CHECK(etcp_ack_repeat_apply(a, section, len) == len && a->inflight_packets == 1);
    len = repeat_wire(section, first + 512, 1, 0, (const uint8_t[]){1}, 1);
    CHECK(etcp_ack_repeat_apply(a, section, len) == len && !a->inflight_packets);
    a->tx_link_serial = test_serial(1, a->local_link_id, UINT32_MAX - 1);
    fill(a, 2, 100); CHECK(a->tx_link_serial == test_serial(2, a->local_link_id, 1));
    len = repeat_wire(section, test_serial(1, a->local_link_id, UINT32_MAX), 1, 0, (const uint8_t[]){1}, 1);
    CHECK(etcp_ack_repeat_apply(a, section, len) == len && a->inflight_packets == 2);
    len = repeat_wire(section, a->tx_link_serial, 1, 0, (const uint8_t[]){1}, 1);
    CHECK(etcp_ack_repeat_apply(a, section, len) == len && a->inflight_packets == 1);
    etcp_tx_ack(a, 3, etcp_tx_attempt_id(3, 1), 0, 0, 0);
    CHECK(!a->inflight_packets && conn->diagnostic_ack_repeat_acks == 3);
    a->conn = NULL; teardown();
}

static struct ETCP_DGRAM* prepare_repeat_feedback(void) {
    a->ack_reply_pending = 1;
    struct ETCP_DGRAM* pkt = etcp_request_pkt(conn); CHECK(pkt && pkt->link == a);
    return pkt;
}

static void ack_repeat_rx(void) {
    struct ETCP_SOCKET udp = {0};
    setup(); a->conn = &udp; b->link_status = 0; conn->got_initial_pkt = 1;
    uint64_t first = test_serial(1, a->remote_link_id, 100);
    receive_serial(a, 2, 1, first);
    fail_rx_data = 1; receive_serial(a, 3, 1, first + 1);
    CHECK(!etcp_tx_queue_rs_ack(a, 3, etcp_tx_attempt_id(3, 1)));
    receive_serial(a, 4, 1, first + 2); mature_acks(a);
    struct ETCP_DGRAM* pkt = prepare_repeat_feedback();
    CHECK(pkt->ack_count == 3 && !pkt->ack_repeat_offset && pkt->feedback_ordinal == 1);
    etcp_tx_complete(pkt, 0); memory_pool_free(inst.pkt_pool, pkt);
    CHECK(!a->feedback_ordinal && a->ack_q->count == 3 && !a->ack_repeat_rx);
    pkt = prepare_repeat_feedback(); etcp_tx_complete(pkt, 1); memory_pool_free(inst.pkt_pool, pkt);
    CHECK(a->ack_repeat_rx && !a->ack_q->count); etcp_ack_repeat_sent(a, 1);
    /* Datagrams 1..4 потерялись на сети. Пятая принята локально, но sendto завершился ошибкой. */
    for (unsigned i = 2; i <= 6; i++) {
        pkt = prepare_repeat_feedback(); CHECK(!pkt->ack_repeat_offset && pkt->feedback_ordinal == i);
        etcp_tx_complete(pkt, 1); memory_pool_free(inst.pkt_pool, pkt);
        if (i != 5) etcp_ack_repeat_sent(a, i);
    }
    etcp_rx_note_data(a, first + 4); CHECK(a->rx_order.pending == 1);
    pkt = prepare_repeat_feedback(); CHECK(pkt->ack_repeat_offset && pkt->feedback_ordinal == 7);
    uint8_t expected[ETCP_ACK_REPEAT_HEADER_SIZE + 1];
    unsigned size = repeat_wire(expected, first, 3, 0, (const uint8_t[]){5}, 1);
    CHECK(!memcmp(pkt->data + pkt->ack_repeat_offset, expected, size));
    CHECK(pkt->commit_gap == pkt->ack_repeat_offset + size && pkt->data[pkt->commit_gap] == ETCP_SECTION_GAP);
    etcp_tx_complete(pkt, 0); memory_pool_free(inst.pkt_pool, pkt);
    CHECK(a->feedback_ordinal == 6 && !conn->diagnostic_ack_repeat_sections && a->rx_order.pending == 1);
    pkt = prepare_repeat_feedback();
    CHECK(pkt->ack_repeat_offset && !memcmp(pkt->data + pkt->ack_repeat_offset, expected, size));
    etcp_tx_complete(pkt, 1); memory_pool_free(inst.pkt_pool, pkt); etcp_ack_repeat_sent(a, 7);
    CHECK(conn->diagnostic_ack_repeat_sections == 1 && conn->diagnostic_ack_repeat_wire_bytes == size);
    CHECK(!a->rx_order.pending && a->rx_order.gap_history[0].sends == 1 && a->rx_order.gap_history[0].first == (uint32_t)first + 3);
    etcp_ack_repeat_carrier_reset(a); etcp_ack_repeat_sent(a, 6);
    CHECK(!a->ack_repeat_rx && !a->feedback_sent[3].ordinal && !a->feedback_sent[3].sent_us && a->feedback_ordinal == 7);
    a->conn = NULL; teardown();
}

// К новой группе прикладываем даже предыдущую отправку. Случайные встречные DATA не вытесняют её из архива.
static void ack_repeat_grouped(void) {
    struct ETCP_SOCKET udp = {0};
    setup(); a->conn = &udp; b->link_status = 0;
    uint64_t first = test_serial(1, a->remote_link_id, 1020);
    a->rx_order.stream = first >> 32;
    a->rx_order.reordered = ETCP_LINK_REORDER_LIMIT;
    a->ack_group = 32; a->ack_hold_us = 9375;
    struct ETCP_DGRAM* pkt = memory_pool_alloc(inst.pkt_pool); CHECK(pkt);
    memset(pkt, 0, sizeof(*pkt)); pkt->link = a;
    for (unsigned i = 0; i < 80; i++) CHECK(!etcp_tx_queue_data_ack(a, i+1, etcp_tx_attempt_id(i+1, 1), first+i));
    pkt->feedback_ordinal = 1; pkt->ack_count = 80; etcp_tx_complete(pkt, 1);
    uint8_t expected[ETCP_ACK_REPEAT_HEADER_SIZE+8], out[sizeof(expected)];
    uint64_t now = get_time_us()+2000;
    pkt->feedback_ordinal = 2; pkt->ack_count = 1;
    CHECK(!etcp_ack_repeat_snapshot(pkt, out, sizeof(out), now));
    etcp_ack_repeat_sent(a, 1);
    unsigned size = repeat_wire(expected, first+16, 64, 1, (const uint8_t[]){64}, 1);
    CHECK(etcp_ack_repeat_snapshot(pkt, out, sizeof(out), now) == size && !memcmp(out, expected, size));
    pkt->ack_count = 0;
    CHECK(!etcp_ack_repeat_snapshot(pkt, out, sizeof(out), now));
    // При обычном времени ACK меняем только состав списка. Первичный ACK ещё слишком свеж для обхода архива.
    a->ack_group = a->ack_hold_us = 0;
    a->forward_rx.ref_us = 100000;
    CHECK(!a->data_history);
    a->data_history = u_calloc(1, sizeof(*a->data_history));
    CHECK(a->data_history);
    a->data_history->head = first+79;
    a->data_history->shape = ETCP_JITTER_LOW;
    a->data_history->profile_samples = 64;
    for (unsigned i = 2; i <= 4; i++) etcp_ack_repeat_sent(a, i);
    a->data_history->profile_us = a->feedback_sent[0].sent_us;
    now = a->data_history->profile_us + 20000;
    pkt->feedback_ordinal = 5; pkt->ack_count = 1;
    CHECK(!etcp_ack_repeat_snapshot(pkt, out, sizeof(out), now));
    CHECK(etcp_ack_repeat_snapshot(pkt, out, sizeof(out), now+1) == size && !memcmp(out, expected, size));
    a->data_history->shape = ETCP_JITTER_RANDOM;
    CHECK(!etcp_ack_repeat_snapshot(pkt, out, sizeof(out), now+1));
    CHECK(!a->ack_group && !a->ack_hold_us);
    a->ack_group = 32; a->ack_hold_us = 9375;
    for (unsigned i = 5; i <= 8; i++) etcp_ack_repeat_sent(a, i);
    pkt->feedback_ordinal = 9; pkt->ack_count = 1;
    CHECK(etcp_ack_repeat_snapshot(pkt, out, sizeof(out), now) == size && !memcmp(out, expected, size));
    size = repeat_wire(expected, first+72, 8, 0, (const uint8_t[]){255}, 1);
    CHECK(etcp_ack_repeat_snapshot(pkt, out, size, now) == size && !memcmp(out, expected, size));
    CHECK(!etcp_ack_repeat_snapshot(pkt, out, size-1, now));
    memory_pool_free(inst.pkt_pool, pkt);
    a->conn = NULL; teardown();
}

static void ack_repeat_cursor(void) {
    struct ETCP_SOCKET udp = {0};
    setup(); a->conn = &udp; b->link_status = 0;
    uint64_t first = test_serial(1, a->remote_link_id, 1020);
    a->rx_order.stream = first >> 32;
    uint8_t out[ETCP_ACK_REPEAT_HEADER_SIZE + 64];
    struct ETCP_DGRAM* pkt = memory_pool_alloc(inst.pkt_pool); CHECK(pkt);
    memset(pkt, 0, sizeof(*pkt)); pkt->link = a;
    for (unsigned i = 0; i < 3; i++) CHECK(!etcp_tx_queue_data_ack(a, i + 1, etcp_tx_attempt_id(i + 1, 1), first + i * 8));
    pkt->feedback_ordinal = 1; pkt->ack_count = 3; etcp_tx_complete(pkt, 1);
    pkt->ack_count = 0;
    for (unsigned i = 2; i <= 5; i++) { pkt->feedback_ordinal = i; etcp_tx_complete(pkt, 1); etcp_ack_repeat_sent(a, i); }
    ack_now_us = get_time_us(); ack_clock_active = 1;
    for (unsigned i = 0; i < 3; i++) {
        ack_now_us += 2000; pkt->feedback_ordinal = a->feedback_ordinal + 1;
        CHECK(!etcp_ack_repeat_snapshot(pkt, out, ETCP_ACK_REPEAT_HEADER_SIZE, ack_now_us));
        unsigned size = etcp_ack_repeat_snapshot(pkt, out, ETCP_ACK_REPEAT_HEADER_SIZE + 1, ack_now_us);
        uint8_t expected[ETCP_ACK_REPEAT_HEADER_SIZE + 1];
        CHECK(size == repeat_wire(expected, first + i * 8, 1, 0, (const uint8_t[]){1}, 1) && !memcmp(out, expected, size));
        pkt->ack_repeat_offset = ETCP_ACK_BASE_SIZE; pkt->data_len = ETCP_ACK_BASE_SIZE + size;
        memcpy(pkt->data + pkt->ack_repeat_offset, out, size); etcp_tx_complete(pkt, 1);
        CHECK(!etcp_ack_repeat_snapshot(pkt, out, sizeof(out), ack_now_us + 1999));
    }
    CHECK(conn->diagnostic_ack_repeat_sections == 3);
    etcp_ack_repeat_carrier_reset(a); pkt->ack_repeat_offset = 0; pkt->ack_repeat_next = pkt->ack_repeat_end = 0;
    for (unsigned batch = 0; batch < 3; batch++) {
        for (unsigned i = 0; i < 200; i++) {
            unsigned seq = batch * 200 + i + 1;
            CHECK(!etcp_tx_queue_data_ack(a, seq, etcp_tx_attempt_id(seq, 1), first + seq - 1));
        }
        pkt->ack_count = 200; pkt->feedback_ordinal = a->feedback_ordinal + 1; etcp_tx_complete(pkt, 1);
    }
    pkt->ack_count = 0;
    for (unsigned i = 0; i < 4; i++) {
        pkt->feedback_ordinal = a->feedback_ordinal + 1; etcp_tx_complete(pkt, 1); etcp_ack_repeat_sent(a, pkt->feedback_ordinal);
    }
    uint8_t expected[ETCP_ACK_REPEAT_HEADER_SIZE + 3];
    pkt->feedback_ordinal = a->feedback_ordinal + 1;
    unsigned size = etcp_ack_repeat_snapshot(pkt, out, sizeof(expected), ack_now_us);
    CHECK(size == repeat_wire(expected, first, 512, 1, (const uint8_t[]){0, 0, 2}, 3) && !memcmp(out, expected, size));
    pkt->ack_repeat_offset = ETCP_ACK_BASE_SIZE; pkt->data_len = ETCP_ACK_BASE_SIZE + size;
    memcpy(pkt->data + pkt->ack_repeat_offset, out, size); etcp_tx_complete(pkt, 1);
    ack_now_us += 2000; pkt->feedback_ordinal = a->feedback_ordinal + 1;
    size = etcp_ack_repeat_snapshot(pkt, out, sizeof(out), ack_now_us);
    CHECK(size == repeat_wire(expected, first + 512, 88, 1, (const uint8_t[]){88}, 1) && !memcmp(out, expected, size));
    memory_pool_free(inst.pkt_pool, pkt); a->conn = NULL; teardown();
}

static void fast_loss_attempts(void) {
    setup(); enable_models(); fill(a, 35, 100); fill(b, 2, 100);
    uint64_t first = test_serial(1, a->local_link_id, 1);
    CHECK(a->tx_link_serial == first + 34 && b->tx_link_serial == test_serial(2, b->local_link_id, 2));
    const uint8_t long_gap[] = {255,255,255,255,1}, short_gap[] = {3};
    receive_gap(a, 0, first, long_gap, sizeof(long_gap));
    receive_gap(b, 0, first, short_gap, sizeof(short_gap));
    receive_gap(a, 0, first + 34, short_gap, sizeof(short_gap));
    CHECK(!conn->diagnostic_fast_losses && !conn->input_send_q->count && a->inflight_packets == 35);
    receive_gap(a, 1, first, short_gap, sizeof(short_gap));
    CHECK(conn->diagnostic_fast_losses == 1 && conn->input_send_q->count == 1 && a->inflight_packets == 34);
    CHECK(a->bbr_lost_bytes_since_ack == 100 && !a->data_rto_streak && !conn->diagnostic_rtos);
    receive_gap(a, 1, first, short_gap, sizeof(short_gap)); CHECK(conn->diagnostic_fast_losses == 1);
    struct ETCP_DGRAM* pkt = request(); CHECK(pkt && pkt->link == b); memory_pool_free(inst.pkt_pool, pkt);
    CHECK(b->tx_link_serial == test_serial(2, b->local_link_id, 3) && b->inflight_packets == 3);
    CHECK(a->timeline.loss_gap == 1 && !a->timeline.retries && !b->timeline.loss_gap && b->timeline.retries == 1);
    ack_all(); teardown();
}

static void link_serial_exhaustion(void) {
    setup(); b->link_status = 0;
    conn->tx_link_generation = 1;
    a->tx_link_serial = test_serial(1, a->local_link_id, UINT32_MAX - 1);
    fill(a, 2, 100);
    struct ETCP_TX_ATTEMPT* old = (struct ETCP_TX_ATTEMPT*)a->attempts->head;
    CHECK(old->link_serial == test_serial(1, a->local_link_id, UINT32_MAX));
    CHECK(a->tx_link_serial == test_serial(2, a->local_link_id, 1));
    receive_gap(a, 0, old->link_serial, (const uint8_t[]){1}, 1);
    CHECK(!conn->diagnostic_fast_losses && a->inflight_packets == 2);
    ack_all();

    conn->tx_link_generation = ETCP_LINK_GENERATION_MAX;
    a->tx_link_serial = test_serial(ETCP_LINK_GENERATION_MAX, a->local_link_id, UINT32_MAX);
    uint64_t old_epoch = conn->reset_id;
    enqueue(100); CHECK(!request());
    CHECK(conn->reset_id != old_epoch && conn->session_required && !conn->tx_link_generation && !a->tx_link_serial);
    confirm_test_session(); fill(a, 1, 100);
    CHECK(a->tx_link_serial == test_serial(1, a->local_link_id, 1));
    ack_all(); teardown();
}

static unsigned observed_events, observed_reason, observed_pacing;

static void observe_bbr_event(const struct ETCP_LINK* link, uint64_t id, const struct bbr_diag_event* event) {
    CHECK(link == a && id == link->bbr->diag_seq && id > 0);
    CHECK(event == &link->bbr->diag_history[(id - 1) % BBR_DIAG_HISTORY]);
    observed_events++;
    observed_reason = event->reason;
    observed_pacing = link->bbr_pacing_rate;
}

/* ACK ставит настоящий таймер активной пробы. Его снятие проверяется также подсчётом таймеров в teardown. */
static void forward_timer_lifecycle(void) {
    for (unsigned scenario = 0; scenario < 3; scenario++) {
        setup(); enable_models(); b->link_status = 0;
        struct ETCP_SOCKET udp = {0}; a->conn = &udp;
        fill(a, 2, 1000);
        struct bbr* model = a->bbr;
        model->mode = BBR_PROBE_BW; model->cycle_idx = BBR_BW_PROBE_CRUISE; model->full_bw_reached = 1;
        model->min_rtt_us = model->probe_rtt_min_us = model->udp.baseline_us = 1100;
        model->udp.safe_cwnd = model->udp.step_cwnd = a->bbr_model_cwnd = 4000;
        model->udp.safe_rate = 150000; model->udp.step_rate = a->bbr_model_pacing = 151500;
        model->udp.started_tb = get_time_tb(); model->udp.deadline_tb = model->udp.started_tb + 100;
        model->udp.confirm_tb = model->udp.deadline_tb;
        ack(((struct ETCP_TX_ATTEMPT*)a->attempts->head)->seq);
        CHECK(a->forward_timer && a->forward_timer_tb == model->udp.deadline_tb);
        observed_events = 0;
        conn->diagnostic_on_bbr_event = observe_bbr_event;
        if (!scenario) {
            uint64_t limit = model->udp.deadline_tb + 100;
            while (a->forward_timer && get_time_tb() < limit) test_clock_poll(ua, 1);
            CHECK(!a->forward_timer && !model->udp.deadline_tb && a->bbr_pacing_rate == 150000);
            CHECK(model->diag_seq && model->diag_history[(model->diag_seq-1) % BBR_DIAG_HISTORY].reason == BBR_DIAG_FEEDBACK_TIMEOUT);
            CHECK(observed_events == 1 && observed_reason == BBR_DIAG_FEEDBACK_TIMEOUT && observed_pacing == 150000);
        } else if (scenario == 1) {
            etcp_tx_link_reset(a, 1);
            CHECK(!a->forward_timer && !model->udp.deadline_tb);
            CHECK(observed_events == 1 && observed_reason == BBR_DIAG_RESET && observed_pacing == BBR_BOOTSTRAP_BYTES_PER_SEC);
        }
        conn->diagnostic_on_bbr_event = NULL;
        a->conn = NULL; teardown();
    }
}

/* Проверяем реальные секции ACK в обе стороны, включая минимальный RTT меньше дискретности фильтра. */
static void forward_reference_wire(void) {
    const uint32_t measured[] = {0, 1, 999, 1000, 1001, 2000000, 2000001, UINT32_MAX};
    const uint32_t reference[] = {0, 1000, 1000, 1000, 1001, 2000000, 0, 0};
    for (unsigned i = 0; i < sizeof(measured)/sizeof(*measured); i++) {
        setup(); enable_models(); b->link_status = 0;
        struct ETCP_SOCKET udp = {0}; a->conn = &udp;
        a->bbr->min_rtt_us = measured[i];
        receive_till(a, 0, 1);
        struct ETCP_DGRAM* pkt = request();
        CHECK(pkt && !!pkt->commit_forward_ref == !!reference[i]);
        CHECK(a->bbr->min_rtt_us == measured[i]);
        etcp_conn_input(pkt);
        CHECK(a->forward_rx.ref_us == reference[i] && a->forward_ref_sent_us == reference[i]);
        a->conn = NULL; teardown();
    }
}

// Порог как для начала группировки ACK. Сравниваем с реально отправленной опорой даже после ошибки send.
static void forward_reference_correction(void) {
    setup(); enable_models(); b->link_status = 0;
    struct ETCP_SOCKET udp = {0}; a->conn = &udp;
    ack_now_us = get_time_us(); ack_clock_active = 1;
    const uint32_t samples[] = {167000, 157000, 150000, 149999, 149999, 149998};
    const uint32_t prepared[] = {167000, 0, 0, 149999, 149999, 0};
    for (unsigned i = 0; i < sizeof(samples)/sizeof(*samples); i++) {
        a->bbr->min_rtt_us = samples[i];
        receive_till(a, 0, 1);
        struct ETCP_DGRAM* pkt = etcp_request_pkt(conn);
        CHECK(pkt && pkt->commit_forward_ref == prepared[i]);
        etcp_tx_complete(pkt, i != 3);
        memory_pool_free(inst.pkt_pool, pkt);
        CHECK(a->forward_ref_sent_us == (i < 4 ? 167000 : 149999));
        CHECK(a->forward_ref_tx_us > ack_now_us);
        ack_now_us += 10000;
    }
    etcp_tx_link_reset(a, 0);
    CHECK(!a->forward_ref_sent_us && !a->forward_ref_tx_us);
    DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Forward RTT correction on cumulative change and failed send PASS");
    a->conn = NULL; teardown();
}

/* ACK несёт плотность именно завершённого окна. Некорректный флаг не подтверждает DATA. */
static void forward_density_wire(void) {
    enum { SINGLE, MULTIPLE, STALE, FUTURE_RX, NO_REPORT, SHORT_COMPACT, EMPTY_COMPACT, INVALID_AGE };
    for (unsigned scenario = SINGLE; scenario <= INVALID_AGE; scenario++) {
        setup(); enable_models(); b->link_status = 0; conn->got_initial_pkt = 1;
        struct ETCP_SOCKET udp = {0}; a->conn = &udp;
        ack_clock_active = 1; ack_now_us = UINT64_C(5000000000);
        fill(a, 1, 400);
        struct INFLIGHT_PACKET* packet = (struct INFLIGHT_PACKET*)conn->input_wait_ack->head;
        uint64_t serial = test_serial(1, a->remote_link_id, 0);
        etcp_forward_ref(a, 1100, ack_now_us);
        unsigned gap = scenario == SINGLE ? 10000 : 4000;
        for (unsigned i = 0; i < 7; i++) {
            ack_now_us += gap;
            etcp_forward_data(a, serial + i + 1, (uint16_t)(ack_now_us / 100), ack_now_us);
        }
        CHECK(a->forward_rx.multiple_data == (scenario != SINGLE));
        if (scenario == STALE) ack_now_us += 20001;
        if (scenario == MULTIPLE || scenario == FUTURE_RX || scenario >= SHORT_COMPACT) {
            a->rx_data_bytes = UINT64_C(6000000400);
            a->rx_data_time_us = ack_now_us + (scenario == FUTURE_RX ? 100000 : 0);
        }
        CHECK(!etcp_tx_queue_ack(a, packet->seq, packet->last_attempt_id));
        ack_now_us += ETCP_ACK_DELAY_US;
        struct ETCP_DGRAM* pkt = request(); CHECK(pkt && pkt->data[1] == 1);
        unsigned flags = pkt->data[ETCP_ACK_MARKS_AT];
        CHECK(!!(flags & ETCP_ACK_FORWARD_REPORT) == (scenario != STALE));
        CHECK(!!(flags & ETCP_ACK_FORWARD_MULTI_DATA) == (scenario != SINGLE && scenario != STALE));
        if (scenario == NO_REPORT) pkt->data[ETCP_ACK_MARKS_AT] = ETCP_ACK_FORWARD_MULTI_DATA;
        if (scenario >= SHORT_COMPACT) CHECK(flags & ETCP_ACK_COMPACT);
        if (scenario == SHORT_COMPACT) pkt->data_len = etcp_ack_wire_size(pkt->data)-1;
        if (scenario == EMPTY_COMPACT) pkt->data[1] = 0;
        if (scenario == INVALID_AGE) test_write_le(pkt->data + etcp_ack_compact_size(1)-10, 1, 8);
        ack_now_us += 1000;
        etcp_conn_input(pkt);
        if (scenario >= NO_REPORT) CHECK(!bbr_calls && a->inflight_bytes == 400);
        else {
            CHECK(bbr_calls == 1 && !a->inflight_bytes && last_sample.forward_sent_tb);
            CHECK(last_sample.forward.multiple_data == (scenario == MULTIPLE || scenario == FUTURE_RX));
            CHECK(last_sample.forward.marks == (flags & BBR_FWD_MASK));
            if (scenario == MULTIPLE) {
                CHECK(last_sample.rx_point.bytes == a->rx_data_bytes && last_sample.rx_point.time_us == a->rx_data_time_us);
                CHECK(last_sample.rx_point.tx_serial == a->tx_link_serial && a->tx_link_serial);
            } else CHECK(!last_sample.rx_point.time_us);
            if (scenario == FUTURE_RX) CHECK(!a->peer_rx_paced_time_us && !a->peer_rx_paced_bytes);
        }
        a->conn = NULL; teardown();
    }
}

static void forward_queue_feedback(void) {
    setup(); b->link_status = 0;
    struct ETCP_SOCKET socket = {0}; a->conn = &socket;
    uint64_t stream = test_serial(1, a->remote_link_id, 0), now = get_time_us(), tx = 6550000;
    unsigned n = 0;
    etcp_forward_ref(a, 200000, now);
    for (unsigned phase = 0; phase < 3; phase++) {
        uint32_t extra = phase == 1 ? 32000 : 0;
        for (unsigned i = 0; i < 80; i++) {
            n++;
            etcp_forward_data(a, stream + n, (uint16_t)((tx + 2000 * n) / 100), now + 2000 * n + extra);
        }
        unsigned marks = etcp_forward_marks(a, now + 2000 * n + extra);
        CHECK(marks & BBR_FWD_VALID);
        if (phase == 1) CHECK((marks & BBR_FWD_QUEUE) && a->forward_rx.delay_us == extra);
        else CHECK((marks & BBR_FWD_DRAINED) && !(marks & BBR_FWD_QUEUE));
        if (phase == 1) {
            uint64_t arrival = a->forward_rx.arrival_us, base = a->forward_rx.epoch_us;
            n++;
            etcp_forward_data(a, stream + n, (uint16_t)((tx + 2000 * n) / 100), arrival - 100);
            CHECK(a->forward_rx.time_reorders == 1 && a->forward_rx.serial == stream + n - 1);
            CHECK(a->forward_rx.arrival_us == arrival && a->forward_rx.epoch_us == base);
            CHECK(a->forward_rx.delay_us == extra && etcp_forward_marks(a, arrival) == marks);
            ack_clock_active = 1; ack_now_us = now + 2000 * n + extra + ETCP_ACK_DELAY_US;
            a->forward_rx.missing = 5; a->forward_rx.missing_p95 = 1;
            CHECK(!etcp_tx_queue_ack(a, 50, etcp_tx_attempt_id(50, 1)));
            mature_acks(a);
            struct ETCP_DGRAM* pkt = request(); CHECK(pkt && pkt->data[1] == 1);
            CHECK(pkt->data[ETCP_ACK_MARKS_AT] == (BBR_FWD_VALID | BBR_FWD_QUEUE | ETCP_ACK_FORWARD_MULTI_DATA | ETCP_ACK_FORWARD_REPORT));
            const uint8_t* fwd = pkt->data + etcp_ack_section_size(1);
            CHECK(etcp_ack_wire_size(pkt->data) == etcp_ack_section_size(1) + ETCP_ACK_FORWARD_SIZE);
            CHECK(fwd[0] == 64 && fwd[1] == 1 && fwd[2] == 0 && fwd[3] == 0 && fwd[4] == 5 && fwd[5] == 1);
            memory_pool_free(inst.pkt_pool, pkt);
            ack_clock_active = 0;
            /* Не подсовывать синтетическим часам переставленное прибытие при исчезновении очереди. */
            now += extra;
            tx += extra;
        }
    }
    uint64_t after_gap = a->forward_rx.arrival_us + 2000001;
    etcp_forward_data(a, stream + ++n, (uint16_t)(after_gap / 100), after_gap);
    CHECK(!a->forward_rx.flags && a->forward_rx.samples == 1 && a->forward_rx.epoch_us == after_gap && a->forward_rx.time_reorders == 1);
    uint64_t next_stream = test_serial(2, a->remote_link_id, 1);
    etcp_forward_data(a, next_stream, 0, after_gap - 100);
    CHECK(a->forward_rx.serial == next_stream && a->forward_rx.epoch_us == after_gap - 100);
    etcp_forward_ref(a, (1u << ETCP_FORWARD_REF_RTT_BITS) | 200000, now + 2000 * n);
    CHECK(!a->forward_rx.flags && a->forward_rx.ref_generation == 1);
    etcp_forward_ref(a, 200000, now + 2000 * n + 100);
    CHECK(a->forward_rx.ref_generation == 1);
    a->conn = NULL; teardown();
}

/* 1,5 мс обычного разброса и 8 мс устойчивой очереди на пути с minRTT 6 мс. */
static void short_forward_queue_feedback(void) {
    setup();
    struct ETCP_SOCKET socket = {0}; a->conn = &socket;
    uint64_t stream = test_serial(1, a->remote_link_id, 0), now = get_time_us(), tx = now;
    const unsigned delays_us[] = {0, 1500, 8000, 1500};
    unsigned serial = 0;
    etcp_forward_ref(a, 6000, now);
    for (unsigned phase = 0; phase < sizeof(delays_us) / sizeof(*delays_us); phase++) {
        /* На переходе к меньшей очереди сохраняем монотонный порядок прибытия DATA. */
        if (phase && delays_us[phase] < delays_us[phase-1]) tx += delays_us[phase-1] - delays_us[phase];
        for (unsigned n = 0; n < 30; n++) {
            tx += 2000;
            etcp_forward_data(a, stream + ++serial, (uint16_t)(tx / 100), tx + delays_us[phase]);
        }
        unsigned marks = etcp_forward_marks(a, tx + delays_us[phase]);
        CHECK(marks & BBR_FWD_VALID);
        CHECK(a->forward_rx.clear_us >= 2000 && a->forward_rx.clear_us <= 3000);
        if (delays_us[phase] == 8000) CHECK((marks & BBR_FWD_QUEUE) && !(marks & BBR_FWD_DRAINED));
        else CHECK((marks & BBR_FWD_DRAINED) && !(marks & BBR_FWD_QUEUE));
    }
    struct bbr_forward_thresholds short_limits = bbr_forward_thresholds(6000, 40000, 3000);
    CHECK(short_limits.clear_us == 3000 && short_limits.jitter_limit_us == 2700);
    for (unsigned n = 0; n < 5; n++) {
        tx += 12000;
        etcp_forward_data(a, stream + ++serial, (uint16_t)(tx / 100), tx + 1500);
    }
    CHECK(a->forward_rx.clear_us == 300 && !a->forward_rx.multiple_data);
    a->conn = NULL; teardown();
}

/* Один задержанный DATA и серия подряд дают по скачку на каждом крае, даже когда соседние номера приходят позже. */
static void udp_data_jitter_pulse(void) {
    enum { COUNT = 20, DELAY_MS = 7, FIRST = 5 };
    for (unsigned length = 1; length <= 3; length += 2) {
        setup();
        struct ETCP_SOCKET udp = {0}; a->conn = &udp;
        uint64_t base = test_serial(1, a->remote_link_id, 0), start = 1000000;
        for (unsigned ms = 0; ms < COUNT + DELAY_MS; ms++) {
            uint64_t rx = start + ms * 1000;
            if (ms < COUNT && (ms < FIRST || ms >= FIRST + length))
                etcp_rx_data_history(a, base + ms + 1, (uint16_t)(ms * 10), rx);
            if (ms >= FIRST + DELAY_MS && ms < FIRST + length + DELAY_MS) {
                unsigned original = ms - DELAY_MS;
                etcp_rx_data_history(a, base + original + 1, (uint16_t)(original * 10), rx);
            }
        }
        const struct ETCP_DATA_HISTORY* h = a->data_history;
        CHECK(h && h->pairs == COUNT - 1 && h->late == length);
        CHECK(h->sum_us == 2 * DELAY_MS * 1000);
        a->conn = NULL; teardown();
    }
}

/* Перемешивание, единичная смена задержки и плавная очередь имеют разную динамику при близком размахе relTT. */
static void udp_jitter_profiles(void) {
    setup();
    struct ETCP_SOCKET udp = {0}; a->conn = &udp;
    uint64_t base = test_serial(1, a->remote_link_id, 0), start = 6500000;
    enum { NORMAL, RAMP, STEP, SPIKE, RANDOM_DELAY, TWO_LEVELS, THREE_LEVELS, RECOVERY };
    const enum etcp_jitter_shape expected[] = {ETCP_JITTER_LOW, ETCP_JITTER_LOW, ETCP_JITTER_LOW, ETCP_JITTER_SPIKE,
        ETCP_JITTER_RANDOM, ETCP_JITTER_LEVELS, ETCP_JITTER_LEVELS, ETCP_JITTER_LOW};
    for (unsigned phase = NORMAL; phase <= RECOVERY; phase++, start += 400000) {
        unsigned delay[128];
        for (unsigned i = 0; i < 128; i++) {
            delay[i] = i % 6;
            if (phase == RAMP) delay[i] = i / 4;
            if (phase == STEP && i >= 64) delay[i] += 30;
            if (phase == SPIKE && i >= 40 && i < 46) delay[i] += 30;
            if (phase == RANDOM_DELAY) delay[i] = (i * 11) % 21;
            if (phase == TWO_LEVELS) delay[i] += (i % 2) * 30;
            if (phase == THREE_LEVELS) delay[i] += (i % 3) * 15;
        }
        /* Доставляем в порядке RX, в первом блоке метка TX переходит через 65535. */
        for (unsigned ms = 0; ms < 300; ms++) {
            for (unsigned i = 0; i < 128; i++) if (2 * i + delay[i] == ms) {
                uint64_t serial = base + phase * 128 + i + 1;
                etcp_rx_data_history(a, serial, (uint16_t)(start / 100 + 20 * i), start + ms * 1000);
            }
        }
        const struct ETCP_DATA_HISTORY* h = a->data_history;
        if (h) DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "relTT profile phase=%u shape=%d expected=%d noise_us=%u",
            phase, h->shape, expected[phase], h->noise_us);
        CHECK(h && h->shape == expected[phase]);
        if (phase == RANDOM_DELAY) CHECK(h->noise_us == 17000); // У 128 значений P10=1, P90=18 мс.
        else if (phase == TWO_LEVELS || phase == THREE_LEVELS) CHECK(h->noise_us >= 27000 && h->noise_us <= 35000);
        else CHECK(!h->noise_us);
    }
    a->conn = NULL; teardown();
}

/* Не записывать регулярные обгоны в потери. Настоящая дыра остаётся в маске после нового дедлайна. */
static void udp_jitter_reordering(void) {
    if (ETCP_LOSS_WINDOW_PACKETS != 128) return;
    setup();
    struct ETCP_SOCKET udp = {0}; a->conn = &udp; a->data_rtt_us = 24000;
    uint64_t base = test_serial(1, a->remote_link_id, 0), start = 6500000;
    for (unsigned ms = 1; ms <= 157; ms++) {
        if (ms % 2 && ms <= 30) continue;
        unsigned i = ms % 2 ? ms - 30 : ms;
        if (i > 128 || i == 126) continue;
        uint64_t now = start + ms * 1000;
        etcp_rx_data_history(a, base + i, (uint16_t)(start / 100 + 10 * i), now);
        etcp_rx_note_data_at(a, base + i, now);
        CHECK(!etcp_rx_loss_peek(a, 0));
    }
    CHECK(a->data_history->shape == ETCP_JITTER_LEVELS && a->data_history->noise_us == 30000);
    uint64_t proof = start + 128000;
    etcp_rx_note_data_at(a, base + 129, proof + 33999);
    CHECK(!etcp_rx_loss_peek(a, 0));
    etcp_rx_note_data_at(a, base + 130, proof + 34000);
    check_loss_sample(etcp_rx_loss_peek(a, 0), base + 128, 1, 1);
    CHECK(etcp_rx_loss_peek(a, 0)->mask[15] == (1u << 5));

    /* Редкие DATA собираются 20 мс, при явной очереди 40 мс хватает обычных двух окон по 10 мс. */
    uint64_t tx = start + 180000;
    etcp_forward_ref(a, 40000, tx);
    for (unsigned i = 0; i <= 8; i++) {
        uint64_t t = tx + 5000 * i;
        etcp_forward_data(a, base + 131 + i, (uint16_t)(t / 100), t);
        if (i == 2) CHECK(!a->forward_rx.flags_us);
        if (i == 4) CHECK(a->forward_rx.flags_us == t && !(a->forward_rx.flags & BBR_FWD_DRAINED));
    }
    CHECK(a->forward_rx.flags & BBR_FWD_DRAINED);
    struct strbuf text = strbuf_new();
    CHECK(!etcp_udp_append_monitor(&text, a, tx + 40000));
    DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "Monitor after reordering:\n%s", strbuf_str(&text));
    CHECK(strstr(strbuf_str(&text), "UDP RX relTT shape=levels profile=fresh"));
    CHECK(strstr(strbuf_str(&text), "p90_p10_us=30000 rel_tt_noise_us=30000"));
    CHECK(strstr(strbuf_str(&text), "gap_ms=30 crossings="));
    CHECK(strstr(strbuf_str(&text), "queue=0 drained=1"));
    CHECK(strstr(strbuf_str(&text), "last_window_us=20000 period_us=10000 samples=4 extended=yes"));
    CHECK(strstr(strbuf_str(&text), "last_end=128 base_cutoff_us=10000 cutoff_us=34000 missing=1 late=0"));
    for (unsigned i = 0; i <= 2; i++) {
        uint64_t t = tx + 50000 + i * 10000;
        etcp_forward_data(a, base + 140 + i, (uint16_t)(t / 100), t + 40000);
    }
    CHECK(a->forward_rx.flags & BBR_FWD_QUEUE);
    strbuf_reset(&text);
    CHECK(!etcp_udp_append_monitor(&text, a, tx + 110000));
    CHECK(strstr(strbuf_str(&text), "queue=1 drained=0") && strstr(strbuf_str(&text), "extended=no"));
    strbuf_reset(&text);
    CHECK(!etcp_udp_append_monitor(&text, a, a->data_history->profile_us + 1000000));
    CHECK(strstr(strbuf_str(&text), "profile=stale age_ms=1000 p90_p10_us=30000 rel_tt_noise_us=0"));
    CHECK(a->data_history->noise_us == 30000); // Снимок не меняет регулятор.
    strbuf_free(&text);
    tx += 1500000;
    etcp_rx_data_history(a, base + 143, (uint16_t)(tx / 100), tx);
    CHECK(a->data_history->shape == ETCP_JITTER_UNKNOWN && !a->data_history->noise_us);
    a->conn = NULL; teardown();
}

static void udp_data_history(void) {
    setup();
    struct ETCP_SOCKET socket = {0}; a->conn = &socket;
    uint64_t base = test_serial(1, a->remote_link_id, 0), now = 5000000;
    etcp_rx_data_history(a, base + 1, 65520, 0);
    CHECK(!a->data_history);
    etcp_rx_data_history(a, base + 1, 65520, now);
    struct ETCP_DATA_HISTORY* h = a->data_history;
    CHECK(h && h->head == base + 1 && h->span == 1 && !h->pairs && !h->receive_us[1]);
    etcp_rx_data_history(a, base + 4, 14, now + 3000);
    CHECK(h->span == 4 && h->present[0] == 0x12 && !h->pairs);
    etcp_rx_data_history(a, base + 2, 65530, now + 5000);
    CHECK(h->pairs == 1 && h->sum_us == 4000 && h->late == 1);
    etcp_rx_data_history(a, base + 3, 4, now + 5700);
    CHECK(h->pairs == 3 && h->sum_us == 8000 && h->late == 2 && h->present[0] == 0x1e);
    uint8_t repaired[ETCP_RS_SYMBOL_HEADER_SIZE + 1] = {2, 0, 0, 0, 1, 0, 1, 0, 0x5a};
    conn->got_initial_pkt = 1;
    uint64_t data_before = a->rx_data_bytes, parity_before = a->rx_parity_bytes;
    CHECK(etcp_rs_deliver(a, base + 5, repaired, sizeof(repaired)));
    CHECK(a->rx_data_bytes == data_before && a->rx_parity_bytes == parity_before);
    CHECK(h->head == base + 4 && h->pairs == 3 && h->present[0] == 0x1e);
    etcp_rx_data_history(a, base + 2, 123, now + 1000000);
    CHECK(h->last_pairs == 3 && h->last_jitter_us == 2666 && !h->pairs && !h->late);
    CHECK(h->send_tb[2] == 65530 && h->receive_us[2] == 5000);

    uint64_t high = base + 4 + ETCP_DATA_HISTORY_SIZE;
    etcp_rx_data_history(a, high, 16, now + 1000200);
    CHECK(h->head == high && h->span == ETCP_DATA_HISTORY_SIZE && h->present[0] == 0x10 && !h->pairs);
    etcp_rx_data_history(a, high - ETCP_DATA_HISTORY_SIZE, 14, now + 1000300);
    CHECK(h->too_old == 1 && h->receive_us[4] == 1000200);
    etcp_rx_data_history(a, high - ETCP_DATA_HISTORY_SIZE + 1, 15, now + 1000400);
    CHECK(h->late == 1 && h->present[0] == 0x30 && !h->pairs); // Соседние слоты на противоположных концах диапазона.
    etcp_rx_data_history(a, high + 1, 18, now + 1000500);
    CHECK(h->pairs == 1 && h->sum_us == 100 && h->receive_us[5] == 1000500);
    high += ETCP_DATA_HISTORY_SIZE + 15;
    etcp_rx_data_history(a, high, 20, now + 1000700);
    CHECK(!h->present[0] && h->head == high && h->span == ETCP_DATA_HISTORY_SIZE && h->pairs == 1);

    etcp_rx_data_history(a, high + 1, 20, now + 7554300); // Полный оборот метки TX после простоя.
    CHECK(h->head == high + 1 && h->span == 1 && !h->pairs && !h->last_pairs);
    etcp_rx_data_history(a, high, 20, now + 7554400);
    CHECK(h->too_old == 1 && !h->pairs);
    uint64_t next = test_serial(2, a->remote_link_id, 3);
    etcp_rx_data_history(a, next, 10, now + 7554500);
    etcp_rx_data_history(a, high + 2, 25, now + 7554600);
    CHECK(h->head == next && h->span == 3 && !h->pairs && !h->too_old);
    etcp_rx_data_history(a, next - 1, 9, now + 7554700);
    CHECK(h->pairs == 1 && h->sum_us == 300);
    uint64_t seam = next - 3 + ETCP_DATA_HISTORY_SIZE;
    etcp_rx_data_history(a, seam - 1, 11, now + 7554800);
    etcp_rx_data_history(a, seam + 3, 15, now + 7555200);
    CHECK(h->present[0] == 0x08 && h->pairs == 1);
    etcp_rx_data_history(a, seam, 12, now + 7555300);
    CHECK(h->present[0] == 0x09 && h->pairs == 2 && h->sum_us == 700);
    etcp_rx_set_remote_link_id(a, a->remote_link_id + 1);
    CHECK(!a->data_history);

    base = test_serial(3, a->remote_link_id, 0);
    etcp_forward_ref(a, 1000, now);
    no_alloc = 1;
    etcp_rx_data_history(a, base + 1, 10, now);
    etcp_rx_data_history(a, base + 2, 20, now + 1000);
    etcp_forward_data(a, base + 1, 10, now);
    etcp_forward_data(a, base + 2, 20, now + 1000);
    no_alloc = 0;
    CHECK(unexpected_alloc == 1 && a->data_history_unavailable && !a->data_history && a->forward_rx.samples == 2);
    etcp_rx_set_remote_link_id(a, a->remote_link_id + 1);
    CHECK(!a->data_history_unavailable);
    a->conn = NULL; teardown();
}

static void forward_loss_feedback(void) {
    setup();
    struct ETCP_SOCKET socket = {0}; a->conn = &socket; a->data_rtt_us = 200000;
    uint64_t stream = test_serial(1, a->remote_link_id, 0), now = 100000;
    const unsigned w = ETCP_LOSS_WINDOW_PACKETS;
    for (unsigned i = 1; i <= 12 * w; i++) {
        if (i % w == 1) etcp_forward_ref(a, 200000, now);
        unsigned index = (i - 1) % w, block = (i - 1) / w;
        now += 500;
        if ((block < 9 && index == 11) || (block >= 9 && block < 11 && index >= 11 && index <= 14)) continue;
        etcp_forward_data(a, stream + i, (uint16_t)(now / 100), now);
        etcp_rx_note_data_at(a, stream + i, now);
        if (block == 10 && index == w - 1) CHECK(!(a->forward_rx.flags & BBR_FWD_LOSS));
        if (block == 11 && index == w - 10) {
            CHECK(a->forward_rx.flags & BBR_FWD_LOSS);
            CHECK(a->forward_rx.missing_p95 == 1 && a->forward_rx.missing == 4);
        }
        if (i % w == 0 && i < 12 * w) etcp_rx_loss_stats_flush(a, now);
    }
    now += 2500000;
    etcp_forward_data(a, stream + 12 * w + 1, (uint16_t)(now / 100), now);
    CHECK(!(etcp_forward_marks(a, now) & BBR_FWD_LOSS));
    CHECK(a->forward_rx.loss_count >= 8); // Пауза не засчитывается в фон и не стирает его.
    a->conn = NULL; teardown();
}

int main(void) {
    debug_config_init(); debug_set_level(DEBUG_LEVEL_ERROR);
    if (getenv("UTUN_TEST_TRACE")) debug_set_category_level(DEBUG_CATEGORY_ETCP, DEBUG_LEVEL_TRACE);
    else if (getenv("UTUN_TEST_DEBUG")) debug_set_category_level(DEBUG_CATEGORY_ETCP, DEBUG_LEVEL_DEBUG);
    test_clock_init(10);
    size_t baseline = u_get_allocated_count();
    void (*cases[])(void) = {selection, boundaries_ack_burst, late_ack_and_migration, lost_ack_and_shrink,
        grow_and_session, allocation_and_send_failure, removed_link_and_bbr, pacing_reset_close, initial_readiness,
        config_limits, timer_failure, immediate_send, ack_shared_pacing, bbr_delivery_clock, bbr_probe_window,
        udp_bbr_separate_flight_limit, udp_adaptive_controller, tcp_initial_window,
        rto_path_rtt_growth, rto_timestamp_rearm, retransmission_timeout, pacing_rate_changes, pacing_timer_failure,
        retry_rotation, independent_attempt_acks, ack_repeat_codec, ack_repeat_tx, ack_repeat_rx, ack_repeat_grouped, ack_repeat_cursor,
        retry_waits_for_alternative, retry_alternative_lifecycle,
        send_queue_scan, send_queue_input_admission,
        retry_full_round_history, retry_history_slot_reuse, fast_stall_progress, stalled_retry_selection,
        path_check_lifecycle, path_check_reset, path_check_miss_budget, input_admission_callbacks,
        ack_absolute_deadline, ack_group_deadline, ack_piggyback_deadlines, ack_partial_piggyback, ack_timer_interleaving,
        ack_urgent_and_oom, ack_partial_frame_and_lifecycle, ack_sender_failure, ack_link_lifecycle, ack_due_other_link,
        udp_till_probe, udp_reordered_recovery_rtt,
        transport_dispatch_clocks, udp_jitter_rto, udp_grouped_ack_rto, udp_silence_during_scan, udp_silence_with_timer, udp_silent_rto,
        ack_compact_boundaries, ack_split_series, ack_timing_batch, ack_timing_clocks, ack_timing_drift,
        receive_admission_and_path_acks, peer_window_queries, pacing_continuity, pacing_data_units, attempt_memory_limits,
        normalizer_rx_oom, normalizer_tx_oom, normalizer_callback_abort, reset_without_allocation, restart_allocation_failures,
        receiver_delivery_clock, receiver_bandwidth_bounds, receiver_single_window, receiver_paced_pair,
        receiver_point_lifecycle, receiver_parity_point, receiver_point_wire, receiver_point_truncated,
        compact_attempt_identity, compact_attempt_exhaustion, compact_sequence_exhaustion,
        link_order_window, link_rx_loss_counters, link_loss_measurement, link_loss_feedback, link_loss_batch_and_retry,
        gap_wire_and_boundaries, gap_after_pause, gap_rare_reordering, gap_short_reordering, gap_repeat_limit, gap_repeat_mtu_and_history,
        fast_loss_attempts, link_serial_exhaustion,
        pacing_first_ready, pacing_late_wakeup, pacing_rearm_failure, pacing_ready_lifecycle, forward_timer_lifecycle, forward_reference_wire,
        forward_reference_correction,
        forward_density_wire, forward_queue_feedback, short_forward_queue_feedback, forward_loss_feedback, udp_data_history,
        udp_data_jitter_pulse, udp_jitter_profiles, udp_jitter_reordering, ack_on_rto_deadline, stalled_tail_wakeup, grouped_data_rto,
        deferred_tail_wakeup, deferred_tail_ack, deferred_retry_and_rto, deferred_retry_lifecycle, deferred_retry_probe};
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        cases[i](); CHECK(u_get_allocated_count() == baseline);
        DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "PASS ETCP window scenario %u", i);
    }
    test_clock_finish();
    return 0;
}
