#include <pthread.h>
#include "../../lib/debug_config.h"
#include "../../lib/mem.h"
#include "stream_frame_meter.h"
#include "stream_latency.h"

#define FRAME_MARKS 512
#define LOSS_SAMPLES 512
struct loss_baseline {
    uint64_t id, repaired, unrepaired, seen;
};
struct stream_frame_meter {
    pthread_mutex_t lock; /* Короткое копирование отметок. RX не берёт lock. */
    unsigned refs;
    uint64_t rx, tail;
    struct stream_frame_mark marks[FRAME_MARKS];
    uint64_t loss_tail, loss_tick;
    struct stream_frame_loss loss, losses[LOSS_SAMPLES];
    struct loss_baseline *baselines;
    size_t baseline_count, baseline_capacity;
    int baseline_alloc_failed;
};

struct stream_frame_meter *stream_frame_meter_create(void) {
    struct stream_frame_meter *m = u_calloc(1, sizeof(*m));
    if (!m) { DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "frame meter allocation failed"); return NULL; }
    int rc = pthread_mutex_init(&m->lock, NULL);
    if (rc) { DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "frame meter mutex failed rc=%d", rc); u_free(m); return NULL; }
    m->refs = 1;
    return m;
}

struct stream_frame_meter *stream_frame_meter_retain(struct stream_frame_meter *m) {
    if (m) __atomic_add_fetch(&m->refs, 1, __ATOMIC_RELAXED);
    return m;
}

void stream_frame_meter_release(struct stream_frame_meter *m) {
    if (m && !__atomic_sub_fetch(&m->refs, 1, __ATOMIC_ACQ_REL)) {
        pthread_mutex_destroy(&m->lock); u_free(m->baselines); u_free(m);
    }
}

void stream_frame_meter_rx(struct stream_frame_meter *m, size_t bytes) {
    if (m && __atomic_load_n(&m->refs, __ATOMIC_RELAXED) > 1) __atomic_add_fetch(&m->rx, bytes, __ATOMIC_RELAXED);
}

void stream_frame_meter_mark(struct stream_frame_meter *m, uint64_t pts, uint64_t id, uint32_t generation, enum stream_frame_kind kind) {
    if (!m || __atomic_load_n(&m->refs, __ATOMIC_RELAXED) == 1) return;
    uint64_t at = stream_latency_now();
    if (!at) { DEBUG_WARN(DEBUG_CATEGORY_STREAM, "frame meter monotonic clock unavailable"); return; }
    pthread_mutex_lock(&m->lock);
    m->marks[m->tail % FRAME_MARKS] = (struct stream_frame_mark){at, pts, id, generation, kind};
    __atomic_add_fetch(&m->tail, 1, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&m->lock);
}

uint64_t stream_frame_meter_bytes(const struct stream_frame_meter *m) { return __atomic_load_n(&m->rx, __ATOMIC_RELAXED); }
uint64_t stream_frame_meter_tail(const struct stream_frame_meter *m) { return __atomic_load_n(&m->tail, __ATOMIC_ACQUIRE); }

size_t stream_frame_meter_read(struct stream_frame_meter *m, uint64_t *cursor, uint64_t until, struct stream_frame_mark *out,
                               size_t capacity, uint64_t *lost) {
    if (pthread_mutex_trylock(&m->lock)) return 0;
    uint64_t tail = stream_frame_meter_tail(m);
    if (tail - *cursor > FRAME_MARKS) {
        *lost += tail - *cursor - FRAME_MARKS;
        *cursor = tail - FRAME_MARKS;
    }
    size_t n = 0;
    while (n < capacity && *cursor < tail && m->marks[*cursor % FRAME_MARKS].at <= until) {
        out[n++] = m->marks[*cursor % FRAME_MARKS]; ++*cursor;
    }
    pthread_mutex_unlock(&m->lock);
    return n;
}

int stream_frame_meter_loss_begin(struct stream_frame_meter *m, uint64_t at) {
    if (!m) return 0;
    if (__atomic_load_n(&m->refs, __ATOMIC_RELAXED) == 1) {
        m->baseline_count = 0; m->loss.at = 0;
        return 0;
    }
    if (!at || at <= m->loss.at) {
        DEBUG_WARN(DEBUG_CATEGORY_STREAM, "frame meter loss clock invalid at=%llu previous=%llu",
            (unsigned long long)at, (unsigned long long)m->loss.at);
        return 0;
    }
    m->loss = (struct stream_frame_loss){.previous = m->loss.at, .at = at};
    ++m->loss_tick;
    return 1;
}

void stream_frame_meter_loss_observe(struct stream_frame_meter *m, uint64_t id, uint64_t repaired, uint64_t unrepaired) {
    size_t i = 0;
    while (i < m->baseline_count && m->baselines[i].id != id) ++i;
    if (i < m->baseline_count && m->baselines[i].seen == m->loss_tick) return; /* Несколько частей на одном соединении. */
    ++m->loss.connections;
    if (i < m->baseline_count) {
        const struct loss_baseline *b = &m->baselines[i];
        if (repaired >= b->repaired && unrepaired >= b->unrepaired) {
            m->loss.repaired += repaired - b->repaired; m->loss.unrepaired += unrepaired - b->unrepaired;
            ++m->loss.measured;
        } else DEBUG_WARN(DEBUG_CATEGORY_STREAM, "frame meter loss counters regressed conn=%llx repaired=%llu->%llu unrepaired=%llu->%llu",
            (unsigned long long)id, (unsigned long long)b->repaired, (unsigned long long)repaired,
            (unsigned long long)b->unrepaired, (unsigned long long)unrepaired);
    } else {
        if (i == m->baseline_capacity) {
            const size_t capacity = i ? i * 2 : 8;
            struct loss_baseline *entries = u_realloc(m->baselines, capacity * sizeof(*entries));
            if (!entries) {
                if (!m->baseline_alloc_failed) DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "frame meter loss baseline allocation failed capacity=%zu", capacity);
                m->baseline_alloc_failed = 1;
                return;
            }
            m->baseline_alloc_failed = 0;
            m->baselines = entries; m->baseline_capacity = capacity;
        }
        ++m->baseline_count;
    }
    m->baselines[i] = (struct loss_baseline){id, repaired, unrepaired, m->loss_tick};
}

void stream_frame_meter_loss_end(struct stream_frame_meter *m) {
    size_t kept = 0;
    for (size_t i = 0; i < m->baseline_count; ++i)
        if (m->baselines[i].seen == m->loss_tick) m->baselines[kept++] = m->baselines[i];
    m->baseline_count = kept;
    pthread_mutex_lock(&m->lock);
    m->losses[m->loss_tail % LOSS_SAMPLES] = m->loss;
    __atomic_add_fetch(&m->loss_tail, 1, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&m->lock);
}

uint64_t stream_frame_meter_loss_tail(const struct stream_frame_meter *m) { return __atomic_load_n(&m->loss_tail, __ATOMIC_ACQUIRE); }

size_t stream_frame_meter_loss_read(struct stream_frame_meter *m, uint64_t *cursor, uint64_t until, struct stream_frame_loss *out,
                                    size_t capacity, uint64_t *lost) {
    if (pthread_mutex_trylock(&m->lock)) return 0;
    const uint64_t tail = stream_frame_meter_loss_tail(m);
    if (tail - *cursor > LOSS_SAMPLES) { *lost += tail - *cursor - LOSS_SAMPLES; *cursor = tail - LOSS_SAMPLES; }
    size_t n = 0;
    while (n < capacity && *cursor < tail && m->losses[*cursor % LOSS_SAMPLES].at <= until) {
        out[n++] = m->losses[*cursor % LOSS_SAMPLES]; ++*cursor;
    }
    pthread_mutex_unlock(&m->lock);
    return n;
}
