/* Desktop LC3plus 48 кГц stereo, 1,25 мс. Один codec владеет своим состоянием и используется одним потоком.
 * Библиотека ETSI загружается из каталога приложения или по абсолютному UTUN_LC3PLUS_LIBRARY. */
#pragma once

#include <cstddef>
#include <cstdint>

bool streamLc3Available();
void* streamLc3Create(bool encoder);
void streamLc3Destroy(void* state);

/* Сквозной сдвиг PCM в сэмплах, как сообщает encoder ETSI; -1 при недоступном API. */
int streamLc3EncoderDelay(void* state);

/* PCM interleaved, один кадр на вызов. Encode возвращает длину, decode — число сэмплов на канал. Ошибка <0. */
int streamLc3Encode(void* state, const int16_t* pcm, uint8_t* packet, int kbps = 256, size_t capacity = 40);
int streamLc3Decode(void* state, const uint8_t* packet, size_t bytes, int16_t* pcm);
