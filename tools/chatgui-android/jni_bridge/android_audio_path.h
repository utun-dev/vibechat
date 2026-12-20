/* Обмен между рабочим потоком вывода AAudio и микрофонным DSP.
 * Вызовы могут брать блокировку истории. Из аппаратного callback вызывать нельзя. */
#pragma once
#include <cstdint>

// Опора готова каждые 2 мс. Не ждём накопления 10 мс, иначе к моменту захвата может не хватить конца блока.
constexpr unsigned AndroidReferenceFrames = 96;

// Опубликовать AndroidReferenceFrames кадров interleaved stereo на шкале 48 кГц. firstUs — время первого кадра у динамика.
void android_audio_reference(int64_t owner, int device, int64_t firstUs, const int16_t* stereo);
// После остановки устройства убрать оставшуюся опору именно этого поколения.
void android_audio_forget(int64_t owner);
