#include <math.h>
#include <string.h>

#include "../../lib/debug_config.h"
#include "stream_reserve.h"

void stream_reserve_add(struct stream_reserve_histogram *h, int64_t now, int64_t from, int64_t to, int64_t half) {
    if (!h || now < 0 || from < 0 || to < from || half < 0 || now < h->updated_us) {
        DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "reserve histogram invalid time=%lld from=%lld to=%lld half=%lld",
                    (long long)now, (long long)from, (long long)to, (long long)half);
        return;
    }
    const double weight = half ? exp2(-(double)(now - h->updated_us) / half) : 1.;
    h->updated_us = now;
    for (unsigned i = 0; i <= STREAM_RESERVE_MAX_MS; ++i) {
        const int64_t reserve = i * 1000;
        const int64_t covered = from > reserve ? from : reserve;
        const int64_t added = to > covered ? to - covered : 0;
        h->gap_us[i] = h->gap_us[i] * weight + added;
        h->total_us[i] += added;
    }
}

int64_t stream_reserve_select(const struct stream_reserve_histogram *h, double price, unsigned cap) {
    if (!h || !(price >= 0)) {
        DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "reserve histogram invalid price=%f", price);
        return 0;
    }
    /* Части одного провала могут иметь разный возраст. При равенстве оставляем меньший запас. */
    unsigned best = 0;
    double score = h->gap_us[0];
    for (unsigned i = 1; i <= cap && i <= STREAM_RESERVE_MAX_MS; ++i) {
        const double cost = h->gap_us[i] + i * 1000 * price;
        if (cost < score) { best = i; score = cost; }
    }
    return best * 1000;
}

int64_t stream_reserve_observe(struct stream_reserve *r, int64_t now, int64_t edge, int64_t cover,
                               int64_t base, int smooth, uint64_t id, const char *track) {
    if (!r || now < 0 || cover < 0 || base < 0 || !track) {
        DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "reserve invalid id=%llu now=%lld cover=%lld base=%lld",
                    (unsigned long long)id, (long long)now, (long long)cover, (long long)base);
        return 0;
    }
    if (edge < 0 || !r->initialized || now < r->sample_us || edge < r->edge_us || now - r->sample_us > 1000000) {
        if (r->initialized && edge >= 0)
            DEBUG_WARN(DEBUG_CATEGORY_STREAM, "reserve reanchor id=%llu track=%s wall_delta=%lld edge_delta=%lld",
                       (unsigned long long)id, track, (long long)(now - r->sample_us), (long long)(edge - r->edge_us));
        memset(r, 0, sizeof(*r));
        r->initialized = edge >= 0;
        r->at_us = r->sample_us = r->history.updated_us = now;
        r->edge_us = edge;
        if (r->initialized) r->minimum_us = now - edge;
        return 0;
    }
    r->sample_us = now;
    int64_t from = 0, to = 0;
    if (edge > r->edge_us) {
        /* На предыдущем крае расписание исчерпалось в edge + minimum + cover.
         * Сдвиг между часами узлов сокращается. Паузы и ускорение самого плеера
         * не входят в наблюдение. Новая пачка не скрывает провал перед ней. */
        const int64_t floor = r->have_previous && r->previous_us < r->minimum_us ? r->previous_us : r->minimum_us;
        const int64_t lag = now - edge;
        const int64_t depth = now - r->edge_us - floor - cover;
        if (depth > r->peak_us) {
            from = r->peak_us;
            to = r->peak_us = depth;
        }
        if (depth <= 0 || lag <= floor) r->peak_us = 0;
        if (now / 1000000 != r->at_us / 1000000) {
            r->previous_us = r->minimum_us;
            r->have_previous = 1;
            r->minimum_us = lag;
        } else if (lag < r->minimum_us) r->minimum_us = lag;
        r->at_us = now;
        r->edge_us = edge;
    }
    if (to == 0 && now - r->history.updated_us < 50000) return r->target_us;
    stream_reserve_add(&r->history, now, from, to, smooth ? 20000000 : 4000000);
    /* На коротком пути бережём задержку. В Low Latency одиночный разрыв
     * не окупает даже первый шаг. Без достоверной сетевой метки base — локальная часть. */
    const unsigned cap = base >= 300000 ? STREAM_RESERVE_MAX_MS : (unsigned)((base + 9999) / 10000);
    const double price = smooth ? 0.6 : 1.1;
    const int64_t selected = stream_reserve_select(&r->history, price, cap);
    if (selected != r->target_us || now - r->reported_us >= 1000000) {
        const double *g = r->history.gap_us;
        DEBUG_DEBUG(DEBUG_CATEGORY_STREAM,
                    "reserve histogram id=%llu track=%s base_us=%lld cover_us=%lld depth_us=%lld cap_ms=%u "
                    "gap_us[0,1,5,10,20,30]=%.0f,%.0f,%.0f,%.0f,%.0f,%.0f total0_us=%lld hold_us=%lld previous_us=%lld",
                    (unsigned long long)id, track, (long long)base, (long long)cover, (long long)to, cap,
                    g[0], g[1], g[5], g[10], g[20], g[30], (long long)r->history.total_us[0], (long long)selected, (long long)r->target_us);
        r->reported_us = now;
    }
    r->target_us = selected;
    return selected;
}
