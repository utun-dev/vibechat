/* Метки диагностики трансляции. Локальные времена относятся к одним монотонным часам узла. */
#ifndef STREAM_LATENCY_H
#define STREAM_LATENCY_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define STREAM_LATENCY_PERIOD_US 200000
#define STREAM_LATENCY_NO_CAPTURE UINT32_MAX
#define STREAM_LATENCY_NO_SHIFT UINT16_MAX
#define STREAM_LATENCY_LIMIT_US 60000000

struct UTUN_INSTANCE;
struct stream_latency_source {
    uint64_t captured, input, process, encoded; /* Монотонные мкс; captured=0, если время АЦП недоступно. */
    uint16_t shift; /* Сдвиг репрезентируемого PCM от PTS в сэмплах 48 кГц; NO_SHIFT при отсутствии данных. */
};
struct stream_latency_wire {
    uint64_t packed_unix; /* UTC в мкс на момент сборки блока; 0 без синхронизации. */
    uint32_t capture, wait, process, pack; /* Интервалы в мкс в порядке прохождения; capture может быть NO_CAPTURE. */
    uint16_t shift;
    uint8_t present; /* Запись есть независимо от наличия UTC. */
};
struct stream_latency_clock {
    uint64_t checked, mono, unix_us; /* Последняя проверка Linux и последняя пара часов. */
    int system_synced;
};
struct stream_latency_sample {
    struct stream_latency_wire source;
    uint64_t pts, generation; /* Идентификатор записи в данном поколении плеера. */
    uint64_t ready_mono, ready_unix, decode_begin, decoded, prepared, written, output; /* Локальные границы, мкс. */
    uint8_t output_estimated; /* 1, если выход вычислен по очереди бэкенда, а не наблюдался по счётчику устройства. */
};
/* Метку PCM можно вести только по локальным часам, независимо от меток отправителя. */
static inline int stream_latency_sample_present(const struct stream_latency_sample *sample) {
    return sample->source.present || sample->ready_mono != 0;
}
enum stream_latency_event_kind {
    STREAM_LATENCY_UNDERRUN, STREAM_LATENCY_AUDIO_RECOVERED, STREAM_LATENCY_PCM_WAITING, STREAM_LATENCY_PLC,
    STREAM_LATENCY_GAP, STREAM_LATENCY_STREAM_RECOVERED, STREAM_LATENCY_CLOCK_LOST, STREAM_LATENCY_DEVICE_TIMING_LOST,
    STREAM_LATENCY_CLOSED, STREAM_LATENCY_EVENT_COUNT
};
struct stream_latency_event {
    enum stream_latency_event_kind kind;
    uint64_t at, duration, ready, written; /* Монотонные мкс, duration — интервал; 0 если неизвестно. */
    unsigned frames;
    int reason;
};

/* Общие монотонные мкс для меток источника, ядра, плеера и аудиоустройств. 0 при ошибке. */
uint64_t stream_latency_now(void);

/* Только в uasync владельца inst. Снять пару часов при now=stream_latency_now(); вернуть UTC либо 0. */
uint64_t stream_latency_unix(struct UTUN_INSTANCE *inst, struct stream_latency_clock *clock, uint64_t now);

#ifdef __cplusplus
}
#endif
#endif
