#include "etcp_four_state.h"
#include "../lib/u_async.h"
#include "../lib/debug_config.h"

static uint32_t bounded(uint64_t n, uint32_t low, uint32_t high) {
    return n < low ? low : n > high ? high : (uint32_t)n;
}

// Один предел окна и один темп, включая линии медленнее 500 кбит/с.
struct bbr_udp_tx_limits __wrap_bbr_udp_tx_limits(const struct bbr* b, uint32_t cwnd, uint32_t pace,
                                                  uint32_t mss, uint32_t limit) {
    (void)b;
    if (cwnd > limit) cwnd = limit;
    if (!pace || cwnd < mss) DEBUG_WARN(DEBUG_CATEGORY_ETCP, "Four-state invalid limits cwnd=%u pace=%u mss=%u", cwnd, pace, mss);
    return (struct bbr_udp_tx_limits){cwnd, pace, cwnd};
}

#define FOUR_STATE_MIN_BYTES_PER_SEC 8000u

// Оборот DATA и 20 мс на колебания интервала ACK, плюс один фрагмент на округление.
static uint32_t window(const struct bbr* b, uint32_t rate, uint32_t rtt, uint32_t mss, uint32_t limit) {
    uint64_t line = (uint64_t)rate * rtt / 1000000 + rate / 50;
    uint64_t bytes = line * mss / (mss + b->line_overhead) + mss;
    return bounded(bytes, 2 * mss, limit);
}

static void four_state_change(struct four_state* u, struct bbr* b, unsigned to, unsigned reason, uint64_t now) {
    struct bbr_udp_probe* p = &b->udp;
    b->mode = to == BBR_DIAG_STARTUP ? BBR_STARTUP : to == BBR_DIAG_DRAIN ? BBR_DRAIN : BBR_PROBE_BW;
    b->cycle_idx = BBR_BW_PROBE_CRUISE;
    b->diag_reason = reason;
    p->draining = to == BBR_DIAG_DRAIN;
    p->deadline_tb = 0;
    if (to == BBR_DIAG_CRUISE_PROBE) {
        p->started_tb = now;
        p->deadline_tb = now + 4ULL * (p->baseline_us + 50000ULL) / 100;
    }
    u->probe_deadline = p->deadline_tb;
    if (to == BBR_DIAG_CRUISE) p->next_tb = now + 5000;
    u->after_tb = now + 1;
}

// Один интервал охватывает как минимум базовый RTT и 50 мс. Пустая подача не доказывает падение полосы.
static void four_state_observe(struct four_state* u, struct bbr* b, const struct bbr_rate_sample* s, uint64_t now, uint32_t pace, int limited) {
    struct bbr_udp_probe* p = &b->udp;
    // Штатный таймер мог вернуть темп CRUISE между ACK. Проба уже не может подтвердиться.
    if (u->probe_deadline && !p->deadline_tb) {
        u->after_tb = u->probe_deadline + 1;
        u->probe_deadline = u->first.time_us = 0;
        u->previous = UINT32_MAX;
        DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[L%u] Four-state expired probe, waiting for fresh DATA", b->link_id);
    }
    struct bbr_rx_point end = s->rx_point;
    if (!end.time_us || s->forward_sent_tb < u->after_tb || end.time_us <= u->first.time_us) return;
    if (u->first.time_us && (end.time_us - u->first.time_us > 3000000 || end.bytes <= u->first.bytes)) {
        DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[L%u] Four-state restart interval gap_us=%llu", b->link_id,
            (unsigned long long)(end.time_us - u->first.time_us));
        u->previous = UINT32_MAX;
        u->first.time_us = 0;
    }
    if (!u->first.time_us) {
        u->first = end;
        u->rtt = 0;
        u->loaded = u->acked = 0;
        u->delay = UINT32_MAX;
        return;
    }
    if (s->rtt_us && s->rtt_us != UINT32_MAX && (!u->rtt || s->rtt_us < u->rtt)) u->rtt = s->rtt_us;
    u->acked += s->acked_line;
    if (!s->is_app_limited && (s->data_pending || limited)) u->loaded += s->acked_line;
    if ((s->forward.marks & BBR_FWD_VALID) && s->forward.delay_us < u->delay) {
        u->delay = s->forward.delay_us;
        u->noise = s->forward.jitter_us;
    }
    uint64_t dt = end.time_us - u->first.time_us;
    if (dt < p->baseline_us || dt < 50000) return;
    // Рост задержки ACK не должен бесконечно расширять окно.
    if (u->rtt) p->baseline_us = u->rtt > 3ULL * b->min_rtt_us ? 3 * b->min_rtt_us : u->rtt;
    u->rtt = 0;
    uint64_t bytes = end.bytes - u->first.bytes;
    if (bytes > UINT64_MAX / 1000000) {
        DEBUG_WARN(DEBUG_CATEGORY_ETCP, "[L%u] Four-state RX byte counter jump=%llu", b->link_id, (unsigned long long)bytes);
        u->first.time_us = 0;
        return;
    }
    uint32_t rx = bounded(bytes * 1000000 / dt, 1, UINT32_MAX);
    int busy = u->loaded * 2 >= u->acked;
    int rising = u->delay != UINT32_MAX && u->delay >= 20000 && u->delay > u->previous + 5000ULL + 2ULL * u->noise;
    unsigned phase = bbr_diagnostic_phase(b);
    DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[L%u] Four-state interval phase=%s busy=%d RX_Bps=%u pace=%u delay_us=%u prev=%u rising=%d",
        b->link_id, bbr_diag_phase_name(phase), busy, rx, pace, u->delay, u->previous, rising);
    b->delivery_filter.rate = rx;
    b->delivery_filter.span_us = (uint32_t)dt;
    u->previous = u->delay;
    u->delay = UINT32_MAX;
    u->loaded = u->acked = 0;
    if (phase == BBR_DIAG_DRAIN) {
        four_state_change(u, b, BBR_DIAG_CRUISE, BBR_DIAG_DRAINED, now);
    } else if (busy && rising && 10ULL * rx < 9ULL * pace) {
        p->safe_rate = bounded(97ULL * rx / 100, FOUR_STATE_MIN_BYTES_PER_SEC, p->safe_rate);
        four_state_change(u, b, BBR_DIAG_DRAIN, BBR_DIAG_FORWARD_QUEUE, now);
    } else if (phase == BBR_DIAG_STARTUP) {
        if (!busy) four_state_change(u, b, BBR_DIAG_CRUISE, BBR_DIAG_NO_DATA, now);
        else if (!rising && 10ULL * rx >= 8ULL * pace) {
            p->safe_rate = rx < pace ? rx : pace;
            u->after_tb = now + 1;
        } else {
            p->safe_rate = bounded(rx * 97ULL / 100, FOUR_STATE_MIN_BYTES_PER_SEC, pace);
            four_state_change(u, b, BBR_DIAG_CRUISE, BBR_DIAG_FLAT_BW, now);
        }
    } else if (phase == BBR_DIAG_CRUISE_PROBE) {
        int ok = busy && !rising && rx > p->safe_rate + (pace - p->safe_rate) / 2;
        if (ok) {
            p->safe_rate = rx < pace ? rx : pace;
            four_state_change(u, b, BBR_DIAG_STARTUP, BBR_DIAG_PROBE_ACCEPTED, now);
        } else if (busy) four_state_change(u, b, BBR_DIAG_DRAIN, BBR_DIAG_FLAT_BW, now);
        else four_state_change(u, b, BBR_DIAG_CRUISE, BBR_DIAG_NO_DATA, now);
    } else if (busy && now >= p->next_tb && !rising) {
        four_state_change(u, b, BBR_DIAG_CRUISE_PROBE, BBR_DIAG_PHASE_CHANGE, now);
    }
    if (phase != bbr_diagnostic_phase(b) || u->after_tb > now)
        DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[L%u] Four-state observation RX_Bps=%u old_Bps=%u safe_Bps=%u interval_us=%llu rtt_us=%u",
            b->link_id, rx, pace, p->safe_rate, (unsigned long long)dt, p->baseline_us);
    u->first = u->after_tb > now ? (struct bbr_rx_point){0} : end;
}

void four_state_ack(struct four_state* u, struct bbr* b, const struct bbr_rate_sample* s, uint32_t* cwnd, uint32_t* pace,
                    uint32_t mss, uint32_t flight, int limited) {
    uint64_t now = get_time_tb();
    unsigned before = bbr_diagnostic_phase(b);
    uint32_t input = *cwnd;
    struct bbr_udp_probe* p = &b->udp;
    b->diag_reason = BBR_DIAG_PHASE_CHANGE;
    b->delivered += s->acked_line;
    if (s->rtt_us && s->rtt_us < b->min_rtt_us) b->min_rtt_us = s->rtt_us;
    if (b->min_rtt_us == UINT32_MAX) {
        DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[L%u] Four-state waiting for initial RTT", b->link_id);
        return;
    }
    if (b->bootstrap_active) {
        *u = (struct four_state){0};
        p->baseline_us = b->min_rtt_us;
        if (!s->bootstrap_rate && !s->rx_point.time_us) return;
        uint64_t line = (uint64_t)*cwnd * (mss + b->line_overhead) / mss;
        uint64_t seed = s->bootstrap_rate ? s->bootstrap_rate : line * 1000000 / b->min_rtt_us;
        p->safe_rate = bounded(seed, FOUR_STATE_MIN_BYTES_PER_SEC, BBR_BOOTSTRAP_BYTES_PER_SEC);
        b->bootstrap_active = 0;
        u->previous = u->delay = UINT32_MAX;
        u->after_tb = now + 1;
        DEBUG_INFO(DEBUG_CATEGORY_ETCP, "[L%u] Four-state start base_us=%u seed_Bps=%u", b->link_id, b->min_rtt_us, p->safe_rate);
    } else if (p->deadline_tb && now >= p->deadline_tb) {
        bbr_udp_probe_expire(b, cwnd, pace);
        return;
    } else four_state_observe(u, b, s, now, *pace, limited);
    unsigned after = bbr_diagnostic_phase(b);
    unsigned pct = after == BBR_DIAG_STARTUP ? 140 : after == BBR_DIAG_CRUISE_PROBE ? 112 : after == BBR_DIAG_DRAIN ? 80 : 100;
    *pace = bounded((uint64_t)p->safe_rate * pct / 100, FOUR_STATE_MIN_BYTES_PER_SEC, UINT32_MAX);
    *cwnd = window(b, *pace, p->baseline_us, mss, s->window_limit);
    p->safe_cwnd = window(b, p->safe_rate, p->baseline_us, mss, s->window_limit);
    p->step_rate = p->deadline_tb ? *pace : 0;
    p->step_cwnd = p->deadline_tb ? *cwnd : 0;
    p->drain_rate = p->draining ? *pace : 0;
    p->drain_cwnd = p->draining ? *cwnd : 0;
    b->bw_hi[0] = (uint64_t)p->safe_rate * BW_UNIT / 1000000;
    b->cwnd_snapshot = (struct bbr_cwnd_snapshot){input, *cwnd, *cwnd, *cwnd, *cwnd};
    DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[L%u] Four-state ACK phase=%s rate_Bps=%u cwnd=%u flight=%u pending=%u limited=%d",
        b->link_id, bbr_diag_phase_name(after), *pace, *cwnd, flight, s->data_pending, s->is_app_limited);
    if (before != after) {
        struct bbr_diag_event* e = &b->diag_history[b->diag_seq++ % BBR_DIAG_HISTORY];
        *e = (struct bbr_diag_event){.at_tb=now, .from=before, .to=after, .reason=b->diag_reason,
            .cwnd_before=input, .cwnd_after=*cwnd, .delivery_Bps=b->delivery_filter.rate, .forward=s->forward,
            .flight=flight, .rtt_us=s->rtt_us, .cwnd_limited=!!limited};
        DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[L%u] Four-state %s->%s reason=%s RX_Bps=%u rate_Bps=%u window=%u",
            b->link_id, bbr_diag_phase_name(before), bbr_diag_phase_name(after), bbr_diag_reason_name(e->reason),
            e->delivery_Bps, *pace, *cwnd);
    }
    if (b->on_cwnd_update) b->on_cwnd_update(b->cwnd_update_ctx, *cwnd);
}
