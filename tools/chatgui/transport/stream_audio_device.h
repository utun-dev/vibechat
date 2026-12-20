/* Push-выход live audio. Один поток открывает устройство, проверяет очередь и пишет stereo s16/48 кГц.
 * wake — заимствованный eventfd (Linux) или HANDLE (Windows). wait возвращает управление по устройству, wake или сроку. */
#pragma once

#include "../../../lib/miniaudio.h"
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct stream_audio_device;
/* Для минимальной устойчивой задержки пишем в mmap-кольцо порциями до 30 кадров (0,625 мс).
 * На ALC274 ёмкость кольца 480 кадров (10 мс). Отдельный выход трансляции использует 90 (1,875 мс).
 * Общий RT-микшер держит 4 кванта (2,5 мс). При цели 60 были XRUN и с порциями по 30, и по 15.
 * При цели 90 зафиксирован XRUN при опоздании потока на 710 мкс. Запас дорожки в 3 мс остаётся отдельным.
 * Не заполнять всё кольцо и не привязывать порцию к аппаратному периоду (120 кадров на ALC274).
 * Общий микшер повышает запас на 30 кадров при XRUN, снимает один шаг за минуту устойчивого вывода.
 * На этом выходе медиана задержки до ЦАП составила 2,3 мс при цели 90 и 4,2 мс при 180 кадрах.
 * Фактический замер берём из output_delay: в него входит и очередь самого устройства. */
enum { STREAM_ALSA_DEADLINE_TARGET = 90, STREAM_ALSA_DEADLINE_QUANTUM = 30, STREAM_ALSA_DEADLINE_RING = 480 };
enum { STREAM_ALSA_MIX_TARGET = 4 * STREAM_ALSA_DEADLINE_QUANTUM };
struct stream_audio_device_state {
    unsigned queued, writable, capacity, period; /* PCM-кадры на канал. */
    unsigned prebuffer; /* Порог серверной подкачки, 0 для устройств без неё. */
    int underrun;  /* Зафиксированный backend underrun с предыдущего снимка. */
    int error;     /* Ошибка API/потеря устройства; 0 при рабочем выходе. */
    int queue_known; /* Есть свежий замер очереди. writable доступен независимо от него. */
    int deadline; /* Прямой ALSA: queued — заполнение кольца, пополнение по дедлайну. */
    unsigned output_delay; /* Для deadline: задержка ALSA до ЦАП в кадрах, включая очередь. */
    int64_t output_at; /* Монотонная метка снимка output_delay, мкс. */
    int64_t played; /* Аппаратная позиция в PCM-кадрах, -1 пока нет снимка. */
    const char* route; /* Имя маршрута для журнала; заимствовано до следующего вызова backend. */
    int mixed; /* AEC reference публикует общий микшер после сложения всех источников. */
    int wasapi_shared; /* Событийный shared WASAPI. Очередь устройства и готовый PCM имеют отдельные минимумы. */
    int playing; /* Для серверного выхода: сервер читает PCM. */
    int64_t underrun_at, resumed_at; /* Монотонное время получения событий сервера, мкс. */
    int64_t underrun_frame; /* Позиция серверного чтения в момент underrun, -1 если неизвестна. */
    uint64_t consumed; /* Подтверждённый префикс переданных PCM-кадров, переданный сервером устройству. */
    int64_t consumed_at; /* Оценка времени выхода конца этого префикса, мкс. 0 если неизвестно. */
};

/* Открыть выход с заданным backend и целевой задержкой в PCM-кадрах. NULL при ошибке. */
struct stream_audio_device* stream_audio_device_open(ma_backend backend, const ma_device_id* id,
                                                     unsigned target, intptr_t wake);
#ifdef __linux__
/* Открыть hw: PCM выбранного выхода для пополнения короткими порциями через mmap.
 * Если драйвер не предоставляет MMAP_INTERLEAVED, используем writei с предупреждением.
 * id=NULL выбирает системный default. NULL при отказе. */
/* error, если задан, получает 0 или отрицательный errno аппаратного маршрута. */
struct stream_audio_device* stream_audio_device_open_alsa_deadline(ma_backend backend, const ma_device_id* id, intptr_t wake, int* error);
#endif
/* Закрыть устройство и отменить ожидающие операции. NULL допустим. */
void stream_audio_device_close(struct stream_audio_device* out);

/* Снять состояние и забрать накопившееся уведомление underrun. */
struct stream_audio_device_state stream_audio_device_state(struct stream_audio_device* out);

/* Запустить устройство после записи начального PCM. 0 при успехе, отрицательное значение при ошибке. */
int stream_audio_device_start(struct stream_audio_device* out);

/* Записать PCM. Возвращает число принятых кадров, 0 при ожидании или отрицательный код ошибки.
 * При mmap принимается до одного кванта и до границы кольца. Остаток повторить при следующей записи. */
int stream_audio_device_write(struct stream_audio_device* out, const int16_t* pcm, unsigned frames);

/* После последней записи начать или проверить серверный drain. 1 по завершении, 0 в ожидании, <0 при ошибке. */
int stream_audio_device_drain(struct stream_audio_device* out);

/* Обработать события и ждать не дольше ms. watch_device разрешает ожидание готовности аппаратного выхода. */
void stream_audio_device_wait(struct stream_audio_device* out, unsigned ms, int watch_device);

#ifdef __cplusplus
}
#endif
