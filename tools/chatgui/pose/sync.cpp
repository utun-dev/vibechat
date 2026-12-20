#include "sync.h"
#include <algorithm>
#include <cstdlib>

namespace Pose {
Frame SourceClock::stamp(qint64 pts, const stream_latency_wire& w, qint64 ready, qint64 utc, qint64 pathUs) {
    Frame frame;
    if (pts < 0 || pts <= last || pts > INT64_MAX/4 || ready <= 0 || ready > INT64_MAX/4) return frame;
    const bool captured = w.present && w.capture != STREAM_LATENCY_NO_CAPTURE;
    const qint64 source = w.present ? qint64(w.wait) + w.process + w.pack + (captured ? w.capture : 0) : 0;
    const bool timed = w.present && w.packed_unix && utc >= qint64(w.packed_unix)
        && utc - qint64(w.packed_unix) <= STREAM_LATENCY_LIMIT_US;
    const qint64 transit = timed ? utc - qint64(w.packed_unix) : pathUs;
    // Время доставки меняется от кадра к кадру, но это не меняет момент съёмки на шкале PTS.
    const qint64 age = source + (timed ? transit : std::max<qint64>(0, pathUs));
    if (last < 0) origin = ready - pts - age;
    if (timed && captured) {
        const auto candidate = ready - pts - age;
        if (!exact || std::abs(candidate - origin) > 5000) origin = candidate;
        else origin += (candidate - origin) / 8;
        exact = true;
        anchor = pts;
    } else {
        if (anchor >= 0 && pts - anchor > 2000000) exact = false;
        // PTS сохраняет непрерывную шкалу съёмки и при нестабильном RTT.
        if (!exact && transit >= 0) origin = std::min(origin, ready - pts - age);
    }
    last = pts;
    frame.time = std::min(ready,origin + pts);
    frame.estimated = !timed || !captured;
    frame.delivery = timed ? transit : std::max(pathUs, ready - frame.time - source);
    return frame;
}

void Sync::update() {
    qint64 best = -1;
    for (const auto& in : inputs) best = std::max(best, in.newest);
    for (auto& in : inputs) {
        if (in.newest < 0) continue;
        in.lag = best - in.newest;
        if (in.lag > 1000LL * spreadMs) {
            in.excluded = true;
            in.recovery = 0;
        }
    }
}

void Sync::push(int index, Frame frame) {
    auto& in = inputs.at(index);
    if (frame.time <= in.newest) { ++in.dropped; return; }
    const auto dt = frame.time - in.newest;
    if (in.newest >= 0 && dt >= 4000 && dt < 100000) in.period = (in.period * 3 + dt) / 4;
    in.newest = frame.time;
    // Обновляем восстановление только по новым кадрам этой камеры. Соседние слоты
    // одного батча приходят по очереди, даже если имеют совершенно одинаковые метки.
    if (in.excluded) {
        qint64 best = in.newest;
        for (const auto& other : inputs) best = std::max(best, other.newest);
        if (best - in.newest > 1000LL * spreadMs) in.recovery = 0;
        else if (++in.recovery >= 3) in.excluded = false;
    }
    auto& q = in.history;
    if (!q.empty() && q.back().size != frame.size) q.clear();
    q.push_back(std::move(frame));
    const auto keep = 1000LL * (spreadMs + in.delayMs) + 2 * in.period;
    while (q.size() > 1 && (q.front().time < in.newest - keep || q.size() > 244)) {
        if (q.front().time > in.used) ++in.dropped;
        q.pop_front();
    }
}

bool Sync::take(qint64 now, Bundle& out) {
    update();
    qint64 target = now;
    bool available = false;
    for (const auto& in : inputs) {
        if (in.excluded || in.history.empty()) continue;
        const auto limit = now - in.delayMs * 1000;
        auto found = std::find_if(in.history.rbegin(), in.history.rend(), [limit](const Frame& f) { return f.time <= limit; });
        if (found == in.history.rend()) return false;
        target = std::min(target, found->time + in.delayMs * 1000);
        available = true;
    }
    if (!available || target <= position) return false;
    out = {};
    bool any = false;
    for (int i = 0; i < Views; ++i) {
        auto& in = inputs[i];
        if (in.excluded || in.history.empty()) continue;
        auto& q = in.history;
        const auto desired = target - in.delayMs * 1000;
        while (q.size() > 1 && q[1].time + in.delayMs * 1000 <= now
               && std::abs(q[1].time - desired) <= std::abs(q.front().time - desired)) {
            if (q.front().time > in.used) ++in.dropped;
            q.pop_front();
        }
        const auto& f = q.front();
        if (f.time <= in.used || std::abs(f.time - desired) > std::min<qint64>(20000, (in.period + 1) / 2)) continue;
        out[i] = f;
        in.used = f.time;
        any = true;
    }
    if (any) position = target;
    return any;
}
}
