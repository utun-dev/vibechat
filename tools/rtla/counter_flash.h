/* Таймеры подсветки трёх счётчиков одного источника. Вызывается только в UI, с монотонным временем. */
#pragma once

#include <array>
#include <chrono>
#include <cstdint>

namespace rtla {

class CounterFlash {
public:
    using Clock = std::chrono::steady_clock;
    using Values = std::array<uint32_t, 3>;

    // Новая сессия начинает наблюдение без подсветки. После ручного сброса подсвечиваются только события, уже накопленные после него.
    void update(uint32_t session, uint32_t counterReset, Values current, Clock::time_point now) {
        if (session != lastSession) until = {};
        else {
            if (counterReset != lastReset) { until = {}; previous = {}; }
            for (unsigned i = 0; i < previous.size(); ++i)
                if (current[i] != previous[i]) until[i] = now + std::chrono::milliseconds(500);
        }
        lastSession = session; lastReset = counterReset; previous = current;
    }

    bool lit(unsigned column, Clock::time_point now) const { return now < until[column]; }

private:
    uint32_t lastSession{}, lastReset{};
    Values previous{};
    std::array<Clock::time_point, 3> until{};
};

} // namespace rtla
