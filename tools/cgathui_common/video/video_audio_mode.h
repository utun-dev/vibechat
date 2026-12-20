/* Выбор обработки звука SloMo. При управлении от видеочасов GUI задаёт позицию исходного PCM. */
#pragma once

enum class VideoAudioMode { Repeat, Scratch, Stretch };

// true — читать вокруг курсора видео, false — использовать часы SoundTouch.
inline bool videoScrubs(VideoAudioMode mode, float speed) {
    return mode == VideoAudioMode::Scratch || speed < (mode == VideoAudioMode::Stretch ? 1.f : .25f);
}
