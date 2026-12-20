#include "../../cgathui_common/mp3/mp3_listener.h"
#include "../../cgathui_common/mp3/mp3_audio_curve.h"

#include "debug_config.h"
#include "u_async.h"
#include <jni.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <memory>
#include <openssl/rand.h>

extern "C" int android_mp3_listen_send(const uint8_t group[32], const uint8_t peer[32], const uint8_t* payload, size_t size);

namespace {
using namespace Mp3NetworkAudio;

uint64_t clientNonce() {
    uint64_t client = 0;
    if (RAND_bytes(reinterpret_cast<unsigned char*>(&client), sizeof(client)) != 1) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "MP3 listener JNI: cannot generate listener ID"); return 0;
    }
    return client ? client : 1;
}

struct Receiver {
    Sink sink{Rate}; // Секунда истории для локального сдвига часов после смены маршрута.
    Listener listener{sink, [](const Target& target, Bytes payload) {
        return android_mp3_listen_send(target.group.data(), target.peer.data(), payload.data(), payload.size()) == 0;
    }, clientNonce};
};

Receiver* receiver(jlong handle) { return reinterpret_cast<Receiver*>(handle); }

bool copyAddress(JNIEnv* env, jbyteArray src, Address& dst) {
    if (!src || env->GetArrayLength(src) != jsize(dst.size())) return false;
    env->GetByteArrayRegion(src, 0, dst.size(), reinterpret_cast<jbyte*>(dst.data()));
    return !env->ExceptionCheck();
}
}

extern "C" JNIEXPORT jlong JNICALL Java_com_utun_chat_data_Mp3ListenerNative_open(
    JNIEnv* env, jobject, jbyteArray group, jbyteArray peer, jlong session) {
    Target target{};
    target.session = uint64_t(session);
    if (!target.session || !copyAddress(env, group, target.group) || !copyAddress(env, peer, target.peer)) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "MP3 listener JNI: invalid source"); return 0;
    }
    try {
        auto handle = std::make_unique<Receiver>();
        if (!handle->listener.start(target, get_time_us())) return 0;
        return reinterpret_cast<jlong>(handle.release());
    } catch (const std::exception& e) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "MP3 listener JNI: open failed: %s", e.what()); return 0;
    }
}

extern "C" JNIEXPORT jboolean JNICALL Java_com_utun_chat_data_Mp3ListenerNative_receive(
    JNIEnv* env, jobject, jlong handle, jbyteArray message) {
    const auto size = message ? env->GetArrayLength(message) : 0;
    std::array<uint8_t, CHAT_MP3_EVENT_SIZE + CHAT_MP3_MAX_PAYLOAD> bytes;
    if (!handle || size <= CHAT_MP3_EVENT_SIZE || size > jsize(bytes.size())) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "MP3 listener JNI: invalid event bytes=%d", size); return JNI_FALSE;
    }
    env->GetByteArrayRegion(message, 0, size, reinterpret_cast<jbyte*>(bytes.data()));
    if (env->ExceptionCheck()) return JNI_FALSE;
    try {
        if (const auto event = readEvent(Bytes(bytes.data(), size))) receiver(handle)->listener.receive(*event, get_time_us());
        return JNI_TRUE;
    } catch (const std::exception& e) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "MP3 listener JNI: receive failed: %s", e.what()); return JNI_FALSE;
    }
}

extern "C" JNIEXPORT jboolean JNICALL Java_com_utun_chat_data_Mp3ListenerNative_tick(JNIEnv*, jobject, jlong handle) {
    if (!handle) return JNI_FALSE;
    try {
        auto& listener = receiver(handle)->listener;
        listener.tick(get_time_us()); return listener.active();
    } catch (const std::exception& e) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "MP3 listener JNI: tick failed: %s", e.what()); return JNI_FALSE;
    }
}

extern "C" JNIEXPORT jbyteArray JNICALL Java_com_utun_chat_data_Mp3ListenerNative_snapshot(
    JNIEnv* env, jobject, jlong handle, jlongArray values) {
    if (!handle || !values || env->GetArrayLength(values) != 5) return nullptr;
    const auto state = receiver(handle)->listener.snapshot(get_time_us());
    const jlong data[]{jlong(state.phase), jlong(state.position), jlong(state.duration), jlong(state.generation), jlong(state.session)};
    env->SetLongArrayRegion(values, 0, 5, data);
    if (env->ExceptionCheck()) return nullptr;
    const auto title = env->NewByteArray(jsize(state.title.size()));
    if (title && !state.title.empty()) env->SetByteArrayRegion(title, 0, state.title.size(), reinterpret_cast<const jbyte*>(state.title.data()));
    return title;
}

extern "C" JNIEXPORT jboolean JNICALL Java_com_utun_chat_data_Mp3ListenerNative_needsOutput(JNIEnv*, jobject, jlong handle) {
    return handle && !receiver(handle)->sink.idle();
}

extern "C" JNIEXPORT void JNICALL Java_com_utun_chat_data_Mp3ListenerNative_volume(JNIEnv*, jobject, jlong handle, jint percent) {
    if (handle) receiver(handle)->sink.setVolume(mp3VolumeGain(percent));
}

extern "C" JNIEXPORT void JNICALL Java_com_utun_chat_data_Mp3ListenerNative_vadDuck(JNIEnv*, jobject, jlong handle, jint db, jint holdMs) {
    if (handle) receiver(handle)->sink.setVadDuck(db, holdMs);
    else DEBUG_ERROR(DEBUG_CATEGORY_VAD, "MP3 listener JNI: VAD duck without a listener");
}

extern "C" JNIEXPORT void JNICALL Java_com_utun_chat_data_Mp3ListenerNative_reprime(JNIEnv*, jobject, jlong handle) {
    if (handle) receiver(handle)->sink.reprime();
}

extern "C" JNIEXPORT jboolean JNICALL Java_com_utun_chat_data_Mp3ListenerNative_render(
    JNIEnv* env, jobject, jlong handle, jlong presentationUs, jshortArray output, jfloatArray meter) {
    const auto count = output ? env->GetArrayLength(output) : 0;
    const auto channels = meter ? env->GetArrayLength(meter) : 0;
    if (!handle || count <= 0 || count > 2 * jint(OpusFrames) || count % 2 || (meter && channels != 2)) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "MP3 listener JNI: invalid render samples=%d meter channels=%d", count, channels); return JNI_FALSE;
    }
    std::array<float, 2 * OpusFrames> pcm{};
    StereoPeaks peaks;
    receiver(handle)->sink.mix(pcm.data(), unsigned(count / 2), presentationUs, presentationUs, 0, meter ? &peaks : nullptr);
    std::array<jshort, 2 * OpusFrames> samples;
    for (jsize i = 0; i < count; ++i) samples[i] = jshort(std::lround(std::clamp(pcm[i] * 32768.f, -32768.f, 32767.f)));
    env->SetShortArrayRegion(output, 0, count, samples.data());
    if (meter && !env->ExceptionCheck()) {
        const jfloat levels[]{peaks.left, peaks.right};
        env->SetFloatArrayRegion(meter, 0, 2, levels);
    }
    return !env->ExceptionCheck();
}

extern "C" JNIEXPORT void JNICALL Java_com_utun_chat_data_Mp3ListenerNative_stop(JNIEnv*, jobject, jlong handle) {
    if (!handle) return;
    try { receiver(handle)->listener.close(); }
    catch (const std::exception& e) { DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "MP3 listener JNI: stop failed: %s", e.what()); }
}

extern "C" JNIEXPORT void JNICALL Java_com_utun_chat_data_Mp3ListenerNative_destroy(JNIEnv*, jobject, jlong handle) {
    delete receiver(handle);
}
