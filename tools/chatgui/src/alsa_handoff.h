/* GUI: ограниченные неблокирующие повторы при передаче PCM от PulseAudio/PipeWire
 * к прямому ALSA. Вызывающий сам планирует следующую попытку и обрабатывает итог. */
#pragma once
#include <algorithm>
#include <chrono>
#include <cstdint>

class AlsaHandoff {
public:
    static constexpr int TimeoutMs = 6000; // WirePlumber по умолчанию удерживает неиспользуемый PCM 5 секунд.
    static constexpr int IntervalMs = 400;

    static int64_t nowMs() {
        return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    void begin(int64_t startedAt) { m_startedAt = startedAt; m_retryAt = 0; } // 0 отключает повторы.

    bool waiting() const { return m_retryAt != 0; } // Уже встретили EBUSY и ещё не получили итог.

    bool ready() const { return nowMs() >= m_retryAt; }

    int delayMs() const { return int(std::max<int64_t>(1, m_retryAt - nowMs())); }

    int64_t elapsedMs() const { return nowMs() - m_startedAt; } // Только при waiting().

    bool deferBusy() {
        const auto now = nowMs();
        if (!m_startedAt || now >= m_startedAt + TimeoutMs) return false;
        m_retryAt = std::min(now + IntervalMs, m_startedAt + TimeoutMs);
        return true;
    }

private:
    int64_t m_startedAt = 0, m_retryAt = 0; // Монотонные мс: закрытие системных потоков и ближайший повтор.
};
