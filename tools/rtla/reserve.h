/* Регулятор одного потока. Наблюдается остаток готового PCM после выдачи DAW.
 * 100 завершённых интервалов по 20 мс, текущий интервал ведётся отдельно. Время монотонное в мкс. */
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>

namespace rtla {

class Reserve {
public:
    static constexpr int64_t interval = 20000;
    static constexpr unsigned window = 100;

    void configure(double floorMs, double capMs) {
        m_floor = floorMs; m_cap = capMs; m_margin = 0;
        m_lastLate = m_lastRaise = m_lastDecay = -1;
        interrupt();
    }

    // Учитываем только полученный PCM, время которого DAW уже закрыла. Один всплеск не увеличивает запас за каждый пакет.
    void late(int64_t now, double framesMs) {
        m_lastLate = now;
        if (m_lastRaise >= 0 && now - m_lastRaise < 100000) return;
        m_lastRaise = now;
        m_margin = std::min(m_cap - m_floor, m_margin + std::clamp(framesMs, 0.5, 2.0));
    }

    // Ошибка помечает один интервал для оценки дрейфа. Реальный underrun также записывает ноль для защиты от догона.
    void observe(int64_t now, double depthMs, bool playing, bool damaged = false, bool starved = false) {
        if (!playing) { interrupt(); return; }
        const auto period = now / interval;
        const double observed = starved ? 0.0 : depthMs;
        if (starved || (depthMs <= target() && m_speed > 1.0 + m_drift)) m_speed = 1.0 + m_drift;
        if (damaged || starved) m_lastDisturb = period;
        if (m_period == period) {
            m_current.minimum = std::min(m_current.minimum, observed);
            m_current.damaged |= damaged || starved;
            return;
        }
        if (m_period >= 0) m_history[unsigned(m_period % window)] = m_current;
        else m_first = period;
        m_period = period;
        m_current = {period, observed, damaged || starved};
        if (m_margin > 0 && now - m_lastLate >= window * interval && (m_lastDecay < 0 || now - m_lastDecay >= 500000)) {
            m_margin = std::max(0.0, m_margin - 0.5);
            m_lastDecay = now;
        }

        const auto infinity = std::numeric_limits<double>::infinity();
        double low[4] = {infinity, infinity, infinity, infinity};
        double minimum = observed, recent = observed;
        unsigned samples = 0;
        for (const auto& b : m_history) {
            if (b.period < 0 || b.period >= period || b.period < period - window) continue;
            ++samples;
            minimum = std::min(minimum, b.minimum);
            if (period - b.period <= 5) recent = std::min(recent, b.minimum);
            if (!b.damaged) {
                auto& q = low[(b.period - (period - window)) / (window / 4)];
                q = std::min(q, b.minimum);
            }
        }
        const bool observedWindow = samples >= window - 2 && period - m_first >= window;
        m_minimum = observedWindow ? minimum : -1;
        // Не выдаём намеренное изменение скорости или сетевую паузу за дрейф аудиочасов.
        if (observedWindow && period - std::max({m_lastSteer, m_lastDisturb, m_lastDrift}) >= int64_t(window) &&
            m_minimum <= m_floor + 3.0 && std::all_of(low, low + 4, [](double v) { return std::isfinite(v); })) {
            const double slope = low[3] - low[0];
            const bool falling = low[0] > low[1] && low[1] > low[2] && low[2] > low[3] && slope < -0.12;
            const bool rising = low[0] < low[1] && low[1] < low[2] && low[2] < low[3] && slope > 0.12;
            if (falling || rising) {
                m_drift = std::clamp(m_drift + std::clamp(slope / 3000.0, -0.00015, 0.00015), -0.005, 0.005);
                m_lastDrift = period;
            }
        }
        const double excess = observedWindow ? std::max(0.0, minimum - target() - 0.5) : 0.0;
        // Пакетный PCM даёт ступеньки, а не гладкий тренд. Защищаем устойчиво низкий запас даже на плоском участке между ступеньками.
        const bool stable = observedWindow && period - m_lastDisturb >= window;
        const double refill = m_margin > 0 ? std::max(0.0, target() - recent) : 0.0;
        const double lowGuard = stable ? std::max(0.0, m_floor - recent - 0.25) : 0.0;
        const double fill = std::max(refill, lowGuard);
        const double steer = excess > 0 ? excess * 0.002 : -std::min(0.003, fill * 0.001);
        const double goal = std::clamp(1.0 + m_drift + steer, 0.995, 1.01);
        m_speed += std::clamp(goal - m_speed, -0.002, 0.0005);
        if (std::abs(steer) > 0.00001) m_lastSteer = period;
    }

    void interrupt() {
        if (m_period >= 0) for (auto& b : m_history) b.period = -1;
        m_period = -1; m_first = -1; m_minimum = -1; m_speed = 1.0 + m_drift;
    }
    double speed() const { return m_speed; }
    double minimum() const { return m_minimum; } // Отрицательное значение пока история неполная.
    double target() const { return m_floor + m_margin; }

private:
    struct Bucket { int64_t period = -1; double minimum{}; bool damaged{}; };
    std::array<Bucket, window> m_history{};
    Bucket m_current;
    int64_t m_period = -1, m_first = -1, m_lastSteer = -100, m_lastDrift = -100, m_lastDisturb = -100;
    int64_t m_lastLate = -1, m_lastRaise = -1, m_lastDecay = -1;
    double m_speed = 1.0, m_drift{}, m_minimum = -1, m_floor = 10, m_cap = 100, m_margin{};
};

} // namespace rtla
