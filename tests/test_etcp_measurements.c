/* Измерители UDP на воспроизводимых метках TX/RX. Задержка каждого DATA и все отброшенные номера
 * известны до опыта. Обратная связь не меняет заданную подачу, часы ОС и планировщик не участвуют. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../lib/mem.h"
#include "etcp.h"
#include "etcp_bbr.h"
#include "etcp_adaptive.h"
#include "pkt_normalizer.h"

#define CHECK(x) do { if (!(x)) { DEBUG_ERROR(DEBUG_CATEGORY_ETCP, "%s:%d: %s", __func__, __LINE__, #x); exit(1); } } while (0)
#define STREAM (UINT64_C(257) << 32)

static uint32_t random_value(uint32_t* state) {
    *state ^= *state << 13;
    *state ^= *state >> 17;
    *state ^= *state << 5;
    return *state;
}

struct arrival {
    uint32_t number, tx, rx;
};

static int compare_rx(const void* a, const void* b) {
    const struct arrival* x = a;
    const struct arrival* y = b;
    if (x->rx != y->rx) return x->rx > y->rx ? 1 : -1;
    return (x->number > y->number) - (x->number < y->number);
}

static int compare_unsigned(const void* a, const void* b) {
    unsigned x = *(const unsigned*)a, y = *(const unsigned*)b;
    return (x > y) - (x < y);
}

static unsigned quantile(unsigned* samples, unsigned count, unsigned pct) {
    CHECK(count);
    qsort(samples, count, sizeof(*samples), compare_unsigned);
    return samples[(count * pct - 1) / 100];
}

struct path_case {
    const char* name;
    unsigned spacing, rtt, jitter, loss_pm;
    enum { UNIFORM, LEVELS, CHANGE, BURST, MINORITY, MIXED, THREE, OUTLIER, SWITCH, BATCH, SHIFT, SPIKES } kind;
};

// Потери задаём до перестановок. Вторая ветвь у MINORITY получает каждый двадцатый DATA,
// у MIXED — случайные 10% с шумом, у BATCH — пакеты сериями. SWITCH меняет путь в середине.
static void path_measurements(const struct path_case* c, unsigned seed) {
    enum { BLOCKS = 48, N = BLOCKS * ETCP_LOSS_WINDOW_PACKETS };
    struct ETCP_CONN conn = {0};
    struct ETCP_SOCKET udp = {0};
    struct ETCP_LINK l = {.etcp = &conn, .conn = &udp, .remote_link_id = 1, .data_rtt_us = c->rtt};
    struct arrival* arrivals = u_calloc(N + 2, sizeof(*arrivals));
    uint8_t dropped[N + 1] = {0};
    unsigned transit[N + 3] = {0};
    unsigned samples[N], wait[BLOCKS], waits = 0, proof[BLOCKS] = {0}, sealed = 0;
    uint32_t rng = seed;
    unsigned n = 0;
    CHECK(arrivals);
    for (unsigned i = 1; i <= N + 2; i++) {
        unsigned extra = c->kind == LEVELS ? (i & 1) * c->jitter : random_value(&rng) % (1 + c->jitter);
        if (c->kind == SWITCH) extra = i > N / 3 && i <= 2 * N / 3 && i % 20 == 0 ? c->jitter : 0;
        if (c->kind == BATCH) extra = ((i / 24) % 2) * c->jitter;
        if (c->kind == SHIFT) extra = i > N / 3 && i <= 2 * N / 3 ? c->jitter : 0;
        if (c->kind == SPIKES && i % 512 == 256) extra += 80000;
        if (c->kind == MINORITY) extra = i % 20 == 0 ? c->jitter : 0;
        if (c->kind == MIXED) extra = (random_value(&rng) % 10 == 0 ? c->jitter : 0) + extra % 2001;
        if (c->kind == THREE) extra = (i % 3) * c->jitter / 2 + extra % 2001;
        if (c->kind == OUTLIER) extra = i % 1024 == 1 ? c->jitter : 0;
        if (c->kind == CHANGE && (i <= N / 3 || i > 2 * N / 3)) extra = 0;
        int drop = c->kind == BURST ? (i - 1) % 514 < 10 : random_value(&rng) % 1000 < c->loss_pm;
        if (i <= N && drop) { dropped[i] = 1; continue; }
        uint32_t tx = 6500000 + i * c->spacing;
        // Две контрольные отправки после паузы закрывают хвост при потере последнего номера.
        if (i > N) tx += (i - N) * 1000000;
        arrivals[n++] = (struct arrival){i, tx, tx + c->rtt / 2 + extra};
    }
    qsort(arrivals, n, sizeof(*arrivals), compare_rx);
    unsigned usable = 0, queued = 0, count = 0, distinct = 0, published = 0, false_loss = 0, lost = 0, missed = 0;
    unsigned levels = 0, changes = 0, late = 0;
    uint64_t epoch = 0, sum = 0;
    unsigned pairs = 0;
    int detail = getenv("UTUN_MEASURE_DETAILS") && seed == 1;
    for (unsigned i = 0; i < n; i++) {
        const struct arrival* a = &arrivals[i];
        uint64_t serial = STREAM + a->number;
        uint16_t stamp = (uint16_t)(a->tx / 100);
        if (a->rx - l.forward_rx.ref_at_us > 500000) etcp_forward_ref(&l, c->rtt, a->rx);
        etcp_rx_data_history(&l, serial, stamp, a->rx);
        const struct ETCP_DATA_HISTORY* h = l.data_history;
        CHECK(h);
        // Независимая проверка среднего |ΔrelTT|. Номер пары известен, TX на проводе кратен 100 мкс.
        if (epoch && h->report_us != epoch && a->number <= N) {
            CHECK(h->last_pairs == pairs && h->last_jitter_us == (pairs ? sum / pairs : 0));
            pairs = 0;
            sum = 0;
        }
        epoch = h->report_us;
        unsigned delay = a->rx - a->tx + a->tx % 100;
        transit[a->number] = delay;
        if (a->number <= N) {
            for (unsigned j = a->number - 1; j <= a->number + 1; j += 2) {
                if (!transit[j]) continue;
                sum += delay >= transit[j] ? delay - transit[j] : transit[j] - delay;
                pairs++;
            }
            CHECK(h->sum_us == sum && h->pairs == pairs);
        }
        etcp_forward_data(&l, serial, stamp, a->rx);
        etcp_rx_note_data_at(&l, serial, a->rx);
        while (sealed < a->number / ETCP_LOSS_WINDOW_PACKETS) proof[sealed++] = a->rx;
        const struct ETCP_LOSS_SAMPLE* report;
        while ((report = etcp_rx_loss_peek(&l, published))) {
            CHECK((uint32_t)report->end_serial == (published + 1) * ETCP_LOSS_WINDOW_PACKETS);
            unsigned prior = lost;
            unsigned run = 0, longest = 0, bits = 0;
            for (unsigned bit = 0; bit < ETCP_LOSS_WINDOW_PACKETS; bit++) {
                int reported = !!(report->mask[bit / 8] & (1u << (bit % 8)));
                int actual = dropped[published * ETCP_LOSS_WINDOW_PACKETS + bit + 1];
                bits += reported;
                run = reported ? run + 1 : 0;
                if (run > longest) longest = run;
                lost += actual;
                false_loss += reported && !actual;
                late += reported && transit[published * ETCP_LOSS_WINDOW_PACKETS + bit + 1];
                missed += !reported && actual;
            }
            if (prior < lost && published + 1 < BLOCKS) wait[waits++] = a->rx - proof[published];
            CHECK(longest == report->max_run && bits == report->lost);
            if (detail) {
                printf("window %s index=%u at=%u received=%u seed=%u elapsed=%u lost=%u true_total=%u false_total=%u spread=%u noise=%u reorder=%u\n",
                    c->name, published, a->rx, i+1, seed, a->rx - proof[published], report->lost, lost, false_loss, l.data_history->spread_us,
                    l.data_history->noise_us, l.rx_order.reordered);
            }
            published++;
        }
        if (i < n / 4 || i + 2 >= n) continue;
        unsigned flags = etcp_forward_marks(&l, a->rx);
        usable += !!(flags & BBR_FWD_VALID);
        queued += !!(flags & BBR_FWD_QUEUE);
        count++;
        if (h->profile_samples && !h->profile_pending) {
            samples[distinct++] = h->spread_us;
            levels += h->shape == ETCP_JITTER_LEVELS;
            changes += h->shape == ETCP_JITTER_RANDOM;
        }
    }
    etcp_rx_loss_stats_flush(&l, UINT64_MAX);
    CHECK(distinct && count);
    unsigned spread = quantile(samples, distinct, 50);
    unsigned latency = waits ? quantile(wait, waits, 50) : 0;
    printf("path %s seed=%u valid_pct=%u queue_pct=%u spread_us=%u levels_pct=%u random_pct=%u "
        "losses=%u false=%u missed=%u late=%u wait_us=%u settled=%u\n",
        c->name, seed, usable * 100 / count, queued * 100 / count, spread, levels * 100 / distinct, changes * 100 / distinct,
        lost, false_loss, missed, late, latency, (unsigned)l.diagnostic_rx_unrepaired);
    // Внезапную одиночную задержку за прежним дедлайном отличаем от окончательного исхода.
    CHECK(published == BLOCKS && !missed && lost == l.diagnostic_rx_unrepaired);
    CHECK(false_loss <= (c->kind == SPIKES ? 3u : 0u));
    CHECK(usable * 5 >= count * 4);
    if (c->kind == LEVELS || c->kind == THREE) {
        CHECK(levels * 10 >= distinct * 9);
        CHECK(spread >= c->jitter - 2000 && spread <= c->jitter + 2000);
    }
    if (c->kind == UNIFORM) {
        unsigned expected = c->jitter * 4 / 5;
        CHECK(spread <= expected + 3000 && spread + 3000 >= expected);
        CHECK(queued * 100 <= count * 3);
        if (!c->jitter && c->loss_pm) CHECK(latency && latency <= 10000);
    }
    etcp_rx_set_remote_link_id(&l, 0);
    u_free(arrivals);
}

// Прямая задержка 0 → +40 мс → 0 относительно старта. Изменяем задержку на границе TX,
// затем восстанавливаем физический порядок приёма, включая пакеты, обогнавшие конец очереди.
static void delay_step(unsigned spacing, unsigned rtt, unsigned jitter, unsigned seed) {
    enum { SEGMENT = 2000000, EXTRA = 40000 };
    struct ETCP_CONN conn = {0};
    struct ETCP_SOCKET udp = {0};
    struct ETCP_LINK l = {.etcp = &conn, .conn = &udp, .remote_link_id = 1};
    uint32_t rng = seed;
    unsigned n = 0;
    struct arrival* arrivals = u_calloc(3 * SEGMENT / spacing + 1, sizeof(*arrivals));
    CHECK(arrivals);
    for (unsigned t = 0; t < 3 * SEGMENT; t += spacing) {
        uint32_t delay = random_value(&rng) % (1 + jitter) + (t / SEGMENT == 1 ? EXTRA : 0);
        arrivals[n] = (struct arrival){n + 1, t + 6500000, t + 6500000 + rtt / 2 + delay};
        n++;
    }
    qsort(arrivals, n, sizeof(*arrivals), compare_rx);
    unsigned first[3] = {SEGMENT, SEGMENT, SEGMENT}, errors[3] = {0}, samples[3] = {0};
    unsigned absolute[3][2048] = {{0}};
    for (unsigned i = 0; i < n; i++) {
        const struct arrival* a = &arrivals[i];
        uint32_t t = a->rx - 6500000 - rtt / 2;
        if (t >= 3 * SEGMENT) continue;
        unsigned phase = t / SEGMENT, age = t % SEGMENT;
        if (a->rx - l.forward_rx.ref_at_us > 500000) etcp_forward_ref(&l, rtt, a->rx);
        uint16_t stamp = (uint16_t)(a->tx / 100);
        etcp_rx_data_history(&l, STREAM + a->number, stamp, a->rx);
        uint64_t previous = l.forward_rx.flags_us;
        etcp_forward_data(&l, STREAM + a->number, stamp, a->rx);
        etcp_rx_note_data_at(&l, STREAM + a->number, a->rx);
        if (previous == l.forward_rx.flags_us) continue;
        unsigned flags = etcp_forward_marks(&l, a->rx);
        int right = !!(flags & (phase == 1 ? BBR_FWD_QUEUE : BBR_FWD_DRAINED));
        if (right && first[phase] == SEGMENT) first[phase] = age;
        if (age < SEGMENT / 2) continue;
        unsigned expected = phase == 1 ? EXTRA : 0, v = l.forward_rx.delay_us;
        errors[phase] += !!(flags & BBR_FWD_QUEUE) != (phase == 1);
        CHECK(samples[phase] < 2048);
        absolute[phase][samples[phase]++] = v > expected ? v - expected : expected - v;
    }
    unsigned p95 = quantile(absolute[1], samples[1], 95);
    printf("delay spacing=%u rtt=%u jitter=%u seed=%u on_us=%u off_us=%u false=%u missed=%u p95_us=%u\n",
        spacing, rtt, jitter, seed, first[1], first[2], errors[0] + errors[2], errors[1], p95);
    CHECK(samples[0] && samples[2] && !errors[0] && !errors[1] && !errors[2]);
    CHECK(first[1] < 300000 && first[2] < 300000 && p95 <= (jitter ? 15000u : 0u));
    etcp_rx_set_remote_link_id(&l, 0);
    u_free(arrivals);
}

// Плато меняется с 0,5 до 1 МБ/с и обратно. Отдельно меняем только шум при постоянной подаче.
// Измеряем задержку до устойчивого попадания в коридор ±5% и ошибку на установившемся участке.
static void delivery_measurements(unsigned jitter, unsigned seed, int transient) {
    enum { COUNT = 9000 };
    struct bbr b = {.now_tb = 10000};
    bbr_init(&b);
    struct arrival* arrivals = u_calloc(COUNT, sizeof(*arrivals));
    CHECK(arrivals);
    uint32_t rng = seed;
    unsigned n = 0;
    for (unsigned tx = 0; tx < 9000000; tx += 1000) {
        unsigned noise = transient && (tx < 3000000 || tx >= 6000000) ? 0 : jitter;
        arrivals[n++] = (struct arrival){tx / 1000 + 1, tx, 100000 + tx + random_value(&rng) % (noise + 1)};
    }
    qsort(arrivals, n, sizeof(*arrivals), compare_rx);
    struct bbr_rate_sample rs = {.is_native_udp = 1, .data_pending = 1, .acked_bytes = 1000};
    unsigned errors[COUNT], times[COUNT], k = 0, stable[3] = {0}, first = 0, fast = 0, slow = 0;
    unsigned next_slice = 0, cold_error = 0, gaps = 0;
    int detail = getenv("UTUN_MEASURE_DETAILS") && seed == 1;
    for (unsigned i = 0; i < n; i++) {
        const struct arrival* a = &arrivals[i];
        unsigned t = a->rx - 100000;
        uint32_t cwnd = 32000, pacing = 1000000;
        // Срез ровно каждые 25 мс по шкале RX. Между приходами удерживаем последний опубликованный результат.
        if (detail) {
            const struct bbr_delivery_filter* f = &b.delivery_filter;
            while (next_slice < t && next_slice < 9000000) {
                unsigned expected = !transient && next_slice >= 3000000 && next_slice < 6000000 ? 1000000 : 500000;
                printf("delivery at=%u jitter=%u transient=%d rate=%u target=%u span=%u spread=%u variation=%u\n",
                    next_slice, jitter, transient, f->rate, expected, f->span_us, f->spread_us, f->variation_pm);
                next_slice += 25000;
            }
        }
        rs.acked_bytes = !transient && a->tx >= 3000000 && a->tx < 6000000 ? 1000 : 500;
        rs.rx_point.bytes += rs.acked_bytes;
        rs.rx_point.time_us = a->rx;
        rs.rel_tt_us = (int64_t)a->rx - a->tx;
        b.mode = BBR_PROBE_BW; b.cycle_idx = BBR_BW_PROBE_CRUISE;
        b.now_tb = a->rx / 100;
        bbr_main(&b, &rs, &cwnd, &pacing, 1000, 1000, 0);
        if (t >= 9000000) continue;
        unsigned phase = t / 3000000, age = t % 3000000;
        unsigned target = !transient && phase == 1 ? 1000000 : 500000;
        unsigned rate = b.delivery_filter.rate;
        unsigned error = (uint64_t)(rate > target ? rate - target : target - rate) * 1000 / target;
        if (!first && rate) { first = t; cold_error = error; }
        if (first && !rate) gaps++;
        if (error > 50) stable[phase] = 0;
        else if (!stable[phase]) stable[phase] = age + 1;
        if (transient && phase == 1 && !slow && b.delivery_filter.span_us >= 200000) slow = age + 1;
        if (transient && phase == 2 && b.delivery_filter.span_us > 60000) fast = age + 1;
        if (age >= 1500000) { errors[k] = error; times[k++] = b.delivery_filter.span_us; }
    }
    unsigned up = stable[1] ? stable[1] - 1 : 3000000, down = stable[2] ? stable[2] - 1 : 3000000;
    unsigned p95 = quantile(errors, k, 95);
    printf("%s jitter_us=%u seed=%u span_us=%u p95_pm=%u up_us=%u down_us=%u first_us=%u expand_us=%u shrink_us=%u first_pm=%u gaps=%u\n",
        transient ? "transition" : "rate", jitter, seed, quantile(times, k, 50), p95,
        up, down, first, slow, fast, cold_error, gaps);
    CHECK(first && !gaps && cold_error <= 60 && p95 <= 35);
    if (!jitter) CHECK(!p95 && first <= 120000 && up <= 60000 && down <= 60000);
    else if (jitter <= 2000) CHECK(first <= 150000 && up <= 200000 && down <= 200000);
    else if (transient) CHECK(slow && slow < 700000 && fast && fast < 2000000);
    else CHECK(first < 1200000 && up < 3000000 && down < 3000000);
    u_free(arrivals);
}

// На одном RTT сравниваем частые короткие обгоны с широким разбросом. Опора и эхо приходят независимо.
static void adaptive_reordered_feedback_test(void) {
    struct ETCP_DATA_HISTORY* h = u_calloc(1, sizeof(*h));
    CHECK(h);
    struct ETCP_LINK l = {.forward_rx={.ref_us=150000, .ref_at_us=100000}, .rtt_last=2000, .timestamp_rtt_us=100000,
        .rx_order={.stream=STREAM >> 32, .reordered=ETCP_LINK_REORDER_LIMIT}, .data_history=h};
    struct adaptive_feedback f = {0};
    h->head = STREAM + 128;
    h->profile_us = 100000;
    h->shape = ETCP_JITTER_LOW;
    h->profile_samples = 63;
    h->profile_span_us = 180000;
    adaptive_ack_budget(&f, &l, 100000);
    CHECK(!f.high_us && !l.ack_group);
    h->profile_samples++;
    h->profile_span_us = 0;
    adaptive_ack_budget(&f, &l, 100000);
    CHECK(!f.high_us && !l.ack_group);
    // Слишком редкая подача. За 1/16 RTT не успевает прийти даже одна следующая DATA.
    h->profile_span_us = 63 * 9375 + 1;
    adaptive_ack_budget(&f, &l, 100000);
    CHECK(!f.high_us && !l.ack_group);
    // Даже при среднем интервале чуть длиннее трети лимита держим короткое ожидание.
    h->profile_span_us = 63 * 9375 / 3 + 1;
    adaptive_ack_budget(&f, &l, 100000);
    CHECK(!f.high_us && !l.ack_group);
    // Плотная подача. За тот же срок помещаются ровно три интервала.
    h->profile_span_us = 63 * 9375 / 3;
    l.timestamp_rtt_us = 110000;
    adaptive_ack_budget(&f, &l, 110000);
    adaptive_ack_budget(&f, &l, 200000);
    CHECK(f.high_us == 110000 && !l.ack_hold_us);
    l.timestamp_rtt_us = 200000;
    adaptive_ack_budget(&f, &l, 200000);
    CHECK(l.ack_hold_us == 9375 && l.ack_group == 32);
    h->shape = ETCP_JITTER_RANDOM;
    adaptive_ack_budget(&f, &l, 201000);
    CHECK(!l.ack_hold_us && !l.ack_group && !f.echo_us);
    h->shape = ETCP_JITTER_LOW;
    l.rx_order.stream++;
    CHECK(!etcp_rx_low_jitter(&l, 201000));
    l.rx_order.stream--;
    CHECK(!etcp_rx_low_jitter(&l, 99999) && !etcp_rx_low_jitter(&l, 1100000));
    // Плотность между двумя и тремя интервалами удерживает уже включённую группу.
    l.timestamp_rtt_us = 210000;
    adaptive_ack_budget(&f, &l, 210000);
    l.timestamp_rtt_us = 300000;
    adaptive_ack_budget(&f, &l, 300000);
    CHECK(l.ack_hold_us == 9375 && l.ack_group == 32);
    h->profile_span_us = 63 * 9375 / 2;
    adaptive_ack_budget(&f, &l, 301000);
    CHECK(l.ack_hold_us == 9375 && l.ack_group == 32);
    // Даже два интервала больше не помещаются. Сбрасываем и группу, и накопленное давление.
    h->profile_span_us++;
    l.timestamp_rtt_us = 510000;
    adaptive_ack_budget(&f, &l, 510000);
    CHECK(!l.ack_group && !l.ack_hold_us && !f.echo_us);
    h->profile_span_us = 63 * 9375 / 3;
    // Даже при давлении не делаем таймер короче обычных двух миллисекунд.
    h->profile_us = l.timestamp_rtt_us = 1100000;
    l.forward_rx.ref_us = 30000;
    adaptive_ack_budget(&f, &l, 1100000);
    CHECK(!f.high_us && !l.ack_group);
    u_free(h);
    DEBUG_INFO(DEBUG_CATEGORY_ETCP, "Reordered ACK budget passed for sparse, dense, noisy, stale and foreign DATA histories");
}

static void adaptive_feedback_test(void) {
    struct ETCP_LINK l = {.forward_rx={.ref_us=150000, .ref_at_us=100000}, .rtt_last=2000, .timestamp_rtt_us=100000};
    struct adaptive_feedback f = {0};
    l.forward_rx.delay_us = 50000;
    adaptive_ack_budget(&f, &l, 100000);
    l.timestamp_rtt_us = 200000;
    adaptive_ack_budget(&f, &l, 200000);
    CHECK(!l.ack_group && !l.ack_hold_us && !f.high_us);
    l.forward_rx.delay_us = 0;
    l.timestamp_rtt_us = 300000;
    adaptive_ack_budget(&f, &l, 300000);
    adaptive_ack_budget(&f, &l, 400000); // Новых меток не было.
    CHECK(!l.ack_hold_us);
    l.timestamp_rtt_us = 400000;
    adaptive_ack_budget(&f, &l, 400000);
    CHECK(l.ack_hold_us == 18750 && l.ack_group == 32);
    l.timestamp_rtt_us = 410000;
    adaptive_ack_budget(&f, &l, 410000);
    l.timestamp_rtt_us = 490000;
    adaptive_ack_budget(&f, &l, 490000);
    CHECK(l.ack_hold_us == 18750);
    l.rtt_last = 1510;
    l.timestamp_rtt_us = 500000;
    adaptive_ack_budget(&f, &l, 500000);
    CHECK(l.ack_hold_us == 18750);
    l.timestamp_rtt_us = 650000;
    adaptive_ack_budget(&f, &l, 650000);
    CHECK(l.ack_group == 32 && l.ack_hold_us == 14062 && !f.low_us);
    // Даже при постоянной подаче после разгрузки возвращаемся к штатному таймеру.
    for (unsigned i = 0; i < 7; i++) {
        l.timestamp_rtt_us += 1000;
        adaptive_ack_budget(&f, &l, l.timestamp_rtt_us);
        CHECK(l.ack_group == 32 && l.ack_hold_us > ETCP_ACK_DELAY_US);
        l.timestamp_rtt_us += 150000;
        adaptive_ack_budget(&f, &l, l.timestamp_rtt_us);
    }
    CHECK(!l.ack_group && !l.ack_hold_us && !f.low_us);
    l.ack_hold_us = 12000; l.ack_group = 32;
    l.rx_order.reordered = ETCP_LINK_REORDER_LIMIT;
    adaptive_ack_budget(&f, &l, l.timestamp_rtt_us+1000);
    CHECK(!l.ack_group && !l.ack_hold_us && !f.echo_us);
    l.rx_order.reordered = 0;
    l.ack_hold_us = 12000; l.ack_group = 32;
    adaptive_ack_budget(&f, &l, l.timestamp_rtt_us+1+BBR_RX_HISTORY_US);
    CHECK(!l.ack_group && !l.ack_hold_us && !f.echo_us);
    printf("Adaptive ACK budget: forward queue, repeated echo, pressure, relief, reordering and idle PASS\n");
}

static uint64_t original(struct adaptive_path* u, uint32_t seq, uint64_t serial, uint64_t paid) {
    uint64_t id = etcp_tx_attempt_id(seq, 1);
    u->history[seq % ADAPTIVE_TX_HISTORY] = (struct adaptive_original){id, {serial, paid}};
    return id;
}

static void adaptive_order_test(void) {
    struct ETCP_CONN c = {.rx_ack_till=99};
    struct ETCP_LINK l = {.etcp=&c, .tx_link_serial=STREAM+16};
    struct adaptive_path* u = u_calloc(1, sizeof(*u));
    struct adaptive_group g = {0};
    CHECK(u);
    uint64_t first = original(u, 100, STREAM+1, 0), second = original(u, 101, STREAM+2, 1000);
    // ACK из чужого поколения и за другой номер попытки не доказывают обгон.
    adaptive_confirm(&g, u, second, STREAM*2);
    adaptive_confirm(&g, u, second+1, l.tx_link_serial);
    CHECK(!g.highest && !adaptive_order_due(u, &g, &l, 1000));
    adaptive_confirm(&g, u, second, l.tx_link_serial);
    CHECK(adaptive_order_due(u, &g, &l, 2000) == 2000 + ETCP_ACK_DELAY_US);
    g = (struct adaptive_group){0};
    adaptive_confirm(&g, u, second, l.tx_link_serial);
    CHECK(!g.highest && adaptive_order_due(u, &g, &l, 5000) == 2000 + ETCP_ACK_DELAY_US);
    adaptive_confirm(&g, u, first, l.tx_link_serial);
    c.rx_ack_till = 101;
    CHECK(g.closed && !adaptive_order_due(u, &g, &l, 34000) && u->order.reorder_us == 32000);
    // Закрытие внутри группы не оставляет дыру. Порядок записей ACK значения не имеет.
    g = (struct adaptive_group){0};
    first = original(u, 102, STREAM+3, 2000);
    second = original(u, 103, STREAM+4, 3000);
    adaptive_confirm(&g, u, second, l.tx_link_serial);
    adaptive_confirm(&g, u, first, l.tx_link_serial);
    c.rx_ack_till = 103;
    CHECK(!adaptive_order_due(u, &g, &l, 36000) && !u->order.missing);
    // Та же перестановка после остановки получает запас по прежним наблюдениям. Пауза не обучает фильтр.
    u->stall_us = 37000;
    l.tx_stalled = 1; l.tx_stalled_since_us = 37000;
    CHECK(adaptive_waiting(u, &l));
    l.tx_stalled_since_us++;
    CHECK(!adaptive_waiting(u, &l));
    l.tx_stalled = 0;
    g = (struct adaptive_group){0};
    first = original(u, 104, STREAM+5, 4000);
    second = original(u, 105, STREAM+6, 5000);
    adaptive_confirm(&g, u, second, l.tx_link_serial);
    CHECK(adaptive_order_due(u, &g, &l, 540000) == 572000 + ETCP_ACK_DELAY_US);
    g = (struct adaptive_group){0};
    adaptive_confirm(&g, u, first, l.tx_link_serial);
    c.rx_ack_till = 105;
    CHECK(!adaptive_order_due(u, &g, &l, 700000) && u->order.reorder_us == 32000);
    // Последняя DATA без обгона, вытеснение записи и переход на новое поколение.
    g = (struct adaptive_group){0};
    first = original(u, 106, STREAM+7, 6000);
    CHECK(!adaptive_order_due(u, &g, &l, 710000));
    original(u, 106+ADAPTIVE_TX_HISTORY, STREAM+8, 7000);
    adaptive_confirm(&g, u, first, l.tx_link_serial);
    CHECK(!g.highest);
    l.tx_link_serial = STREAM*2+1;
    CHECK(!adaptive_order_due(u, &g, &l, 720000) && !u->order.reorder_us && !u->order.highest);
    u_free(u);
    printf("Adaptive ACK order: reordering, duplicates, group closure, pause, tail, eviction and epoch PASS\n");
}

// Те же 60 отправок по 1000 Б через 1 мс. Локальные и удалённые часы намеренно сдвинуты.
static void adaptive_groups(unsigned size) {
    struct bbr b = {0};
    struct ETCP_LINK link = {.bbr=&b};
    struct adaptive_path* u = u_calloc(1, sizeof(*u));
    CHECK(u);
    struct adaptive_round r = {.span_us=15000, .queue_us=UINT32_MAX, .min_rtt_us=UINT32_MAX};
    struct adaptive_measurement m = {0};
    struct adaptive_group g = {0};
    uint32_t delivered = 0;
    for (unsigned n = 1; n <= 60; n++) {
        unsigned last = ((n-1)/size + 1)*size;
        uint64_t serial = STREAM + n;
        link.forward_feedback_serial = serial;
        link.ack_timing.local_send_us = 100000 + n*1000;
        // После чтения сокета обработка занимает разное время. Маркер физического RX остаётся прежним.
        link.ack_timing.peer_receive_us = 700000 + n*1000 + 5 + n%17;
        link.ack_timing.attempt_id = original(u, n+23, serial, (n-1)*1000);
        struct bbr_rate_sample s = {.acked_bytes=1000, .data_pending=1, .is_app_limited=n%3 == 1, .rtt_us=10000+n,
            .forward_sent_tb=link.ack_timing.local_send_us/100, .data_to_ack_us=10000+n+(last-n)*1000,
            .rx_point={.bytes=last*1000, .time_us=700000+last*1000}};
        adaptive_collect(&g, u, &link, &s, n%4 == 0);
        if (n != last) continue;
        CHECK(g.count == size && g.acked == size*1000 && g.tx.serial == serial);
        CHECK(g.feedback_us == 10000+(n-size+1)+(size-1)*1000 && g.hold_us == (size-1)*1000);
        delivered += g.delivered;
        int ready = adaptive_measure(&r, &g, &m);
        CHECK(ready == (n/size >= 5 && (n-size)*1000 >= r.span_us));
        if (ready) CHECK(m.busy && m.tx == 1000000 && m.rx == 1000000 && m.rx_us == (n-size)*1000);
        if (n < 60) g = (struct adaptive_group){0};
    }
    CHECK(delivered == 60000 && r.acked == delivered && r.loaded == 40000 && r.limited == 15 && r.hold_us == (size-1)*1000);
    CHECK(r.intervals == 60/size-1 && r.min_rtt_us == 10001 && r.max_rtt_us == 10060);
    CHECK(!adaptive_measure(&r, &g, &m)); // Повтор общей точки.
    g.end.rx_point.time_us -= 500;
    g.end.rx_point.bytes -= 500;
    CHECK(!adaptive_measure(&r, &g, &m) && r.acked == delivered);
    g.end.rx_point.time_us += BBR_RX_HISTORY_US + 501;
    g.end.rx_point.bytes += 1000;
    CHECK(!adaptive_measure(&r, &g, &m) && !r.intervals && r.acked == g.acked);
    u_free(u);
}

// Данные до пробы, та же сотня микросекунд, повтор без точки и parity на правой границе.
static void adaptive_edges(void) {
    struct bbr b = {.udp={.started_tb=1000, .deadline_tb=9000}};
    struct ETCP_LINK link = {.bbr=&b, .forward_feedback_serial=STREAM+1};
    struct adaptive_path* u = u_calloc(1, sizeof(*u));
    CHECK(u);
    u->first_serial = STREAM+2;
    link.ack_timing = (struct ETCP_ACK_TIMING){.local_send_us=100050, .peer_receive_us=200000};
    link.ack_timing.attempt_id = original(u, 2, STREAM+2, 8000);
    struct bbr_rate_sample s = {.acked_bytes=1200, .data_pending=1, .rtt_us=30000, .forward_sent_tb=1000,
        .rx_point={.bytes=10000, .time_us=200000}};
    struct adaptive_group g = {0};
    adaptive_collect(&g, u, &link, &s, 1);
    CHECK(g.delivered == 1200 && !g.acked && !g.end.rx_point.time_us);
    link.forward_feedback_serial++;
    adaptive_collect(&g, u, &link, &s, 0);
    s.rx_point = (struct bbr_rx_point){0};
    adaptive_collect(&g, u, &link, &s, 1);
    CHECK(g.count == 3 && g.delivered == 3600 && g.acked == 1200 && !g.limited && g.tx.serial == STREAM+2);
    // Даже после обнуления раунда старая граница и попытка до паузы не открывают окно заново.
    struct adaptive_group old = {0};
    u->seen = g.end.rx_point;
    adaptive_collect(&old, u, &link, &g.end, 1);
    u->seen = (struct bbr_rx_point){0};
    u->stall_us = link.ack_timing.local_send_us+1;
    adaptive_collect(&old, u, &link, &g.end, 1);
    CHECK(old.delivered == 2400 && !old.acked && !old.end.rx_point.time_us);
    u->stall_us = 0;
    u->history[2].tx.serial += ADAPTIVE_TX_HISTORY;
    adaptive_collect(&old, u, &link, &g.end, 1);
    CHECK(old.acked == 1200 && !old.tx.serial);
    struct adaptive_round r = {.span_us=15000, .queue_us=UINT32_MAX, .min_rtt_us=UINT32_MAX};
    struct adaptive_measurement m;
    struct adaptive_round probe = r;
    probe.need_tx = 1;
    struct adaptive_group delayed = g;
    delayed.tx = (struct adaptive_tx){0};
    CHECK(!adaptive_measure(&probe, &delayed, &m) && !probe.first.time_us);
    CHECK(!adaptive_measure(&probe, &g, &m));
    CHECK(!adaptive_measure(&r, &g, &m));
    for (unsigned n = 1; n <= 5; n++) {
        g = (struct adaptive_group){0};
        uint64_t serial = ++link.forward_feedback_serial;
        link.ack_timing.attempt_id = original(u, n+2, serial, 8000+1500*n);
        link.ack_timing.local_send_us += 5000;
        link.ack_timing.peer_receive_us += 5000;
        s.forward_sent_tb += 50;
        s.rx_point = (struct bbr_rx_point){.bytes=10000+1500*n, .time_us=link.ack_timing.peer_receive_us+(n==4)};
        adaptive_collect(&g, u, &link, &s, 0);
        CHECK(adaptive_measure(&r, &g, &m) == (n >= 4));
        if (n == 4) CHECK(!g.tx.serial && !m.tx && m.rx > 0);
        if (n == 5) CHECK(m.tx == 300000 && m.rx == 300000 && r.acked == 7200);
        CHECK(adaptive_measure(&probe, &g, &m) == (n == 5));
        if (n == 5) CHECK(m.tx == 300000 && m.rx == 300000 && probe.acked == r.acked);
    }
    u_free(u);
}

// Первая точка пришла от служебной DATA без истории TX. Сравнить одну и ту же серию
// с известной подачей и без единой пары, когда для оценки доступна только доставка.
static void adaptive_initial_rate(void) {
    for (unsigned paired = 0; paired <= 1; paired++) {
        struct adaptive_round r = {.span_us=40000, .queue_us=UINT32_MAX, .min_rtt_us=UINT32_MAX};
        struct adaptive_measurement m;
        for (unsigned i = 0; i <= 4+paired; i++) {
            struct adaptive_group g = {.sent_us=1000+8000*i, .acked=1000, .loaded=1000, .hold_us=i ? 2000 : 5000};
            g.end.rx_point = (struct bbr_rx_point){.bytes=1000*(i+1), .time_us=200000+80000*i};
            if (i && paired) g.tx = (struct adaptive_tx){STREAM+i, 1000*i};
            CHECK(adaptive_measure(&r, &g, &m) == (i == 4+paired));
        }
        CHECK(r.acked == 5000 && r.intervals == 4 && r.hold_us == (paired ? 2000 : 5000));
        CHECK(m.rx == 12500 && m.tx == (paired ? 125000 : 0) && m.busy);
        CHECK(m.paired_bytes == (paired ? 4000 : 0) && !m.predicted);
        CHECK(adaptive_predict(&m, 200).fit == ADAPTIVE_UNKNOWN);
    }
    printf("Adaptive start: first paired TX, stretched RX and delivery without TX history PASS\n");
}

static void probe_inputs(void) {
    struct adaptive_wait w = {0};
    adaptive_wait_update(&w, WAIT_WINDOW, 100);
    w.pace_due_us = 200;
    adaptive_wait_update(&w, WAIT_WINDOW, 150);
    adaptive_wait_update(&w, WAIT_IO, 260);
    adaptive_wait_update(&w, WAIT_LIMIT, 270);
    adaptive_wait_update(&w, FREE_TX, 300);
    CHECK(w.elapsed[WAIT_PACER] == 100 && w.elapsed[WAIT_WINDOW] == 60);
    CHECK(w.elapsed[WAIT_IO] == 10 && w.elapsed[WAIT_LIMIT] == 30);
    struct adaptive_measurement m = {.tx=1100, .rx=1050, .tx_us=1000};
    CHECK(adaptive_gain(&m, 1000, 1300, 1000, 1000, 10) == BBR_DIAG_NO_DATA);
    m.busy = 1;
    CHECK(adaptive_gain(&m, 1000, 1300, 1000, 1000, 10) == BBR_DIAG_PROBE_ACCEPTED);
    CHECK(adaptive_gain(&m, 1000, 1300, 1000, 1000, 50) == BBR_DIAG_NOISY);
    m.rx--;
    CHECK(adaptive_gain(&m, 1000, 1300, 1000, 1000, 10) == BBR_DIAG_FLAT_BW);
    m.tx = 1000;
    CHECK(adaptive_gain(&m, 1000, 1300, 1000, 1000, 10) == BBR_DIAG_NO_TX_GAIN);
    m.window_us = 101;
    CHECK(adaptive_gain(&m, 1000, 1300, 1000, 1000, 10) == BBR_DIAG_WINDOW_LIMIT);
    puts("Window, pacing, external limits and actual probe gain passed");
}

static void adaptive_policies(void) {
    struct adaptive_path* u = u_calloc(1, sizeof(*u));
    CHECK(u);
    struct adaptive_measurement m = {.tx=125000,.rx=125000,.tx_us=20000,.rx_us=20000,.busy=1};
    u->feedback_us = 10000;
    struct adaptive_growth fast = adaptive_speed_growth(u, &m, 125000, 0, 1, 0);
    struct adaptive_growth latency = adaptive_latency_growth(u, &m, 125000, 0);
    CHECK(fast.step_pm > latency.step_pm && fast.rise_us && !latency.rise_us);
    u->feedback_us = 200000;
    struct adaptive_growth slow = adaptive_speed_growth(u, &m, 125000, 0, 1, 0);
    CHECK(slow.step_pm < fast.step_pm);
    CHECK(adaptive_rise_window_rate(u, 1000000, 1700000) == 1700000);
    u->round.weight_pm = 500;
    CHECK(adaptive_rise_window_rate(u, 1000000, 1700000) == 1350000);
    CHECK(adaptive_rise_window_rate(u, 1200000, 1700000) == 1620000);
    CHECK(adaptive_rise_window_rate(u, 1300000, 1700000) == 1700000);
    CHECK(adaptive_rise_window_rate(u, 1000000, 900000) == 900000);
    CHECK(adaptive_rise_window_rate(u, UINT32_MAX-1, UINT32_MAX) == UINT32_MAX);
    u->at_limit = 1;
    CHECK(adaptive_rise_window_rate(u, 1000000, 1700000) == 1700000);
    u->round.weight_pm = 0;
    CHECK(adaptive_speed_growth(u, &m, 125000, 0, 1, 0).step_pm < slow.step_pm);
    m.busy = 0;
    CHECK(!adaptive_speed_growth(u, &m, 125000, 0, 1, 0).step_pm && !adaptive_latency_growth(u, &m, 125000, 0).step_pm);
    u->round.span_us = 15000;
    u->round.weight_pm = 1000;
    m.paired_bytes = 2500;
    CHECK(!adaptive_latency_growth(u, &m, 125000, 0).step_pm);
    m.busy = 1;
    CHECK(adaptive_latency_growth(u, &m, 125000, 0).step_pm == 20);
    u->feedback_us = 50000;
    CHECK(adaptive_latency_growth(u, &m, 125000, 125000).step_pm == 30);
    u->feedback_us = 10000;
    CHECK(adaptive_latency_growth(u, &m, 125000, 0).step_pm == 60);
    u->feedback_us = 50000;
    u->error_Bps = 3000;
    CHECK(adaptive_latency_growth(u, &m, 125000, 0).step_pm == 48);
    m.paired_bytes = 0;
    CHECK(adaptive_latency_growth(u, &m, 125000, 0).step_pm == latency.step_pm);
    CHECK(adaptive_probe_span(200, 80) == 15000 && adaptive_probe_span(1000, 40) == 50000);
    CHECK(adaptive_probe_span(3000, 40) == 80000 && adaptive_probe_span(1000, 250) == 15000);
    uint32_t previous = 0;
    for (unsigned i = 0; i <= 33000; i += 100) {
        uint32_t next = adaptive_ramp_rate(100000, 200000, 32000, i);
        CHECK(next >= previous && next <= 200000);
        previous = next;
    }
    CHECK(previous == 200000 && adaptive_ramp_rate(100000,200000,32000,16000) == 125000);
    CHECK(!adaptive_brake(20000, 19500, 50000, 200));
    uint32_t light = adaptive_brake(20000, 20500, 50000, 200);
    uint32_t hard = adaptive_brake(20000, 22000, 50000, 200);
    CHECK(light > 0 && light < hard && hard < 1000);
    CHECK(adaptive_brake(20000, 22000, 200000, 200) > hard && adaptive_brake(20000, 22000, 50000, 2000) < hard);
    u_free(u);
    puts("Adaptive growth: separate policies, ramp, feedback window, noise margin and proportional delay brake PASS");
}

static void adaptive_shaper(void) {
    // Гипотеза 1 МБ/с. Первые 10 мс передано 5 кБ, вторые 10 мс 15 кБ. Простаивание не даёт кредита.
    struct adaptive_round r = {.span_us=15000, .quick=1, .need_tx=1, .startup=1, .min_rtt_us=UINT32_MAX,
        .hypothesis_Bps=1000000, .response_us=50000, .noise_us=200};
    struct adaptive_measurement m;
    for (unsigned i = 0; i < 3; i++) {
        unsigned bytes = i == 2 ? 21000 : 1000+5000*i;
        struct adaptive_group g = {.tx={.serial=STREAM+i,.paid=bytes}, .sent_us=123000+10000*i, .min_rtt_us=10000,
            .max_rtt_us=10000, .acked=1000, .loaded=1000};
        g.end.rx_point = (struct bbr_rx_point){.bytes=bytes, .time_us=800000+10000*i+(i==2 ? 5000 : 0)};
        CHECK(adaptive_measure(&r, &g, &m) == (i==2));
        CHECK((r.brake_pm > 0) == (i==2));
    }
    CHECK(m.paired_bytes==20000 && m.predicted_us==5000 && adaptive_predict(&m, 200).fit==ADAPTIVE_MATCH);
    m.rx_us += 2000;
    CHECK(adaptive_predict(&m, 200).fit==ADAPTIVE_ABOVE);
    m.rx_us -= 4000;
    CHECK(adaptive_predict(&m, 200).fit==ADAPTIVE_BELOW);
    m.rx_us = m.tx_us;
    CHECK(adaptive_predict(&m, 200).fit==ADAPTIVE_FREE);
    m.paired_bytes = 0;
    CHECK(adaptive_predict(&m, 200).fit==ADAPTIVE_UNKNOWN);
    // 1 Мбит/с. Последняя DATA на 1000 Б длиннее или короче первой. Без очереди разница меток RX равна ±8 мс.
    for (unsigned reverse = 0; reverse < 2; reverse++) {
        r = (struct adaptive_round){.span_us=15000, .need_tx=1, .startup=1, .min_rtt_us=UINT32_MAX,
            .hypothesis_Bps=125000, .response_us=50000, .noise_us=200};
        uint64_t bytes = 0, tx = 5000;
        for (unsigned i=0; i<5; i++) {
            uint32_t len = (i>0 && i<4) ? 1200 : ((i==0) ^ reverse) ? 200 : 1200;
            bytes += len;
            struct adaptive_group g = {.tx={.serial=STREAM+i,.paid=bytes,.line_bytes=len},.sent_us=tx,.min_rtt_us=10000,
                .max_rtt_us=18000,.acked=len,.loaded=len};
            g.end.rx_point = (struct bbr_rx_point){.bytes=bytes,.time_us=tx+800000+8*len};
            CHECK(adaptive_measure(&r, &g, &m) == (i==4));
            CHECK(!r.brake_pm);
            tx += 8*len;
        }
        CHECK(m.tx==125000 && m.rx==125000 && m.predicted && !m.predicted_us && m.tx_us==m.rx_us);
        CHECK(adaptive_predict(&m, 200).fit == ADAPTIVE_FREE);
    }
    puts("Adaptive forecast: changing sender rate, idle time, different frame sizes, recovery and unmatched bytes PASS");
}

static struct adaptive_round trend_samples(uint32_t weight, int step, int jitter, int last_offset) {
    struct adaptive_round r = {.min_rtt_us=UINT32_MAX, .span_us=80000, .weight_pm=weight, .response_us=200000, .noise_us=1000};
    struct adaptive_measurement m;
    for (unsigned i = 0; i <= 8; i++) {
        int delay = (int)i*step + (i % 2 ? jitter : 0) + (i == 8 ? last_offset : 0);
        unsigned bytes = 1000*(i+1);
        struct adaptive_group g = {.tx={.serial=STREAM+i,.paid=bytes}, .sent_us=123000+10000*i, .min_rtt_us=200000,
            .max_rtt_us=200000, .acked=1000, .loaded=1000};
        g.end.rx_point = (struct bbr_rx_point){.bytes=bytes, .time_us=800000+10000*i+delay};
        g.end.rel_tt_us = -INT64_C(60000000000)+delay;
        adaptive_measure(&r, &g, &m);
        CHECK(r.fit.count == i+1);
        CHECK(!adaptive_measure(&r, &g, &m) && r.fit.count == i+1);
    }
    return r;
}

static void adaptive_trend_test(void) {
    struct adaptive_path* u = u_calloc(1, sizeof(*u));
    CHECK(u);
    struct ETCP_LINK link = {0};
    struct adaptive_group g = {0};
    struct bbr dummy = {0};
    link.bbr = &dummy;
    // Запоздалые подтверждения не продвигают RX. Для оценки скачков важны оба пути, даже при одном времени ACK.
    for (unsigned i = 0; i <= 32; i++) {
        link.ack_timing = (struct ETCP_ACK_TIMING){.attempt_id=i+1,.local_ack_us=1000+i/4,.forward_clock_us=(i/2 % 2)*1000};
        adaptive_collect(&g, u, &link, &(struct bbr_rate_sample){0}, 0);
        adaptive_collect(&g, u, &link, &(struct bbr_rate_sample){0}, 0);
    }
    CHECK(u->variation.count==32 && u->variation.changes==16 && !u->variation.large);
    CHECK(adaptive_delay_weight(u, 200000)==500 && !adaptive_delay_weight(u, 2000));
    CHECK(adaptive_delay_weight(u, 22500)==250);
    u->policy = ADAPTIVE_LATENCY;
    CHECK(!adaptive_delay_weight(u, 200000));
    u->policy = ADAPTIVE_SPEED;
    u->model = MODEL_STEP;
    CHECK(!adaptive_delay_weight(u, 200000));
    u->model = MODEL_AUTO;
    for (unsigned i = 0; i < 64; i++) {
        link.ack_timing.attempt_id++;
        link.ack_timing.local_ack_us++;
        link.ack_timing.forward_clock_us = i%2 ? (i<32 ? 2000 : 15000) : 0;
        adaptive_collect(&g, u, &link, &(struct bbr_rate_sample){0}, 0);
        if (i==31) CHECK(adaptive_delay_weight(u, 50000)==1000);
    }
    CHECK(!adaptive_delay_weight(u, 50000) && u->variation.large>=31);
    link.ack_timing.attempt_id++;
    link.ack_timing.local_ack_us += BBR_RX_HISTORY_US+1;
    adaptive_collect(&g, u, &link, &(struct bbr_rate_sample){0}, 0);
    CHECK(!u->variation.count && !u->variation.changes && !u->variation.large);

    struct adaptive_round slope = trend_samples(1000, 1000, 0, 0);
    struct adaptive_round noisy = trend_samples(1000, 1000, 1200, 0);
    struct adaptive_round flat = trend_samples(1000, 0, 1200, 0);
    CHECK(slope.fit.rise_us==8000 && slope.brake_pm>500 && slope.fit.sigma_us==100);
    CHECK(noisy.fit.margin_us>slope.fit.margin_us && noisy.fit.sigma_us==flat.fit.sigma_us);
    CHECK(!flat.brake_pm && !trend_samples(1000, -1000, 0, 0).brake_pm);
    struct adaptive_round spike = trend_samples(1000, 0, 0, 2000);
    struct adaptive_round mixed = trend_samples(500, 0, 0, 2000);
    CHECK(spike.fit.rise_us < mixed.fit.rise_us && mixed.fit.rise_us < 2000);
    // В смеси крайняя точка сохраняет половину веса. Одиночный скачок может смягчить рост, но не развернуть его.
    uint32_t endpoint = adaptive_brake(81000, 82000, 200000, 1000);
    CHECK(!spike.brake_pm && mixed.brake_pm > 0 && mixed.brake_pm < endpoint && mixed.brake_pm < 500);

    u->round.weight_pm = 500;
    u->rise_us = 15000;
    u->rise_tb = 1000;
    u->progress_ns = 6000000;
    CHECK(adaptive_progress(u, 1200)==15000000);
    u->round.brake_pm = 500;
    CHECK(adaptive_progress(u, 1200)==6000000);
    u->round.brake_pm = 750;
    CHECK(adaptive_progress(u, 1100)==1000000 && !adaptive_progress(u, 1200));
    u_free(u);
    puts("Adaptive delay weights, mixed slope, outliers, idle and reversible ramp PASS");
}

// Low Latency, smooth2, 22,650574 с. После джиттера минимум пути вырос на 59 мс.
// Шейпер успел оплатить 1616 Б, а между приёмами доставлено 1349 Б за те же 85 мс.
static void adaptive_jitter_recovery(void) {
    const unsigned size[] = {547, 322, 473, 274, 280};
    const unsigned sent[] = {0, 28687, 45825, 70817, 84983};
    const unsigned base = 18648;
    for (unsigned growing = 0; growing <= 1; growing++) {
        struct PKTNORM pn = {.frag_size=1084};
        struct ETCP_CONN conn = {.normalizer=&pn, .max_inflight=1024*1024};
        struct bbr b = {.mode=BBR_PROBE_BW, .cycle_idx=BBR_BW_PROBE_CRUISE, .min_rtt_us=20607,
                        .udp={.safe_rate=base, .safe_cwnd=2168, .baseline_us=20607}};
        struct ETCP_LINK link = {.etcp=&conn, .bbr=&b, .data_jitter_valid=1, .data_jitter_us=74};
        CHECK(!adaptive_init(&link));
        struct adaptive_path* u = link.adaptive;
        u->policy = ADAPTIVE_LATENCY;
        u->feedback_us = 80600;
        u->queue_us = 59100;
        u->round = (struct adaptive_round){.span_us=15000, .weight_pm=1000, .hypothesis_Bps=base,
                                           .queue_us=UINT32_MAX, .min_rtt_us=UINT32_MAX};
        struct adaptive_decision decision;
        const char* action = NULL;
        unsigned paid = 0;
        for (unsigned i = 0; i < 5; i++) {
            paid += size[i];
            unsigned delay = 80600 + (growing ? 1000*i : 16-4*i);
            struct adaptive_group g = {.sent_us=1000000+sent[i], .acked=size[i], .loaded=size[i],
                .min_rtt_us=delay, .max_rtt_us=delay, .feedback_us=delay,
                .tx={.serial=STREAM+16512+i, .paid=paid, .line_bytes=size[i]}};
            g.end.rel_tt_us = delay;
            g.end.forward.marks = BBR_FWD_VALID;
            g.end.forward.delay_us = delay-21600;
            g.end.rx_point.time_us = g.sent_us+delay;
            g.end.rx_point.bytes = paid;
            action = adaptive_ack(u, &link, &g, &decision);
            CHECK(!!action == (i == 4));
        }
        CHECK(decision.sample.paired_bytes == 1349 && decision.sample.tx == 19015 && decision.sample.rx < base);
        CHECK(decision.sample.tx_us == 70666 && decision.sample.rx_us == (growing ? 88983 : 84967));
        printf("Adaptive jitter growing=%u action=%s base=%u safe=%u\n", growing, action, base, b.udp.safe_rate);
        CHECK(growing ? b.udp.safe_rate < base : b.udp.safe_rate == base);
        u_free(u);
    }
}

int main(void) {
    probe_inputs();
    adaptive_policies();
    adaptive_shaper();
    debug_config_init();
    debug_set_level(DEBUG_LEVEL_ERROR);
    setvbuf(stdout, NULL, _IONBF, 0);
    if (getenv("UTUN_TEST_TRACE")) debug_set_category_level(DEBUG_CATEGORY_ETCP, DEBUG_LEVEL_TRACE);
    adaptive_trend_test();
    adaptive_jitter_recovery();
    adaptive_groups(1);
    adaptive_groups(3);
    adaptive_groups(12);
    adaptive_edges();
    adaptive_initial_rate();
    adaptive_order_test();
    adaptive_feedback_test();
    adaptive_reordered_feedback_test();
    printf("Adaptive ACK groups 1/3/12, duplicates, idle, probe boundary, retry and parity PASS\n");
    const struct path_case cases[] = {
        {"city", 100, 2000, 0, 20, UNIFORM}, {"sparse", 46000, 31000, 0, 0, UNIFORM},
        {"levels", 1000, 50000, 30000, 0, LEVELS}, {"fast-levels", 100, 10000, 30000, 10, LEVELS},
        {"wide", 1000, 200000, 50000, 50, UNIFORM}, {"short-noisy", 1000, 10000, 50000, 0, UNIFORM},
        {"fast-noisy", 100, 10000, 50000, 0, UNIFORM}, {"wan", 1000, 100000, 2000, 1, UNIFORM},
        {"clean-long", 1000, 200000, 0, 30, UNIFORM}, {"very-noisy", 1000, 200000, 100000, 20, UNIFORM},
        {"fast-wide", 100, 200000, 100000, 20, UNIFORM},
        {"medium", 1000, 2000, 10000, 10, UNIFORM}, {"fast-medium", 100, 2000, 10000, 10, UNIFORM},
        {"burst", 1000, 50000, 0, 0, BURST}, {"changing", 1000, 10000, 50000, 10, CHANGE},
        {"fast-changing", 100, 10000, 50000, 10, CHANGE}, {"gigabit", 10, 2000, 0, 0, UNIFORM},
        {"95-5", 100, 50000, 30000, 10, MINORITY}, {"90-10", 100, 50000, 30000, 10, MIXED},
        {"three", 100, 50000, 60000, 10, THREE}, {"outliers", 1000, 50000, 30000, 0, OUTLIER},
        {"switch", 100, 50000, 30000, 0, SWITCH}, {"batch", 100, 50000, 30000, 10, BATCH},
        {"shift", 100, 50000, 30000, 0, SHIFT}, {"spikes", 1000, 100000, 2000, 10, SPIKES}
    };
    // Проверяем все 48 масок через публичную очередь. Для другой сборочной конфигурации остаются тесты задержки и скорости.
    int standard = ETCP_LOSS_WINDOW_PACKETS == 128 && ETCP_LOSS_HISTORY_SIZE >= 48;
    if (!standard) printf("Skipping standard 128-DATA loss matrix, window=%u history=%u\n", ETCP_LOSS_WINDOW_PACKETS, ETCP_LOSS_HISTORY_SIZE);
    size_t before = u_get_allocated_count();
    unsigned repetitions = getenv("UTUN_MEASURE_SWEEP") ? 200 : 5;
    for (unsigned i = 1; i <= repetitions; i++) {
        unsigned seed = i <= 100 ? i : i + 900; // Вторая серия для проверки выбранных параметров.
        if (standard) {
            for (unsigned j = 0; j < sizeof(cases) / sizeof(*cases); j++) path_measurements(&cases[j], seed);
        }
        delay_step(1000, 2000, 0, seed);
        delay_step(1000, 200000, 0, seed);
        delay_step(46000, 31000, 0, seed);
        delay_step(1000, 10000, 50000, seed);
        delay_step(1000, 200000, 50000, seed);
        delivery_measurements(0, seed, 0);
        delivery_measurements(2000, seed, 0);
        delivery_measurements(50000, seed, 0);
        delivery_measurements(50000, seed, 1);
        CHECK(u_get_allocated_count() == before);
    }
    return 0;
}
