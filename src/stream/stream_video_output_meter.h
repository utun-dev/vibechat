/* Измерения фактического вывода одного плеера. Все операции потокобезопасны.
 * Длительность считаем по монотонным мкс; PTS источника используется только для оценки отставания. */
#ifndef STREAM_VIDEO_OUTPUT_METER_H
#define STREAM_VIDEO_OUTPUT_METER_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

struct stream_video_output_meter;
struct stream_video_output_sample {
    uint64_t pause_us; /* Максимум за отчёт, UINT64_MAX без наблюдений. */
    int64_t pts_us;    /* PTS последнего видимого кадра, -1 если недоступен. */
};

/* Создать со ссылкой ядра. Retain и release принимают NULL. */
struct stream_video_output_meter *stream_video_output_meter_create(void);
struct stream_video_output_meter *stream_video_output_meter_retain(struct stream_video_output_meter *m);
void stream_video_output_meter_release(struct stream_video_output_meter *m);

/* Намеренно не наблюдаем скрытый/завершённый вывод. При остановке сохраняется только максимум закрытых интервалов. */
void stream_video_output_meter_active(struct stream_video_output_meter *m, int active);

/* Отметить один новый выведенный кадр; at — stream_latency_now(). */
void stream_video_output_meter_frame(struct stream_video_output_meter *m, uint64_t at, int64_t pts);

/* Забрать максимум и очистить закрытые интервалы, сохранив последнюю отметку.
 * При ongoing учитывается незавершённая пауза до at. */
struct stream_video_output_sample stream_video_output_meter_collect(struct stream_video_output_meter *m, uint64_t at, int ongoing);

#ifdef __cplusplus
}
#endif
#endif
