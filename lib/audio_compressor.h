/* audio_compressor — адаптивное усиление int16 PCM (моно/стерео) с общей огибающей каналов.
 * create → configure → обработка → destroy; объект использует один владелец, блокировок нет.
 * Запись: push принимает произвольные порции, flush завершает хвост и lookahead; output принадлежит объекту.
 * Поток: process_frame принимает block_frames*channels отсчётов; при block_frames=0 размер определяется block_duration_ms.
 * требует нулевого lookahead и пустого входного накопителя; in/out могут совпадать.
 * count/output_size — interleaved отсчёты, не байты и не кадры на канал. Выключение даёт исходный PCM. */
#ifndef AUDIO_COMPRESSOR_H
#define AUDIO_COMPRESSOR_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

struct audio_compressor;

typedef struct {
    int sample_rate;
    int channels;
    int block_duration_ms;
    int lookback_ms;
    int lookahead_ms;
    float max_gain_db;
    float rise_rate_per_sec;
    float release_rate_per_sec;   /* скорость плавного снижения gain (0 = авто: rise*5) */
    float target_level;           /* Линейная амплитуда огибающей, не дБ; 0 задаёт default 0.25. */
    int use_shared_settings;       /* Звук для слушателя: общая цель и VAD-ограничение роста. Служебный AGC VAD оставляет 0. */
    int block_frames;              /* Сэмплы на канал для дробного периода; 0 использует block_duration_ms. */
    int use_live_dynamics;         /* Эфир/звонок: разрешить немедленную смену предела и роста. У рации свой предел. */
    int external_vad;              /* Рост задаёт владелец. Сброс сохраняет gain и закрывает разрешение роста. */
} audio_compressor_config_t;

/* Общие настройки frontend для рации, звонков, трансляций и голосовых сообщений. Применяются владельцем при обработке
 * следующего блока без сброса gain/истории. target_db=-40..0 dBFS, speech_only=0/1; 0/-1 с логом ошибки.
 * Встроенный режим использует отдельный VAD-контекст для каждого компрессора. При ошибке VAD рост запрещён. */
int audio_compressor_set_shared_settings(int target_db, int speech_only);
float audio_compressor_shared_target_level(void); /* Текущая общая цель в линейной амплитуде; начальное значение -3 dBFS. */
int audio_compressor_shared_vad_max_gain(void); /* Общий предел отдельного AGC перед VAD, dB; начальное значение 10. */
int audio_compressor_set_vad_max_gain(int max_gain_db); /* 1..60 dB, применяется без сброса gain/контекста VAD; 0/-1 с логом. */

/* GUI: изменить предел (1..60 дБ) и рост (1..100 раз/с) на границе блока, сохранив историю live-компрессора. */
void audio_compressor_set_live_dynamics(int max_gain_db, int rise_rate);

/* Живой микрофон отдельно от рекордера. Публикует три независимых выключателя для
 * компрессоров, явно подписанных через use_live_mic_settings. По умолчанию не переопределяет клиентов. */
void audio_compressor_set_live_mic_settings(int compressor, int detector_agc, int vad_growth);
int audio_compressor_mic_output_enabled(int default_value);

/* default_value < 0 наследует общую настройку speech-only при отсутствии профиля живого микрофона. */
int audio_compressor_mic_vad_growth(int default_value);
void audio_compressor_use_live_mic_settings(struct audio_compressor* ac, int use);

struct audio_compressor* audio_compressor_create(void);

/* Новый пустой compressor с теми же настройками; позволяет передать запись worker без копии PCM. */
struct audio_compressor* audio_compressor_clone_config(const struct audio_compressor* source);
void audio_compressor_destroy(struct audio_compressor* ac);

int audio_compressor_configure(struct audio_compressor* ac, const audio_compressor_config_t* cfg);

/* Настройки микрофона трансляции/видеозаписи: окно 200 мс, без задержки, с общими target и VAD.
 * frames=0 для блоков 20 мс; external_vad=1, если решение VAD передаёт вызывающий. 0/-1. */
int audio_compressor_configure_live(struct audio_compressor* ac, int rate, int channels, int enabled,
                                    int max_gain_db, int rise_rate, int frames, int external_vad);

/* Обработать произвольное число полных PCM-кадров на месте, без задержки и изменения длины. 0/-1.
 * Требует нулевого lookahead; не смешивать с push/flush и process_frame до reset. */
int audio_compressor_process_pcm(struct audio_compressor* ac, int16_t* pcm, size_t count);

/* Потоковый кадр без lookahead: результат немедленный; общий speech-only режим лениво создаёт VAD при включении. 0 / -1. */
int audio_compressor_process_frame(struct audio_compressor* ac, const int16_t* in, int16_t* out, size_t count);

/* Явное решение внутреннего VAD после process_frame. 0 при выключенном/недоступном детекторе; без выдержки. */
int audio_compressor_detected_speech(const struct audio_compressor* ac);
void audio_compressor_reset(struct audio_compressor* ac);

void audio_compressor_set_enabled(struct audio_compressor* ac, int enabled);
int  audio_compressor_is_enabled(const struct audio_compressor* ac);

/* Изменить цель без сброса gain/истории/задержанных блоков; положительная линейная амплитуда. 0/-1 с логом ошибки. */
int audio_compressor_set_target_level(struct audio_compressor* ac, float target_level);
int audio_compressor_set_max_gain(struct audio_compressor* ac, float max_gain_db); /* 0..60 dB, без сброса истории/gain; 0/-1 с логом. */

/* Для external_vad: enabled включает речевой режим, speech сообщает решение детектора.
 * При конце речи отменяет рост за последние 200 мс с плавным возвратом за 10 мс. PCM не задерживает. */
void audio_compressor_set_external_vad(struct audio_compressor* ac, int enabled, int speech);

/* Ветка VAD как у speech-only компрессора. Свой AGC, окно Silero 32 мс, один владелец.
 * create принимает частоту и число каналов PCM, frames — размер входного блока на канал. При ошибке возвращает NULL. */
struct audio_compressor_vad;
struct audio_compressor_vad* audio_compressor_vad_create(int sample_rate, int channels, int frames);
void audio_compressor_vad_use_live_mic_settings(struct audio_compressor_vad* vad);
void audio_compressor_vad_destroy(struct audio_compressor_vad* vad);
void audio_compressor_vad_reset(struct audio_compressor_vad* vad);

/* Передать текущие interleaved отсчёты (до полного блока). 1 — последнее окно содержит речь,
 * 0 — речи пока нет, -1 — ошибка. Входной PCM сохраняется. */
int audio_compressor_vad_process(struct audio_compressor_vad* vad, const int16_t* samples, size_t count);

/* Последняя оценка 0..1, либо -1 до первого окна, после reset или ошибки модели. */
float audio_compressor_vad_probability(const struct audio_compressor_vad* vad);

/* push копирует вход; push/flush возвращают 0 / -1. Ошибка накопления требует reset перед повтором. */
int audio_compressor_push(struct audio_compressor* ac, const int16_t* samples, size_t count);
int audio_compressor_flush(struct audio_compressor* ac);

/* Указатель действителен до изменения/освобождения выходного буфера; вызывающий его не освобождает. */
const int16_t* audio_compressor_output(const struct audio_compressor* ac);
size_t         audio_compressor_output_size(const struct audio_compressor* ac);

/* Сбросить накопленный выход (output_size=0) после слива — для потокового режима.
 * НЕ трогает gain_smoothed (адаптивная громкость сохраняется). */
void           audio_compressor_clear_output(struct audio_compressor* ac);

/* Число сэмплов, обрезанных по потолку int16 (клиппинг) с момента create/reset. */
uint32_t       audio_compressor_clip_count(const struct audio_compressor* ac);

/* Черновик для локального теста после configure_live. Действует только на ac, до его уничтожения.
 * Флаги регулируют выход, AGC детектора и рост по речи, предел 1..60 дБ и рост 1..100 раз/с.
 * Вызывать из потока обработки перед кадром. 0 при успехе, -1 при неверных настройках. */
int audio_compressor_preview(struct audio_compressor* ac, int enabled, int detector, int speech, int gain, int rise);

/* После process_frame измерить один блок до применения mute. levels получает пики входа и выхода
 * в dBFS, усиление в dB и признак речи 0/1. При обходе (ac == NULL) передать один PCM в in и out. */
void audio_compressor_measure(const struct audio_compressor* ac, const int16_t* in, const int16_t* out, size_t count, float levels[4]);

/* Текущее фактическое усиление в дБ; выключенный compressor возвращает 0. */
float          audio_compressor_gain_db(const struct audio_compressor* ac);

#ifdef __cplusplus
}
#endif

#endif
