/* Решение регулятора выдач. Сравниваем объёмы подтверждённых DATA за два
 * соседних интервала с поправкой на фактическую длительность таймеров. */
#ifndef UTUN_MEDIA_PROBE_H
#define UTUN_MEDIA_PROBE_H
#include <stdint.h>

enum md_probe_result { MD_PROBE_INVALID, MD_PROBE_RESUME, MD_PROBE_DROP };

/* base, others — проверяемая выдача и остальные до паузы, residual и after —
 * те же байты во время паузы. Время в мкс. Возвращает решение и выигрыш в %. */
static inline enum md_probe_result md_probe_decide(uint64_t base, uint64_t others, uint64_t before_us,
        uint64_t residual, uint64_t after, uint64_t pause_us, unsigned threshold, double* gain) {
    *gain = 0;
    if (base < 16384 || !before_us || !pause_us) return MD_PROBE_INVALID;
    double scale = (double)before_us / pause_us;
    *gain = 100.0 * (after * scale - others) / base;
    if (residual * scale > base * 0.2) return MD_PROBE_INVALID;
    return *gain >= threshold ? MD_PROBE_DROP : MD_PROBE_RESUME;
}

/* demand — прирост готовых байтов по восьми полосам с учётом числа адресатов.
 * Выбираем минимальное число самых дорогих доступных полос для покрытия
 * дефицита. Последнюю активную полосу оставляем для продолжения цепочки. */
static inline unsigned md_shed_mask(const uint32_t demand[8], unsigned eligible, uint32_t deficit) {
    unsigned mask = 0;
    while (deficit && (eligible & (eligible-1))) {
        unsigned best = 0;
        uint32_t bytes = 0;
        for (unsigned i = 0; i < 8; i++) {
            if ((eligible & (1u<<i)) && demand[i] > bytes) {
                best = 1u<<i;
                bytes = demand[i];
            }
        }
        if (!best) break;
        mask |= best;
        eligible &= ~best;
        if (bytes >= deficit) break;
        deficit -= bytes;
    }
    return mask;
}
#endif
