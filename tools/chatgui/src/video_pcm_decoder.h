/* Отдельный демультиплексор аудиодорожки FFmpeg. Вызвать из фонового потока,
 * при закрытии файла запросить остановку и дождаться выхода. */
#pragma once

#include "video_pcm.h"
#include <QString>
#include <functional>
#include <stop_token>

// ready получает кеш после первой порции PCM, при любой ошибке получает nullptr для перехода на видеочасы.
void decodeVideoPcm(std::stop_token stop, const QString& path, const std::function<void(std::shared_ptr<VideoPcm>)>& ready);
