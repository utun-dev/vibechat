/* Общая шкала Low Latency. Каждый трек передаёт собственный избыток запаса в мкс. */
#pragma once

#include <cstdint>

namespace stream_catchup {
constexpr int normal = 1000, small_tempo = 1200, maximum = 1600;
constexpr int64_t small_us = 30000, full_us = 150000, recovery_us = 500000;

/* Выбирает темп в тысячных долях от 1× по избытку над целью и недавней просадке. */
constexpr int tempo(int64_t excess_us, bool recently_low = false) {
    if (excess_us <= 0 || (recently_low && excess_us <= small_us)) return normal;
    if (excess_us <= small_us) return small_tempo;
    if (excess_us >= full_us) return maximum;
    return small_tempo + int((excess_us - small_us) * (maximum - small_tempo) / (full_us - small_us));
}

/* Неизвестный возраст (-1) не считается измеренной просадкой. */
constexpr bool recently_low(int64_t age_us) { return age_us >= 0 && age_us < recovery_us; }

struct FloorHistory {
    /* Измеренный избыток может быть отрицательным. Не вызывать для неизвестной границы или позиции. */
    void observe(int64_t now, int64_t excess_us) { if (excess_us <= 0) last = now; }

    int64_t age(int64_t now) const { return last < 0 ? -1 : now - last; }

private:
    int64_t last = -1; // Последнее измерение у цели или ниже.
};
}
