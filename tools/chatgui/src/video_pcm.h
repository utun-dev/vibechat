/* PCM16 файлового плеера. Декодер заполняет префикс окна и публикует его длину.
 * Один читатель (микшер) выбирает окно перед блоком DSP. До следующего select()
 * данные в выданном диапазоне неизменны. Все координаты в PCM-кадрах на канал. */
#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <memory>
#include <semaphore>
#include <vector>

class VideoPcm {
public:
    static constexpr int64_t UnknownLength = INT64_MAX / 2000; // Оставляем запас для перевода в миллисекунды.
    struct Window {
        std::vector<int16_t> pcm; // Фиксированный буфер interleaved S16.
        std::atomic<int64_t> target{0}; // Последняя запрошенная граница. Заменяется микшером при дальнем скачке.
        int64_t start = 0; // Точное начало после совмещения по PTS. Читать только после публикации count > 0.
        std::atomic<int> count{0}; // Только уже записанные кадры.
        int64_t end() const { return start + count.load(std::memory_order_acquire); }
    };

    const int rate, channels; // Гц, один или два канала.
    const bool whole; // Короткий файл декодируется целиком один раз.
    const int capacity; // Кадры в одном окне.
    std::atomic<int64_t> frames; // До EOF верхняя граница, затем точная длина.
    static constexpr int Queued = 2; // Пока запрос не принят, старый префикс этого окна уже недоступен.
    std::atomic<int> filling{Queued}; // −1 простой, 0/1 декодирование, Queued + индекс для нового или заменённого запроса.
    std::counting_semaphore<2> wake{1}; // Первый запрос готов при создании, второй сигнал возможен при остановке.
    Window windows[2]; // Второе окно выделяется только для длинной записи.

    // estimate — длина в кадрах по контейнеру, ноль при неизвестной длительности.
    VideoPcm(int hz, int ch, int64_t estimate)
        : rate(hz), channels(ch), whole(estimate > 0 && estimate <= (32 << 20) / (2 * ch) - hz),
          capacity(whole ? int(estimate) + hz : 20 * hz), frames(whole ? capacity : UnknownLength) {
        windows[0].pcm.resize(size_t(capacity) * ch);
        if (!whole) windows[1].pcm.resize(size_t(capacity) * ch);
    }

    // Выбор в микшере, без ожидания и аллокаций. speed определяет сторону упреждения.
    // При дальнем переходе текущий диапазон может ещё не покрывать frame.
    const Window& select(int64_t frame, float speed) {
        if (whole || frame >= frames.load()) return windows[front];
        const int loading = filling.load(std::memory_order_acquire);
        auto& current = windows[front];
        auto& other = windows[1 - front];
        const auto relative = frame - current.start;
        const auto overlap = 4LL * rate;
        const auto step = capacity - overlap;
        // При отмене уже начатого окна его опубликованный префикс остаётся пригодным для чтения.
        const auto size = loading == front ? capacity : current.count.load(std::memory_order_acquire);
        const bool outside = relative < 0 || relative >= size;
        const bool reverse = outside ? relative < 0 : speed < 0;
        const bool nearWindowEdge = reverse ? relative <= overlap / 2 : relative >= capacity - overlap / 2;
        if (loading < Queued && (outside || nearWindowEdge)) {
            const auto count = other.count.load(std::memory_order_acquire);
            if (count && frame >= other.start && frame < other.start + count &&
                (outside || (reverse ? other.start < current.start : other.start > current.start)) &&
                (loading != 1 - front || frame + rate / 3 < other.start + count)) {
                front = 1 - front;
                return other;
            }
        }
        if (loading >= 0) {
            const auto offset = frame - other.target.load();
            if (!outside || ((loading & 1) != front && offset >= 0 && offset < capacity)) return current;
        }
        // Запрашиваем следующее окно за 8 с до края. Короткий разворот в середине сохраняет прежнее окно.
        if (!outside && (reverse ? current.start == 0 || relative > 2 * overlap :
                         speed == 0 || relative < capacity - 2 * overlap || current.end() >= frames.load())) return current;
        const auto start = std::max<int64_t>(0, outside ? frame - (speed < 0 ? step : overlap) : current.target.load() + (reverse ? -step : step));
        if (outside || other.target.load() != start || !other.count.load()) {
            other.target.store(start);
            // Если декодер уже работает, он сам заберёт последний запрос между пакетами.
            if (filling.exchange(Queued + (1 - front)) == -1) wake.release();
        }
        return current;
    }

private:
    int front = 0; // Только микшер. Меняется между вызовами DSP.
};
