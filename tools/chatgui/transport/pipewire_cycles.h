/* Хронология циклов общего захвата 48 кГц. Один экземпляр на поток чтения.
 * Сопоставляем метки самих буферов, а не время пробуждения. После join проверяем
 * largerPeriod для следующего открытия того же источника с тем же числом каналов. */
#pragma once
#include <cstdint>

class PipeWireCycles {
public:
    struct Sample {
        int64_t delta = 0; // Отклонение от ожидаемого начала, мкс.
        bool forward = false, backward = false; // Скачок более половины цикла.
        bool confirmed = false; // Предыдущий скачок вперёд остался после следующего цикла.
    };

    // cycleUs — pw_buffer.time в мкс, 0 при отсутствии метки. broken исключает сбой нашего чтения.
    Sample observe(int64_t cycleUs, unsigned frames, bool broken = false) {
        const auto period = int64_t(frames) * 1000000 / 48000;
        const bool valid = cycleUs && expected && previous == frames && !broken;
        const auto delta = valid ? cycleUs - expected : 0;
        Sample sample{delta, delta > period / 2, delta < -period / 2,
                      valid && pending && pending + delta >= period * 3 / 4};
        if (sample.confirmed && frames <= 64) ++skips;
        pending = delta >= period * 3 / 4 ? delta : 0;
        expected = cycleUs ? cycleUs + period : 0;
        previous = frames;
        return sample;
    }

    bool largerPeriod() const { return skips >= 2; } // Единичное опоздание не меняет профиль.
private:
    int64_t expected = 0, pending = 0; // Следующий цикл и проверяемый скачок вперёд.
    unsigned previous = 0, skips = 0; // Последний размер и повторяемость на малом кванте.
};
