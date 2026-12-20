/* Общее расписание KEY для независимых энкодеров. Перед кадром получить keys по PTS.
 * Вызвать submitted при передаче KEY энкодеру. Непереданный KEY не меняет фазу. */
#pragma once
#include <cstdint>

class StreamKeySchedule {
public:
    static constexpr int64_t PeriodUs = 1000000; // Оборот всех полос, для обычного видео одна полоса.
    void restart() { next = 0; } // Старт нового комплекта энкодеров требует полного KEY.
    // Маска KEY для PTS в мкс. count — от 1 до 4, полосы пронумерованы с нуля сверху вниз.
    unsigned keys(uint64_t pts, unsigned count) const {
        if (!next) return (1u << count) - 1;
        return pts >= next ? 1u << stripe : 0;
    }
    // Отсчитываем интервал от фактического KEY. При задержке не пытаемся догнать старое расписание.
    void submitted(uint64_t pts, unsigned count, unsigned mask) {
        if (!mask) return;
        stripe = mask == (1u << count) - 1 ? 0 : (stripe + 1) % count;
        next = pts + PeriodUs / count;
    }
private:
    uint64_t next = 0; // Ближайший допустимый PTS планового KEY, 0 — требуется полный KEY.
    unsigned stripe = 0; // Полоса следующего планового KEY.
};
