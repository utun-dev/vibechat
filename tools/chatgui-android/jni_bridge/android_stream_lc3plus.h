/* LC3plus для трансляций Android. Профиль такой же, как у ПК, 48 кГц stereo, 60 сэмплов на канал.
 * Один экземпляр на трек, его состояние принадлежит одному потоку. Размеры заданы в stream_media.h. */
#pragma once

#include <stddef.h>
#include <stdint.h>

/* Создать кодер (encode=1) или декодер (0). NULL при ошибке. */
void *android_lc3_create(int encode);
/* Освободить кодек после остановки владельца. NULL допустим. */
void android_lc3_destroy(void *state);
/* Один кадр interleaved stereo PCM16 в 40 байт packet. Возвращает число байтов либо -1. */
int android_lc3_encode(void *state, const int16_t *pcm, uint8_t *packet);
/* Декодер для stream_playback_audio_create_direct. NULL/0 вместо packet/bytes включает восстановление потери.
 * PCM16 interleaved, результат — число сэмплов на канал либо -1. */
int android_lc3_decode(void *state, const uint8_t *packet, size_t bytes, int16_t *pcm);
