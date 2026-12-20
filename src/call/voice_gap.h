/* Локальная маскировка недобора PCM 48 кГц, mono/stereo. Один владелец, без аллокаций на выводе.
 * Передавать в history только настоящий PCM. peek не продвигает положение до commit устройства. */
#ifndef VOICE_GAP_H
#define VOICE_GAP_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

enum { VOICE_GAP_HISTORY = 4096, VOICE_GAP_HOLD = 19200, VOICE_GAP_TAIL = 57600, VOICE_GAP_LEAD = 720 };
struct voice_gap {
    int16_t history[VOICE_GAP_HISTORY * 2]; // Кольцо последних настоящих кадров.
    struct gap_dsp* dsp; // FFT и кэш подготовленного PCM.
    unsigned base, generated; // Диапазон кэша [base, generated) от начала недобора.
    int16_t edge[2]; // Последний отправленный сэмпл каждого канала.
    int16_t from[2]; // Начало склейки при возврате без вставки.
    unsigned rise; // Оставшиеся кадры склейки.
    unsigned channels, head, kept, length, offset;
    int active, returning; // Недобор начался / вставка уже подготовлена.
    float gain; // Последний применённый коэффициент затухания, не амплитуда PCM.
};

/* Инициализировать нулевую структуру до начала вывода. При ошибке FFT недобор заполняется тишиной. */
void voice_gap_init(struct voice_gap* gap, unsigned channels);

/* Освободить память после остановки вывода. */
void voice_gap_destroy(struct voice_gap* gap);

/* Очистить историю и переходы; channels=1 или 2. */
void voice_gap_reset(struct voice_gap* gap, unsigned channels);

/* Запомнить frames чередующихся кадров и завершить текущий недобор. */
void voice_gap_history(struct voice_gap* gap, const int16_t* pcm, unsigned frames);

/* Как history, дополнительно сгладить начало возвращённого PCM на месте без задержки. */
void voice_gap_live(struct voice_gap* gap, int16_t* pcm, unsigned frames);

/* 1, если в конце истории есть хотя бы 2 мс различимого звука. FFT не запускается. */
int voice_gap_audible(const struct voice_gap* gap);

/* Начать недобор однократно. Растягивать последнее слышимое окно PCM. */
void voice_gap_begin(struct voice_gap* gap);

/* Перед первым доступным медиа приготовить вставку из старого PCM. next — первый настоящий кадр. */
void voice_gap_resume(struct voice_gap* gap, const int16_t* next);

/* Скопировать не более frames локальных кадров. Вернуть число скопированных, до commit повторять тот же PCM. */
unsigned voice_gap_peek(struct voice_gap* gap, int16_t* out, unsigned frames);

/* Продвинуть локальный звук на число реально принятых кадров. */
void voice_gap_commit(struct voice_gap* gap, unsigned frames);

/* Обновить стык после принятых нулей/тона, без добавления в историю. */
void voice_gap_local_edge(struct voice_gap* gap, const int16_t* last);

#ifdef __cplusplus
}
#endif
#endif
