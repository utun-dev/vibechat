/* Собирает готовые полосы в порядке входных PTS. Все операции выполняет video worker.
 * Кадр резервируется до первой полосы, затем каждая отданная кодеру полоса помечается в submitted.
 * Очередную готовую полосу можно забрать только с головы. Отменённый остаётся в очереди до получения уже поданных полос. */
#pragma once
#include "live_video_encoder.h"
#include "../../../src/stream/stream_publisher.h"
#include <array>
#include <utility>

class StreamStripeFifo {
public:
    struct Frame {
        uint64_t pts = 0, queuedAt = 0, capturedAt = 0; // PTS и монотонные мкс входа и начала захвата камеры.
        unsigned keys = 0, submitted = 0, ready = 0; // Маски запрошенных KEY, входов кодера и готовых полос.
        unsigned next = 0; // Следующая полоса для publisher; младшие индексы уже приняты.
        uint64_t publishedBytes = 0; // Суммарный размер принятых полос данного PTS.
        unsigned prefix = 0; // При обрыве USB публикуются только уже поданные полосы, включая запоздавшие результаты.
        bool discarded = false; // Готовые данные не публикуются, ожидаемые результаты всё ещё учитываются.
        std::array<LiveEncodedFrame, STREAM_MEDIA_STRIPES_MAX> units;
        std::array<stream_latency_source, STREAM_MEDIA_STRIPES_MAX> timing{};
    };
    enum class Output { Accepted, UnknownPts, Unsubmitted, Duplicate, WrongKey };

    /* Резервирует кадр. nullptr означает, что весь новый кадр следует пропустить до подачи полос. */
    Frame* append(uint64_t pts, uint64_t queuedAt, uint64_t capturedAt, unsigned keys) {
        if (m_count == m_frames.size()) return nullptr;
        auto& frame = at(m_count++);
        frame = {}; frame.pts = pts; frame.queuedAt = queuedAt; frame.capturedAt = capturedAt; frame.keys = keys;
        return &frame;
    }

    /* Возвращает кадр с данным PTS либо nullptr. Указатель действителен до удаления кадра. */
    Frame* find(uint64_t pts) {
        for (unsigned i = 0; i < m_count; ++i) if (at(i).pts == pts) return &at(i);
        return nullptr;
    }

    /* Принимает результат кодера для полосы index. Причину нештатного выхода логирует вызывающий. */
    Output store(unsigned index, LiveEncodedFrame&& unit, uint64_t encodedAt) {
        auto* frame = find(unit.pts);
        if (!frame) return Output::UnknownPts;
        const unsigned bit = 1u << index;
        if (!(frame->submitted & bit)) return Output::Unsubmitted;
        if (frame->ready & bit) return Output::Duplicate;
        if (unit.key != bool(frame->keys & bit)) return Output::WrongKey;
        frame->ready |= bit;
        frame->timing[index].encoded = encodedAt;
        if (!frame->discarded) frame->units[index] = std::move(unit);
        return Output::Accepted;
    }

    /* Отменяет накопленные кадры при потере полосы. Новыми входами после отмены должен начинаться полный KEY. */
    void discard() {
        for (unsigned i = 0; i < m_count; ++i) { at(i).discarded = true; at(i).units = {}; }
    }

    /* Голова доступна при готовности следующей полосы либо по завершении drain отменённого кадра. */
    Frame* publishable() {
        if (!m_count) return nullptr;
        auto& frame = at(0);
        if (frame.prefix && frame.next == frame.prefix) return &frame;
        const bool available = frame.discarded ? frame.ready == frame.submitted : (frame.ready & (1u << frame.next)) != 0;
        return available ? &frame : nullptr;
    }
    bool hasKey(unsigned all) const {
        for (unsigned i = 0; i < m_count; ++i) if (!at(i).discarded && !at(i).prefix && at(i).keys == all) return true;
        return false;
    }
    const Frame* front() const { return m_count ? &at(0) : nullptr; }
    unsigned size() const { return m_count; }

    /* Удаляет голову после получения всех нужных результатов. */
    void pop() { at(0) = {}; m_head = (m_head + 1) % m_frames.size(); --m_count; }

private:
    Frame& at(unsigned offset) { return m_frames[(m_head + offset) % m_frames.size()]; }
    const Frame& at(unsigned offset) const { return m_frames[(m_head + offset) % m_frames.size()]; }
    std::array<Frame, LiveVideoEncoder::AsyncStripeFrames> m_frames{};
    unsigned m_head = 0, m_count = 0;
};
