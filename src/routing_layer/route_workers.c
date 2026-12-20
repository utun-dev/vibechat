/* Один mutex защищает только передачу владения. Тяжёлые операции выполняются без него. */
#include <pthread.h>
#include <sodium.h>
#include <string.h>
#if defined(__linux__) && !defined(__ANDROID__)
#include <sched.h>
#endif
#include "route_workers.h"
#include "utun_instance.h"
#include "../../lib/debug_config.h"
#include "../../lib/mem.h"
#include "../../lib/u_async.h"

struct route_worker {
    struct route_workers* pool;
    pthread_t thread;
    pthread_cond_t available;
    struct route_task *current, *next;
    struct route_codec codec;
    uint64_t jobs, busy_us, wait_us;
};

struct route_workers {
    struct UASYNC* ua;
    pthread_mutex_t lock;
    struct route_task *first, *last;
    struct posted_task* posted;
    route_results_fn done;
    void* arg;
    struct SC_MYKEYS keys;
    uint8_t secret[crypto_sign_ed25519_SECRETKEYBYTES];
    unsigned count, cursor, active, peak, waiting, ready, posts;
    uint64_t last_report;
    int stop;
    struct route_worker threads[];
};

static void report(struct route_workers* p, uint64_t now) {
    uint64_t span = now - p->last_report;
    if (span < 1000000 || !debug_should_output(DEBUG_LEVEL_DEBUG, DEBUG_CATEGORY_CRYPTO)) return;
    p->last_report = now;
    struct { uint64_t jobs, work, wait; } stats[64];
    pthread_mutex_lock(&p->lock);
    unsigned peak = p->peak, queued = p->waiting, active = p->active, posts = p->posts;
    p->peak = active; p->posts = 0;
    for (unsigned i = 0; i < p->count; ++i) {
        struct route_worker* w = &p->threads[i];
        stats[i].jobs = w->jobs; stats[i].work = w->busy_us; stats[i].wait = w->wait_us;
        w->jobs = w->busy_us = w->wait_us = 0;
    }
    pthread_mutex_unlock(&p->lock);
    DEBUG_DEBUG(DEBUG_CATEGORY_CRYPTO, "router pool: active=%u waiting=%u peak_parallel=%u posts=%u", active, queued, peak, posts);
    for (unsigned i = 0; i < p->count; ++i)
        DEBUG_DEBUG(DEBUG_CATEGORY_CRYPTO, "router worker=%u jobs=%llu busy=%.1f%% avg_work_us=%.1f avg_wait_us=%.1f",
            i, (unsigned long long)stats[i].jobs, 100.0 * stats[i].work / span,
            stats[i].jobs ? (double)stats[i].work / stats[i].jobs : 0, stats[i].jobs ? (double)stats[i].wait / stats[i].jobs : 0);
}

/* uasync освобождает posted_task после возврата. Следующая публикация получит новый резерв. */
static void deliver(void* arg) {
    struct route_workers* p = arg;
    pthread_mutex_lock(&p->lock);
    struct route_task* results = p->first;
    p->first = p->last = NULL;
    p->posted = NULL; p->ready = 0;
    pthread_mutex_unlock(&p->lock);
    report(p, get_time_us());
    p->done(p->arg, results);
}

static void* run(void* arg) {
    struct route_worker* w = arg;
    struct route_workers* p = w->pool;
    pthread_mutex_lock(&p->lock);
    for (;;) {
        while (!w->current && !p->stop) pthread_cond_wait(&w->available, &p->lock);
        if (p->stop) break;
        struct route_task* task = w->current;
        if (++p->active > p->peak) p->peak = p->active;
        pthread_mutex_unlock(&p->lock);

        uint64_t start = get_time_us();
        route_crypto_process(&w->codec, task);
        task->finished_us = get_time_us();

        pthread_mutex_lock(&p->lock);
        w->jobs++; w->busy_us += task->finished_us - start; w->wait_us += start - task->queued_us;
        p->active--;
        if (w->next) p->waiting--;
        w->current = w->next; w->next = NULL;
        task->completed_next = NULL;
        if (p->last) p->last->completed_next = task;
        else p->first = task;
        p->last = task; p->ready++;
        if (!p->posted && !p->stop) {
            /* Резерв есть у каждого принятого задания, в том числе у второго в паре. */
            p->posted = task->notification; task->notification = NULL;
            p->posts++;
            uasync_post_reserved(p->ua, p->posted);
        }
    }
    pthread_mutex_unlock(&p->lock);
    return NULL;
}

struct route_workers* route_workers_create(struct UTUN_INSTANCE* inst, unsigned count, route_results_fn done, void* arg) {
    if (!inst || !inst->ua || !done || !count || count > 64) {
        DEBUG_ERROR(DEBUG_CATEGORY_CRYPTO, "invalid router worker count=%u or owner", count); return NULL;
    }
    struct route_workers* p = u_calloc(1, sizeof(*p) + count * sizeof(*p->threads));
    if (!p) { DEBUG_ERROR(DEBUG_CATEGORY_CRYPTO, "router pool allocation failed"); return NULL; }
    p->ua = inst->ua; p->done = done; p->arg = arg; p->keys = inst->my_keys;
    uint8_t public_key[32];
    if (sodium_init() < 0 || crypto_sign_ed25519_seed_keypair(public_key, p->secret, inst->my_ed25519_privkey)) {
        DEBUG_ERROR(DEBUG_CATEGORY_CRYPTO, "router Ed25519 preparation failed"); goto fail;
    }
    int rc = pthread_mutex_init(&p->lock, NULL);
    if (rc) { DEBUG_ERROR(DEBUG_CATEGORY_CRYPTO, "router pool mutex error=%d", rc); goto fail; }
    pthread_attr_t* attr = NULL;
#if defined(__linux__) && !defined(__ANDROID__)
    pthread_attr_t settings;
    rc = pthread_attr_init(&settings);
    if (!rc) {
        attr = &settings;
        const struct sched_param priority = {.sched_priority = 0};
        rc = pthread_attr_setschedpolicy(attr, SCHED_OTHER);
        if (!rc) rc = pthread_attr_setschedparam(attr, &priority);
        if (!rc) rc = pthread_attr_setinheritsched(attr, PTHREAD_EXPLICIT_SCHED);
    }
#endif
    for (; !rc && p->count < count; ++p->count) {
        struct route_worker* w = &p->threads[p->count];
        w->pool = p; w->codec.keys = &p->keys; w->codec.secret = p->secret;
        rc = pthread_cond_init(&w->available, NULL);
        if (rc) break;
        rc = pthread_create(&w->thread, attr, run, w);
        if (rc) { pthread_cond_destroy(&w->available); break; }
    }
    if (attr) pthread_attr_destroy(attr);
    if (rc) {
        DEBUG_ERROR(DEBUG_CATEGORY_CRYPTO, "router worker creation failed index=%u error=%d", p->count, rc);
        route_workers_destroy(p); return NULL;
    }
    p->last_report = get_time_us();
    DEBUG_INFO(DEBUG_CATEGORY_CRYPTO, "router crypto started workers=%u waiting_per_worker=1 window=%u", count, count * 2);
    return p;
fail:
    sodium_memzero(p, sizeof(*p)); u_free(p); return NULL;
}

int route_workers_submit(struct route_workers* p, struct route_task* task) {
    pthread_mutex_lock(&p->lock);
    if (p->first || p->waiting == p->count || p->stop) {
        pthread_mutex_unlock(&p->lock); return -2;
    }
    unsigned selected = p->count;
    for (unsigned n = 0; n < p->count; ++n) {
        unsigned i = (p->cursor + n) % p->count;
        struct route_worker* w = &p->threads[i];
        if (!w->current) { selected = i; break; }
        if (!w->next && selected == p->count) selected = i;
    }
    struct posted_task* post = u_malloc(sizeof(*post));
    if (!post) {
        pthread_mutex_unlock(&p->lock);
        DEBUG_ERROR(DEBUG_CATEGORY_CRYPTO, "router completion allocation failed"); return -1;
    }
    *post = (struct posted_task){.callback = deliver, .arg = p};
    task->notification = post; task->queued_us = get_time_us(); task->worker = selected;
    struct route_worker* w = &p->threads[selected];
    p->cursor = (selected + 1) % p->count;
    if (w->current) { w->next = task; p->waiting++; }
    else { w->current = task; pthread_cond_signal(&w->available); }
    pthread_mutex_unlock(&p->lock);
    return 0;
}

unsigned route_workers_ready(struct route_workers* p) {
    if (!p) return 0;
    pthread_mutex_lock(&p->lock);
    unsigned ready = p->ready;
    pthread_mutex_unlock(&p->lock);
    return ready;
}

void route_task_clear(struct route_task* task) {
    u_free(task->notification); task->notification = NULL;
    u_free(task->output); task->output = NULL;
}

void route_workers_destroy(struct route_workers* p) {
    if (!p) return;
    pthread_mutex_lock(&p->lock);
    p->stop = 1;
    for (unsigned i = 0; i < p->count; ++i) pthread_cond_signal(&p->threads[i].available);
    pthread_mutex_unlock(&p->lock);
    for (unsigned i = 0; i < p->count; ++i) {
        pthread_join(p->threads[i].thread, NULL);
        pthread_cond_destroy(&p->threads[i].available);
    }
    if (p->posted && uasync_cancel_post(p->ua, p->posted) != ERR_OK)
        DEBUG_ERROR(DEBUG_CATEGORY_CRYPTO, "router pool could not cancel completion");
    DEBUG_INFO(DEBUG_CATEGORY_CRYPTO, "router crypto stopped workers=%u ready=%u waiting=%u", p->count, p->ready, p->waiting);
    pthread_mutex_destroy(&p->lock);
    sodium_memzero(p, sizeof(*p) + p->count * sizeof(*p->threads));
    u_free(p);
}
