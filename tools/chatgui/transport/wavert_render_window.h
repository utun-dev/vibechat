/* Циклический WaveRT, позиции в стереокадрах при 48 кГц. На Realtek HDA 10EC:0B00 PlayOffset совпадал
 * с аппаратным регистром с точностью до кадра (21 мкс). Но контроллер уже забрал часть звука вперёд:
 * при записи за 31 кадр микрофон поймал 81 импульс из 88, за 32 кадра и дальше — 924 из 924. FIFO драйвера = 32 кадра.
 * Поэтому отсчитываем запас от курсора плюс аппаратный FIFO. Добавляем ещё 48 кадров на задержку потока Windows.
 * Кольцо вмещает 32 мс, обычно пишем на несколько мс вперёд. Перед копированием снова проверяем курсор.
 * В пяти прогонах по 14 с на этом Realtek диспетчер опаздывал к таймеру максимум на 1,01 мс, потери целого оборота не было.
 * Если поток записи проспит целый оборот, DMA может повторить старый звук. При искусственной паузе 42 мс это записал микрофон.
 * После длинной паузы подтверждаем продвижение двумя свежими замерами. Привязываем часы и очищаем только доступную часть кольца.
 * При проверке через микрофон после пропуска около 27 мс и паузы 42 мс первый распознанный сигнал вернулся
 * к прежнему времени с отклонением меньше 1 мс. Просроченные кадры отсчитываем от прежней позиции источника, цель DMA сохраняем.
 * На другом устройстве берём его FIFO и позицию передачи. */
#pragma once
#include <algorithm>
#include <cstdint>
#include "wavert_clock.h"

class WaveRtRenderWindow {
public:
    static constexpr unsigned quantum = 48, guard = 48, minimum = 96, maximum = 576, requestedRing = 1536;
    static constexpr unsigned zeroGuard = 96, agreement = 8, lowReserve = 24;
    static constexpr int64_t pollBudgetUs = 500, accessBudgetUs = 350;
    enum class Position { Valid, Invalid, Ambiguous, Reanchored, Late };
    struct Range { uint64_t first, end; }; // Полуоткрытый диапазон абсолютных позиций. end == first означает пустой диапазон.
    struct Sample { int64_t at; unsigned play, transfer; bool valid; }; // at — середина запроса драйверу.
    using Samples = std::array<Sample, 3>;
    explicit WaveRtRenderWindow(unsigned target = minimum) : m_target(std::clamp(target, minimum, maximum)) { m_clock.reset(1); }

    Position observe(const Samples& samples, unsigned ring, unsigned fifo, int64_t began, int64_t ended) {
        if (ended < began || ended - began >= pollBudgetUs) return Position::Late;
        if (m_at && began < m_at) return Position::Invalid;
        const bool stale = m_at && ended - m_at >= int64_t(ring - quantum) * 1000 / 48;
        const auto first = std::find_if(samples.begin(), samples.end(), [](const Sample& s) { return s.valid; });
        if (first == samples.end()) return Position::Invalid;
        const auto at = std::find_if(samples.rbegin(), samples.rend(), [](const Sample& s) { return s.valid; })->at;
        struct Point { int64_t play, projected, dma, lead; };
        std::array<Point, 3> points{};
        unsigned count = 0;
        for (const auto& sample : samples) if (sample.valid) {
            const auto reference = m_at ? m_rawPlay + frames(sample.at - m_at) : first->play + frames(sample.at - first->at);
            const auto play = sample.play + int64_t(ring) * std::llround(double(reference - sample.play) / ring);
            const unsigned lead = std::max(fifo, (sample.transfer + ring - sample.play) % ring);
            if (lead >= ring / 2 || (m_at && !stale && (play < m_rawPlay - agreement || std::abs(play - reference) > 2 * quantum))) continue;
            points[count++] = {play, play + frames(at - sample.at), play + lead, lead};
        }
        // Берём все согласованные точки либо ближайшую согласованную пару. Позиции уже на одной шкале времени.
        unsigned pair[2]{}, matches = 0;
        int64_t best = 2 * agreement + 1;
        for (unsigned i = 0; i < count; ++i) for (unsigned j = i + 1; j < count; ++j) {
            const auto playDiff = std::abs(points[i].projected - points[j].projected);
            const auto leadDiff = std::abs(points[i].lead - points[j].lead);
            if (playDiff > agreement || leadDiff > agreement) continue;
            ++matches;
            if (playDiff + leadDiff <= best) { best = playDiff + leadDiff; pair[0] = i; pair[1] = j; }
        }
        if (!matches) return Position::Invalid;
        if (matches != 3) { points = {points[pair[0]], points[pair[1]], {}}; count = 2; }

        auto oldest = points[0].play, latestDma = points[0].dma, lead = points[0].lead;
        std::array<int64_t, 3> projected{};
        for (unsigned i = 0; i < count; ++i) {
            oldest = std::min(oldest, points[i].play);
            latestDma = std::max(latestDma, points[i].dma);
            lead = std::max(lead, points[i].lead);
            projected[i] = points[i].projected;
        }
        std::sort(projected.begin(), projected.begin() + count);
        const auto phase = count == 3 ? projected[1] : (projected[0] + projected[1]) / 2;
        if (stale) {
            const auto dt = at - m_probeAt;
            const bool moving = m_probeAt && dt > 0 && dt < int64_t(ring / 2) * 1000 / 48 &&
                phase > m_probePlay && std::abs(phase - m_probePlay - frames(dt)) <= agreement;
            m_probeAt = at; m_probePlay = phase;
            if (!moving) return Position::Ambiguous;
            m_clock.reset(1);
        }
        m_probeAt = 0;
        // Первая пачка может пересечь ноль кольца. Выбираем неотрицательное абсолютное начало.
        const unsigned origin = !m_at && oldest < 0 ? ring : 0;
        if (!m_at) m_clearCursor = uint64_t(oldest + origin) + ring; // Перед RUN всё кольцо заполнено нулями.
        m_play = std::max(m_play, uint64_t(std::max<int64_t>(0, oldest + origin)));
        m_safe = std::max(m_safe, uint64_t(latestDma + origin + guard));
        m_rawPlay = std::max(m_rawPlay, phase + origin);
        m_lead = (unsigned)lead;
        m_at = at;
        m_clock.observe(m_rawPlay, at);
        return stale ? Position::Reanchored : Position::Valid;
    }

    uint64_t play() const { return m_play; }

    uint64_t safe() const { return m_safe; }

    int64_t positionError() const { return std::llround(estimate(m_at) - m_rawPlay); }

    int64_t timeAt(uint64_t frame) const {
        return m_at + std::llround((double(frame) - estimate(m_at)) * m_clock.period());
    }

    uint64_t end() const { return m_end; }

    uint64_t start() const { return std::max(m_end, m_safe); }

    uint64_t goal(unsigned ring) const {
        const auto base = predictedSafe(m_at);
        return std::min(base + m_target, m_play + ring - zeroGuard);
    }

    // После RUN кольцо уже заполнено нулями. Оставляем место под готовые кванты в конце рабочего запаса.
    // Это даёт feeder время проснуться после перезапуска и сохраняет PTS первого доступного PCM.
    void prime(unsigned ring, unsigned ready) {
        const auto target = goal(ring);
        const auto room = std::min<uint64_t>(target - m_safe, std::max(quantum, ready / quantum * quantum));
        m_end = target - room;
    }

    bool canWait(uint64_t next, unsigned ready, int64_t now) const { return ready < quantum && next > predictedSafe(now) + quantum; }

    // Перед записью сверяем начало кванта с текущим DMA. В guard заложены до 350 мкс на подготовку.
    // Остаток guard защищает саму запись. Долгое чтение позиции или вытеснение требует новой пачки наблюдений.
    // Возвращает срок окончания записи в мкс на монотонных часах, 0 — запись уже небезопасна.
    int64_t writeDeadline(uint64_t first, unsigned play, unsigned transfer, unsigned ring, unsigned fifo, int64_t before, int64_t now) const {
        if (!m_at || before < m_at || now < before || now - m_at >= accessBudgetUs || first < m_safe) return 0;
        const auto reference = m_rawPlay + frames(before - m_at);
        const auto current = play + int64_t(ring) * std::llround(double(reference - play) / ring);
        const unsigned lead = std::max(fifo, (transfer + ring - play) % ring);
        if (lead >= ring / 2 || current < reference - agreement || current > m_rawPlay + frames(now - m_at) + agreement) return 0;
        constexpr unsigned copyGuard = guard - (accessBudgetUs * 48 + 999) / 1000;
        const auto dma = current + lead + ((now - before) * 48 + 999) / 1000;
        const auto left = int64_t(first) - std::max<int64_t>(dma, int64_t(std::ceil(estimate(now))) + m_lead);
        return left >= copyGuard ? now + left * 1000 / 48 : 0;
    }

    int64_t reserve(int64_t now) const { return (int64_t)m_end - (int64_t)predictedSafe(now); }

    uint64_t clearCursor() const { return m_clearCursor; } // Конец предыдущей очистки, для диагностики пропущенного участка.

    Range clearRange(unsigned ring) const {
        // От предыдущей очистки до курсора чтения на следующем обороте, с отступом 2 мс.
        const auto first = std::max(m_clearCursor, start());
        return {first, std::max(first, m_play + ring - zeroGuard)};
    }

    void cleared(uint64_t to) { m_clearCursor = to; } // Только после записи нулей.

    void committed(uint64_t to) { m_end = to; }

    // Меняем только нижнюю границу, сохраняя добавленный автоматикой запас.
    void setMinimum(unsigned frames) {
        frames = std::clamp(frames, minimum, maximum);
        m_target = std::min(maximum, frames + m_target - m_floor);
        m_floor = frames;
    }
    unsigned target() const { return m_target; }

    void tune(int64_t now, bool ready) {
        const auto ahead = reserve(now);
        if (ahead < 0) { m_stableSince = now; return; } // Разовый пропуск не меняет рабочую задержку.
        if (m_end && ready && ahead < lowReserve) {
            const auto extra = (uint64_t)(quantum - ahead);
            m_target = (unsigned)std::min<uint64_t>(maximum, m_target + (extra + quantum - 1) / quantum * quantum);
            m_stableSince = now;
        } else if (!m_stableSince) {
            m_stableSince = now;
        } else if (now - m_stableSince >= 300000000) {
            m_target = std::max(m_floor, m_target - quantum);
            m_stableSince = now;
        }
    }
private:
    static int64_t frames(int64_t us) { return std::llround(us * 0.048); }

    double estimate(int64_t at) const {
        const auto nominal = m_rawPlay + frames(at - m_at);
        if (!m_clock.ready()) return nominal;
        return std::clamp(m_clock.position(at), double(std::max<int64_t>(0, nominal - agreement)), double(nominal + agreement));
    }

    uint64_t predictedSafe(int64_t at) const { return std::max(m_safe, uint64_t(std::ceil(estimate(at)) + m_lead + guard)); }
    WaveRtClock m_clock;
    uint64_t m_play = 0, m_safe = 0, m_end = 0, m_clearCursor = 0;
    int64_t m_rawPlay = 0, m_at = 0, m_stableSince = 0, m_probeAt = 0, m_probePlay = 0;
    unsigned m_floor = minimum, m_target, m_lead = 0;
};
