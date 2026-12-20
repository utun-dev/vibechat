/* Медиаблок uAV5 внутри подписанного DATA: big-endian, заголовок 40 байт, включая layout.
 * Далее descriptors видео (32) и аудио (16), необязательные метки в порядке descriptors, данные видео и аудио.
 * Видео: frame_id:8, PTS_us:8, access_unit_size:4, offset:4, length:4, flags:1, stripe:1, timed:1, reserved:1.
 * Аудио: PTS_us:8, length:4, samples:2, timed:1, vad_active:1 (0/1). Opus: 48kHz, 960 сэмплов/канал.
 * Метка: packed_unix:8, capture:4, wait:4, process:4, pack:4, shift:2.
 * LC3plus: 48kHz stereo, 60 сэмплов/канал и 40/50/60 байтов на кадр, только в striped-профиле.
 * KEY payload: config_length:4BE, codec configuration, access unit. Остальные кадры — access unit.
 * Кодек и размеры видео меняются по revision; аудиотрек фиксирован на source_epoch. Конфигурация защищена общей подписью/RS.
 * first_frame_offset относится к video bytes; UINT32_MAX означает отсутствие начала кадра.
 * Parser проверяет весь блок до публикации view, указатели view заимствованы из входного блока.
 * Сборка кадров и восстановление после GAP/revision выполняются store/cursor из stream_media_buffer.h. */
#ifndef STREAM_MEDIA_H
#define STREAM_MEDIA_H

#include "stream_proto.h"
#include "stream_latency.h"

#ifdef __cplusplus
extern "C" {
#endif

#define STREAM_MEDIA_HEADER_SIZE 40
#define STREAM_MEDIA_MAGIC "uAV5"
#define STREAM_MEDIA_TIMING_SIZE 26
#define STREAM_MEDIA_STRIPES_MAX 4
#define STREAM_MEDIA_VIDEO_SIZE 32
#define STREAM_MEDIA_AUDIO_SIZE 16
#define STREAM_MEDIA_MAX_ENTRIES 16
#define STREAM_MEDIA_MAX_FRAME (2u * 1024u * 1024u)
#define STREAM_MEDIA_MAX_BLOCK 65536u
#define STREAM_MEDIA_MAX_OPUS 1275u
#define STREAM_MEDIA_KEY 1
#define STREAM_MEDIA_ABORT_PREVIOUS 2 /* На первой полосе нового кадра. Предыдущий не показывать, опоры декодеров сохранить. */
#define STREAM_MEDIA_H264 1
#define STREAM_MEDIA_H265 2
#define STREAM_MEDIA_VP9 3
#define STREAM_MEDIA_AV1 4
#define STREAM_MEDIA_H266 5
#define STREAM_MEDIA_MAX_CONFIG 65536u
#define STREAM_MEDIA_OPUS 1
#define STREAM_MEDIA_OPUS_STEREO 2
#define STREAM_MEDIA_LC3PLUS_STEREO 3
#define STREAM_MEDIA_LC3PLUS_SAMPLES 60
#define STREAM_MEDIA_LC3PLUS_BYTES 40
#define STREAM_MEDIA_LC3PLUS_MAX_BYTES 60

/* 800 кадров/с. Длина каждого пакета задаёт 256, 320 или 384 кбит/с, включая смену в эфире. */
static inline int stream_media_lc3plus_bytes_valid(size_t bytes) {
    return bytes == STREAM_MEDIA_LC3PLUS_BYTES || bytes == 50 || bytes == STREAM_MEDIA_LC3PLUS_MAX_BYTES;
}

struct stream_media_format {
    uint16_t width, height, rotation; /* Размеры кодера 1..4096. Угол показа 0/90/180/270 общий для всех полос кадра, меняется без KEY. */
    uint8_t video_codec, audio_codec; /* H264..H266 и STREAM_MEDIA_* для аудио; 0 означает отсутствие аудиотрека. */
    uint32_t revision;               /* Ненулевая версия видео; связь версий между пачками проверяет store. */
    uint8_t stripes;                 /* 0 — обычный режим; 1..4 — прямая отправка каждой полосы, при 1 — целого кадра. */
    uint16_t stripe_y[3];            /* Границы в строках; неиспользуемые значения равны нулю. */
};
struct stream_media_video {
    uint64_t frame_id, pts_us;          /* Ненулевой ID кадра и PTS <= INT64_MAX в микросекундах источника. */
    uint32_t frame_size, offset, length; /* Размер access unit кадра или полосы <=2MiB, смещение/длина фрагмента. */
    uint8_t flags;                     /* KEY и ABORT_PREVIOUS одинаковы у всех фрагментов одной полосы. */
    const uint8_t *data;               /* Заимствованные length байтов. */
    uint8_t stripe;                     /* Индекс полосы; 0 для обычного кадра. */
    struct stream_latency_wire timing;  /* Метка этого фрагмента, если present=1. */
};
struct stream_media_audio {
    uint64_t pts_us;      /* PTS <= INT64_MAX, микросекунды источника. */
    uint32_t length;      /* Один кадр кодека. */
    uint16_t samples;     /* Число сэмплов на канал. */
    const uint8_t *data;  /* Заимствованные length байтов; codec здесь не декодируется. */
    struct stream_latency_wire timing; /* Метка кадра, если present=1. */
    uint8_t vad_active;  /* В кадре VAD микрофона источника открыт, без удержания/затухания. */
};
struct stream_media_block {
    struct stream_media_format format;
    uint32_t first_frame_offset; /* Parser вычисляет и сверяет; encode вычисляет заново, поле входа игнорируется. */
    unsigned video_count, audio_count; /* Каждый <=16, сумма >0; видео/аудио внутри блока упорядочены по PTS. */
    unsigned invalid_timing; /* Число отброшенных меток при parse, encode игнорирует. */
    struct stream_media_video video[STREAM_MEDIA_MAX_ENTRIES];
    struct stream_media_audio audio[STREAM_MEDIA_MAX_ENTRIES];
};

/* Ненулевой результат при допустимом layout. Для striped высоты полос чётные, минимум 16 строк. */
int stream_media_layout_valid(const struct stream_media_format *format);

/* Сравнить число полос и границы двух форматов. */
int stream_media_same_layout(const struct stream_media_format *a, const struct stream_media_format *b);

/* Длительность одного кадра при 48 кГц. Для отсутствующего/неизвестного кодека возвращает 0. */
static inline unsigned stream_media_audio_samples(unsigned codec) {
    if (codec == STREAM_MEDIA_LC3PLUS_STEREO) return STREAM_MEDIA_LC3PLUS_SAMPLES;
    return codec == STREAM_MEDIA_OPUS || codec == STREAM_MEDIA_OPUS_STEREO ? 960 : 0;
}

static inline unsigned stream_media_audio_duration_us(unsigned codec) {
    return stream_media_audio_samples(codec) * 1000 / 48;
}

static inline int stream_media_last_stripe(const struct stream_media_format *f, unsigned stripe) {
    return !f->stripes || stripe + 1 == f->stripes;
}

/* Encode: полный блок <=65536 байтов, данные не перекрывают output; output/length обязательны.
 * STREAM_OK, ERR_ARGUMENT для недостаточного capacity/выходов или ERR_FORMAT для неверного блока.
 * output/length не меняются при отказе; межблочную непрерывность/codec bitstream не проверяет. */
int stream_media_encode(const struct stream_media_block *block, uint8_t *output, size_t capacity, size_t *length);

/* Parse: проверить полный канонический блок и reserved, затем опубликовать заимствованные views в block.
 * Неверные значения меток очищаются. ERR_MEDIA_VERSION сообщает вызывающему о другой версии uAV.
 * STREAM_OK/ERR_FORMAT/ERR_MEDIA_VERSION; при отказе block не меняется, data живёт до конца использования views. */
int stream_media_parse(const uint8_t *data, size_t length, struct stream_media_block *block);

/* Разобрать только полностью собранный KEY: config допускает длину 0..65536, access unit обязателен.
 * Указатели заимствованы из data; все выходы обязательны и не меняются при ERR_FORMAT. Codec не проверяется. */
int stream_media_key_parse(const uint8_t *data, size_t length, const uint8_t **config, size_t *config_length,
                           const uint8_t **frame, size_t *frame_length);

#ifdef __cplusplus
}
#endif
#endif
