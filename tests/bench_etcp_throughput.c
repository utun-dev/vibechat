/* Linux: два процесса с независимыми uasync, настоящий UDP loopback, проверка каждого байта и порядка.
 * bench_etcp_throughput [TX=4] [bytes=1200] [window=1024] [seconds=5] [RX=TX] [CSV].
 * Одна секунда прогрева, затем goodput по доставленным сообщениям; ACK дренируются отдельно.
 * С CSV прогрев входит в seconds, RX привязан к 127.0.0.2 для отдельного управления задержкой DATA.
 * UTUN_BENCH_CWND задаёт bbr_max_cwnd в байтах; без переменной действует штатный лимит.
 * UTUN_BENCH_ETCP_INFO — важные события, UTUN_BENCH_ETCP_DEBUG — сводки TX и BBR, UTUN_BENCH_ETCP_TRACE — все шаги.
 * История решений отправителя пишется в <CSV>.events.csv при любом уровне журнала.
 * UTUN_BENCH_BBR_STEP_PCT/BUDGET_PCT/SHAPE включают прежний UDP CRUISE для сравнения. UTUN_BENCH_BBR_FORWARD добавляет CSV прямого пути.
 * UTUN_BENCH_GATE — общий файл старта после прогрева одной DATA, UTUN_BENCH_REVERSE меняет направление пары.
 * CPU учитывает все потоки процесса; crypto=info даёт профиль пула при stop. */
#include <limits.h>
#include <stdatomic.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <sys/resource.h>
#include "../lib/platform_compat.h"
#include <time.h>
#include <stdio.h>
#include <stdint.h>
#include "test_net.h"
#include "etcp.h"
#include "etcp_api.h"
#include "etcp_bbr.h"
#include "etcp_packet_stats.h"
#include "etcp_link_io.h"
#include "etcp_rs.h"
#include "etcp_tx.h"
#include "pkt_normalizer.h"
#include "../lib/mem.h"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL pid=%d line=%d: %s\n", getpid(), __LINE__, #x); abort(); } } while (0)
#define SECOND_NS UINT64_C(1000000000)
#define SAMPLE_NS (SECOND_NS / 40)
#define ARRIVAL_SLOTS 65536u

static const char *pub[2] = {
    "7c3bfd8ea1410a9b3d979f56743ca8cd7f52a6e33c7bdcd3cd56163e11b6274f",
    "7eed321823c7cb73564d958d516c37d7cb4b2455b6222cd5a0aab5b6bdcacb5d"
};
static const char *priv[2] = {
    "704f2e012c8fa8768130cb0f988a997dccb628372bc5ceccacc78dcbfec5916f",
    "38240cb82199e504686507f11f6eaa4f740fde6f0c425c495e49a523019a5d68"
};
struct shared {
    atomic_uint received, stop, ready; // Общая память: приёмник публикует только полностью проверенные сообщения.
    double cpu[2];                   // Каждый процесс пишет свою запись, родитель читает после waitpid.
    atomic_uint_fast64_t arrivals[ARRIVAL_SLOTS]; // seq в старших 32 битах, первые 32 физические попытки — в младших.
};
struct endpoint { struct sockaddr_storage addr; uint64_t id; };
static struct shared *shared;
static unsigned packet_size;
static uint8_t reference[8192];
static FILE *pauses, *forward_csv, *pace_csv, *events_csv, *rto_csv;
static uint8_t bbr_step_pct, bbr_budget_pct, bbr_probe_shape;
static int trace_forward;
static uint64_t gap_start, last_app_rx;
static uint32_t gap_seq;
static uint64_t rto_rx_seen, rto_rx_seen_pending, rto_rx_unknown;
static uint64_t fresh_data_wire, retry_data_wire, parity_wire;
static int trace_tx;
static unsigned max_attempt, peak_seq;
static uint64_t data_attempts;

static uint64_t clock_ns(clockid_t clock) {
    struct timespec t;
    CHECK(!clock_gettime(clock, &t));
    return (uint64_t)t.tv_sec * SECOND_NS + t.tv_nsec;
}
static uint64_t now(void) { return clock_ns(CLOCK_MONOTONIC); }

static FILE *open_csv(const char *path, const char *suffix) {
    char name[PATH_MAX];
    int n = snprintf(name, sizeof(name), "%s%s", path, suffix);
    CHECK(n >= 0 && (size_t)n < sizeof(name));
    FILE *csv = fopen(name, "w");
    if (!csv) { perror(name); CHECK(csv); }
    return csv;
}

// Явный выбор параметров прежних проб оставляем для воспроизведения старой матрицы.
int __real_adaptive_init(struct ETCP_LINK *link);
int __wrap_adaptive_init(struct ETCP_LINK *link) {
    if (!bbr_step_pct && !bbr_budget_pct && !bbr_probe_shape) return __real_adaptive_init(link);
    DEBUG_INFO(DEBUG_CATEGORY_ETCP, "Throughput bench legacy UDP step=%u budget=%u shape=%u", bbr_step_pct, bbr_budget_pct, bbr_probe_shape);
    return 0;
}

void __real_etcp_loadbalancer_set_pacing_rate(struct ETCP_LINK *link, uint32_t rate);
void __wrap_etcp_loadbalancer_set_pacing_rate(struct ETCP_LINK *link, uint32_t rate) {
    uint32_t old_rate = link->bbr_pacing_rate;
    __real_etcp_loadbalancer_set_pacing_rate(link, rate);
    const struct bbr *bbr = link->bbr;
    if (pace_csv && bbr && etcp_forward_udp(link) && old_rate != link->bbr_pacing_rate)
        CHECK(fprintf(pace_csv, "%llu,%u,%u,%u,%d\n", (unsigned long long)get_time_us(), link->bbr_pacing_rate,
            bbr->udp.safe_rate, bbr->udp.deadline_tb ? bbr->udp.step_rate : bbr->udp.safe_rate, bbr_diagnostic_phase(bbr)) > 0);
}

void __real_bbr_main(struct bbr *bbr, const struct bbr_rate_sample *rs, uint32_t *cwnd, uint32_t *pace,
    uint32_t mss, uint32_t flight, int limited);
void __wrap_bbr_main(struct bbr *bbr, const struct bbr_rate_sample *rs, uint32_t *cwnd, uint32_t *pace,
    uint32_t mss, uint32_t flight, int limited) {
    if (rs->is_native_udp && (bbr_step_pct || bbr_budget_pct || bbr_probe_shape)) {
        struct bbr_rate_sample tuned = *rs;
        tuned.udp_probe_max_pct = bbr_step_pct; tuned.udp_probe_budget_pct = bbr_budget_pct;
        tuned.udp_probe_shape = bbr_probe_shape;
        __real_bbr_main(bbr, &tuned, cwnd, pace, mss, flight, limited);
    } else __real_bbr_main(bbr, rs, cwnd, pace, mss, flight, limited);
}

void __real_etcp_forward_data(struct ETCP_LINK *link, uint64_t serial, uint16_t stamp, uint64_t received_us);
void __wrap_etcp_forward_data(struct ETCP_LINK *link, uint64_t serial, uint16_t stamp, uint64_t received_us) {
    __real_etcp_forward_data(link, serial, stamp, received_us);
    if (!forward_csv) return;
    /* В сетевом пространстве бенчмарка часы общие. Разность по модулю покрывает задержки до 6.5536 с. */
    uint32_t delay_us = (uint16_t)(received_us / 100 - stamp) * 100u;
    CHECK(fprintf(forward_csv, "%llu,%u\n", (unsigned long long)received_us, delay_us) > 0);
}

static void pause_row(const char *kind, uint64_t start, uint64_t end, uint32_t seq, unsigned attempt, const char *cause) {
    CHECK(fprintf(pauses, "%s,%llu,%llu,%u,%u,%s\n", kind, (unsigned long long)start, (unsigned long long)end, seq, attempt, cause) > 0);
}

/* Голова действительно отсутствует, а более поздние DATA уже стоят в очереди. */
static void observe_hole(struct ETCP_CONN *c) {
    uint32_t next = c->last_delivered_id + 1;
    if (gap_seq != next && c->recv_q->count && !queue_find_data_by_index(c->recv_q, &next)) {
        gap_seq = next; gap_start = now();
    }
}

/* ACK ставится после помещения DATA в recv_q, до сборки. Номер попытки берём с принятого DATA. */
static void observe_data(struct ETCP_CONN *c, uint32_t seq, uint16_t attempt, int rs) {
    if (!pauses) return;
    uint32_t next = c->last_delivered_id + 1;
    if (seq > next) observe_hole(c);
    else if (seq == next && gap_seq == next) {
        pause_row("ordered", gap_start, now(), seq, attempt, rs ? "rs" : attempt > 1 ? "retry" : "original");
        gap_seq = 0;
    }
}

int __real_etcp_tx_queue_data_ack(struct ETCP_LINK *link, uint32_t seq, uint64_t id, uint64_t serial);
int __wrap_etcp_tx_queue_data_ack(struct ETCP_LINK *link, uint32_t seq, uint64_t id, uint64_t serial) {
    uint16_t attempt = (uint16_t)id;
    if (pauses && attempt && attempt <= 32) {
        atomic_uint_fast64_t *slot = &shared->arrivals[seq % ARRIVAL_SLOTS];
        uint64_t tag = atomic_load_explicit(slot, memory_order_relaxed);
        if (tag >> 32 <= seq) {
            uint32_t mask = tag >> 32 == seq ? (uint32_t)tag : 0;
            atomic_store_explicit(slot, ((uint64_t)seq << 32) | mask | (UINT32_C(1) << (attempt - 1)), memory_order_release);
        }
    }
    observe_data(link->etcp, seq, attempt, 0);
    return __real_etcp_tx_queue_data_ack(link, seq, id, serial);
}

int __real_etcp_tx_queue_rs_ack(struct ETCP_LINK *link, uint32_t seq, uint64_t id);
int __wrap_etcp_tx_queue_rs_ack(struct ETCP_LINK *link, uint32_t seq, uint64_t id) {
    observe_data(link->etcp, seq, (uint16_t)id, 1);
    return __real_etcp_tx_queue_rs_ack(link, seq, id);
}

/* В каждом процессе один UDP-путь. Учитываем реальный выход драйвера, включая отдельные ACK. */
static uint64_t line_sent;
void __real_etcp_wire_record(struct ETCP_LINK*, enum etcp_packet_direction, size_t);
void __wrap_etcp_wire_record(struct ETCP_LINK* link, enum etcp_packet_direction dir, size_t bytes) {
    __real_etcp_wire_record(link, dir, bytes);
    if (dir == ETCP_PACKET_TX) line_sent += etcp_ethernet_line_bytes(etcp_link_network_overhead(link) + bytes);
}

/* Для разбивки по назначению используем размер принятой транспортом попытки. */
int __real_etcp_encrypt_send(struct ETCP_DGRAM *dgram);
int __wrap_etcp_encrypt_send(struct ETCP_DGRAM *dgram) {
    int sent = __real_etcp_encrypt_send(dgram);
    if (!trace_tx || sent <= 0) return sent;
    unsigned line = etcp_ethernet_line_bytes(etcp_link_network_overhead(dgram->link) + sent);
    if (dgram->rs_parity_bytes) parity_wire += line;
    else if (dgram->attempt) {
        const struct ETCP_TX_ATTEMPT *attempt = dgram->attempt;
        data_attempts++;
        if ((uint16_t)attempt->attempt_id > max_attempt) {
            max_attempt = (uint16_t)attempt->attempt_id;
            peak_seq = attempt->seq;
        }
        if ((uint16_t)attempt->attempt_id == 1) fresh_data_wire += line;
        else {
            const struct INFLIGHT_PACKET *p = (struct INFLIGHT_PACKET*)queue_find_data_by_index(dgram->link->etcp->input_send_q, &attempt->seq);
            CHECK(p);
            if (p->send_count) retry_data_wire += line;
            else fresh_data_wire += line;
        }
    }
    return sent;
}

static unsigned number(const char *value, unsigned minimum, unsigned maximum) {
    char *end;
    unsigned long n = strtoul(value, &end, 10);
    CHECK(*value && !*end && n >= minimum && n <= maximum);
    return (unsigned)n;
}
static void send_message(struct ETCP_CONN *conn, unsigned seq) {
    struct ll_entry *packet = ll_alloc_lldgram(packet_size); CHECK(packet);
    packet->len = packet_size; memcpy(packet->dgram, reference, packet_size);
    memcpy(packet->dgram + 1, &seq, sizeof(uint32_t));
    CHECK(!etcp_send(conn, packet));
}
static void receive(struct ETCP_CONN *conn, struct ll_entry *entry) {
    (void)conn;
    CHECK(entry->len == packet_size && entry->dgram[0] == 253);
    uint32_t seq;
    memcpy(&seq, entry->dgram + 1, sizeof(seq));
    CHECK(seq == atomic_load_explicit(&shared->received, memory_order_relaxed));
    CHECK(!memcmp(entry->dgram + 5, reference + 5, packet_size - 5));
    if (pauses) {
        uint64_t t = now();
        if (last_app_rx && t - last_app_rx >= 20 * (SECOND_NS / 1000)) pause_row("app", last_app_rx, t, seq, 0, "");
        last_app_rx = t;
    }
    atomic_store_explicit(&shared->received, seq + 1, memory_order_release);
    queue_dgram_free(entry); queue_entry_free(entry);
}
static int drained(struct ETCP_CONN *conn) {
    if (conn->unacked_bytes || conn->input_send_q->count || conn->input_queue->count || conn->send_input_q->count ||
        conn->normalizer->data_ptr || conn->tx_token || conn->ack_resp_timer || conn->ack_till_deadline_us) return 0;
    for (struct ETCP_LINK *link = conn->links; link; link = link->next)
        if (link->ack_q->count || link->ack_reply_pending) return 0;
    return 1;
}
static double cpu_seconds(const struct rusage *u) {
    return u->ru_utime.tv_sec + u->ru_utime.tv_usec / 1e6 + u->ru_stime.tv_sec + u->ru_stime.tv_usec / 1e6;
}

/* На стороне отправителя сохраняем даже пробы, целиком прошедшие между двумя отсчётами sample(). */
static void observe_bbr_event(const struct ETCP_LINK *link, uint64_t event_id, const struct bbr_diag_event *e) {
    CHECK(fprintf(events_csv, "%llu,%u,%llu,%llu,%s,%s,%s,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%s,%u,%u\n",
        (unsigned long long)e->at_tb, link->local_link_id, (unsigned long long)link->diagnostic_id, (unsigned long long)event_id,
        bbr_diag_phase_name(e->from), bbr_diag_phase_name(e->to), bbr_diag_reason_name(e->reason),
        e->hi_before, e->hi_after, e->lo_before, e->lo_after, e->cwnd_before, e->cwnd_after,
        link->inflight_lim_bytes, link->inflight_bytes, e->sample_flight, e->rtt_us,
        link->bbr->min_rtt_us == UINT32_MAX ? 0 : link->bbr->min_rtt_us, e->delivery_Bps, link->bbr_pacing_rate,
        e->forward.marks, e->forward.delay_us, e->forward.jitter_us, e->forward.missing, e->forward.missing_p95,
        e->loss_bytes, e->loss_threshold, bbr_diag_loss_name(e->loss_sources), e->cwnd_limited, e->forward.multiple_data) > 0);
}

static void observe_rto(struct ETCP_CONN *conn, uint32_t seq, uint16_t attempt, int logical_acked) {
    if (rto_csv) {
        CHECK(fprintf(rto_csv, "%llu,%u,%u,%d,%u\n", (unsigned long long)now(), seq, attempt,
                      logical_acked, etcp_tx_rto_us(conn->links)) > 0);
    }
    uint64_t tag = atomic_load_explicit(&shared->arrivals[seq % ARRIVAL_SLOTS], memory_order_acquire);
    if (!attempt || attempt > 32 || tag >> 32 > seq) { rto_rx_unknown++; return; }
    if (tag >> 32 == seq && ((uint32_t)tag & (UINT32_C(1) << (attempt - 1)))) {
        rto_rx_seen++;
        if (!logical_acked) rto_rx_seen_pending++;
    }
}

static void sample(FILE *csv, const struct ETCP_CONN *c, clockid_t rx_clock, uint64_t start,
                   uint64_t elapsed, unsigned sent, unsigned received) {
    const struct ETCP_LINK *l = c->links;
    const struct bbr *b = l ? l->bbr : NULL;
    uint32_t bw_hi = b ? (b->bw_hi[0] > b->bw_hi[1] ? b->bw_hi[0] : b->bw_hi[1]) : 0;
    uint32_t bw = b && b->bw_lo < bw_hi ? b->bw_lo : bw_hi;
    struct etcp_rs_profile profile = etcp_rs_get_profile(l);
    struct etcp_rs_diag diag = etcp_rs_get_diag(l);
    CHECK(fprintf(csv, "%llu,%llu,%llu,%llu,%llu,%llu,%u,%u,%u,%u,%zu,%zu,%u,%u,%u,%d,%d,%u,%u,%u,%llu,%llu,%u,%u,%u,%u",
        (unsigned long long)elapsed, (unsigned long long)sent * packet_size, (unsigned long long)received * packet_size,
        (unsigned long long)line_sent, (unsigned long long)clock_ns(CLOCK_PROCESS_CPUTIME_ID),
        (unsigned long long)clock_ns(rx_clock), l ? l->inflight_bytes : 0, l ? l->inflight_lim_bytes : 0,
        c->max_inflight, c->unacked_bytes, (size_t)c->send_input_q->count, (size_t)c->input_send_q->total_bytes,
        l ? l->bbr_pacing_rate : 0, bw, bw_hi, b ? b->mode : -1, b ? b->cycle_idx : -1,
        b && b->min_rtt_us != UINT32_MAX ? b->min_rtt_us : 0, l ? l->data_rtt_us : 0, c->retransmissions_count,
        (unsigned long long)c->diagnostic_rtos, (unsigned long long)c->diagnostic_fast_losses,
        c->reset_count, c->reinit_count, c->links_up, sent - received) > 0);
    CHECK(fprintf(csv, ",%llu,%llu,%u,%u,%u,%u,%u,%u,%u,%u,%llu,%llu,%llu",
        (unsigned long long)start, (unsigned long long)c->diagnostic_retries, profile.k, profile.r,
        profile.base_r, profile.impossible, profile.covered, profile.eligible, l ? l->rs_slot_us : 0, l ? etcp_rs_budget_us(l) : 0,
        (unsigned long long)diag.tx_data, (unsigned long long)diag.tx_parity, (unsigned long long)diag.tx_partial) > 0);
    CHECK(fprintf(csv, ",%u,%u,%u,%u,%u,%u,%u", b ? b->inflight_hi : 0, b ? b->inflight_lo : 0, b ? b->cwnd_snapshot.target : 0,
        b ? b->cwnd_snapshot.model_cap : 0, b ? b->cwnd_snapshot.output : 0, l ? l->bbr_nominal_cwnd : 0,
        l ? l->bbr_model_pacing : 0) > 0);
    CHECK(fprintf(csv, ",%u,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu", c->next_tx_id - c->rx_ack_till - 1,
        (unsigned long long)c->diagnostic_peer_window_blocks, (unsigned long long)c->diagnostic_rto_acked,
        (unsigned long long)c->diagnostic_rto_acked_bytes, (unsigned long long)rto_rx_seen,
        (unsigned long long)rto_rx_seen_pending, (unsigned long long)rto_rx_unknown,
        (unsigned long long)fresh_data_wire, (unsigned long long)retry_data_wire, (unsigned long long)parity_wire,
        (unsigned long long)c->diagnostic_attempt_acks, (unsigned long long)c->diagnostic_ack_repeat_acks,
        (unsigned long long)c->diagnostic_ack_repeat_acked_bytes) > 0);
    CHECK(fprintf(csv, ",%llu,%llu,%llu,%llu,%llu,%llu,%llu",
        (unsigned long long)diag.tx_complete, (unsigned long long)diag.tx_wire_failed, (unsigned long long)diag.reports,
        (unsigned long long)diag.unrepairable, (unsigned long long)diag.unknown, (unsigned long long)diag.above20,
        (unsigned long long)diag.feedback_bytes) > 0);
    for (unsigned i = 0; i < ETCP_RS_ADAPT_LEVELS; i++) CHECK(fprintf(csv, ",%llu,%llu,%llu",
        (unsigned long long)diag.profile_reports[i], (unsigned long long)diag.profile_failed[i],
        (unsigned long long)diag.probe_needed[i]) > 0);
    CHECK(fprintf(csv, ",%llu,%u,%u\n", (unsigned long long)data_attempts, max_attempt, peak_seq) > 0);
    CHECK(!fflush(csv));
}

static void sample_rx(FILE *csv, const struct ETCP_CONN *conn, uint64_t t) {
    struct etcp_rs_diag diag = etcp_rs_get_diag(conn->links);
    CHECK(fprintf(csv, "%llu,%zu,%u,%llu,%llu,%llu,%llu,%u,%llu,%llu,%llu,%llu\n", (unsigned long long)t, (size_t)conn->recv_q->count,
        conn->last_delivered_id + 1, (unsigned long long)diag.rx_restored, (unsigned long long)diag.rx_expired,
        (unsigned long long)diag.rx_evicted, (unsigned long long)diag.rx_decode_failed, conn->diagnostic_rx_span_peak,
        (unsigned long long)conn->diagnostic_rx_window_drops, (unsigned long long)conn->diagnostic_ack_repeat_sections,
        (unsigned long long)conn->diagnostic_ack_repeat_wire_bytes, (unsigned long long)line_sent) > 0);
    CHECK(!fflush(csv) && !fflush(pauses));
}

static void run_receiver(struct UASYNC *ua, struct ETCP_CONN *conn, unsigned duration, const char *csv_path) {
    FILE *csv = NULL;
    if (csv_path) {
        csv = open_csv(csv_path, ".rx");
        pauses = open_csv(csv_path, ".pauses");
        if (trace_forward) {
            forward_csv = open_csv(csv_path, ".forward");
            CHECK(fputs("boottime_us,data_delay_us\n", forward_csv) >= 0);
        }
        CHECK(fputs("kind,start_ns,end_ns,sequence,attempt,cause\n", pauses) >= 0);
        CHECK(fputs("monotonic_ns,recv_q,next_fragment,rs_restored,rs_expired,rs_evicted,rs_decode_failed,rx_span_peak,rx_window_drops,"
            "ack_repeat_sections,ack_repeat_wire_bytes,ack_wire_tx_bytes\n",
            csv) >= 0);
    }
    uint64_t next_sample = now(), deadline = next_sample + (duration + 45) * SECOND_NS;
    atomic_store(&shared->ready, 1);
    while (!atomic_load(&shared->stop)) {
        uasync_poll(ua, 10);
        uint64_t t = now();
        CHECK(t < deadline);
        if (csv) {
            observe_hole(conn);
            if (t >= next_sample) { sample_rx(csv, conn, t); next_sample = t + SAMPLE_NS; }
        }
    }
    if (csv) {
        sample_rx(csv, conn, now());
        CHECK(!fclose(csv) && !fclose(pauses));
        pauses = NULL;
        if (forward_csv) { CHECK(!fclose(forward_csv)); forward_csv = NULL; }
    }
}

int main(int argc, char **argv) {
    if (argc > 7) {
        fprintf(stderr, "Usage: %s [TX=4] [bytes=1200] [window=1024] [seconds=5] [RX=TX] [CSV]\n", argv[0]); return 1;
    }
    unsigned tx = argc > 1 ? number(argv[1], 0, 64) : 4;
    packet_size = argc > 2 ? number(argv[2], 5, sizeof(reference)) : 1200;
    unsigned window = argc > 3 ? number(argv[3], 1, 65536) : 1024;
    unsigned duration = argc > 4 ? number(argv[4], 1, 3600) : 5;
    unsigned rx = argc > 5 ? number(argv[5], 0, 64) : tx;
    const char *csv_path = argc > 6 ? argv[6] : NULL;
    const char *step = getenv("UTUN_BENCH_BBR_STEP_PCT"), *budget = getenv("UTUN_BENCH_BBR_BUDGET_PCT");
    const char *shape = getenv("UTUN_BENCH_BBR_SHAPE");
    if (step) bbr_step_pct = (uint8_t)number(step, 1, 20);
    if (budget) bbr_budget_pct = (uint8_t)number(budget, 20, 50);
    if (shape) bbr_probe_shape = (uint8_t)(BBR_UDP_PROBE_STEP + number(shape, 0, BBR_UDP_PROBE_TAPERED - BBR_UDP_PROBE_STEP));
    trace_forward = getenv("UTUN_BENCH_BBR_FORWARD") != NULL;
    const char *cap = getenv("UTUN_BENCH_CWND");
    char cwnd_config[32] = "";
    if (cap) snprintf(cwnd_config, sizeof(cwnd_config), "bbr_max_cwnd=%u\n", number(cap, INFLIGHT_LIM_MIN, INT_MAX));
    for (unsigned i = 0; i < packet_size; i++) reference[i] = (uint8_t)i;
    reference[0] = 253;
    shared = mmap(NULL, sizeof(*shared), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    CHECK(shared != MAP_FAILED);
    atomic_init(&shared->received, 0); atomic_init(&shared->stop, 0); atomic_init(&shared->ready, 0);
    CHECK(atomic_is_lock_free(&shared->received));
    if (csv_path) {
        for (unsigned i = 0; i < ARRIVAL_SLOTS; i++) atomic_init(&shared->arrivals[i], 0);
        CHECK(atomic_is_lock_free(&shared->arrivals[0]));
    }
    int control[2];
    CHECK(!socketpair(AF_UNIX, SOCK_STREAM, 0, control));
    pid_t child = fork(); CHECK(child >= 0);
    unsigned side = child == 0;
    close(control[1 - side]);
    int fd = control[side];
    debug_config_init(); debug_set_level(DEBUG_LEVEL_WARN);
    debug_set_category_level(DEBUG_CATEGORY_CRYPTO, DEBUG_LEVEL_INFO);
    debug_set_category_level(DEBUG_CATEGORY_SOCKET, DEBUG_LEVEL_INFO);
    if (getenv("UTUN_BENCH_ETCP_TRACE")) debug_set_category_level(DEBUG_CATEGORY_ETCP, DEBUG_LEVEL_TRACE);
    else if (getenv("UTUN_BENCH_ETCP_DEBUG")) debug_set_category_level(DEBUG_CATEGORY_ETCP, DEBUG_LEVEL_DEBUG);
    else if (getenv("UTUN_BENCH_ETCP_INFO")) debug_set_category_level(DEBUG_CATEGORY_ETCP, DEBUG_LEVEL_INFO);
    const char *gate = getenv("UTUN_BENCH_GATE");
    unsigned address = csv_path ? side : 0;
    if (csv_path && getenv("UTUN_BENCH_REVERSE")) address = 1 - address;
    // В общем TBF очередь может задержать keepalive на секунды. Не разрываем путь во время замера RTO.
    char config[1024];
    snprintf(config, sizeof(config), "[global]\nmy_public_key=%s\nmy_private_key=%s\n"
        "crypto_tx_threads=%u\ncrypto_rx_threads=%u\nmtu=1400\nauto_sockets=no\n"
        "keepalive_interval=%u\nkeepalive_timeout=%u\nkeepalive_adaptive=0\n"
        "%s[server:bench]\naddr=127.0.0.%u:0\ntype=public\n[allowed_keys]\nallow_all=1\n",
        pub[side], priv[side], tx, rx, gate ? 5000u : 100u, gate ? 60000u : 1000u, cwnd_config, 1 + address);
    struct UASYNC *ua = uasync_create(); CHECK(ua);
    struct UTUN_INSTANCE *inst = utun_instance_create_from_str(ua, config);
    CHECK(inst && !utun_core_start(inst));
    struct ETCP_SOCKET *sock = test_etcp_bound_socket(inst, "bench");
    CHECK(!etcp_bind(inst, 253, receive));
    struct endpoint local = {sock->interface_addr, inst->node_id}, peer;
    CHECK(write(fd, &local, sizeof(local)) == sizeof(local));
    CHECK(recv(fd, &peer, sizeof(peer), MSG_WAITALL) == sizeof(peer)); close(fd);
    struct ETCP_CONN *conn = NULL;
    if (!side) {
        uint8_t peer_key[SC_PUBKEY_SIZE];
        CHECK(!sc_hex_to_binary(pub[1], peer_key, sizeof(peer_key)));
        conn = etcp_connection_create(inst, "throughput");
        CHECK(conn && !etcp_connection_set_peer(conn, peer_key));
        CHECK(etcp_link_new(conn, sock, &peer.addr, 0));
    }
    uint64_t deadline = now() + 10000000000ULL;
    for (;;) {
        uasync_poll(ua, 10);
        if (side) conn = instance_find_conn(inst, peer.id);
        if (conn && conn->initialized && !conn->session_required && !conn->reinit_pending && conn->links_up) break;
        CHECK(now() < deadline);
    }
    CHECK(!etcp_conn_ref_take(conn));
    uint32_t resets = conn->reset_count;
    struct rusage before;
    CHECK(!getrusage(RUSAGE_SELF, &before));
    unsigned sent = 0;
    if (side) {
        run_receiver(ua, conn, duration, csv_path);
    } else {
        while (!atomic_load(&shared->ready)) { uasync_poll(ua, 10); CHECK(now() < deadline); }
        if (gate) {
            CHECK(csv_path && *gate);
            send_message(conn, sent++);
            while (atomic_load(&shared->received) != sent || !drained(conn)) { uasync_poll(ua, 1); CHECK(now() < deadline); }
            puts("BENCH ready"); fflush(stdout);
            while (access(gate, F_OK)) { uasync_poll(ua, 1); CHECK(now() < deadline); }
            rto_csv = open_csv(csv_path, ".rto");
            CHECK(fputs("monotonic_ns,seq,attempt,logical_acked,base_rto_us\n", rto_csv) >= 0);
        }
        FILE *csv = NULL;
        clockid_t rx_clock = CLOCK_PROCESS_CPUTIME_ID;
        if (csv_path) {
            csv = open_csv(csv_path, "");
            if (trace_forward) {
                pace_csv = open_csv(csv_path, ".pace");
                CHECK(fputs("boottime_us,pacing_Bps,safe_Bps,target_Bps,phase\n", pace_csv) >= 0);
            }
            CHECK(!clock_getcpuclockid(child, &rx_clock));
            CHECK(fputs("time_ns,app_sent_bytes,app_rx_bytes,wire_tx_bytes,tx_cpu_ns,rx_cpu_ns,inflight_bytes,cwnd_bytes,"
                "max_cwnd_bytes,unacked_bytes,app_sendq_messages,data_sendq_bytes,pacing_Bps,bbr_bw_q16,bbr_bw_hi_q16,"
                "bbr_mode,bbr_cycle,min_rtt_us,data_rtt_us,retransmissions,rto,gap_losses,resets,reinit,links_up,"
                "app_outstanding_messages,clock_origin_ns,retries_sent,rs_k,rs_r,rs_base_r,rs_impossible,"
                "rs_covered,rs_eligible,rs_slot_us,rs_budget_us,rs_tx_data,rs_tx_parity,rs_tx_partial,"
                "bbr_inflight_hi,bbr_inflight_lo,bbr_cwnd_target,bbr_cwnd_model_cap,bbr_cwnd_pre_config,nominal_cwnd_bytes,bbr_model_pacing_Bps,"
                "tx_peer_span,peer_window_blocks,rto_logical_acked,rto_logical_acked_bytes,rto_rx_seen,rto_rx_seen_pending,rto_rx_unknown,"
                "fresh_data_wire_bytes,retry_data_wire_bytes,parity_wire_bytes,fresh_attempt_acks,ack_repeat_acks,ack_repeat_acked_bytes,"
                "rs_complete,rs_wire_failed,rs_reports,rs_failed,rs_unknown,rs_above20,rs_feedback_bytes", csv) >= 0);
            for (unsigned r = ETCP_RS_ADAPT_MIN_R; r <= ETCP_RS_ADAPT_MAX_R; r++)
                CHECK(fprintf(csv, ",rs_reports_r%u,rs_failed_r%u,rs_needed_r%u", r, r, r) > 0);
            CHECK(fputs(",data_attempts,max_attempt,peak_seq\n", csv) >= 0);
            events_csv = open_csv(csv_path, ".events.csv");
            CHECK(fputs("at_tb,path,link_gen,event,from,to,reason,hi_before,hi_after,lo_before,lo_after,cwnd_before,cwnd_after,"
                "applied_cwnd_B,flight_B,sample_flight_B,rtt_us,min_rtt_us,delivery_Bps,pacing_Bps,forward_flags,extra_us,"
                "forward_jitter_us,missing,missing_p95,loss_bytes,loss_threshold,source,window_limited,multiple_data\n", events_csv) >= 0);
            conn->diagnostic_on_bbr_event = observe_bbr_event;
            conn->diagnostic_on_rto = observe_rto;
            trace_tx = 1;
            printf("BENCH csv=%s load_seconds=%u max_cwnd_bytes=%u\n", csv_path, duration, conn->max_inflight);
            fflush(stdout);
        }
        unsigned first = sent;
        uint64_t start = now(), sample_start = 0;
        uint64_t run = (duration + !csv) * SECOND_NS, next_sample = SAMPLE_NS, t;
        if (csv) {
            sample(csv, conn, rx_clock, start, 0, sent, sent);
            sample_start = start;
        }
        while ((t = now()) - start < run) {
            if (csv && t - start >= next_sample) {
                sample(csv, conn, rx_clock, start, t - start, sent, atomic_load(&shared->received));
                next_sample = (1 + (t - start) / SAMPLE_NS) * SAMPLE_NS;
            }
            if (!sample_start && t - start >= SECOND_NS) {
                sample_start = t; first = atomic_load(&shared->received);
            }
            for (unsigned batch = 0; batch < 64 && sent - atomic_load_explicit(&shared->received, memory_order_acquire) < window &&
                 !conn->send_input_q->count; batch++) {
                send_message(conn, sent++);
            }
            uasync_poll(ua, 10);
        }
        uint64_t sample_end = t;
        unsigned last = atomic_load(&shared->received);
        if (csv) {
            sample(csv, conn, rx_clock, start, sample_end - start, sent, last);
            if (rto_csv) { CHECK(!fclose(rto_csv)); rto_csv = NULL; }
            CHECK(!fclose(csv));
            if (pace_csv) { CHECK(!fclose(pace_csv)); pace_csv = NULL; }
            printf("BENCH drain sent=%u received=%u unacked=%u rto=%llu\n", sent, last, conn->unacked_bytes,
                (unsigned long long)conn->diagnostic_rtos);
            fflush(stdout);
        }
        deadline = now() + 30000000000ULL;
        while (atomic_load(&shared->received) != sent || !drained(conn)) { uasync_poll(ua, 10); CHECK(now() < deadline); }
        /* Финальные ACK и таймеры могут завершить пробу уже после последнего среза. */
        if (events_csv) {
            conn->diagnostic_on_bbr_event = NULL;
            CHECK(!fclose(events_csv));
            events_csv = NULL;
        }
        // В перегруженной группе за окно замера допустим нулевой goodput. Полную доставку проверяем выше.
        CHECK(sample_start && (gate || last > first));
        double seconds = (sample_end - sample_start) / 1e9, bytes = (double)(last - first) * packet_size;
        printf("RESULT tx=%u rx=%u size=%u window=%u seconds=%.6f measured_messages=%u Mbps=%.3f MBps=%.3f "
            "total_sent=%u total_received=%u retrans=%u resets=%u rto=%llu gap_losses=%llu\n", tx, rx, packet_size, window, seconds, last - first,
            bytes * 8 / seconds / 1e6, bytes / seconds / 1e6, sent, atomic_load(&shared->received),
            conn->retransmissions_count, conn->reset_count - resets, (unsigned long long)conn->diagnostic_rtos,
            (unsigned long long)conn->diagnostic_fast_losses);
        fflush(stdout); atomic_store(&shared->stop, 1);
    }
    struct rusage usage;
    CHECK(!getrusage(RUSAGE_SELF, &usage));
    double cpu = cpu_seconds(&usage) - cpu_seconds(&before);
    printf("CPU side=%u seconds=%.6f voluntary=%ld involuntary=%ld (warmup+measurement+drain, all threads)\n",
        side, cpu, usage.ru_nvcsw - before.ru_nvcsw, usage.ru_nivcsw - before.ru_nivcsw);
    shared->cpu[side] = cpu;
    CHECK(conn->reset_count == resets);
    etcp_conn_ref_free(conn); utun_instance_destroy(inst); uasync_poll(ua, 0); uasync_destroy(ua, 0);
    CHECK(!u_get_allocated_count());
    if (!side) {
        int status;
        CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
        double total_cpu = shared->cpu[0] + shared->cpu[1];
        printf("CPU_TOTAL seconds=%.6f us_per_message=%.3f bytes=%llu\n", total_cpu, total_cpu * 1e6 / sent,
            (unsigned long long)sent * packet_size);
        puts("PASS: all payloads verified in order; ACK drained; no resets or outstanding allocations");
    }
    CHECK(!munmap(shared, sizeof(*shared)));
    return 0;
}
