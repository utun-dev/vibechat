#include <pthread.h>
#include "../../lib/debug_config.h"
#include "../../lib/mem.h"
#include "stream_video_output_meter.h"

struct stream_video_output_meter {
    pthread_mutex_t lock; /* Только отметки и счётчики; без вызовов ядра под lock. */
    uint64_t last, peak;
    int64_t pts;
    unsigned refs;
    int active;
};

struct stream_video_output_meter *stream_video_output_meter_create(void) {
    struct stream_video_output_meter *m = u_calloc(1, sizeof(*m));
    if (!m) { DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "video output meter allocation failed"); return NULL; }
    int rc = pthread_mutex_init(&m->lock, NULL);
    if (rc) { DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "video output meter mutex failed rc=%d", rc); u_free(m); return NULL; }
    m->refs = 1; m->pts = -1; m->peak = UINT64_MAX;
    return m;
}

struct stream_video_output_meter *stream_video_output_meter_retain(struct stream_video_output_meter *m) {
    if (m) __atomic_add_fetch(&m->refs, 1, __ATOMIC_RELAXED);
    return m;
}

void stream_video_output_meter_release(struct stream_video_output_meter *m) {
    if (m && !__atomic_sub_fetch(&m->refs, 1, __ATOMIC_ACQ_REL)) { pthread_mutex_destroy(&m->lock); u_free(m); }
}

void stream_video_output_meter_active(struct stream_video_output_meter *m, int active) {
    if (!m) return;
    pthread_mutex_lock(&m->lock);
    m->active = active;
    if (!active) { m->last = 0; m->pts = -1; }
    pthread_mutex_unlock(&m->lock);
}

void stream_video_output_meter_frame(struct stream_video_output_meter *m, uint64_t at, int64_t pts) {
    if (!m || pts < 0) return;
    if (!at) { DEBUG_WARN(DEBUG_CATEGORY_STREAM, "video output meter monotonic clock unavailable"); return; }
    pthread_mutex_lock(&m->lock);
    if (m->active && at >= m->last) {
        if (m->last && (m->peak == UINT64_MAX || at - m->last > m->peak)) m->peak = at - m->last;
        m->last = at; m->pts = pts;
    }
    pthread_mutex_unlock(&m->lock);
}

struct stream_video_output_sample stream_video_output_meter_collect(struct stream_video_output_meter *m, uint64_t at, int ongoing) {
    struct stream_video_output_sample sample = {UINT64_MAX, -1};
    if (!m) return sample;
    pthread_mutex_lock(&m->lock);
    sample.pause_us = m->peak; sample.pts_us = m->pts;
    if (ongoing && m->last && at >= m->last && (sample.pause_us == UINT64_MAX || at - m->last > sample.pause_us))
        sample.pause_us = at - m->last;
    m->peak = UINT64_MAX;
    pthread_mutex_unlock(&m->lock);
    return sample;
}
