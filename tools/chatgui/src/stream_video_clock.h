#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include "../../../src/stream/stream_catchup.h"

// Отклонения готовности RGB от срока PTS в мкс. После переноса все отсчёты относятся к новому графику.
struct StreamVideoLag {
    static constexpr int64_t limit = 15000;
    static constexpr bool enabled(int64_t target) { return target < 20000; }

    std::array<int64_t, 4> samples{}; // От старого к новому, до заполнения нули слева.
    unsigned count = 0;
    uint64_t lastFrame = 0; // Пропуск кадра разрывает окно.

    // Один вызов на принятую подачу. Возвращает перенос графика в мкс, крупный лаг закрывает окно.
    int64_t update(uint64_t frame, int64_t offset) {
        if (offset > limit) { *this = {}; return offset; }
        if (!frame || frame != lastFrame + 1) *this = {};
        lastFrame = frame;
        std::move(samples.begin() + 1, samples.end(), samples.begin());
        samples.back() = offset;
        if (count < samples.size()) ++count;
        if (count < samples.size()) return 0;
        const auto shift = std::max<int64_t>(0, mean());
        for (auto& sample : samples) sample -= shift;
        return shift;
    }

    // Среднее полного окна относительно текущего графика.
    int64_t mean() const { return (samples[0] + samples[1] + samples[2] + samples[3]) / 4; }
};

/* Часы видео Low Latency. Край индекса влияет на темп, но не двигает текущий PTS.
 * Вызовы с монотонным временем в мкс под lock плеера или с подставными часами в тесте. */
class StreamVideoClock {
public:
    static constexpr int normal = stream_catchup::normal, maximum = stream_catchup::maximum;

    int64_t position(int64_t now) const {
        if (held || pts < 0) return pts;
        const auto space = std::numeric_limits<int64_t>::max() - pts;
        const auto advanced = advance(std::max<int64_t>(0, now - at));
        return advanced >= space ? std::numeric_limits<int64_t>::max() : pts + int64_t(advanced);
    }

    int tempo(int64_t now) const { return held ? normal : stream_catchup::tempo(excess(position(now)), stream_catchup::recently_low(history.age(now))); }

    int64_t reserve(int64_t now) const { return pts < 0 || edge < 0 ? -1 : std::max<int64_t>(0, edge - position(now)); }

    int64_t floorAge(int64_t now) const {
        return pts >= 0 && edge >= 0 && excess(position(now)) <= 0 ? 0 : history.age(now);
    }

    bool waiting() const { return held; }

    /* Изменить край/порог без скачка и сохранить просадку до прихода новой пачки. */
    void observe(int64_t now, int64_t ready, int64_t target, int64_t holdUs = 0) {
        const auto current = position(now);
        if (edge == ready && threshold == target + holdUs && (current < 0 || edge < 0 || excess(current) > 0)) return;
        // Защита по гистограмме не отменяет недавнюю просадку. Сбрасываем историю при ручной настройке.
        if (manual != target) history = {};
        else remember(now, current);
        pts = current; at = std::max(at, now); edge = ready; manual = target; threshold = target + holdUs;
        remember(now, pts);
    }

    void hold(int64_t now, int64_t position) {
        remember(now, this->position(now));
        pts = position; at = now; held = true;
        remember(now, pts);
    }

    void start(int64_t now, int64_t firstPts) {
        remember(now, position(now));
        pts = firstPts; at = now; held = false;
        remember(now, pts);
    }

    // После нехватки RGB продолжаем исходные часы, сохраняя свежий край и историю запаса.
    // При коррекции срок текущего PTS может оказаться впереди now. observe не должен поглотить этот остаток.
    void accept(int64_t now, const StreamVideoClock& original, int64_t framePts, int64_t deadline, int64_t shift) {
        if (!shift && !held) return;
        const auto due = deadline + shift;
        const auto space = std::numeric_limits<int64_t>::max() - framePts;
        const auto current = shift ? framePts + std::clamp<int64_t>(now - due, 0, space) : original.position(now);
        start(now, current);
        if (shift && due > now) at = due;
    }

    /* Время до PTS с учётом будущего снижения темпа на текущем крае. */
    int64_t delay(int64_t now, int64_t nextPts) const { return std::max<int64_t>(0, deadlineOffset(now, nextPts)); }

    /* Отрицательное значение означает, что дедлайн уже прошёл. */
    int64_t deadlineOffset(int64_t now, int64_t nextPts) const {
        if (pts < 0) return 0;
        const auto delta = nextPts - pts;
        const auto elapsed = now - at;
        if (delta <= 0) return delta - elapsed;
        const long double duration = held ? delta : travelTime(delta);
        return int64_t(std::min<long double>(delta, std::ceil(duration))) - elapsed;
    }

    /* Минимальный интервал между подачами кадров даже после опоздания таймера. */
    static int64_t submitDelay(int64_t now, int64_t lastAt, int64_t periodUs) {
        return std::max<int64_t>(0, wallUs(periodUs, maximum) - std::max<int64_t>(0, now - lastAt));
    }

    /* Low Glitches: аудиочасы могут поменяться на следующем callback. Таймер лишь будит, разрешение даёт чтение PTS. */
    static int64_t sharedDelay(int64_t position, int64_t nextPts, int tempo) {
        return nextPts <= position ? 0 : wallUs(std::min<int64_t>(nextPts - position, 5000), std::max(normal, tempo));
    }

private:
    int64_t pts = -1, at = 0, edge = -1, manual = 0, threshold = 0;
    stream_catchup::FloorHistory history;
    bool held = true;

    static int64_t wallUs(int64_t delta, int tempo) {
        return delta / tempo * normal + (delta % tempo * normal + tempo - 1) / tempo;
    }

    int64_t excess(int64_t position) const { return pts < 0 || edge <= position ? 0 : edge - position - threshold; }

    void remember(int64_t now, int64_t position) { if (position >= 0 && edge >= 0) history.observe(now, excess(position)); }

    int64_t cooldown() const {
        const auto age = history.age(at);
        return stream_catchup::recently_low(age) ? stream_catchup::recovery_us - age : 0;
    }

    static constexpr long double smallLimit = stream_catchup::small_us, fullLimit = stream_catchup::full_us;
    static constexpr long double moderate = (long double)stream_catchup::small_tempo / normal, fast = (long double)maximum / normal;
    static constexpr long double scale = (fullLimit - smallLimit) / (fast - moderate);

    // Время до исчерпания избытка при закрытом или открытом допуске к малому догону.
    // На наклонном участке скорость зависит от оставшегося PTS, интеграл даёт логарифм.
    static long double wallToFloor(long double e, bool blocked) {
        const auto low = (blocked ? 1 : moderate);
        if (e <= smallLimit) return e / low;
        return smallLimit / low + scale * std::log1p((std::min(e, fullLimit) - smallLimit) / (scale * moderate))
            + std::max<long double>(0, e - fullLimit) / fast;
    }

    static long double excessForWall(long double wall, bool blocked) {
        const auto low = (blocked ? 1 : moderate);
        const auto toFull = wallToFloor(fullLimit, blocked);
        if (wall >= toFull) return fullLimit + (wall - toFull) * fast;
        if (wall <= smallLimit / low) return wall * low;
        return smallLimit + (scale * moderate) * std::expm1((wall - smallLimit / low) / scale);
    }

    static long double advanceFor(long double e, long double elapsed, bool blocked) {
        if (elapsed <= 0 || e <= 0) return elapsed;
        if (e >= fullLimit && elapsed <= (e - fullLimit) / fast) return elapsed * fast;
        if (e <= smallLimit && elapsed <= wallToFloor(e, blocked)) return elapsed * (blocked ? 1 : moderate);
        const auto wall = wallToFloor(e, blocked);
        return elapsed >= wall ? e + elapsed - wall : e - excessForWall(wall - elapsed, blocked);
    }

    static long double timeFor(long double e, long double distance, bool blocked) {
        if (e >= fullLimit && distance <= e - fullLimit) return distance / fast;
        if (e <= smallLimit && distance <= e) return distance / (blocked ? 1 : moderate);
        return wallToFloor(e, blocked) - wallToFloor(std::max<long double>(0, e - distance), blocked)
            + std::max<long double>(0, distance - e);
    }

    long double advance(int64_t elapsed) const {
        const auto e = std::max<int64_t>(0, excess(pts));
        const auto blocked = std::min(elapsed, cooldown());
        const auto first = advanceFor(e, blocked, true);
        return first + advanceFor(e - first, elapsed - blocked, false);
    }

    long double travelTime(int64_t distance) const {
        const auto e = std::max<int64_t>(0, excess(pts));
        const auto blocked = cooldown();
        if (!blocked || distance <= e - smallLimit) return timeFor(e, distance, false);
        const auto first = advanceFor(e, blocked, true);
        return distance <= first ? timeFor(e, distance, true)
            : blocked + timeFor(std::max<long double>(0, e - first), distance - first, false);
    }
};
