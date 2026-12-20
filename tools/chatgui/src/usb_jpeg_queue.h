/* Три слота сжатых кадров Direct USB. Приёмник вызывает put для каждой готовой части JPEG,
 * при обрыве — cancel. Декодер проверяет front и забирает части через take. Все операции под
 * коротким внешним mutex. Данные уходят по владению, декодирование выполняется без mutex. */
#pragma once

#include "usb_camera.h"
#include <cstddef>
#include <utility>

namespace UsbCamera {
class JpegQueue {
public:
    struct Part {
        Frame frame;                 // Номер кадра и время начала захвата.
        int top, height;             // Диапазон строк в полном изображении.
        std::vector<uint8_t> data;   // Самостоятельный JPEG. После передачи производитель его не меняет.
        unsigned recovery;           // Поколение восстановления издателя на начало кадра.
        uint64_t ready;              // Монотонные мкс готовности части.
    };

    JpegQueue() = default;
    JpegQueue(const JpegQueue&) = delete;
    JpegQueue& operator=(const JpegQueue&) = delete;

    // last выставляется только после JPEG EOI и UVC EOF. При замене возвращает старый кадр в skipped.
    // nullptr при успехе, иначе причина ошибки. Вызывающий логирует её и отменяет повреждённый кадр.
    const char* put(Part&& part, bool last, Frame& skipped) {
        skipped = {};
        if (!part.top) {
            if (writing) return "previous JPEG incomplete";
            for (auto& slot : buffers) {
                if (&slot == reading || &slot == waiting) continue;
                writing = &slot;
                writing->frame = part.frame;
                break;
            }
        }
        if (!writing || writing->frame.number != part.frame.number) return "missing first JPEG part";
        auto& slot = *writing;
        if (slot.used == slot.parts.size() || part.top != slot.rows || part.height <= 0) return "invalid JPEG part order";
        // Освободить готовый кадр можно только при наличии полной, пригодной к декодированию замены.
        const bool replace = last && waiting && reading != writing;
        const size_t retained = bytes - (replace ? waiting->bytes : 0);
        if (part.data.size() > MaxBytes - retained) return "JPEG buffer byte limit";
        if (replace) {
            skipped = waiting->frame;
            clear(*waiting); waiting = nullptr;
        }
        if (slot.used) part.recovery = slot.parts[0].recovery;
        slot.rows += part.height; slot.bytes += part.data.size(); bytes += part.data.size();
        slot.parts[slot.used++] = std::move(part);
        if (last) {
            if (writing != reading) waiting = writing;
            writing = nullptr;
        }
        return nullptr;
    }

    // Следующая часть или nullptr. Если готового кадра нет, можно начать читать ещё принимаемый.
    const Part* front() const {
        const auto* slot = reading ? reading : waiting ? waiting : writing;
        return slot && slot->next < slot->used ? &slot->parts[slot->next] : nullptr;
    }

    // Вызывать после успешного front. Части начатого кадра защищены от вытеснения до последней.
    Part take() {
        if (!reading) reading = waiting ? std::exchange(waiting, nullptr) : writing;
        auto& slot = *reading;
        Part part = std::move(slot.parts[slot.next++]);
        slot.bytes -= part.data.size(); bytes -= part.data.size();
        if (reading != writing && slot.next == slot.used) { clear(slot); reading = nullptr; }
        return part;
    }

    // Отменяет только текущий приём. true — декодер уже взял часть и должен отменить свою сборку.
    bool cancel(uint64_t number) {
        if (!writing || writing->frame.number != number) return false;
        const bool started = writing == reading;
        if (started) reading = nullptr;
        clear(*writing); writing = nullptr;
        return started;
    }

private:
    struct Slot {
        Frame frame;                    // Владелец частей до завершения чтения или отмены.
        std::array<Part, 4> parts{};    // До четырёх полос, для целого кадра до двух частей.
        unsigned used = 0, next = 0;    // Записано частей, индекс следующей для декодера.
        int rows = 0;                   // Верхняя строка следующей входной части.
        size_t bytes = 0;               // Объём ещё не переданных декодеру данных.
    };
    static constexpr size_t MaxBytes = 32u * 1024u * 1024u;
    std::array<Slot, 3> buffers{};
    Slot* writing = nullptr; // Накапливаем части до EOF. Может совпадать с reading.
    Slot* waiting = nullptr; // Последний законченный кадр, которого ещё не касался декодер.
    Slot* reading = nullptr; // Кадр, из которого уже извлекли первую часть.
    size_t bytes = 0;        // Общий предел памяти действует на три слота вместе.
    void clear(Slot& slot) { bytes -= slot.bytes; slot = {}; }
};
}
