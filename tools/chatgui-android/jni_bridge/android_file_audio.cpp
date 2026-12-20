// Обработка одного 10-мс блока. Один аудиопоток владеет PCM-окном, DSP и переходами.
#include <jni.h>
#include <algorithm>
#include <cmath>
#include <vector>
#include "soundtouch/SoundTouch.h"
#include "video_scrub_audio.h"
#include "debug_config.h"

namespace {
struct FileAudio {
    const int rate, channels, block, capacity;
    const int16_t *pcm;
    VideoScrubAudio scrub;
    soundtouch::SoundTouch tempo;
    std::vector<float> out, tail, feed, steps;
    int source = -1;
    int next = 0;
    double position = 0;
    // Маска событий блока для сводки в FilePlaybackAudio. Нулевой результат означает штатный блок.
    enum Event { Realign = 1, ShortRead = 2, Padding = 4, Switch = 8 };
    int events = 0;

    FileAudio(const int16_t *data, int frames, int hz, int ch)
        : rate(hz), channels(ch), block(hz / 100), capacity(frames), pcm(data), scrub(data, frames, hz, ch),
          out(block * ch), tail(out.size()), feed(out.size()), steps(block) {
        tempo.setSampleRate(rate);
        tempo.setChannels(ch);
        tempo.setSetting(SETTING_USE_QUICKSEEK, 1);
        tempo.setSetting(SETTING_SEQUENCE_MS, 40);
        tempo.setSetting(SETTING_SEEKWINDOW_MS, 12);
    }

    void render(int kind, int cursor, float speed, bool jog, int end, std::vector<float>& dst, const float *ramp = nullptr) {
        if (kind >= 0) {
            scrub.moveTo(cursor, jog);
            scrub.setSpeed(speed);
            scrub.render(dst.data(), block, ramp);
            return;
        }
        tempo.setTempo(std::clamp(speed, .25f, 3.f));
        for (int n = 0; tempo.numSamples() < unsigned(block) && n < 32; ++n) {
            if (next + block > end) events |= Padding;
            for (int i = 0; i < block * channels; ++i)
                feed[i] = next * channels + i < end * channels ? pcm[next * channels + i] / 32768.f : 0.f;
            next += block;
            tempo.putSamples(feed.data(), block);
        }
        const unsigned read = tempo.receiveSamples(dst.data(), block);
        if (read < unsigned(block)) events |= ShortRead;
        std::fill(dst.begin() + read * channels, dst.end(), 0.f);
        position += read * speed;
    }

    float oldSpeed = 1;
    void mix(int cursor, int end, int mode, float speed, bool jog, bool reset, const float *ramp) {
        scrub.setReadableFrames(end);
        const int kind = jog || videoScrubs(VideoAudioMode(mode), speed) ? mode : -2;
        const bool switching = source != kind || reset || (kind < 0 && std::abs(position - cursor) > rate * .08);
        events = 0;
        if (switching) {
            if (!reset) events |= source != kind ? Switch : Realign;
            if (source == -1 || reset) std::fill(tail.begin(), tail.end(), 0.f);
            else render(source, cursor, oldSpeed, jog, end, tail);
            tempo.clear();
            next = cursor;
            position = cursor;
            scrub.reset(VideoAudioMode(mode));
            source = kind;
        }
        render(kind, cursor, speed, jog, end, out, ramp);
        oldSpeed = speed;
        if (switching) {
            // Ввод из тишины занимает 5 мс. Смена алгоритма сохраняет полный 10-мс кроссфейд.
            const int fade = reset ? block / 2 : block;
            for (int i = 0; i < fade; ++i) {
                const float t = float(i) / (fade - 1);
                const float w = t * t * (3.f - 2.f * t);
                for (int c = 0; c < channels; ++c) {
                    const int j = i * channels + c;
                    out[j] = tail[j] + w * (out[j] - tail[j]);
                }
            }
        }
    }
};
}

extern "C" JNIEXPORT jlong JNICALL Java_com_utun_chat_data_FilePlaybackAudio_create(
    JNIEnv *env, jobject, jobject buffer, jint rate, jint channels) {
    auto pcm = static_cast<const int16_t*>(env->GetDirectBufferAddress(buffer));
    const auto bytes = env->GetDirectBufferCapacity(buffer);
    if (!pcm || channels < 1 || channels > 2 || rate < 8000 || rate > 192000 || bytes <= 0 || bytes > 16 * 1024 * 1024 || bytes % (2 * channels)) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "Invalid file PCM window rate=%d channels=%d", rate, channels);
        return 0;
    }
    try { return reinterpret_cast<jlong>(new FileAudio(pcm, int(bytes / (2 * channels)), rate, channels)); }
    catch (...) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "File audio DSP initialization failed");
        return 0;
    }
}

extern "C" JNIEXPORT jboolean JNICALL Java_com_utun_chat_data_FilePlaybackAudio_rebind(
    JNIEnv* env, jobject, jlong handle, jobject buffer, jint delta) {
    auto* audio = reinterpret_cast<FileAudio*>(handle);
    const auto* pcm = static_cast<const int16_t*>(env->GetDirectBufferAddress(buffer));
    if (!audio || !pcm || env->GetDirectBufferCapacity(buffer) != 2LL * audio->capacity * audio->channels) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "Invalid replacement PCM window");
        return JNI_FALSE;
    }
    audio->pcm = pcm;
    audio->next = std::clamp(audio->next - delta, 0, audio->capacity);
    audio->position -= delta;
    audio->scrub.rebind(pcm, delta);
    return JNI_TRUE;
}

extern "C" JNIEXPORT void JNICALL Java_com_utun_chat_data_FilePlaybackAudio_destroy(JNIEnv*, jobject, jlong handle) {
    delete reinterpret_cast<FileAudio*>(handle);
}

extern "C" JNIEXPORT jint JNICALL Java_com_utun_chat_data_FilePlaybackAudio_process(
    JNIEnv *env, jobject, jlong handle, jint cursor, jint end, jint mode, jfloat speed, jboolean jog, jboolean reset,
    jfloatArray steps, jfloatArray output) {
    auto *audio = reinterpret_cast<FileAudio*>(handle);
    if (!audio || cursor < 0 || cursor >= end || end > audio->capacity || mode < 0 || mode > 2 ||
        !std::isfinite(speed) || env->GetArrayLength(output) != int(audio->out.size())) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "Invalid file audio block cursor=%d end=%d mode=%d", cursor, end, mode);
        return -1;
    }
    try {
        if (steps) {
            if (mode != int(VideoAudioMode::Scratch) || jog || env->GetArrayLength(steps) != audio->block) {
                DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "Invalid Scratch ramp mode=%d jog=%d frames=%d", mode, jog, env->GetArrayLength(steps));
                return -1;
            }
            env->GetFloatArrayRegion(steps, 0, audio->block, audio->steps.data());
            if (env->ExceptionCheck()) return -1;
        }
        audio->mix(cursor, end, mode, speed, jog, reset, steps ? audio->steps.data() : nullptr);
        env->SetFloatArrayRegion(output, 0, audio->out.size(), audio->out.data());
        return audio->events;
    } catch (...) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "File audio processing failed");
        return -1;
    }
}
