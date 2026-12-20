/* Две политики одного пути. Они выбирают, сколько добавить при наличии спроса.
 * Учёт доставки, пробу окна, остановку и пробуждение ведёт общий транспорт. */
#include "etcp_adaptive.h"
#include "../lib/debug_config.h"

static uint32_t bound(uint64_t n, uint32_t low, uint32_t high) {
    return n < low ? low : n > high ? high : (uint32_t)n;
}

uint32_t adaptive_probe_span(uint32_t noise_us, uint32_t step_pm) {
    // При насыщении шаг g даёт примерно g × T добавки задержки. Оставляем запас в два разброса.
    // Дольше 80 мс короткую пробу не тянем. Для более шумной связи действует основной фильтр.
    if (!step_pm) return 15000;
    return bound(2000ULL*noise_us/step_pm, 15000, 80000);
}

uint32_t adaptive_brake(uint64_t tx_us, uint64_t rx_us, uint32_t response_us, uint32_t noise_us) {
    if (!tx_us || rx_us <= tx_us || !response_us) return 0;
    // Отставание доставки (ΔRX − ΔTX) / ΔRX прогнозируем на один оборот обратной связи.
    // Чем слабее сигнал относительно шума, тем меньше ему доверяем. 2 мс прогноза снимают половину ускорения.
    double extra = (double)(rx_us - tx_us);
    double predicted = response_us * (extra / rx_us) * (extra / (extra + noise_us));
    return (uint32_t)(1000 * predicted / (2000 + predicted));
}

uint32_t adaptive_ramp_rate(uint32_t base, uint32_t target, uint32_t rise_us, uint64_t elapsed_us) {
    if (elapsed_us >= rise_us || target <= base) return target;
    // 32 части ограничивают число перенастроек шейпера даже на гигабите. Долг меняется вместе с темпом.
    uint32_t part = elapsed_us*32 / rise_us;
    return base + (uint64_t)(target-base)*part*part / (32*32);
}

struct adaptive_prediction adaptive_predict(const struct adaptive_measurement* m, uint32_t noise_us) {
    struct adaptive_prediction p = {0};
    if (!m->paired_bytes || !m->tx_us || !m->predicted) return p;
    p.expected_us = m->predicted_us;
    if (m->rx_us > m->tx_us) p.observed_us = m->rx_us-m->tx_us;
    if (p.observed_us <= noise_us) p.fit = ADAPTIVE_FREE;
    else if (p.observed_us > p.expected_us + noise_us) p.fit = ADAPTIVE_ABOVE;
    else if (p.expected_us > noise_us && p.expected_us - noise_us > p.observed_us) p.fit = ADAPTIVE_BELOW;
    else p.fit = ADAPTIVE_MATCH;
    return p;
}

uint32_t adaptive_delay_weight(const struct adaptive_path* u, uint32_t rtt_us) {
    const struct adaptive_variation* v = &u->variation;
    if (u->policy != ADAPTIVE_SPEED || u->model != MODEL_AUTO || v->count <= 4 || rtt_us <= 15000 || u->gap_us > 22500) return 0;
    // Менее четверти заметных скачков — достаточно границ. От четверти до трёх четвертей плавно усиливаем фильтр.
    // Частые крупные скачки (от 1/8 до 1/4) делают одну прямую ненадёжной, например на путях с разным RTT.
    uint32_t noise = bound(2000u*v->changes/v->count, 500, 1500) - 500;
    uint32_t consistent = 2000 - bound(8000u*v->large/v->count, 1000, 2000);
    uint32_t samples = bound((v->count-4)*125u, 0, 1000);
    uint32_t horizon = bound((rtt_us-15000)/15, 0, 1000);
    return (uint64_t)noise*consistent*samples*horizon/1000000000;
}

uint64_t adaptive_progress(const struct adaptive_path* u, uint64_t now_tb) {
    uint64_t elapsed = now_tb > u->rise_tb ? (now_tb-u->rise_tb)*100 : 0;
    if (!u->round.weight_pm) return u->progress_ns + elapsed*(1000-u->round.brake_pm);
    // В середине диапазона торможения держим темп. Нет кредита за время у верхней или нижней границы.
    int64_t motion = (int64_t)elapsed*(1000-2*(int)u->round.brake_pm);
    int64_t next = (int64_t)u->progress_ns + motion;
    uint64_t duration = 1000ULL*u->rise_us;
    if (next <= 0) return 0;
    return (uint64_t)next > duration ? duration : (uint64_t)next;
}

uint32_t adaptive_rise_window_rate(const struct adaptive_path* u, uint32_t base, uint32_t target) {
    if (!u->round.weight_pm || u->at_limit || !base) return target;
    // До следующего ACK сверх опоры разрешаем ещё 35% оборота. На RTT 50 мс это примерно 17,5 мс
    // передачи при насыщении. Подтверждение прибавки сразу открывает соответствующую часть окна.
    uint64_t limit = (uint64_t)base * 135 / 100;
    return limit < target ? (uint32_t)limit : target;
}

struct adaptive_growth adaptive_speed_growth(const struct adaptive_path* u, const struct adaptive_measurement* m,
                                             uint32_t base, uint32_t previous, int clean, uint32_t weight_pm) {
    if (!m->busy || !m->tx || !base) return (struct adaptive_growth){0};
    if (weight_pm) {
        uint64_t span = u->feedback_us < 15000 ? 15000 : u->feedback_us;
        // На время ожидания ACK ограничиваем превышение подтверждённого темпа. У предела проверяем лишь 4–6%.
        if (u->at_limit) return (struct adaptive_growth){bound(2000000/(span+15000), 40, 60), 15000, weight_pm};
        uint32_t rise = bound(span*2/3, 15000, UINT32_MAX);
        return (struct adaptive_growth){bound(45000000/(span+15000), 70, 1000), rise, weight_pm};
    }
    uint64_t horizon = 15000ULL + u->feedback_us;
    uint32_t limit = bound(50000000 / horizon, 100, 1000);
    if (clean && !u->at_limit && u->gap_us > 22500) limit = bound(2000ULL*u->gap_us / horizon, limit, 1000);
    // При непостоянной задержке оставляем полную выборку. Амплитуда должна быть видна на фоне погрешности.
    if (!clean) {
        int wide = previous ? 10ULL*m->rx >= 9ULL*previous : !u->before || 2000ULL*u->error_Bps > 160ULL*base;
        uint32_t step = wide ? 320 : 160;
        if (u->at_limit && u->jitter_us < 2500) step = bound(2000ULL*u->error_Bps/base, 80, 160);
        // Сильный шум после перегрузки не повод пробовать сразу +32% около известного предела.
        if (u->at_limit && (u->tail.ceiling_Bps || (u->gap_us > 8000 && u->jitter_us < u->gap_us))) step = 60;
        if (u->jitter_us > 10000) return (struct adaptive_growth){.step_pm=step};
        if (previous > base && step > 80) step = bound(2000ULL*(previous-base)/base, 80, step);
        return (struct adaptive_growth){.step_pm=step < limit ? step : limit};
    }
    // До решения уйдёт ещё оборот и короткий замер. Прибавка за это время ограничена эквивалентом
    // 50 мс передачи, у найденного предела ориентир 2 мс. На редких ACK нужен различимый шаг.
    uint32_t step = limit;
    if (previous > base) step = bound(2000ULL*(previous-base)/base, 100, limit);
    else if (u->at_limit) step = bound(2000000 / horizon, 40, 80);
    return (struct adaptive_growth){step, bound(u->feedback_us/4, 4000, 15000), 0};
}

struct adaptive_growth adaptive_latency_growth(const struct adaptive_path* u, const struct adaptive_measurement* m,
                                               uint32_t base, uint32_t previous) {
    // Малый запас нужен только при спросе. Сначала проверяем его одной пробой, без цепочки удвоений.
    if (!m->busy || !m->tx || !base) return (struct adaptive_growth){0};
    if (u->at_limit && u->round.weight_pm && m->paired_bytes) {
        // Цель — около 2 мс очереди до первого ответа и замера. Нужно хотя бы четыре интервала RX.
        uint32_t span = bound(4ULL*u->gap_us, u->round.span_us, UINT32_MAX);
        uint64_t horizon = (uint64_t)u->feedback_us + (span ? span : 15000);
        uint32_t step = bound(2000000 / horizon, 20, 60);
        step = bound(2000ULL*u->error_Bps/base, step, 60);
        DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "Adaptive latency probe base_Bps=%u horizon_us=%llu step_pm=%u",
            base, (unsigned long long)horizon, step);
        return (struct adaptive_growth){.step_pm=step};
    }
    int loaded = previous ? 10ULL*m->rx >= 9ULL*previous : !u->before || 2000ULL*u->error_Bps > 125ULL*base;
    return (struct adaptive_growth){.step_pm=loaded ? 250 : 125};
}
