/* История одного видеокадра Low Latency. Заполняется вместе со слотом RGB, затем копируется
 * в очередь StreamLatencyReport. Локальные метки в монотонных мкс, 0 означает отсутствие замера. */
#pragma once

#include "../../../src/stream/stream_media.h"
#include <algorithm>
#include <array>
#include <cstdint>

struct StreamVideoTrace {
    struct Stripe {
        stream_latency_wire source{}; // Захват, ожидание, кодирование и упаковка на передатчике.
        uint64_t first = 0, last = 0, utc = 0; // Диапазон DATA и UTC при индексации последнего фрагмента.
        int64_t received = 0; // Есть k частей последнего блока DATA.
        int64_t index = 0, requested = 0, prepared = 0, pulled = 0; // Индекс, разрешение на выдачу, ответ ядра, чтение.
        int64_t begin = 0, decoded = 0, done = 0; // Декодер → поверхность → RGB.
    };
    std::array<Stripe, STREAM_MEDIA_STRIPES_MAX> stripes{};
    unsigned count = 0; // Для обычного видео одна полоса.
    uint64_t generation = 0, frame = 0;
    uint32_t revision = 0;
    int64_t pts = -1, previousPts = -1; // Предыдущая успешная подача, независимо от пропусков.
    int64_t deadline = 0, minimum = 0; // Срок по видеочасам до hold и ограничение интервала после прошлой подачи.
    int64_t hold = 0, predicted = -1; // Начало ожидания и прогноз PTS, пока следующего кадра не было.
    int64_t alarm = 0, woke = 0; // Последний таймер подачи именно этого RGB и фактический возврат из ожидания.
    int64_t ready = 0, selected = 0, upload = 0, begin = 0, end = 0; // RGB, выбор, конец upload, вызов и возврат вывода.
    int64_t gpuWait = 0, reserve = 0, target = 0; // Ожидание GPU, запас и цель в момент выбора.
    int64_t lead = 0; // На сколько раньше срока PTS можно начать синхронный вывод на дисплей.
    unsigned retries = 0, queued = 0; // Busy и другие готовые кадры.
    int tempo = 0; // Тысячные доли 1×.
};

// Вклад каждого ограничения только после исходного срока и только в ещё не учтённое время.
struct StreamVideoGap {
    int64_t previous = 0, minimum = 0, index = 0, decode = 0, unknown = 0, gpu = 0, dispatch = 0;

    // Суммарный перенос плана, без штатного ожидания PTS, upload и исполнения текущего Present.
    int64_t forced() const { return previous + minimum + index + decode + unknown + gpu; }

    // Сравнивать только последовательные выводы одной серии. При старте/сбросе возвращает false.
    bool measure(const StreamVideoTrace& prev, const StreamVideoTrace& cur) {
        *this = {};
        if (!prev.end || cur.generation != prev.generation || cur.revision != prev.revision || cur.previousPts != prev.pts
            || cur.pts <= prev.pts || cur.end <= prev.end || !cur.deadline || !cur.count || cur.count > cur.stripes.size()) return false;
        int64_t at = cur.deadline;
        auto until = [&](int64_t limit) {
            const auto part = std::max<int64_t>(0, std::min(limit, cur.begin) - at);
            at += part;
            return part;
        };
        previous = until(prev.end);
        minimum = until(cur.minimum);
        const auto indexed = cur.stripes[cur.count - 1].index;
        if (indexed && indexed <= cur.ready) {
            index = until(indexed);
            decode = until(cur.ready);
        } else unknown = until(cur.ready);
        // gpuWait может включать ожидание заменённого кадра и Busy после upload.
        const auto beforeUpload = until(cur.selected);
        until(cur.upload); // Штатная работа с текстурой.
        const auto wait = beforeUpload + until(cur.begin);
        gpu = std::min(wait, cur.gpuWait);
        dispatch = wait - gpu;
        return true;
    }
};
