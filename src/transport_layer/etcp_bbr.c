#include "etcp_bbr.h"
#include "../lib/u_async.h"
#include "../lib/debug_config.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint64_t bbr_now(const struct bbr* bbr) { return bbr->now_tb ? bbr->now_tb : get_time_tb(); }

static void bbr_start_bw_probe_down(struct bbr* bbr);
static void bbr_start_bw_probe_cruise(struct bbr* bbr);
static void bbr_exit_probe_rtt(struct bbr* bbr);

enum bbr_diag_phase bbr_diagnostic_phase(const struct bbr* bbr) {
    if (!bbr) return BBR_DIAG_NONE;
    switch (bbr->mode) {
    case BBR_STARTUP: return BBR_DIAG_STARTUP;
    case BBR_DRAIN: return BBR_DIAG_DRAIN;
    case BBR_PROBE_RTT: return BBR_DIAG_RTT;
    case BBR_PROBE_BW:
        if (bbr->cycle_idx == BBR_BW_PROBE_CRUISE && bbr->udp.deadline_tb) return BBR_DIAG_CRUISE_PROBE;
        return bbr->cycle_idx <= BBR_BW_PROBE_REFILL ? BBR_DIAG_UP + bbr->cycle_idx : BBR_DIAG_NONE;
    default: return BBR_DIAG_NONE;
    }
}

const char* bbr_diag_phase_name(unsigned phase) {
    static const char* const names[] = {"none", "STARTUP", "DRAIN", "PROBE_RTT", "UP", "DOWN", "CRUISE", "REFILL", "CRUISE_PROBE"};
    return phase < sizeof(names) / sizeof(*names) ? names[phase] : "unknown";
}

const char* bbr_diag_reason_name(unsigned reason) {
    static const char* const names[] = {"phase", "probe-loss", "flat-bw", "previous-hi", "rtt-probe", "loss-bounds",
        "startup-loss", "startup-delay", "reset", "forward-queue", "forward-loss", "feedback-timeout",
        "probe-accepted", "no-data", "drained", "probe-queue-guard",
        "no-tx-gain", "noisy", "window-limit", "window-probe", "window-accepted"};
    return reason < sizeof(names) / sizeof(*names) ? names[reason] : "unknown";
}

const char* bbr_diag_loss_name(unsigned sources) {
    static const char* const names[] = {"none", "RTO", "GAP", "RTO+GAP", "RS", "RTO+RS", "GAP+RS", "RTO+GAP+RS"};
    return sources < sizeof(names) / sizeof(*names) ? names[sources] : "unknown";
}

struct bbr_diag_text bbr_diag_marks(unsigned marks) {
    struct bbr_diag_text result = {0};
    static const char* const names[] = {"VALID", "QUEUE", "LOSS", "DRAINED", "NOISY"};
    if (!marks || (marks & ~BBR_FWD_MASK)) strcpy(result.text, marks ? "unknown" : "none");
    else for (unsigned i = 0; i < sizeof(names) / sizeof(*names); i++) {
        if (!(marks & (1u << i))) continue;
        if (*result.text) strcat(result.text, "+");
        strcat(result.text, names[i]); // Все пять имён с разделителями занимают 30 символов плюс NUL.
    }
    return result;
}

struct bbr_diag_text bbr_diag_wait_value(const struct bbr* bbr, uint64_t value) {
    const char* reason = bbr->diag_wait;
    if (!reason) return (struct bbr_diag_text){"n/a"};
    if (!strcmp(reason, "feedback-flags") || !strcmp(reason, "need-drained-report")) return bbr_diag_marks((unsigned)value);
    struct bbr_diag_text result;
    snprintf(result.text, sizeof(result.text), "%llu", (unsigned long long)value);
    return result;
}

static const char* probe_shape_name(unsigned shape) {
    static const char* const names[] = {"default", "step", "linear-half", "linear", "ease-out", "guarded", "tapered"};
    return shape < sizeof(names) / sizeof(*names) ? names[shape] : "unknown";
}

static void bbr_diag_store(struct bbr* bbr, const struct bbr_diag_event* event) {
    bbr->diag_history[bbr->diag_seq % BBR_DIAG_HISTORY] = *event;
    bbr->diag_seq++;
    DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[L%u] BBR decision=%llu phase=%s->%s reason=%s", bbr->link_id,
        (unsigned long long)bbr->diag_seq, bbr_diag_phase_name(event->from), bbr_diag_phase_name(event->to),
        bbr_diag_reason_name(event->reason));
}

static const int bbr_pacing_gain[] = {
    BBR_UNIT * 5 / 4,   /* PROBE_UP:    1.25 */
    BBR_UNIT * 3 / 4,   /* PROBE_DOWN:  0.75 */
    BBR_UNIT,            /* CRUISE:     1.00 */
    BBR_UNIT,            /* REFILL:     1.00 */
};

static uint32_t bbr_max_bw(const struct bbr* bbr)
{
    return (uint32_t)(bbr->bw_hi[0] > bbr->bw_hi[1] ? bbr->bw_hi[0] : bbr->bw_hi[1]);
}

static uint32_t bbr_bw(const struct bbr* bbr)
{
    uint32_t max_bw = bbr_max_bw(bbr);
    return (uint32_t)(max_bw < bbr->bw_lo ? max_bw : bbr->bw_lo);
}

static int bbr_full_bw_reached(const struct bbr* bbr)
{
    return bbr->full_bw_reached;
}

static uint32_t bbr_extra_acked(const struct bbr* bbr)
{
    return (uint32_t)(bbr->extra_acked[0] > bbr->extra_acked[1] ?
                      bbr->extra_acked[0] : bbr->extra_acked[1]);
}

/* bw уже выражен в байтах/мкс Q16; MSS здесь повторно не применяется. */
static uint32_t bbr_rate_bytes_per_sec(uint64_t rate, int gain, int margin)
{
    if (rate > UINT32_MAX) rate = UINT32_MAX;
    rate *= (uint64_t)gain;
    rate >>= BBR_SCALE;
    rate *= (uint64_t)(1000000 / 100) * (uint64_t)(100 - margin);
    rate >>= BW_SCALE;
    if (rate < 1) rate = 1;
    return rate > UINT32_MAX ? UINT32_MAX : (uint32_t)rate;
}

static uint32_t bbr_bw_to_pacing_rate(uint32_t bw, int gain)
{
    return bbr_rate_bytes_per_sec(bw, gain, 1);
}

// В окне резервируем DATA. Для оценки числа полных фрагментов учитываем среднюю стоимость их заголовков.
// Фактический темп и скорость доставки всегда считаются по точным размерам каждой датаграммы.
static uint32_t bbr_data_bytes(const struct bbr* bbr, uint64_t line, uint32_t mss) {
    if (bbr->line_overhead && mss) {
        uint64_t cost = (uint64_t)mss + bbr->line_overhead;
        if (line > UINT64_MAX / mss) return UINT32_MAX;
        line = line * mss / cost;
    }
    return line > UINT32_MAX ? UINT32_MAX : (uint32_t)line;
}

struct bbr_udp_tx_limits bbr_udp_tx_limits(const struct bbr* bbr, uint32_t cwnd, uint32_t pacing,
                                          uint32_t mss, uint32_t window_limit) {
    uint32_t nominal = cwnd < BBR_UDP_CWND_MIN_BYTES ? BBR_UDP_CWND_MIN_BYTES : cwnd;
    if (nominal > window_limit) nominal = window_limit;
    struct bbr_udp_tx_limits out = {nominal, pacing < BBR_UDP_MIN_BYTES_PER_SEC ? BBR_UDP_MIN_BYTES_PER_SEC : pacing, nominal};
    if (bbr->udp.paced_recovery && pacing && (bbr->mode == BBR_PROBE_BW || bbr->mode == BBR_PROBE_RTT)) {
        uint64_t bdp = bbr_data_bytes(bbr, (uint64_t)pacing * bbr->min_rtt_us / 1000000, mss);
        uint64_t credit = bdp + mss;
        if (bbr->mode == BBR_PROBE_RTT || bbr->udp.draining || bbr->cycle_idx == BBR_BW_PROBE_DOWN) {
            credit = bbr->mode == BBR_PROBE_RTT ? bdp / 2 : bdp;
            if (credit < mss) credit = mss;
        } else if (credit < 2ULL * mss) credit = 2ULL * mss;
        out.flight_limit_bytes = cwnd < out.flight_limit_bytes ? cwnd : out.flight_limit_bytes;
        if (credit < out.flight_limit_bytes) out.flight_limit_bytes = (uint32_t)credit;
        out.pacing = pacing;
        return out;
    }
    int honor_model_window = bbr->bootstrap_active || bbr->mode == BBR_STARTUP || bbr->mode == BBR_DRAIN || bbr->mode == BBR_PROBE_RTT ||
        (bbr->mode == BBR_PROBE_BW && bbr->cycle_idx == BBR_BW_PROBE_DOWN);
    if ((honor_model_window || pacing < BBR_UDP_MIN_BYTES_PER_SEC) && cwnd < out.flight_limit_bytes) out.flight_limit_bytes = cwnd;
    if (pacing && pacing < BBR_UDP_MIN_BYTES_PER_SEC && bbr->min_rtt_us && bbr->min_rtt_us != UINT32_MAX) {
        /* Если прежняя очередь раздула RTT за диапазон измерения пути, PROBE_RTT нужен чистый одиночный DATA. */
        uint32_t bdp = bbr->mode == BBR_PROBE_RTT && bbr->min_rtt_us > BBR_FORWARD_REF_MAX_US ? mss :
            bbr_data_bytes(bbr, (uint64_t)pacing * bbr->min_rtt_us / 1000000, mss);
        if (bdp < mss) bdp = mss; // Оставить один DATA-фрагмент для ACK и дальнейшего измерения.
        if (bdp < out.flight_limit_bytes) out.flight_limit_bytes = bdp;
    }
    return out;
}

static uint32_t bbr_bdp(const struct bbr* bbr, uint32_t bw, int gain, uint32_t mss)
{
    uint64_t w;
    if (bbr->min_rtt_us == ~0U)
        return (uint32_t)bbr->init_cwnd * mss;
    w = ((uint64_t)bw * bbr->min_rtt_us + BW_UNIT - 1) / BW_UNIT;
    w = (w * (uint64_t)gain + BBR_UNIT - 1) / BBR_UNIT;
    return bbr_data_bytes(bbr, w, mss);
}

static uint32_t bbr_quantization_budget(struct bbr* bbr, uint32_t cwnd, uint32_t mss)
{
    cwnd = (uint32_t)(cwnd > BBR_CWND_MIN_TARGET * mss ? cwnd : BBR_CWND_MIN_TARGET * mss);
    if (bbr->mode == BBR_PROBE_BW && bbr->cycle_idx == BBR_BW_PROBE_UP) {
        uint64_t budget = (uint64_t)cwnd + 2ULL * mss;
        cwnd = budget > UINT32_MAX ? UINT32_MAX : (uint32_t)budget;
    }
    return cwnd;
}

static uint32_t bbr_inflight(const struct bbr* bbr, uint32_t bw, int gain, uint32_t mss)
{
    uint32_t inflight = bbr_bdp(bbr, bw, gain, mss);
    return bbr_quantization_budget((struct bbr*)bbr, inflight, mss);
}

static uint32_t bbr_ack_aggregation_cwnd(const struct bbr* bbr, uint32_t mss)
{
    uint32_t max_aggr_cwnd, aggr_cwnd = 0;
    max_aggr_cwnd = bbr_data_bytes(bbr, (uint64_t)bbr_bw(bbr) * 100000U / BW_UNIT, mss);
    aggr_cwnd = (uint32_t)((uint32_t)BBR_EXTRA_ACKED_GAIN * bbr_extra_acked(bbr) >> BBR_SCALE);
    aggr_cwnd = (uint32_t)(aggr_cwnd < max_aggr_cwnd ? aggr_cwnd : max_aggr_cwnd);
    return aggr_cwnd;
}

static uint32_t bbr_target_inflight(const struct bbr* bbr, uint32_t cwnd, uint32_t mss)
{
    uint32_t bdp = bbr_inflight(bbr, bbr_bw(bbr), BBR_UNIT, mss);
    return (uint32_t)(bdp < cwnd ? bdp : cwnd);
}

static int bbr_is_probing_bandwidth(const struct bbr* bbr)
{
    return (bbr->mode == BBR_STARTUP) ||
           (bbr->mode == BBR_PROBE_BW &&
            (bbr->cycle_idx == BBR_BW_PROBE_REFILL ||
             bbr->cycle_idx == BBR_BW_PROBE_UP));
}

static int bbr_has_elapsed_in_phase(const struct bbr* bbr, uint32_t interval_us)
{
    uint64_t now_tb = bbr_now(bbr);
    uint64_t expire_tb = bbr->cycle_mstamp_tb + (uint64_t)(interval_us / 100U);
    return (int32_t)((uint32_t)expire_tb - (uint32_t)now_tb) <= 0;
}

static uint32_t bbr_update_round_start(struct bbr* bbr, const struct bbr_rate_sample* rs)
{
    uint32_t round_delivered = 0;
    bbr->round_start = 0;
    if (rs->interval_us > 0 && !((int32_t)(rs->prior_delivered - bbr->next_rtt_delivered) < 0)) {
        round_delivered = bbr->delivered - bbr->next_rtt_delivered;
        bbr->next_rtt_delivered = bbr->delivered;
        bbr->round_start = 1;
    }
    return round_delivered;
}

static uint32_t bbr_calculate_bw_sample(const struct bbr_rate_sample* rs)
{
    if (rs->interval_us > 0) {
        uint64_t rate = ((uint64_t)rs->delivered * BW_UNIT + rs->interval_us - 1) / rs->interval_us;
        return rate > UINT32_MAX ? UINT32_MAX : (uint32_t)rate;
    }
    return 0;
}

static void bbr_update_latest_delivery_signals(struct bbr* bbr,
    const struct bbr_rate_sample* rs, uint32_t sample_bw, uint32_t delivered_data)
{
    bbr->loss_round_start = 0;
    if (rs->interval_us <= 0 || !rs->acked_bytes)
        return;
    bbr->bw_latest = (uint32_t)(bbr->bw_latest > sample_bw ? bbr->bw_latest : sample_bw);
    if (bbr->inflight_latest < delivered_data) bbr->inflight_latest = delivered_data;
    if (!((int32_t)(rs->prior_delivered - bbr->loss_round_delivered) < 0)) {
        bbr->loss_round_delivered = bbr->delivered;
        bbr->loss_round_start = 1;
    }
}

static void bbr_advance_latest_delivery_signals(struct bbr* bbr,
    uint32_t delivered_data, uint32_t sample_bw)
{
    if (bbr->loss_round_start) {
        bbr->bw_latest = sample_bw;
        bbr->inflight_latest = delivered_data;
    }
}

static void bbr_take_max_bw_sample(struct bbr* bbr, uint32_t bw)
{
    bbr->bw_hi[1] = (uint32_t)(bw > bbr->bw_hi[1] ? bw : bbr->bw_hi[1]);
}

static void bbr_init_lower_bounds(struct bbr* bbr, int init_bw, uint32_t cwnd)
{
    if (init_bw && bbr->bw_lo == ~0U)
        bbr->bw_lo = bbr_max_bw(bbr);
    if (bbr->inflight_lo == ~0U)
        bbr->inflight_lo = cwnd;
    if (bbr->inflight_hi == ~0U)
        bbr->inflight_hi = (uint32_t)(cwnd > 4U * (uint32_t)bbr->init_cwnd ? cwnd : 4U * (uint32_t)bbr->init_cwnd);
}

static void bbr_loss_lower_bounds(struct bbr* bbr)
{
    uint32_t loss_cut = BBR_UNIT - BBR_BETA;
    bbr->bw_lo = (uint32_t)(bbr->bw_latest >
                   (uint32_t)((uint64_t)bbr->bw_lo * loss_cut >> BBR_SCALE) ?
                   bbr->bw_latest :
                   (uint32_t)((uint64_t)bbr->bw_lo * loss_cut >> BBR_SCALE));
    bbr->inflight_lo = (uint32_t)(bbr->inflight_latest >
                         (uint32_t)((uint64_t)bbr->inflight_lo * loss_cut >> BBR_SCALE) ?
                         bbr->inflight_latest :
                         (uint32_t)((uint64_t)bbr->inflight_lo * loss_cut >> BBR_SCALE));
}

static void bbr_adapt_lower_bounds(struct bbr* bbr, uint32_t cwnd)
{
    if (bbr_is_probing_bandwidth(bbr))
        return;
    if (bbr->loss_in_round) {
        uint32_t hi = bbr->inflight_hi, lo = bbr->inflight_lo, bw = bbr->bw_lo;
        bbr_init_lower_bounds(bbr, 1, cwnd);
        bbr_loss_lower_bounds(bbr);
        if (hi != bbr->inflight_hi || lo != bbr->inflight_lo || bw != bbr->bw_lo) {
            bbr->diag_reason = BBR_DIAG_LOSS_BOUNDS;
            bbr->diag_signal_sources = bbr->diag_round_sources;
        }
    }
    bbr->bw_lo = (uint32_t)(bbr->bw_lo > 1U ? bbr->bw_lo : 1U);
}

static void bbr_reset_lower_bounds(struct bbr* bbr)
{
    bbr->bw_lo = ~0U;
    bbr->inflight_lo = ~0U;
}

static void bbr_reset_congestion_signals(struct bbr* bbr)
{
    bbr->loss_in_round = 0;
    bbr->diag_round_sources = 0;
    bbr->loss_in_cycle = 0;
    bbr->bw_latest = 0;
    bbr->inflight_latest = 0;
}

static uint32_t bbr_loss_threshold(uint32_t flight) {
    return (uint32_t)((uint64_t)flight * BBR_LOSS_THRESH >> BBR_SCALE);
}

static int bbr_is_inflight_too_high(const struct bbr* bbr, const struct bbr_rate_sample* rs)
{
    (void)bbr;
    return rs->lost > 0 && rs->tx_in_flight && (uint32_t)rs->lost > bbr_loss_threshold(rs->tx_in_flight);
}

static void bbr_handle_queue_too_high_in_startup(struct bbr* bbr, uint32_t mss)
{
    uint32_t bdp;
    (void)mss;
    bbr->full_bw_reached = 1;
    bdp = bbr_inflight(bbr, bbr_max_bw(bbr), BBR_UNIT, mss);
    bbr->inflight_hi = (uint32_t)(bdp > bbr->inflight_latest ? bdp : bbr->inflight_latest);
}

static void bbr_check_loss_too_high_in_startup(struct bbr* bbr, const struct bbr_rate_sample* rs,
                                                uint32_t mss)
{
    if (bbr->full_bw_reached)
        return;
    if (rs->lost > 0 && bbr->loss_events_in_round < 0xf)
        bbr->loss_events_in_round++;
    if (bbr->loss_round_start &&
        bbr->loss_events_in_round >= BBR_FULL_LOSS_CNT &&
        bbr_is_inflight_too_high(bbr, rs)) {
        bbr->diag_reason = BBR_DIAG_STARTUP_LOSS;
        bbr_handle_queue_too_high_in_startup(bbr, mss);
        return;
    }
    if (bbr->loss_round_start)
        bbr->loss_events_in_round = 0;
}

static void bbr_reset_full_bw(struct bbr* bbr)
{
    bbr->full_bw = 0;
    bbr->full_bw_cnt = 0;
    bbr->full_bw_now = 0;
}

static void bbr_advance_max_bw_filter(struct bbr* bbr)
{
    if (!bbr->bw_hi[1])
        return;
    bbr->bw_hi[0] = bbr->bw_hi[1];
    bbr->bw_hi[1] = 0;
}

static void bbr_check_full_bw_reached(struct bbr* bbr, const struct bbr_rate_sample* rs,
                                       uint32_t sample_bw)
{
    uint32_t bw_thresh;
    if (bbr->full_bw_now || rs->is_app_limited)
        return;
    bw_thresh = (uint32_t)((uint64_t)bbr->full_bw * BBR_FULL_BW_THRESH >> BBR_SCALE);
    if (sample_bw >= bw_thresh) {
        bbr_reset_full_bw(bbr);
        bbr->full_bw = sample_bw;
        return;
    }
    if (!bbr->round_start)
        return;
    bbr->full_bw_cnt = (uint8_t)(bbr->full_bw_cnt + 1);
    bbr->full_bw_now = (uint8_t)(bbr->full_bw_cnt >= BBR_FULL_BW_CNT ? 1 : 0);
    bbr->full_bw_reached |= bbr->full_bw_now;
}

/* Первый jitter равен RTT/2 даже на ровном пути. Нужен замер возврата с высокого RTT,
 * а не только рост RTT, который может быть следствием заполнения очереди. */
static uint32_t bbr_startup_slack_us(const struct bbr* bbr, const struct bbr_rate_sample* rs) {
    uint32_t budget = bbr->startup_queue_budget_us;
    if (!rs->is_native_udp || bbr->mode != BBR_STARTUP || !budget || bbr->min_rtt_us < budget ||
        !bbr_forward_ref_us(bbr->min_rtt_us) || bbr->startup_drop_us <= budget || rs->rtt_jitter_us <= BBR_UDP_STARTUP_JITTER_US)
        return 0;
    uint32_t noise = rs->rtt_jitter_us < budget ? rs->rtt_jitter_us : budget;
    return 2ULL * noise < bbr->min_rtt_us ? 2 * noise : bbr->min_rtt_us;
}

/* За один базовый RTT разрешаем сверх измеренной доставки не больше бюджета очереди. */
static uint64_t bbr_startup_rate_cap(const struct bbr* bbr, uint64_t rate) {
    return rate + rate * bbr->startup_queue_budget_us / bbr->min_rtt_us;
}

/* Последняя доступная DATA тоже может попасть в очередь. До fast path проверяем прирост
 * от минимума непрерывной серии. Скачок постоянной задержки сам по себе не означает перегрузку. */
static int bbr_sparse_queue_growing(struct bbr* bbr, const struct bbr_rate_sample* rs, uint32_t flight) {
    const struct bbr_forward_sample* q = &rs->forward;
    if (!flight || (q->marks & BBR_FWD_DRAINED)) bbr->startup_queue_us = 0;
    if (!bbr->round_start) return 0;
    uint32_t low = bbr->startup_queue_us;
    uint32_t budget = bbr->startup_queue_budget_us;
    unsigned mask = BBR_FWD_VALID | BBR_FWD_QUEUE | BBR_FWD_DRAINED | BBR_FWD_NOISY;
    int queued = rs->is_app_limited && flight && budget && bbr_forward_ref_us(bbr->min_rtt_us) &&
        rs->forward_sent_tb && rs->forward_rate && q->multiple_data && (q->marks & mask) == (BBR_FWD_VALID | BBR_FWD_QUEUE) &&
        q->delay_us > budget && rs->rtt_us != UINT32_MAX && rs->rtt_us > (uint64_t)bbr->min_rtt_us + budget;
    if (!queued) bbr->startup_queue_us = 0;
    else if (!low || q->delay_us < low) bbr->startup_queue_us = q->delay_us;
    if (!rs->is_app_limited) return 0;
    // При неполной подаче меняем рабочую оценку, только когда очередь уже длиннее базового оборота.
    int growing = queued && low && q->delay_us > bbr->min_rtt_us && q->delay_us > (uint64_t)low + budget + 2ULL * q->jitter_us;
    DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[L%u] STARTUP sparse round=%u base_us=%u ack_us=%u budget_us=%u "
        "marks=%s fresh=%u multiple=%u low_us=%u extra_us=%u noise_us=%u RX_Bps=%u flight_B=%u pending=%u fast=%u action=%s",
        bbr->link_id, bbr->rounds_since_probe, bbr->min_rtt_us, rs->rtt_us, budget, bbr_diag_marks(q->marks).text,
        !!rs->forward_sent_tb, q->multiple_data, low, q->delay_us, q->jitter_us, rs->forward_rate, flight, rs->data_pending, bbr->try_fast_path,
        growing ? "drain" : queued ? "observe" : "skip");
    return growing;
}

/* ACK на границе принадлежит следующему раунду, но уже может показать возврат RTT к базе. */
static void bbr_check_startup_delay(struct bbr* bbr, const struct bbr_rate_sample* rs, int early_jitter) {
    if (bbr->mode != BBR_STARTUP) return;
    if (bbr->round_start) {
        uint64_t limit = (uint64_t)bbr->min_rtt_us + bbr->startup_queue_budget_us;
        if (!rs->is_app_limited && bbr->startup_queue_budget_us && bbr->min_rtt_us != UINT32_MAX &&
            bbr->startup_rtt_min_us != UINT32_MAX && bbr->startup_rtt_min_us > limit) {
            int recovered = early_jitter && rs->rtt_us && rs->rtt_us <= limit;
            DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[L%u] STARTUP delay %s round=%u round_min_us=%u ack_us=%u base_us=%u budget_us=%u BW_q16=%u",
                bbr->link_id, recovered ? "recovered" : "exit", bbr->rounds_since_probe, bbr->startup_rtt_min_us,
                rs->rtt_us, bbr->min_rtt_us, bbr->startup_queue_budget_us, bbr_max_bw(bbr));
            if (!recovered) {
                if (bbr->diag_reason == BBR_DIAG_PHASE_CHANGE) bbr->diag_reason = BBR_DIAG_STARTUP_DELAY;
                bbr->full_bw_reached = 1;
            }
        }
        bbr->startup_rtt_min_us = UINT32_MAX;
    }
    if (rs->rtt_us && rs->rtt_us < bbr->startup_rtt_min_us) bbr->startup_rtt_min_us = rs->rtt_us;
}

static void bbr_raise_inflight_hi_slope(struct bbr* bbr, uint32_t cwnd, uint32_t mss)
{
    uint32_t growth_this_round = 1U << bbr->bw_probe_up_rounds;
    uint32_t cnt;
    bbr->bw_probe_up_rounds = (uint8_t)(bbr->bw_probe_up_rounds + 1 < 30 ?
                                        bbr->bw_probe_up_rounds + 1 : 30);
    cnt = (uint32_t)((uint64_t)cwnd / ((uint64_t)growth_this_round * mss));
    cnt = (uint32_t)(cnt > 1U ? cnt : 1U);
    bbr->bw_probe_up_cnt = cnt;
}

static void bbr_set_cycle_idx(struct bbr* bbr, int cycle_idx)
{
    bbr->cycle_idx = (uint8_t)cycle_idx;
    bbr->try_fast_path = 0;
}

static void bbr_start_bw_probe_refill(struct bbr* bbr, uint32_t bw_probe_up_rounds)
{
    bbr_reset_lower_bounds(bbr);
    bbr->bw_probe_up_rounds = (uint8_t)bw_probe_up_rounds;
    bbr->bw_probe_up_acks = 0;
    bbr->stopped_risky_probe = 0;
    bbr->ack_phase = BBR_ACKS_REFILLING;
    bbr->next_rtt_delivered = bbr->delivered;
    bbr_set_cycle_idx(bbr, BBR_BW_PROBE_REFILL);
}

static void bbr_start_bw_probe_up(struct bbr* bbr, uint32_t sample_bw, uint32_t cwnd, uint32_t mss)
{
    bbr->ack_phase = BBR_ACKS_PROBE_STARTING;
    bbr->next_rtt_delivered = bbr->delivered;
    bbr->cycle_mstamp_tb = bbr_now(bbr);
    bbr_reset_full_bw(bbr);
    bbr->full_bw = sample_bw;
    bbr_set_cycle_idx(bbr, BBR_BW_PROBE_UP);
    bbr_raise_inflight_hi_slope(bbr, cwnd, mss);
}

static void bbr_save_cwnd(struct bbr* bbr, uint32_t cwnd)
{
    if (bbr->mode != BBR_PROBE_RTT)
        bbr->prior_cwnd = cwnd;
    else
        bbr->prior_cwnd = (uint32_t)(bbr->prior_cwnd > cwnd ? bbr->prior_cwnd : cwnd);
}

static void bbr_exit_probe_rtt(struct bbr* bbr)
{
    bbr_reset_lower_bounds(bbr);
    if (bbr->full_bw_reached) {
        bbr->mode = BBR_PROBE_BW;
        bbr_start_bw_probe_down(bbr);
        bbr_start_bw_probe_cruise(bbr);
    } else {
        bbr->mode = BBR_STARTUP;
    }
}

static uint32_t bbr_full_probe_cwnd(const struct bbr* bbr, uint32_t mss)
{
    uint32_t bdp = bbr_bdp(bbr, bbr_bw(bbr), BBR_PROBE_RTT_CWND_GAIN, mss);
    return bdp > BBR_CWND_MIN_TARGET * mss ? bdp : BBR_CWND_MIN_TARGET * mss;
}

static uint32_t bbr_probe_rtt_cwnd(const struct bbr* bbr, uint32_t mss) {
    return bbr->rtt_step.rate ? bbr->rtt_step.cwnd : bbr_full_probe_cwnd(bbr, mss);
}

static uint32_t bbr_inflight_with_headroom(const struct bbr* bbr)
{
    uint32_t headroom;
    if (bbr->inflight_hi == ~0U)
        return ~0U;
    headroom = (uint32_t)((uint64_t)bbr->inflight_hi * BBR_INFLIGHT_HEADROOM >> BBR_SCALE);
    headroom = (uint32_t)(headroom > 1U ? headroom : 1U);
    return bbr->inflight_hi - headroom;
}

static void bbr_pick_probe_wait(struct bbr* bbr)
{
    bbr->rounds_since_probe = (uint8_t)((uint32_t)rand() % BBR_BW_PROBE_RAND_ROUNDS);
    bbr->probe_wait_us = BBR_BW_PROBE_BASE_US + (uint32_t)rand() % BBR_BW_PROBE_RAND_US;
}

static void bbr_start_bw_probe_down(struct bbr* bbr)
{
    bbr_reset_congestion_signals(bbr);
    bbr->bw_probe_up_cnt = ~0U;
    bbr_pick_probe_wait(bbr);
    bbr->cycle_mstamp_tb = bbr_now(bbr);
    bbr->ack_phase = BBR_ACKS_PROBE_STOPPING;
    bbr->next_rtt_delivered = bbr->delivered;
    bbr_set_cycle_idx(bbr, BBR_BW_PROBE_DOWN);
}

static void bbr_start_bw_probe_cruise(struct bbr* bbr)
{
    if (bbr->inflight_lo != ~0U)
        bbr->inflight_lo = (uint32_t)(bbr->inflight_lo < bbr->inflight_hi ?
                                      bbr->inflight_lo : bbr->inflight_hi);
    bbr_set_cycle_idx(bbr, BBR_BW_PROBE_CRUISE);
}

static void bbr_handle_inflight_too_high(struct bbr* bbr, const struct bbr_rate_sample* rs,
                                          uint32_t cwnd, uint32_t mss)
{
    const uint32_t beta = BBR_BETA;
    bbr->diag_reason = BBR_DIAG_PROBE_LOSS;
    bbr->prev_probe_too_high = 1;
    bbr->bw_probe_samples = 0;
    if (!rs->is_app_limited) {
        uint32_t ti = bbr_target_inflight(bbr, cwnd, mss);
        bbr->inflight_hi = (uint32_t)(rs->tx_in_flight >
                             (uint32_t)((uint64_t)ti * (BBR_UNIT - beta) >> BBR_SCALE) ?
                             rs->tx_in_flight :
                             (uint32_t)((uint64_t)ti * (BBR_UNIT - beta) >> BBR_SCALE));
    }
    if (bbr->mode == BBR_PROBE_BW && bbr->cycle_idx == BBR_BW_PROBE_UP)
        bbr_start_bw_probe_down(bbr);
}

static void bbr_probe_inflight_hi_upward(struct bbr* bbr, const struct bbr_rate_sample* rs,
                                          int is_cwnd_limited, uint32_t cwnd, uint32_t mss)
{
    uint32_t delta;
    if (!is_cwnd_limited || cwnd < bbr->inflight_hi)
        return;
    bbr->bw_probe_up_acks += rs->acked_bytes;
    if (bbr->bw_probe_up_acks >= bbr->bw_probe_up_cnt &&
        bbr->bw_probe_up_cnt > 0) {
        delta = bbr->bw_probe_up_acks / bbr->bw_probe_up_cnt;
        bbr->bw_probe_up_acks -= delta * bbr->bw_probe_up_cnt;
        uint64_t raised = (uint64_t)bbr->inflight_hi + delta;
        bbr->inflight_hi = raised > UINT32_MAX ? UINT32_MAX : (uint32_t)raised;
        bbr->try_fast_path = 0;
    }
    if (bbr->round_start)
        bbr_raise_inflight_hi_slope(bbr, cwnd, mss);
}

static void bbr_adapt_upper_bounds(struct bbr* bbr, const struct bbr_rate_sample* rs,
                                    uint32_t sample_bw, int is_cwnd_limited,
                                    uint32_t cwnd, uint32_t mss, int* decided)
{
    (void)sample_bw;
    *decided = 0;
    if (bbr->ack_phase == BBR_ACKS_PROBE_STARTING && bbr->round_start)
        bbr->ack_phase = BBR_ACKS_PROBE_FEEDBACK;
    if (bbr->ack_phase == BBR_ACKS_PROBE_STOPPING && bbr->round_start) {
        bbr->bw_probe_samples = 0;
        bbr->ack_phase = BBR_ACKS_INIT;
        if (bbr->mode == BBR_PROBE_BW && !rs->is_app_limited)
            bbr_advance_max_bw_filter(bbr);
        if (bbr->mode == BBR_PROBE_BW && bbr->stopped_risky_probe && !bbr->prev_probe_too_high) {
            bbr_start_bw_probe_refill(bbr, 0);
            *decided = 1;
            return;
        }
    }
    if (bbr_is_inflight_too_high(bbr, rs)) {
        if (bbr->bw_probe_samples)
            bbr_handle_inflight_too_high(bbr, rs, cwnd, mss);
    } else {
        if (bbr->inflight_hi == ~0U)
            return;
        if (rs->tx_in_flight > bbr->inflight_hi)
            bbr->inflight_hi = rs->tx_in_flight;
        if (bbr->mode == BBR_PROBE_BW && bbr->cycle_idx == BBR_BW_PROBE_UP)
            bbr_probe_inflight_hi_upward(bbr, rs, is_cwnd_limited, cwnd, mss);
    }
}

static int bbr_is_reno_coexistence_probe_time(struct bbr* bbr, uint32_t cwnd, uint32_t mss)
{
    uint32_t rounds = bbr_target_inflight(bbr, cwnd, mss) / mss;
    if (rounds > BBR_BW_PROBE_MAX_ROUNDS)
        rounds = BBR_BW_PROBE_MAX_ROUNDS;
    return bbr->rounds_since_probe >= rounds;
}

static int bbr_check_time_to_probe_bw(struct bbr* bbr, const struct bbr_rate_sample* rs,
                                       uint32_t cwnd, uint32_t mss)
{
    (void)rs;
    if (bbr_has_elapsed_in_phase(bbr, bbr->probe_wait_us) ||
        bbr_is_reno_coexistence_probe_time(bbr, cwnd, mss)) {
        bbr_start_bw_probe_refill(bbr, 0);
        return 1;
    }
    return 0;
}

static int bbr_check_time_to_cruise(const struct bbr* bbr, uint32_t inflight,
                                     uint32_t bw, uint32_t mss)
{
    if (inflight > bbr_inflight_with_headroom(bbr))
        return 0;
    return inflight <= bbr_inflight(bbr, bw, BBR_UNIT, mss);
}

static void bbr_update_cycle_phase(struct bbr* bbr, const struct bbr_rate_sample* rs,
                                    uint32_t sample_bw, uint32_t mss,
                                    uint32_t inflight_bytes, int is_cwnd_limited,
                                    uint32_t cwnd)
{
    int decided = 0;
    int is_bw_probe_done;
    uint32_t inflight, bw;

    if (!bbr->full_bw_reached)
        return;
    bbr_adapt_upper_bounds(bbr, rs, sample_bw, is_cwnd_limited, cwnd, mss, &decided);
    if (decided)
        return;
    if (bbr->mode != BBR_PROBE_BW)
        return;

    inflight = inflight_bytes;
    bw = bbr_max_bw(bbr);

    switch (bbr->cycle_idx) {
    case BBR_BW_PROBE_CRUISE:
        if (bbr_check_time_to_probe_bw(bbr, rs, cwnd, mss))
            return;
        break;
    case BBR_BW_PROBE_REFILL:
        if (bbr->round_start) {
            bbr->bw_probe_samples = 1;
            bbr_start_bw_probe_up(bbr, sample_bw, cwnd, mss);
        }
        break;
    case BBR_BW_PROBE_UP:
        is_bw_probe_done = 0;
        if (bbr->prev_probe_too_high && inflight >= bbr->inflight_hi) {
            bbr->diag_reason = BBR_DIAG_PREVIOUS_HI;
            bbr->stopped_risky_probe = 1;
            is_bw_probe_done = 1;
        } else {
            if (is_cwnd_limited && cwnd >= bbr->inflight_hi) {
                bbr_reset_full_bw(bbr);
                bbr->full_bw = sample_bw;
            } else if (bbr->full_bw_now) {
                bbr->diag_reason = BBR_DIAG_FLAT_BW;
                is_bw_probe_done = 1;
            }
        }
        if (is_bw_probe_done) {
            bbr->prev_probe_too_high = 0;
            bbr_start_bw_probe_down(bbr);
        }
        break;
    case BBR_BW_PROBE_DOWN:
        if (bbr_check_time_to_probe_bw(bbr, rs, cwnd, mss))
            return;
        if (bbr_check_time_to_cruise(bbr, inflight, bw, mss))
            bbr_start_bw_probe_cruise(bbr);
        break;
    default:
        break;
    }
}

static void bbr_check_drain(struct bbr* bbr, const struct bbr_rate_sample* rs,
                             uint32_t sample_bw, uint32_t mss, uint32_t inflight_bytes)
{
    (void)rs; (void)sample_bw;
    if (bbr->mode == BBR_STARTUP && bbr->full_bw_reached) {
        bbr->mode = BBR_DRAIN;
        bbr_reset_congestion_signals(bbr);
    }
    if (bbr->mode == BBR_DRAIN &&
        inflight_bytes <= bbr_inflight(bbr, bbr_max_bw(bbr), BBR_UNIT, mss)) {
        bbr->mode = BBR_PROBE_BW;
        bbr_start_bw_probe_down(bbr);
    }
}

/* Сравниваем [i-2,i) и [i,i+2) в единицах полушага. Окна обновляются инкрементально:
 * ни один ACK не участвует в обеих половинах сравнения или в двух независимых подтверждениях. */
#define PASSIVE_MIN_BYTES 16384u
#define PASSIVE_FRESH_US 1000000u
#define PASSIVE_STEP_US 20000u
#define PASSIVE_MAX_GAP_US 200000u
#define BBR_PROBE_HALF_MAX_US 50000u // Два интервала на ступень, две ступени за штатные 200 мс наблюдения.
#define BBR_PROBE_ACK_SLACK_US 2500u // Обычное удержание ACK плюс запас на его обработку.

static uint32_t passive_base_limit(uint32_t base) {
    uint32_t limit = base * 3 / 100;
    return limit < 400 ? 400 : limit > 1000 ? 1000 : limit;
}

/* Джиттер влияет на сравнение, сами выборки RTT и relTT остаются сырыми. */
#define PASSIVE_JITTER_CAP_US 3000u
#define PASSIVE_SLOT_TB 100u

static uint32_t passive_limit(const struct bbr_passive_rtt* p) {
    uint32_t base = passive_base_limit(p->anchor_us);
    uint32_t noise = 5 * p->jitter_us;
    if (noise > PASSIVE_JITTER_CAP_US) noise = PASSIVE_JITTER_CAP_US;
    return noise > base ? noise : base;
}

static uint64_t passive_delta(int64_t a, int64_t b) {
    return a >= b ? (uint64_t)a - (uint64_t)b : (uint64_t)b - (uint64_t)a;
}

static uint32_t passive_drift(uint64_t us) {
    return (uint32_t)((us * ETCP_ACK_CLOCK_DRIFT_PPM + 999999) / 1000000) + 2;
}

static void passive_reset(struct bbr* bbr, const char* reason) {
    struct bbr_passive_rtt* p = &bbr->passive;
    if (p->origin_us)
        DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[L%u] PASSIVE_RTT reset reason=%s anchor_us=%u", bbr->link_id, reason, p->anchor_us);
    p->origin_us = p->prior_us = p->sample_us = 0;
    p->elevated = p->jitter_us = 0;
    p->reason = reason;
}

static struct bbr_rtt_window* passive_window(struct bbr_passive_rtt* p, uint64_t i) {
    return &p->windows[i % BBR_RTT_WINDOWS];
}

static void passive_compare(struct bbr* bbr, uint64_t i) {
    struct bbr_passive_rtt* p = &bbr->passive;
    const struct bbr_rtt_window* a = passive_window(p, i-2);
    const struct bbr_rtt_window* b = passive_window(p, i);
    uint32_t limit = passive_limit(p);
    uint32_t rel_tt_limit = limit + passive_drift(4 * p->half_us);
    p->checked++;
    /* Соседние сравнения перекрываются на 50%. Измеряем шум раз в полное окно
     * у нижнего края задержки. Текущая пара не расширяет собственный допуск. */
    if (!(i & 1) && a->bytes >= PASSIVE_MIN_BYTES && b->bytes >= PASSIVE_MIN_BYTES &&
        a->rtt_us <= p->anchor_us + PASSIVE_JITTER_CAP_US && b->rtt_us <= p->anchor_us + PASSIVE_JITTER_CAP_US) {
        uint32_t delta = (uint32_t)passive_delta(a->rtt_us, b->rtt_us);
        if (delta > PASSIVE_JITTER_CAP_US) delta = PASSIVE_JITTER_CAP_US;
        p->jitter_us = (15 * p->jitter_us + delta + 8) / 16;
    }
    /* Один всплеск таймера попадает в два соседних окна. Такие окна ничего не подтверждают.
     * Три подряд (два непересекающихся) или большой скачок сразу отменяют прошлые подтверждения. */
    uint64_t shift = p->sample_us ? passive_delta(b->rel_tt_us, p->sample_rel_tt_us) : 0;
    uint32_t drift = p->sample_us ? passive_drift(p->last_tx_us - p->sample_us) : 0;
    int high = b->rtt_us > p->anchor_us + limit;
    int elevated = b->bytes >= PASSIVE_MIN_BYTES && (high || shift > limit + drift);
    p->elevated = elevated && p->sample_us ? p->elevated + 1 : 0;
    if (elevated) {
        if (p->elevated >= 3 || b->rtt_us > p->anchor_us + 2 * limit || shift > 2 * limit + drift)
            p->prior_us = p->sample_us = p->elevated = 0;
        p->reason = high ? "elevated-rtt" : "rel-tt-shift";
    } else if (a->bytes < PASSIVE_MIN_BYTES || b->bytes < PASSIVE_MIN_BYTES) p->reason = "low-volume";
    else if (100 * b->bytes <= 107 * a->bytes) p->reason = "no-growth";
    else if (p->sample_us && i < p->accepted + 4) p->reason = "overlap";
    else {
        p->growth++;
        if (a->rtt_us > p->anchor_us + limit || passive_delta(a->rtt_us, b->rtt_us) > limit) p->reason = "rtt";
        else if (passive_delta(a->rel_tt_us, b->rel_tt_us) > rel_tt_limit) p->reason = "rel-tt";
        else if (!b->sample_rtt_us || b->sample_rtt_us > p->anchor_us + limit ||
                 b->sample_rtt_us - b->rtt_us > limit || passive_delta(b->sample_rel_tt_us, b->rel_tt_us) > rel_tt_limit)
            p->reason = "late-response";
        else {
            uint64_t age = b->sample_tx_us - p->sample_us;
            int independent = p->sample_us && age <= PASSIVE_FRESH_US &&
                passive_delta(b->sample_rel_tt_us, p->sample_rel_tt_us) <= limit + passive_drift(age);
            /* Обычный minRTT сразу принимает одиночный низкий ACK. Опору для сравнения окон
             * снижаем до уровня, который повторился до и после роста в обеих парах. */
            if (independent) {
                uint32_t confirmed = p->sample_rtt_us;
                if (p->rtt_us[0] > confirmed) confirmed = p->rtt_us[0];
                if (a->rtt_us > confirmed) confirmed = a->rtt_us;
                if (b->sample_rtt_us > confirmed) confirmed = b->sample_rtt_us;
                if (confirmed < p->anchor_us) p->anchor_us = confirmed;
            }
            p->prior_us = independent ? p->sample_us : 0;
            p->accepted = i; p->sample_us = b->sample_tx_us;
            p->sample_rtt_us = b->sample_rtt_us; p->sample_rel_tt_us = b->sample_rel_tt_us;
            p->bytes[0] = a->bytes; p->bytes[1] = b->bytes;
            p->rtt_us[0] = a->rtt_us; p->rtt_us[1] = b->rtt_us;
            p->rel_tt_us[0] = a->rel_tt_us; p->rel_tt_us[1] = b->rel_tt_us;
            p->matched++;
            p->reason = independent ? "drained" : "first";
        }
    }
    DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[L%u] PASSIVE_RTT i=%llu window_us=%u bytes=%llu->%llu min_rtt_us=%u->%u "
        "min_rel_tt_us=%lld->%lld response_tx_us=%llu rtt_us=%u rel_tt_us=%lld limit_us=%u rel_tt_limit_us=%u anchor_us=%u elevated=%u result=%s",
        bbr->link_id, (unsigned long long)i, 2*p->half_us, (unsigned long long)a->bytes, (unsigned long long)b->bytes,
        a->rtt_us, b->rtt_us, (long long)a->rel_tt_us, (long long)b->rel_tt_us, (unsigned long long)b->sample_tx_us,
        b->sample_rtt_us, (long long)b->sample_rel_tt_us, limit, rel_tt_limit, p->anchor_us, p->elevated, p->reason);

}

/* Пропущенный ACK удерживает все зависимые сравнения. Старые слоты никогда не дополняются после переиспользования. */
static void passive_close(struct bbr* bbr) {
    struct bbr_passive_rtt* p = &bbr->passive;
    while (p->next + 2 <= p->current && !passive_window(p, p->next)->pending) {
        if (p->next >= 2) passive_compare(bbr, p->next);
        p->next++;
    }
}

void bbr_passive_tx(struct bbr* bbr, uint64_t serial, uint64_t tx_us, uint32_t bytes, int retry) {
    struct bbr_passive_rtt* p = &bbr->passive;
    if (bbr->mode != BBR_PROBE_BW || bbr->cycle_idx != BBR_BW_PROBE_CRUISE || bbr->udp.draining || bbr->udp.rebase ||
        !bbr->udp.safe_rate || !bbr_forward_ref_us(bbr->min_rtt_us) || retry) {
        if (p->origin_us) passive_reset(bbr, retry ? "retry" : "phase");
        return;
    }
    if (!p->anchor_us || (!p->hold_min_us && bbr->min_rtt_us < p->anchor_us))
        p->anchor_us = bbr->min_rtt_us;
    if (p->origin_us && (serial >> 32 != p->first_serial >> 32 || tx_us < p->last_tx_us ||
        tx_us - p->last_tx_us > PASSIVE_MAX_GAP_US)) passive_reset(bbr, "gap-or-epoch");
    uint64_t i = p->origin_us ? (tx_us - p->origin_us) / p->half_us : 0;
    if (p->origin_us && i >= p->next + BBR_RTT_WINDOWS - 2) passive_reset(bbr, "incomplete");
    if (!p->origin_us) {
        uint32_t rate = bbr->udp.safe_rate;
        uint64_t half = (PASSIVE_MIN_BYTES * 500000ULL + rate - 1) / rate;
        if (half < PASSIVE_STEP_US) half = PASSIVE_STEP_US;
        if (half < (p->anchor_us + 3) / 4) half = (p->anchor_us + 3) / 4;
        if (half > PASSIVE_FRESH_US / 4) return;
        p->origin_us = tx_us; p->first_serial = serial; p->half_us = (uint32_t)half;
        p->current = p->next = i = 0;
        memset(p->recent, 0, sizeof(p->recent));
        p->windows[0] = (struct bbr_rtt_window){0};
    }
    p->last_tx_us = tx_us;
    if (p->current < i) {
        while (p->current < i) *passive_window(p, ++p->current) = (struct bbr_rtt_window){0};
        passive_close(bbr);
    }
    for (uint64_t j = i ? i-1 : 0; j <= i; j++) {
        struct bbr_rtt_window* w = passive_window(p, j);
        if (j >= 2 && !w->after_serial && w->bytes >= passive_window(p, j-2)->bytes) w->after_serial = serial;
        w->bytes += bytes; w->pending++;
    }
    DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[L%u] PASSIVE_RTT TX serial=%llu step=%llu tx_us=%llu bytes=%u",
        bbr->link_id, (unsigned long long)serial, (unsigned long long)i, (unsigned long long)tx_us, bytes);
}

/* Сводка только в момент плановой проверки. У каждого занятого слота один голос,
 * чтобы пачка ACK не скрывала соседние интервалы с очередью. Базу по среднему не меняем. */
struct probe_recent {
    uint64_t span_us;
    int64_t rel_tt_us;
    uint32_t count, slots, low_us, mean_us;
};

static struct probe_recent probe_recent_read(const struct bbr_passive_rtt* p, uint64_t now) {
    struct probe_recent out = {0};
    if (!p->origin_us) return out;
    uint64_t slot = now / PASSIVE_SLOT_TB, first = UINT64_MAX, last = 0, sum = 0;
    for (unsigned i = 0; i < BBR_RTT_RECENT_SLOTS; i++) {
        const struct bbr_rtt_recent* r = &p->recent[i];
        if (!r->count || slot - r->slot >= BBR_RTT_RECENT_SLOTS) continue;
        if (first > r->first_us) first = r->first_us;
        if (last < r->last_us) last = r->last_us;
        if (!out.count || out.low_us > r->rtt_us) out.low_us = r->rtt_us;
        if (!out.count || out.rel_tt_us > r->rel_tt_us) out.rel_tt_us = r->rel_tt_us;
        sum += r->rtt_us;
        out.count += r->count;
        out.slots++;
    }
    if (out.slots) {
        out.span_us = last - first;
        out.mean_us = (uint32_t)(sum / out.slots);
    }
    return out;
}

/* Сначала уменьшаем темп. Окно должно покрыть обратную связь при этом темпе,
 * но не превысить ни рабочий допуск, ни бюджет minRTT + удержание ACK + шум. */
static int probe_step_set(struct bbr* bbr, uint32_t mss, uint32_t window_limit) {
    struct bbr_rtt_step* s = &bbr->rtt_step;
    s->rate = (uint32_t)((uint64_t)bbr->udp.safe_rate * s->pct / 100);
    uint32_t cap = bbr->udp.safe_cwnd < BBR_UDP_CWND_MIN_BYTES ? BBR_UDP_CWND_MIN_BYTES : bbr->udp.safe_cwnd;
    if (cap > window_limit) cap = window_limit;
    uint64_t window = bbr_data_bytes(bbr, (uint64_t)s->rate * s->ack_budget_us / 1000000, mss) + (uint64_t)mss;
    if (window < BBR_CWND_MIN_TARGET * mss) window = BBR_CWND_MIN_TARGET * mss;
    s->cwnd = window < cap ? (uint32_t)window : cap;
    uint32_t full = bbr_full_probe_cwnd(bbr, mss);
    if (s->cwnd < (uint64_t)full + mss) {
        bbr->diag_rtt.method = "full"; bbr->diag_rtt.reason = "small-gain";
        DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[L%u] PROBE_RTT full reason=small-gain step=%u flight_limit_bytes=%u full=%u mss=%u",
            bbr->link_id, 1+s->second, s->cwnd, full, mss);
        *s = (struct bbr_rtt_step){0};
        return 0;
    }
    bbr->diag_rtt.method = s->second ? "step2" : "step1";
    bbr->diag_rtt.pct = s->pct;
    DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[L%u] PROBE_RTT step=%u pct=%u base_us=%u jitter_us=%u ack_budget_us=%u "
        "half_us=%u limit_us=%u pacing_Bps=%u->%u flight_limit_bytes=%u->%u", bbr->link_id, 1+s->second, s->pct,
        s->base_us, s->jitter_us, s->ack_budget_us, s->half_us, s->limit_us, bbr->udp.safe_rate, s->rate, cap, s->cwnd);
    return 1;
}

static void probe_step_start(struct bbr* bbr, const struct bbr_rate_sample* rs, uint32_t mss) {
    const struct bbr_udp_probe* u = &bbr->udp;
    uint32_t base = bbr->min_rtt_us;
    /* В один интервал должен помещаться хотя бы базовый RTT. На медленном пути
     * нижняя граница шейпера не даст снизить темп. Принудительный DOWN не ослабляем. */
    if (!rs->is_native_udp) return;
    const char* reject = NULL;
    if (bbr->mode != BBR_PROBE_BW || bbr->cycle_idx != BBR_BW_PROBE_CRUISE || u->draining || u->rebase || u->paced_recovery)
        reject = "phase";
    else if (!base || !rs->rtt_us || !u->peak_data_to_ack_us) reject = "feedback";
    else if (base >= BBR_PROBE_HALF_MAX_US) reject = "long-rtt";
    else if (u->safe_rate < 2 * BBR_UDP_MIN_BYTES_PER_SEC || rs->window_limit < BBR_CWND_MIN_TARGET * mss) reject = "low-capacity";
    else if (rs->lost || (rs->forward.marks & (BBR_FWD_QUEUE | BBR_FWD_LOSS | BBR_FWD_NOISY))) reject = "congestion";
    /* Даже на ровном пути отдельные ACK гуляют из-за пачек DATA. Если серия накоплена,
     * используем разброс минимумов. При разреженных DATA остаётся отклонение RTT. */
    uint32_t noise = bbr->passive.jitter_us ? bbr->passive.jitter_us : rs->rtt_jitter_us;
    if (rs->forward.jitter_us > noise) noise = rs->forward.jitter_us;
    struct probe_recent r = probe_recent_read(&bbr->passive, bbr_now(bbr));
    /* Редкая серия пассивных окон отстаёт при смене условий. Учитываем и
     * превышение среднего минимума свежих слотов над лучшим из них. */
    uint32_t spread = r.mean_us - r.low_us;
    if (spread > noise) noise = spread;
    if (!reject) {
        if (r.slots < 3 || r.span_us < 40000) reject = "short-history";
        else if (r.low_us > base + PASSIVE_JITTER_CAP_US) reject = "raised-rtt";
        else if (noise > 5000 || r.mean_us > base + 5000) reject = "unstable";
    }
    bbr->diag_rtt.jitter_us = noise;
    bbr->diag_rtt.reason = reject ? reject : "stable";
    DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[L%u] PROBE_RTT plan=%s reason=%s base_us=%u jitter_us=%u slots=%u span_us=%llu "
        "recent_min_us=%u mean_min_us=%u peak_data_to_ack_us=%u rate_Bps=%u marks=%s lost=%d", bbr->link_id,
        reject ? "full" : "step", bbr->diag_rtt.reason, base, noise, r.slots, (unsigned long long)r.span_us,
        r.low_us, r.mean_us, u->peak_data_to_ack_us, u->safe_rate, bbr_diag_marks(rs->forward.marks).text, rs->lost);
    if (reject) return;
    struct bbr_rtt_step* s = &bbr->rtt_step;
    uint32_t scale = base > BBR_PROBE_ACK_SLACK_US ? base : BBR_PROBE_ACK_SLACK_US;
    s->pct = noise * 20 <= scale ? 95 : noise * 8 <= scale ? 90 : noise * 3 <= scale ? 80 : 65;
    s->base_us = base;
    s->jitter_us = noise;
    s->limit_us = passive_base_limit(base);
    if (s->limit_us < 5 * noise) s->limit_us = 5 * noise;
    if (s->limit_us > PASSIVE_JITTER_CAP_US) s->limit_us = PASSIVE_JITTER_CAP_US;
    s->ack_budget_us = base + BBR_PROBE_ACK_SLACK_US;
    uint32_t ceiling = s->ack_budget_us + 2 * noise;
    if (u->peak_data_to_ack_us > s->ack_budget_us) s->ack_budget_us = u->peak_data_to_ack_us < ceiling ? u->peak_data_to_ack_us : ceiling;
    s->half_us = (base > 20000 ? base : 20000) + 20 * noise;
    if (s->half_us > BBR_PROBE_HALF_MAX_US) s->half_us = BBR_PROBE_HALF_MAX_US;
    probe_step_set(bbr, mss, rs->window_limit);
}

/* ACK до осушения, повтор или сигнал очереди не доказывают рост базовой задержки.
 * Лучший уже законченный участок не теряем при единичной потере в конце пробы. */
static void passive_hold_ack(struct bbr* bbr, uint64_t tx_us, uint32_t rtt_us, int64_t rel_tt_us, unsigned marks) {
    struct bbr_passive_rtt* p = &bbr->passive;
    struct bbr_rtt_hold* h = &p->hold;
    struct bbr_rtt_step* s = &bbr->rtt_step;
    if (s->rate) {
        if (!s->start_tb || tx_us / 100 <= s->start_tb) return;
    } else if (!bbr->probe_rtt_hold_deadline_tb || tx_us / 100 + BBR_PROBE_RTT_MS * 10ULL <= bbr->probe_rtt_hold_deadline_tb) return;
    if (bbr_forward_ref_us(rtt_us) && (!p->hold_min_us || rtt_us < p->hold_min_us)) p->hold_min_us = rtt_us;
    if (!bbr_forward_ref_us(rtt_us) || (marks & (BBR_FWD_QUEUE | BBR_FWD_NOISY | BBR_FWD_LOSS))) {
        DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[L%u] PROBE_RTT interrupted marks=%s rtt_us=%u count=%u",
            bbr->link_id, bbr_diag_marks(marks).text, rtt_us, h->count);
        h->breaks++;
        h->count = 0;
        return;
    }
    if (!h->count || tx_us < h->first_us) h->first_us = tx_us;
    if (!h->count || tx_us > h->last_us) h->last_us = tx_us;
    if (rtt_us > h->max_us) h->max_us = rtt_us;
    if (!h->count || rtt_us < h->min_us) { h->min_us = rtt_us; h->tx_us = tx_us; }
    h->count++;
    if (s->rate) {
        unsigned i = tx_us - s->start_tb * 100 >= s->half_us;
        if (!s->part[i].count || rtt_us < s->part[i].rtt_us) s->part[i].rtt_us = rtt_us;
        if (!s->part[i].count || rel_tt_us < s->part[i].rel_tt_us) s->part[i].rel_tt_us = rel_tt_us;
        s->part[i].count++;
        return;
    }
    if (h->count >= 3 && h->last_us - h->first_us >= 80000 && (!h->best_us || h->min_us < h->best_us)) {
        h->best_us = h->min_us;
        h->best_tx_us = h->tx_us;
    }
}

void bbr_passive_ack(struct bbr* bbr, uint64_t serial, uint64_t tx_us, uint32_t rtt_us, int64_t rel_tt_us, unsigned marks) {
    struct bbr_passive_rtt* p = &bbr->passive;
    if (bbr->mode == BBR_PROBE_RTT) {
        passive_hold_ack(bbr, tx_us, rtt_us, rel_tt_us, marks);
        return;
    }
    if (!p->origin_us || serial < p->first_serial || tx_us < p->origin_us) return;
    if (!rtt_us || rtt_us == UINT32_MAX) { passive_reset(bbr, "invalid-timing"); return; }
    uint64_t slot = bbr_now(bbr) / PASSIVE_SLOT_TB;
    struct bbr_rtt_recent* r = &p->recent[slot % BBR_RTT_RECENT_SLOTS];
    if (r->slot != slot) *r = (struct bbr_rtt_recent){.slot = slot};
    if (!r->count || tx_us < r->first_us) r->first_us = tx_us;
    if (!r->count || tx_us > r->last_us) r->last_us = tx_us;
    if (!r->count || rel_tt_us < r->rel_tt_us) r->rel_tt_us = rel_tt_us;
    if (!r->count || rtt_us < r->rtt_us) r->rtt_us = rtt_us;
    r->count++;
    uint64_t i = (tx_us - p->origin_us) / p->half_us;
    for (uint64_t j = i ? i-1 : 0; j <= i; j++) {
        struct bbr_rtt_window* w = passive_window(p, j);
        if (j < p->next || j > p->current || !w->pending) {
            DEBUG_WARN(DEBUG_CATEGORY_ETCP, "[L%u] PASSIVE_RTT ACK outside TX history serial=%llu", bbr->link_id, (unsigned long long)serial);
            passive_reset(bbr, "unexpected-ack"); return;
        }
        w->pending--;
        if (!w->rtt_us || rel_tt_us < w->rel_tt_us) w->rel_tt_us = rel_tt_us;
        if (!w->rtt_us || rtt_us < w->rtt_us) w->rtt_us = rtt_us;
        if (w->after_serial && serial >= w->after_serial && (!w->sample_rtt_us || rtt_us < w->sample_rtt_us ||
            (rtt_us == w->sample_rtt_us && rel_tt_us < w->sample_rel_tt_us))) {
            w->sample_tx_us = tx_us; w->sample_rtt_us = rtt_us; w->sample_rel_tt_us = rel_tt_us;
        }
    }
    DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[L%u] PASSIVE_RTT ACK serial=%llu step=%llu rtt_us=%u rel_tt_us=%lld",
        bbr->link_id, (unsigned long long)serial, (unsigned long long)i, rtt_us, (long long)rel_tt_us);
    passive_close(bbr);
}

/* Даже после снижения битрейта новые ACK могут опровергнуть старую пару.
 * Проверяем только в момент решения, без обхода истории на каждом пакете. */
static const char* passive_check_recent(struct bbr* bbr, uint64_t now) {
    const struct bbr_passive_rtt* p = &bbr->passive;
    uint32_t limit = passive_limit(p);
    if (limit > 2000) limit = 2000;
    struct probe_recent r = probe_recent_read(p, now);
    uint64_t shift = r.count ? passive_delta(r.rel_tt_us, p->rel_tt_us[1]) : 0;
    uint32_t rel_tt_limit = limit + passive_drift(now * 100 - p->prior_us);
    const char* reject = NULL;
    if (r.count >= 3 && r.span_us >= 40000) {
        if (r.low_us > p->anchor_us + limit) reject = "recent-rtt";
        else if (shift > rel_tt_limit) reject = "recent-rel-tt";
    }
    DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[L%u] PASSIVE_RTT recent count=%u span_us=%llu min_rtt_us=%u anchor_us=%u "
        "rel_tt_shift_us=%llu limit_us=%u rel_tt_limit_us=%u jitter_us=%u result=%s", bbr->link_id, r.count, (unsigned long long)r.span_us,
        r.low_us, p->anchor_us, (unsigned long long)shift, limit, rel_tt_limit, p->jitter_us, reject ? reject : "keep");
    return reject;
}

/* Вызывается только в момент плановой пробы. Строгий возраст обеих пар по их реальным TX.
 * Если завершение окон застряло дольше RTT и двух шагов, дождёмся результата активной пробы. */
static int passive_refresh(struct bbr* bbr, uint64_t now) {
    struct bbr_passive_rtt* p = &bbr->passive;
    const char* reject = NULL;
    if (bbr->mode != BBR_PROBE_BW || bbr->cycle_idx != BBR_BW_PROBE_CRUISE || bbr->udp.draining || bbr->udp.rebase) reject = "phase";
    else if (!p->prior_us) reject = "need-two-pairs";
    else if (now - p->prior_us / 100 > PASSIVE_FRESH_US / 100 || p->sample_us / 100 <= bbr->probe_rtt_min_stamp_tb) reject = "stale";
    else if (now - p->last_tx_us / 100 > PASSIVE_MAX_GAP_US / 100) reject = "idle";
    else if (p->sample_rtt_us > p->anchor_us + passive_limit(p)) reject = "above-anchor";
    else if (p->current >= p->next + 4 + p->anchor_us / p->half_us) reject = "incomplete";
    else reject = passive_check_recent(bbr, now);
    bbr->diag_rtt = (struct bbr_rtt_diag){.at_tb = now, .base_us = bbr->min_rtt_us, .jitter_us = p->jitter_us,
        .passive = reject ? reject : "confirmed", .method = reject ? "full" : "passive", .result = reject ? NULL : "skipped"};
    if (reject) {
        DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[L%u] PASSIVE_RTT active reason=%s last=%s anchor_us=%u last_pair_tx_us=%llu",
            bbr->link_id, reject, p->reason ? p->reason : "no-history", p->anchor_us, (unsigned long long)p->sample_us);
        return 0;
    }
    bbr->probe_rtt_min_us = p->sample_rtt_us;
    bbr->probe_rtt_min_stamp_tb = p->sample_us / 100;
    p->skipped++;
    DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[L%u] BBR minRTT method=passive result=skipped anchor_us=%u sample_rtt_us=%u limit_us=%u",
        bbr->link_id, p->anchor_us, p->sample_rtt_us, passive_limit(p));
    DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[L%u] PASSIVE_RTT skipped PROBE_RTT count=%u anchor_us=%u limit_us=%u window_us=%u "
        "bytes=%llu->%llu min_rtt_us=%u->%u min_rel_tt_us=%lld->%lld response_rtt_us=%u response_rel_tt_us=%lld "
        "tx_us=%llu prior_tx_us=%llu evidence_age_us=%llu", bbr->link_id, p->skipped, p->anchor_us, passive_limit(p),
        2*p->half_us, (unsigned long long)p->bytes[0], (unsigned long long)p->bytes[1], p->rtt_us[0], p->rtt_us[1],
        (long long)p->rel_tt_us[0], (long long)p->rel_tt_us[1], p->sample_rtt_us, (long long)p->sample_rel_tt_us,
        (unsigned long long)p->sample_us, (unsigned long long)p->prior_us,
        (unsigned long long)((now - bbr->probe_rtt_min_stamp_tb) * 100));
    p->prior_us = p->sample_us = p->elevated = 0;
    return 1;
}

/* Успех подтверждает только близкий RTT. Поднимать базу по результату мягкой
 * ступени нельзя. Нулевой результат передаёт управление полному PROBE_RTT. */
static int probe_step_check(struct bbr* bbr, const struct bbr_rate_sample* rs, uint32_t mss, uint32_t flight) {
    struct bbr_rtt_step* s = &bbr->rtt_step;
    struct bbr_rtt_hold* h = &bbr->passive.hold;
    uint64_t now = bbr_now(bbr);
    int dirty = h->breaks || rs->lost || (rs->forward.marks & (BBR_FWD_QUEUE | BBR_FWD_LOSS | BBR_FWD_NOISY));
    if (!dirty && !s->start_tb) {
        if (flight <= s->cwnd) {
            s->start_tb = now;
            bbr->next_rtt_delivered = bbr->delivered;
            bbr->probe_rtt_round_done = 0;
        }
        return 1;
    }
    if (bbr->round_start) bbr->probe_rtt_round_done = 1;
    uint64_t elapsed = s->start_tb ? (now - s->start_tb) * 100 : 0;
    if (!dirty && elapsed < 2 * s->half_us) return 1;
    int enough = bbr->probe_rtt_round_done && h->count >= 3 && h->last_us - h->first_us >= s->half_us &&
        s->part[0].count && s->part[1].count;
    if (!dirty && !enough && elapsed < 2 * s->half_us + s->ack_budget_us) return 1;
    uint64_t shift = enough ? passive_delta(s->part[0].rel_tt_us, s->part[1].rel_tt_us) : 0;
    uint64_t rtt_shift = passive_delta(s->part[0].rtt_us, s->part[1].rtt_us);
    uint32_t rel_tt_limit = s->limit_us + passive_drift(elapsed);
    const char* reason = NULL;
    /* Разброс двух половин может быть заметным при джиттере. Хотя бы один DATA
     * обязан дойти близко к базе, иначе ровная постоянная очередь скроется в допуске. */
    uint32_t near_us = s->limit_us < 1200 ? s->limit_us : 1200;
    int stale = elapsed > 2 * s->half_us + PASSIVE_MAX_GAP_US;
    if (dirty) reason = "interrupted";
    else if (stale) reason = "stale";
    else if (!enough) reason = "few-data";
    else if (h->min_us > s->base_us + near_us) reason = "above-base";
    else if (rtt_shift > s->limit_us) reason = "rtt-shift";
    else if (shift > rel_tt_limit) reason = "rel-tt-shift";
    int retry = reason && !s->second && !dirty && enough && !stale &&
        h->min_us <= s->base_us + 2 * s->limit_us && h->min_us <= s->base_us + 4000;
    DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[L%u] PROBE_RTT step=%u result=%s reason=%s elapsed_us=%llu count=%u/%u "
        "rtt_us=%u/%u rel_tt_shift_us=%llu limit_us=%u near_us=%u base_us=%u breaks=%u marks=%s lost=%d", bbr->link_id, 1+s->second,
        !reason ? "confirmed" : retry ? "deeper" : "full", reason ? reason : "stable", (unsigned long long)elapsed,
        s->part[0].count, s->part[1].count, s->part[0].rtt_us, s->part[1].rtt_us, (unsigned long long)shift,
        s->limit_us, near_us, s->base_us, h->breaks, bbr_diag_marks(rs->forward.marks).text, rs->lost);
    if (!reason) {
        bbr->diag_rtt.result = "confirmed";
        bbr->probe_rtt_last_done_tb = now;
        *s = (struct bbr_rtt_step){0};
        bbr_exit_probe_rtt(bbr);
        return 1;
    }
    int stable = enough && !dirty && !stale && rtt_shift <= s->limit_us && shift <= rel_tt_limit;
    uint32_t raised = !retry && stable && h->min_us > s->base_us + near_us ? h->min_us : 0;
    *h = (struct bbr_rtt_hold){.step_min_us = raised};
    bbr->passive.hold_min_us = 0;
    bbr->diag_rtt.reason = reason;
    if (retry) {
        s->second = 1;
        s->pct -= 15;
        s->start_tb = 0;
        memset(s->part, 0, sizeof(s->part));
        return probe_step_set(bbr, mss, rs->window_limit);
    }
    bbr->diag_rtt.method = "full";
    *s = (struct bbr_rtt_step){0};
    return 0;
}

static void bbr_check_probe_rtt_done(struct bbr* bbr, uint32_t* cwnd)
{
    uint64_t now = bbr_now(bbr);
    if (!bbr->probe_rtt_hold_deadline_tb) return;
    struct bbr_passive_rtt* p = &bbr->passive;
    struct bbr_rtt_hold* h = &p->hold;
    uint64_t span = h->count ? h->last_us - h->first_us : 0;
    /* Две разные нагрузки дали один повышенный минимум. Для досрочного выхода
     * нужен целиком чистый отрезок полного осушения, без допуска на джиттер. */
    int early = now < bbr->probe_rtt_hold_deadline_tb;
    if (early && (!h->step_min_us || h->breaks || h->count < 3 || span < 80000 ||
        h->max_us - h->min_us > 10000 || passive_delta(h->min_us, h->step_min_us) > passive_base_limit(h->min_us) ||
        h->min_us > bbr->probe_rtt_min_us + passive_base_limit(h->min_us))) return;
    /* При одном DATA в пути на новом длинном маршруте за 200 мс успевает вернуться всего один ACK.
     * Только для проверки роста и без разрывов даём ещё до трёх RTT. Начало hold не сдвигаем. */
    if (!h->breaks && h->count && h->count < 3 && h->min_us > bbr->min_rtt_us &&
        h->min_us - bbr->min_rtt_us > passive_base_limit(bbr->min_rtt_us) &&
        now - bbr->probe_rtt_hold_deadline_tb < 3 * h->min_us / 100) {
        DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[L%u] PROBE_RTT wait for DATA count=%u min_us=%u hold_min_us=%u extra_us=%llu",
            bbr->link_id, h->count, bbr->min_rtt_us, h->min_us, (unsigned long long)(now - bbr->probe_rtt_hold_deadline_tb)*100);
        return;
    }
    int whole = !h->breaks && h->count >= 3 && span >= 40000;
    uint32_t candidate = whole ? h->min_us : h->best_us;
    uint64_t stamp = (whole ? h->tx_us : h->best_tx_us) / 100;
    int valid = candidate && candidate <= p->hold_min_us + passive_base_limit(p->hold_min_us);
    /* При чередовании двух задержек все DATA удержания могут оказаться медленными.
     * Учитываем и быстрый ACK за пределами hold, даже если внутри разброс мал. */
    uint32_t spread = h->max_us ? h->max_us - p->hold_min_us : 0;
    uint32_t excess = candidate > bbr->probe_rtt_min_us ? candidate - bbr->probe_rtt_min_us : 0;
    int noisy = excess > 10000 || (spread > 10000 && excess > passive_base_limit(bbr->probe_rtt_min_us));
    /* У шумной серии небольшой подъём минимума сопоставим с погрешностью выборки.
     * Ограничиваем допуск, чтобы видеть устойчивый рост даже при большом разбросе. */
    uint32_t uncertainty = spread < 4000 ? 0 : spread / 4;
    if (uncertainty > 1200) uncertainty = 1200;
    int uncertain = candidate > bbr->min_rtt_us && candidate - bbr->min_rtt_us <= uncertainty;
    bbr->diag_rtt.result = !valid ? "unconfirmed" : noisy ? "noisy-hold" : uncertain ? "within-jitter" :
        early ? "step-and-hold" : whole ? "hold" : "clean-interval";
    DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[L%u] PROBE_RTT complete now_tb=%llu deadline_tb=%llu min_us=%u probe_min_us=%u "
        "old_anchor_us=%u hold_min_us=%u count=%u span_us=%llu breaks=%u spread_us=%u step_min_us=%u candidate_us=%u "
        "uncertainty_us=%u source=%s",
        bbr->link_id, (unsigned long long)now, (unsigned long long)bbr->probe_rtt_hold_deadline_tb, bbr->min_rtt_us,
        bbr->probe_rtt_min_us, p->anchor_us, p->hold_min_us, h->count, (unsigned long long)span, h->breaks, spread, h->step_min_us, candidate,
        uncertainty, bbr->diag_rtt.result);
    bbr->probe_rtt_last_done_tb = now;
    if (valid && !noisy && !uncertain) {
        p->anchor_us = candidate;
        int expired = now - bbr->min_rtt_stamp_tb > BBR_MIN_RTT_WIN_SEC * 10000ULL;
        if (candidate > bbr->min_rtt_us && (expired || candidate - bbr->min_rtt_us > passive_base_limit(bbr->min_rtt_us))) {
            DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[L%u] min RTT: %u->%u active TX=%llu", bbr->link_id, bbr->min_rtt_us,
                candidate, (unsigned long long)stamp * 100);
            bbr->min_rtt_us = bbr->probe_rtt_min_us = candidate;
            bbr->min_rtt_stamp_tb = bbr->probe_rtt_min_stamp_tb = stamp;
        }
    } else if (h->step_min_us && bbr_forward_ref_us(bbr->min_rtt_us) &&
               bbr->probe_rtt_min_us > bbr->min_rtt_us + passive_base_limit(bbr->min_rtt_us)) {
        /* Ступень показала устойчивый рост, но осушение его не подтвердило.
         * Не позволяем чуть более быстрым ACK отодвигать следующую проверку. */
        DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[L%u] PROBE_RTT unconfirmed growth short_us=%u restore_us=%u next_check_ms=%u",
            bbr->link_id, bbr->probe_rtt_min_us, bbr->min_rtt_us, BBR_PROBE_RTT_WIN_MS);
        bbr->probe_rtt_min_us = bbr->min_rtt_us;
        bbr->probe_rtt_min_stamp_tb = bbr->min_rtt_stamp_tb;
    }
    *cwnd = (uint32_t)(*cwnd > bbr->prior_cwnd ? *cwnd : bbr->prior_cwnd);
    bbr_exit_probe_rtt(bbr);
}

static void bbr_enter_probe_rtt(struct bbr* bbr, uint32_t cwnd, uint32_t mss, uint32_t flight) {
    bbr->startup_queue_us = 0;
    passive_reset(bbr, "active-probe");
    bbr->passive.hold = (struct bbr_rtt_hold){0};
    bbr->passive.hold_min_us = 0;
    if (bbr->diag_reason == BBR_DIAG_PHASE_CHANGE) bbr->diag_reason = BBR_DIAG_RTT_PROBE;
    DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[L%u] PROBE_RTT enter cwnd_B=%u flight_B=%u target_B=%u mss_B=%u",
        bbr->link_id, cwnd, flight, bbr_probe_rtt_cwnd(bbr, mss), mss);
    bbr->mode = BBR_PROBE_RTT;
    bbr_save_cwnd(bbr, cwnd);
    bbr->probe_rtt_hold_deadline_tb = 0;
    bbr->ack_phase = BBR_ACKS_PROBE_STOPPING;
    bbr->next_rtt_delivered = bbr->delivered;
}

/* Обновить RTT-фильтры с наследованием возраста минимума и цикл PROBE_RTT по полным 64-битным часам. */
static void bbr_update_min_rtt(struct bbr* bbr, const struct bbr_rate_sample* rs,
                                uint32_t* cwnd, uint32_t mss, uint32_t inflight_bytes)
{
    uint64_t now = bbr_now(bbr);
    int probe_rtt_expired, min_rtt_expired;

    probe_rtt_expired = now - bbr->probe_rtt_min_stamp_tb > BBR_PROBE_RTT_WIN_MS * 10ULL;
    struct bbr_passive_rtt* p = &bbr->passive;
    if (rs->is_native_udp && p->origin_us) {
        unsigned marks = rs->forward.marks;
        if (rs->lost) passive_reset(bbr, "local-loss");
        else if (marks & BBR_FWD_LOSS) passive_reset(bbr, "peer-loss");
        else if (marks & BBR_FWD_QUEUE) passive_reset(bbr, "peer-queue");
        else if (marks & BBR_FWD_NOISY) passive_reset(bbr, "peer-noisy");
    }
    int due = BBR_PROBE_RTT_MS > 0 && probe_rtt_expired && !bbr->idle_restart && bbr->mode != BBR_PROBE_RTT &&
        (!bbr->probe_rtt_last_done_tb || now - bbr->probe_rtt_last_done_tb > BBR_PROBE_RTT_WIN_MS * 10ULL);
    /* TX минимума обычно раньше конца hold. Пока следующая проверка запрещена,
     * медленный ACK не должен отложить её ещё на 5 с. Более быстрый ACK всегда пригоден. */
    if (rs->is_native_udp && bbr->udp.safe_rate && probe_rtt_expired && !due && bbr->mode != BBR_PROBE_RTT) {
        DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[L%u] PROBE_RTT pending idle=%u last_done_tb=%llu min_stamp_tb=%llu",
            bbr->link_id, bbr->idle_restart, (unsigned long long)bbr->probe_rtt_last_done_tb, (unsigned long long)bbr->probe_rtt_min_stamp_tb);
        probe_rtt_expired = 0;
    }
    int renewed = due && rs->is_native_udp && passive_refresh(bbr, now);
    if (renewed) probe_rtt_expired = 0;
    if (rs->rtt_us > 0 &&
        (rs->rtt_us < bbr->probe_rtt_min_us || probe_rtt_expired)) {
        bbr->probe_rtt_min_us = rs->rtt_us;
        bbr->probe_rtt_min_stamp_tb = now;
    }
    if (bbr->probe_rtt_min_us == 0)
        bbr->probe_rtt_min_us = ~0U;

    min_rtt_expired = now - bbr->min_rtt_stamp_tb > BBR_MIN_RTT_WIN_SEC * 10000ULL;
    /* Шум расширяет допуск сравнения окон, но не разрешает поднять базу до осушения.
     * Небольшую поправку при старении принимаем только по двум подтверждённым парам. */
    if (rs->is_native_udp && bbr->udp.safe_rate && bbr->min_rtt_us != UINT32_MAX && bbr->probe_rtt_min_us > bbr->min_rtt_us)
        min_rtt_expired &= renewed && bbr->probe_rtt_min_us <= p->anchor_us + passive_base_limit(p->anchor_us) &&
            bbr->probe_rtt_min_us - bbr->min_rtt_us <= passive_base_limit(bbr->min_rtt_us);
    if (bbr->probe_rtt_min_us <= bbr->min_rtt_us || min_rtt_expired) {
        if (bbr->min_rtt_us != bbr->probe_rtt_min_us || bbr->min_rtt_stamp_tb != bbr->probe_rtt_min_stamp_tb)
            DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[L%u] min RTT: %u->%u sample_us=%u stamp_tb=%llu->%llu now_tb=%llu expired=%d",
                bbr->link_id, bbr->min_rtt_us, bbr->probe_rtt_min_us, rs->rtt_us,
                (unsigned long long)bbr->min_rtt_stamp_tb, (unsigned long long)bbr->probe_rtt_min_stamp_tb,
                (unsigned long long)now, min_rtt_expired);
        bbr->min_rtt_us = bbr->probe_rtt_min_us;
        bbr->min_rtt_stamp_tb = bbr->probe_rtt_min_stamp_tb;
    }

    if (due && probe_rtt_expired) {
        probe_step_start(bbr, rs, mss);
        bbr_enter_probe_rtt(bbr, *cwnd, mss, inflight_bytes);
    }

    if (bbr->mode == BBR_PROBE_RTT && (!bbr->rtt_step.rate || !probe_step_check(bbr, rs, mss, inflight_bytes))) {
        uint32_t target = bbr_probe_rtt_cwnd(bbr, mss);
        if (rs->is_native_udp && rs->window_limit) {
            uint32_t bw = bbr_bw(bbr), pacing = bw ? bbr_bw_to_pacing_rate(bw, BBR_UNIT) : 0;
            if (bbr->udp.safe_rate) pacing = bbr->udp.draining ? bbr->udp.drain_rate : bbr->udp.safe_rate;
            target = bbr_udp_tx_limits(bbr, target, pacing, mss, rs->window_limit).flight_limit_bytes;
        }
        if (!bbr->probe_rtt_hold_deadline_tb && inflight_bytes <= target) {
            bbr->probe_rtt_hold_deadline_tb = now + BBR_PROBE_RTT_MS * 10ULL;
            bbr->probe_rtt_round_done = 0;
            bbr->next_rtt_delivered = bbr->delivered;
            DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[L%u] PROBE_RTT drained inflight=%u target=%u hold_ms=%u deadline_tb=%llu",
                bbr->link_id, inflight_bytes, target, BBR_PROBE_RTT_MS,
                (unsigned long long)bbr->probe_rtt_hold_deadline_tb);
        } else if (bbr->probe_rtt_hold_deadline_tb) {
            if (bbr->round_start)
                bbr->probe_rtt_round_done = 1;
            if (bbr->probe_rtt_round_done)
                bbr_check_probe_rtt_done(bbr, cwnd);
        }
    }
    if (rs->delivered > 0)
        bbr->idle_restart = 0;
}

static void bbr_reset_startup_mode(struct bbr* bbr)
{
    bbr->mode = BBR_STARTUP;
}

static void bbr_update_gains(struct bbr* bbr)
{
    switch (bbr->mode) {
    case BBR_STARTUP:
        bbr->pacing_gain = BBR_STARTUP_PACING_GAIN;
        bbr->cwnd_gain = BBR_STARTUP_CWND_GAIN;
        break;
    case BBR_DRAIN:
        bbr->pacing_gain = BBR_DRAIN_GAIN;
        bbr->cwnd_gain = BBR_STARTUP_CWND_GAIN;
        break;
    case BBR_PROBE_BW:
        bbr->pacing_gain = bbr_pacing_gain[bbr->cycle_idx];
        bbr->cwnd_gain = BBR_CWND_GAIN;
        break;
    case BBR_PROBE_RTT:
        bbr->pacing_gain = BBR_UNIT;
        bbr->cwnd_gain = BBR_UNIT;
        break;
    default:
        break;
    }
}

static void bbr_update_congestion_signals(struct bbr* bbr, const struct bbr_rate_sample* rs,
                                           uint32_t sample_bw, uint32_t cwnd)
{
    if (rs->is_native_udp && bbr->udp.safe_rate && bbr->mode != BBR_STARTUP) return;
    uint32_t bw;
    if (rs->interval_us <= 0 || !rs->acked_bytes)
        return;
    bw = sample_bw;
    if (!rs->is_app_limited || bw >= bbr_max_bw(bbr))
        bbr_take_max_bw_sample(bbr, bw);
    bbr->loss_in_round |= (rs->lost > 0);
    if (!bbr->loss_round_start)
        return;
    bbr_adapt_lower_bounds(bbr, cwnd);
    bbr->loss_in_round = 0;
    bbr->diag_round_sources = 0;
}

static void bbr_update_ack_aggregation(struct bbr* bbr, const struct bbr_rate_sample* rs,
                                         uint32_t cwnd, uint32_t mss)
{
    uint32_t epoch_us, expected_acked, extra_acked;
    uint32_t extra_acked_win_rtts_thresh = BBR_EXTRA_ACKED_WIN_RTTS;
    uint64_t now_us;
    (void)mss;

    if (rs->acked_bytes <= 0 || rs->interval_us <= 0)
        return;

    if (bbr->round_start) {
        bbr->extra_acked_win_rtts = (uint8_t)(bbr->extra_acked_win_rtts + 1 < 0x1F ?
                                              bbr->extra_acked_win_rtts + 1 : 0x1F);
        if (!bbr->full_bw_reached)
            extra_acked_win_rtts_thresh = 1;
        if (bbr->extra_acked_win_rtts >= extra_acked_win_rtts_thresh) {
            bbr->extra_acked_win_rtts = 0;
            bbr->extra_acked_win_idx = bbr->extra_acked_win_idx ? 0 : 1;
            bbr->extra_acked[bbr->extra_acked_win_idx] = 0;
        }
    }

    now_us = bbr_now(bbr) * 100ULL;
    if (now_us > bbr->ack_epoch_mstamp_tb * 100ULL)
        epoch_us = (uint32_t)(now_us - bbr->ack_epoch_mstamp_tb * 100ULL);
    else
        epoch_us = 0;
    expected_acked = bbr_data_bytes(bbr, (uint64_t)bbr_bw(bbr) * epoch_us / BW_UNIT, mss);

    if (bbr->ack_epoch_acked <= expected_acked ||
        (bbr->ack_epoch_acked + rs->acked_bytes >= BBR_ACK_EPOCH_ACKED_RESET_THRESH)) {
        bbr->ack_epoch_acked = 0;
        bbr->ack_epoch_mstamp_tb = bbr_now(bbr);
        expected_acked = 0;
    }

    bbr->ack_epoch_acked = (uint32_t)(bbr->ack_epoch_acked + rs->acked_bytes < 0xFFFFF ?
                                      bbr->ack_epoch_acked + rs->acked_bytes : 0xFFFFF);
    extra_acked = bbr->ack_epoch_acked - expected_acked;
    extra_acked = (uint32_t)(extra_acked < cwnd ? extra_acked : cwnd);
    if (extra_acked > bbr->extra_acked[bbr->extra_acked_win_idx])
        bbr->extra_acked[bbr->extra_acked_win_idx] = extra_acked;
}

static void bbr_set_pacing_rate(struct bbr* bbr, uint32_t bw, int gain, uint32_t* pacing_rate_out)
{
    if (!bw) return; // Без измерения полосы сохраняем текущую скорость.
    uint32_t rate = bbr_bw_to_pacing_rate(bw, gain);

    if (bbr->full_bw_reached || rate > *pacing_rate_out)
        *pacing_rate_out = rate;
}

static void bbr_set_cwnd(struct bbr* bbr, const struct bbr_rate_sample* rs,
                          uint32_t acked, uint32_t bw, int gain,
                          uint32_t mss, uint32_t* cwnd)
{
    uint32_t target_cwnd = 0;
    uint32_t local_cwnd = *cwnd;

    (void)rs;
    if (!acked)
        goto done;

    uint64_t target = (uint64_t)bbr_bdp(bbr, bw, gain, mss) + bbr_ack_aggregation_cwnd(bbr, mss);
    target_cwnd = target > UINT32_MAX ? UINT32_MAX : (uint32_t)target;
    target_cwnd = bbr_quantization_budget(bbr, target_cwnd, mss);
    bbr->cwnd_snapshot.target = target_cwnd;
    uint64_t grown = (uint64_t)local_cwnd + acked;

    bbr->try_fast_path = 0;
    if (bbr->full_bw_reached) {
        local_cwnd = grown > UINT32_MAX ? UINT32_MAX : (uint32_t)grown;
        if (local_cwnd >= target_cwnd) {
            local_cwnd = target_cwnd;
            bbr->try_fast_path = 1;
        }
    } else if (local_cwnd < target_cwnd || local_cwnd < 2 * (uint32_t)bbr->init_cwnd * mss) {
        local_cwnd = grown > UINT32_MAX ? UINT32_MAX : (uint32_t)grown;
    } else {
        bbr->try_fast_path = 1;
    }

    local_cwnd = (uint32_t)(local_cwnd > BBR_CWND_MIN_TARGET * mss ?
                            local_cwnd : BBR_CWND_MIN_TARGET * mss);
done:
    *cwnd = local_cwnd;
    if (bbr->mode == BBR_PROBE_RTT) {
        uint32_t pr_cwnd = bbr_probe_rtt_cwnd(bbr, mss);
        *cwnd = (uint32_t)(*cwnd < pr_cwnd ? *cwnd : pr_cwnd);
    }
}

static void bbr_bound_cwnd_for_inflight_model(struct bbr* bbr, uint32_t* cwnd, uint32_t mss)
{
    uint32_t cap = ~0U;

    if (!bbr->initialized)
        return;

    if (bbr->mode == BBR_PROBE_BW && bbr->cycle_idx != BBR_BW_PROBE_CRUISE)
        cap = bbr->inflight_hi;
    else if (bbr->mode == BBR_PROBE_RTT ||
             (bbr->mode == BBR_PROBE_BW && bbr->cycle_idx == BBR_BW_PROBE_CRUISE))
        cap = bbr_inflight_with_headroom(bbr);

    cap = (uint32_t)(cap < bbr->inflight_lo ? cap : bbr->inflight_lo);
    cap = (uint32_t)(cap > BBR_CWND_MIN_TARGET * mss ? cap : BBR_CWND_MIN_TARGET * mss);
    bbr->cwnd_snapshot.model_cap = cap;
    *cwnd = (uint32_t)(cap < *cwnd ? cap : *cwnd);
}

static int bbr_run_fast_path(struct bbr* bbr, int* update_model,
                             const struct bbr_rate_sample* rs, uint32_t sample_bw,
                             uint32_t mss, uint32_t inflight_bytes,
                             int is_cwnd_limited, uint32_t* cwnd)
{
    uint32_t prev_min_rtt_us;
    uint8_t prev_mode;

    if (bbr->try_fast_path && rs->is_app_limited &&
        sample_bw < bbr_max_bw(bbr) && !bbr->loss_in_round) {
        prev_mode = bbr->mode;
        prev_min_rtt_us = bbr->min_rtt_us;
        bbr_check_drain(bbr, rs, sample_bw, mss, inflight_bytes);
        bbr_update_cycle_phase(bbr, rs, sample_bw, mss, inflight_bytes,
                               is_cwnd_limited, *cwnd);
        bbr_update_min_rtt(bbr, rs, cwnd, mss, inflight_bytes);

        if (bbr->mode == prev_mode &&
            bbr->min_rtt_us == prev_min_rtt_us &&
            bbr->try_fast_path)
            return 1;
        *update_model = 0;
    }
    return 0;
}

/* Скорость приёма физических DATA в Б/с. Насыщение выполняется до умножения. */
static uint32_t delivery_rate(uint64_t bytes, uint32_t elapsed_us) {
    if (bytes > (uint64_t)UINT32_MAX * elapsed_us / 1000000) return UINT32_MAX;
    return (uint32_t)(bytes * 1000000 / elapsed_us);
}

static int compare_i64(const void* a, const void* b) {
    int64_t x = *(const int64_t*)a, y = *(const int64_t*)b;
    return (x > y) - (x < y);
}

/* Соседние интервалы доставки имеют общую границу. Пропущенный интервал разрывает пару. */
static void delivery_filter_stats(struct bbr_delivery_filter* f, const struct bbr_delivery_point* end) {
    enum { BLOCK_US = 100000 };
    int64_t offsets[BBR_RX_FILTER_POINTS], variation[BBR_RX_HISTORY_US / BLOCK_US];
    unsigned n = 0, m = 0, i = f->next;
    const struct bbr_delivery_point* right = end;
    uint32_t previous = 0;
    for (unsigned k = 0; k < f->count; k++) {
        i = (i + BBR_RX_FILTER_POINTS - 1) % BBR_RX_FILTER_POINTS;
        const struct bbr_delivery_point* p = &f->points[i];
        uint64_t age = end->time_us - p->time_us;
        if (age > BBR_RX_HISTORY_US) break;
        if (age <= 1000000) offsets[n++] = p->rel_tt_us;
        uint64_t dt = right->time_us - p->time_us;
        if (dt < BLOCK_US) continue;
        uint32_t rate = dt <= 2 * BLOCK_US ? delivery_rate(right->bytes - p->bytes, (uint32_t)dt) : 0;
        if (rate && previous) {
            uint32_t high = rate > previous ? rate : previous, low = rate < previous ? rate : previous;
            variation[m++] = (uint64_t)(high - low) * 1000 / high;
        }
        right = p; previous = rate;
    }
    f->spread_count = (uint8_t)n; f->spread_us = 0;
    if (n >= 5) {
        qsort(offsets, n, sizeof(*offsets), compare_i64);
        uint64_t spread = (uint64_t)offsets[(9 * n - 1) / 10] - (uint64_t)offsets[(n - 1) / 10];
        f->spread_us = spread > UINT32_MAX ? UINT32_MAX : (uint32_t)spread;
    }
    // Без трёх сравнений темпа короткое окно разрешаем только при малом разбросе
    // хотя бы пяти точек relTT. 2 мс соответствуют 5% минимального окна в 40 мс.
    f->variation_count = (uint8_t)m;
    f->variation_pm = n >= 5 && f->spread_us <= 2000 ? 0 : 1000;
    if (m >= 3) {
        qsort(variation, m, sizeof(*variation), compare_i64);
        // На полной истории P85 отсекает два соседних перепада вокруг одиночной смены темпа.
        f->variation_pm = (uint32_t)variation[(85 * m - 1) / 100];
    }
    f->stats_us = end->time_us;
}

/* ACK может повторить точку RX или прийти с опозданием. Только новые байты и время двигают фильтр.
 * Измерения через простой приложения или осушение для PROBE_RTT не объединяем. */
uint32_t bbr_delivery_observe(struct bbr* bbr, const struct bbr_rate_sample* rs) {
    struct bbr_delivery_filter* f = &bbr->delivery_filter;
    uint64_t at = rs->rx_point.time_us, bytes = rs->rx_point.bytes;
    if (!rs->data_pending || rs->is_app_limited || bbr->mode == BBR_PROBE_RTT) {
        if (f->count) *f = (struct bbr_delivery_filter){0};
        return 0;
    }
    if (!at || !bytes || at <= f->seen_us || bytes <= f->seen_bytes) return 0;
    if (f->seen_us && at - f->seen_us > BBR_RX_HISTORY_US) *f = (struct bbr_delivery_filter){0};
    f->seen_us = at; f->seen_bytes = bytes; f->ordinal++;
    unsigned last = (f->next + BBR_RX_FILTER_POINTS - 1) % BBR_RX_FILTER_POINTS;
    if (f->count && at - f->points[last].time_us < BBR_RX_SAMPLE_US) return f->rate;
    struct bbr_delivery_point* end = &f->points[f->next];
    *end = (struct bbr_delivery_point){at, bytes, rs->rel_tt_us, f->ordinal};
    f->next = (f->next + 1) % BBR_RX_FILTER_POINTS;
    if (f->count < BBR_RX_FILTER_POINTS) f->count++;
    if (!f->stats_us || at - f->stats_us >= 100000) delivery_filter_stats(f, end);
    int startup = bbr->mode == BBR_STARTUP;
    if (f->startup && !startup) f->cruise_floor_us = f->left_us;
    f->startup = startup;
    uint64_t window = (startup ? 4ULL : 8ULL) * f->spread_us;
    uint32_t variation = (startup ? 1000u : 4000u) * f->variation_pm;
    uint32_t ceiling = startup ? 400000 : 1000000;
    if (window < variation) window = variation;
    f->window_us = window > ceiling ? ceiling : window < 40000 ? 40000 : (uint32_t)window;
    // Если требуемое окно выросло после первой публикации, наращиваем его по фактической истории.
    int filling = f->rate && f->count < BBR_RX_FILTER_POINTS;
    f->rate = f->span_us = 0;
    unsigned i = (f->next + BBR_RX_FILTER_POINTS - 1) % BBR_RX_FILTER_POINTS;
    for (unsigned k = 1; k < f->count; k++) {
        i = (i + BBR_RX_FILTER_POINTS - 1) % BBR_RX_FILTER_POINTS;
        const struct bbr_delivery_point* p = &f->points[i];
        uint64_t dt = at - p->time_us;
        if (dt > BBR_RX_HISTORY_US || p->time_us < f->cruise_floor_us) break;
        if (end->ordinal - p->ordinal < 4) continue;
        if (dt >= f->window_us || p->time_us == f->cruise_floor_us || (filling && k + 1 == f->count)) {
            f->left_us = p->time_us; f->span_us = (uint32_t)dt;
            f->rate = delivery_rate(bytes - p->bytes, f->span_us);
            break;
        }
    }
    DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[L%u] UDP delivery mode=%s RX_Bps=%u raw_Bps=%u window_us=%u span_us=%u J_us=%u D_pm=%u",
        bbr->link_id, startup ? "startup" : "cruise", f->rate, rs->forward_rate, f->window_us, f->span_us, f->spread_us, f->variation_pm);
    return f->rate;
}

void bbr_init(struct bbr* bbr)
{
    if (bbr->initialized) {
        struct bbr_diag_event event = {.at_tb = bbr_now(bbr), .probe = bbr->diag_probe,
            .from = bbr_diagnostic_phase(bbr), .to = BBR_DIAG_STARTUP, .reason = BBR_DIAG_RESET,
            .hi_before = bbr->inflight_hi, .hi_after = UINT32_MAX, .lo_before = bbr->inflight_lo, .lo_after = UINT32_MAX,
            .cwnd_before = bbr->cwnd_snapshot.output};
        bbr_diag_store(bbr, &event);
    }
    bbr->diag_probe = (struct bbr_probe_diag){0};
    bbr->udp = (struct bbr_udp_probe){0};
    bbr->diag_rtt = (struct bbr_rtt_diag){0};
    bbr->diag_startup_slack_us = bbr->diag_startup_deferred = 0;
    bbr->delivery_filter = (struct bbr_delivery_filter){0};
    bbr->passive = (struct bbr_passive_rtt){0};
    bbr->rtt_step = (struct bbr_rtt_step){0};
    bbr->diag_wait = NULL; bbr->diag_value = bbr->diag_limit = 0;
    bbr->diag_forward_rate_reason = NULL;
    bbr->diag_reason = bbr->diag_signal_sources = 0;
    bbr->initialized = 1;
    bbr->init_cwnd = BBR_CWND_MIN_TARGET;
    bbr->prior_cwnd = 0;
    bbr->startup_queue_budget_us = BBR_STARTUP_QUEUE_BUDGET_US;
    bbr->cwnd_snapshot = (struct bbr_cwnd_snapshot){0};
    bbr->startup_rtt_min_us = UINT32_MAX;
    bbr->startup_queue_us = 0;
    bbr->startup_peak_us = bbr->startup_drop_us = 0;
    bbr->delivered = 0;
    bbr->next_rtt_delivered = 0;

    bbr->probe_rtt_hold_deadline_tb = 0;
    bbr->probe_rtt_last_done_tb = 0;
    bbr->probe_rtt_round_done = 0;
    bbr->probe_rtt_min_us = ~0U;
    bbr->probe_rtt_min_stamp_tb = bbr_now(bbr);
    bbr->min_rtt_us = ~0U;
    bbr->min_rtt_stamp_tb = bbr_now(bbr);

    bbr->bootstrap_active = 0;

    bbr->round_start = 0;
    bbr->idle_restart = 0;
    bbr->full_bw_reached = 0;
    bbr->full_bw = 0;
    bbr->full_bw_cnt = 0;
    bbr->full_bw_now = 0;
    bbr->cycle_mstamp_tb = 0;
    bbr->cycle_idx = 0;

    bbr_reset_startup_mode(bbr);

    bbr->ack_epoch_mstamp_tb = bbr_now(bbr);
    bbr->ack_epoch_acked = 0;
    bbr->extra_acked_win_rtts = 0;
    bbr->extra_acked_win_idx = 0;
    bbr->extra_acked[0] = 0;
    bbr->extra_acked[1] = 0;

    bbr->try_fast_path = 0;
    bbr->loss_round_delivered = 1;
    bbr->loss_round_start = 0;
    bbr->loss_events_in_round = 0;
    bbr_reset_congestion_signals(bbr);
    bbr->bw_lo = ~0U;
    bbr->bw_hi[0] = 0;
    bbr->bw_hi[1] = 0;
    bbr->inflight_lo = ~0U;
    bbr->inflight_hi = ~0U;
    bbr_reset_full_bw(bbr);
    bbr->bw_probe_up_cnt = ~0U;
    bbr->bw_probe_up_acks = 0;
    bbr->bw_probe_up_rounds = 0;
    bbr->probe_wait_us = 0;
    bbr->stopped_risky_probe = 0;
    bbr->ack_phase = BBR_ACKS_INIT;
    bbr->rounds_since_probe = 0;
    bbr->bw_probe_samples = 0;
    bbr->prev_probe_too_high = 0;
    bbr->on_cwnd_update = NULL;
    bbr->cwnd_update_ctx = NULL;
}

void bbr_start_bootstrap(struct bbr* bbr, uint32_t udp_mss, uint32_t* cwnd_out, uint32_t* pacing_rate_out) {
    bbr->bootstrap_limited_tb = 0; bbr->bootstrap_pair_granted = 0;
    bbr->startup_peak_us = bbr->startup_drop_us = 0;
    bbr->diag_startup_slack_us = bbr->diag_startup_deferred = 0;
    bbr->bootstrap_active = 1;
    *cwnd_out = udp_mss ? BBR_UDP_BOOTSTRAP_MSS * udp_mss : BBR_BOOTSTRAP_CWND_BYTES;
    *pacing_rate_out = BBR_BOOTSTRAP_BYTES_PER_SEC;
}

/* Пока окно не заполнено, даже ACK служебного DATA даёт RTT, но интервал доставки ещё не характеризует полосу. */
static int bbr_hold_bootstrap(struct bbr* bbr, const struct bbr_rate_sample* rs, uint32_t bw, uint32_t mss,
                              int limited, uint32_t* cwnd) {
    uint64_t now = bbr_now(bbr);
    int initial = bbr->min_rtt_us == UINT32_MAX;
    if (rs->rtt_us && rs->rtt_us != UINT32_MAX && (initial || (rs->is_native_udp &&
        (rs->rtt_us < bbr->min_rtt_us || now - bbr->min_rtt_stamp_tb > BBR_MIN_RTT_WIN_SEC * 10000ULL)))) {
        if (!initial) DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[L%u] bootstrap RTT refreshed %u->%u us", bbr->link_id, bbr->min_rtt_us, rs->rtt_us);
        bbr->min_rtt_us = bbr->probe_rtt_min_us = rs->rtt_us;
        bbr->min_rtt_stamp_tb = bbr->probe_rtt_min_stamp_tb = now;
        if (!rs->is_native_udp) {
            uint64_t bdp = bbr_data_bytes(bbr, ((uint64_t)BBR_BOOTSTRAP_BYTES_PER_SEC * rs->rtt_us + 999999) / 1000000, mss);
            uint32_t min_cwnd = BBR_CWND_MIN_TARGET * mss;
            *cwnd = bdp > UINT32_MAX ? UINT32_MAX : bdp < min_cwnd ? min_cwnd : (uint32_t)bdp;
            bbr->cwnd_snapshot.target = *cwnd;
            return 1;
        }
    }
    if (rs->is_native_udp) {
        *cwnd = BBR_UDP_BOOTSTRAP_MSS * mss;
        if (!rs->bootstrap_rate) {
            /* Все шесть DATA могут идти с интервалом приложения даже после заполнения окна.
             * Один дополнительный слот в момент ACK позволяет измерить два соседних DATA в следующем рейсе. */
            if (rs->lost || (rs->forward.marks & (BBR_FWD_QUEUE | BBR_FWD_LOSS | BBR_FWD_NOISY)) ||
                !rs->data_pending || rs->is_app_limited || !limited || !rs->acked_bytes || !rs->rtt_us || !rs->interval_us ||
                rs->rtt_us > (uint64_t)bbr->min_rtt_us + bbr->startup_queue_budget_us) bbr->bootstrap_limited_tb = 0;
            else if (!bbr->bootstrap_limited_tb) bbr->bootstrap_limited_tb = now;
            else if (!bbr->bootstrap_pair_granted && (now - bbr->bootstrap_limited_tb) * 100 >= bbr->min_rtt_us &&
                rs->bootstrap_rx_pair.tx_us && (uint64_t)*cwnd + mss <= rs->window_limit) {
                *cwnd += mss; bbr->bootstrap_pair_granted = 1;
                DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[L%u] UDP bootstrap pair credit cwnd=%u RTT_us=%u TX_gap_us=%llu",
                    bbr->link_id, *cwnd, rs->rtt_us, (unsigned long long)rs->bootstrap_rx_pair.tx_us);
            }
            return 1;
        }
        if (bbr->min_rtt_us == UINT32_MAX || !rs->rtt_us || !rs->acked_bytes || !rs->interval_us) return 1;
        if (rs->rtt_us <= (uint64_t)bbr->min_rtt_us + bbr->startup_queue_budget_us) {
            uint64_t bdp = bbr_data_bytes(bbr, (uint64_t)rs->bootstrap_rate * bbr->min_rtt_us / 1000000, mss);
            if (bdp > *cwnd) *cwnd = bdp > UINT32_MAX ? UINT32_MAX : (uint32_t)bdp;
        }
        DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[L%u] UDP bootstrap seed RTT_us=%u minRTT_us=%u RX_Bps=%u model_cwnd=%u",
            bbr->link_id, rs->rtt_us, bbr->min_rtt_us, rs->bootstrap_rate, *cwnd);
    } else if (initial || !bw || !rs->acked_bytes || rs->tx_in_flight < *cwnd / 2) return 1;
    bbr->bootstrap_active = 0;
    bbr_tx_start(bbr); // После долгого простоя не начинать обучение с принудительного PROBE_RTT.
    return 0;
}

#define BBR_FORWARD_MIN_PERIOD_US 10000u

uint32_t bbr_forward_period_us(uint32_t rtt_us) {
    uint32_t period = rtt_us / 4;
    return period < BBR_FORWARD_MIN_PERIOD_US ? BBR_FORWARD_MIN_PERIOD_US : period > 50000 ? 50000 : period;
}

uint32_t bbr_forward_queue_scale_us(uint32_t rtt_us, int multiple_data) {
    /* Только для порогов очереди. При нескольких DATA минимум окна наблюдается не чаще одного раза за 10 мс. */
    uint32_t minimum = 4 * BBR_FORWARD_MIN_PERIOD_US;
    return multiple_data && rtt_us < minimum ? minimum : rtt_us;
}

struct bbr_forward_thresholds bbr_forward_thresholds(uint32_t rtt_us, uint32_t scale_us, uint32_t jitter_us) {
    uint32_t clear = scale_us / 20;
    /* Шум над 10% измеренного RTT должен уместиться в 15% масштаба. Поправка за период фильтра сама по себе не является шумом. */
    uint32_t jitter_limit = ((uint64_t)scale_us * 15 / 100 - rtt_us / 10) / 2;
    if (scale_us > rtt_us) clear += jitter_us < clear / 2 ? jitter_us : clear / 2;
    return (struct bbr_forward_thresholds){.clear_us = clear, .jitter_limit_us = jitter_limit};
}

static uint32_t udp_queue_scale_us(const struct bbr_udp_probe* p, uint32_t ref_us, const struct bbr_forward_sample* sample) {
    return bbr_forward_queue_scale_us(ref_us, !p->paced_recovery && sample->multiple_data);
}

/* BDP в байтах по неизменной на время пробы базовой задержке. */
static uint32_t udp_bdp(const struct bbr* bbr, uint32_t rate, uint32_t rtt, uint32_t mss) {
    uint64_t bytes = bbr_data_bytes(bbr, (uint64_t)rate * rtt / 1000000, mss);
    uint32_t minimum = BBR_CWND_MIN_TARGET * mss;
    return bytes > UINT32_MAX ? UINT32_MAX : bytes < minimum ? minimum : (uint32_t)bytes;
}

/* Ниже минимума pacing доставка ограничена числом целых фрагментов за оборот ACK. */
static uint32_t udp_delivery_target(const struct bbr* bbr, const struct bbr_rate_sample* rs,
                                    uint32_t cwnd, uint32_t pacing, uint32_t mss) {
    if (bbr->udp.paced_recovery || pacing >= BBR_UDP_MIN_BYTES_PER_SEC || !mss) return pacing;
    uint32_t flight = bbr_udp_tx_limits(bbr, cwnd, pacing, mss, rs->window_limit).flight_limit_bytes;
    uint32_t round_us = rs->data_to_ack_us > bbr->min_rtt_us ? rs->data_to_ack_us : bbr->min_rtt_us;
    uint64_t rate = (uint64_t)(flight / mss) * (mss + bbr->line_overhead) * 1000000 / round_us;
    return rate && rate < pacing ? (uint32_t)rate : pacing;
}

/* Дискретность шейпера и очередь шифрования оставляют зазор и на незагруженном пути. */
static uint32_t udp_min_delivery(const struct bbr* bbr, const struct bbr_rate_sample* rs,
                                 uint32_t cwnd, uint32_t pacing, uint32_t mss) {
    return (uint32_t)(((uint64_t)udp_delivery_target(bbr, rs, cwnd, pacing, mss) * 85 + 99) / 100);
}

static const uint8_t udp_probe_steps[] = {1, 2, 4, 6, 8};
#define BBR_UDP_PROBE_DEFAULT_MAX_PCT 16u
#define BBR_UDP_PROBE_DEFAULT_BUDGET_PCT 50u
#define BBR_UDP_PROBE_MIN_BUDGET_US 2000u // Расчётный запас на DATA и дискретность меток при коротком RTT.
#define BBR_UDP_PROBE_REPEAT_MAX_TB 150000u // Предельный интервал между повторяемыми пробами, 15 с.

/* Учитывать одну отмену на пробу. Сравниваем с первым RX серии, чтобы медленный дрейф не выглядел постоянной полосой. */
static void udp_note_queue_probe(struct bbr* bbr, const struct bbr_rate_sample* rs) {
    struct bbr_udp_probe* p = &bbr->udp;
    if (!p->deadline_tb) return;
    uint32_t rx = rs->forward_rate;
    if (p->paced_recovery || p->safe_rate < BBR_UDP_MIN_BYTES_PER_SEC || rs->rx_source != BBR_RX_FLIGHT ||
        !rs->data_pending || rs->is_app_limited || rs->lost || rs->forward_sent_tb < p->started_tb || !rs->forward.multiple_data ||
        (rs->forward.marks & (BBR_FWD_VALID | BBR_FWD_LOSS | BBR_FWD_NOISY)) != BBR_FWD_VALID ||
        !rx || (uint64_t)rx * 100 < (uint64_t)p->safe_rate * 85) {
        DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[L%u] UDP queue excluded from repeated probes safe_Bps=%u RX_Bps=%u source=%s paced=%u"
            " pending=%u app_limited=%u lost_B=%d marks=%s multiple_data=%u report_predates_probe=%u",
            bbr->link_id, p->safe_rate, rx, bbr_rx_source_name(rs), p->paced_recovery, rs->data_pending, rs->is_app_limited, rs->lost,
            bbr_diag_marks(rs->forward.marks).text, rs->forward.multiple_data, (unsigned)(rs->forward_sent_tb < p->started_tb));
        p->repeat_rx_Bps = 0;
        return;
    }
    uint32_t diff = rx > p->repeat_rx_Bps ? rx - p->repeat_rx_Bps : p->repeat_rx_Bps - rx;
    if (!p->repeat_rx_Bps || diff > p->repeat_rx_Bps / 20) {
        DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[L%u] UDP first probe queue at delivery rate safe_Bps=%u previous_RX_Bps=%u RX_Bps=%u",
            bbr->link_id, p->safe_rate, p->repeat_rx_Bps, rx);
        p->repeat_rx_Bps = rx;
        p->repeat_interval_tb = 0;
        return;
    }
    uint32_t interval = p->repeat_interval_tb ? 2 * p->repeat_interval_tb : p->baseline_us / 25; // Начинаем с четырёх RTT.
    p->repeat_interval_tb = interval < BBR_UDP_PROBE_REPEAT_MAX_TB ? interval : BBR_UDP_PROBE_REPEAT_MAX_TB;
    DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[L%u] UDP repeated probe queue safe_Bps=%u first_RX_Bps=%u RX_Bps=%u interval_us=%u",
        bbr->link_id, p->safe_rate, p->repeat_rx_Bps, rx, p->repeat_interval_tb * 100);
}

static void udp_end_step(struct bbr* bbr, uint8_t reason, uint32_t rx_rate, uint8_t max_pct) {
    struct bbr_udp_probe* p = &bbr->udp;
    if (p->deadline_tb)
        DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[L%u] UDP probe result=%s requested_pct=%u step_Bps=%u step_cwnd=%u "
            "safe_Bps=%u safe_cwnd=%u RX_Bps=%u elapsed_us=%llu",
            bbr->link_id, bbr_diag_reason_name(reason), p->step_pct, p->step_rate, p->step_cwnd, p->safe_rate, p->safe_cwnd, rx_rate,
            (unsigned long long)((bbr_now(bbr) - p->started_tb) * 100));
    if (p->deadline_tb && reason != BBR_DIAG_FORWARD_QUEUE && reason != BBR_DIAG_PROBE_QUEUE_GUARD) p->repeat_rx_Bps = 0;
    if (reason != BBR_DIAG_PROBE_ACCEPTED) p->step_rank = 0;
    else if (p->step_pct < max_pct && p->step_rank < sizeof(udp_probe_steps)) p->step_rank++;
    p->deadline_tb = p->confirm_tb = p->feedback_after_tb = p->ramp_end_tb = 0;
    p->extended_horizon = p->small_pacing_step = 0;
}

static void udp_probe_limits(struct bbr* bbr, uint64_t now, uint32_t* cwnd, uint32_t* pacing) {
    struct bbr_udp_probe* p = &bbr->udp;
    *cwnd = p->safe_cwnd; *pacing = p->safe_rate;
    if (!p->deadline_tb) return;
    uint32_t gain = BW_UNIT;
    if (p->ramp_end_tb) {
        if (now < p->ramp_end_tb) {
            gain = (uint32_t)((now - p->started_tb) * BW_UNIT / (p->ramp_end_tb - p->started_tb));
            if (p->shape == BBR_UDP_PROBE_EASE_OUT) gain = (uint32_t)(2 * gain - (uint64_t)gain * gain / BW_UNIT);
        } else {
            /* Цель применяется на этом ACK. Окна реакции считаются от факта, жёсткий дедлайн не двигается. */
            uint64_t late = now - p->ramp_end_tb;
            p->feedback_after_tb += late; p->confirm_tb += late; p->ramp_end_tb = 0;
            DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[L%u] UDP probe ramp reached shape=%s pacing_Bps=%u cwnd_B=%u "
                "hold_us=%llu late_us=%llu left_us=%llu", bbr->link_id, probe_shape_name(p->shape), p->step_rate, p->step_cwnd,
                (unsigned long long)((p->confirm_tb - now) * 100), (unsigned long long)(late * 100),
                (unsigned long long)((p->deadline_tb - now) * 100));
        }
    }
    *pacing += (uint32_t)((uint64_t)(p->step_rate - p->safe_rate) * gain / BW_UNIT);
    *cwnd += (uint32_t)((uint64_t)(p->step_cwnd - p->safe_cwnd) * gain / BW_UNIT);
}

/* Выдаём не больше одного неподтверждённого шага. При задержке ACK возвращаем прежние пределы. */
int bbr_udp_probe_expire(struct bbr* bbr, uint32_t* cwnd, uint32_t* pace) {
    struct bbr_udp_probe* p = &bbr->udp;
    if (!p->deadline_tb) return 0;
    struct bbr_diag_event event = {.at_tb = bbr_now(bbr), .probe = bbr->diag_probe,
        .from = BBR_DIAG_CRUISE_PROBE, .to = BBR_DIAG_CRUISE, .reason = BBR_DIAG_FEEDBACK_TIMEOUT,
        .hi_before = bbr->inflight_hi, .hi_after = bbr->inflight_hi, .lo_before = bbr->inflight_lo, .lo_after = bbr->inflight_lo,
        .cwnd_before = p->step_cwnd, .cwnd_after = p->safe_cwnd};
    bbr_diag_store(bbr, &event);
    bbr->diag_probe = (struct bbr_probe_diag){0};
    udp_end_step(bbr, BBR_DIAG_FEEDBACK_TIMEOUT, 0, 0);
    p->next_tb = event.at_tb + p->baseline_us / 100;
    *cwnd = p->safe_cwnd; *pace = p->safe_rate;
    return 1;
}

static void udp_retreat(struct bbr* bbr, uint32_t rate, uint32_t mss) {
    struct bbr_udp_probe* p = &bbr->udp;
    if (rate != p->safe_rate) p->repeat_rx_Bps = 0;
    uint32_t bound = (uint32_t)((uint64_t)p->safe_cwnd * rate / p->safe_rate);
    if (bound < BBR_CWND_MIN_TARGET * mss) bound = BBR_CWND_MIN_TARGET * mss;
    if (bound < p->safe_cwnd) p->safe_cwnd = bound;
    p->safe_rate = rate;
    bbr->inflight_hi = p->safe_cwnd;
    bbr->bw_hi[0] = (uint32_t)((uint64_t)rate * BW_UNIT / 1000000); bbr->bw_hi[1] = 0;
}

/* Устойчивая очередь и низкий RX до осушения показывают, что даже минимум pacing выше полосы пути. */
static int udp_rebase_below_floor(struct bbr* bbr, const struct bbr_rate_sample* rs, uint32_t mss) {
    struct bbr_udp_probe* p = &bbr->udp;
    unsigned evidence = BBR_FWD_VALID | BBR_FWD_QUEUE;
    if (!rs->forward_rate || rs->forward_rate >= BBR_UDP_MIN_BYTES_PER_SEC ||
        (uint64_t)rs->forward_rate * 100 >= (uint64_t)p->safe_rate * 85 ||
        !rs->data_pending || !rs->forward_sent_tb || (p->draining && rs->forward_sent_tb > p->drain_tb) ||
        rs->forward.delay_us < p->baseline_us / 10 + 2ULL * rs->forward.jitter_us ||
        /* Оконная отметка может относиться к более старым DATA, уже не к замеру низкой ставки. */
        rs->data_to_ack_us < (uint64_t)bbr->min_rtt_us + rs->forward.delay_us / 2 ||
        (rs->forward.marks & (evidence | BBR_FWD_NOISY)) != evidence) return 0;
    DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[L%u] UDP queue below pacing floor safe_Bps=%u->%u source=%s min_rtt_us=%u extra_us=%u "
        "window_jitter_us=%u data_to_ack_us=%u lost_B=%d app_limited=%u rx_bytes=%llu rx_time_us=%llu",
        bbr->link_id, p->safe_rate, rs->forward_rate, bbr_rx_source_name(rs), bbr->min_rtt_us, rs->forward.delay_us,
        rs->forward.jitter_us, rs->data_to_ack_us, rs->lost, (unsigned)rs->is_app_limited,
        (unsigned long long)rs->rx_point.bytes, (unsigned long long)rs->rx_point.time_us);
    udp_retreat(bbr, rs->forward_rate, mss);
    return 1;
}

/* На коротком пути с очередью сравниваем два показания RX за целое окно фильтра.
 * Пока номер последней отправки не изменился, между ними доставлялись исключительно DATA из старого flight. */
static void udp_measure_drain(struct bbr* bbr, const struct bbr_rate_sample* rs, uint32_t mss) {
    struct bbr_udp_probe* p = &bbr->udp;
    if (!p->drain_rx.time_us) return;
    if (rs->lost || rs->is_app_limited || !rs->data_pending) {
        DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[L%u] UDP drain measurement stopped loss=%d app_limited=%d pending=%u",
            bbr->link_id, rs->lost, rs->is_app_limited, rs->data_pending);
        p->drain_rx.time_us = 0;
        return;
    }
    if (!rs->forward_sent_tb) return;
    uint32_t minimum = udp_min_delivery(bbr, rs, p->safe_cwnd, p->safe_rate, mss);
    struct bbr_rx_point start = p->drain_rx;
    if (rs->rx_point.tx_serial != start.tx_serial || rs->forward.marks != (BBR_FWD_VALID | BBR_FWD_QUEUE) ||
        !rs->forward.multiple_data || rs->forward_rate < BBR_UDP_MIN_BYTES_PER_SEC || rs->forward_rate >= minimum) {
        DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[L%u] UDP drain measurement stopped tx_serial=%llu->%llu marks=%s "
            "multiple_data=%u RX_Bps=%u minimum_Bps=%u",
            bbr->link_id, (unsigned long long)start.tx_serial, (unsigned long long)rs->rx_point.tx_serial,
            bbr_diag_marks(rs->forward.marks).text, rs->forward.multiple_data, rs->forward_rate, minimum);
        p->drain_rx.time_us = 0;
        return;
    }
    if (rs->rx_point.time_us <= start.time_us || rs->rx_point.bytes <= start.bytes) return;
    uint64_t elapsed = rs->rx_point.time_us - start.time_us, bytes = rs->rx_point.bytes - start.bytes;
    if (elapsed < bbr_forward_period_us(p->baseline_us)) return;
    p->drain_rx.time_us = 0;
    if (bytes > UINT64_MAX / 1000000) {
        DEBUG_WARN(DEBUG_CATEGORY_ETCP, "[L%u] UDP drain RX delta too large bytes=%llu us=%llu",
            bbr->link_id, (unsigned long long)bytes, (unsigned long long)elapsed);
        return;
    }
    uint64_t rate = bytes * 1000000 / elapsed;
    if (rate < BBR_UDP_MIN_BYTES_PER_SEC || rate >= minimum) {
        DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[L%u] UDP drain measurement outside range RX_Bps=%llu floor_Bps=%u minimum_Bps=%u",
            bbr->link_id, (unsigned long long)rate, BBR_UDP_MIN_BYTES_PER_SEC, minimum);
        return;
    }
    if (rate < rs->forward_rate) rate = rs->forward_rate;
    if (rate < p->drain_rate) rate = p->drain_rate;
    DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[L%u] UDP drain delivery safe_Bps=%u->%u RX_bytes=%llu RX_us=%llu flight_RX_Bps=%u drain_Bps=%u",
        bbr->link_id, p->safe_rate, (uint32_t)rate, (unsigned long long)bytes, (unsigned long long)elapsed, rs->forward_rate, p->drain_rate);
    udp_retreat(bbr, (uint32_t)rate, mss);
    if (p->drain_cwnd > p->safe_cwnd) p->drain_cwnd = p->safe_cwnd;
}

/* Отработать прямой сигнал сразу. Изолированный RTO не отнимает подтверждённую полосу. */
static void udp_start_drain(struct bbr* bbr, const struct bbr_rate_sample* rs, uint8_t reason, uint32_t mss, uint64_t now) {
    struct bbr_udp_probe* p = &bbr->udp;
    uint32_t rate = rs->forward_rate && rs->forward_rate < p->safe_rate ? rs->forward_rate : p->safe_rate;
    uint32_t scale = udp_queue_scale_us(p, p->baseline_us, &rs->forward);
    if (reason == BBR_DIAG_FORWARD_QUEUE) udp_note_queue_probe(bbr, rs);
    /* После завершённого DOWN очередь вернулась на рабочей ставке. Увеличенная пауза между пробами её не предотвратила. */
    if (p->repeat_rx_Bps && !p->draining && !p->deadline_tb && p->drain_tb > p->started_tb &&
        rs->forward_sent_tb > p->drain_tb && (rs->forward.marks & BBR_FWD_VALID)) {
        DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[L%u] UDP queue returned without a probe safe_Bps=%u RX_Bps=%u repeat interval cleared",
            bbr->link_id, p->safe_rate, rs->forward_rate);
        p->repeat_rx_Bps = 0;
    }
    p->drain_rx.time_us = 0;
    if (!udp_rebase_below_floor(bbr, rs, mss) && p->last_down_reason == reason && p->deadline_tb && rs->forward_sent_tb >= p->started_tb &&
        (rs->forward.marks & (BBR_FWD_VALID | BBR_FWD_NOISY)) == BBR_FWD_VALID) {
        /* Повторная чистая проверка разрешает отступить на один шаг, а не занизить предел до мгновенного RX. */
        uint32_t retreat = p->step_rate - p->safe_rate;
        uint32_t safe = p->safe_rate - retreat;
        if (safe < rate) safe = rate;
        udp_retreat(bbr, safe, mss);
    }
    if (!p->draining && !p->deadline_tb && scale > p->baseline_us && reason == BBR_DIAG_FORWARD_QUEUE &&
        p->last_down_reason == reason && rs->data_pending && rs->forward_sent_tb > p->drain_tb && rate < p->safe_rate &&
        rate >= BBR_UDP_MIN_BYTES_PER_SEC && (rs->forward.marks & (BBR_FWD_VALID | BBR_FWD_NOISY | BBR_FWD_LOSS)) == BBR_FWD_VALID) {
        /* Очередь вернулась после осушения даже без пробы. Первый ACK исправляет темп максимум на 5%. */
        uint32_t bound = p->safe_rate - p->safe_rate / 20;
        if (bound < rate) bound = rate;
        DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[L%u] UDP recurring queue safe_Bps=%u->%u RX_Bps=%u ref_us=%u scale_us=%u",
            bbr->link_id, p->safe_rate, bound, rate, p->baseline_us, scale);
        udp_retreat(bbr, bound, mss);
        if (!rs->lost && !rs->is_app_limited && rs->forward_rate < udp_min_delivery(bbr, rs, p->safe_cwnd, bound, mss))
            p->drain_rx = rs->rx_point;
    }
    p->last_down_reason = reason;
    udp_end_step(bbr, reason, rs->forward_rate, 0);
    p->draining = 1; p->drain_tb = now;
    /* Глубина осушения зависит от превышения того же порога, по которому приёмник подтверждает свободный путь. */
    uint32_t clear = bbr_forward_thresholds(p->baseline_us, scale, rs->forward.jitter_us).clear_us;
    uint32_t excess = rs->forward.delay_us > clear ? rs->forward.delay_us - clear : 0;
    uint32_t cut = reason == BBR_DIAG_FORWARD_QUEUE ? (uint32_t)((uint64_t)excess * 50 / scale) : 10;
    if (cut < 3) cut = 3;
    if (cut > 25) cut = 25;
    p->drain_rate = (uint32_t)((uint64_t)rate * (100 - cut) / 100);
    if (!p->drain_rate) p->drain_rate = 1;
    uint32_t path_rtt = bbr_forward_ref_us(bbr->min_rtt_us) ? bbr->min_rtt_us : p->baseline_us;
    uint64_t window = (uint64_t)udp_bdp(bbr, rate, path_rtt + clear, mss) + 2 * (uint64_t)mss;
    p->drain_cwnd = window > p->safe_cwnd ? p->safe_cwnd : (uint32_t)window;
    bbr->diag_reason = reason;
    bbr_start_bw_probe_down(bbr);
}

/* Сохраняет условие текущего ACK для журнала решений. */
static void udp_wait(struct bbr* bbr, const char* reason, uint64_t value, uint64_t limit) {
    bbr->diag_wait = reason; bbr->diag_value = value; bbr->diag_limit = limit;
    DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[L%u] UDP wait reason=%s value=%s limit=%s", bbr->link_id, reason,
        bbr_diag_wait_value(bbr, value).text, bbr_diag_wait_value(bbr, limit).text);
}

/* На коротком чистом пути окно покрывает оборот DATA→ACK и один полный DATA.
 * Фильтр очереди может ждать несколько оборотов. Это время ограничивает шаг pacing, но не требует мест в окне. */
static uint32_t udp_probe_window(const struct bbr* bbr, uint32_t safe_rate, uint32_t flight_limit, uint32_t used, uint32_t mss,
                                 uint64_t round_us, uint64_t raise, uint32_t step_cwnd) {
    uint64_t normal = bbr_data_bytes(bbr, ((uint64_t)safe_rate * round_us + 999999) / 1000000, mss);
    if (normal < used) normal = used;
    uint64_t needed = normal + bbr_data_bytes(bbr, (raise * round_us + 999999) / 1000000, mss) + mss;
    // В DOWN действует модельное окно. Дать ему дорасти до уже разрешённого в CRUISE допуска DATA.
    if (needed < flight_limit) needed = flight_limit;
    return needed < step_cwnd ? (uint32_t)needed : step_cwnd;
}

/* Только UDP после основного разгона: подтверждённый режим и одна пробная ступень. */
static void bbr_udp_cruise(struct bbr* bbr, const struct bbr_rate_sample* rs, int sparse_exit,
                           uint32_t* cwnd, uint32_t* pacing, uint32_t mss, uint32_t flight, int cwnd_limited, uint32_t filtered) {
    struct bbr_udp_probe* p = &bbr->udp;
    uint64_t now = bbr_now(bbr);
    uint8_t max_pct = rs->udp_probe_max_pct ? rs->udp_probe_max_pct : BBR_UDP_PROBE_DEFAULT_MAX_PCT;
    uint8_t budget_pct = rs->udp_probe_budget_pct ? rs->udp_probe_budget_pct : BBR_UDP_PROBE_DEFAULT_BUDGET_PCT;
    if (!p->safe_rate) {
        uint32_t bw = bbr_bw(bbr);
        p->safe_rate = bw ? bbr_bw_to_pacing_rate(bw, BBR_UNIT) : *pacing ? *pacing : BBR_BOOTSTRAP_BYTES_PER_SEC;
        p->safe_cwnd = *cwnd; p->baseline_us = bbr_forward_ref_us(bbr->min_rtt_us);
        p->next_tb = now + bbr_forward_period_us(p->baseline_us) / 100;
        bbr->inflight_hi = p->safe_cwnd; bbr_reset_lower_bounds(bbr);
        if (sparse_exit) {
            // После DOWN не возвращаться сразу к пику разгона. Дальнейший рост проверят штатные пробы UDP.
            uint64_t cap = bbr_startup_rate_cap(bbr, rs->forward_rate);
            uint32_t before = p->safe_rate;
            if (cap < p->safe_rate) udp_retreat(bbr, (uint32_t)cap, mss);
            DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[L%u] STARTUP sparse queue low_us=%u extra_us=%u noise_us=%u budget_us=%u "
                "RX_Bps=%u safe_Bps=%u->%u safe_cwnd_B=%u", bbr->link_id, bbr->startup_queue_us, rs->forward.delay_us,
                rs->forward.jitter_us, bbr->startup_queue_budget_us, rs->forward_rate, before, p->safe_rate, p->safe_cwnd);
        }
        if (bbr->cycle_idx != BBR_BW_PROBE_DOWN) bbr_set_cycle_idx(bbr, BBR_BW_PROBE_CRUISE);
    }
    uint32_t ref_us = bbr_forward_ref_us(bbr->min_rtt_us);
    uint32_t rtt = ref_us ? ref_us : p->baseline_us;
    uint32_t period = bbr_forward_period_us(rtt);
    uint32_t scale = udp_queue_scale_us(p, rtt, &rs->forward);
    struct bbr_forward_thresholds thresholds = bbr_forward_thresholds(rtt, scale, rs->forward.jitter_us);
    uint64_t delay_limit = scale / 10;
    if (scale > rtt) delay_limit += 2ULL * rs->forward.jitter_us;
    if (rs->forward_sent_tb && rs->data_to_ack_us > p->peak_data_to_ack_us)
        p->peak_data_to_ack_us = rs->data_to_ack_us;
    else if (rs->forward_sent_tb && p->peak_data_to_ack_us > rtt)
        p->peak_data_to_ack_us -= (p->peak_data_to_ack_us - rtt) / 64;
    if (p->deadline_tb && now >= p->deadline_tb) {
        /* Выход по событию ACK также фиксируется общим диагностическим кольцом. */
        udp_end_step(bbr, BBR_DIAG_FEEDBACK_TIMEOUT, rs->forward_rate, 0);
        p->next_tb = now + rtt / 100; bbr->diag_reason = BBR_DIAG_FEEDBACK_TIMEOUT;
    }
    unsigned marks = rs->forward_sent_tb ? rs->forward.marks : 0;
    int idle = !rs->data_pending && !flight;
    if (idle || rs->lost || (marks & BBR_FWD_LOSS)) p->repeat_rx_Bps = 0;

    if (p->draining) {
        if (udp_rebase_below_floor(bbr, rs, mss)) udp_start_drain(bbr, rs, BBR_DIAG_FORWARD_QUEUE, mss, now);
        else udp_measure_drain(bbr, rs, mss);
        int drained_report = (marks & (BBR_FWD_VALID | BBR_FWD_DRAINED | BBR_FWD_QUEUE | BBR_FWD_LOSS)) ==
            (BBR_FWD_VALID | BBR_FWD_DRAINED);
        int clean = drained_report && rs->forward_sent_tb > p->drain_tb;
        uint32_t drain_flight = bbr_udp_tx_limits(bbr, p->drain_cwnd, p->drain_rate, mss, rs->window_limit).flight_limit_bytes;
        /* Свежая подтверждённая очередь при уже ограниченном flight на коротком пути.
         * Даём ей не менее четырёх оборотов ACK перед активной проверкой новой базы. */
        uint32_t wait_tb = rtt < 500000 ? 20000 : rtt / 25;
        if (rtt < BBR_FORWARD_MIN_PERIOD_US && p->last_down_reason == BBR_DIAG_FORWARD_QUEUE && flight <= drain_flight && !rs->lost &&
            rs->forward_sent_tb > p->drain_tb && marks == (BBR_FWD_VALID | BBR_FWD_QUEUE) && p->peak_data_to_ack_us < 500000)
            wait_tb = p->peak_data_to_ack_us < 50000 ? 2000 : p->peak_data_to_ack_us / 25;
        if (!drained_report) udp_wait(bbr, "need-drained-report", marks, BBR_FWD_VALID | BBR_FWD_DRAINED);
        else if (!clean) udp_wait(bbr, "report-predates-drain-us", (p->drain_tb - rs->forward_sent_tb) * 100, 0);
        else if (flight > drain_flight) udp_wait(bbr, "drain-flight-bytes", flight, drain_flight);
        if (idle || (clean && flight <= drain_flight)) {
            bbr->diag_wait = NULL;
            p->draining = 0; p->drain_tb = now; p->next_tb = now + (idle ? 0 : rtt / 50);
            if (idle && scale > rtt) p->last_down_reason = 0;
            bbr->diag_reason = idle ? BBR_DIAG_NO_DATA : BBR_DIAG_DRAINED;
            bbr_start_bw_probe_cruise(bbr);
        } else if (now - p->drain_tb >= wait_tb) {
            /* При смене пути старую базу меняем только после намеренного осушения в PROBE_RTT. */
            DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[L%u] DOWN timeout wait_us=%llu limit_us=%u rtt_us=%u "
                "peak_data_to_ack_us=%u marks=%s flight_B=%u/%u", bbr->link_id, (unsigned long long)(now - p->drain_tb)*100,
                wait_tb*100, rtt, p->peak_data_to_ack_us, bbr_diag_marks(marks).text, flight, drain_flight);
            p->rebase = 1;
            bbr->diag_rtt = (struct bbr_rtt_diag){.at_tb = now, .base_us = bbr->min_rtt_us,
                .method = "rebase", .reason = "down-timeout", .passive = "bypassed"};
            bbr_enter_probe_rtt(bbr, *cwnd, mss, flight);
            *cwnd = bbr_probe_rtt_cwnd(bbr, mss); *pacing = p->drain_rate; return;
        }
        *cwnd = p->draining ? p->drain_cwnd : p->safe_cwnd;
        *pacing = p->draining ? p->drain_rate : p->safe_rate;
        return;
    }
    if (!ref_us && !p->deadline_tb) {
        udp_wait(bbr, "forward-reference-rtt-us", bbr->min_rtt_us, BBR_FORWARD_REF_MAX_US);
        *cwnd = p->safe_cwnd; *pacing = p->safe_rate;
        return;
    }
    if (bbr->cycle_idx != BBR_BW_PROBE_CRUISE) {
        if (!idle && flight > udp_bdp(bbr, p->safe_rate, bbr->min_rtt_us, mss)) {
            *cwnd = udp_bdp(bbr, p->safe_rate, bbr->min_rtt_us, mss); *pacing = (uint32_t)(p->safe_rate * 3ULL / 4); return;
        }
        bbr_start_bw_probe_cruise(bbr);
    }
    if (idle) {
        if (p->deadline_tb) bbr->diag_reason = BBR_DIAG_NO_DATA;
        udp_end_step(bbr, BBR_DIAG_NO_DATA, rs->forward_rate, 0);
        p->last_down_reason = 0;
    } else if (marks & (BBR_FWD_QUEUE | BBR_FWD_LOSS)) {
        uint8_t reason = marks & BBR_FWD_QUEUE ? BBR_DIAG_FORWARD_QUEUE : BBR_DIAG_FORWARD_LOSS;
        p->baseline_us = rtt;
        udp_start_drain(bbr, rs, reason, mss, now);
        *cwnd = p->drain_cwnd; *pacing = p->drain_rate; return;
    } else if (p->deadline_tb && (bbr_is_inflight_too_high(bbr, rs) || (p->small_pacing_step && rs->lost > 0))) {
        udp_end_step(bbr, BBR_DIAG_PROBE_LOSS, rs->forward_rate, 0);
        p->next_tb = now + rtt / 100; bbr->diag_reason = BBR_DIAG_PROBE_LOSS;
    } else if (p->ramp_end_tb && now >= p->ramp_end_tb &&
               now - p->ramp_end_tb >= p->deadline_tb - p->confirm_tb) {
        /* Нет времени подтвердить верхнюю скорость. Не поднимать её скачком после паузы ACK. */
        DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[L%u] UDP probe ramp missed target time late_us=%llu remaining_us=%llu",
            bbr->link_id, (unsigned long long)((now - p->ramp_end_tb) * 100), (unsigned long long)((p->deadline_tb - now) * 100));
        udp_end_step(bbr, BBR_DIAG_FEEDBACK_TIMEOUT, rs->forward_rate, 0);
        p->next_tb = now + rtt / 100; bbr->diag_reason = BBR_DIAG_FEEDBACK_TIMEOUT;
    } else if (p->deadline_tb) {
        int clean_sample = (marks & (BBR_FWD_VALID | BBR_FWD_NOISY)) == BBR_FWD_VALID;
        uint32_t probe_scale = udp_queue_scale_us(p, p->baseline_us, &rs->forward);
        uint32_t guard = p->shape == BBR_UDP_PROBE_TAPERED ?
            bbr_forward_thresholds(p->baseline_us, probe_scale, rs->forward.jitter_us).clear_us : probe_scale / 10;
        if ((p->shape == BBR_UDP_PROBE_GUARDED || p->shape == BBR_UDP_PROBE_TAPERED) && clean_sample &&
            rs->forward_sent_tb >= p->started_tb + (bbr_forward_period_us(p->baseline_us) + 99) / 100 &&
            rs->forward.delay_us >= guard + 2ULL * rs->forward.jitter_us) {
            /* Прекратить неподтверждённый рост после первого превышения. DOWN ждёт обычного сигнала приёмника. */
            DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[L%u] UDP probe early queue extra_us=%u jitter_us=%u ref_us=%u guard_us=%u multiple_data=%u",
                bbr->link_id, rs->forward.delay_us, rs->forward.jitter_us, p->baseline_us, guard, rs->forward.multiple_data);
            udp_note_queue_probe(bbr, rs);
            udp_end_step(bbr, BBR_DIAG_PROBE_QUEUE_GUARD, rs->forward_rate, 0);
            p->next_tb = now + scale / 100; bbr->diag_reason = BBR_DIAG_PROBE_QUEUE_GUARD;
        }
        /* Одного ожидания недостаточно: опоздавший ACK на DATA до границы наблюдения не подтверждает пробу. */
        else if (p->ramp_end_tb) udp_wait(bbr, "probe-ramp", 0, 1);
        else if (now < p->confirm_tb) udp_wait(bbr, "probe-confirm-in-us", (p->confirm_tb - now) * 100, 0);
        else if (!rs->forward_sent_tb) udp_wait(bbr, "probe-no-fresh-feedback", 0, 1);
        else if (rs->forward_sent_tb < p->feedback_after_tb)
            udp_wait(bbr, "probe-feedback-too-early-us", (p->feedback_after_tb - rs->forward_sent_tb) * 100, 0);
        else if (!rs->data_pending) udp_wait(bbr, "no-pending-data", 0, 1);
        else if (!ref_us) udp_wait(bbr, "forward-reference-rtt-us", bbr->min_rtt_us, BBR_FORWARD_REF_MAX_US);
        else if (!clean_sample) udp_wait(bbr, "feedback-flags", marks, BBR_FWD_VALID);
        else if ((p->paced_recovery || p->small_pacing_step) && !(marks & BBR_FWD_DRAINED)) udp_wait(bbr, "need-drained-report", marks, BBR_FWD_VALID | BBR_FWD_DRAINED);
        else if ((p->extended_horizon || p->small_pacing_step) && rs->forward_rate <= p->safe_rate + (p->step_rate - p->safe_rate) / 2)
            udp_wait(bbr, "probe-midpoint-Bps", rs->forward_rate, p->safe_rate + (p->step_rate - p->safe_rate) / 2);
        else if (rs->forward.delay_us >= delay_limit) udp_wait(bbr, "forward-delay-us", rs->forward.delay_us, delay_limit);
        else if (rs->forward_rate < udp_min_delivery(bbr, rs, p->step_cwnd, p->step_rate, mss))
            udp_wait(bbr, "delivery-rate-Bps", rs->forward_rate, udp_min_delivery(bbr, rs, p->step_cwnd, p->step_rate, mss));
        else {
            p->safe_rate = p->step_rate; p->safe_cwnd = p->step_cwnd;
            bbr->inflight_hi = p->safe_cwnd; p->last_down_reason = 0;
            bbr->bw_hi[0] = (uint32_t)((uint64_t)p->safe_rate * BW_UNIT / 1000000); bbr->bw_hi[1] = 0;
            udp_end_step(bbr, BBR_DIAG_PROBE_ACCEPTED, rs->forward_rate, p->small_pacing_step ? 1 : max_pct);
            p->next_tb = now + 1; bbr->diag_reason = BBR_DIAG_PROBE_ACCEPTED;
        }
    } else if (now < p->next_tb) udp_wait(bbr, "cooldown-us", (p->next_tb - now) * 100, 0);
    else if (p->repeat_rx_Bps && now < p->started_tb + p->repeat_interval_tb)
        udp_wait(bbr, "repeat-probe-in-us", (p->started_tb + p->repeat_interval_tb - now) * 100, p->repeat_interval_tb * 100);
    else if (!rs->data_pending) udp_wait(bbr, "no-pending-data", 0, 1);
    else if (!rs->forward_rate) udp_wait(bbr, "no-forward-rate", 0, 1);
    else if ((marks & (BBR_FWD_VALID | BBR_FWD_NOISY)) != BBR_FWD_VALID) udp_wait(bbr, "feedback-flags", marks, BBR_FWD_VALID);
    else if (scale > rtt && !(marks & BBR_FWD_DRAINED))
        udp_wait(bbr, "need-drained-report", marks, BBR_FWD_VALID | BBR_FWD_DRAINED);
    else if (rs->forward.delay_us >= delay_limit) udp_wait(bbr, "forward-delay-us", rs->forward.delay_us, delay_limit);
    else {
        uint32_t minimum_rate = udp_min_delivery(bbr, rs, p->safe_cwnd, p->safe_rate, mss);
        if (rs->forward_rate < minimum_rate) {
            udp_wait(bbr, "delivery-rate-Bps", rs->forward_rate, minimum_rate); goto limits;
        }
        /* Свежий шум задаёт порог. При >15% проба запрещена; в бюджете оставляем цену пакета и точность меток. */
        uint32_t lower = rs->forward_rate < p->safe_rate ? rs->forward_rate : p->safe_rate;
        /* Возраст ACK уже включает hold. Используем наблюдённый запас или минимум на hold, не складывая их. */
        uint32_t feedback = p->peak_data_to_ack_us > rtt ? p->peak_data_to_ack_us : rtt;
        uint32_t reserve = feedback - rtt > BBR_PROBE_ACK_SLACK_US ? feedback - rtt : BBR_PROBE_ACK_SLACK_US;
        uint32_t filter_us = period * BBR_FORWARD_DELAY_WINDOWS;
        uint8_t shape = rs->udp_probe_shape ? rs->udp_probe_shape : BBR_UDP_PROBE_TAPERED;
        if (shape > BBR_UDP_PROBE_TAPERED) {
            DEBUG_WARN(DEBUG_CATEGORY_ETCP, "[L%u] invalid UDP probe shape=%u, using TAPERED", bbr->link_id, shape);
            shape = BBR_UDP_PROBE_TAPERED;
        }
        /* Под минимумом pacing меняется целочисленный допуск DATA, а ACK могут приходить раз в RTT. */
        uint64_t line_mss = (uint64_t)mss + bbr->line_overhead;
        int sparse_acks = line_mss * 2000000 >= (uint64_t)lower * period;
        int ack_limited = p->safe_rate < BBR_UDP_MIN_BYTES_PER_SEC || p->paced_recovery;
        uint32_t ramp_us = shape == BBR_UDP_PROBE_STEP || ack_limited ? 0 :
            shape == BBR_UDP_PROBE_LINEAR || shape == BBR_UDP_PROBE_EASE_OUT ? period : period / 2;
        uint64_t confirm_us = (uint64_t)rtt + reserve + filter_us + ramp_us;
        /* Если джиттер разнес DATA и ACK по соседним окнам, оставляем ещё один отчёт для подтверждения.
         * Его время входит в бюджет каждого неподтверждённого шага. */
        uint32_t report_slack = scale > rtt && rs->forward.jitter_us ? period : 0;
        const uint64_t fixed_us = (uint64_t)filter_us + (ack_limited ? rtt : period) + BBR_PROBE_ACK_SLACK_US + ramp_us + report_slack;
        const uint64_t horizon = feedback + fixed_us;
        const uint64_t relative_horizon_us = 4ULL * rtt;
        // Учитываем смещение окна отчёта и в допустимом возрасте ACK.
        const uint64_t min_horizon_us = fixed_us + rtt + period + report_slack;
        const int extended_horizon = min_horizon_us > relative_horizon_us;
        const uint64_t horizon_limit = extended_horizon ? min_horizon_us : relative_horizon_us;
        uint64_t clock_error = 200 + (horizon * 140 + 999999) / 1000000;
        uint64_t error = clock_error + (line_mss * 1000000 + lower - 1) / lower;
        uint64_t paced_error = clock_error + rs->pacer_slack_us;
        uint64_t warn = scale / 10 + 2ULL * rs->forward.jitter_us;
        uint64_t limit = (uint64_t)scale * budget_pct / 100;
        if (extended_horizon && limit < BBR_UDP_PROBE_MIN_BUDGET_US) limit = BBR_UDP_PROBE_MIN_BUDGET_US;
        if (horizon > horizon_limit) {
            udp_wait(bbr, "feedback-horizon-us", horizon, horizon_limit); goto limits;
        }
        if (rs->forward.jitter_us > thresholds.jitter_limit_us) {
            udp_wait(bbr, "feedback-noise-us", rs->forward.jitter_us, thresholds.jitter_limit_us); goto limits;
        }
        const struct bbr_delivery_filter* f = &bbr->delivery_filter;
        int single = rs->rx_source == BBR_RX_QUEUED_SINGLE && rs->acked_bytes == mss;
        /* Несколько DATA уже доставляются при непрерывной нагрузке. Проверяем темп за полный оборот
         * ACK. Разброс времени в пути должен укладываться в порог осушенного окна. */
        int measured = rs->rx_source == BBR_RX_FLIGHT && !rs->lost && !rs->is_app_limited &&
            filtered && f->span_us >= rs->data_to_ack_us && f->spread_count >= 8 && f->spread_us <= thresholds.clear_us;
        if ((single || measured) && rs->data_to_ack_us && rs->window_limit >= 2ULL * mss &&
            !p->paced_recovery && p->safe_rate < BBR_UDP_MIN_BYTES_PER_SEC && warn + error >= limit &&
            marks == (BBR_FWD_VALID | BBR_FWD_DRAINED) && rs->pacer_slack_us && warn + paced_error < limit) {
            uint32_t bound = single ? line_mss * 1000000 / rs->data_to_ack_us : filtered;
            uint32_t candidate = bound < lower ? bound : lower;
            /* Иначе каждая плановая пауза шейпера сбросит окно наблюдения на приёмнике. */
            if (candidate && (single || (uint64_t)candidate * (rtt + period) >= line_mss * 1000000)) {
                lower = candidate;
                udp_retreat(bbr, lower, mss);
                p->paced_recovery = 1;
                DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[L%u] UDP paced recovery start source=%s RTT_us=%u raw_Bps=%u filtered_Bps=%u "
                    "span_us=%u paced_Bps=%u", bbr->link_id, bbr_rx_source_name(rs), rtt, rs->forward_rate, f->rate, f->span_us, lower);
            }
        }
        if (p->paced_recovery && rs->pacer_slack_us) {
            struct bbr_udp_tx_limits safe = bbr_udp_tx_limits(bbr, p->safe_cwnd, p->safe_rate, mss, rs->window_limit);
            // После передачи управления штатные минимумы UDP не должны внезапно открыть непроверенное окно.
            if (!sparse_acks && p->safe_rate >= BBR_UDP_MIN_BYTES_PER_SEC &&
                safe.flight_limit_bytes >= BBR_UDP_CWND_MIN_BYTES && warn + error < limit) {
                p->safe_cwnd = bbr->inflight_hi = safe.flight_limit_bytes;
                p->paced_recovery = 0;
                DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[L%u] UDP paced recovery complete safe_Bps=%u flight_limit_bytes=%u",
                    bbr->link_id, p->safe_rate, safe.flight_limit_bytes);
            } else if (paced_error < error) error = paced_error;
        }
        // Уже идущий полный DATA занимает один интервал сериализации при любой ставке.
        // Когда только этот интервал исчерпал бюджет, проверяем прирост pacing при прежнем допуске.
        int can_probe_pacing = !ack_limited && !rs->lost && !rs->is_app_limited && rs->data_to_ack_us && marks == (BBR_FWD_VALID | BBR_FWD_DRAINED);
        const char* pacing_reason = can_probe_pacing && warn + error >= limit && warn + clock_error < limit ? "pacing-only" : NULL;
        if (pacing_reason) error = clock_error;
        if (warn + error >= limit) udp_wait(bbr, "queue-budget-us", warn + error, limit);
        else if (p->safe_cwnd > rs->window_limit) udp_wait(bbr, "flight-limit-bytes", p->safe_cwnd, rs->window_limit);
        else {
            uint32_t headroom = rs->window_limit - p->safe_cwnd;
            uint64_t spare = limit - warn - error;
            uint8_t pct = p->step_rank < sizeof(udp_probe_steps) ? udp_probe_steps[p->step_rank] : max_pct;
            if (pacing_reason) pct = 1;
            if (pct > max_pct) pct = max_pct;
            uint64_t budget_raise = (uint64_t)lower * spare / horizon;
            uint64_t step_raise = (uint64_t)p->safe_rate * pct / 100;
            uint64_t taper_raise = step_raise;
            if (shape == BBR_UDP_PROBE_TAPERED && pct > 1) {
                uint64_t noise = 2ULL * rs->forward.jitter_us;
                uint64_t knee = noise > scale / 100 ? noise : scale / 100;
                if (scale > rtt && knee < thresholds.clear_us) knee = thresholds.clear_us;
                uint32_t span = scale / 25;
                if (rs->forward.delay_us > knee) {
                    uint64_t pressure = rs->forward.delay_us - knee;
                    uint32_t headroom = pressure < span ? span - (uint32_t)pressure : 0;
                    uint64_t minimum = p->safe_rate / 100;
                    taper_raise = minimum + (step_raise - minimum) * headroom / span;
                }
            }
            uint64_t raise = budget_raise < taper_raise ? budget_raise : taper_raise;
            uint64_t extra = pacing_reason ? 0 : bbr_data_bytes(bbr, (raise * horizon + 999999) / 1000000, mss);
            struct bbr_udp_tx_limits base = bbr_udp_tx_limits(bbr, p->safe_cwnd, p->safe_rate, mss, rs->window_limit);
            uint32_t used = flight > rs->tx_in_flight ? flight : rs->tx_in_flight;
            if (extra > headroom && can_probe_pacing) {
                // Модельному шагу тесно у потолка. Для пробы темпа в фактическом окне должен помещаться ещё один полный DATA.
                if (cwnd_limited) { udp_wait(bbr, "window-limited", 1, 0); goto limits; }
                if ((uint64_t)used + mss > base.flight_limit_bytes) {
                    udp_wait(bbr, "window-slot-bytes", (uint64_t)used + mss, base.flight_limit_bytes);
                    goto limits;
                }
                pct = 1; extra = 0; pacing_reason = "window-cap-pacing";
                if (raise > p->safe_rate / 100) raise = p->safe_rate / 100;
            }
            if (raise && UINT32_MAX - p->safe_rate >= raise && extra <= headroom) {
                uint32_t step_rate = p->safe_rate + (uint32_t)raise, step_cwnd = p->safe_cwnd + (uint32_t)extra;
                // Только плотный путь, на котором обычный запас на удержание ACK не меньше самой опоры RTT.
                int adapt_window = extra && can_probe_pacing && rs->forward.multiple_data && rtt <= BBR_PROBE_ACK_SLACK_US;
                if (adapt_window) {
                    if (cwnd_limited && used < base.flight_limit_bytes) used = base.flight_limit_bytes;
                    step_cwnd = udp_probe_window(bbr, p->safe_rate, base.flight_limit_bytes, used, mss, (uint64_t)rtt + reserve, raise, step_cwnd);
                }
                struct bbr_udp_tx_limits step = bbr_udp_tx_limits(bbr, step_cwnd, step_rate, mss, rs->window_limit);
                if (base.pacing == step.pacing && base.flight_limit_bytes == step.flight_limit_bytes) {
                    udp_wait(bbr, "unchanged-flight-bytes", step.flight_limit_bytes, base.flight_limit_bytes);
                    goto limits;
                }
                p->step_pct = pct;
                p->small_pacing_step = pacing_reason != NULL;
                p->shape = shape; p->extended_horizon = extended_horizon;
                p->step_rate = step_rate; p->step_cwnd = step_cwnd;
                p->baseline_us = rtt; p->started_tb = now; p->deadline_tb = now + horizon / 100;
                p->confirm_tb = now + (confirm_us + 99) / 100;
                p->feedback_after_tb = now + (ramp_us + filter_us + 99) / 100;
                p->ramp_end_tb = ramp_us ? now + (ramp_us + 99) / 100 : 0;
                DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[L%u] UDP probe step pacing_Bps=%u->%u cwnd_B=%u->%u RX_Bps=%u horizon_us=%llu spare_us=%llu "
                    "requested_pct=%u actual_Bps=%u budget_pct=%u limited_by=%s ref_us=%u queue_scale_us=%u reserve_us=%u filter_us=%u "
                    "confirm_us=%llu shape=%s ramp_us=%u budget_us=%llu horizon_limit_us=%llu extended_horizon=%d rx_source=%s "
                    "adaptive_window=%d flight_basis_B=%u base_flight_B=%u",
                    bbr->link_id, p->safe_rate, p->step_rate, p->safe_cwnd, p->step_cwnd, rs->forward_rate,
                    (unsigned long long)horizon, (unsigned long long)spare, pct, (uint32_t)raise, budget_pct,
                    pacing_reason ? pacing_reason : budget_raise < taper_raise ? "queue-budget" : taper_raise < step_raise ? "queue-trend" : "step",
                    rtt, scale, reserve, filter_us, (unsigned long long)confirm_us, probe_shape_name(shape), ramp_us,
                    (unsigned long long)limit, (unsigned long long)horizon_limit, extended_horizon, bbr_rx_source_name(rs),
                    adapt_window, used, base.flight_limit_bytes);
            } else if (!raise) udp_wait(bbr, "zero-raise-Bps", 0, 1);
            else if (raise > UINT32_MAX - p->safe_rate) udp_wait(bbr, "rate-headroom-Bps", raise, UINT32_MAX - p->safe_rate);
            else udp_wait(bbr, "step-headroom-bytes", extra, headroom);
        }
    }
limits:
    if (!p->deadline_tb && rs->data_pending && rs->forward_sent_tb && now >= p->next_tb) {
        DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[L%u] UDP probe waiting marks=%s extra_us=%u jitter_us=%u RX_Bps=%u target_Bps=%u safe_Bps=%u "
            "flight_B=%u safe_cwnd_B=%u cap_B=%u min_rtt_us=%u peak_data_to_ack_us=%u blocked=%s",
            bbr->link_id, bbr_diag_marks(marks).text, rs->forward.delay_us, rs->forward.jitter_us,
            rs->forward_rate, udp_delivery_target(bbr, rs, p->safe_cwnd, p->safe_rate, mss),
            p->safe_rate, flight, p->safe_cwnd, rs->window_limit, bbr->min_rtt_us, p->peak_data_to_ack_us, bbr->diag_wait ? bbr->diag_wait : "none");
    }
    udp_probe_limits(bbr, now, cwnd, pacing);
}

/* Зафиксировать итог ACK после расчёта, не использовать диагностику для управления. */
static void bbr_diag_after_ack(struct bbr* bbr, const struct bbr_rate_sample* rs, enum bbr_diag_phase from,
                              uint32_t hi, uint32_t lo, uint32_t sample_bw, uint32_t inflight, int limited) {
    const uint32_t lost = rs->lost > 0 ? (uint32_t)rs->lost : 0;
    struct bbr_probe_diag* probe = &bbr->diag_probe;
    int was_probe = from == BBR_DIAG_UP || from == BBR_DIAG_CRUISE_PROBE;
    if (was_probe && probe->started_tb) {
        probe->acked_bytes += rs->acked_bytes;
        if (limited) {
            probe->limited_bytes += rs->acked_bytes;
            if (bbr->cwnd_snapshot.input >= hi) probe->at_hi_bytes += rs->acked_bytes;
        }
        probe->rounds += bbr->round_start;
        probe->lost_bytes += lost;
        probe->loss_sources |= rs->loss_sources;
    }
    enum bbr_diag_phase to = bbr_diagnostic_phase(bbr);
    int is_probe = to == BBR_DIAG_UP || to == BBR_DIAG_CRUISE_PROBE;
    if (from == to && bbr->diag_reason == BBR_DIAG_PHASE_CHANGE) return;

    uint64_t now = bbr_now(bbr);
    struct bbr_diag_event event = {.at_tb = now, .hi_before = hi, .hi_after = bbr->inflight_hi,
        .lo_before = lo, .lo_after = bbr->inflight_lo, .cwnd_before = bbr->cwnd_snapshot.input, .cwnd_after = bbr->cwnd_snapshot.output,
        .flight = inflight, .sample_flight = rs->tx_in_flight, .loss_bytes = lost, .loss_threshold = bbr_loss_threshold(rs->tx_in_flight),
        .rtt_us = rs->rtt_us, .delivery_Bps = bbr_bw_bytes_per_sec32(sample_bw), .from = from, .to = to,
        .reason = bbr->diag_reason, .loss_sources = rs->loss_sources | bbr->diag_signal_sources, .cwnd_limited = !!limited,
        .forward = rs->forward};
    if (was_probe && !is_probe) {
        event.probe = *probe;
        *probe = (struct bbr_probe_diag){0};
    }
    if (!was_probe && is_probe)
        *probe = (struct bbr_probe_diag){.started_tb = now, .hi_start = bbr->inflight_hi};
    bbr_diag_store(bbr, &event);
}

void bbr_main(struct bbr* bbr, const struct bbr_rate_sample* rs,
              uint32_t* cwnd_out, uint32_t* pacing_rate_out,
              uint32_t mss, uint32_t inflight_bytes, int is_cwnd_limited)
{
    if (!bbr || !rs || !cwnd_out || !pacing_rate_out || !mss) {
        DEBUG_ERROR(DEBUG_CATEGORY_ETCP, "BBR invalid arguments: model=%p sample=%p cwnd=%p pacing=%p mss=%u",
            (void*)bbr, (const void*)rs, (void*)cwnd_out, (void*)pacing_rate_out, mss);
        return;
    }
    uint32_t cwnd = *cwnd_out;
    const uint32_t old_hi = bbr->inflight_hi, old_lo = bbr->inflight_lo;
    const enum bbr_diag_phase old_phase = bbr_diagnostic_phase(bbr);
    bbr->diag_wait = NULL; bbr->diag_value = bbr->diag_limit = 0;
    bbr->diag_reason = BBR_DIAG_PHASE_CHANGE;
    bbr->diag_forward_rate_reason = rs->forward_rate_reason;
    bbr->diag_signal_sources = 0;
    bbr->diag_round_sources |= rs->loss_sources;
    bbr->cwnd_snapshot = (struct bbr_cwnd_snapshot){.input = cwnd, .after_target = cwnd};
    uint32_t sample_bw = bbr_calculate_bw_sample(rs), bw;
    uint32_t filtered = rs->is_native_udp ? bbr_delivery_observe(bbr, rs) : 0;
    int update_model = 1;
    int was_bootstrap = bbr->bootstrap_active;

    // Учитываем и RTT до первой пары. Поздняя очередь уже не должна увеличивать оценку стартового разброса.
    if (rs->is_native_udp && bbr->mode == BBR_STARTUP && bbr->rounds_since_probe < BBR_UDP_STARTUP_ROUNDS &&
        rs->rtt_us && rs->rtt_us != UINT32_MAX) {
        if (rs->rtt_us > bbr->startup_peak_us) bbr->startup_peak_us = rs->rtt_us;
        uint32_t drop = bbr->startup_peak_us - rs->rtt_us;
        if (drop > bbr->startup_drop_us) bbr->startup_drop_us = drop;
    }
    DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[L%u] BBR ACK phase=%s acked_bytes=%u delivered=%u interval_us=%u "
        "rtt_us=%u data_to_ack_us=%u app_limited=%d pending=%u lost_B=%d source=%s", bbr->link_id,
        bbr_diag_phase_name(old_phase), rs->acked_bytes, rs->delivered, rs->interval_us, rs->rtt_us, rs->data_to_ack_us,
        rs->is_app_limited, rs->data_pending, rs->lost, bbr_diag_loss_name(rs->loss_sources));
    bbr->delivered += rs->acked_line ? rs->acked_line : rs->acked_bytes;
    if (was_bootstrap && bbr_hold_bootstrap(bbr, rs, sample_bw, mss, is_cwnd_limited, &cwnd)) {
        bbr->cwnd_snapshot.after_target = bbr->cwnd_snapshot.output = cwnd;
        if (bbr->on_cwnd_update) bbr->on_cwnd_update(bbr->cwnd_update_ctx, cwnd);
        *cwnd_out = cwnd;
        return;
    }
    if (rs->is_native_udp && rs->bootstrap_rate && bbr->mode == BBR_STARTUP) {
        uint32_t seed_bw = (uint32_t)(((uint64_t)rs->bootstrap_rate * BW_UNIT + 999999) / 1000000);
        if (was_bootstrap) sample_bw = seed_bw;
        /* Если первая пара пришла с высоким RTT, ставка уже известна, а окно ещё не расширено.
         * Быстрая пара с той же ставкой тоже подтверждает право на BDP. */
        else if (seed_bw >= bbr_max_bw(bbr) && rs->rtt_us && rs->rtt_us <= (uint64_t)bbr->min_rtt_us + bbr->startup_queue_budget_us) {
            uint32_t seed_cwnd = bbr_bdp(bbr, seed_bw, BBR_UNIT, mss);
            DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[L%u] UDP bootstrap refined on initial flight RX_Bps=%u model_cwnd=%u BDP=%u",
                bbr->link_id, rs->bootstrap_rate, cwnd, seed_cwnd);
            if (cwnd < seed_cwnd) cwnd = seed_cwnd;
            if (sample_bw < seed_bw) sample_bw = seed_bw;
        }
    }
    bbr_update_round_start(bbr, rs);

    if (bbr->round_start)
        bbr->rounds_since_probe = (uint8_t)(bbr->rounds_since_probe + 1 < 0xFF ?
                                            bbr->rounds_since_probe + 1 : 0xFF);

    uint32_t delivered_data = bbr_data_bytes(bbr, rs->delivered, mss);
    bbr_update_latest_delivery_signals(bbr, rs, sample_bw, delivered_data);

    int sparse_exit = rs->is_native_udp && bbr->mode == BBR_STARTUP && bbr_sparse_queue_growing(bbr, rs, inflight_bytes);
    if (rs->is_native_udp && (sparse_exit || bbr->mode == BBR_PROBE_BW || (bbr->mode == BBR_PROBE_RTT && bbr->udp.safe_rate)) &&
        (bbr->min_rtt_us != UINT32_MAX || bbr->udp.safe_rate)) {
        struct bbr_udp_probe* p = &bbr->udp;
        if (sparse_exit) {
            // Сначала осушить по старой базе. Этот заведомо медленный ACK не должен заменить просроченный минимум.
            bbr->full_bw_reached = 1;
            bbr->mode = BBR_PROBE_BW;
        } else bbr_update_min_rtt(bbr, rs, &cwnd, mss, inflight_bytes);
        if (bbr->mode == BBR_PROBE_BW) {
            if (old_phase == BBR_DIAG_RTT && p->rebase) {
                p->rebase = 0; p->draining = 0; p->last_down_reason = 0; p->repeat_rx_Bps = 0;
                p->next_tb = bbr_now(bbr) + bbr_forward_period_us(bbr->min_rtt_us) / 50;
                bbr_start_bw_probe_cruise(bbr);
                cwnd = p->safe_cwnd; *pacing_rate_out = p->safe_rate;
                bbr->cwnd_snapshot.after_target = bbr->cwnd_snapshot.model_cap = cwnd;
                goto out;
            }
            bbr_udp_cruise(bbr, rs, sparse_exit, &cwnd, pacing_rate_out, mss, inflight_bytes, is_cwnd_limited, filtered);
            bbr->cwnd_snapshot.after_target = bbr->cwnd_snapshot.model_cap = cwnd;
            goto out;
        }
        if (p->safe_rate) {
            udp_end_step(bbr, BBR_DIAG_RTT_PROBE, rs->forward_rate, 0);
            cwnd = bbr_probe_rtt_cwnd(bbr, mss);
            *pacing_rate_out = p->draining ? p->drain_rate : p->safe_rate;
            if (bbr->rtt_step.rate) *pacing_rate_out = bbr->rtt_step.rate;
            bbr->cwnd_snapshot.after_target = bbr->cwnd_snapshot.model_cap = cwnd;
            goto out;
        }
    }

    if (bbr_run_fast_path(bbr, &update_model, rs, sample_bw, mss,
                          inflight_bytes, is_cwnd_limited, &cwnd)) {
        bbr->cwnd_snapshot.after_target = cwnd;
        goto out;
    }

    uint32_t slack_us = bbr_startup_slack_us(bbr, rs);
    int early_jitter = slack_us && bbr->rounds_since_probe <= BBR_UDP_STARTUP_ROUNDS;
    if (rs->forward.marks & (BBR_FWD_QUEUE | BBR_FWD_LOSS)) slack_us = 0;
    if (slack_us > bbr->diag_startup_slack_us) bbr->diag_startup_slack_us = slack_us;
    if (update_model) {
        bbr_update_congestion_signals(bbr, rs, sample_bw, cwnd);
        bbr_update_ack_aggregation(bbr, rs, cwnd, mss);
        bbr_check_loss_too_high_in_startup(bbr, rs, mss);
        // Первая пара на разных задержках не даёт надёжной опоры для проверки роста полосы.
        if (early_jitter && slack_us) {
            bbr->diag_startup_deferred = 1;
            bbr_reset_full_bw(bbr);
        }
        else bbr_check_full_bw_reached(bbr, rs, sample_bw);
        bbr_check_startup_delay(bbr, rs, early_jitter);
        if (bbr->mode == BBR_STARTUP && bbr->round_start && (early_jitter || bbr->full_bw_reached)) {
            if (bbr->full_bw_now && bbr->diag_reason == BBR_DIAG_PHASE_CHANGE) bbr->diag_reason = BBR_DIAG_FLAT_BW;
            DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[L%u] STARTUP round=%u base_us=%u ack_us=%u drop_us=%u jitter_us=%u slack_us=%u "
                "marks=%s flat_check=%s flat_rounds=%u sample_q16=%u max_q16=%u flight=%u cwnd=%u", bbr->link_id, bbr->rounds_since_probe,
                bbr->min_rtt_us, rs->rtt_us, bbr->startup_drop_us, rs->rtt_jitter_us, slack_us, bbr_diag_marks(rs->forward.marks).text,
                early_jitter && slack_us ? "defer" : "normal", bbr->full_bw_cnt, sample_bw, bbr_max_bw(bbr), inflight_bytes, cwnd);
        }
        bbr_check_drain(bbr, rs, sample_bw, mss, inflight_bytes);
        bbr_update_cycle_phase(bbr, rs, sample_bw, mss, inflight_bytes,
                               is_cwnd_limited, cwnd);
        bbr_update_min_rtt(bbr, rs, &cwnd, mss, inflight_bytes);
    }

    bbr_update_gains(bbr);
    bw = bbr_bw(bbr);
    if (was_bootstrap && bw) *pacing_rate_out = 0; // Стартовая ставка больше не ограничивает pacing снизу.
    if (was_bootstrap && rs->is_native_udp) *pacing_rate_out = rs->bootstrap_rate;
    else if (rs->is_native_udp && bbr->mode == BBR_PROBE_RTT && bw)
        *pacing_rate_out = bbr_bw_to_pacing_rate(bw, BBR_UNIT); // Та же ставка, что при проверке осушения, даже до full_bw_reached.
    else bbr_set_pacing_rate(bbr, bw, bbr->pacing_gain, pacing_rate_out);
    bbr_set_cwnd(bbr, rs, rs->acked_bytes, bw, bbr->cwnd_gain, mss, &cwnd);
    bbr->cwnd_snapshot.after_target = cwnd;
    if (rs->is_native_udp && bbr->mode == BBR_STARTUP && bw && bbr->startup_queue_budget_us && bbr->min_rtt_us != UINT32_MAX) {
        uint64_t bdp = bbr_data_bytes(bbr, (uint64_t)bw * bbr->min_rtt_us / BW_UNIT, mss);
        if (bdp < BBR_UDP_CWND_MIN_BYTES || bbr->bootstrap_pair_granted) {
            // Отдельная пара после разреженной подачи ещё не подтверждает доставку большого окна.
            if (bbr->bootstrap_pair_granted) {
                uint64_t rate = bbr_rate_bytes_per_sec(bw, BBR_UNIT, 0);
                uint64_t cap_rate = bbr_startup_rate_cap(bbr, rate);
                if (*pacing_rate_out > cap_rate) *pacing_rate_out = (uint32_t)cap_rate;
            }
            uint64_t cap = bdp + bbr_data_bytes(bbr, (uint64_t)bw * bbr->startup_queue_budget_us / BW_UNIT, mss);
            cap += bbr_data_bytes(bbr, (uint64_t)bw * slack_us / BW_UNIT, mss);
            if (cap < (uint64_t)BBR_UDP_BOOTSTRAP_MSS * mss) cap = (uint64_t)BBR_UDP_BOOTSTRAP_MSS * mss;
            if (cwnd > cap) cwnd = (uint32_t)cap;
        }
    }
    bbr_bound_cwnd_for_inflight_model(bbr, &cwnd, mss);

out:
    bbr->cwnd_snapshot.output = cwnd;
    bbr_diag_after_ack(bbr, rs, old_phase, old_hi, old_lo, sample_bw, inflight_bytes, is_cwnd_limited);
    bbr_advance_latest_delivery_signals(bbr, delivered_data, sample_bw);
    bbr->loss_in_cycle |= (rs->lost > 0);
    if (bbr->on_cwnd_update) bbr->on_cwnd_update(bbr->cwnd_update_ctx, cwnd);
    *cwnd_out = cwnd;
}

void bbr_note_loss(struct bbr* bbr)
{
    if (bbr->passive.origin_us) passive_reset(bbr, "loss");
    if (!bbr->loss_in_round)
        bbr->loss_round_delivered = bbr->delivered;
    bbr->loss_in_round = 1;
    bbr->loss_in_cycle = 1;
}

void bbr_tx_start(struct bbr* bbr)
{
    if (bbr->passive.origin_us) passive_reset(bbr, "idle");
    bbr->startup_queue_us = 0;
    bbr->idle_restart = 1;
    bbr->ack_epoch_mstamp_tb = bbr_now(bbr);
    bbr->ack_epoch_acked = 0;
}
