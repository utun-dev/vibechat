/* Три слота между захватом камеры и кодировщиком. Все методы вызываются под одним внешним mutex.
 * Кодировщик может забрать первые полосы заполняемого кадра, не освобождая его слот до конца кодирования. */
#pragma once
#include <QImage>
#include <array>
#include <cstdint>
#include <optional>
#include <utility>
#include "../../../src/stream/stream_publisher.h"

class StreamPublishVideoQueue {
public:
    struct Part {
        uint64_t number; // Номер кадра на стороне захвата, не номер в выходном потоке.
        int64_t pts; // PTS относительно начала публикации, мкс.
        uint64_t captured, input; // Монотонные отметки захвата и передачи данной полосы.
        unsigned index; // Номер полосы с нуля, для целого кадра 0.
        bool last, aborted; // Последняя полоса либо уведомление об обрыве захвата; оба завершают владение слотом.
        QImage image; // Пиксели полосы в собственности получателя, пусто только при aborted.
    };
    enum class Offer { Accepted, Replaced, Ignored, Invalid };

    // Replaced означает, что свежий полный кадр заменил ещё не начатый. Полосы уже кодируемого кадра не меняем.
    Offer append(uint64_t number, int64_t pts, uint64_t captured, unsigned count, unsigned index, QImage image, uint64_t input) {
        if (!number || !count || count > STREAM_MEDIA_STRIPES_MAX || index >= count || image.isNull()) return Offer::Invalid;
        if (!index) {
            if (m_filling >= 0) return Offer::Invalid;
            m_filling = allocate();
            if (m_filling < 0) return Offer::Invalid; // Два других слота могут быть заняты кодером и готовым кадром.
            auto& frame = m_slots[m_filling];
            frame.number = number; frame.pts = pts; frame.captured = captured; frame.count = count;
        }
        if (m_filling < 0) return Offer::Ignored; // Сброс поколения или кадр уже целиком снят с очереди.
        auto& frame = m_slots[m_filling];
        if (frame.number != number || frame.count != count || frame.received != index) return Offer::Invalid;
        frame.images[index] = std::move(image); frame.input[index] = input; ++frame.received;
        if (frame.received < frame.count) return Offer::Accepted;
        const int complete = std::exchange(m_filling, -1);
        if (complete == m_encoding) return Offer::Accepted;
        const int previous = std::exchange(m_ready, complete);
        if (previous < 0) return Offer::Accepted;
        m_slots[previous] = {};
        return Offer::Replaced;
    }

    // Сбой устройства, не перегрузка. Занятый кодировщиком слот освобождает только сам кодировщик.
    bool abort(uint64_t number) {
        if (m_encoding >= 0 && m_slots[m_encoding].number == number) {
            m_slots[m_encoding].aborted = true;
            if (m_filling == m_encoding) m_filling = -1;
            return true;
        }
        if (clear(m_filling, number)) return true;
        return clear(m_ready, number);
    }

    // Номер ещё заполняемого кадра либо 0, если захват закончил передачу полос.
    uint64_t fillingFrame() const { return m_filling < 0 ? 0 : m_slots[m_filling].number; }

    // Проверка для condition_variable. Пока кодируется кадр, готовность следующего не будит кодировщик впустую.
    bool hasPart() const {
        const int index = nextSlot();
        return index >= 0 && (m_slots[index].aborted || m_slots[index].next < m_slots[index].received);
    }

    // Забирает следующую полосу. После last/aborted получатель обязан вызвать finish после обработки.
    std::optional<Part> take() {
        if (!hasPart()) return {};
        if (m_encoding < 0) m_encoding = m_ready >= 0 ? std::exchange(m_ready, -1) : m_filling;
        auto& frame = m_slots[m_encoding];
        if (frame.aborted) return Part{frame.number, frame.pts, frame.captured, 0, frame.next, true, true, {}};
        const unsigned index = frame.next++;
        return Part{frame.number, frame.pts, frame.captured, frame.input[index], index, frame.next == frame.count, false,
                    std::move(frame.images[index])};
    }

    // Завершает владение слотом. Допустимо до последней полосы, если просроченный кадр отклонён до кодирования.
    void finish(uint64_t number) {
        if (m_encoding < 0 || m_slots[m_encoding].number != number) return;
        if (m_filling == m_encoding) m_filling = -1;
        clear(m_encoding, number);
    }

    // Смена поколения или закрытие источника. Уже вынесенные из очереди QImage остаются валидными.
    void reset() { *this = {}; }

private:
    struct Frame {
        uint64_t number = 0, captured = 0; // Ноль в number обозначает свободный слот.
        int64_t pts = 0;
        unsigned count = 0, received = 0, next = 0; // Размер кадра, сколько полос принято и сколько уже вынесено.
        bool aborted = false; // Захват оборвался после закрепления слота за кодировщиком.
        std::array<QImage, STREAM_MEDIA_STRIPES_MAX> images;
        std::array<uint64_t, STREAM_MEDIA_STRIPES_MAX> input{};
    };
    std::array<Frame, 3> m_slots;
    int m_filling = -1, m_ready = -1, m_encoding = -1; // filling и encoding совпадают при раннем старте.
    unsigned m_cursor = 0; // Начинаем поиск свободного слота со следующего по кругу.

    int nextSlot() const {
        return m_encoding >= 0 ? m_encoding : m_ready >= 0 ? m_ready : m_filling;
    }

    int allocate() {
        for (unsigned i = 0; i < m_slots.size(); ++i) {
            const unsigned index = (m_cursor + i) % m_slots.size();
            if (m_slots[index].number) continue;
            m_cursor = (index + 1) % m_slots.size();
            return int(index);
        }
        return -1;
    }

    bool clear(int& index, uint64_t number) {
        if (index < 0 || m_slots[index].number != number) return false;
        m_slots[std::exchange(index, -1)] = {};
        return true;
    }
};
