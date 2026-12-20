#include "etcp_bbr.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include "../lib/debug_config.h"

#define MSEG(s) do { test_total++; printf("TEST %d: %-50s ", test_total, s); fflush(stdout); } while(0)
#define PASS()  do { puts("PASS"); test_passed++; } while(0)
#define FAIL(m) do { printf("FAIL: %s\n", m); test_failed++; return -1; } while(0)

static int test_total   = 0;
static int test_passed  = 0;
static int test_failed  = 0;

static uint32_t g_cwnd;
static uint32_t g_pacing;

static uint32_t run_ack_ex(struct bbr* bbr, uint32_t acked, uint32_t rtt_us,
                            int app, int lost, uint32_t inflight, uint32_t prior_del)
{
    bbr->now_tb += rtt_us / 100;
    struct bbr_rate_sample rs = {
        .delivered = acked, .interval_us = rtt_us, .rtt_us = rtt_us,
        .acked_bytes = acked, .prior_delivered = prior_del,
        .tx_in_flight = inflight > 0 ? inflight : acked,
        .lost = lost, .is_app_limited = app,
    };
    bbr_main(bbr, &rs, &g_cwnd, &g_pacing, 1400, inflight, inflight >= g_cwnd);
    return g_cwnd;
}

static uint32_t run_ack(struct bbr* bbr, uint32_t acked, uint32_t rtt_us,
                         int app, int lost, uint32_t inflight)
{ return run_ack_ex(bbr, acked, rtt_us, app, lost, inflight, bbr->delivered); }

/* --- tests --- */

/* Одинаковая доставка байтов обязана давать одну скорость независимо от MTU. */
static int test_byte_rate(void) {
    MSEG("byte rate and BDP are independent of MSS");
    const uint32_t sizes[] = {576, 1400};
    for (unsigned i = 0; i < sizeof(sizes)/sizeof(sizes[0]); i++) {
        struct bbr s = { .now_tb = 10000 }; bbr_init(&s);
        s.mode = BBR_PROBE_BW; s.full_bw_reached = 1; s.cycle_idx = BBR_BW_PROBE_CRUISE;
        s.cycle_mstamp_tb = s.now_tb; s.probe_wait_us = 2000000;
        uint32_t cwnd = 100000, pacing = 0;
        struct bbr_rate_sample rs = { .delivered = 10000, .interval_us = 10000, .rtt_us = 20000,
            .acked_bytes = 1000, .tx_in_flight = 40000 };
        bbr_main(&s, &rs, &cwnd, &pacing, sizes[i], 40000, 0);
        DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "BBR byte sample: MSS=%u delivered=10000 interval_us=10000 pace=%u cwnd=%u",
            sizes[i], pacing, cwnd);
        if (pacing != 990000) FAIL("1MB/s delivery must produce 990000B/s cruise pacing");
        if (cwnd != 41000) FAIL("1MB/s at 20ms RTT must give 40000 bytes of BDP allowance and 1000 bytes for ACK aggregation");
    }
    PASS(); return 0;
}

/* Байтовый Q16 сохраняет многогигабитные скорости; выход uint32 насыщается, а не оборачивается. */
static int test_large_rate(void) {
    MSEG("multi-gigabit rate and pacing saturation");
    const uint32_t intervals[] = {5, 1}, expected[] = {1980000000, UINT32_MAX};
    for (unsigned i = 0; i < 2; i++) {
        struct bbr s = { .now_tb = 10000 }; bbr_init(&s);
        s.mode = BBR_PROBE_BW; s.full_bw_reached = 1; s.cycle_idx = BBR_BW_PROBE_CRUISE;
        s.cycle_mstamp_tb = s.now_tb; s.probe_wait_us = 2000000;
        uint32_t cwnd = 100000, pacing = 0;
        struct bbr_rate_sample rs = { .delivered = 10000, .interval_us = intervals[i], .rtt_us = 20000,
            .acked_bytes = 1000, .tx_in_flight = 40000 };
        bbr_main(&s, &rs, &cwnd, &pacing, 1400, 40000, 0);
        DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "BBR high rate: interval_us=%u pacing=%u expected=%u", intervals[i], pacing, expected[i]);
        if (pacing != expected[i]) FAIL("high rate was truncated or wrapped");
    }
    PASS(); return 0;
}

/* PROBE_UP должен добавлять один MSS за подтверждённое окно, а не один байт. */
static int test_probe_growth_bytes(void) {
    MSEG("PROBE_UP grows one MSS per acknowledged window");
    struct bbr s = { .now_tb = 10000 }; bbr_init(&s);
    s.mode = BBR_PROBE_BW; s.full_bw_reached = 1; s.cycle_idx = BBR_BW_PROBE_REFILL;
    s.inflight_hi = 56000; s.bw_hi[0] = (uint32_t)(560000ULL * BW_UNIT / 1000000);
    s.min_rtt_us = s.probe_rtt_min_us = 100000;
    uint32_t cwnd = 56000, pacing = 0;
    struct bbr_rate_sample rs = { .delivered = 1400, .interval_us = 10000, .rtt_us = 100000,
        .acked_bytes = 1400, .tx_in_flight = 56000 };
    bbr_main(&s, &rs, &cwnd, &pacing, 1400, 56000, 1);
    if (s.cycle_idx != BBR_BW_PROBE_UP) FAIL("REFILL did not start UP");
    for (unsigned i = 0; i < 40; i++) {
        s.now_tb += 10; rs.tx_in_flight = cwnd;
        bbr_main(&s, &rs, &cwnd, &pacing, 1400, cwnd, 1);
    }
    DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "BBR probe growth: initial=56000 acknowledged=56000 inflight_hi=%u", s.inflight_hi);
    if (s.inflight_hi != 57400) FAIL("one acknowledged window must raise inflight_hi by 1400 bytes");
    PASS(); return 0;
}

static int test_probe_packet_budget(void) {
    MSEG("PROBE_UP reserves two MSS; Reno rounds use packets");
    struct bbr s = { .now_tb = 10000 }; bbr_init(&s);
    s.mode = BBR_PROBE_BW; s.full_bw_reached = 1; s.cycle_idx = BBR_BW_PROBE_UP;
    uint32_t cwnd = 100000, pacing = 0;
    struct bbr_rate_sample rs = { .delivered = 10000, .interval_us = 10000, .rtt_us = 20000,
        .acked_bytes = 1000, .tx_in_flight = 40000 };
    bbr_main(&s, &rs, &cwnd, &pacing, 1400, 40000, 0);
    if (cwnd != 43800) FAIL("two MSS probing reserve must add 2800 bytes to 41000");
    memset(&s, 0, sizeof(s)); s.now_tb = 10000; bbr_init(&s);
    s.mode = BBR_PROBE_BW; s.full_bw_reached = 1; s.cycle_idx = BBR_BW_PROBE_CRUISE;
    s.min_rtt_us = s.probe_rtt_min_us = 14000;
    s.bw_hi[0] = BW_UNIT; s.rounds_since_probe = 9; s.cycle_mstamp_tb = s.now_tb; s.probe_wait_us = 2000000;
    cwnd = 56000; pacing = 0; rs.rtt_us = 14000;
    bbr_main(&s, &rs, &cwnd, &pacing, 1400, 14000, 0);
    if (s.cycle_idx != BBR_BW_PROBE_REFILL) FAIL("ten-packet BDP should probe after ten packet rounds");
    PASS(); return 0;
}

static int test_large_ack_aggregation(void) {
    MSEG("ACK aggregation above 64KiB keeps byte precision");
    struct bbr s = { .now_tb = 10000 }; bbr_init(&s);
    s.mode = BBR_PROBE_BW; s.full_bw_reached = 1; s.cycle_idx = BBR_BW_PROBE_CRUISE;
    s.cycle_mstamp_tb = s.now_tb; s.probe_wait_us = 2000000;
    uint32_t cwnd = 300000, pacing = 0;
    struct bbr_rate_sample rs = { .delivered = 80000, .interval_us = 80000, .rtt_us = 100000,
        .acked_bytes = 80000, .tx_in_flight = 200000 };
    bbr_main(&s, &rs, &cwnd, &pacing, 1400, 200000, 0);
    DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "ACK aggregation: 2*BDP=200000 ACKed=80000 cwnd=%u", cwnd);
    if (cwnd != 280000) FAIL("80000-byte ACK aggregation must not wrap at 65536");
    PASS(); return 0;
}

/* Большой BDP и прибавление ACK не должны оборачивать окно до нескольких пакетов. */
static int test_cwnd_saturation(void) {
    MSEG("large BDP and acknowledged bytes saturate cwnd");
    struct bbr s = { .now_tb = 10000 }; bbr_init(&s);
    s.mode = BBR_PROBE_BW; s.full_bw_reached = 1; s.cycle_idx = BBR_BW_PROBE_CRUISE;
    s.cycle_mstamp_tb = s.now_tb; s.probe_wait_us = 2000000;
    uint32_t cwnd = UINT32_MAX - 500, pacing = 0;
    struct bbr_rate_sample rs = { .delivered = 10000, .interval_us = 1, .rtt_us = 1000000,
        .acked_bytes = 1000, .tx_in_flight = UINT32_MAX - 500 };
    bbr_main(&s, &rs, &cwnd, &pacing, 1400, UINT32_MAX - 500, 0);
    DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "BBR saturated window: cwnd=%u expected=%u", cwnd, UINT32_MAX);
    if (cwnd != UINT32_MAX) FAIL("BDP plus ACK and cwnd plus ACK must saturate, not wrap");
    PASS(); return 0;
}

static int test_init(void)
{
    MSEG("bbr_init — startup mode");
    struct bbr s; memset(&s, 0xFF, sizeof(s)); bbr_init(&s);
    if (s.mode != BBR_STARTUP) FAIL("mode");
    if (s.cycle_idx != 0) FAIL("cycle_idx");
    if (s.min_rtt_us != ~0U) FAIL("min_rtt_us");
    if (s.bw_lo != ~0U) FAIL("bw_lo");
    if (s.inflight_lo != ~0U) FAIL("inflight_lo");
    if (s.inflight_hi != ~0U) FAIL("inflight_hi");
    if (s.initialized != 1) FAIL("initialized");
    if (s.full_bw_reached) FAIL("full_bw_reached");
    PASS(); return 0;
}

static int test_startup_growth(void)
{
    MSEG("startup — cwnd grows");
    struct bbr s; memset(&s, 0, sizeof(s)); s.now_tb = 10000; bbr_init(&s);
    s.init_cwnd = 4; g_cwnd = 5600; g_pacing = 0;
    uint32_t prev = g_cwnd;
    for (int r = 0; r < 4; r++) {
        // Подтверждаем целое окно за RTT: доступная полоса растёт вместе с окном, STARTUP должен её освоить.
        run_ack(&s, prev, 10000, 0, 0, prev);
        if (g_cwnd <= prev) FAIL("cwnd did not grow");
        prev = g_cwnd;
    }
    PASS(); return 0;
}

static int test_full_bw(void)
{
    MSEG("full_bw → DRAIN → PROBE_BW");
    struct bbr s; memset(&s, 0, sizeof(s)); s.now_tb = 10000; bbr_init(&s);
    s.init_cwnd = 4; g_cwnd = 5600; g_pacing = 0;
   // 4 rounds: first resets full_bw (sample_bw >= 0*1.25), next 3 count up
    for (int r = 0; r < 4; r++) {
        s.now_tb += 10000;
        uint32_t rd = s.delivered;
        for (int a = 0; a < 4; a++) run_ack_ex(&s, 1400, 10000, 0, 0, g_cwnd, rd);
    }
    if (!s.full_bw_reached) FAIL("full_bw_reached");
   // Mode transitions STARTUP→DRAIN→PROBE_BW might all happen in one ACK
    if (s.mode != BBR_DRAIN && s.mode != BBR_PROBE_BW) FAIL("mode not DRAIN/PROBE_BW after full_bw");
    PASS(); return 0;
}

static int test_loss_startup(void)
{
    MSEG("loss events in STARTUP → early full_bw");
    for (unsigned loss = 0; loss <= 1; loss++) {
        struct bbr s = {.now_tb = 10000}; bbr_init(&s);
        g_cwnd = 5600; g_pacing = 0;
        for (unsigned i = 0; i < BBR_FULL_LOSS_CNT; i++) {
            // До последнего ACK все попытки были отправлены до границы раунда.
            uint32_t prior = i + 1 == BBR_FULL_LOSS_CNT ? s.delivered : 0;
            run_ack_ex(&s, 1400, 5000, 0, loss ? 1400 : 0, 5600, prior);
        }
        if (loss && (!s.full_bw_reached || !s.diag_seq || s.diag_history[0].reason != BBR_DIAG_STARTUP_LOSS))
            FAIL("six loss reports must exit STARTUP for loss");
        if (!loss && (s.mode != BBR_STARTUP || s.full_bw_reached)) FAIL("clean control left STARTUP");
    }
    PASS(); return 0;
}

static int test_cwnd_bounded(void)
{
    MSEG("inflight bounds respect the four-MSS minimum");
    const uint32_t caps[] = {4000, 8000}, expected[] = {5600, 8000};
    for (unsigned i = 0; i < 2; i++) {
        struct bbr s = { .now_tb = 10000 }; bbr_init(&s);
        s.mode = BBR_PROBE_BW; s.full_bw_reached = 1; s.cycle_idx = BBR_BW_PROBE_UP;
        s.inflight_hi = s.inflight_lo = caps[i]; g_cwnd = 14000; g_pacing = 0;
        s.now_tb += 5000; run_ack(&s, 1400, 5000, 0, 0, 14000);
        DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "BBR window bound: cap=%u minimum=5600 cwnd=%u", caps[i], g_cwnd);
        if (g_cwnd != expected[i]) FAIL("inflight bounds must not reduce cwnd below four MSS");
    }
    PASS(); return 0;
}

static int test_loss_cut(void)
{
    MSEG("loss cuts inflight_lo");
    struct bbr s; memset(&s, 0, sizeof(s)); s.now_tb = 10000; bbr_init(&s);
    s.mode = BBR_PROBE_BW; s.full_bw_reached = 1; s.cycle_idx = BBR_BW_PROBE_CRUISE;
    s.inflight_lo = 5000; s.bw_lo = 1000;
    s.bw_latest = 500; s.inflight_latest = 3000;
    s.delivered = 0; s.loss_round_delivered = 0;
    s.cycle_mstamp_tb = s.now_tb;                    // prevent phase advance
    s.probe_wait_us = 2000000;
    uint32_t prev = s.inflight_lo;
    s.now_tb += 5000; run_ack_ex(&s, 1400, 5000, 0, 1, 5000, 0);
    if (s.inflight_lo >= prev) FAIL("inflight_lo not reduced");
    PASS(); return 0;
}

static int test_fast_path(void)
{
    MSEG("app-limited ACK triggers fast_path");
    struct bbr s; memset(&s, 0, sizeof(s)); s.now_tb = 10000; bbr_init(&s);
    s.init_cwnd = 4; s.full_bw_reached = 1;
    s.mode = BBR_PROBE_BW; s.cycle_idx = BBR_BW_PROBE_CRUISE;
    s.try_fast_path = 1; s.bw_hi[0] = 10000; s.bw_lo = 5000;
    g_cwnd = 5600; g_pacing = 0;
    s.now_tb += 1000; run_ack(&s, 1400, 5000, 1, 0, 2000);
    PASS(); return 0;
}

static int test_probe_rtt(void)
{
    MSEG("PROBE_RTT entry after 5s");
    struct bbr s; memset(&s, 0, sizeof(s)); s.now_tb = 10000; bbr_init(&s);
    s.mode = BBR_PROBE_BW; s.full_bw_reached = 1; s.cycle_idx = BBR_BW_PROBE_CRUISE;
    s.probe_rtt_min_us = ~0U; s.probe_rtt_min_stamp_tb = 10000;
    s.min_rtt_us = ~0U; s.min_rtt_stamp_tb = 10000;
    g_cwnd = 5600; g_pacing = 0;
    s.now_tb = 10000 + 5000U * 10;  // +5 seconds in 0.1ms
    run_ack(&s, 1400, 1000, 0, 0, 5600);
    if (s.mode != BBR_PROBE_RTT) FAIL("mode not PROBE_RTT");
    if (g_cwnd > BBR_CWND_MIN_TARGET * 1400 + 1400) FAIL("cwnd not capped");
    PASS(); return 0;
}

/* Повышение RTT не омолаживает старый минимум; проверяем основной/быстрый путь и границу 32 бит TB. */
static int test_min_rtt_lifetime(void) {
    MSEG("min RTT expires after 10s, including fast path and TB wrap");
    const uint64_t starts[] = {10000, (uint64_t)UINT32_MAX-30000, UINT64_C(1)<<40};
    for (unsigned fast = 0; fast < 2; fast++) for (unsigned i = 0; i < sizeof(starts)/sizeof(starts[0]); i++) {
        struct bbr s = {.now_tb=starts[i]}; bbr_init(&s);
        s.mode = BBR_PROBE_BW; s.full_bw_reached = 1; s.cycle_idx = BBR_BW_PROBE_CRUISE;
        s.bw_hi[0] = BW_UNIT/10;
        uint32_t cwnd = 10000, pacing = 0, replaced_ms = 0;
        uint64_t cached_stamp = 0;
        struct bbr_rate_sample rs = {.delivered=1000,.interval_us=100000,.rtt_us=20000,
            .acked_bytes=1000,.tx_in_flight=1000,.is_app_limited=fast};
        bbr_main(&s,&rs,&cwnd,&pacing,1400,1000,0);
        rs.rtt_us = 100000;
        for (unsigned ms = 100; ms <= 16000; ms += 100) {
            s.now_tb = starts[i]+ms*10; s.try_fast_path = fast; rs.prior_delivered = s.delivered;
            bbr_main(&s,&rs,&cwnd,&pacing,1400,1000,0);
            if (ms == 4900) cached_stamp = s.min_rtt_stamp_tb;
            if (!replaced_ms && s.min_rtt_us == 100000) replaced_ms = ms;
        }
        DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "RTT lifetime: start_tb=%llu fast=%u cached_stamp_tb=%llu replaced_ms=%u expected_ms=10100",
            (unsigned long long)starts[i],fast,(unsigned long long)cached_stamp,replaced_ms);
        if (cached_stamp != starts[i]) FAIL("cached minimum was timestamped as a new RTT observation");
        if (replaced_ms != 10100) FAIL("20ms minimum was not replaced just after its 10s window");
    }
    PASS(); return 0;
}

/* Граница 10с строгая; реальное новое измерение такого же минимума продлевает его жизнь. */
static int test_min_rtt_refresh(void) {
    MSEG("min RTT boundary, fresh equal/lower samples and unknown RTT");
    for (unsigned fresh_equal = 0; fresh_equal < 2; fresh_equal++) {
        struct bbr s = {.now_tb=10000}; bbr_init(&s);
        s.mode = BBR_PROBE_BW; s.full_bw_reached = 1; s.cycle_idx = BBR_BW_PROBE_CRUISE;
        uint32_t cwnd = 10000, pacing = 0;
        struct bbr_rate_sample rs = {.delivered=1000,.interval_us=100000,.rtt_us=20000,
            .acked_bytes=1000,.tx_in_flight=1000};
        bbr_main(&s,&rs,&cwnd,&pacing,1400,1000,0);
        s.now_tb = 60001; rs.rtt_us = fresh_equal ? 20000 : 100000; rs.prior_delivered = s.delivered;
        bbr_main(&s,&rs,&cwnd,&pacing,1400,1000,0);
        s.now_tb = 62001; rs.rtt_us = 100000; rs.prior_delivered = s.delivered;
        bbr_main(&s,&rs,&cwnd,&pacing,1400,1000,0); // завершаем hold и ACK-раунд PROBE_RTT
        uint64_t origin = fresh_equal ? 60001 : 10000;
        s.now_tb = origin+100000; rs.prior_delivered = s.delivered;
        bbr_main(&s,&rs,&cwnd,&pacing,1400,1000,0);
        DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "RTT boundary: fresh_equal=%u now_tb=%llu origin_tb=%llu min_us=%u stamp_tb=%llu",
            fresh_equal,(unsigned long long)s.now_tb,(unsigned long long)origin,s.min_rtt_us,
            (unsigned long long)s.min_rtt_stamp_tb);
        if (s.min_rtt_us != 20000) FAIL("minimum expired at the exact boundary");
        s.now_tb++; rs.prior_delivered = s.delivered;
        bbr_main(&s,&rs,&cwnd,&pacing,1400,1000,0);
        if (s.min_rtt_us != 100000) FAIL("minimum did not expire one TB after the boundary");
        s.now_tb++; rs.rtt_us = 15000; rs.prior_delivered = s.delivered;
        bbr_main(&s,&rs,&cwnd,&pacing,1400,1000,0);
        uint64_t lower_stamp = s.min_rtt_stamp_tb;
        if (s.min_rtt_us != 15000 || lower_stamp != s.now_tb) FAIL("fresh lower RTT did not replace the minimum immediately");
        s.now_tb += 1000; rs.rtt_us = 0; rs.prior_delivered = s.delivered;
        bbr_main(&s,&rs,&cwnd,&pacing,1400,1000,0);
        if (s.min_rtt_us != 15000 || s.min_rtt_stamp_tb != lower_stamp) FAIL("unknown RTT changed the minimum or its age");
    }
    PASS(); return 0;
}

/* Большой перерыв не теряется при сравнении младших 32 бит часов. */
static int test_min_rtt_long_idle(void) {
    MSEG("RTT filters expire after an idle longer than 32-bit TB range");
    struct bbr s = {.now_tb=10000}; bbr_init(&s);
    s.mode = BBR_PROBE_BW; s.full_bw_reached = 1; s.cycle_idx = BBR_BW_PROBE_CRUISE;
    uint32_t cwnd = 10000, pacing = 0;
    struct bbr_rate_sample rs = {.delivered=1000,.interval_us=100000,.rtt_us=20000,
        .acked_bytes=1000,.tx_in_flight=1000};
    bbr_main(&s,&rs,&cwnd,&pacing,1400,1000,0);
    s.now_tb += UINT64_C(1)<<32; rs.rtt_us = 100000; rs.prior_delivered = s.delivered;
    bbr_main(&s,&rs,&cwnd,&pacing,1400,1000,0);
    DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "RTT long idle: now_tb=%llu min_us=%u probe_us=%u mode=%u",
        (unsigned long long)s.now_tb,s.min_rtt_us,s.probe_rtt_min_us,s.mode);
    if (s.min_rtt_us != 100000 || s.probe_rtt_min_us != 100000 || s.mode != BBR_PROBE_RTT)
        FAIL("old RTT survived an idle of a full 32-bit TB range");
    PASS(); return 0;
}

/* Длинный канал осушается до половины BDP, затем выдерживает 200мс и полный раунд доставки. */
static int test_probe_rtt_lifecycle(void) {
    MSEG("PROBE_RTT half-BDP drain, hold and window restore");
    struct bbr s = { .now_tb = 10000 }; bbr_init(&s);
    s.mode = BBR_PROBE_BW; s.full_bw_reached = 1; s.cycle_idx = BBR_BW_PROBE_CRUISE;
    s.bw_hi[0] = BW_UNIT; s.min_rtt_us = s.probe_rtt_min_us = 200000;
    s.now_tb += BBR_PROBE_RTT_WIN_MS * 10 + 1;
    uint32_t cwnd = 400000, pacing = 1000000;
    struct bbr_rate_sample rs = { .delivered = 20000, .interval_us = 20000, .rtt_us = 200000,
        .acked_bytes = 1000, .tx_in_flight = 400000 };
    bbr_main(&s, &rs, &cwnd, &pacing, 1400, 200001, 0);
    DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "PROBE_RTT drain: BDP=200000 cwnd=%u timer=%llu", cwnd,
        (unsigned long long)s.probe_rtt_hold_deadline_tb);
    if (s.mode != BBR_PROBE_RTT || cwnd != 100000) FAIL("probe window must be half of 200000-byte BDP");
    if (s.probe_rtt_hold_deadline_tb) FAIL("probe hold started before flight drained");
    s.now_tb++; rs.prior_delivered = s.delivered; rs.is_app_limited = 1;
    bbr_main(&s, &rs, &cwnd, &pacing, 1400, 100000, 0);
    if (!s.probe_rtt_hold_deadline_tb) FAIL("probe hold did not start at half-BDP");
    s.now_tb += BBR_PROBE_RTT_MS * 10 - 1; rs.prior_delivered = s.delivered;
    bbr_main(&s, &rs, &cwnd, &pacing, 1400, 100000, 0);
    if (s.mode != BBR_PROBE_RTT || cwnd != 100000) FAIL("probe ended before 200ms");
    s.now_tb++; rs.prior_delivered = s.delivered;
    bbr_main(&s, &rs, &cwnd, &pacing, 1400, 100000, 0);
    if (s.mode != BBR_PROBE_BW || cwnd < 400000) FAIL("probe did not restore the previous window after hold and round");
    PASS(); return 0;
}

/* Нулевой младший uint32 срока не означает отсутствие hold; ждать надо полные 200мс. */
static int test_probe_rtt_deadline_wrap(void) {
    MSEG("PROBE_RTT hold at a zero low-32-bit deadline");
    for (unsigned early_round = 0; early_round < 2; early_round++) {
        struct bbr s = {.now_tb=(UINT64_C(1)<<32)-2000}; bbr_init(&s);
        s.mode = BBR_PROBE_RTT; s.full_bw_reached = 1;
        uint32_t cwnd = 10000, pacing = 0;
        struct bbr_rate_sample rs = {.delivered=1000,.interval_us=100000,.rtt_us=20000,
            .acked_bytes=1000,.tx_in_flight=1000,.is_app_limited=1};
        bbr_main(&s,&rs,&cwnd,&pacing,1400,1000,0);
        DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "PROBE_RTT zero deadline: now_tb=%llu deadline_tb=%llu expected_tb=%llu early_round=%u",
            (unsigned long long)s.now_tb,(unsigned long long)s.probe_rtt_hold_deadline_tb,
            (unsigned long long)(UINT64_C(1)<<32),early_round);
        if (!s.probe_rtt_hold_deadline_tb) FAIL("zero low bits erased the active PROBE_RTT deadline");
        s.now_tb += 1999; rs.prior_delivered = early_round ? s.delivered : 0;
        bbr_main(&s,&rs,&cwnd,&pacing,1400,1000,0);
        if (s.mode != BBR_PROBE_RTT || s.probe_rtt_round_done != early_round) FAIL("probe must wait for both 200ms and a complete round");
        s.now_tb++;
        bbr_main(&s,&rs,&cwnd,&pacing,1400,1000,0);
        if (s.mode != (early_round ? BBR_PROBE_BW : BBR_PROBE_RTT)) FAIL("probe deadline ignored the ACK-round requirement");
        s.now_tb++; rs.prior_delivered = s.delivered;
        bbr_main(&s,&rs,&cwnd,&pacing,1400,1000,0);
        if (s.mode != BBR_PROBE_BW) FAIL("probe did not finish with both hold and ACK round complete");
    }
    PASS(); return 0;
}

/* При базовом RTT 200мс потолок STARTUP не режет окно пробной фазы, но граница модели сохраняется. */
static int test_probe_bw_model_window(void) {
    MSEG("PROBE_UP keeps full model window at 200ms RTT");
    const uint32_t bounds[] = {UINT32_MAX, 300000}, expected[] = {403800, 300000};
    for (unsigned i = 0; i < sizeof(bounds) / sizeof(bounds[0]); i++) {
        struct bbr s = { .now_tb = 10000 }; bbr_init(&s);
        s.mode = BBR_PROBE_BW; s.full_bw_reached = 1; s.cycle_idx = BBR_BW_PROBE_UP;
        s.min_rtt_us = s.probe_rtt_min_us = 200000; s.bw_hi[0] = BW_UNIT; s.inflight_lo = bounds[i];
        uint32_t cwnd = 1000000, pacing = 0;
        struct bbr_rate_sample rs = { .delivered = 10000, .interval_us = 10000, .rtt_us = 400000,
            .acked_bytes = 1000, .tx_in_flight = 1000000 };
        bbr_main(&s, &rs, &cwnd, &pacing, 1400, 100000, 0);
        DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "PROBE_UP window: min_rtt_us=%u target=%u model_cap=%u cwnd=%u expected=%u",
            s.min_rtt_us, s.cwnd_snapshot.target, s.cwnd_snapshot.model_cap, cwnd, expected[i]);
        if (s.cwnd_snapshot.target != expected[0] || cwnd != expected[i] || s.cwnd_snapshot.output != cwnd)
            FAIL("PROBE_UP must use the 2*BDP target and only the active inflight bound");
    }
    PASS(); return 0;
}

static int test_minimum_window_and_startup_growth(void) {
    MSEG("tiny BDP preserves minimum window and STARTUP grows");
    struct bbr s = { .now_tb = 10000 }; bbr_init(&s);
    s.mode = BBR_PROBE_BW; s.full_bw_reached = 1; s.cycle_idx = BBR_BW_PROBE_CRUISE;
    uint32_t cwnd = 1000000, pacing = 0;
    struct bbr_rate_sample rs = { .delivered = 100, .interval_us = 100000, .rtt_us = 20000,
        .acked_bytes = 100, .tx_in_flight = 1000000 };
    bbr_main(&s, &rs, &cwnd, &pacing, 1400, 100000, 0);
    if (cwnd != 5600) FAIL("minimum four-MSS window must survive a tiny estimated BDP");
    memset(&s, 0, sizeof(s)); s.now_tb = 10000; bbr_init(&s);
    cwnd = 5600; pacing = 0; rs.delivered = rs.acked_bytes = 5600;
    rs.interval_us = rs.rtt_us = 200000; rs.tx_in_flight = 5600;
    bbr_main(&s, &rs, &cwnd, &pacing, 1400, 5600, 1);
    if (s.mode != BBR_STARTUP || cwnd != 11200) FAIL("STARTUP must grow the initial window");
    PASS(); return 0;
}

static void record_window(void* arg, uint32_t window) { *(uint32_t*)arg = window; }

static int test_fast_path_window_callback(void) {
    MSEG("PROBE_BW fast path preserves window for callback");
    struct bbr s = { .now_tb = 10000 }; bbr_init(&s);
    s.mode = BBR_PROBE_BW; s.full_bw_reached = 1; s.cycle_idx = BBR_BW_PROBE_CRUISE;
    s.try_fast_path = 1; s.min_rtt_us = s.probe_rtt_min_us = 20000;
    s.cycle_mstamp_tb = s.now_tb; s.probe_wait_us = 2000000; s.bw_hi[0] = BW_UNIT;
    uint32_t cwnd = 100000, pacing = 990000, observed = 0;
    s.on_cwnd_update = record_window; s.cwnd_update_ctx = &observed;
    struct bbr_rate_sample rs = { .delivered = 1000, .interval_us = 20000, .rtt_us = 20000,
        .acked_bytes = 1000, .is_app_limited = 1, .tx_in_flight = 100000 };
    bbr_main(&s, &rs, &cwnd, &pacing, 1400, 10000, 0);
    if (cwnd != 100000 || observed != cwnd || s.cwnd_snapshot.target || s.cwnd_snapshot.output != cwnd)
        FAIL("fast path must keep the previous window and report it to the callback");
    PASS(); return 0;
}

/* Короткий служебный DATA не должен задавать стартовую скорость всего bulk-потока. */
static int test_bootstrap(void) {
    MSEG("bootstrap applies 10 Mbps and the first valid RTT without treating sparse ACKs as capacity");
    const uint32_t rtts[] = {1000, 20000, 202000, UINT32_MAX - 1};
    const uint32_t windows[] = {5600, 25000, 252500, UINT32_MAX};
    for (unsigned i = 0; i < sizeof(rtts) / sizeof(*rtts); i++) {
        struct bbr s = { .now_tb = 10000 }; bbr_init(&s);
        uint32_t cwnd, pacing;
        bbr_start_bootstrap(&s, 0, &cwnd, &pacing);
        if (cwnd != 65536 || pacing != 1250000) FAIL("wrong bootstrap defaults");
        struct bbr_rate_sample rs = { .acked_bytes = 16, .delivered = 16, .interval_us = 1000, .tx_in_flight = 16 };
        bbr_main(&s, &rs, &cwnd, &pacing, 1400, 0, 0);
        if (s.min_rtt_us != UINT32_MAX || cwnd != 65536 || pacing != 1250000 || s.bw_hi[0] || s.bw_hi[1])
            FAIL("changed seed without RTT");
        rs.rtt_us = rtts[i]; s.now_tb++;
        bbr_main(&s, &rs, &cwnd, &pacing, 1400, 0, 0);
        if (s.min_rtt_us != rtts[i] || s.probe_rtt_min_stamp_tb != s.now_tb || cwnd != windows[i] || pacing != 1250000)
            FAIL("first valid RTT must calculate and apply the BDP window");
        rs.rtt_us = 300000; s.now_tb++;
        bbr_main(&s, &rs, &cwnd, &pacing, 1400, 0, 0);
        if (!s.bootstrap_active || cwnd != windows[i] || pacing != 1250000 || s.bw_hi[0] || s.bw_hi[1] || s.delivered != 48)
            FAIL("sparse ACK must count delivered bytes without training bandwidth or resetting BDP");
    }
    struct bbr s = { .now_tb = 10000 }; bbr_init(&s);
    uint32_t cwnd, pacing;
    bbr_start_bootstrap(&s, 0, &cwnd, &pacing);
    struct bbr_rate_sample rs = { .rtt_us = 202000, .acked_bytes = 16, .delivered = 16, .tx_in_flight = 16 };
    bbr_main(&s, &rs, &cwnd, &pacing, 1400, 0, 0);
    rs.tx_in_flight = 126250; rs.acked_bytes = 1400; rs.delivered = 60000; rs.is_app_limited = 1;
    bbr_main(&s, &rs, &cwnd, &pacing, 1400, 0, 0);
    if (!s.bootstrap_active || pacing != 1250000) FAIL("half-full window without a delivery interval cannot exit bootstrap");
    rs.interval_us = 200000; rs.prior_delivered = s.delivered; s.now_tb += 30 * 10000;
    bbr_main(&s, &rs, &cwnd, &pacing, 1400, 0, 0);
    if (s.mode != BBR_STARTUP || s.bootstrap_active || !s.bw_hi[1] || !pacing || pacing >= 1250000)
        FAIL("measured slower flow must replace, not inherit, the bootstrap rate");
    PASS(); return 0;
}

static int test_udp_bootstrap_pair_credit(void) {
    MSEG("one extra DATA only after a continuously backlogged clean UDP round with no short pair");
    const unsigned mss = 1084, base = BBR_UDP_BOOTSTRAP_MSS * mss;
    for (unsigned i = 0; i < 7; ++i) {
        struct bbr b = {.now_tb = 10000}; bbr_init(&b);
        uint32_t cwnd, pace;
        bbr_start_bootstrap(&b, mss, &cwnd, &pace);
        struct bbr_rate_sample rs = {.is_native_udp = 1, .rtt_us = 200000, .acked_bytes = mss, .interval_us = 200000,
            .delivered = mss, .tx_in_flight = base, .window_limit = base + mss, .data_pending = 1, .bootstrap_rx_pair = {.tx_us = 20000}};
        bbr_main(&b, &rs, &cwnd, &pace, mss, base - mss, 1);
        b.now_tb += 1999; bbr_main(&b, &rs, &cwnd, &pace, mss, base - mss, 1);
        if (cwnd != base || !b.bootstrap_active) FAIL("credit before a full round");
        if (i == 1) rs.data_pending = 0;
        if (i == 2) rs.is_app_limited = 1;
        if (i == 3) rs.lost = mss;
        if (i == 4) rs.window_limit--;
        if (i == 5) rs.forward.marks = BBR_FWD_QUEUE;
        b.now_tb++; bbr_main(&b, &rs, &cwnd, &pace, mss, base - mss, i != 6);
        if (cwnd != base + (i ? 0 : mss) || !b.bootstrap_active || pace != BBR_BOOTSTRAP_BYTES_PER_SEC)
            FAIL("credit must be backed by a clean full window and leave pacing unchanged");
        b.now_tb += 2000; bbr_main(&b, &rs, &cwnd, &pace, mss, base - mss, i != 6);
        if (cwnd != base || b.bw_hi[0] || b.bw_hi[1]) FAIL("grant repeated or counted as a capacity sample");
        bbr_start_bootstrap(&b, mss, &cwnd, &pace);
        if (b.bootstrap_pair_granted || b.bootstrap_limited_tb) FAIL("credit survived a new bootstrap");
    }
    PASS(); return 0;
}

static int test_udp_bootstrap(void) {
    MSEG("UDP bootstrap separates RTT, delivery rate and DATA credit");
    const uint32_t mss = 1084, window_limit = 512 * 1024, initial = BBR_UDP_BOOTSTRAP_MSS * mss;
    for (unsigned n = 0; n < 3; n++) {
        struct bbr s = {.now_tb = 10000}; bbr_init(&s);
        uint32_t cwnd, pace;
        bbr_start_bootstrap(&s, mss, &cwnd, &pace);
        struct bbr_udp_tx_limits limit = bbr_udp_tx_limits(&s, cwnd, pace, mss, window_limit);
        if (cwnd != initial || limit.flight_limit_bytes != initial || limit.cwnd != BBR_UDP_CWND_MIN_BYTES || pace != BBR_BOOTSTRAP_BYTES_PER_SEC)
            FAIL("incorrect UDP initial DATA credit");
        struct bbr_rate_sample rs = {.is_native_udp = 1, .rtt_us = 340000, .acked_bytes = mss, .delivered = mss,
            .interval_us = 200, .tx_in_flight = initial, .window_limit = window_limit, .data_pending = 1};
        bbr_main(&s, &rs, &cwnd, &pace, mss, 3 * mss, 1);
        if (!s.bootstrap_active || cwnd != initial || s.min_rtt_us != 340000 || s.bw_hi[0] || s.bw_hi[1])
            FAIL("loaded RTT or a single ACK cannot enlarge the window or train BW");
        rs.rtt_us = n ? 200000 : 20000; s.now_tb++;
        bbr_main(&s, &rs, &cwnd, &pace, mss, 3 * mss, 1);
        if (!s.bootstrap_active || cwnd != initial || s.min_rtt_us != rs.rtt_us)
            FAIL("a better base alone cannot grant DATA credit");
        rs.bootstrap_rate = n ? 1000000 : 250000;
        if (n == 2) rs.rtt_us = 340000;
        s.now_tb++;
        bbr_main(&s, &rs, &cwnd, &pace, mss, 3 * mss, 1);
        limit = bbr_udp_tx_limits(&s, cwnd, pace, mss, window_limit);
        if (s.bootstrap_active || pace != rs.bootstrap_rate || s.mode != BBR_STARTUP || !s.bw_hi[1] || limit.flight_limit_bytes != cwnd)
            FAIL("start from the measured delivery rate, with no nominal flight floor");
        if (!n && (cwnd < initial || cwnd > initial + mss)) FAIL("wrong initial window for a clean short path");
        if (n == 1 && (cwnd < 200000 || cwnd > 200000 + mss)) FAIL("clean distant path should use measured BDP immediately");
        if (n == 2) {
            if (cwnd > initial + mss) FAIL("a loaded sample must not authorize a jump to the distant-path BDP");
            rs.rtt_us = 200000; rs.interval_us = 200000;
            s.now_tb++;
            bbr_main(&s, &rs, &cwnd, &pace, mss, 3 * mss, 1);
            if (cwnd < 200000) FAIL("a clean pair at the same rate did not release the measured BDP");
        }
    }
    PASS(); return 0;
}

static int test_probe_rtt_does_not_refresh_old_measurement(void) {
    MSEG("PROBE_RTT completion does not give a new timestamp to the old RTT minimum");
    struct bbr s = {.now_tb = 20000}; bbr_init(&s);
    s.mode = BBR_PROBE_RTT; s.full_bw_reached = 1;
    s.probe_rtt_min_stamp_tb = s.min_rtt_stamp_tb = 10000;
    s.probe_rtt_min_us = s.min_rtt_us = 20000;
    s.probe_rtt_hold_deadline_tb = s.now_tb; s.probe_rtt_round_done = 1;
    struct bbr_rate_sample rs = {.rtt_us = 100000, .acked_bytes = 1084, .delivered = 1084, .interval_us = 100000};
    uint32_t cwnd = 8192, pace = 200000;
    bbr_main(&s, &rs, &cwnd, &pace, 1084, 0, 0);
    if (s.mode == BBR_PROBE_RTT || s.probe_rtt_last_done_tb != s.now_tb || s.probe_rtt_min_stamp_tb != 10000)
        FAIL("only an observation may refresh the short RTT filter");
    s.now_tb = 10000 + BBR_MIN_RTT_WIN_SEC * 10000ULL + 1;
    rs.prior_delivered = s.delivered;
    bbr_main(&s, &rs, &cwnd, &pace, 1084, 0, 0);
    if (s.min_rtt_us != 100000) FAIL("the old base must expire by observation time, not probe completion");
    PASS(); return 0;
}

/* На одном UDP-линке чередуются RTT 44 и 74 мс. Первая пара из лога дала 1084 байта за 38998 мкс. */
static int test_udp_startup_jitter(void) {
    MSEG("UDP startup distinguishes a slow first flight from a growing queue");
    const uint32_t mss = 1084, flight = BBR_UDP_BOOTSTRAP_MSS * mss;
    for (unsigned scenario = 0; scenario < 4; ++scenario) {
        struct bbr b = {.now_tb = 10000}; bbr_init(&b);
        uint32_t cwnd, pace;
        bbr_start_bootstrap(&b, mss, &cwnd, &pace);
        struct bbr_rate_sample rs = {.is_native_udp = 1, .rtt_us = 44000, .rtt_jitter_us = 22000,
            .acked_bytes = mss, .delivered = mss, .interval_us = 44000, .tx_in_flight = flight, .data_pending = 1};
        bbr_main(&b, &rs, &cwnd, &pace, mss, flight, 1);
        if (b.startup_drop_us || !b.bootstrap_active) FAIL("initial RTT/2 is not evidence of jitter");
        rs.rtt_us = 74000; rs.rtt_jitter_us = 15000; rs.bootstrap_rate = 27796;
        b.now_tb += 300; bbr_main(&b, &rs, &cwnd, &pace, mss, flight, 1);
        if (b.mode != BBR_STARTUP || b.bootstrap_active || b.startup_drop_us || b.min_rtt_us != 44000)
            FAIL("an increasing RTT alone must not grant a jitter allowance");
        rs.bootstrap_rate = 0; rs.prior_delivered = b.delivered;
        rs.rtt_us = scenario == 1 ? 76000 : scenario == 2 ? 0 : 46000;
        if (scenario == 3) rs.rtt_jitter_us = BBR_UDP_STARTUP_JITTER_US;
        rs.forward.marks = BBR_FWD_VALID | BBR_FWD_QUEUE;
        b.now_tb += 600; bbr_main(&b, &rs, &cwnd, &pace, mss, flight, 1);
        DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "UDP startup scenario=%u ack_us=%u drop_us=%u mode=%u round=%u cwnd=%u",
            scenario, rs.rtt_us, b.startup_drop_us, b.mode, b.rounds_since_probe, cwnd);
        if (scenario) {
            if (b.mode != BBR_DRAIN || b.diag_reason != BBR_DIAG_STARTUP_DELAY) FAIL("missing or still slow ACK must not mask a queue");
            continue;
        }
        if (b.mode != BBR_STARTUP || b.startup_drop_us != 28000 || b.min_rtt_us != 44000 || cwnd != flight)
            FAIL("a fast ACK must preserve startup without inflating the base or expanding a marked window");
        rs.forward.marks = 0; rs.bootstrap_rate = 1250000; rs.rtt_us = 44000;
        b.now_tb++; bbr_main(&b, &rs, &cwnd, &pace, mss, flight, 1);
        DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "UDP startup refined mode=%u cwnd=%u flat_rounds=%u reference_q16=%u max_q16=%u",
            b.mode, cwnd, b.full_bw_cnt, b.full_bw, b.bw_hi[1]);
        if (b.mode != BBR_STARTUP || cwnd < 55000 || b.full_bw_cnt) FAIL("the clean pair must still refine the initial rate");
        if (!b.diag_startup_slack_us || !b.diag_startup_deferred) FAIL("missing jitter allowance in startup snapshot");
        rs.bootstrap_rate = 0; rs.rtt_us = 75000;
        for (unsigned i = 0; i < 2; i++) {
            rs.prior_delivered = b.delivered;
            b.now_tb += 750; bbr_main(&b, &rs, &cwnd, &pace, mss, 70000, 1);
        }
        if (b.mode != BBR_DRAIN || b.diag_reason != BBR_DIAG_STARTUP_DELAY) FAIL("persistent queue must still stop startup");
        bbr_init(&b);
        if (b.startup_drop_us || b.startup_peak_us || b.diag_startup_slack_us || b.diag_startup_deferred)
            FAIL("startup jitter survived path reset");
    }
    PASS(); return 0;
}

/* Проверяем фактический лимит DATA при малом BDP, когда модель хотела бы дать больше места. */
static int test_udp_startup_window(void) {
    MSEG("UDP startup allowance is bounded and preserves congestion signals");
    const struct { unsigned base, jitter, marks, extra; } cases[] = {
        {44000, 15000, 0, 30000}, {44000, 35000, 0, 40000}, {25000, 35000, 0, 25000},
        {44000, 15000, BBR_FWD_QUEUE, 0}, {44000, 15000, BBR_FWD_LOSS, 0}, {44000, 5000, 0, 0}, {18000, 15000, 0, 0}
    };
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        struct bbr b = {.now_tb = 10000}; bbr_init(&b);
        b.min_rtt_us = b.probe_rtt_min_us = cases[i].base;
        b.startup_drop_us = 30000;
        uint32_t cwnd = 64000, pace = 0;
        struct bbr_rate_sample rs = {.is_native_udp = 1, .acked_bytes = 1000, .delivered = 5000, .interval_us = 10000,
            .rtt_us = cases[i].base, .rtt_jitter_us = cases[i].jitter, .forward.marks = cases[i].marks};
        bbr_main(&b, &rs, &cwnd, &pace, 1000, 50000, 1);
        uint32_t cap = (cases[i].base + b.startup_queue_budget_us + cases[i].extra) / 2;
        DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "UDP startup window base_us=%u jitter_us=%u marks=%x cap=%u cwnd=%u",
            cases[i].base, cases[i].jitter, cases[i].marks, cap, cwnd);
        if (cwnd != cap || b.full_bw_reached) FAIL("unexpected jitter allowance at 500000 DATA B/s");
        for (unsigned n = 0; n < BBR_UDP_STARTUP_ROUNDS + BBR_FULL_BW_CNT; n++) {
            b.now_tb += 500; rs.prior_delivered = b.delivered;
            bbr_main(&b, &rs, &cwnd, &pace, 1000, 50000, 1);
            if (b.mode != BBR_STARTUP) break;
        }
        if (b.mode != BBR_DRAIN || b.diag_reason != BBR_DIAG_FLAT_BW) FAIL("flat bandwidth must eventually stop startup");
    }
    PASS(); return 0;
}

/* Один всплеск очереди не завершает разгон; целый раунд выше бюджета завершает, не меняя BW искусственно. */
static int test_startup_delay_exit(void) {
    MSEG("STARTUP delay exit requires an entire elevated RTT round");
    for (unsigned enabled = 0; enabled < 2; enabled++) {
        struct bbr s = { .now_tb = 10000 }; bbr_init(&s);
        if (!enabled) s.startup_queue_budget_us = 0;
        s.min_rtt_us = s.probe_rtt_min_us = 200000;
        uint32_t cwnd = 400000, pacing = 2000000;
        struct bbr_rate_sample rs = { .acked_bytes = 1000, .delivered = 100000, .interval_us = 100000,
            .rtt_us = 219000, .tx_in_flight = 400000 };
        bbr_main(&s, &rs, &cwnd, &pacing, 1000, 399000, 1);
        rs.rtt_us = 250000;
        bbr_main(&s, &rs, &cwnd, &pacing, 1000, 399000, 1);
        rs.prior_delivered = s.delivered;
        bbr_main(&s, &rs, &cwnd, &pacing, 1000, 399000, 1);
        if (s.mode != BBR_STARTUP) FAIL("one high RTT must not override a round minimum below the budget");
        rs.rtt_us = 0;
        bbr_main(&s, &rs, &cwnd, &pacing, 1000, 399000, 1);
        if (s.mode != BBR_STARTUP) FAIL("incomplete RTT round must not terminate startup");
        rs.prior_delivered = s.delivered;
        bbr_main(&s, &rs, &cwnd, &pacing, 1000, 399000, 1);
        DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "BBR STARTUP delay: enabled=%u mode=%u full_bw=%u pace=%u",
            enabled, s.mode, s.full_bw_reached, pacing);
        if (enabled && (s.mode != BBR_DRAIN || !s.full_bw_reached || pacing >= 1000000))
            FAIL("sustained queue must enter DRAIN using the measured bandwidth");
        if (!enabled && s.mode != BBR_STARTUP) FAIL("disabled delay budget must preserve bandwidth-based startup");
    }
    PASS(); return 0;
}

/* На каждой границе подтверждается последняя доступная DATA. Ускоренная обработка ACK
 * не должна скрывать продолжающийся рост прямой очереди. */
static int test_udp_sparse_startup(void) {
    MSEG("UDP sparse STARTUP drains a growing queue and can probe again");
    for (unsigned fast = 0; fast <= 1; fast++) {
        struct bbr b = {.now_tb = 10000}; bbr_init(&b);
        b.min_rtt_us = b.probe_rtt_min_us = 85000;
        b.bw_hi[0] = BW_UNIT;
        uint32_t cwnd = 170000, pace = 2700000;
        struct bbr_rate_sample rs = {.is_native_udp = 1, .is_app_limited = 1, .window_limit = 500000,
            .acked_bytes = 1000, .delivered = 30000, .interval_us = 145000, .rtt_us = 145000,
            .forward_rate = 230000, .forward_sent_tb = 8550, .data_to_ack_us = 145000,
            .forward = {.marks = BBR_FWD_VALID | BBR_FWD_QUEUE, .multiple_data = 1, .delay_us = 60000, .jitter_us = 1000}};
        b.try_fast_path = fast;
        bbr_main(&b, &rs, &cwnd, &pace, 1000, 33000, 0);
        if (b.mode != BBR_STARTUP || b.full_bw_reached) FAIL("one elevated round must not stop sparse startup");
        rs.forward.delay_us = 85000;
        rs.rtt_us = rs.data_to_ack_us = 170000;
        b.now_tb += 300; rs.forward_sent_tb = b.now_tb - 1700;
        bbr_main(&b, &rs, &cwnd, &pace, 1000, 41000, 0);
        if (b.mode != BBR_STARTUP) FAIL("two ACKs in the same round are not independent confirmations");
        rs.forward.delay_us = 82000;
        rs.rtt_us = rs.data_to_ack_us = 167000;
        rs.prior_delivered = b.delivered;
        b.now_tb += 1671; rs.forward_sent_tb = b.now_tb - 1670;
        bbr_main(&b, &rs, &cwnd, &pace, 1000, 38000, 0);
        if (b.mode != BBR_STARTUP) FAIL("growth equal to the budget plus noise must not stop startup");
        rs.forward.delay_us = 100000;
        rs.rtt_us = rs.data_to_ack_us = 185000;
        b.try_fast_path = fast; rs.prior_delivered = b.delivered;
        b.now_tb += 1851; rs.forward_sent_tb = b.now_tb - 1850;
        bbr_main(&b, &rs, &cwnd, &pace, 1000, 42000, 0);
        DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Sparse startup fast=%u phase=%s cwnd=%u pacing=%u safe=%u",
            fast, bbr_diag_phase_name(bbr_diagnostic_phase(&b)), cwnd, pace, b.udp.safe_rate);
        if (!b.full_bw_reached || !b.udp.draining || bbr_diagnostic_phase(&b) != BBR_DIAG_DOWN ||
            b.diag_reason != BBR_DIAG_FORWARD_QUEUE || b.diag_history[0].from != BBR_DIAG_STARTUP)
            FAIL("growing forward queue was missed on a sparse ACK");
        struct bbr_udp_tx_limits limit = bbr_udp_tx_limits(&b, cwnd, pace, 1000, rs.window_limit);
        if (pace >= rs.forward_rate || limit.flight_limit_bytes != cwnd || cwnd >= BBR_UDP_CWND_MIN_BYTES)
            FAIL("DOWN must immediately limit pacing and flight below the nominal UDP window");
        if (b.udp.safe_rate != 230000 + 230000ULL * BBR_STARTUP_QUEUE_BUDGET_US / 85000)
            FAIL("working rate must allow at most one queue budget above delivery per RTT");
        rs.forward = (struct bbr_forward_sample){.marks = BBR_FWD_VALID | BBR_FWD_DRAINED, .multiple_data = 1};
        rs.rtt_us = rs.interval_us = rs.data_to_ack_us = 85000;
        b.now_tb += 851; rs.forward_sent_tb = b.now_tb - 850;
        bbr_main(&b, &rs, &cwnd, &pace, 1000, 12000, 0);
        if (b.udp.draining || pace != b.udp.safe_rate || cwnd != b.udp.safe_cwnd) FAIL("fresh drained ACK must restore working limits");
        b.now_tb = b.udp.next_tb + 1; bbr_tx_start(&b);
        b.now_tb += 851; rs.forward_sent_tb = b.now_tb - 850;
        rs.is_app_limited = 0; rs.data_pending = 1; rs.forward_rate = pace;
        bbr_main(&b, &rs, &cwnd, &pace, 1000, 18000, 0);
        if (!b.udp.deadline_tb || b.udp.step_rate <= b.udp.safe_rate) FAIL("fresh demand after idle must allow a new probe");
    }
    PASS(); return 0;
}

static int test_udp_sparse_startup_controls(void) {
    MSEG("UDP sparse STARTUP rejects stale feedback, jitter, idle and a route step");
    const unsigned queue = BBR_FWD_VALID | BBR_FWD_QUEUE;
    for (unsigned i = 0; i < 14; i++) {
        struct bbr b = {.now_tb = 10000}; bbr_init(&b);
        b.min_rtt_us = b.probe_rtt_min_us = 85000; b.bw_hi[0] = BW_UNIT;
        uint32_t cwnd = 170000, pace = 2700000;
        struct bbr_rate_sample rs = {.is_native_udp = 1, .is_app_limited = 1, .acked_bytes = 1000, .delivered = 30000,
            .interval_us = 190000, .rtt_us = 190000, .forward_rate = 230000, .forward_sent_tb = 8100, .data_to_ack_us = 190000,
            .forward = {.marks = queue, .multiple_data = 1, .delay_us = 52000, .jitter_us = 1000}};
        bbr_main(&b, &rs, &cwnd, &pace, 1000, 38000, 0);
        rs.prior_delivered = b.delivered; rs.forward.delay_us = 100000;
        b.now_tb += 1901; rs.forward_sent_tb = b.now_tb - 1900;
        if (i == 0) rs.forward.delay_us = 52000;
        if (i == 1) rs.forward.delay_us = 54000;
        if (i == 2) rs.forward.marks = BBR_FWD_QUEUE;
        if (i == 3) rs.forward.marks |= BBR_FWD_NOISY;
        if (i == 4) rs.forward.marks = BBR_FWD_VALID | BBR_FWD_DRAINED;
        if (i == 5) rs.forward.multiple_data = 0;
        if (i == 6) rs.forward_sent_tb = 0;
        if (i == 7) rs.forward_rate = 0;
        if (i == 8) rs.rtt_us = 85000;
        if (i == 9) b.startup_queue_budget_us = 0;
        if (i == 10) bbr_tx_start(&b);
        if (i == 11) rs.is_native_udp = 0;
        if (i == 13) rs.forward.delay_us = b.min_rtt_us;
        bbr_main(&b, &rs, &cwnd, &pace, 1000, i == 12 ? 0 : 41000, 0);
        DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Sparse control=%u phase=%s extra_us=%u marks=%u", i,
            bbr_diag_phase_name(bbr_diagnostic_phase(&b)), rs.forward.delay_us, rs.forward.marks);
        if (b.mode != BBR_STARTUP || b.full_bw_reached || b.udp.safe_rate) FAIL("spurious sparse exit");
        bbr_init(&b);
        if (b.startup_queue_us) FAIL("sparse queue survived a path reset");
    }
    PASS(); return 0;
}

/* Быстрые переходы остаются в кольце и различают потери, отсутствие роста и упор в прежний hi. */
static int test_probe_diagnostic_reasons(void) {
    MSEG("BBR records UP summary and the exact exit reason");
    const unsigned reasons[] = {BBR_DIAG_FLAT_BW, BBR_DIAG_PROBE_LOSS, BBR_DIAG_PREVIOUS_HI};
    for (unsigned i = 0; i < sizeof(reasons) / sizeof(*reasons); i++) {
        struct bbr b = {.now_tb = 10000}; bbr_init(&b);
        b.mode = BBR_PROBE_BW; b.cycle_idx = BBR_BW_PROBE_REFILL; b.full_bw_reached = 1;
        b.min_rtt_us = b.probe_rtt_min_us = 202000; b.bw_hi[0] = 170000;
        b.inflight_hi = 530409;
        uint32_t cwnd = b.inflight_hi, pacing = 0;
        struct bbr_rate_sample rs = {.delivered = 530000, .interval_us = 202000, .rtt_us = 202000,
            .acked_bytes = 1084, .tx_in_flight = cwnd};
        bbr_main(&b, &rs, &cwnd, &pacing, 1084, cwnd - 1084, 1);
        if (b.diag_seq != 1 || b.diag_history[0].from != BBR_DIAG_REFILL || b.diag_history[0].to != BBR_DIAG_UP)
            FAIL("missing exact REFILL to UP event");
        b.now_tb += 102; rs.prior_delivered = b.delivered;
        bbr_main(&b, &rs, &cwnd, &pacing, 1084, cwnd - 1084, 1);
        if (b.diag_seq != 1) FAIL("steady UP must not create one event per ACK");

        b.now_tb += 102; rs.prior_delivered = b.delivered;
        if (i == 0) b.full_bw_cnt = BBR_FULL_BW_CNT - 1;
        if (i == 1) { rs.lost = 22000; rs.loss_sources = BBR_LOSS_RTO | BBR_LOSS_GAP; }
        if (i == 2) b.prev_probe_too_high = 1;
        bbr_main(&b, &rs, &cwnd, &pacing, 1084, i == 2 ? cwnd : cwnd - 1084, 0);
        const struct bbr_diag_event* e = &b.diag_history[1];
        if (b.diag_seq != 2 || e->from != BBR_DIAG_UP || e->to != BBR_DIAG_DOWN || e->reason != reasons[i])
            FAIL("wrong UP exit reason");
        if (e->at_tb - e->probe.started_tb != 204 || e->probe.rounds != 2 || e->probe.acked_bytes != 2168 ||
            e->probe.at_hi_bytes != 1084 || e->probe.limited_bytes != 1084 || e->probe.hi_start != 530409)
            FAIL("wrong UP summary");
        if (e->loss_bytes != (uint32_t)rs.lost || e->loss_sources != rs.loss_sources || e->probe.loss_sources != rs.loss_sources)
            FAIL("missing loss source or counted bytes");
        bbr_init(&b);
        if (b.diag_seq != 3 || b.diag_history[2].reason != BBR_DIAG_RESET || b.diag_history[1].reason != reasons[i])
            FAIL("model reset must not erase the link's history");
    }
    PASS(); return 0;
}

static int test_udp_cruise(void) {
    MSEG("UDP CRUISE confirms growth and drains on forward evidence");
    struct bbr b = {.now_tb = 10000}; bbr_init(&b);
    b.mode = BBR_PROBE_BW; b.cycle_idx = BBR_BW_PROBE_CRUISE; b.full_bw_reached = 1;
    b.min_rtt_us = b.probe_rtt_min_us = 200000; b.bw_hi[0] = 163840;
    uint32_t cwnd = 500000, pace = 2500000;
    struct bbr_rate_sample rs = {.rtt_us = 200000, .acked_bytes = 1000, .is_native_udp = 1,
        .data_pending = 1, .window_limit = 2000000, .forward_rate = 2500000, .data_to_ack_us = 200000,
        .udp_probe_max_pct = 1, .udp_probe_budget_pct = 20, .udp_probe_shape = BBR_UDP_PROBE_STEP,
        .forward = {.marks = BBR_FWD_VALID | BBR_FWD_DRAINED}};
    bbr_main(&b, &rs, &cwnd, &pace, 1000, 400000, 1);
    uint32_t initial_rate = pace;
    b.now_tb += 600; rs.forward_sent_tb = b.now_tb - 200;
    bbr_main(&b, &rs, &cwnd, &pace, 1000, 400000, 1);
    if (bbr_diagnostic_phase(&b) != BBR_DIAG_CRUISE_PROBE || pace <= initial_rate || pace > initial_rate + initial_rate / 100 ||
        cwnd <= 500000 || cwnd > 525000 || b.inflight_hi != 500000) FAIL("probe escaped confirmed cap or 1% step bound");
    b.now_tb = b.udp.deadline_tb;
    if (!bbr_udp_probe_expire(&b, &cwnd, &pace) || b.inflight_hi != 500000 || cwnd != 500000 || pace != initial_rate)
        FAIL("missing feedback must roll back only the unconfirmed step");
    b.now_tb = b.udp.next_tb + 1; rs.forward_sent_tb = b.now_tb - 2000; rs.forward.marks |= BBR_FWD_NOISY;
    bbr_main(&b, &rs, &cwnd, &pace, 1000, 400000, 1);
    if (b.udp.deadline_tb) FAIL("noisy report must not open a probe");
    b.now_tb++; rs.forward.marks &= ~BBR_FWD_NOISY;
    bbr_main(&b, &rs, &cwnd, &pace, 1000, 400000, 1);
    b.now_tb = b.udp.confirm_tb; rs.forward_sent_tb = b.now_tb - 2000; rs.forward_rate = pace;
    bbr_main(&b, &rs, &cwnd, &pace, 1000, 400000, 1);
    uint32_t hi = b.inflight_hi;
    if (hi <= 500000 || cwnd != hi || b.udp.deadline_tb) FAIL("fresh clean feedback did not confirm growth");
    b.now_tb++; rs.forward_sent_tb++;
    bbr_main(&b, &rs, &cwnd, &pace, 1000, 400000, 1);
    rs.lost = 20000; rs.tx_in_flight = 400000; rs.forward_sent_tb = 0; b.now_tb++;
    bbr_main(&b, &rs, &cwnd, &pace, 1000, 400000, 1);
    if (b.udp.draining || b.udp.deadline_tb || b.inflight_hi != hi) FAIL("RTO is not evidence of forward congestion");
    rs.lost = 0; rs.forward.marks = BBR_FWD_VALID | BBR_FWD_QUEUE; rs.forward.delay_us = 30000;
    b.now_tb += 1000; rs.forward_sent_tb = b.now_tb - 200; rs.forward_rate = 2000000;
    bbr_main(&b, &rs, &cwnd, &pace, 1000, 400000, 1);
    if (!b.udp.draining || pace >= b.udp.safe_rate || b.inflight_hi != hi) FAIL("single congestion report must drain without cutting hi");
    rs.forward.marks = BBR_FWD_VALID | BBR_FWD_DRAINED; rs.forward.delay_us = 0; rs.forward_rate = b.udp.safe_rate;
    b.now_tb += 2001; rs.forward_sent_tb = b.now_tb - 2000;
    bbr_main(&b, &rs, &cwnd, &pace, 1000, 300000, 1);
    if (b.udp.draining) FAIL("fresh drained signal must restore confirmed limits");
    b.now_tb = b.udp.next_tb + 1; rs.forward_sent_tb = b.now_tb - 2000;
    bbr_main(&b, &rs, &cwnd, &pace, 1000, 400000, 1);
    if (!b.udp.deadline_tb) FAIL("next probe must be allowed after successful drain");
    uint32_t prev_rate = b.udp.safe_rate, raise = b.udp.step_rate - prev_rate;
    b.now_tb += 2100; rs.forward_sent_tb = b.now_tb - 2000;
    rs.forward.marks = BBR_FWD_VALID | BBR_FWD_QUEUE; rs.forward.delay_us = 30000; rs.forward_rate = 2000000;
    bbr_main(&b, &rs, &cwnd, &pace, 1000, 400000, 1);
    if (!b.udp.draining || b.inflight_hi >= hi || b.udp.safe_rate != prev_rate - raise)
        FAIL("repeated forward congestion may lower the bound by one step, not to instantaneous RX");
    rs.data_pending = 0; rs.forward_sent_tb = 0; b.now_tb++;
    bbr_main(&b, &rs, &cwnd, &pace, 1000, 0, 0);
    if (b.udp.deadline_tb || b.udp.draining || cwnd != b.inflight_hi) FAIL("no data must restore the confirmed limit");
    PASS(); return 0;
}

static int test_udp_probe_ladder(void) {
    MSEG("UDP CRUISE probe ladder, clipping and restart");
    const uint8_t steps[] = {1, 2, 4, 6, 8, 16, 16};
    for (unsigned budget = 20; budget <= 50; budget += 30) {
        struct bbr b = {.now_tb = 10000}; bbr_init(&b);
        b.mode = BBR_PROBE_BW; b.cycle_idx = BBR_BW_PROBE_CRUISE; b.full_bw_reached = 1;
        b.min_rtt_us = b.probe_rtt_min_us = 200000; b.bw_hi[0] = 163840;
        uint32_t cwnd = 500000, pace = 2500000;
        struct bbr_rate_sample rs = {.rtt_us = 200000, .acked_bytes = 1000, .is_native_udp = 1,
            .data_pending = 1, .window_limit = 4000000, .data_to_ack_us = 200000,
            .udp_probe_max_pct = 16, .udp_probe_budget_pct = (uint8_t)budget, .udp_probe_shape = BBR_UDP_PROBE_STEP,
            .forward = {.marks = BBR_FWD_VALID | BBR_FWD_DRAINED}};
        bbr_main(&b, &rs, &cwnd, &pace, 1000, 400000, 1);
        for (unsigned i = 0; i < sizeof(steps); i++) {
            uint32_t safe = pace, hi = b.inflight_hi, requested = (uint32_t)((uint64_t)safe * steps[i] / 100);
            b.now_tb = b.udp.next_tb + 1; rs.forward_sent_tb = b.now_tb - 2000; rs.forward_rate = safe;
            bbr_main(&b, &rs, &cwnd, &pace, 1000, 400000, 1);
            if (!b.udp.deadline_tb || b.udp.step_pct != steps[i] || pace <= safe || pace - safe > requested || b.inflight_hi != hi)
                FAIL("probe must respect the ladder without moving the confirmed bound");
            if ((budget == 50 || steps[i] <= 4) != (pace - safe == requested)) FAIL("incorrect step clipping");
            b.now_tb = b.udp.confirm_tb - 1; rs.forward_sent_tb = b.now_tb - 2000; rs.forward_rate = pace;
            bbr_main(&b, &rs, &cwnd, &pace, 1000, 400000, 1);
            if (!b.udp.deadline_tb || b.inflight_hi != hi) FAIL("a too-early ACK must not confirm or advance the probe");
            b.now_tb++; rs.forward_sent_tb++;
            bbr_main(&b, &rs, &cwnd, &pace, 1000, 400000, 1);
            if (b.udp.deadline_tb || b.inflight_hi != cwnd || cwnd <= hi || b.udp.safe_rate != pace)
                FAIL("fresh clean feedback must confirm exactly one step");
        }

        b.now_tb = b.udp.next_tb + 1; rs.forward_sent_tb = b.now_tb - 2000;
        bbr_main(&b, &rs, &cwnd, &pace, 1000, 400000, 1);
        if (!b.udp.deadline_tb || b.udp.step_pct != 16) FAIL("the ladder must stop growing at the ceiling");
        uint32_t safe = b.udp.safe_rate, hi = b.inflight_hi;
        for (unsigned abort = 0; abort < 6; abort++) {
            struct bbr interrupted = b;
            struct bbr_rate_sample sample = rs;
            uint32_t window = cwnd, rate = pace;
            interrupted.now_tb++;
            if (abort == 0) {
                interrupted.now_tb = interrupted.udp.deadline_tb;
                if (!bbr_udp_probe_expire(&interrupted, &window, &rate)) FAIL("probe timer did not roll back");
            } else {
                if (abort == 1) interrupted.now_tb = interrupted.udp.deadline_tb;
                if (abort == 2) sample.forward.marks |= BBR_FWD_QUEUE;
                if (abort == 3) { sample.lost = 20000; sample.tx_in_flight = 400000; sample.forward_sent_tb = 0; }
                if (abort == 4) { sample.data_pending = 0; sample.forward_sent_tb = 0; }
                if (abort == 5) interrupted.now_tb = interrupted.probe_rtt_min_stamp_tb + 50001;
                bbr_main(&interrupted, &sample, &window, &rate, 1000, abort == 4 ? 0 : 400000, 1);
            }
            if (interrupted.udp.step_rank || interrupted.udp.deadline_tb || interrupted.inflight_hi != hi ||
                interrupted.udp.safe_rate != safe) FAIL("cancelled probe must reset the ladder and keep confirmed limits");
        }
    }
    PASS(); return 0;
}

static int test_udp_probe_confirmation_time(void) {
    MSEG("UDP CRUISE confirmation adapts to RTT and ACK and needs a fresh sample");
    const struct { uint32_t rtt, feedback, observe, confirm, horizon; } cases[] = {
        {20000, 20000, 20000, 42500, 52500},
        {80000, 95000, 40000, 135000, 157500},
        {200000, 200000, 100000, 302500, 352500},
        {400000, 455055, 100000, 555100, 607500},
    };
    for (unsigned i = 0; i < sizeof(cases) / sizeof(*cases); i++) {
        struct bbr b = {.now_tb = (UINT64_C(1) << 32) - 1000}; bbr_init(&b);
        b.mode = BBR_PROBE_BW; b.cycle_idx = BBR_BW_PROBE_CRUISE; b.full_bw_reached = 1;
        b.min_rtt_us = b.probe_rtt_min_us = cases[i].rtt; b.bw_hi[0] = 163840;
        struct bbr_rate_sample rs = {.rtt_us = cases[i].rtt, .acked_bytes = 1000, .is_native_udp = 1,
            .data_pending = 1, .window_limit = 4000000, .forward_rate = 2500000, .data_to_ack_us = cases[i].feedback,
            .udp_probe_max_pct = 1, .udp_probe_budget_pct = 20, .udp_probe_shape = BBR_UDP_PROBE_STEP,
            .forward = {.marks = BBR_FWD_VALID | BBR_FWD_DRAINED}};
        uint32_t cwnd = 500000, pace = 2500000;
        bbr_main(&b, &rs, &cwnd, &pace, 1000, 400000, 1);
        b.now_tb = b.udp.next_tb + 1; rs.forward_sent_tb = b.now_tb - cases[i].feedback / 100;
        bbr_main(&b, &rs, &cwnd, &pace, 1000, 400000, 1);
        const uint64_t confirm = b.udp.confirm_tb, deadline = b.udp.deadline_tb, fresh = b.udp.feedback_after_tb;
        if (b.udp.extended_horizon || !deadline || confirm != b.udp.started_tb + cases[i].confirm / 100 ||
            deadline != b.udp.started_tb + cases[i].horizon / 100 || fresh != b.udp.started_tb + cases[i].observe / 100)
            FAIL("wrong confirmation or rollback timing");

        rs.forward_rate = pace; rs.forward_sent_tb = fresh;
        b.now_tb = confirm - 1;
        bbr_main(&b, &rs, &cwnd, &pace, 1000, 400000, 1);
        if (b.udp.deadline_tb != deadline || b.inflight_hi != 500000) FAIL("fresh ACK before min confirmation was accepted");

        b.now_tb = confirm; rs.forward_sent_tb = fresh - 1; rs.rtt_us /= 2;
        bbr_main(&b, &rs, &cwnd, &pace, 1000, 400000, 1);
        if (b.udp.deadline_tb != deadline || b.udp.confirm_tb != confirm || b.udp.feedback_after_tb != fresh || b.inflight_hi != 500000)
            FAIL("RTT change or stale ACK must not advance an active probe");

        struct bbr expired = b;
        uint32_t expired_window = cwnd, expired_rate = pace;
        expired.now_tb = deadline; rs.forward_sent_tb = fresh + 1;
        bbr_main(&expired, &rs, &expired_window, &expired_rate, 1000, 400000, 1);
        if (expired.udp.deadline_tb || expired_window != 500000 || expired_rate != b.udp.safe_rate ||
            expired.diag_reason != BBR_DIAG_FEEDBACK_TIMEOUT) FAIL("a clean ACK at the deadline must not confirm the step");

        b.now_tb++;
        bbr_main(&b, &rs, &cwnd, &pace, 1000, 400000, 1);
        if (b.udp.deadline_tb || b.udp.confirm_tb || b.udp.feedback_after_tb || b.inflight_hi <= 500000 ||
            b.diag_reason != BBR_DIAG_PROBE_ACCEPTED) FAIL("fresh ACK within the confirmation interval must commit the step");
    }
    PASS(); return 0;
}

/* Отдельные эпизоды очереди без активной пробы. Проверяем предел коррекции и её область применения. */
static int test_udp_recurring_queue(void) {
    MSEG("Short RTT recurring forward queue corrects the confirmed rate once per drain");
    const struct { uint32_t rtt, safe, rx, marks, multiple_data, expected; } cases[] = {
        {6000, 1000000, 800000, 0, 1, 950000}, {6000, 1000000, 980000, 0, 1, 980000},
        {6000, 1000000, 800000, BBR_FWD_NOISY, 1, 1000000}, {6000, 1000000, 800000, BBR_FWD_LOSS, 1, 1000000},
        {6000, 100000, 80000, 0, 0, 100000}, {6000, 100000, 80000, 0, 1, 95000}, {80000, 1000000, 800000, 0, 1, 1000000}
    };
    for (unsigned i = 0; i < sizeof(cases) / sizeof(*cases); i++) {
        struct bbr b = {.now_tb = 10000}; bbr_init(&b);
        b.mode = BBR_PROBE_BW; b.cycle_idx = BBR_BW_PROBE_CRUISE; b.full_bw_reached = 1;
        b.min_rtt_us = b.probe_rtt_min_us = b.udp.baseline_us = cases[i].rtt;
        uint32_t cwnd = 32000, pace = cases[i].safe;
        b.udp.safe_rate = pace; b.udp.safe_cwnd = b.inflight_hi = cwnd;
        struct bbr_rate_sample rs = {.rtt_us = cases[i].rtt, .acked_bytes = 1000, .is_native_udp = 1, .data_pending = 1,
            .window_limit = 100000, .forward_rate = cases[i].rx, .data_to_ack_us = cases[i].rtt,
            .forward = {.marks = BBR_FWD_VALID | BBR_FWD_QUEUE, .delay_us = 10000, .multiple_data = cases[i].multiple_data},
            .forward_sent_tb = b.now_tb - 1};
        bbr_main(&b, &rs, &cwnd, &pace, 1000, 1000, 1);
        if (!b.udp.draining || b.udp.safe_rate != cases[i].safe) FAIL("first queue report changed the confirmed rate");
        b.now_tb += 2; rs.forward_sent_tb += 2;
        bbr_main(&b, &rs, &cwnd, &pace, 1000, 1000, 1);
        if (!b.udp.draining || b.udp.safe_rate != cases[i].safe) FAIL("duplicate report counted as a second congestion episode");
        b.now_tb += 2; rs.forward_sent_tb += 2;
        rs.forward.marks = BBR_FWD_VALID | BBR_FWD_DRAINED; rs.forward.delay_us = 0;
        bbr_main(&b, &rs, &cwnd, &pace, 1000, 1000, 1);
        if (b.udp.draining || b.udp.deadline_tb) FAIL("fresh drained report did not restore cruise");
        struct bbr stale = b;
        struct bbr_rate_sample late = rs;
        uint32_t window = cwnd, rate = pace;
        late.forward.marks = BBR_FWD_VALID | BBR_FWD_QUEUE;
        late.forward_sent_tb = b.now_tb; stale.now_tb++;
        bbr_main(&stale, &late, &window, &rate, 1000, 1000, 1);
        if (stale.udp.safe_rate != cases[i].safe) FAIL("feedback for DATA sent during drain changed confirmed pacing");
        b.now_tb += 2; rs.forward_sent_tb += 2;
        rs.forward.marks = BBR_FWD_VALID | BBR_FWD_QUEUE | cases[i].marks; rs.forward.delay_us = 10000;
        bbr_main(&b, &rs, &cwnd, &pace, 1000, 1000, 1);
        if (!b.udp.draining || b.udp.safe_rate != cases[i].expected) FAIL("incorrect correction after a second queue at confirmed pacing");
    }
    PASS(); return 0;
}

/* Один загруженный путь в CRUISE. Каждый ACK явно задаёт возраст и момент отправки DATA. */
static void low_rtt_cruise(struct bbr* b, struct bbr_rate_sample* rs, uint32_t rtt, uint32_t rate) {
    b->now_tb = 100000; bbr_init(b);
    b->mode = BBR_PROBE_BW; b->cycle_idx = BBR_BW_PROBE_CRUISE; b->full_bw_reached = 1;
    b->min_rtt_us = b->probe_rtt_min_us = b->udp.baseline_us = rtt;
    b->inflight_hi = b->udp.safe_cwnd = 4000; b->udp.safe_rate = rate;
    b->bw_hi[0] = (uint32_t)((uint64_t)rate * BW_UNIT / 1000000);
    *rs = (struct bbr_rate_sample){.acked_bytes=1000, .delivered=1000, .interval_us=3000, .rtt_us=rtt,
        .is_native_udp=1, .data_pending=1, .data_to_ack_us=3000, .forward_rate=rate, .window_limit=8388608,
        .forward_sent_tb=b->now_tb-30, .tx_in_flight=4000, .pacer_slack_us=2000,
        .forward={.marks=BBR_FWD_VALID | BBR_FWD_DRAINED}};
}

enum passive_case {
    FREE_PATH, FLAT_LOAD, EXACT_SEVEN, SMALL_LOAD, STANDING_QUEUE, LATE_QUEUE, ACK_QUEUE, REL_TT_RISE,
    CLOCK_STEP, RETRY_DATA, NO_TIMING, MISSING_ACK, ONE_PAIR
};

/* Две независимые пары по 40+40 мс, ACK каждой пачки переставлены. Передача в момент
 * start+160мс закрывает последнее окно. Шаг 20мс также проверяет перекрывающиеся окна. */
static void passive_series(struct bbr* b, uint64_t start, enum passive_case scenario) {
    for (unsigned h = 0; h < 8; h++) {
        int high = (h & 2) && scenario != FLAT_LOAD && !(scenario == ONE_PAIR && h >= 4);
        unsigned count = high ? 11 : 10;
        uint64_t origin = start + h * 20000;
        for (unsigned n = 0; n < count; n++) {
            uint32_t bytes = scenario == SMALL_LOAD ? 600 : high && n == 10 && scenario == EXACT_SEVEN ? 700 : 1000;
            bbr_passive_tx(b, 1 + h*16 + n, origin + n*100, bytes, n == 2 && scenario == RETRY_DATA);
        }
        for (int n = count - 1; n >= 0; n--) {
            if (n == 3 && scenario == MISSING_ACK) continue;
            uint32_t rtt = 1500;
            int64_t rel_tt = -INT64_C(4000000000) + h;
            if (scenario == STANDING_QUEUE || (scenario == LATE_QUEUE && high && (h & 1) && n >= 9)) {
                rtt += 1200; rel_tt += 1200;
            }
            if (scenario == ACK_QUEUE && high) rtt += 800;
            if (scenario == REL_TT_RISE && high) rel_tt += 600;
            if (scenario == CLOCK_STEP && h >= 4) rel_tt += 100000;
            if (scenario == NO_TIMING && n == 1) rtt = 0;
            bbr_passive_ack(b, 1 + h*16 + n, origin + n*100, rtt, rel_tt, 0);
        }
    }
    bbr_passive_tx(b, 129, start + 160000, 1000, 0);
}

static int test_passive_rtt(void) {
    MSEG("UDP passive RTT uses raw independent windows and a real post-growth DATA");
    for (int scenario = FREE_PATH; scenario <= ONE_PAIR; scenario++) {
        struct bbr b = {0}; struct bbr_rate_sample rs;
        low_rtt_cruise(&b, &rs, 1400, 2000000);
        uint64_t start = b.now_tb * 100;
        passive_series(&b, start, scenario);
        struct bbr_passive_rtt* p = &b.passive;
        if (scenario != FREE_PATH && p->prior_us) {
            DEBUG_ERROR(DEBUG_CATEGORY_DEBUG, "False passive confirmation scenario=%d first=%llu second=%llu", scenario,
                (unsigned long long)p->prior_us, (unsigned long long)p->sample_us);
            FAIL("false passive confirmation");
        }
        if (scenario == FREE_PATH && (p->matched != 2 || p->sample_us != start + 141000 || p->prior_us != start + 61000 ||
            p->sample_rtt_us != 1500 || p->sample_rel_tt_us != -INT64_C(4000000000) + 7))
            FAIL("missing or misaligned independent measurements");
        if (scenario == EXACT_SEVEN && p->matched) FAIL("exactly 7 percent must not qualify");
    }
    PASS(); return 0;
}

static int test_passive_history(void) {
    MSEG("UDP passive RTT bounds history, preserves minima and drops old epochs");
    struct bbr b = {0}; struct bbr_rate_sample rs;
    low_rtt_cruise(&b, &rs, 120000, 2000000);
    uint64_t start = b.now_tb * 100;
    bbr_passive_tx(&b, 1, start, 1000, 0);
    if (b.passive.half_us != 30000) FAIL("half BDP");
    for (unsigned i = 1; i < 50; i++) {
        uint64_t tx = start + i*30000;
        bbr_passive_tx(&b, i+1, tx, 1000, 0);
        bbr_passive_ack(&b, i+1, tx, 120000, 30, 0);
    }
    bbr_passive_ack(&b, 1, start, 1, -50000, 0);
    if (b.passive.origin_us == start || b.passive.prior_us) FAIL("straggler changed a reused slot");
    bbr_init(&b);
    if (b.passive.origin_us || b.passive.anchor_us) FAIL("passive history survived reset");
    low_rtt_cruise(&b, &rs, 1400, 125000);
    bbr_passive_tx(&b, 1, start, 1000, 0);
    if (b.passive.half_us != 65536) FAIL("16KiB floor");
    bbr_passive_ack(&b, 1, start, 1470, 500, 0);
    bbr_passive_tx(&b, 2, start+1, 1000, 0);
    bbr_passive_ack(&b, 2, start+1, 1510, -180, 0);
    if (b.passive.windows[0].rtt_us != 1470 || b.passive.windows[0].rel_tt_us != -180) FAIL("raw independent minima");
    bbr_passive_tx(&b, (1ULL<<32)+1, start+2, 1000, 0);
    if (b.passive.windows[0].rtt_us || b.passive.windows[0].bytes != 1000) FAIL("old path generation");
    PASS(); return 0;
}

static int test_passive_shift(void) {
    MSEG("UDP passive RTT distinguishes brief jitter from persistent RTT or relTT shifts");
    enum { SPIKE, RAISED_RTT, RAISED_REL_TT, LARGE_RTT, LARGE_REL_TT };
    for (unsigned scenario = SPIKE; scenario <= LARGE_REL_TT; scenario++) {
        struct bbr b = {0}; struct bbr_rate_sample rs;
        low_rtt_cruise(&b, &rs, 1400, 2000000);
        uint64_t start = b.now_tb * 100;
        passive_series(&b, start, FREE_PATH);
        uint64_t confirmed = b.passive.prior_us;
        if (!confirmed) FAIL("missing initial confirmations");
        for (unsigned h = 0; h < 4; h++) {
            uint64_t tx = start + 160000 + h * 20000;
            uint32_t rtt = 1500;
            int64_t rel_tt = -INT64_C(4000000000) + 8 + h;
            if (scenario == RAISED_RTT || (scenario == SPIKE && h < 3)) rtt += 500;
            if (scenario == RAISED_REL_TT) rel_tt += 500;
            if (scenario == LARGE_RTT) rtt += 1000;
            if (scenario == LARGE_REL_TT) rel_tt += 1000;
            for (unsigned n = 0; n < 10; n++) {
                unsigned id = 129 + h*10 + n;
                if (n) bbr_passive_tx(&b, id, tx+n*100, 1000, 0);
                bbr_passive_ack(&b, id, tx+n*100, rtt, rel_tt, 0);
            }
            bbr_passive_tx(&b, 139 + h*10, tx+20000, 1000, 0);
            int revoked = scenario >= LARGE_RTT ? h >= 1 : scenario != SPIKE && h == 3;
            if (b.passive.prior_us != (revoked ? 0 : confirmed)) FAIL("wrong lifetime after delay shift");
        }
    }
    PASS(); return 0;
}

static int test_passive_decision(void) {
    MSEG("UDP passive refresh preserves measurement age, vetoes and active fallback");
    struct bbr b = {0}; struct bbr_rate_sample rs;
    low_rtt_cruise(&b, &rs, 1400, 2000000);
    uint32_t cwnd = 4000, pace = 2000000;
    b.now_tb += BBR_PROBE_RTT_WIN_MS * 10ULL + 1;
    passive_series(&b, b.now_tb * 100 - 170000, FREE_PATH);
    uint64_t stamp = b.passive.sample_us / 100;
    rs.rtt_us = 1900; rs.forward_sent_tb = b.now_tb - 30;
    for (unsigned i = 0; i < 7; i++) {
        struct bbr s = b; struct bbr_rate_sample sample = rs;
        uint32_t window = cwnd, rate = pace;
        if (i == 0) s.now_tb += 10001;
        if (i == 1) sample.forward.marks |= BBR_FWD_QUEUE;
        if (i == 2) sample.forward.marks |= BBR_FWD_NOISY;
        if (i == 3) sample.lost = 1000;
        if (i == 4) s.udp.rebase = 1;
        if (i == 5) sample.is_native_udp = 0;
        if (i == 6) bbr_note_loss(&s);
        bbr_main(&s, &sample, &window, &rate, 1000, 0, 0);
        if (s.passive.skipped || s.mode != BBR_PROBE_RTT) FAIL("veto failed to fall back");
    }
    struct bbr lower = b;
    rs.rtt_us = 1300;
    bbr_main(&lower, &rs, &cwnd, &pace, 1000, 0, 0);
    if (lower.min_rtt_us != 1300 || lower.min_rtt_stamp_tb != lower.now_tb) FAIL("better current measurement lost");
    rs.rtt_us = 1900; rs.forward.marks = 0;
    bbr_main(&b, &rs, &cwnd, &pace, 1000, 0, 0);
    if (b.passive.skipped != 1 || b.mode != BBR_PROBE_BW || b.probe_rtt_last_done_tb || b.probe_rtt_min_us != 1500 ||
        b.probe_rtt_min_stamp_tb != stamp || b.min_rtt_us != 1400 || b.passive.prior_us) FAIL("passive refresh lifetime");
    if (!b.diag_rtt.result || strcmp(b.diag_rtt.result, "skipped")) FAIL("monitor lost passive confirmation");
    b.now_tb = stamp + BBR_PROBE_RTT_WIN_MS * 10ULL + 1;
    b.udp.peak_data_to_ack_us = 0; // Без оценки оборота ACK следующая проба требует полного осушения.
    bbr_main(&b, &rs, &cwnd, &pace, 1000, 0, 0);
    if (b.mode != BBR_PROBE_RTT || b.passive.skipped != 1 || !b.probe_rtt_hold_deadline_tb) FAIL("passive sample reused");
    bbr_passive_ack(&b, 130, b.now_tb*100-100, 1600, 900, 0);
    if (b.passive.hold_min_us) FAIL("measurement predates actual hold");
    for (unsigned i = 0; i < 3; i++)
        bbr_passive_ack(&b, 131+i, b.now_tb*100+100+i*20000, 1850, 1000, 0);
    b.now_tb = b.probe_rtt_hold_deadline_tb; rs.prior_delivered = b.delivered;
    bbr_main(&b, &rs, &cwnd, &pace, 1000, 0, 0);
    if (b.mode == BBR_PROBE_RTT || b.passive.anchor_us != 1850) FAIL("active hold did not validate the new anchor");
    if (!b.diag_rtt.method || strcmp(b.diag_rtt.method, "full") || !b.diag_rtt.result || strcmp(b.diag_rtt.result, "hold"))
        FAIL("monitor did not replace passive confirmation with active hold");
    /* Один особенно быстрый ACK меняет minRTT, но не уровень, воспроизводимый на полных окнах. */
    b.cycle_idx = BBR_BW_PROBE_CRUISE;
    b.now_tb++; rs.rtt_us = 1050; rs.prior_delivered = b.delivered;
    bbr_main(&b, &rs, &cwnd, &pace, 1000, 0, 0);
    if (b.min_rtt_us != 1050) FAIL("raw minimum lost after active hold");
    passive_series(&b, b.now_tb*100, ONE_PAIR);
    if (b.passive.anchor_us != 1850 || !b.passive.sample_us) FAIL("isolated low ACK lowered the window reference");
    passive_series(&b, b.now_tb*100 + 500000, FREE_PATH);
    if (b.passive.anchor_us != 1500 || !b.passive.prior_us) FAIL("repeatable lower delay did not lower the window reference");
    PASS(); return 0;
}

static int test_passive_jitter(void) {
    MSEG("UDP jitter up to 5 ms changes the comparison tolerance, never the raw samples");
    struct bbr b = {0}; struct bbr_rate_sample rs;
    low_rtt_cruise(&b, &rs, 1400, 2000000);
    uint32_t cwnd = 4000, pace = 2000000;
    uint64_t start = b.now_tb * 100 + 5000000;
    /* Чередуем 20 и 22 КБ. Минимумы гуляют на 800 мкс, внутри окон добавка доходит до 5 мс. */
    for (unsigned h = 0; h < 32; h++) {
        uint64_t tx = start + h * 20000;
        unsigned count = h & 2 ? 11 : 10;
        b.now_tb = (tx + 9000) / 100;
        for (unsigned n = 0; n < count; n++) {
            uint32_t delay = ((h / 2 + 1) % 4 < 2 ? 800 : 0) + (n % 3) * 2100;
            bbr_passive_tx(&b, h*16+n+1, tx+n*100, 1000, 0);
            bbr_passive_ack(&b, h*16+n+1, tx+n*100, 1500+delay, 700+delay/2, 0);
        }
    }
    b.now_tb = (start + 640000) / 100;
    bbr_passive_tx(&b, 513, b.now_tb*100, 1000, 0);
    if (!b.passive.prior_us || b.passive.jitter_us < 200 || b.passive.sample_rtt_us != 2300 ||
        b.passive.sample_rel_tt_us != 1100) FAIL("failed to match raw jittered windows");
    rs.rtt_us = 6500; rs.forward.marks = 0;
    bbr_main(&b, &rs, &cwnd, &pace, 1000, 0, 0);
    if (b.passive.skipped != 1 || b.min_rtt_us != 1400 || b.probe_rtt_min_us != 2300) FAIL("jitter raised the long minimum");
    PASS(); return 0;
}

static int test_passive_recent(void) {
    MSEG("UDP sparse video after confirmed growth distinguishes a spike from a DATA or ACK delay change");
    enum { STABLE, ONE_SPIKE, SLOW_DATA, SLOW_ACK, REL_TT_ONLY };
    for (unsigned mode = STABLE; mode <= REL_TT_ONLY; mode++) {
        struct bbr b = {0}; struct bbr_rate_sample rs;
        low_rtt_cruise(&b, &rs, 1400, 2000000);
        uint32_t cwnd = 4000, pace = 2000000;
        b.now_tb += 50000;
        uint64_t start = b.now_tb * 100;
        passive_series(&b, start, FREE_PATH);
        for (unsigned i = 0; i < 20; i++) {
            uint64_t tx = start + 160000 + i*20000;
            b.now_tb = (tx + 7000) / 100;
            if (i) bbr_passive_tx(&b, 129+i, tx, 1000, 0);
            rs.rtt_us = mode == SLOW_DATA || mode == SLOW_ACK || (mode == ONE_SPIKE && i == 19) ? 5500 : 1500;
            int64_t rel_tt = -INT64_C(4000000000) + (mode == SLOW_DATA || mode == REL_TT_ONLY ? 4000 : 0);
            bbr_passive_ack(&b, 129+i, tx, rs.rtt_us, rel_tt, 0);
        }
        if (!b.passive.prior_us) FAIL("low volume destroyed the old pair before the decision");
        rs.forward.marks = 0;
        bbr_main(&b, &rs, &cwnd, &pace, 1000, 0, 0);
        if ((b.mode == BBR_PROBE_RTT) != (mode >= SLOW_DATA) || b.passive.skipped != (mode < SLOW_DATA))
            FAIL("wrong decision for recent sparse ACKs");
    }
    PASS(); return 0;
}

/* Пять отдельных слотов ACK. Первый быстрый ACK не должен скрывать остальные четыре. */
static void probe_recent_data(struct bbr* b, uint32_t first_us, uint32_t rest_us) {
    b->now_tb += 50001;
    uint64_t now = b->now_tb;
    for (unsigned i = 0; i < 5; i++) {
        uint32_t rtt = i ? rest_us : first_us;
        b->now_tb = now - 900 + i * 200;
        uint64_t tx = b->now_tb * 100 - rtt;
        bbr_passive_tx(b, i+1, tx, 1000, 0);
        bbr_passive_ack(b, i+1, tx, rtt, rtt/2, 0);
    }
    b->now_tb = now;
}

static int test_udp_probe_conditions(void) {
    MSEG("UDP PROBE_RTT needs recent stable feedback and room for at least one more DATA");
    enum { STABLE, ELEVATED, UNEVEN, STALE, LOST, NARROW, CAPPED, EXCESS_JITTER };
    for (unsigned mode = STABLE; mode <= EXCESS_JITTER; mode++) {
        struct bbr b = {0}; struct bbr_rate_sample rs;
        uint32_t cwnd = 32000, pace = mode == NARROW ? 200000 : 4000000;
        low_rtt_cruise(&b, &rs, 2000, pace);
        b.udp.peak_data_to_ack_us = 6500;
        if (mode == ELEVATED) probe_recent_data(&b, 5100, 5100);
        else probe_recent_data(&b, 2100, mode == UNEVEN ? 8500 : 4500);
        if (mode == STALE) b.now_tb += 1200;
        if (mode == LOST) bbr_passive_tx(&b, 6, b.now_tb*100-100, 1000, 1);
        if (mode == CAPPED) rs.window_limit = 4500;
        if (mode == EXCESS_JITTER) rs.forward.jitter_us = 5100;
        bbr_main(&b, &rs, &cwnd, &pace, 1000, 0, 0);
        if (b.mode != BBR_PROBE_RTT || !!b.rtt_step.rate != (mode == STABLE) || !!b.probe_rtt_hold_deadline_tb != (mode != STABLE))
            FAIL("wrong initial probe depth");
    }
    PASS(); return 0;
}

/* ACK четырёх DATA одной ступени. Во второй половине независимо сдвигаем RTT и relTT.
 * Внутри каждой половины подтверждения приходят в обратном порядке. */
static void probe_step_data(struct bbr* b, uint32_t rtt, uint32_t rtt_shift, int64_t rel_tt_shift) {
    uint64_t start = b->rtt_step.start_tb * 100;
    uint32_t half = b->rtt_step.half_us;
    for (unsigned i = 0; i < 4; i++) {
        uint64_t tx = start + 100 + (i^1) * half / 2;
        bbr_passive_ack(b, i+1, tx, rtt + i*10 + (i >= 2 ? rtt_shift : 0), -4000000 + (i >= 2 ? rel_tt_shift : 0), 0);
    }
    b->now_tb += (2 * half + 99) / 100;
}

static int test_udp_probe_adaptive(void) {
    MSEG("UDP PROBE_RTT limits pacing by jitter and caps full ACK time without learning a queue");
    const unsigned jitter[] = {50, 250, 600, 1200, 3120}, pct[] = {95, 90, 80, 65, 65};
    for (unsigned i = 0; i < sizeof(jitter)/sizeof(*jitter); i++) {
        struct bbr b = {0}; struct bbr_rate_sample rs;
        uint32_t cwnd = 32000, pace = 4000000;
        low_rtt_cruise(&b, &rs, 2000, pace);
        b.udp.safe_cwnd = cwnd;
        b.udp.peak_data_to_ack_us = 30000;
        b.passive.jitter_us = i == 4 ? 50 : jitter[i];
        rs.rtt_jitter_us = 1400; // При наличии истории отдельные медленные ACK не задают ступень.
        if (i == 4) probe_recent_data(&b, 2600, 6500); // Недавние минимумы расходятся при ещё низкой оценке шума.
        else probe_recent_data(&b, 2100, 2100);
        bbr_main(&b, &rs, &cwnd, &pace, 1000, 32000, 0);
        if (i == 4 && (b.rtt_step.half_us != 50000 || b.rtt_step.limit_us != 3000)) FAIL("fresh jitter ignored");
        if (b.mode != BBR_PROBE_RTT || b.rtt_step.start_tb || b.probe_rtt_hold_deadline_tb) FAIL("observation before flight drain");
        if (pace != 40000 * pct[i] || b.rtt_step.ack_budget_us != 4500 + 2*jitter[i] ||
            cwnd != (uint64_t)pace * b.rtt_step.ack_budget_us / 1000000 + 1000) FAIL("incorrect adaptive limits");
        b.now_tb += 30; rs.prior_delivered = b.delivered;
        bbr_main(&b, &rs, &cwnd, &pace, 1000, 2000, 0);
        if (b.rtt_step.start_tb != b.now_tb) FAIL("missing adaptive observation");
        bbr_passive_ack(&b, 1, b.now_tb*100-100, 1, 0, BBR_FWD_QUEUE);
        if (b.passive.hold.count || b.passive.hold.breaks) FAIL("old DATA contaminated observation");
        probe_step_data(&b, 2100, 0, 30);
        rs.prior_delivered = b.delivered;
        bbr_main(&b, &rs, &cwnd, &pace, 1000, 0, 0);
        if (b.mode != BBR_PROBE_BW || b.rtt_step.rate || b.probe_rtt_last_done_tb != b.now_tb ||
            b.min_rtt_us != 2000 || pace != 4000000 || cwnd != 32000) FAIL("clean step did not restore cruise");
        if (!b.diag_rtt.result || strcmp(b.diag_rtt.result, "confirmed") || b.diag_rtt.pct != pct[i])
            FAIL("monitor lost adaptive step after exit");
    }
    PASS(); return 0;
}

static int test_udp_probe_fallback(void) {
    MSEG("UDP PROBE_RTT rechecks relTT and RTT at lower pacing, rejects persistent delay and dirty samples");
    enum { SECOND_OK, PERSISTENT, RTT_SHIFT, REL_TT_SHIFT, LOSS, QUEUE, HIGH_RTT };
    for (unsigned mode = SECOND_OK; mode <= HIGH_RTT; mode++) {
        struct bbr b = {0}; struct bbr_rate_sample rs;
        uint32_t cwnd = 32000, pace = 4000000;
        uint32_t rtt_shift = mode == RTT_SHIFT ? 4000 : 0;
        int64_t rel_tt_shift = mode == REL_TT_SHIFT ? 4000 : 0;
        low_rtt_cruise(&b, &rs, mode == HIGH_RTT ? 50000 : 2000, pace);
        b.udp.peak_data_to_ack_us = 5000; rs.rtt_jitter_us = 600;
        probe_recent_data(&b, 2100, 2100);
        bbr_main(&b, &rs, &cwnd, &pace, 1000, 0, 0);
        if (mode != HIGH_RTT) {
            if (!b.rtt_step.start_tb) FAIL("missing gentle step");
            probe_step_data(&b, rtt_shift || rel_tt_shift ? 2100 : 3500, rtt_shift, rel_tt_shift);
            if (mode == LOSS) rs.lost = 1000;
            if (mode == QUEUE) rs.forward.marks = BBR_FWD_VALID | BBR_FWD_QUEUE;
            rs.prior_delivered = b.delivered;
            bbr_main(&b, &rs, &cwnd, &pace, 1000, 0, 0);
        }
        if (mode <= REL_TT_SHIFT) {
            if (!b.rtt_step.second || pace != 2600000 || b.passive.hold.count) FAIL("wrong second step");
            if (!b.diag_rtt.method || strcmp(b.diag_rtt.method, "step2") || b.diag_rtt.pct != 65)
                FAIL("monitor lost deeper step");
            const char* reason = mode == RTT_SHIFT ? "rtt-shift" : mode == REL_TT_SHIFT ? "rel-tt-shift" : "above-base";
            if (!b.diag_rtt.reason || strcmp(b.diag_rtt.reason, reason)) {
                DEBUG_ERROR(DEBUG_CATEGORY_DEBUG, "PROBE_RTT step2 expected=%s actual=%s", reason, b.diag_rtt.reason ? b.diag_rtt.reason : "missing");
                FAIL("incorrect PROBE_RTT step2 reason");
            }
            b.now_tb++; rs.prior_delivered = b.delivered;
            bbr_main(&b, &rs, &cwnd, &pace, 1000, 0, 0);
            probe_step_data(&b, mode == PERSISTENT ? 3500 : 2100, rtt_shift, rel_tt_shift);
            rs.prior_delivered = b.delivered;
            bbr_main(&b, &rs, &cwnd, &pace, 1000, 0, 0);
        }
        if (b.rtt_step.rate || (mode != HIGH_RTT && b.min_rtt_us != 2000)) FAIL("unverified base or stale step");
        if (mode == SECOND_OK) {
            if (b.mode != BBR_PROBE_BW || pace != 4000000) FAIL("second step did not complete");
        } else if (b.mode != BBR_PROBE_RTT || !b.probe_rtt_hold_deadline_tb || b.passive.hold_min_us || b.passive.hold.count)
            FAIL("full hold reused gentle samples or was skipped");
    }
    PASS(); return 0;
}

static int test_udp_probe_two_loads(void) {
    MSEG("UDP raised baseline requires matching clean minima under both pacing and full flight limits");
    enum { MATCH, TOO_EARLY, DIFFERENT, LOSS, REL_TT_SHIFT };
    for (unsigned mode = MATCH; mode <= REL_TT_SHIFT; mode++) {
        struct bbr b = {0}; struct bbr_rate_sample rs;
        uint32_t cwnd = 32000, pace = 4000000;
        low_rtt_cruise(&b, &rs, 2000, pace);
        b.udp.peak_data_to_ack_us = 8000; rs.rtt_jitter_us = 600;
        probe_recent_data(&b, 2100, 2100); rs.rtt_us = 6500;
        bbr_main(&b, &rs, &cwnd, &pace, 1000, 0, 0);
        probe_step_data(&b, 6500, 0, mode == REL_TT_SHIFT ? 4000 : 0);
        rs.prior_delivered = b.delivered;
        bbr_main(&b, &rs, &cwnd, &pace, 1000, 0, 0);
        if (!b.probe_rtt_hold_deadline_tb || b.min_rtt_us != 2000 || b.passive.hold.count) FAIL("step bypassed full verification");
        uint64_t tx = b.now_tb*100 + 100;
        rs.rtt_us = mode == DIFFERENT ? 5300 : 6300;
        for (unsigned i = 0; i < 3; i++)
            bbr_passive_ack(&b, 5+i, tx+i*(mode == TOO_EARLY ? 39000 : 40000), rs.rtt_us+i*10, 0, mode == LOSS && i == 1 ? BBR_FWD_LOSS : 0);
        b.now_tb += 900; rs.prior_delivered = b.delivered;
        bbr_main(&b, &rs, &cwnd, &pace, 1000, 0, 0);
        if (mode == MATCH) {
            if (b.mode != BBR_PROBE_BW || b.min_rtt_us != 6300 || b.min_rtt_stamp_tb != tx/100)
                FAIL("full hold did not confirm the raised RTT from its own TX");
        } else if (b.mode != BBR_PROBE_RTT || b.min_rtt_us != 2000) FAIL("unsafe early promotion");
        if (mode == LOSS) {
            b.now_tb = b.probe_rtt_hold_deadline_tb; rs.prior_delivered = b.delivered;
            bbr_main(&b, &rs, &cwnd, &pace, 1000, 0, 0);
            if (b.probe_rtt_min_us != 2000 || b.probe_rtt_min_stamp_tb != b.min_rtt_stamp_tb)
                FAIL("unconfirmed growth restarted the short filter");
            b.now_tb += 45000; rs.rtt_us = 5500; rs.prior_delivered = b.delivered;
            bbr_main(&b, &rs, &cwnd, &pace, 1000, 0, 0);
            if (b.mode == BBR_PROBE_RTT || b.probe_rtt_min_us != 2000) FAIL("cooldown lost after failed hold");
            b.now_tb += 5001; rs.prior_delivered = b.delivered;
            bbr_main(&b, &rs, &cwnd, &pace, 1000, 0, 0);
            if (b.mode != BBR_PROBE_RTT) FAIL("high ACK postponed the next required check");
        }
    }
    PASS(); return 0;
}

static int test_probe_clean_interval(void) {
    MSEG("UDP expired minRTT increases only from clean DATA sent during the active hold");
    enum { CLEAN, LATE_LOSS, QUEUED, NOISY, LOWER_ON_LOSS, TOO_SHORT, WIDE_SPREAD, WITHIN_JITTER, SLOW_ONLY, REAL_SWITCH };
    for (unsigned mode = CLEAN; mode <= REAL_SWITCH; mode++) {
        struct bbr b = {0}; struct bbr_rate_sample rs;
        uint32_t base = mode >= SLOW_ONLY ? 40000 : 1400;
        low_rtt_cruise(&b, &rs, base, 2000000);
        uint32_t cwnd = 4000, pace = 2000000;
        b.now_tb += 100001;
        if (mode == WIDE_SPREAD) {
            // Повторная проверка из DOWN раньше истечения короткого минимума.
            b.probe_rtt_min_stamp_tb = b.now_tb;
            b.udp.draining = 1; b.udp.drain_tb = b.now_tb - 20000;
            b.udp.drain_rate = pace; b.udp.drain_cwnd = cwnd;
        }
        // Одни и те же три медленных DATA при наличии и отсутствии быстрого ACK на входе в пробу.
        rs.rtt_us = mode == SLOW_ONLY ? 42000 : mode == REAL_SWITCH ? 72000 : 6000;
        rs.forward.marks = 0;
        bbr_main(&b, &rs, &cwnd, &pace, 1000, 0, 0);
        if (mode == WIDE_SPREAD) {
            b.now_tb++; rs.prior_delivered = b.delivered;
            bbr_main(&b, &rs, &cwnd, &pace, 1000, 0, 0);
        }
        if (!b.probe_rtt_hold_deadline_tb || b.min_rtt_us != base) FAIL("old minimum replaced before drain");
        uint64_t start = b.now_tb * 100 + 100;
        unsigned samples = mode >= SLOW_ONLY ? 3 : 19;
        for (unsigned i = 0; i < samples; i++) {
            unsigned marks = 0;
            if (mode == QUEUED) marks = BBR_FWD_QUEUE;
            if (mode == NOISY) marks = BBR_FWD_NOISY;
            if ((mode == LATE_LOSS || mode == LOWER_ON_LOSS) && i == 12) marks = BBR_FWD_LOSS;
            if (mode == TOO_SHORT && i % 5 == 4) marks = BBR_FWD_LOSS;
            uint32_t rtt = mode == LOWER_ON_LOSS && i == 12 ? 1500 : 5500+i*10;
            if (mode == WIDE_SPREAD) rtt += i*3000;
            if (mode == WITHIN_JITTER) rtt = 2500 + i*260;
            if (mode >= SLOW_ONLY) rtt = 72000 + i*100;
            bbr_passive_ack(&b, i+1, start+i*(mode >= SLOW_ONLY ? 40000 : 10000), rtt, 0, marks);
        }
        b.now_tb = b.probe_rtt_hold_deadline_tb; rs.prior_delivered = b.delivered;
        bbr_main(&b, &rs, &cwnd, &pace, 1000, 0, 0);
        uint32_t expected = mode <= LATE_LOSS ? 5500 : mode == REAL_SWITCH ? 72000 : base;
        if (b.mode == BBR_PROBE_RTT || b.min_rtt_us != expected) FAIL("invalid hold decision");
        if (expected != base && b.min_rtt_stamp_tb != start/100) FAIL("active minimum lost its original TX");
    }
    PASS(); return 0;
}

static int test_udp_probe_pending(void) {
    MSEG("UDP slower ACK between short expiry and probe eligibility cannot postpone the next check");
    struct bbr b = {0}; struct bbr_rate_sample rs;
    uint32_t cwnd = 4000, pace = 2000000;
    low_rtt_cruise(&b, &rs, 1500, pace);
    uint64_t stamp = b.now_tb;
    b.probe_rtt_last_done_tb = stamp + 1000;
    b.now_tb = stamp + BBR_PROBE_RTT_WIN_MS * 10ULL + 1;
    rs.rtt_us = 5500; rs.forward.marks = 0;
    bbr_main(&b, &rs, &cwnd, &pace, 1000, 0, 0);
    if (b.mode == BBR_PROBE_RTT || b.probe_rtt_min_stamp_tb != stamp) FAIL("expired minimum overwritten during cooldown");
    b.now_tb += 1000; rs.prior_delivered = b.delivered;
    bbr_main(&b, &rs, &cwnd, &pace, 1000, 0, 0);
    if (b.mode != BBR_PROBE_RTT || b.min_rtt_us != 1500) FAIL("due check postponed or unverified ACK promoted");
    PASS(); return 0;
}

static int test_passive_renewal(void) {
    MSEG("UDP passive confirmations across 40 seconds cannot ratchet the baseline");
    struct bbr b = {0}; struct bbr_rate_sample rs;
    low_rtt_cruise(&b, &rs, 1400, 2000000);
    uint32_t cwnd = 4000, pace = 2000000;
    rs.rtt_us = 1900; rs.forward.marks = 0;
    for (unsigned round = 1; round <= 9; round++) {
        b.now_tb = b.probe_rtt_min_stamp_tb + BBR_PROBE_RTT_WIN_MS * 10ULL + 1;
        passive_series(&b, b.now_tb*100 - 170000, FREE_PATH);
        rs.forward_sent_tb = b.now_tb - 30; rs.prior_delivered = b.delivered;
        bbr_main(&b, &rs, &cwnd, &pace, 1000, 0, 0);
        if (b.passive.skipped != round || b.mode != BBR_PROBE_BW || b.passive.anchor_us != 1400)
            FAIL("unnecessary active probe or unverified anchor increase");
    }
    if (b.min_rtt_us != 1500 || b.min_rtt_stamp_tb != b.probe_rtt_min_stamp_tb) FAIL("long filter age");
    b.now_tb += BBR_PROBE_RTT_WIN_MS * 10ULL + 1;
    passive_series(&b, b.now_tb*100 - 170000, STANDING_QUEUE);
    bbr_main(&b, &rs, &cwnd, &pace, 1000, 0, 0);
    if (b.mode != BBR_PROBE_RTT || b.passive.skipped != 9) FAIL("standing queue suppressed active recheck");
    PASS(); return 0;
}

static int test_udp_short_drain(void) {
    MSEG("UDP persistent queue on short path requires fresh feedback and limited flight before early PROBE_RTT");
    enum { SHORT, STALE, NOISY, FULL, LONG };
    for (unsigned mode = SHORT; mode <= LONG; mode++) {
        struct bbr b = {0}; struct bbr_rate_sample rs;
        uint32_t cwnd = 4000, pace = 1000000;
        low_rtt_cruise(&b, &rs, mode == LONG ? 20000 : 1500, pace);
        rs.forward.marks = BBR_FWD_VALID | BBR_FWD_QUEUE; rs.forward.delay_us = 5000;
        bbr_main(&b, &rs, &cwnd, &pace, 1000, 1000, 0);
        if (!b.udp.draining) FAIL("missing DOWN");
        b.now_tb += 1999; rs.prior_delivered = b.delivered;
        if (mode != STALE) rs.forward_sent_tb = b.now_tb - 30;
        if (mode == NOISY) rs.forward.marks |= BBR_FWD_NOISY;
        uint32_t flight = mode == FULL ? 8000 : 1000;
        bbr_main(&b, &rs, &cwnd, &pace, 1000, flight, 0);
        if (b.mode == BBR_PROBE_RTT) FAIL("queue rechecked too soon");
        b.now_tb++; rs.prior_delivered = b.delivered;
        bbr_main(&b, &rs, &cwnd, &pace, 1000, flight, 0);
        if ((b.mode == BBR_PROBE_RTT) != (mode == SHORT) || b.udp.rebase != (mode == SHORT)) FAIL("wrong early queue recheck");
    }
    PASS(); return 0;
}

static int test_udp_drain_rtt_change(void) {
    MSEG("DOWN keeps drain limits when minimum RTT crosses one millisecond");
    struct bbr b = {0}; struct bbr_rate_sample rs;
    uint32_t cwnd = 4000, pace = 1000000;
    low_rtt_cruise(&b, &rs, 1100, pace);
    rs.forward.marks = BBR_FWD_VALID | BBR_FWD_QUEUE; rs.forward.delay_us = 3000;
    bbr_main(&b, &rs, &cwnd, &pace, 1000, 3000, 0);
    if (!b.udp.draining || pace >= b.udp.safe_rate) FAIL("queue did not start drain");
    rs.rtt_us = 900; b.now_tb++;
    rs.forward.marks = BBR_FWD_VALID | BBR_FWD_DRAINED; rs.forward.delay_us = 0;
    bbr_main(&b, &rs, &cwnd, &pace, 1000, 3000, 0);
    if (b.min_rtt_us != 900 || !b.udp.draining || pace != b.udp.drain_rate || cwnd != b.udp.drain_cwnd)
        FAIL("stale feedback or shorter RTT released drain limits");
    b.now_tb += 40; rs.forward_sent_tb = b.now_tb - 30;
    bbr_main(&b, &rs, &cwnd, &pace, 1000, 0, 0);
    if (b.udp.draining || pace != b.udp.safe_rate) FAIL("fresh drained report did not release DOWN");
    // На высокой полосе BDP больше четырёх MSS: подмена настоящих 100 мкс опорой 1 мс была бы видна в окне.
    b = (struct bbr){0}; pace = 100000000; cwnd = 200000;
    low_rtt_cruise(&b, &rs, 100, pace);
    b.udp.safe_cwnd = b.inflight_hi = cwnd;
    rs.forward.marks = BBR_FWD_VALID | BBR_FWD_QUEUE; rs.forward.delay_us = 3000;
    bbr_main(&b, &rs, &cwnd, &pace, 1000, 10000, 0);
    if (!b.udp.draining || cwnd != 17000 || b.min_rtt_us != 100) FAIL("drain BDP used the rounded reference");
    PASS(); return 0;
}

/* Между вызовами идут обычные ACK со свежим минимумом. Проверяем расписание CRUISE отдельно от PROBE_RTT. */
static void repeat_probe_ack(struct bbr* b, struct bbr_rate_sample* rs, uint32_t* cwnd, uint32_t* pace) {
    b->probe_rtt_min_stamp_tb = b->now_tb;
    rs->forward_sent_tb = b->now_tb - 1000;
    bbr_main(b, rs, cwnd, pace, 1000, rs->data_pending ? 32000 : 0, 0);
}

static int test_udp_repeated_queue(void) {
    MSEG("Repeated probe congestion delays only growth, up to 15 seconds");
    struct bbr b = {0}; struct bbr_rate_sample rs;
    uint32_t cwnd = 150000, pace = 1000000;
    low_rtt_cruise(&b, &rs, 100000, pace);
    b.udp.safe_cwnd = b.inflight_hi = cwnd;
    rs.data_to_ack_us = 100000; rs.forward.multiple_data = 1; rs.rx_source = BBR_RX_FLIGHT;
    const uint32_t intervals[] = {0, 4000, 8000, 16000, 32000, 64000, 128000, 150000, 150000};
    for (unsigned i = 0; i < sizeof(intervals) / sizeof(*intervals); i++) {
        rs.forward.marks = BBR_FWD_VALID | BBR_FWD_DRAINED; rs.forward.delay_us = 0;
        if (i >= 2) {
            b.now_tb--; repeat_probe_ack(&b, &rs, &cwnd, &pace);
            if (b.udp.deadline_tb || !b.diag_wait || strcmp(b.diag_wait, "repeat-probe-in-us"))
                FAIL("probe opened before the end of the repeated queue interval");
            b.now_tb++;
        }
        repeat_probe_ack(&b, &rs, &cwnd, &pace);
        if (!b.udp.deadline_tb) FAIL("eligible probe did not open on its deadline");
        b.now_tb = b.udp.ramp_end_tb;
        repeat_probe_ack(&b, &rs, &cwnd, &pace);
        b.now_tb = b.udp.started_tb + 1300;
        rs.forward.marks = BBR_FWD_VALID; rs.forward.delay_us = 12000;
        if (i == 2) {
            struct bbr changed = b;
            rs.forward_rate = 940000; repeat_probe_ack(&changed, &rs, &cwnd, &pace); rs.forward_rate = 1000000;
            if (changed.udp.repeat_rx_Bps != 940000 || changed.udp.repeat_interval_tb) FAIL("different delivery prolonged the same series");
            struct bbr direct = b;
            rs.forward.marks |= BBR_FWD_QUEUE;
            repeat_probe_ack(&direct, &rs, &cwnd, &pace);
            if (!direct.udp.draining || direct.udp.repeat_interval_tb != intervals[i]) FAIL("direct queue did not count the active probe");
            struct bbr stale = b;
            stale.now_tb = stale.udp.started_tb + 900;
            repeat_probe_ack(&stale, &rs, &cwnd, &pace);
            if (!stale.udp.draining || stale.udp.repeat_rx_Bps) FAIL("report from before the probe delayed the next attempt");
            rs.forward.marks = BBR_FWD_VALID;
        }
        repeat_probe_ack(&b, &rs, &cwnd, &pace);
        if (b.udp.deadline_tb || b.udp.repeat_rx_Bps != 1000000 || b.udp.repeat_interval_tb != intervals[i])
            FAIL("guard must count each matching result once and cap the interval");
        struct bbr queued = b;
        rs.forward.marks = BBR_FWD_VALID | BBR_FWD_QUEUE;
        repeat_probe_ack(&queued, &rs, &cwnd, &pace);
        if (!queued.udp.draining || pace >= queued.udp.safe_rate || queued.udp.repeat_interval_tb != intervals[i])
            FAIL("queue after guard must drain immediately without doubling the interval");
        if (i == 6) {
            queued.now_tb += 1100; rs.forward.marks = BBR_FWD_VALID | BBR_FWD_DRAINED; rs.forward.delay_us = 0;
            repeat_probe_ack(&queued, &rs, &cwnd, &pace);
            if (queued.udp.draining || !queued.udp.repeat_rx_Bps) FAIL("fresh drained report erased the series");
            queued.now_tb += 1300; rs.forward.marks = BBR_FWD_VALID | BBR_FWD_QUEUE; rs.forward.delay_us = 12000;
            repeat_probe_ack(&queued, &rs, &cwnd, &pace);
            if (!queued.udp.draining || queued.udp.repeat_rx_Bps) FAIL("a queue at steady pacing kept the old backoff");
        }
        b.now_tb = intervals[i] ? b.udp.started_tb + intervals[i] : b.udp.next_tb;
    }
    struct bbr idle = b;
    rs.data_pending = 0; rs.forward.marks = 0;
    repeat_probe_ack(&idle, &rs, &cwnd, &pace);
    if (idle.udp.repeat_rx_Bps) FAIL("idle connection kept the previous backoff");
    struct bbr loss = b;
    rs.data_pending = 1; rs.forward.marks = BBR_FWD_VALID | BBR_FWD_LOSS;
    loss.now_tb -= 5000; repeat_probe_ack(&loss, &rs, &cwnd, &pace);
    if (!loss.udp.draining || loss.udp.repeat_rx_Bps || pace >= loss.udp.safe_rate) FAIL("LOSS during the pause did not drain immediately");
    rs.data_pending = 1; rs.forward.marks = BBR_FWD_VALID | BBR_FWD_DRAINED; rs.forward.delay_us = 0;
    repeat_probe_ack(&b, &rs, &cwnd, &pace);
    b.now_tb = b.udp.ramp_end_tb; repeat_probe_ack(&b, &rs, &cwnd, &pace);
    b.now_tb = b.udp.confirm_tb + 1; rs.forward_rate = b.udp.step_rate;
    repeat_probe_ack(&b, &rs, &cwnd, &pace);
    if (b.udp.repeat_rx_Bps || b.udp.deadline_tb || b.udp.safe_rate <= 1000000) FAIL("accepted step kept the previous backoff");
    PASS(); return 0;
}

static int test_udp_drain_delivery(void) {
    MSEG("DOWN measures queued DATA before sending at the drain rate");
    enum { SLOW, FLIGHT_HIGHER, DRAIN_HIGHER, FIRST_QUEUE, FAST, NEW_TX, SHORT, DUPLICATE, NOISY, LOSS, APP_LIMITED, NO_BACKLOG, HUGE };
    for (unsigned scenario = SLOW; scenario <= HUGE; scenario++) {
        struct bbr b = {0}; struct bbr_rate_sample rs;
        uint32_t pace = 4000000, cwnd = 64000;
        low_rtt_cruise(&b, &rs, 1000, pace);
        b.udp.safe_cwnd = b.inflight_hi = cwnd;
        rs.forward = (struct bbr_forward_sample){.marks=BBR_FWD_VALID | BBR_FWD_QUEUE, .multiple_data=1, .delay_us=10000};
        rs.forward_rate = scenario == DRAIN_HIGHER ? 2000000 : 1000000;
        rs.data_to_ack_us = 19000;
        rs.rx_point = (struct bbr_rx_point){.bytes=UINT64_C(6000000000), .time_us=UINT64_C(5000000000), .tx_serial=90};
        if (scenario != FIRST_QUEUE) {
            b.udp.last_down_reason = BBR_DIAG_FORWARD_QUEUE;
            b.udp.drain_tb = rs.forward_sent_tb - 1;
        }
        bbr_main(&b, &rs, &cwnd, &pace, 1000, 48000, 0);
        uint32_t entry_rate = scenario == FIRST_QUEUE ? 4000000u : 3800000u;
        if (!b.udp.draining || b.udp.safe_rate != entry_rate) FAIL("queue entry exceeded the existing retreat");
        uint32_t expected = entry_rate;
        if (scenario == SLOW) expected = 1000000;
        if (scenario == FLIGHT_HIGHER) expected = 1200000;
        if (scenario == DRAIN_HIGHER) expected = b.udp.drain_rate;
        b.now_tb += 110; rs.forward_sent_tb++;
        rs.forward_rate = scenario == FLIGHT_HIGHER ? 1200000 : 1000000;
        rs.rx_point.bytes += scenario == FAST ? 40000 : 10000;
        rs.rx_point.time_us += scenario == SHORT ? 9999 : 10000;
        if (scenario == NEW_TX) rs.rx_point.tx_serial++;
        if (scenario == DUPLICATE) { rs.rx_point.time_us -= 10000; rs.rx_point.bytes -= 10000; }
        if (scenario == NOISY) rs.forward.marks |= BBR_FWD_NOISY;
        if (scenario == LOSS) rs.lost = 1000;
        if (scenario == APP_LIMITED) rs.is_app_limited = 1;
        if (scenario == NO_BACKLOG) rs.data_pending = 0;
        if (scenario == HUGE) rs.rx_point.bytes = UINT64_MAX;
        bbr_main(&b, &rs, &cwnd, &pace, 1000, 34000, 0);
        if (!b.udp.draining || pace != b.udp.drain_rate) FAIL("RX sample released the drain");
        // Ещё один ACK в том же эпизоде. Завершённый или отменённый замер не должен начинаться снова.
        if (scenario != SHORT && scenario != DUPLICATE && scenario != HUGE) {
            b.now_tb += 100; rs.forward_sent_tb++;
            rs.forward.marks = BBR_FWD_VALID | BBR_FWD_QUEUE;
            rs.lost = 0; rs.is_app_limited = 0; rs.data_pending = 1; rs.forward_rate = 500000;
            rs.rx_point.bytes += 5000; rs.rx_point.time_us += 10000;
            bbr_main(&b, &rs, &cwnd, &pace, 1000, 25000, 0);
        }
        b.now_tb += 100; rs.forward_sent_tb = b.now_tb - 20;
        rs.forward.marks = BBR_FWD_VALID | BBR_FWD_DRAINED;
        rs.lost = 0; rs.is_app_limited = 0; rs.data_pending = 1;
        bbr_main(&b, &rs, &cwnd, &pace, 1000, 0, 0);
        if (b.udp.draining || pace != expected ||
            cwnd != (uint64_t)64000 * pace / 4000000) FAIL("incorrect confirmed limits after drain");
    }
    PASS(); return 0;
}

static int test_udp_reference_boundary(void) {
    MSEG("positive sub-millisecond RTT uses the same forward reference as 1ms");
    const uint32_t values[] = {1, 999, 1000, 1001, 0, 2000001, UINT32_MAX};
    for (unsigned i = 0; i < sizeof(values)/sizeof(*values); i++) {
        struct bbr b = {0}; struct bbr_rate_sample rs;
        uint32_t cwnd = 4000, pace = 1000000;
        low_rtt_cruise(&b, &rs, values[i], pace);
        if (values[i] && values[i] <= 1001) rs.rtt_us = 6000;
        bbr_main(&b, &rs, &cwnd, &pace, 1000, 3000, 0);
        if (!values[i] || values[i] > 2000000) {
            if (b.udp.deadline_tb || pace != 1000000 || cwnd != 4000 ||
                !b.diag_wait || strcmp(b.diag_wait, "forward-reference-rtt-us")) FAIL("invalid reference not diagnosed");
            continue;
        }
        if (!b.udp.deadline_tb || b.udp.step_rate != 1010000 || b.min_rtt_us != values[i])
            FAIL("clean ACK did not open the first 1% step or changed measured RTT");
    }
    PASS(); return 0;
}

static int test_udp_reported_density(void) {
    MSEG("one short-path delay sample uses the density reported by the receiver");
    const uint32_t rates[] = {150000, 1000000};
    for (unsigned i = 0; i < sizeof(rates)/sizeof(*rates); i++) {
        for (unsigned multiple = 0; multiple <= 1; multiple++) {
            struct bbr b = {0}; struct bbr_rate_sample rs;
            uint32_t cwnd = 4000, pace = rates[i];
            low_rtt_cruise(&b, &rs, 1100, pace);
            rs.forward.delay_us = 500; rs.forward.multiple_data = multiple;
            bbr_main(&b, &rs, &cwnd, &pace, 1000, 3000, 0);
            if (multiple && !b.udp.deadline_tb) FAIL("dense report used the full-MSS estimate");
            if (!multiple && (b.udp.deadline_tb || !b.diag_wait || strcmp(b.diag_wait, "forward-delay-us")))
                FAIL("sparse report used the wide dense-window threshold");
        }
    }
    PASS(); return 0;
}

static int test_udp_low_rate_probe(void) {
    MSEG("low-rate CRUISE confirms repeated pacing steps across packet-budget boundary");
    const uint32_t rates[] = {150000, 199999, 200000};
    for (unsigned i = 0; i < sizeof(rates)/sizeof(*rates); i++) {
        struct bbr b = {0}; struct bbr_rate_sample rs;
        uint32_t cwnd = 4000, pace = rates[i];
        low_rtt_cruise(&b, &rs, 1100, pace);
        for (unsigned n = 0; n < 3; n++) {
            uint32_t before = b.udp.safe_rate;
            rs.forward_rate = before; rs.forward_sent_tb = b.now_tb - 30;
            bbr_main(&b, &rs, &cwnd, &pace, 1000, 3000, 0);
            if (!b.udp.deadline_tb || b.udp.step_rate <= before) FAIL("missing rate increase on clean path");
            if (before < 200000 && (b.udp.step_rate - before > before/100 || b.udp.step_cwnd != 4000))
                FAIL("small probe must keep window and limit rate increase to 1%");
            if (b.udp.ramp_end_tb) {
                b.now_tb = b.udp.ramp_end_tb;
                bbr_main(&b, &rs, &cwnd, &pace, 1000, 3000, 0);
            }
            b.now_tb = b.udp.confirm_tb + 1;
            rs.forward_sent_tb = b.udp.feedback_after_tb; rs.forward_rate = b.udp.step_rate;
            bbr_main(&b, &rs, &cwnd, &pace, 1000, 3000, 0);
            if (b.udp.deadline_tb || b.udp.safe_rate <= before) FAIL("fresh delivery did not confirm probe");
            if (bbr_udp_tx_limits(&b, cwnd, pace, 1000, rs.window_limit).flight_limit_bytes != BBR_UDP_CWND_MIN_BYTES)
                FAIL("model window was mistaken for applied flight");
            if (bbr_udp_tx_limits(&b, cwnd, pace, 1000, 4096).flight_limit_bytes != 4096)
                FAIL("a real 4 KiB cap was replaced by the nominal minimum");
            b.now_tb += 31;
        }
    }
    PASS(); return 0;
}

static int test_udp_capped_probe(void) {
    MSEG("a capped window only probes pacing when a full DATA still fits");
    enum { NEAR_CAP, AT_CAP, ONE_SLOT, FLIGHT_FULL, SEND_FULL, BLOCKED, APP_LIMITED, LOSS, LATE_ACK, ABOVE_CAP, ROOM_TO_GROW };
    for (unsigned scenario = NEAR_CAP; scenario <= ROOM_TO_GROW; scenario++) {
        struct bbr b = {0}; struct bbr_rate_sample rs;
        uint32_t pace = 1900000, cwnd = scenario == AT_CAP ? 32768 : 31787;
        low_rtt_cruise(&b, &rs, 999, pace);
        b.inflight_hi = b.udp.safe_cwnd = cwnd; b.udp.step_rank = 3;
        rs.forward.multiple_data = 1; rs.window_limit = scenario == ROOM_TO_GROW ? 65536 : 32768;
        uint32_t flight = scenario == ROOM_TO_GROW ? BBR_UDP_CWND_MIN_BYTES : 6000;
        if (scenario == ONE_SLOT) rs.tx_in_flight = flight = rs.window_limit - 1000;
        if (scenario == FLIGHT_FULL) flight = rs.window_limit - 999;
        if (scenario == SEND_FULL) rs.tx_in_flight = rs.window_limit - 999;
        if (scenario == APP_LIMITED) rs.is_app_limited = 1;
        if (scenario == LOSS) rs.lost = 400;
        if (scenario == LATE_ACK) rs.data_to_ack_us = 100000;
        if (scenario == ABOVE_CAP) rs.window_limit = cwnd - 1;
        bbr_main(&b, &rs, &cwnd, &pace, 1000, flight, scenario == BLOCKED);
        if (scenario == ROOM_TO_GROW) {
            if (!b.udp.deadline_tb || b.udp.step_cwnd <= cwnd || b.udp.step_rate <= 1919000) FAIL("ordinary window probe lost its headroom");
        } else if (scenario <= ONE_SLOT) {
            if (!b.udp.deadline_tb || b.udp.step_rate != 1919000 || b.udp.step_cwnd != cwnd) FAIL("missing capped pacing step");
            b.now_tb = b.udp.ramp_end_tb;
            bbr_main(&b, &rs, &cwnd, &pace, 1000, flight, 0);
            b.now_tb = b.udp.confirm_tb + 1; rs.forward_sent_tb = b.udp.feedback_after_tb; rs.forward_rate = 1919000;
            bbr_main(&b, &rs, &cwnd, &pace, 1000, flight, 0);
            if (b.udp.deadline_tb || b.udp.safe_rate != 1919000 ||
                bbr_udp_tx_limits(&b, cwnd, pace, 1000, rs.window_limit).flight_limit_bytes != 32768) FAIL("capped probe changed DATA admission");
        } else {
            if (b.udp.deadline_tb || pace != 1900000) FAIL("unsafe capped probe");
            if ((scenario == SEND_FULL || scenario == FLIGHT_FULL) &&
                (!b.diag_wait || strcmp(b.diag_wait, "window-slot-bytes") || b.diag_value != 32769 || b.diag_limit != 32768))
                FAIL("missing slot accounting at the one-byte boundary");
            if (scenario == BLOCKED && (!b.diag_wait || strcmp(b.diag_wait, "window-limited") || b.diag_value != 1 || b.diag_limit))
                FAIL("the sender's window block was not diagnosed");
        }
    }
    PASS(); return 0;
}

static int test_udp_probe_window(void) {
    MSEG("short dense CRUISE covers DATA until ACK and keeps the ordinary pacing gain");
    const struct { uint32_t window, rate, ack_us, flight, at_send, limited, expected; } cases[] = {
        {4000,  2000000, 3000, 6000, 6000, 0, 8860},    // Ниже допуска CRUISE сохраняется обычный рост модели для DOWN.
        {32500, 2000000, 3000, 6000, 6000, 0, 32768},   // Дойти до действующего допуска и остановиться.
        {32768, 2000000, 3000, 6000, 31348, 0, 32768},  // Оборот 3500 мкс, прибавка 420 Б и запас MSS помещаются ровно.
        {32768, 2000000, 3000, 6000, 31349, 0, 32769},  // При отправке DATA не хватает одного байта.
        {32768, 2000000, 3000, 31349, 6000, 0, 32769},  // Та же граница перед обработкой ACK.
        {32768, 2000000, 3000, 6000, 6000, 1, 34188},   // Между ACK отправитель исчерпал фактическое окно.
        {32768, 4000000, 9000, 6000, 6000, 0, 39160},   // Удержание ACK само требует большего окна.
    };
    for (unsigned i = 0; i < sizeof(cases) / sizeof(*cases); i++) {
        struct bbr b = {0}; struct bbr_rate_sample rs;
        uint32_t cwnd = cases[i].window, pace = cases[i].rate;
        low_rtt_cruise(&b, &rs, 999, pace);
        b.inflight_hi = b.udp.safe_cwnd = cwnd;
        b.udp.step_rank = 3; rs.forward.multiple_data = 1;
        rs.data_to_ack_us = cases[i].ack_us; rs.forward_sent_tb = b.now_tb - rs.data_to_ack_us / 100;
        rs.tx_in_flight = cases[i].at_send;
        bbr_main(&b, &rs, &cwnd, &pace, 1000, cases[i].flight, cases[i].limited);
        if (!b.udp.deadline_tb || b.udp.step_cwnd != cases[i].expected || b.udp.small_pacing_step ||
            b.udp.step_rate != cases[i].rate + cases[i].rate * 6 / 100) FAIL("wrong window or pacing for the measured ACK round");
        b.now_tb = b.udp.ramp_end_tb;
        bbr_main(&b, &rs, &cwnd, &pace, 1000, cases[i].flight, 0);
        b.now_tb = b.udp.confirm_tb + 1; rs.forward_sent_tb = b.udp.feedback_after_tb; rs.forward_rate = b.udp.step_rate;
        bbr_main(&b, &rs, &cwnd, &pace, 1000, cases[i].flight, 0);
        if (b.udp.deadline_tb || b.udp.safe_cwnd != cases[i].expected || b.udp.step_rank != 4)
            FAIL("an ordinary confirmed pacing gain did not advance to the next step");
    }
    const struct { uint32_t rtt; int dense, app_limited, same_window; } scope[] = {
        {2500, 1, 0, 1}, {2501, 1, 0, 0}, {2500, 0, 0, 0}, {2500, 1, 1, 0},
    };
    for (unsigned i = 0; i < sizeof(scope) / sizeof(*scope); i++) {
        struct bbr b = {0}; struct bbr_rate_sample rs;
        uint32_t cwnd = 32768, pace = 2000000;
        low_rtt_cruise(&b, &rs, scope[i].rtt, pace);
        b.inflight_hi = b.udp.safe_cwnd = cwnd;
        rs.forward.multiple_data = scope[i].dense; rs.is_app_limited = scope[i].app_limited;
        bbr_main(&b, &rs, &cwnd, &pace, 1000, 6000, 0);
        if (!b.udp.deadline_tb || (b.udp.step_cwnd == cwnd) != scope[i].same_window)
            FAIL("incorrect scope for an ACK-dominated flight window");
    }
    PASS(); return 0;
}

static int test_udp_small_probe_feedback(void) {
    MSEG("pacing-only step requires fresh drained delivery, rolls back once on loss or timeout");
    enum { STALE, MIDPOINT, NOISY, QUEUE, LOSS, TIMEOUT, IDLE, MISSING_DRAIN };
    for (unsigned scenario = STALE; scenario <= MISSING_DRAIN; scenario++) {
        struct bbr b = {0}; struct bbr_rate_sample rs;
        uint32_t cwnd = 4000, pace = 150000;
        low_rtt_cruise(&b, &rs, 1100, pace);
        bbr_main(&b, &rs, &cwnd, &pace, 1000, 3000, 0);
        if (!b.udp.deadline_tb || b.udp.step_cwnd != cwnd) FAIL("missing pacing-only probe");
        if (b.udp.ramp_end_tb) {
            b.now_tb = b.udp.ramp_end_tb;
            bbr_main(&b, &rs, &cwnd, &pace, 1000, 3000, 0);
        }
        b.now_tb = b.udp.confirm_tb + 1; rs.forward_rate = b.udp.step_rate;
        rs.forward_sent_tb = b.udp.feedback_after_tb;
        if (scenario == STALE) rs.forward_sent_tb--;
        if (scenario == MIDPOINT) rs.forward_rate = (b.udp.safe_rate + b.udp.step_rate) / 2;
        if (scenario == NOISY) rs.forward.marks |= BBR_FWD_NOISY;
        if (scenario == QUEUE) rs.forward.marks |= BBR_FWD_QUEUE;
        if (scenario == LOSS) rs.lost = 1;
        if (scenario == TIMEOUT) b.now_tb = b.udp.deadline_tb;
        if (scenario == IDLE) rs.data_pending = 0;
        if (scenario == MISSING_DRAIN) rs.forward.marks = BBR_FWD_VALID;
        bbr_main(&b, &rs, &cwnd, &pace, 1000, scenario == IDLE ? 0 : 3000, 0);
        if (b.udp.safe_rate != 150000 || b.udp.safe_cwnd != 4000) FAIL("unconfirmed step changed safe limits");
        if (scenario == STALE || scenario == MIDPOINT || scenario == NOISY || scenario == MISSING_DRAIN) {
            if (!b.udp.deadline_tb || !b.diag_wait) FAIL("unusable sample must wait for fresh feedback");
            b.now_tb = b.udp.deadline_tb;
            if (!bbr_udp_probe_expire(&b, &cwnd, &pace)) FAIL("timer did not roll back");
        }
        if (b.udp.deadline_tb || bbr_udp_probe_expire(&b, &cwnd, &pace)) FAIL("duplicate or missing rollback");
        if (pace != (scenario == QUEUE ? b.udp.drain_rate : b.udp.safe_rate)) FAIL("incorrect rollback pace");
    }
    PASS(); return 0;
}

static int test_udp_probe_short_rtt(void) {
    MSEG("Short RTT probe fits fixed timers and needs delivery gain");
    const struct { uint32_t rtt, feedback, horizon, jitter; } cases[] = {
        {1032, 4659, 42100, 0}, {1107, 8197, 45600, 0}, {13000, 17200, 54700, 0}, {1107, 12000, 0, 0},
        {1107, 12000, 59500, 500}, {1107, 24000, 0, 500},
    };
    const uint32_t mss = 1084;
    for (unsigned i = 0; i < sizeof(cases) / sizeof(*cases); i++) {
        struct bbr b = {.now_tb = 10000}; bbr_init(&b);
        b.mode = BBR_PROBE_BW; b.cycle_idx = BBR_BW_PROBE_CRUISE; b.full_bw_reached = 1;
        b.min_rtt_us = b.probe_rtt_min_us = cases[i].rtt;
        uint32_t cwnd = 4 * mss, pace = 1011994;
        b.bw_hi[0] = (uint32_t)((uint64_t)pace * BW_UNIT / 1000000);
        struct bbr_rate_sample rs = {.rtt_us = cases[i].rtt, .acked_bytes = mss, .is_native_udp = 1, .data_pending = 1,
            .window_limit = 8388608, .forward_rate = 1000000, .data_to_ack_us = cases[i].feedback,
            .forward = {.marks = BBR_FWD_VALID | BBR_FWD_DRAINED, .jitter_us = cases[i].jitter, .multiple_data = 1}};
        bbr_main(&b, &rs, &cwnd, &pace, mss, cwnd, 1);
        const uint32_t safe = b.udp.safe_rate, hi = b.inflight_hi;
        b.now_tb = b.udp.next_tb + 1; rs.forward_sent_tb = b.now_tb - (cases[i].feedback + 99) / 100;
        struct bbr unconfirmed = b;
        struct bbr_rate_sample one_window = rs;
        uint32_t limited_window = cwnd, limited_rate = pace;
        one_window.forward.marks = BBR_FWD_VALID;
        bbr_main(&unconfirmed, &one_window, &limited_window, &limited_rate, mss, cwnd, 1);
        if (unconfirmed.udp.deadline_tb || limited_rate != safe) FAIL("one clean window started a short RTT probe");
        bbr_main(&b, &rs, &cwnd, &pace, mss, cwnd, 1);
        if (!cases[i].horizon) {
            if (b.udp.deadline_tb || b.udp.extended_horizon || pace != safe) FAIL("late feedback opened a short RTT probe");
            continue;
        }
        if (!b.udp.extended_horizon || b.udp.step_rate <= safe || pace != safe ||
            b.udp.deadline_tb != b.udp.started_tb + cases[i].horizon / 100) FAIL("short RTT probe used the wrong budget or horizon");

        b.now_tb = b.udp.ramp_end_tb; rs.forward_sent_tb = b.now_tb - (cases[i].feedback + 99) / 100;
        bbr_main(&b, &rs, &cwnd, &pace, mss, cwnd, 1);
        const uint32_t target = b.udp.step_rate;
        const uint64_t expires = b.udp.deadline_tb, observed_from = b.udp.feedback_after_tb;
        b.now_tb = b.udp.confirm_tb + 1;
        rs.forward_sent_tb = observed_from - 1; rs.forward_rate = target;
        bbr_main(&b, &rs, &cwnd, &pace, mss, cwnd, 1);
        if (b.udp.safe_rate != safe || b.udp.deadline_tb != expires) FAIL("stale feedback confirmed a short RTT probe");
        rs.forward_sent_tb = observed_from; rs.forward_rate = safe + (target - safe) / 2;
        bbr_main(&b, &rs, &cwnd, &pace, mss, cwnd, 1);
        if (b.udp.safe_rate != safe || b.udp.deadline_tb != expires) FAIL("no sufficient delivery gain, but probe was accepted");

        struct bbr congested = b, expired = b;
        struct bbr_rate_sample queue = rs;
        queue.forward.marks |= BBR_FWD_QUEUE; queue.forward.delay_us = cases[i].rtt / 3;
        uint32_t window = cwnd, rate = pace;
        bbr_main(&congested, &queue, &window, &rate, mss, cwnd, 1);
        if (!congested.udp.draining || congested.inflight_hi != hi || congested.udp.safe_rate != safe)
            FAIL("short RTT queue did not roll back and drain");
        expired.now_tb = expires;
        if (!bbr_udp_probe_expire(&expired, &window, &rate) || rate != safe || expired.udp.extended_horizon)
            FAIL("short RTT timeout did not restore the confirmed rate");

        rs.forward_rate = target;
        bbr_main(&b, &rs, &cwnd, &pace, mss, cwnd, 1);
        if (b.udp.deadline_tb || b.udp.extended_horizon || b.udp.safe_rate != target) FAIL("fresh delivery gain did not confirm the step");
    }
    PASS(); return 0;
}

static int test_udp_single_window_recovery(void) {
    MSEG("single-window recovery needs a queued original and cannot widen the window to drain or measure RTT");
    const unsigned mss = 1084;
    for (unsigned i = 0; i < 6; i++) {
        struct bbr b = {.now_tb = 10000}; bbr_init(&b);
        b.mode = BBR_PROBE_BW; b.cycle_idx = BBR_BW_PROBE_CRUISE; b.full_bw_reached = 1;
        b.udp.baseline_us = b.min_rtt_us = b.probe_rtt_min_us = 32000;
        uint32_t cwnd = b.udp.safe_cwnd = 20000, pace = b.udp.safe_rate = 50000;
        struct bbr_rate_sample rs = {.rtt_us = 32000, .acked_bytes = mss, .is_native_udp = 1, .interval_us = 36000, .delivered = mss,
            .data_pending = 1, .window_limit = 512000, .forward_rate = 30111, .data_to_ack_us = 36000, .pacer_slack_us = 2000,
            .forward_sent_tb = 9640, .forward = {.marks = BBR_FWD_VALID | BBR_FWD_DRAINED}, .rx_source = BBR_RX_QUEUED_SINGLE};
        if (i == 1) rs.rx_source = BBR_RX_FLIGHT;
        if (i == 2) rs.data_pending = 0;
        if (i == 3) rs.forward_sent_tb = 0;
        if (i == 4) rs.acked_bytes = mss / 2;
        if (i == 5) rs.window_limit = 2 * mss - 1;
        bbr_main(&b, &rs, &cwnd, &pace, mss, 0, 1);
        if (b.udp.paced_recovery != !i) FAIL("unqualified measurement changed the pacing floor");
        if (i) continue;
        struct bbr_udp_tx_limits limit = bbr_udp_tx_limits(&b, cwnd, pace, mss, rs.window_limit);
        if (b.udp.safe_rate > rs.forward_rate || limit.pacing != pace || limit.flight_limit_bytes != 2 * mss)
            FAIL("the first paced step must start from measured delivery with room for one more original");
        b.mode = BBR_PROBE_RTT;
        limit = bbr_udp_tx_limits(&b, 4 * mss, 65000, mss, rs.window_limit);
        if (limit.flight_limit_bytes != mss) FAIL("RTT measurement reopened unconfirmed DATA slots");
        b.mode = BBR_PROBE_BW; b.cycle_idx = BBR_BW_PROBE_DOWN; b.udp.draining = 1;
        limit = bbr_udp_tx_limits(&b, 4 * mss, 30000, mss, rs.window_limit);
        if (limit.flight_limit_bytes != mss || limit.pacing != 30000) FAIL("drain accelerated the measured slow path");
    }
    PASS(); return 0;
}

static int test_udp_probe_ramp(void) {
    MSEG("UDP CRUISE raises pacing smoothly and times confirmation from the applied target");
    for (unsigned shape = BBR_UDP_PROBE_LINEAR_HALF; shape <= BBR_UDP_PROBE_TAPERED; shape++) {
        struct bbr b = {.now_tb = 10000}; bbr_init(&b);
        b.mode = BBR_PROBE_BW; b.cycle_idx = BBR_BW_PROBE_CRUISE; b.full_bw_reached = 1;
        b.min_rtt_us = b.probe_rtt_min_us = 200000; b.bw_hi[0] = 163840;
        struct bbr_rate_sample rs = {.rtt_us = 200000, .acked_bytes = 1000, .is_native_udp = 1,
            .data_pending = 1, .window_limit = 4000000, .forward_rate = 2500000, .data_to_ack_us = 200000,
            .udp_probe_shape = (uint8_t)shape, .forward = {.marks = BBR_FWD_VALID | BBR_FWD_DRAINED}};
        uint32_t cwnd = 500000, pace = 2500000;
        bbr_main(&b, &rs, &cwnd, &pace, 1000, 400000, 1);
        const uint32_t safe = pace, hi = cwnd;
        b.now_tb = b.udp.next_tb + 1; rs.forward_sent_tb = b.now_tb - 2000;
        bbr_main(&b, &rs, &cwnd, &pace, 1000, 400000, 1);
        uint32_t half = shape == BBR_UDP_PROBE_LINEAR || shape == BBR_UDP_PROBE_EASE_OUT ? 250 : 125;
        if (b.udp.ramp_end_tb != b.now_tb + 2 * half || pace != safe || cwnd != hi || !b.udp.deadline_tb)
            FAIL("ramp must start from the confirmed pacing and window");
        const uint32_t target = b.udp.step_rate, cap = b.udp.step_cwnd;
        b.now_tb += half; rs.forward_sent_tb = b.now_tb - 2000;
        bbr_main(&b, &rs, &cwnd, &pace, 1000, 400000, 1);
        uint32_t fraction = shape == BBR_UDP_PROBE_EASE_OUT ? 3 : 2;
        if (pace != safe + (target - safe) * fraction / 4 || cwnd != hi + (cap - hi) * fraction / 4 ||
            b.inflight_hi != hi || b.udp.safe_rate != safe) FAIL("wrong ramp shape or premature confirmation");

        const uint64_t deadline = b.udp.deadline_tb, confirm = b.udp.confirm_tb, fresh = b.udp.feedback_after_tb;
        struct bbr delayed = b;
        struct bbr_rate_sample late = rs;
        uint32_t late_rate = pace, late_cwnd = cwnd;
        delayed.now_tb = delayed.udp.ramp_end_tb + deadline - confirm;
        late.forward_sent_tb = delayed.now_tb - 2000;
        bbr_main(&delayed, &late, &late_cwnd, &late_rate, 1000, 400000, 1);
        if (delayed.udp.deadline_tb || late_rate != safe || late_cwnd != hi || delayed.diag_reason != BBR_DIAG_FEEDBACK_TIMEOUT)
            FAIL("cannot jump to the target after a long pause in ACKs");

        b.now_tb = b.udp.ramp_end_tb + 3; rs.forward_sent_tb = b.now_tb - 2000;
        bbr_main(&b, &rs, &cwnd, &pace, 1000, 400000, 1);
        if (pace != target || cwnd != cap || b.udp.ramp_end_tb || b.udp.confirm_tb != confirm + 3 ||
            b.udp.feedback_after_tb != fresh + 3 || b.udp.deadline_tb != deadline || b.inflight_hi != hi)
            FAIL("filter must start at the actual target without extending the rollback deadline");
        if (shape == BBR_UDP_PROBE_GUARDED || shape == BBR_UDP_PROBE_TAPERED) {
            struct bbr guarded = b;
            struct bbr_rate_sample early = rs;
            uint32_t guarded_rate = pace, guarded_window = cwnd;
            guarded.now_tb = guarded.udp.started_tb + 2500; early.forward_sent_tb = guarded.now_tb - 2000;
            early.forward.delay_us = shape == BBR_UDP_PROBE_TAPERED ? 12000 : 22000; early.forward.jitter_us = 1000;
            bbr_main(&guarded, &early, &guarded_window, &guarded_rate, 1000, 400000, 1);
            if (guarded.udp.deadline_tb || guarded.udp.draining || guarded.udp.step_rank || guarded_rate != safe ||
                guarded_window != hi || guarded.diag_reason != BBR_DIAG_PROBE_QUEUE_GUARD)
                FAIL("early queue must rollback the unconfirmed ramp without initiating DOWN");
        }

        b.now_tb = b.udp.confirm_tb; rs.forward_sent_tb = b.udp.feedback_after_tb; rs.forward_rate = target;
        bbr_main(&b, &rs, &cwnd, &pace, 1000, 400000, 1);
        if (b.udp.deadline_tb || b.inflight_hi != cap || b.udp.safe_rate != target) FAIL("target must be committed after its own filter windows");
        if (shape == BBR_UDP_PROBE_TAPERED) {
            b.now_tb++; rs.forward_sent_tb++; rs.forward.delay_us = 6000; rs.forward.jitter_us = 1000;
            rs.udp_probe_max_pct = 16; rs.udp_probe_budget_pct = 50; b.udp.step_rank = 5;
            bbr_main(&b, &rs, &cwnd, &pace, 1000, 400000, 1);
            uint32_t expected = target / 100 + (target * 16 / 100 - target / 100) / 2;
            if (b.udp.step_pct != 16 || b.udp.step_rate != target + expected || pace != target)
                FAIL("taper must halve the growth above 1% halfway through the pressure band");
        }
    }
    PASS(); return 0;
}

static int test_udp_tx_limits(void) {
    MSEG("UDP BBR keeps separate nominal and DATA flight limits");
    struct bbr b = {.now_tb = 10000}; bbr_init(&b);
    b.mode = BBR_PROBE_BW; b.cycle_idx = BBR_BW_PROBE_CRUISE;
    b.min_rtt_us = 200000;
    const uint32_t mss = 1200, cap = 65536;
    struct bbr_udp_tx_limits limits = bbr_udp_tx_limits(&b, 12000, 62500, mss, cap);
    if (limits.cwnd != 32768 || limits.pacing != 62500 || limits.flight_limit_bytes != 32768) FAIL("clean UDP window floor");
    limits = bbr_udp_tx_limits(&b, 12000, 37500, mss, cap);
    if (limits.cwnd != 32768 || limits.pacing != 62500 || limits.flight_limit_bytes != 7500) FAIL("slow UDP must be ACK limited");
    b.line_overhead = 150;
    limits = bbr_udp_tx_limits(&b, 12000, 40500, mss, cap);
    if (limits.flight_limit_bytes != 6*mss) FAIL("8100 line bytes must fit six 1200-byte DATA at 1350 bytes on the line");
    b.line_overhead = 0;
    limits = bbr_udp_tx_limits(&b, 70000, 65000, mss, cap);
    if (limits.cwnd != cap || limits.pacing != 65000 || limits.flight_limit_bytes != cap) FAIL("upper cwnd cap");
    b.min_rtt_us = 10000;
    limits = bbr_udp_tx_limits(&b, 4 * mss, 30000, mss, cap);
    if (limits.flight_limit_bytes != mss) FAIL("slow short link must allow a whole DATA fragment");
    b.mode = BBR_DRAIN;
    limits = bbr_udp_tx_limits(&b, 4 * mss, 75000, mss, cap);
    if (limits.flight_limit_bytes != 4 * mss || limits.cwnd != 32768) FAIL("DRAIN must be able to limit DATA below nominal CWND");
    b.mode = BBR_PROBE_RTT; b.min_rtt_us = 3000000;
    limits = bbr_udp_tx_limits(&b, 4 * mss, 30000, mss, cap);
    if (limits.flight_limit_bytes != mss) FAIL("a probe of an unusably high RTT must leave one full DATA fragment");
    PASS(); return 0;
}

static int test_udp_default_probe(void) {
    MSEG("UDP CRUISE defaults to tapered 16/50 with no overrides");
    const uint8_t steps[] = {1, 2, 4, 6, 8, 16, 16};
    struct bbr b = {.now_tb = 10000}; bbr_init(&b);
    b.mode = BBR_PROBE_BW; b.cycle_idx = BBR_BW_PROBE_CRUISE; b.full_bw_reached = 1;
    b.min_rtt_us = b.probe_rtt_min_us = 200000; b.bw_hi[0] = 163840;
    struct bbr_rate_sample rs = {.rtt_us = 200000, .acked_bytes = 1000, .is_native_udp = 1,
        .data_pending = 1, .window_limit = 4000000, .data_to_ack_us = 200000,
        .forward = {.marks = BBR_FWD_VALID | BBR_FWD_DRAINED}};
    uint32_t cwnd = 500000, pace = 2500000;
    bbr_main(&b, &rs, &cwnd, &pace, 1000, 400000, 1);
    for (unsigned i = 0; i < sizeof(steps); i++) {
        uint32_t safe = pace, target = safe + (uint32_t)((uint64_t)safe * steps[i] / 100);
        b.now_tb = b.udp.next_tb + 1; rs.forward_sent_tb = b.now_tb - 2000; rs.forward_rate = safe;
        bbr_main(&b, &rs, &cwnd, &pace, 1000, 400000, 1);
        if (!b.udp.deadline_tb || b.udp.shape != BBR_UDP_PROBE_TAPERED || b.udp.ramp_end_tb != b.now_tb + 250 ||
            b.udp.step_pct != steps[i] || b.udp.step_rate != target || pace != safe)
            FAIL("the default must ramp smoothly and allow the full step up to 16% on a clean path");
        b.now_tb = b.udp.ramp_end_tb; rs.forward_sent_tb = b.now_tb - 2000;
        bbr_main(&b, &rs, &cwnd, &pace, 1000, 400000, 1);
        b.now_tb = b.udp.confirm_tb; rs.forward_sent_tb = b.udp.feedback_after_tb; rs.forward_rate = pace;
        bbr_main(&b, &rs, &cwnd, &pace, 1000, 400000, 1);
        if (b.udp.deadline_tb || b.udp.safe_rate != target || pace != target) FAIL("the default probe did not accept clean feedback");
    }
    PASS(); return 0;
}

static int test_udp_ack_limited_cruise(void) {
    MSEG("UDP CRUISE probes below the pacing floor and retreats on confirmed queue");
    struct bbr b = {.now_tb = 10000}; bbr_init(&b);
    b.mode = BBR_PROBE_BW; b.cycle_idx = BBR_BW_PROBE_CRUISE; b.full_bw_reached = 1;
    b.min_rtt_us = b.probe_rtt_min_us = 200000;
    b.udp.safe_rate = 29000; b.udp.safe_cwnd = 10000; b.udp.baseline_us = 200000;
    struct bbr_rate_sample rs = {.rtt_us = 200000, .acked_bytes = 1200, .is_native_udp = 1,
        .data_pending = 1, .window_limit = 65536, .forward_rate = 22300, .data_to_ack_us = 210000,
        .udp_probe_shape = BBR_UDP_PROBE_STEP, .forward = {.marks = BBR_FWD_VALID | BBR_FWD_DRAINED}};
    uint32_t cwnd = b.udp.safe_cwnd, pace = b.udp.safe_rate;
    struct bbr_udp_tx_limits base = bbr_udp_tx_limits(&b, cwnd, pace, 1200, rs.window_limit);
    rs.forward_sent_tb = b.now_tb - 2100;
    bbr_main(&b, &rs, &cwnd, &pace, 1200, 3600, 1);
    struct bbr_udp_tx_limits step = bbr_udp_tx_limits(&b, cwnd, pace, 1200, rs.window_limit);
    if (!b.udp.deadline_tb || step.pacing != base.pacing || step.flight_limit_bytes <= base.flight_limit_bytes)
        FAIL("delivery matching the ACK limit must allow a probe which increases the DATA allowance");
    b.now_tb = b.udp.deadline_tb;
    if (!bbr_udp_probe_expire(&b, &cwnd, &pace) ||
        bbr_udp_tx_limits(&b, cwnd, pace, 1200, rs.window_limit).flight_limit_bytes != base.flight_limit_bytes)
        FAIL("timeout must restore the ACK limit");
    b.now_tb = b.udp.next_tb + 1; rs.forward_sent_tb = b.now_tb - 2100;
    rs.forward.marks = BBR_FWD_VALID | BBR_FWD_QUEUE; rs.forward.delay_us = 30000;
    rs.forward_rate = 15000;
    bbr_main(&b, &rs, &cwnd, &pace, 1200, 3600, 1);
    if (!b.udp.draining || b.udp.safe_rate != 29000) FAIL("an older queue mark alone must not lower the confirmed bound");
    b.now_tb++; rs.forward_sent_tb++; rs.data_to_ack_us = 230000;
    bbr_main(&b, &rs, &cwnd, &pace, 1200, 3600, 1);
    struct bbr_udp_tx_limits down = bbr_udp_tx_limits(&b, cwnd, pace, 1200, rs.window_limit);
    if (!b.udp.draining || b.udp.safe_rate != rs.forward_rate || down.pacing != base.pacing || down.flight_limit_bytes >= base.flight_limit_bytes)
        FAIL("confirmed low rate with a queue must reduce actual flight, not nominal pacing");
    rs.forward_rate = 5000; b.now_tb += 2101; rs.forward_sent_tb = b.now_tb - 2100;
    bbr_main(&b, &rs, &cwnd, &pace, 1200, 1800, 1);
    if (b.udp.safe_rate != 15000) FAIL("rate of DATA already throttled by DOWN must not lower the confirmed bound");
    PASS(); return 0;
}

static int test_udp_probe_without_effect(void) {
    MSEG("UDP CRUISE does not confirm growth without changing DATA admission or pacing");
    struct bbr b = {.now_tb = 10000}; bbr_init(&b);
    b.mode = BBR_PROBE_BW; b.cycle_idx = BBR_BW_PROBE_CRUISE; b.full_bw_reached = 1;
    b.min_rtt_us = b.probe_rtt_min_us = 60000;
    b.udp.safe_rate = 1000; b.udp.safe_cwnd = 200; b.udp.baseline_us = 60000;
    struct bbr_rate_sample rs = {.rtt_us = 60000, .acked_bytes = 1, .is_native_udp = 1,
        .data_pending = 1, .window_limit = 65536, .forward_rate = 1000, .data_to_ack_us = 60000,
        .forward_sent_tb = 9400, .udp_probe_shape = BBR_UDP_PROBE_STEP,
        .forward = {.marks = BBR_FWD_VALID | BBR_FWD_DRAINED}};
    uint32_t cwnd = b.udp.safe_cwnd, pace = b.udp.safe_rate;
    /* Обе расчётные ставки 1000 и 1010 B/s дают один допуск в 60 B. */
    bbr_main(&b, &rs, &cwnd, &pace, 1, 60, 1);
    if (b.udp.deadline_tb || pace != 1000) FAIL("rounding must not confirm an invisible step");
    b.udp.step_rank = 1; b.now_tb++; rs.forward_sent_tb++;
    bbr_main(&b, &rs, &cwnd, &pace, 1, 60, 1);
    if (!b.udp.deadline_tb || pace != 1020) FAIL("a nearby probe must run when it actually increases the allowance");
    PASS(); return 0;
}

static int test_udp_probe_rtt_before_full_bw(void) {
    MSEG("UDP PROBE_RTT applies the pacing used to compute its drain threshold before full BW");
    struct bbr b = {.now_tb = 10000}; bbr_init(&b);
    b.min_rtt_us = b.probe_rtt_min_us = 200000; b.bw_hi[0] = BW_UNIT / 32;
    b.now_tb += BBR_PROBE_RTT_WIN_MS * 10 + 1;
    struct bbr_rate_sample rs = {.rtt_us = 200000, .acked_bytes = 1000, .is_native_udp = 1, .window_limit = 65536};
    uint32_t cwnd = 32000, pace = 100000;
    bbr_main(&b, &rs, &cwnd, &pace, 1200, 7000, 1);
    struct bbr_udp_tx_limits limits = bbr_udp_tx_limits(&b, cwnd, pace, 1200, rs.window_limit);
    if (b.mode != BBR_PROBE_RTT || b.full_bw_reached || pace != 30937 || limits.flight_limit_bytes >= 7000 ||
        limits.pacing != 62500 || b.probe_rtt_hold_deadline_tb) FAIL("the old STARTUP pace must not keep PROBE_RTT above its target");
    PASS(); return 0;
}

static void observe_delivery(struct bbr* b, struct bbr_rate_sample* rs, uint64_t rx_us, uint64_t bytes, int startup) {
    b->mode = startup ? BBR_STARTUP : BBR_PROBE_BW;
    b->cycle_idx = BBR_BW_PROBE_CRUISE;
    b->now_tb++;
    rs->rx_point.bytes = bytes; rs->rx_point.time_us = rx_us;
    uint32_t cwnd = 32000, pacing = 100000;
    bbr_main(b, rs, &cwnd, &pacing, 1000, 1000, 0);
}

static int test_udp_delivery_filter(void) {
    MSEG("UDP receiver-time filter: bytes, window handoff, reorder and idle");
    struct bbr b = {.now_tb = 10000}; bbr_init(&b);
    struct bbr_rate_sample rs = {.is_native_udp = 1, .data_pending = 1, .acked_bytes = 1000};
    uint64_t at = 100000, bytes = 100000;
    for (unsigned i = 0; i < 300; i++) {
        at += 10000; bytes += 1000;
        rs.rel_tt_us = -7000000000000LL + ((i / 2) % 2) * 40000;
        observe_delivery(&b, &rs, at, bytes, 1);
    }
    const struct bbr_delivery_filter* f = &b.delivery_filter;
    if (f->rate != 100000 || f->spread_us != 40000 || f->window_us != 160000 || f->count != BBR_RX_FILTER_POINTS)
        FAIL("steady byte slope, clock offset, STARTUP window or ring wrap");
    uint64_t old_left = f->left_us, seen = f->seen_us;
    observe_delivery(&b, &rs, at, bytes, 0);
    observe_delivery(&b, &rs, at - 1000, bytes - 100, 0);
    if (f->rate != 100000 || f->left_us != old_left || f->seen_us != seen) FAIL("duplicate/reordered feedback moved the estimate");
    for (unsigned i = 0; i < 20; i++) {
        at += 10000; bytes += 1000; observe_delivery(&b, &rs, at, bytes, 0);
        if (f->left_us < old_left || f->rate != 100000) FAIL("CRUISE reused discarded DATA or jumped on a constant slope");
    }
    if (f->window_us != 320000 || f->left_us <= old_left) FAIL("CRUISE failed to fill and release the transition boundary");
    rs.is_app_limited = 1; observe_delivery(&b, &rs, at + 100, bytes + 100, 0);
    if (f->rate || f->count) FAIL("idle interval retained a delivery estimate");
    rs.is_app_limited = 0;
    for (unsigned i = 0; i < 3; i++) { at += 150000; bytes += 1000; observe_delivery(&b, &rs, at, bytes, 0); }
    if (f->rate) FAIL("fewer than four receiver intervals produced a rate");
    observe_delivery(&b, &rs, at + 3000000, bytes + 1000, 0);
    if (f->count != 1 || f->rate) FAIL("long pause bridged distinct delivery epochs");
    bbr_init(&b);
    if (f->count || f->seen_us) FAIL("link restart retained old receiver time or sequence");
    PASS(); return 0;
}

/* Перед переходом меняется реальная скорость. Любое повторное включение прежних
 * быстрых DATA в более длинное окно ошибочно поднимет оценку при неизменном потоке. */
static int test_udp_filter_phase_boundary(void) {
    MSEG("UDP filter keeps the last published left edge across a change of window");
    struct bbr b = {.now_tb = 10000}; bbr_init(&b);
    struct bbr_rate_sample rs = {.is_native_udp = 1, .data_pending = 1, .acked_bytes = 1000};
    uint64_t at = 100000, bytes = 100000;
    for (unsigned i = 0; i < 80; i++) {
        at += 20000; bytes += i < 68 ? 6000 : 1000;
        rs.rel_tt_us = (i % 2) * 40000;
        observe_delivery(&b, &rs, at, bytes, 1);
    }
    const struct bbr_delivery_filter* f = &b.delivery_filter;
    uint64_t left = f->left_us, span = f->span_us;
    uint32_t previous = f->rate;
    if (!span || !previous) FAIL("missing published STARTUP estimate");
    observe_delivery(&b, &rs, at + 20000, bytes + 1000, 0);
    uint32_t expected = (span * previous + 1000000000) / (span + 20000);
    if (f->window_us <= span || f->left_us != left || f->rate != expected) FAIL("old DATA changed the estimate at the phase boundary");
    PASS(); return 0;
}

static int test_udp_filtered_paced_recovery(void) {
    MSEG("UDP two-DATA recovery requires measured delivery and a fresh drained path");
    for (unsigned i = 0; i < 11; i++) {
        struct bbr b = {.now_tb = 100000}; bbr_init(&b);
        b.mode = BBR_PROBE_BW; b.cycle_idx = BBR_BW_PROBE_CRUISE; b.full_bw_reached = 1;
        b.udp.baseline_us = b.min_rtt_us = b.probe_rtt_min_us = 112000;
        uint32_t cwnd = b.udp.safe_cwnd = 6458, pace = b.udp.safe_rate = 26777;
        struct bbr_rate_sample rs = {.rtt_us = 120000, .acked_bytes = 1084, .is_native_udp = 1, .data_pending = 1,
            .delivered = 2168, .interval_us = 121000, .window_limit = 65536, .forward_rate = 17897, .data_to_ack_us = 123463,
            .pacer_slack_us = 2000, .forward_sent_tb = 98765, .forward = {.marks = BBR_FWD_VALID | BBR_FWD_DRAINED, .jitter_us = 1400}};
        for (unsigned j = 0; j < 20; j++) {
            b.udp.next_tb = b.now_tb + 10000;
            rs.rel_tt_us = i == 6 ? (j % 2) * 40000 : 0;
            observe_delivery(&b, &rs, 1000000 + j * 60000, 10000 + j * 1084, 0);
        }
        rs.rx_point.time_us += 60000; rs.rx_point.bytes += 1084; b.udp.next_tb = 0;
        if (i == 1) rs.forward.marks = BBR_FWD_VALID | BBR_FWD_NOISY;
        if (i == 2) rs.lost = 1084;
        if (i == 3) rs.rx_point.time_us = 0;
        if (i == 4) rs.is_app_limited = 1;
        if (i == 5) rs.forward.marks = BBR_FWD_VALID | BBR_FWD_QUEUE;
        if (i == 7) rs.forward.marks = BBR_FWD_VALID | BBR_FWD_LOSS;
        if (i == 8) rs.data_pending = 0;
        if (i == 9) rs.window_limit = 2167;
        if (i == 10) rs.rx_source = BBR_RX_PACED_PAIR;
        bbr_main(&b, &rs, &cwnd, &pace, 1084, 1084, 0);
        if (b.udp.paced_recovery != (i == 0)) FAIL("incorrect handoff on the 142 kbit/s trace or on a negative control");
        if (!i && (b.udp.safe_rate > rs.forward_rate || b.udp.safe_rate > b.delivery_filter.rate)) FAIL("handoff raised the sustained rate");
    }
    PASS(); return 0;
}

int main(void)
{
    debug_config_init(); debug_set_level(DEBUG_LEVEL_ERROR); debug_set_category_level(DEBUG_CATEGORY_DEBUG, DEBUG_LEVEL_INFO);
    if (getenv("UTUN_TEST_TRACE")) debug_set_category_level(DEBUG_CATEGORY_ETCP, DEBUG_LEVEL_TRACE);
    else if (getenv("UTUN_TEST_DEBUG")) debug_set_category_level(DEBUG_CATEGORY_ETCP, DEBUG_LEVEL_DEBUG);
    test_udp_delivery_filter();
    test_udp_filter_phase_boundary();
    test_udp_filtered_paced_recovery();
    test_byte_rate();
    test_large_rate();
    test_probe_growth_bytes();
    test_probe_packet_budget();
    test_large_ack_aggregation();
    test_cwnd_saturation();
    test_init();
    test_startup_growth();
    test_full_bw();
    test_loss_startup();
    test_cwnd_bounded();
    test_loss_cut();
    test_fast_path();
    test_probe_rtt();
    test_passive_rtt();
    test_passive_history();
    test_passive_shift();
    test_passive_decision();
    test_passive_jitter();
    test_passive_recent();
    test_udp_probe_conditions();
    test_udp_probe_adaptive();
    test_udp_probe_fallback();
    test_udp_probe_two_loads();
    test_probe_clean_interval();
    test_udp_probe_pending();
    test_passive_renewal();
    test_min_rtt_lifetime();
    test_min_rtt_refresh();
    test_min_rtt_long_idle();
    test_probe_rtt_lifecycle();
    test_probe_rtt_deadline_wrap();
    test_probe_bw_model_window();
    test_minimum_window_and_startup_growth();
    test_fast_path_window_callback();
    test_bootstrap();
    test_udp_bootstrap();
    test_udp_bootstrap_pair_credit();
    test_udp_startup_jitter();
    test_udp_startup_window();
    test_probe_rtt_does_not_refresh_old_measurement();
    test_startup_delay_exit();
    test_udp_sparse_startup();
    test_udp_sparse_startup_controls();
    test_probe_diagnostic_reasons();
    test_udp_cruise();
    test_udp_repeated_queue();
    test_udp_probe_ladder();
    test_udp_probe_confirmation_time();
    test_udp_recurring_queue();
    test_udp_short_drain();
    test_udp_drain_rtt_change();
    test_udp_drain_delivery();
    test_udp_reference_boundary();
    test_udp_reported_density();
    test_udp_low_rate_probe();
    test_udp_small_probe_feedback();
    test_udp_capped_probe();
    test_udp_probe_window();
    test_udp_probe_short_rtt();
    test_udp_probe_ramp();
    test_udp_single_window_recovery();
    test_udp_tx_limits();
    test_udp_default_probe();
    test_udp_ack_limited_cruise();
    test_udp_probe_without_effect();
    test_udp_probe_rtt_before_full_bw();
    printf("\n=== Results: %d/%d passed, %d failed ===\n", test_passed, test_total, test_failed);
    return test_failed ? 1 : 0;
}
