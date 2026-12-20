/* Сколько времени не хватило бы исходного материала при каждом дополнительном запасе.
 * Обнулить при смене шкалы PTS. На потоке плеера передавать конец непрерывного участка
 * в stream_reserve_observe. Возврат ограничивает только догон, не старт и не пополнение. */
#ifndef STREAM_RESERVE_H
#define STREAM_RESERVE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define STREAM_RESERVE_MAX_MS 30
struct stream_reserve_histogram {
    double gap_us[STREAM_RESERVE_MAX_MS + 1]; /* Взвешенная сумма недоборов в мкс при добавке 0..30 мс. */
    int64_t total_us[STREAM_RESERVE_MAX_MS + 1]; /* Та же сумма за текущую шкалу PTS без старения, для диагностики. */
    int64_t updated_us;                       /* Время последнего пересчёта веса, монотонные мкс. */
};

struct stream_reserve {
    struct stream_reserve_histogram history;
    int64_t edge_us, at_us;             /* Предыдущая непрерывная граница и время её продвижения. */
    int64_t sample_us;                 /* Последний вызов, включая ожидание того же PTS. */
    int64_t minimum_us, previous_us;    /* Минимум now − edge за текущую и предыдущую секунды. */
    int64_t peak_us;                    /* Уже учтённая глубина незакрытого разрыва. */
    int64_t target_us;                  /* Последняя выбранная защита только для догона. */
    int64_t reported_us;                /* Время предыдущей сводки. */
    int initialized, have_previous;      /* Заполнена ли пара часов и предыдущая секунда. */
};

/* Добавить прирост дефицита одного эпизода с from_us до to_us. При равных границах
 * только состарить историю. half_us — время уменьшения веса вдвое, 0 отключает старение.
 * Все времена в мкс, now_us монотонно растёт. Повторять учтённую часть разрыва нельзя. */
void stream_reserve_add(struct stream_reserve_histogram *h, int64_t now_us, int64_t from_us, int64_t to_us, int64_t half_us);

/* Минимум суммы недобора и цены задержки. price — сколько мкс недобора должна сэкономить
 * каждая добавленная мкс запаса. cap_ms ограничивает добавку. Возвращает мкс. */
int64_t stream_reserve_select(const struct stream_reserve_histogram *h, double price, unsigned cap_ms);

/* Вызывать при продвижении доступного PTS или для старения. Один владелец, без аудиоблокировок.
 * cover_us — сколько может пережить обычный режим, включая естественный шаг PTS, без адаптивной
 * добавки. base_us — оценка обычной задержки без накопленного отставания. Все времена в мкс.
 * smooth выбирает длинную память Low Glitches. id и track нужны для диагностики.
 * Возвращает дополнительный защищаемый запас в мкс. Отрицательный edge означает отсутствие трека. */
int64_t stream_reserve_observe(struct stream_reserve *r, int64_t now_us, int64_t edge_us, int64_t cover_us,
                               int64_t base_us, int smooth, uint64_t id, const char *track);

#ifdef __cplusplus
}
#endif
#endif
