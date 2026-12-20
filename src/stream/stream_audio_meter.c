#include <pthread.h>
#include "../../lib/debug_config.h"
#include "../../lib/mem.h"
#include "stream_audio_meter.h"

struct meter_interval {
    uint64_t observed, missing, starts, peak; /* Кадры выхода, starts — число эпизодов. */
    int paused; /* Незавершённый эпизод на последнем кванте интервала. */
};

struct stream_audio_meter {
    pthread_mutex_t lock; /* Только управление ссылками и снятие отчёта. */
    unsigned refs;
    int64_t ready_us;
    unsigned slot; /* Бит 0 — текущий интервал, бит 1 — consumer обновляет его. */
    unsigned overlap; /* Одновременный вывод из двух потоков одного reader, для диагностики вне RT. */
    unsigned reset; /* Прервать текущий эпизод перед следующим квантом. */
    uint64_t current; /* Только PCM consumer. Сохраняет длину паузы между интервалами. */
    struct meter_interval intervals[2];
};

struct stream_audio_meter *stream_audio_meter_create(void) {
    struct stream_audio_meter *m = u_calloc(1, sizeof(*m));
    if (!m) { DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "audio meter allocation failed"); return NULL; }
    int err = pthread_mutex_init(&m->lock, NULL);
    if (err) { DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "audio meter mutex failed error=%d", err); u_free(m); return NULL; }
    m->ready_us = -1; m->refs = 1;
    return m;
}

struct stream_audio_meter *stream_audio_meter_retain(struct stream_audio_meter *m) {
    if (m) { pthread_mutex_lock(&m->lock); m->refs++; pthread_mutex_unlock(&m->lock); }
    return m;
}

void stream_audio_meter_release(struct stream_audio_meter *m) {
    if (!m) return;
    pthread_mutex_lock(&m->lock);
    unsigned refs = --m->refs;
    pthread_mutex_unlock(&m->lock);
    if (!refs) { pthread_mutex_destroy(&m->lock); u_free(m); }
}

void stream_audio_meter_ready(struct stream_audio_meter *m, int64_t end_us) {
    if (!m) return;
    __atomic_store_n(&m->ready_us, end_us, __ATOMIC_RELEASE);
    if (end_us < 0) stream_audio_meter_reset(m);
}

void stream_audio_meter_reset(struct stream_audio_meter *m) {
    if (m) __atomic_store_n(&m->reset, 1, __ATOMIC_RELEASE);
}

void stream_audio_meter_output(struct stream_audio_meter *m, int64_t fed_us, unsigned pcm, unsigned missing, int underrun) {
    if (!m) return;
    /* Один consumer у reader. Он не ждёт ядро даже при одновременном снятии отчёта. */
    const unsigned slot = __atomic_fetch_or(&m->slot, 2, __ATOMIC_ACQUIRE);
    if (slot & 2) {
        __atomic_add_fetch(&m->overlap, 1, __ATOMIC_RELAXED);
        return;
    }
    struct meter_interval *s = &m->intervals[slot];
    const unsigned reset = __atomic_exchange_n(&m->reset, 0, __ATOMIC_ACQUIRE);
    const int64_t ready = __atomic_load_n(&m->ready_us, __ATOMIC_ACQUIRE);
    if (reset || pcm || ready < 0) m->current = 0;
    if (ready >= 0) {
        s->observed += pcm + missing;
        if (missing && (m->current || (underrun && fed_us >= ready))) {
            if (!m->current) s->starts++;
            m->current += missing; s->missing += missing;
            if (m->current > s->peak) s->peak = m->current;
        }
    }
    s->paused = m->current != 0;
    __atomic_store_n(&m->slot, slot, __ATOMIC_RELEASE);
}

void stream_audio_meter_collect(struct stream_audio_meter *m, struct stream_stat_sample *report, int active) {
    if (!m) return;
    pthread_mutex_lock(&m->lock);
    /* Переключаем интервал строго между квантами. После обмена старый слот целиком принадлежит ядру. */
    unsigned slot = __atomic_load_n(&m->slot, __ATOMIC_RELAXED) & 1;
    while (!__atomic_compare_exchange_n(&m->slot, &slot, slot ^ 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) slot &= 1;
    struct meter_interval *s = &m->intervals[slot];
    /* Округляем вверх: даже пропуск части одного callback виден в миллисекундах. */
    report->v[ST_AUDIO_OBSERVED] += (s->observed + 47) / 48;
    report->v[ST_PAUSE_MS] += (s->missing + 47) / 48;
    report->v[ST_PAUSES] += s->starts;
    uint64_t peak_ms = (s->peak + 47) / 48;
    if (peak_ms > report->v[ST_PAUSE_MAX]) report->v[ST_PAUSE_MAX] = peak_ms;
    if (active && s->observed && s->paused && !__atomic_load_n(&m->reset, __ATOMIC_ACQUIRE)) report->v[ST_PAUSED] = 1;
    *s = (struct meter_interval){0};
    pthread_mutex_unlock(&m->lock);
    const unsigned overlap = __atomic_exchange_n(&m->overlap, 0, __ATOMIC_RELAXED);
    if (overlap) DEBUG_WARN(DEBUG_CATEGORY_STREAM, "audio meter concurrent consumers skipped_blocks=%u", overlap);
}
