#include "stream_rs_budget.h"

#include <string.h>
#include "../../lib/debug_config.h"

#define RS_HOLD_MS 2000u
#define RS_MAX_HOLD_MS 8000u

static uint64_t queued(const struct stream_rs_sample *s) {
    return s->pending + s->tx.queued;
}

static uint64_t floor_bytes(const struct stream_rs_sample *s) {
    uint64_t q = queued(s);
    for (unsigned i = 1; i < 3; i++) if (queued(s + i) < q) q = queued(s + i);
    return q;
}

/* Пир уже подтвердил очередь двумя окнами RX. Проверяем продолжающийся рост на том же пути.
 * Ступень базового RTT с последующим плато, повтор того же отчёта и дрожание минимумов не подходят. */
static uint32_t forward_growth(const struct stream_rs_sample *s) {
    const struct etcp_forward_queue *q = &s[2].tx.forward;
    if (q->delay_us < 30000) return 0;
    for (unsigned i = 0; i < 2; i++) {
        const struct etcp_forward_queue *a = &s[i].tx.forward, *b = &s[i + 1].tx.forward;
        if (!a->ack_us || a->path_id != b->path_id || a->epoch != b->epoch || a->ack_us >= b->ack_us ||
            b->ack_us - a->ack_us > 250000 || b->delay_us <= (uint64_t)a->delay_us + a->jitter_us + b->jitter_us) return 0;
    }
    uint32_t growth = q->delay_us - s->tx.forward.delay_us;
    return growth >= 12000 ? growth : 0;
}

enum stream_rs_decision stream_rs_budget_update(struct stream_rs_budget *b, const struct stream_rs_sample *s) {
    enum stream_rs_decision decision = STREAM_RS_KEEP;
    if (b->count) {
        const struct stream_rs_sample *last = &b->samples[b->count - 1];
        if (s->tx.reset_id != last->tx.reset_id || s->tx.peer_reset_id != last->tx.peer_reset_id) {
            DEBUG_DEBUG(DEBUG_CATEGORY_STREAM, "RS budget reset on new ETCP epoch");
            if (b->limit.limited) decision = STREAM_RS_RELEASE;
            *b = (struct stream_rs_budget){0};
        } else if (s->revision != last->revision || s->removed != last->removed || s->now_ms < last->now_ms ||
                   s->now_ms - last->now_ms > 250 || s->tx.sent.fresh < last->tx.sent.fresh ||
                   s->tx.sent.fresh_data < last->tx.sent.fresh_data ||
                   s->tx.sent.parity < last->tx.sent.parity || s->tx.sent.retry < last->tx.sent.retry) {
            DEBUG_TRACE(DEBUG_CATEGORY_STREAM, "RS budget restart observation revision=%llu removed=%llu",
                (unsigned long long)s->revision, (unsigned long long)s->removed);
            b->count = 0; b->clear_ms = b->probe_ms = 0;
        } else if (s->now_ms - last->now_ms < 90) return STREAM_RS_KEEP;
    }
    if (!b->hold_ms) b->hold_ms = RS_HOLD_MS;
    if (b->count == 6) {
        memmove(b->samples, b->samples + 1, 5 * sizeof(*s));
        b->count--;
    }
    b->samples[b->count++] = *s;
    if (b->count < 6) return decision;

    const struct stream_rs_sample *first = b->samples;
    uint64_t elapsed = s->now_ms - first->now_ms;
    // Очередь и её рост измеряем в DATA. Бюджет и свободное место на линии учитывают все заголовки.
    uint64_t data = (s->tx.sent.fresh_data - first->tx.sent.fresh_data) * 1000 / elapsed;
    uint64_t f = (s->tx.sent.fresh - first->tx.sent.fresh) * 1000 / elapsed;
    uint64_t p = (s->tx.sent.parity - first->tx.sent.parity) * 1000 / elapsed;
    uint64_t retry = (s->tx.sent.retry - first->tx.sent.retry) * 1000 / elapsed;
    uint64_t old = floor_bytes(first), current = floor_bytes(first + 3);
    uint64_t growth = current > old ? (current - old) * 1000 / (first[3].now_ms - first->now_ms) : 0;
    b->fresh_Bps = f; b->parity_Bps = p; b->growth_Bps = growth;
    b->wait_ms = data ? current * 1000 / data : s->oldest_ms;

    // Рост только файловой очереди или пауза готового pump не доказывают задержку видео в транспорте.
    unsigned blocked = 0;
    for (unsigned i = 0; i < 6; i++) blocked += first[i].blocked && first[i].pending;
    int rising = data && old * 1000 >= 40 * data && b->wait_ms >= 80 &&
        ((current > old && (current - old) * 1000 >= 20 * data) || (current >= old && b->wait_ms >= 150));
    int pressure = blocked >= 2 && queued(s) >= queued(first + 2) &&
        (rising || (!data && s->oldest_ms >= 150 && s->oldest_ms >= first[2].oldest_ms));
    int active = f && s->sent > first->sent;
    b->forward_growth_us = active ? forward_growth(first + 3) : 0;
    DEBUG_TRACE(DEBUG_CATEGORY_STREAM, "RS budget line_Bps=%llu data_Bps=%llu parity_Bps=%llu growth_Bps=%llu floor_ms=%llu blocked=%u pressure=%d "
        "forward_us=%u forward_growth_us=%u", (unsigned long long)f, (unsigned long long)data, (unsigned long long)p, (unsigned long long)growth,
        (unsigned long long)b->wait_ms, blocked, pressure, s->tx.forward.delay_us, b->forward_growth_us);

    if (pressure || (b->forward_growth_us && p)) {
        b->clear_ms = 0;
        // На разгрузку остатка отводим 1 с. Падение скорости из-за повторов уже учтено в измеренном темпе.
        uint64_t target = p;
        if (pressure) {
            uint64_t demand = data ? (growth + current) * f / data : 0;
            target = data && p > demand ? p - demand : 0;
            if (b->wait_ms < 150 && target < p / 2) target = p / 2;
        }
        // Рост в сети может начаться до блокировки входа. Одну и ту же нехватку полосы дважды не вычитаем.
        if (b->forward_growth_us) {
            uint64_t cap = s->tx.forward.delay_us >= 150000 ? 0 : p / 2;
            if (target > cap) target = cap;
        }
        if (b->probe_ms) {
            if (target > b->stable.parity_Bps) target = b->stable.parity_Bps;
            if (b->hold_ms < RS_MAX_HOLD_MS) b->hold_ms *= 2;
            b->probe_ms = 0; decision = STREAM_RS_ROLLBACK;
        } else {
            if (!b->limit.limited && !p && b->wait_ms < 150) return STREAM_RS_KEEP;
            if (b->limit.limited && target >= b->limit.parity_Bps) return STREAM_RS_KEEP;
            decision = STREAM_RS_REDUCE;
        }
        b->limit = (struct etcp_rs_budget){.limited = 1, .parity_Bps = target > UINT32_MAX ? UINT32_MAX : (uint32_t)target};
    } else {
        if (!active || b->wait_ms >= 20 || s->oldest_ms >= 80 || b->forward_growth_us) {
            b->clear_ms = 0; return STREAM_RS_KEEP;
        }
        if (!b->clear_ms) b->clear_ms = s->now_ms;
        if (b->probe_ms && s->now_ms - b->clear_ms >= 1000 && p > b->before_Bps) {
            DEBUG_DEBUG(DEBUG_CATEGORY_STREAM, "RS probe accepted parity_Bps=%llu previous_Bps=%llu",
                (unsigned long long)p, (unsigned long long)b->before_Bps);
            b->probe_ms = 0; b->hold_ms = RS_HOLD_MS;
        }
        if (!b->limit.limited) {
            // Если после снятия потолка потерь нет, расход не растёт. Старый предел больше не нужен для отката.
            if (b->probe_ms && s->now_ms - b->clear_ms >= b->hold_ms) {
                DEBUG_DEBUG(DEBUG_CATEGORY_STREAM, "RS probe expired without extra parity, rollback disarmed");
                b->probe_ms = 0;
            }
            return STREAM_RS_KEEP;
        }
        uint64_t step = (f + p) / 16 + 1;
        int spare = s->tx.safe_Bps > f + retry + b->limit.parity_Bps + step;
        unsigned delay = spare && b->hold_ms == RS_HOLD_MS ? 1000 : b->hold_ms;
        if (s->now_ms - b->clear_ms < delay) return STREAM_RS_KEEP;
        if (!b->probe_ms) {
            b->stable = b->limit; b->before_Bps = p; b->probe_ms = s->now_ms;
        }
        uint64_t next = b->limit.parity_Bps + step;
        if (next >= f * ETCP_RS_WIRE_CAP_PER_MILLE / 1000 || next > UINT32_MAX) {
            b->limit = (struct etcp_rs_budget){0}; decision = STREAM_RS_RELEASE;
        } else {
            b->limit.parity_Bps = (uint32_t)next; decision = STREAM_RS_PROBE;
        }
    }
    // Следующее решение опирается на полное окно после смены ограничения.
    b->samples[0] = *s; b->count = 1; b->clear_ms = 0;
    return decision;
}
