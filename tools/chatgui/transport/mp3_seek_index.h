/* Ускорение перемотки потокового MP3 в desktop miniaudio.
 * Подключать после открытия, до запуска sound. Перед закрытием отменить сканирование и ожидающие перемотки. */
#pragma once

#include "miniaudio.h"

#ifdef __cplusplus
extern "C" {
#endif

// Декодер должен быть штатным MP3 потоком resource manager. frames — длительность в исходных PCM-кадрах.
// При отказе sound остаётся рабочим, без индекса. Индекс принадлежит sound и уничтожается вместе с ним.
ma_result chatgui_mp3_index_start(ma_sound* sound, const wchar_t* path, ma_uint64 frames);
ma_result chatgui_mp3_index_share(ma_sound* target, const ma_sound* source); // Два декодера одного файла, один сканер.
void chatgui_mp3_index_cancel(ma_sound* sound); // Прерывает фон и приоритетное сканирование; NULL допустим.
ma_bool32 chatgui_mp3_seek_busy(const ma_sound* sound); // На ресурсном потоке уже исполняется seek.
ma_result chatgui_mp3_prepare_seek(ma_sound* standby, ma_uint64 frame); // Остановленный узел, позиция в кадрах потока.
ma_result chatgui_mp3_seek_ready(const ma_sound* standby, ma_uint32 minimum); // Ждать minimum кадров либо готового конца трека.
void chatgui_mp3_index_interrupt_seek(ma_sound* sound); // Новая цель замещает текущий незавершённый быстрый форвард.

/* Не меняя курсор, скопировать frames готового f32 stereo PCM от следующего кадра, включая звуковой cache.
 * Вызывать под блокировкой рендера. MA_BUSY если окно ещё декодируется. За EOF дополняет нулями. */
ma_result chatgui_mp3_peek_stereo(const ma_sound* sound, float* out, ma_uint32 frames);

#ifdef __cplusplus
}
#endif
