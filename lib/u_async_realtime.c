#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif
#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include "u_async.h"
#include "debug_config.h"

#ifdef __linux__
#include <errno.h>
#include <sched.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define UASYNC_RT_BURST_US 100000ULL
#define UASYNC_RT_SAMPLE_US 10000ULL
#define UASYNC_RT_PAUSE_US 1000

static _Thread_local struct {
    const char* role;
    uint64_t budget_us, next_sample_us, last_cpu_us, since_cpu_us;
    long switches;
} rt;

static void uasync_rt_check(void);

static uint64_t usage_cpu_us(const struct rusage* usage) {
    return ((uint64_t)usage->ru_utime.tv_sec + usage->ru_stime.tv_sec) * 1000000ULL
        + usage->ru_utime.tv_usec + usage->ru_stime.tv_usec;
}

static void uasync_rt_fallback(const char* reason, int error) {
    uasync_realtime_set_checkpoint(NULL);
    const struct sched_param normal = {0};
    if (sched_setscheduler(0, SCHED_OTHER | SCHED_RESET_ON_FORK, &normal) != 0) {
        const int reset_error = errno;
        DEBUG_ERROR(DEBUG_CATEGORY_SYS, "%s RT %s: %s, SCHED_OTHER failed: %s", rt.role, reason, strerror(error), strerror(reset_error));
    } else DEBUG_WARN(DEBUG_CATEGORY_SYS, "%s RT %s: %s, switched to SCHED_OTHER", rt.role, reason, strerror(error));
}

static void uasync_rt_start(long tid) {
    struct rlimit limit;
    struct rusage usage;
    if (getrlimit(RLIMIT_RTTIME, &limit) != 0) { uasync_rt_fallback("read CPU limit", errno); return; }
    const rlim_t effective = limit.rlim_cur < limit.rlim_max ? limit.rlim_cur : limit.rlim_max;
    // Учитываем мягкий предел тоже: SIGXCPU по умолчанию завершает процесс.
    uint64_t budget = UASYNC_RT_BURST_US;
    if (effective != RLIM_INFINITY && effective <= 2 * UASYNC_RT_BURST_US) {
        const uint64_t with_margin = (uint64_t)effective - effective / 4;
        if (with_margin < budget) budget = with_margin;
    }
    if (budget <= UASYNC_RT_PAUSE_US) { uasync_rt_fallback("CPU limit too short", ERANGE); return; }
    if (getrusage(RUSAGE_THREAD, &usage) != 0) { uasync_rt_fallback("read thread usage", errno); return; }
    rt.budget_us = budget; rt.last_cpu_us = rt.since_cpu_us = usage_cpu_us(&usage);
    rt.switches = usage.ru_nvcsw; rt.next_sample_us = 0;
    uasync_realtime_set_checkpoint(uasync_rt_check);
    DEBUG_INFO(DEBUG_CATEGORY_SYS, "%s RT guard tid=%ld budget_us=%llu pause_us=%d soft_us=%llu hard_us=%llu", rt.role, tid,
        (unsigned long long)budget, UASYNC_RT_PAUSE_US, (unsigned long long)limit.rlim_cur, (unsigned long long)limit.rlim_max);
}

static void uasync_rt_check(void) {
    const uint64_t now = get_time_us();
    if (now < rt.next_sample_us) return;
    struct rusage usage;
    if (getrusage(RUSAGE_THREAD, &usage) != 0) { uasync_rt_fallback("sample thread usage", errno); return; }
    uint64_t cpu_us = usage_cpu_us(&usage);
    // Блокировка могла произойти сразу после предыдущего замера. Берём верхнюю оценку CPU после неё.
    if (usage.ru_nvcsw != rt.switches) rt.since_cpu_us = rt.last_cpu_us;
    rt.switches = usage.ru_nvcsw; rt.last_cpu_us = cpu_us;
    if (cpu_us < rt.since_cpu_us) { uasync_rt_fallback("thread CPU clock regressed", ERANGE); return; }
    uint64_t busy_us = cpu_us - rt.since_cpu_us;
    if (busy_us >= rt.budget_us) {
        const struct timespec pause = {0, UASYNC_RT_PAUSE_US * 1000};
        if (nanosleep(&pause, NULL) != 0 && errno != EINTR) { uasync_rt_fallback("blocking pause", errno); return; }
        if (getrusage(RUSAGE_THREAD, &usage) != 0) { uasync_rt_fallback("verify blocking pause", errno); return; }
        if (usage.ru_nvcsw == rt.switches) { uasync_rt_fallback("pause did not block", EAGAIN); return; }
        // Сохраняем и небольшое CPU-время внутри pause: точка выхода из ядра недоступна.
        rt.since_cpu_us = cpu_us; rt.last_cpu_us = usage_cpu_us(&usage); rt.switches = usage.ru_nvcsw;
        DEBUG_DEBUG(DEBUG_CATEGORY_SYS, "%s RT yielded cpu_us=%llu pause_us=%d", rt.role, (unsigned long long)busy_us, UASYNC_RT_PAUSE_US);
        busy_us = rt.last_cpu_us - rt.since_cpu_us;
    }
    const uint64_t remaining_us = busy_us < rt.budget_us ? rt.budget_us - busy_us : 0;
    rt.next_sample_us = now + (remaining_us < UASYNC_RT_SAMPLE_US ? remaining_us : UASYNC_RT_SAMPLE_US);
}

#ifdef HAVE_UASYNC_RTKIT
#include <systemd/sd-bus.h>

static int uasync_rtkit_request(long tid, int preferred, struct rlimit budget) {
    static const char service[] = "org.freedesktop.RealtimeKit1";
    static const char path[] = "/org/freedesktop/RealtimeKit1";
    sd_bus* bus = NULL;
    sd_bus_error error = SD_BUS_ERROR_NULL;
    const char* phase = "open system bus";
    int result = sd_bus_open_system(&bus);
    if (result < 0) goto done;

    phase = "set bus timeout";
    result = sd_bus_set_method_call_timeout(bus, 250000);
    if (result < 0) goto done;

    int32_t max_priority = 0;
    phase = "MaxRealtimePriority";
    result = sd_bus_get_property_trivial(bus, service, path, service, phase, &error, 'i', &max_priority);
    if (result < 0) goto done;

    int64_t max_budget_us = 0;
    phase = "RTTimeUSecMax";
    result = sd_bus_get_property_trivial(bus, service, path, service, phase, &error, 'x', &max_budget_us);
    if (result < 0) goto done;
    if (max_priority < 2 || max_budget_us <= 0) {
        phase = "validate limits";
        result = -ERANGE;
        goto done;
    }

    // У RTKit hard limit общий для процесса. Сохраняем более строгие унаследованные значения.
    if (budget.rlim_max > (uint64_t)max_budget_us) {
        budget.rlim_max = (rlim_t)max_budget_us;
        if (budget.rlim_cur > budget.rlim_max) budget.rlim_cur = budget.rlim_max;
        phase = "setrlimit(RLIMIT_RTTIME)";
        if (setrlimit(RLIMIT_RTTIME, &budget) != 0) { result = -errno; goto done; }
        DEBUG_INFO(DEBUG_CATEGORY_SYS, "%s RTKit process CPU limit soft_us=%llu hard_us=%llu", rt.role,
                   (unsigned long long)budget.rlim_cur, (unsigned long long)budget.rlim_max);
    }

    // Оставляем хотя бы один уровень приоритета выше worker для аппаратного потока АЦП.
    int priority = preferred < max_priority ? preferred : max_priority - 1;
    phase = "MakeThreadRealtime";
    result = sd_bus_call_method(bus, service, path, service, phase, &error, NULL, "tu", (uint64_t)tid, (uint32_t)priority);
    if (result >= 0) result = priority;

done:
    if (result < 0) {
        DEBUG_WARN(DEBUG_CATEGORY_SYS, "%s SCHED_RR unavailable tid=%ld RTKit %s: %s",
                   rt.role, tid, phase, error.message ? error.message : strerror(-result));
    }
    sd_bus_error_free(&error);
    sd_bus_unref(bus);
    return result;
}
#endif

/* Настройка текущего рабочего потока и его собственной защиты от превышения RLIMIT_RTTIME. */
void uasync_request_realtime_worker(const char* role, int priority) {
    rt.role = role;
    const long tid = syscall(SYS_gettid);
    if (tid <= 0) {
        DEBUG_WARN(DEBUG_CATEGORY_SYS, "%s SCHED_RR gettid failed: %s", role, strerror(errno));
        return;
    }

    struct rlimit budget;
    if (getrlimit(RLIMIT_RTTIME, &budget) != 0) {
        DEBUG_WARN(DEBUG_CATEGORY_SYS, "%s SCHED_RR unavailable tid=%ld getrlimit(RLIMIT_RTTIME): %s", role, tid, strerror(errno));
        return;
    }
    if (!budget.rlim_cur) {
        DEBUG_WARN(DEBUG_CATEGORY_SYS, "%s SCHED_RR unavailable tid=%ld RLIMIT_RTTIME is zero", role, tid);
        return;
    }

    const int policy = SCHED_RR | SCHED_RESET_ON_FORK;
    const struct sched_param requested = {.sched_priority = priority};
    const char* source = "kernel";
    if (sched_setscheduler(0, policy, &requested) != 0) {
        const int error = errno;
#ifdef HAVE_UASYNC_RTKIT
        if (error == EPERM || error == EACCES) {
            priority = uasync_rtkit_request(tid, priority, budget);
            if (priority < 0) return;
            source = "RTKit";
        } else
#endif
        {
            DEBUG_WARN(DEBUG_CATEGORY_SYS, "%s SCHED_RR unavailable tid=%ld sched_setscheduler: %s", role, tid, strerror(error));
            return;
        }
    }

    int actual_policy = sched_getscheduler(0);
    struct sched_param actual;
    if (actual_policy < 0 || sched_getparam(0, &actual) != 0) {
        DEBUG_WARN(DEBUG_CATEGORY_SYS, "%s scheduling check failed tid=%ld: %s", role, tid, strerror(errno));
        return;
    }
    if (actual_policy != policy || actual.sched_priority != priority) {
        DEBUG_WARN(DEBUG_CATEGORY_SYS, "%s unexpected scheduling tid=%ld policy=%#x priority=%d requested=%d",
                   role, tid, actual_policy, actual.sched_priority, priority);
        const struct sched_param normal = {0};
        if (actual.sched_priority > 0 && sched_setscheduler(0, SCHED_OTHER | (actual_policy & SCHED_RESET_ON_FORK), &normal) != 0)
            DEBUG_ERROR(DEBUG_CATEGORY_SYS, "%s reset to SCHED_OTHER failed tid=%ld: %s", role, tid, strerror(errno));
        return;
    }
    DEBUG_INFO(DEBUG_CATEGORY_SYS, "%s thread policy=SCHED_RR tid=%ld priority=%d source=%s", role, tid, actual.sched_priority, source);
    uasync_rt_start(tid);
}
#endif

void uasync_request_realtime(void) {
#ifdef __linux__
    uasync_request_realtime_worker("uasync", 5);
#endif
}
