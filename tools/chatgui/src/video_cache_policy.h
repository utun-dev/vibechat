/* Бюджет оригиналов одного плеера. Ноль в настройке включает автоматический выбор.
 * Передать доступную память и занятые самим кешем байты при открытии и раз в 5 секунд.
 * Лимит не резервирует память. Он ограничивает фактически удерживаемые буферы FFmpeg. */
#pragma once

#include <QtGlobal>
#include <algorithm>
#include <array>

struct VideoCachePolicy {
    static constexpr std::array<int, 5> Options{0, 100, 500, 1000, 2000}; // МБ, первый пункт — Авто.
    static constexpr qint64 MB = 1000000;
    // Время прогноза в мс. frameUs — скользящая оценка стоимости одного оригинала.
    static double horizonMs(qint64 frameUs) { return std::clamp(110. + frameUs * .002, 110., 180.); }
    // При таком числе кадров за новой целью первый взмах после разворота обслуживаем из кеша.
    static size_t turnReserve(size_t capacity) { return (capacity + 4) / 5; }
    int limit = 0; // Действующий бюджет в МБ, ноль до первого измерения.
    int candidate = 0; // Повышаем после двух измерений подряд, снижаем сразу с гистерезисом 20%.

    // Неизвестный объём памяти (available <= 0) даёт минимальный лимит. Ручной выбор применяется сразу.
    int update(int setting, qint64 available, qint64 held) {
        int next = 100;
        if (setting) next = setting;
        else if (available > 0) {
            for (int mb : Options)
                if (mb > next && available + held >= (mb <= limit ? 4 : 5) * MB * mb) next = mb;
        }
        if (!setting && limit && next > limit && next != candidate) candidate = next;
        else { limit = next; candidate = 0; }
        return limit;
    }
};
