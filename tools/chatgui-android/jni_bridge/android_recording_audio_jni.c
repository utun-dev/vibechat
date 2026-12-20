/* Компрессор CameraX перед AAC. Handle и direct PCM принадлежат одному audio worker. */
#include <jni.h>
#include <stdint.h>
#include "../../../lib/audio_compressor.h"
#include "../../../lib/debug_config.h"
#include "../../../lib/speex_ns.h"

JNIEXPORT jlong JNICALL Java_com_utun_chat_data_NativeLib_recordingAudioNoiseCreate(
    JNIEnv *env, jobject obj, jint rate, jint channels) {
    (void)env; (void)obj;
    return (jlong)(intptr_t)speex_ns_create_pcm(rate, channels, rate / 100, SPEEX_NS_LIVE_DB);
}

JNIEXPORT void JNICALL Java_com_utun_chat_data_NativeLib_recordingAudioNoiseClose(JNIEnv *env, jobject obj, jlong handle) {
    (void)env; (void)obj;
    speex_ns_destroy((struct speex_ns *)(intptr_t)handle);
}

JNIEXPORT jlong JNICALL Java_com_utun_chat_data_NativeLib_recordingAudioCompressorCreate(
    JNIEnv *env, jobject obj, jint rate, jint channels, jboolean enabled, jint max_gain_db, jint rise_rate) {
    (void)env; (void)obj;
    struct audio_compressor *ac = audio_compressor_create();
    if (!ac || audio_compressor_configure_live(ac, rate, channels, enabled, max_gain_db, rise_rate, 0, 0)) {
        audio_compressor_destroy(ac);
        DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "camera microphone compressor setup failed rate=%d ch=%d", rate, channels);
        return 0;
    }
    DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "camera microphone compressor rate=%d ch=%d enabled=%d effective=%d max_gain=%ddB rise=%d",
               rate, channels, !!enabled, audio_compressor_is_enabled(ac), max_gain_db, rise_rate);
    return (jlong)(intptr_t)ac;
}

JNIEXPORT jboolean JNICALL Java_com_utun_chat_data_NativeLib_recordingAudioCompressorProcess(
    JNIEnv *env, jobject obj, jlong handle, jlong noise, jobject buffer, jint bytes) {
    (void)obj;
    void *pcm = buffer ? (*env)->GetDirectBufferAddress(env, buffer) : NULL;
    if (!handle || !pcm || ((uintptr_t)pcm & 1u) || bytes <= 0 || bytes % 2 ||
        (*env)->GetDirectBufferCapacity(env, buffer) < bytes) {
        DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "camera microphone compressor invalid PCM bytes=%d handle=%d", bytes, handle != 0);
        return JNI_FALSE;
    }
    if (noise && speex_ns_process_delayed((struct speex_ns *)(intptr_t)noise, pcm, bytes / 2)) return JNI_FALSE;
    return audio_compressor_process_pcm((struct audio_compressor *)(intptr_t)handle, pcm, (size_t)bytes / 2) == 0;
}

JNIEXPORT void JNICALL Java_com_utun_chat_data_NativeLib_recordingAudioCompressorClose(JNIEnv *env, jobject obj, jlong handle) {
    (void)env; (void)obj;
    if (!handle) return;
    struct audio_compressor *ac = (struct audio_compressor *)(intptr_t)handle;
    uint32_t clips = audio_compressor_clip_count(ac);
    float gain = audio_compressor_gain_db(ac);
    if (clips) DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "camera microphone compressor clipped samples=%u final_gain=%.1fdB", clips, gain);
    else DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "camera microphone compressor complete gain=%.1fdB", gain);
    audio_compressor_destroy(ac);
}
