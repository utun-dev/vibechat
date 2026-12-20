#include "stream_latency.h"
#include "../utun_instance.h"
#include "../ntp_time.h"
#include "../../lib/u_async.h"
#include <stdlib.h>
#include <time.h>
#if defined(__linux__) && !defined(__ANDROID__)
#include <sys/timex.h>
#endif

uint64_t stream_latency_now(void) {
#ifdef _WIN32
    return get_time_us();
#else
    struct timespec time;
    if (clock_gettime(CLOCK_MONOTONIC, &time) != 0) return 0;
    return (uint64_t)time.tv_sec * 1000000 + time.tv_nsec / 1000;
#endif
}

uint64_t stream_latency_unix(struct UTUN_INSTANCE *inst, struct stream_latency_clock *clock, uint64_t now) {
    if (!now) return 0;
    const struct NTP_TIME *ntp = &inst->ntp;
    const struct ntp_time_offset *server = &ntp->offsets[NTP_TIME_SERVER];
    uint64_t tb = get_time_tb();
    int current = ntp->source == NTP_TIME_SERVER && server->valid && server->fresh && server->received_tb && tb >= server->received_tb
        && tb - server->received_tb <= (uint64_t)ntp->resync_interval_sec * 20000;
#if defined(__linux__) && !defined(__ANDROID__)
    if (!current && (!clock->checked || now - clock->checked >= 1000000)) {
        struct timex tx = {0};
        int state = adjtimex(&tx);
        clock->system_synced = state >= 0 && state != TIME_ERROR;
        clock->checked = now;
    }
#endif
    int64_t utc = current ? ntp_time_get_us(inst) : clock->system_synced ? ntp_time_get_us(NULL) : 0;
    uint64_t previous = clock->unix_us, elapsed = now - clock->mono;
    clock->mono = now; clock->unix_us = utc > 0 ? (uint64_t)utc : 0;
    if (!clock->unix_us || !previous) return 0;
    int64_t difference = utc - (int64_t)previous;
    if (elapsed > INT64_MAX || difference < 0 || llabs(difference - (int64_t)elapsed) > 5000) return 0;
    return clock->unix_us;
}
