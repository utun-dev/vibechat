/* Учёт речевых интервалов одной публикации по монотонным часам. Producer добавляет пересечённые
 * интервалы и отмечает состояние на курсоре. GUI читает снимок за пять секунд, включая границу окна. */
#pragma once
#include "stream_playback_audio.h"
#include <algorithm>
#include <deque>
#include <mutex>

class StreamSpeechHistory {
public:
    // Интервалы в микросекундах поступают в порядке воспроизведения. Пересечения считаются один раз.
    void add(uint64_t first, uint64_t end) {
        if (end <= first) return;
        std::lock_guard<std::mutex> guard(lock);
        const auto cutoff = end > window ? end - window : 0;
        while (!spans.empty() && spans.front().end <= cutoff) spans.pop_front();
        if (!spans.empty() && first <= spans.back().end) spans.back().end = std::max(spans.back().end, end);
        else spans.push_back({first, end});
    }

    // Активный курсор устаревает через 100 мс при остановке PCM.
    void cursor(uint64_t now, bool active) {
        std::lock_guard<std::mutex> guard(lock);
        until = active ? now + 100000 : 0;
        if (active) lastCursor = now;
    }

    stream_speech_activity snapshot(uint64_t now) const {
        std::lock_guard<std::mutex> guard(lock);
        const auto cutoff = now > window ? now - window : 0;
        stream_speech_activity result{lastCursor, 0, now < until};
        if (!spans.empty()) result.last_us = std::max(result.last_us, spans.back().end);
        for (auto it = spans.rbegin(); it != spans.rend() && it->end > cutoff; ++it) {
            const auto first = std::max(it->first, cutoff), end = std::min(it->end, now);
            if (end > first) result.duration_us += end - first;
        }
        return result;
    }

    void reset() {
        std::lock_guard<std::mutex> guard(lock);
        spans.clear(); until = lastCursor = 0;
    }
private:
    struct Span { uint64_t first, end; }; // Непересекающиеся интервалы речи в микросекундах.
    static constexpr uint64_t window = 5000000;
    mutable std::mutex lock;
    std::deque<Span> spans;
    uint64_t until = 0, lastCursor = 0;
};
