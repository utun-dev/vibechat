/* JNI live media: session IDs для ядра. Playback DSP принадлежит audio worker; mixer берёт готовый PCM.
 * Только output map/clock сериализуются StreamMixedPlayback lock; release выполняет audio worker после detach. */
#ifdef __ANDROID__
#include <jni.h>
#include <android/hardware_buffer_jni.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <sys/resource.h>
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>

#include "../../../lib/debug_config.h"
#include "../../../lib/mem.h"
#include "../../../lib/strbuf.h"
#include "../../../lib/u_async.h"
#include "../../../lib/opus_codec.h"
#include "../../../lib/audio_compressor.h"
#include "../libutun_lite/stream_bridge.h"
#include "android_stream_lc3plus.h"
#include "../../../src/stream/stream_media.h"
#include "../../../src/stream/stream_media_buffer.h"
#include "../../../src/stream/stream_viewer.h"
#include "../../../src/stream/stream_playback_clock.h"
#include "../../../src/stream/stream_playback_audio.h"

enum { STREAM_AUDIO_CHANNELS = 2, STREAM_AUDIO_FRAMES = 960, STREAM_AUDIO_SAMPLES = 1920 };

/* Общий импорт без копирования. Камера читает OES, плеер пишет в RGBA через FBO. */
JNIEXPORT jboolean JNICALL Java_com_utun_chat_data_StreamStripeGraphics_bindBuffer(
        JNIEnv *env, jobject self, jobject buffer, jint texture, jint target) {
    (void)self;
    EGLDisplay display = eglGetCurrentDisplay();
    AHardwareBuffer *hardware = AHardwareBuffer_fromHardwareBuffer(env, buffer);
    PFNEGLGETNATIVECLIENTBUFFERANDROIDPROC client = (void *)eglGetProcAddress("eglGetNativeClientBufferANDROID");
    PFNEGLCREATEIMAGEKHRPROC create = (void *)eglGetProcAddress("eglCreateImageKHR");
    PFNEGLDESTROYIMAGEKHRPROC destroy = (void *)eglGetProcAddress("eglDestroyImageKHR");
    PFNGLEGLIMAGETARGETTEXTURE2DOESPROC bind_image = (void *)eglGetProcAddress("glEGLImageTargetTexture2DOES");
    if (!hardware || display == EGL_NO_DISPLAY || !client || !create || !destroy || !bind_image) {
        DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "video texture import unavailable: buffer=%d display=%d extensions=%d%d%d%d",
                    !!hardware, display != EGL_NO_DISPLAY, !!client, !!create, !!destroy, !!bind_image);
        return JNI_FALSE;
    }
    EGLImageKHR image = create(display, EGL_NO_CONTEXT, EGL_NATIVE_BUFFER_ANDROID, client(hardware), NULL);
    if (image == EGL_NO_IMAGE_KHR) {
        DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "video EGLImage import failed: EGL error=0x%x", eglGetError());
        return JNI_FALSE;
    }
    glBindTexture(target, texture);
    bind_image(target, image);
    GLenum error = glGetError();
    if (!destroy(display, image)) {
        DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "video EGLImage release failed: EGL error=0x%x", eglGetError());
        return JNI_FALSE;
    }
    if (error != GL_NO_ERROR) {
        DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "video texture bind failed texture=%d GL error=0x%x", texture, error);
        return JNI_FALSE;
    }
    return JNI_TRUE;
}

/* Kotlin использует тот же фильтр video и log hook, что и native-диагностика. */
JNIEXPORT jboolean JNICALL Java_com_utun_chat_data_NativeLib_videoTraceEnabled(JNIEnv *env, jobject obj) {
    (void)env; (void)obj;
    return debug_should_output(DEBUG_LEVEL_TRACE, DEBUG_CATEGORY_VIDEO) ? JNI_TRUE : JNI_FALSE;
}
JNIEXPORT void JNICALL Java_com_utun_chat_data_NativeLib_videoLog(JNIEnv *env, jobject obj, jboolean trace, jstring message) {
    (void)obj;
    debug_level_t level = trace ? DEBUG_LEVEL_TRACE : DEBUG_LEVEL_DEBUG;
    if (!debug_should_output(level, DEBUG_CATEGORY_VIDEO)) return;
    if (!message) { DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "video log missing message"); return; }
    const char *text = (*env)->GetStringUTFChars(env, message, NULL);
    if (!text) { DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "video log string access failed"); return; }
    if (trace) { DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "%s", text); }
    else { DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "%s", text); }
    (*env)->ReleaseStringUTFChars(env, message, text);
}

struct android_stream_encoder {
    opus_codec_encoder_t *opus;
    void *lc3plus;
    struct audio_compressor *compressor;
    unsigned block_frames; /* Неизменно до join загрузчика. */
    pthread_t loader;
    int loader_started, vad_enabled;
    _Atomic(struct audio_compressor_vad *) detector; /* Загрузчик публикует один раз, обрабатывает только audio worker. */
    int compressor_enabled, max_gain_db, rise_rate;
    uint64_t frames;
    uint32_t reported_clips;
};

static int read_stream_group(JNIEnv *env, jbyteArray group, struct stream_address *key) {
    if (!group || (*env)->GetArrayLength(env, group) != SC_PUBKEY_SIZE) return -1;
    (*env)->GetByteArrayRegion(env, group, 0, SC_PUBKEY_SIZE, (jbyte*)key->ed);
    return (*env)->ExceptionCheck(env) || !stream_address_set(*key) ? -1 : 0;
}
JNIEXPORT jboolean JNICALL Java_com_utun_chat_data_NativeLib_nativeStreamOpen(
    JNIEnv *env, jobject obj, jlong id, jbyteArray group, jbyteArray source, jint width, jint height, jint rotation, jboolean audio,
    jlong epoch, jint codec, jboolean fast_video, jint stripes) {
    (void)obj;
    struct stream_address address = {{0}}, group_key;
    if (read_stream_group(env, group, &group_key)) { DEBUG_WARN(DEBUG_CATEGORY_STREAM, "Android invalid stream group"); return JNI_FALSE; }
    if (source) {
        if ((*env)->GetArrayLength(env, source) != SC_PUBKEY_SIZE) {
            DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "Android stream source length invalid"); return JNI_FALSE;
        }
        (*env)->GetByteArrayRegion(env, source, 0, SC_PUBKEY_SIZE, (jbyte*)address.ed);
        if ((*env)->ExceptionCheck(env) || !stream_address_set(address)) {
            DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "Android stream source key unavailable"); return JNI_FALSE;
        }
    }
    return android_stream_open_profile((uint64_t)id, group_key, address, width, height, rotation, audio, (uint64_t)epoch, codec, fast_video, stripes) == 0;
}

JNIEXPORT jboolean JNICALL Java_com_utun_chat_data_NativeLib_nativeStreamWatch(JNIEnv *env, jobject obj, jbyteArray group) {
    (void)obj;
    struct stream_address key = {{0}};
    if (group && read_stream_group(env, group, &key)) { DEBUG_WARN(DEBUG_CATEGORY_STREAM, "Android invalid stream watch group"); return JNI_FALSE; }
    return android_stream_watch(key) == 0;
}

/* Ключевые и отложенные полосы используют тот же полный размер кадра, что и прямой слот MediaCodec. */
JNIEXPORT jint JNICALL Java_com_utun_chat_data_NativeLib_streamStripe(
    JNIEnv *env, jobject obj, jlong id, jlong pts, jboolean key, jboolean full, jbyteArray data, jlong revision,
    jint width, jint height, jint rotation, jboolean audio, jint codec, jint count, jint lane, jlong sensor_us, jlong input_us) {
    (void)obj;
    if (!data || pts < 0 || revision <= 0 || revision > UINT32_MAX || rotation < 0 || rotation > 270 || rotation % 90 ||
        width < 16 || width > 4096 || height < 16 || height > 4096 || (width | height) % 2 ||
        codec < STREAM_MEDIA_H264 || codec > STREAM_MEDIA_AV1 || count < 1 || count > STREAM_MEDIA_STRIPES_MAX || lane < 0 || lane >= count) {
        DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "Invalid stream stripe %d/%d codec=%d size=%dx%d rotation=%d revision=%lld pts=%lld data=%d",
                    lane, count, codec, width, height, rotation, (long long)revision, (long long)pts, data != NULL);
        return -1;
    }
    struct stream_media_format format = {width, height, rotation, codec, android_stream_audio_codec(audio, count), revision, .stripes = count};
    jsize size = (*env)->GetArrayLength(env, data);
    jbyte *bytes = (*env)->GetByteArrayElements(env, data, NULL);
    if (!bytes) { DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "Stripe bytes unavailable"); return -1; }
    // Время от готовности первой полосы до передачи последней в publisher включает и оставшееся считывание сенсора.
    struct stream_latency_source timing = {.captured = sensor_us, .input = input_us, .process = input_us, .encoded = stream_latency_now()};
    int result = android_stream_stripe(id, lane, pts, key, full, (const uint8_t *)bytes, size, format, sensor_us > 0 ? &timing : NULL);
    (*env)->ReleaseByteArrayElements(env, data, bytes, JNI_ABORT);
    return result;
}

JNIEXPORT jint JNICALL Java_com_utun_chat_data_NativeLib_nativeStreamFeed(
    JNIEnv *env, jobject obj, jlong id, jboolean video, jlong pts, jboolean key, jbyteArray data,
    jlong revision, jint width, jint height, jint rotation, jboolean audio, jint video_codec, jboolean vad_active, jboolean single_stripe) {
    (void)obj;
    if (!data || pts < 0 || (video && (revision <= 0 || revision > UINT32_MAX || width <= 0 || width > 4096
        || height <= 0 || height > 4096 || rotation < 0 || rotation > 270 || rotation % 90))) { DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "JNI stream feed missing data/invalid PTS"); return -1; }
    jsize length = (*env)->GetArrayLength(env, data);
    jbyte *bytes = (*env)->GetByteArrayElements(env, data, NULL);
    if (!bytes) { DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "JNI stream feed array access failed"); return -1; }
    struct stream_media_format format = {(uint16_t)width, (uint16_t)height, (uint16_t)rotation,
        (uint8_t)video_codec, android_stream_audio_codec(audio, !!single_stripe), (uint32_t)revision, .stripes = !!single_stripe};
    if (video && (video_codec < STREAM_MEDIA_H264 || video_codec > STREAM_MEDIA_H266)) {
        DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "JNI video codec invalid id=%d", video_codec);
        (*env)->ReleaseByteArrayElements(env, data, bytes, JNI_ABORT); return -1;
    }
    int result = android_stream_feed((uint64_t)id, video, (uint64_t)pts, key, (const uint8_t *)bytes, (size_t)length,
                                     video ? &format : NULL, vad_active != JNI_FALSE);
    if (!video && result >= 0) stream_playback_audio_source_vad(vad_active != JNI_FALSE, stream_latency_now());
    (*env)->ReleaseByteArrayElements(env, data, bytes, JNI_ABORT);
    return result;
}

/* Заимствуем слот MediaCodec до возврата feed. Код 2 передаёт length-prefixed AU обычному нормализатору. */
JNIEXPORT jint JNICALL Java_com_utun_chat_data_NativeLib_streamFeedDelta(
    JNIEnv *env, jobject obj, jlong id, jlong pts, jobject buffer, jint offset, jint length,
    jlong revision, jint width, jint height, jint rotation, jboolean audio, jint codec,
    jint stripes, jint lane, jlong sensor_us, jlong input_us) {
    (void)obj;
    const uint8_t *base = (*env)->GetDirectBufferAddress(env, buffer);
    jlong capacity = (*env)->GetDirectBufferCapacity(env, buffer);
    if (!base || offset < 0 || length <= 0 || length > STREAM_MEDIA_MAX_FRAME || (jlong)offset + length > capacity ||
        pts < 0 || revision <= 0 || revision > UINT32_MAX || width <= 0 || width > 4096 ||
        height <= 0 || height > 4096 || rotation < 0 || rotation > 270 || rotation % 90 ||
        codec < STREAM_MEDIA_H264 || codec > STREAM_MEDIA_AV1 || stripes < 0 || stripes > STREAM_MEDIA_STRIPES_MAX ||
        lane < 0 || lane >= (stripes ? stripes : 1)) {
        DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "Invalid direct video codec=%d lane=%d/%d offset=%d length=%d capacity=%lld",
                    codec, lane, stripes, offset, length, (long long)capacity);
        return -1;
    }
    const uint8_t *data = base + offset;
    /* VP9 и AV1 передаются без NAL-разметки. */
    if (codec == STREAM_MEDIA_H264 || codec == STREAM_MEDIA_H265) {
        unsigned zeros = 0, headers = 0;
        for (int i = 0; i < length; ++i) {
            if (!data[i]) { ++zeros; continue; }
            if (data[i] == 1 && zeros >= 2) {
                if (++i == length || data[i] & 0x80 || (codec == STREAM_MEDIA_H265 && i + 1 >= length)) {
                    DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "Invalid NAL header codec=%d offset=%d", codec, i);
                    return -1;
                }
                ++headers;
            } else if (!headers) return 2;
            zeros = 0;
        }
        if (!headers) return 2;
    }
    struct stream_media_format format = {(uint16_t)width, (uint16_t)height, (uint16_t)rotation, (uint8_t)codec,
        android_stream_audio_codec(audio, stripes), (uint32_t)revision, .stripes = (uint8_t)stripes};
    if (stripes) {
        struct stream_latency_source timing = {.captured = sensor_us, .input = input_us, .process = input_us, .encoded = stream_latency_now()};
        return android_stream_stripe(id, lane, pts, 0, 0, data, (size_t)length, format, sensor_us > 0 ? &timing : NULL);
    }
    return android_stream_feed((uint64_t)id, 1, (uint64_t)pts, 0, data, (size_t)length, &format, 0);
}

JNIEXPORT void JNICALL Java_com_utun_chat_data_NativeLib_nativeStreamStop(JNIEnv *env, jobject obj, jlong id) {
    (void)env; (void)obj; android_stream_stop((uint64_t)id);
}

JNIEXPORT jboolean JNICALL Java_com_utun_chat_data_NativeLib_nativeStreamSetAudioEnabled(
    JNIEnv *env, jobject obj, jlong id, jboolean enabled) {
    (void)env; (void)obj;
    int result = android_stream_set_audio_enabled((uint64_t)id, enabled != JNI_FALSE);
    if (!result && !enabled) stream_playback_audio_source_vad(0, stream_latency_now());
    return result == 0;
}

JNIEXPORT jlongArray JNICALL Java_com_utun_chat_data_NativeLib_nativeStreamTxStats(JNIEnv *env, jobject obj, jlong id) {
    (void)obj; struct android_stream_tx_stats s;
    if (android_stream_tx_snapshot((uint64_t)id, &s) < 0) return NULL;
    jlong values[15 + STREAM_BUFFER_POSITION_PEERS * 7] = {s.sample_us, s.video_bytes, s.audio_bytes, s.stream_bytes, s.transport_bytes,
        s.inflight_bytes, s.acked_1s, s.total_bytes, s.connections, s.buffer.first, s.buffer.head, s.buffer.total, s.buffer.count,
        s.source_overloaded, s.video_bitrate};
    for (unsigned i = 0; i < s.buffer.count; i++) {
        unsigned offset = 15 + i * 7;
        for (unsigned j = 0; j < 4; j++) values[offset + j] = (jlong)stream_read_be(s.buffer.peers[i].peer.ed + j * 8, 8);
        values[offset + 4] = s.buffer.peers[i].worst;
        values[offset + 5] = s.buffer.peers[i].best;
        values[offset + 6] = s.buffer.peers[i].subflows;
    }
    jsize count = 15 + s.buffer.count * 7;
    jlongArray result = (*env)->NewLongArray(env, count);
    if (result) (*env)->SetLongArrayRegion(env, result, 0, count, values);
    else DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "JNI TX stats allocation failed");
    return result;
}

JNIEXPORT jint JNICALL Java_com_utun_chat_data_NativeLib_nativeStreamVideoRate(
    JNIEnv *env, jobject obj, jlong id, jboolean automatic, jint nominal, jint minimum) {
    (void)env; (void)obj;
    return android_stream_video_rate((uint64_t)id, automatic != JNI_FALSE, nominal, minimum);
}

JNIEXPORT jbyteArray JNICALL Java_com_utun_chat_data_NativeLib_nativeStreamPull(
    JNIEnv *env, jobject obj, jlong id, jlong position, jint video, jlong audio_ahead, jint records) {
    (void)obj;
    if (android_stream_read_request((uint64_t)id, position, (unsigned)video, audio_ahead, (unsigned)records) < 0) return NULL;
    size_t length = 0; uint8_t *data = android_stream_pull((uint64_t)id, &length);
    if (!data) return NULL;
    jbyteArray output = (*env)->NewByteArray(env, (jsize)length);
    if (output) (*env)->SetByteArrayRegion(env, output, 0, (jsize)length, (const jbyte *)data);
    else DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "JNI stream pull array allocation failed bytes=%zu", length);
    u_free(data); return output;
}

JNIEXPORT jlongArray JNICALL Java_com_utun_chat_data_NativeLib_nativeStreamStatus(JNIEnv *env, jobject obj, jlong id) {
    (void)obj;
    struct stream_media_status status;
    if (android_stream_get_status((uint64_t)id, &status) < 0) return NULL;
    const struct stream_startup_queue *hop = &status.startup.single;
    const uint64_t drained = status.startup.drained_ms;
    /* Kotlin сравнивает возраст замера с длительностью запуска. Начала отсчёта часов C и JVM могут различаться. */
    jlong values[] = {status.ready_us, status.video_us, status.audio_us, status.start_us, (jlong)status.generation,
        status.initialized | (status.audio_enabled << 1) | (status.finished << 2) | (status.video_ended << 3) | (status.audio_ended << 4),
        status.video_stripes, status.audio_codec, drained ? (jlong)(get_time_tb() / 10 - drained) : -1,
        (jlong)hop->handle, (jlong)hop->peer_epoch, (jlong)hop->local_epoch, status.local_source};
    const jsize count = sizeof(values) / sizeof(values[0]);
    jlongArray result = (*env)->NewLongArray(env, count);
    if (result) (*env)->SetLongArrayRegion(env, result, 0, count, values);
    else DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "JNI media status allocation failed");
    return result;
}

/* UTF-8 передаётся байтами: имена с supplementary Unicode не являются modified UTF-8 JNI. */
JNIEXPORT jbyteArray JNICALL Java_com_utun_chat_data_NativeLib_nativeStreamTelemetry(JNIEnv *env, jobject obj, jlong id) {
    (void)obj;
    struct stream_viewer_telemetry t;
    if (android_stream_get_telemetry((uint64_t)id, &t) < 0) return NULL;
    struct strbuf json = strbuf_new(); int ok = strbuf_addf(&json, "{\"self\":") >= 0;
    if (ok) ok = strbuf_add_json_string(&json, t.names[t.chain.count]) >= 0;
    if (ok) ok = strbuf_addf(&json, ",\"lag_ms\":%llu,\"lag_valid\":%s,\"waiting_live\":%s,\"nodes\":[",
        (unsigned long long)t.live_lag_ms, t.live_lag_valid ? "true" : "false", t.live_waiting_key ? "true" : "false") >= 0;
    for (unsigned i = 0; ok && i < t.chain.count; i++) {
        const struct stream_telemetry_row *r = &t.chain.rows[i];
        ok = strbuf_addf(&json, "%s{\"name\":", i ? "," : "") >= 0
            && strbuf_add_json_string(&json, t.names[i]) >= 0
            && strbuf_addf(&json, ",\"us\":%llu,\"frames\":%u,\"flags\":%u,\"age\":%u}",
                (unsigned long long)r->buffered_us, r->frames, r->flags, r->age_ms) >= 0;
    }
    if (ok) ok = strbuf_addf(&json, "]}") >= 0;
    char *data = ok ? strbuf_detach(&json) : NULL; strbuf_free(&json);
    if (!data) { DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "JNI stream telemetry JSON allocation failed"); return NULL; }
    size_t length = strlen(data);
    jbyteArray result = (*env)->NewByteArray(env, (jsize)length);
    if (result) (*env)->SetByteArrayRegion(env, result, 0, (jsize)length, (const jbyte *)data);
    else DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "JNI stream telemetry array allocation failed bytes=%zu", length);
    u_free(data); return result;
}

JNIEXPORT jboolean JNICALL Java_com_utun_chat_data_NativeLib_nativeStreamResync(JNIEnv *env, jobject obj, jlong id) {
    (void)env; (void)obj; return android_stream_resync((uint64_t)id) == 0;
}

JNIEXPORT jlong JNICALL Java_com_utun_chat_data_NativeLib_streamSignalCreate(JNIEnv *env, jobject obj, jlong id) {
    (void)env; (void)obj; return (jlong)(intptr_t)android_stream_signal_create((uint64_t)id);
}
JNIEXPORT void JNICALL Java_com_utun_chat_data_NativeLib_streamSignalNotify(JNIEnv *env, jobject obj, jlong handle) {
    (void)env; (void)obj; android_stream_signal_notify((struct android_stream_signal *)(intptr_t)handle);
}
JNIEXPORT jint JNICALL Java_com_utun_chat_data_NativeLib_streamSignalWait(JNIEnv *env, jobject obj, jlong handle, jint ms) {
    (void)env; (void)obj; return android_stream_signal_wait((struct android_stream_signal *)(intptr_t)handle, (unsigned)ms);
}
JNIEXPORT void JNICALL Java_com_utun_chat_data_NativeLib_streamSignalClose(JNIEnv *env, jobject obj, jlong handle) {
    (void)env; (void)obj; android_stream_signal_destroy((struct android_stream_signal *)(intptr_t)handle);
}

struct android_stream_playback {
    struct stream_playback_clock clock;
    struct stream_playback_state state;
    struct stream_playback_audio *audio;
    int64_t position, time_us;
    atomic_int finished;
    uint64_t end_frame;
    int local_source, direct_codec;
    unsigned skipped_preroll; /* Пакеты LC3plus до нужного декодеру интервала прогрева. */
};

/* В режиме низкой задержки LC3plus держит три периода 10-мс микшера, Opus — три пакета.
 * Те же интервалы задаёт streamJoinPts при выборе точки входа в эфир. */
static unsigned playback_buffer_ms(int direct_codec, int mode) {
    if (!direct_codec || mode != STREAM_PLAYBACK_LOW_LATENCY) return stream_playback_prefill_ms(mode);
    return direct_codec == STREAM_MEDIA_LC3PLUS_STEREO ? 30 : 3 * STREAM_AUDIO_FRAMES / 48;
}

JNIEXPORT jlong JNICALL Java_com_utun_chat_data_NativeLib_nativeStreamPlaybackCreate(
    JNIEnv *env, jobject obj, jlong id, jlong pts, jboolean audio, jboolean low_latency, jint stripes, jint codec, jboolean local) {
    (void)env; (void)obj;
    if (pts < 0 || stripes < 0 || stripes > STREAM_MEDIA_STRIPES_MAX) {
        DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "JNI playback invalid start pts=%lld stripes=%d", (long long)pts, stripes);
        return 0;
    }
    struct android_stream_playback *p = u_calloc(1, sizeof(*p));
    if (!p) { DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "JNI playback allocation failed"); return 0; }
    /* Тот же снимок статуса, что и у reader. Повторный запрос мог увидеть следующую generation. */
    p->local_source = local;
    if (audio && (codec == STREAM_MEDIA_LC3PLUS_STEREO || (stripes > 0 && codec == STREAM_MEDIA_OPUS_STEREO)))
        p->direct_codec = codec;
    stream_playback_clock_reset(&p->clock, (uint64_t)id);
    int mode = low_latency ? STREAM_PLAYBACK_LOW_LATENCY : STREAM_PLAYBACK_LOW_GLITCHES;
    stream_playback_clock_set_mode(&p->clock, mode); p->position = pts; p->time_us = -1;
    atomic_init(&p->finished, 0);
    if (audio) {
        unsigned buffer_ms = playback_buffer_ms(p->direct_codec, mode);
        if (p->direct_codec == STREAM_MEDIA_LC3PLUS_STEREO) {
            void *decoder = android_lc3_create(0);
            if (decoder) {
                p->audio = stream_playback_audio_create_direct(pts, buffer_ms, STREAM_MEDIA_LC3PLUS_SAMPLES,
                    decoder, android_lc3_decode, android_lc3_destroy);
                if (!p->audio) android_lc3_destroy(decoder);
            }
        } else p->audio = p->direct_codec ? stream_playback_audio_create_opus_direct(pts, buffer_ms) : stream_playback_audio_create(pts, buffer_ms);
        if (!p->audio) {
            DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "Android playback decoder initialization failed codec=%d", codec);
            u_free(p); return 0;
        }
        DEBUG_INFO(DEBUG_CATEGORY_STREAM, "Android playback id=%llu stripes=%u codec=%s output=%s prefill_ms=%u",
            (unsigned long long)id, (unsigned)stripes, codec == STREAM_MEDIA_LC3PLUS_STEREO ? "LC3plus" : "Opus",
            p->direct_codec ? "direct" : "SoundTouch", buffer_ms);
        stream_playback_audio_set_meter(p->audio, android_stream_audio_meter((uint64_t)id));
    }
    return (jlong)(intptr_t)p;
}

JNIEXPORT jboolean JNICALL Java_com_utun_chat_data_NativeLib_streamPlaybackAdvanceStart(
    JNIEnv *env, jobject obj, jlong handle, jlong pts) {
    (void)env; (void)obj;
    struct android_stream_playback *p = (struct android_stream_playback *)(intptr_t)handle;
    if (!p || !p->direct_codec || p->time_us >= 0 || p->finished || stream_playback_audio_advance_start(p->audio, pts) < 0) {
        DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "Android playback initial advance refused pts=%lld position=%lld direct=%d started=%d",
            (long long)pts, (long long)(p ? p->position : -1), p && p->direct_codec, p && p->time_us >= 0);
        return JNI_FALSE;
    }
    p->position = pts;
    return JNI_TRUE;
}

JNIEXPORT jboolean JNICALL Java_com_utun_chat_data_NativeLib_streamPlaybackBuffering(JNIEnv *env, jobject obj, jlong handle) {
    (void)env; (void)obj; struct android_stream_playback *p = (struct android_stream_playback *)(intptr_t)handle;
    return p && stream_playback_audio_buffering(p->audio) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jint JNICALL Java_com_utun_chat_data_NativeLib_nativeStreamPlaybackFeed(
    JNIEnv *env, jobject obj, jlong handle, jlong pts, jbyteArray packet, jboolean vad_active) {
    (void)obj; struct android_stream_playback *p = (struct android_stream_playback *)(intptr_t)handle;
    if (!p || !p->audio || !packet) { DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "JNI playback feed invalid handle/packet"); return -1; }
    jsize length = (*env)->GetArrayLength(env, packet); uint8_t bytes[1275];
    if (length <= 0 || length > (jsize)sizeof(bytes)) { DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "JNI playback packet size=%d", length); return -1; }
    if (p->direct_codec == STREAM_MEDIA_LC3PLUS_STEREO && stream_playback_audio_next_pts(p->audio) < 0 && !p->finished) {
        // Пока нет первого пакета, позиция звука совпадает с точкой входа. Оставляем тот же прогрев, что и при seek в ядре.
        const unsigned duration = stream_media_audio_duration_us(p->direct_codec);
        if (stream_media_lc3plus_bytes_valid(length) && pts >= 0 && pts <= p->position - STREAM_MEDIA_LC3PLUS_PREROLL_US - duration) {
            ++p->skipped_preroll;
            return 0;
        }
        DEBUG_INFO(DEBUG_CATEGORY_STREAM, "Android LC3plus preroll start_us=%lld first_packet_us=%lld skipped_packets=%u",
                   (long long)p->position, (long long)pts, p->skipped_preroll);
        p->skipped_preroll = 0;
    }
    (*env)->GetByteArrayRegion(env, packet, 0, length, (jbyte *)bytes);
    if ((*env)->ExceptionCheck(env)) { DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "JNI playback packet access failed"); return -1; }
    return stream_playback_audio_feed_timed(p->audio, pts, bytes, (size_t)length, NULL, 0, vad_active != JNI_FALSE);
}

JNIEXPORT jint JNICALL Java_com_utun_chat_data_NativeLib_nativeStreamPlaybackPrepare(JNIEnv *env, jobject obj, jlong handle) {
    (void)env; (void)obj; struct android_stream_playback *p = (struct android_stream_playback *)(intptr_t)handle;
    if (!p) { DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "JNI playback prepare invalid handle"); return -1; }
    if (!p->audio) return 0;
    stream_playback_audio_set_tempo(p->audio, p->clock.tempo_milli);
    return stream_playback_audio_prepare(p->audio);
}

JNIEXPORT jint JNICALL Java_com_utun_chat_data_NativeLib_nativeStreamPlaybackBuffered(JNIEnv *env, jobject obj, jlong handle) {
    (void)env; (void)obj; struct android_stream_playback *p = (struct android_stream_playback *)(intptr_t)handle;
    return p && p->audio ? (jint)stream_playback_audio_buffered(p->audio) : 0;
}

JNIEXPORT jint JNICALL Java_com_utun_chat_data_NativeLib_nativeStreamPlaybackRender(
    JNIEnv *env, jobject obj, jlong handle, jshortArray output, jint frames, jboolean allow_gap, jintArray result) {
    (void)obj; struct android_stream_playback *p = (struct android_stream_playback *)(intptr_t)handle;
    if (!p || !p->audio || !output || frames <= 0 || frames > 8192 || (*env)->GetArrayLength(env, output) < frames * 2 ||
        !result || (*env)->GetArrayLength(env, result) < 4) {
        DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "JNI playback PCM invalid frames=%d", frames); return -1;
    }
    int16_t pcm[8192 * 2];
    struct stream_playback_audio_render rendered;
    if (stream_playback_audio_render_block(p->audio, pcm, (unsigned)frames, allow_gap, &rendered) < 0) return -1;
    if (p->finished && !p->end_frame && stream_playback_audio_empty(p->audio))
        p->end_frame = stream_playback_audio_last_media_frame(p->audio) + 1; /* 0 — конец ещё не поставлен устройству. */
    jint counts[] = {(jint)rendered.media, (jint)rendered.lead, (jint)rendered.tail, rendered.underrun};
    (*env)->SetIntArrayRegion(env, result, 0, 4, counts);
    int count = (int)(rendered.media + rendered.lead + rendered.tail);
    if (count && !(*env)->ExceptionCheck(env)) (*env)->SetShortArrayRegion(env, output, 0, count * 2, pcm);
    if ((*env)->ExceptionCheck(env)) { DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "JNI playback PCM copy failed"); return -1; }
    return count;
}

JNIEXPORT jlongArray JNICALL Java_com_utun_chat_data_NativeLib_nativeStreamPlaybackUpdate(
    JNIEnv *env, jobject obj, jlong handle, jlong now, jlong played, jlong ready, jlong guard, jboolean starved, jboolean low_latency, jboolean source_finished) {
    (void)obj; struct android_stream_playback *p = (struct android_stream_playback *)(intptr_t)handle;
    if (!p || now < 0 || played < 0 || ready < 0) { DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "JNI playback clock invalid input"); return NULL; }
    int mode = low_latency ? STREAM_PLAYBACK_LOW_LATENCY : STREAM_PLAYBACK_LOW_GLITCHES;
    if (p->clock.mode != mode) {
        stream_playback_clock_set_mode(&p->clock, mode);
        if (p->audio) {
            unsigned ms = playback_buffer_ms(p->direct_codec, mode);
            /* В прямом режиме переключаем цель без сброса PCM. Для обычного плеера сохраняем прежнее поведение. */
            int result = p->direct_codec ? stream_playback_audio_set_target_frames(p->audio, ms * 48)
                                        : stream_playback_audio_set_buffer_ms(p->audio, ms);
            if (result < 0) {
                DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "Android playback failed to set PCM target=%u ms", ms);
                return NULL;
            }
            DEBUG_INFO(DEBUG_CATEGORY_STREAM, "Android playback policy low_latency=%d direct_codec=%d target_ms=%u",
                       low_latency, p->direct_codec, ms);
        }
        if (!p->audio) p->time_us = now;
    }
    int64_t pending = 0;
    int audio_done = p->finished && p->end_frame && (uint64_t)played >= p->end_frame - 1;
    if (p->audio && !audio_done) {
        int64_t position = stream_playback_audio_position(p->audio, (uint64_t)played);
        if (!p->local_source) stream_playback_audio_observe_vad(p->audio, played ? position : -1, stream_latency_now());
        if (position > p->position) p->position = position;
        pending = stream_playback_audio_pending_gain(p->audio, (uint64_t)played);
    } else if (p->audio) stream_playback_audio_observe_vad(p->audio, -1, stream_latency_now());
    if ((!p->audio || audio_done) && p->time_us >= 0 && !starved) {
        int64_t elapsed = now - p->time_us;
        if (elapsed < 0) { DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "JNI playback wall clock regressed"); return NULL; }
        int64_t proposed = p->position + elapsed * p->clock.tempo_milli / 1000;
        if (p->clock.prefilling) {
            stream_playback_clock_can_present(&p->clock, ready - p->position, guard, p->finished || source_finished); proposed = p->position;
        } else if (proposed > ready) { proposed = ready; starved = JNI_TRUE; }
        if (proposed > p->position) p->position = proposed;
    }
    p->time_us = now;
    if (stream_playback_audio_buffering(p->audio)) starved = JNI_TRUE;
    if (p->audio) guard += stream_playback_audio_latency_us(p->audio);
    if (stream_playback_clock_update(&p->clock, now, p->position, ready, guard, pending, starved, &p->state) < 0) return NULL;
    int tempo = p->direct_codec ? stream_playback_audio_tempo(p->audio) : p->state.tempo_milli;
    jlong values[] = {p->position, p->state.reserve_us, p->state.minimum_us, tempo, p->state.waiting,
        p->audio ? stream_playback_audio_needs_input(p->audio) : 0,
        p->audio ? (jlong)stream_playback_audio_written(p->audio) : 0,
        p->state.guard_us, p->state.reason, p->state.correction_us, p->state.pending_gain_us, (jlong)p->clock.pauses};
    jlongArray output = (*env)->NewLongArray(env, 12);
    if (output) (*env)->SetLongArrayRegion(env, output, 0, 12, values);
    else DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "JNI playback clock allocation failed");
    return output;
}

JNIEXPORT void JNICALL Java_com_utun_chat_data_NativeLib_nativeStreamPlaybackFinish(JNIEnv *env, jobject obj, jlong handle) {
    (void)env; (void)obj; struct android_stream_playback *p = (struct android_stream_playback *)(intptr_t)handle;
    if (p) { stream_playback_audio_finish(p->audio); p->finished = 1; }
}

JNIEXPORT jboolean JNICALL Java_com_utun_chat_data_NativeLib_nativeStreamPlaybackNeedsInput(JNIEnv *env, jobject obj, jlong handle) {
    (void)env; (void)obj; struct android_stream_playback *p = (struct android_stream_playback *)(intptr_t)handle;
    return p && stream_playback_audio_needs_input(p->audio);
}

JNIEXPORT jboolean JNICALL Java_com_utun_chat_data_NativeLib_nativeStreamPlaybackEmpty(JNIEnv *env, jobject obj, jlong handle) {
    (void)env; (void)obj; struct android_stream_playback *p = (struct android_stream_playback *)(intptr_t)handle;
    return !p || stream_playback_audio_empty(p->audio);
}

JNIEXPORT void JNICALL Java_com_utun_chat_data_NativeLib_nativeStreamPlaybackClose(JNIEnv *env, jobject obj, jlong handle) {
    (void)env; (void)obj; struct android_stream_playback *p = (struct android_stream_playback *)(intptr_t)handle;
    if (!p) return;
    stream_playback_audio_destroy(p->audio); u_free(p);
}

/* Создание ONNX-сессии может занять сотни миллисекунд. До готовности детектора звук идёт без роста gain. */
static void *stream_load_vad(void *arg) {
    struct android_stream_encoder *codec = arg;
    const uint64_t start = stream_latency_now();
    if (setpriority(PRIO_PROCESS, 0, 0)) DEBUG_WARN(DEBUG_CATEGORY_VAD, "Android stream VAD loader priority: %s", strerror(errno));
    struct audio_compressor_vad *vad = audio_compressor_vad_create(48000, STREAM_AUDIO_CHANNELS, (int)codec->block_frames);
    if (!vad) {
        DEBUG_ERROR(DEBUG_CATEGORY_VAD, "Android stream VAD unavailable, keeping gain growth disabled"); return NULL;
    }
    audio_compressor_vad_use_live_mic_settings(vad);
    const uint64_t loaded = stream_latency_now();
    const int16_t zero[STREAM_AUDIO_SAMPLES] = {0};
    /* Одно полное окно Silero (32 мс), включая ленивую подготовку первого запуска. */
    for (unsigned frames = 0; frames < 1920; frames += codec->block_frames) {
        if (audio_compressor_vad_process(vad, zero, codec->block_frames * STREAM_AUDIO_CHANNELS) < 0) {
            DEBUG_ERROR(DEBUG_CATEGORY_VAD, "Android stream VAD warmup failed, keeping gain growth disabled");
            audio_compressor_vad_destroy(vad); return NULL;
        }
    }
    audio_compressor_vad_reset(vad);
    atomic_store_explicit(&codec->detector, vad, memory_order_release);
    DEBUG_INFO(DEBUG_CATEGORY_VAD, "Android stream VAD ready block_frames=%u load_us=%llu warmup_us=%llu", codec->block_frames,
               (unsigned long long)(loaded - start), (unsigned long long)(stream_latency_now() - loaded));
    return NULL;
}

/* Решение по исходному PCM перед компрессором. Настройки микрофона могут меняться на лету. */
static int stream_detect_speech(struct android_stream_encoder *codec, const int16_t *pcm, unsigned count) {
    int enabled = audio_compressor_is_enabled(codec->compressor) && audio_compressor_mic_vad_growth(-1);
    if (enabled && !codec->loader_started) {
        int error = pthread_create(&codec->loader, NULL, stream_load_vad, codec);
        codec->loader_started = error ? -1 : 1;
        if (error) DEBUG_ERROR(DEBUG_CATEGORY_VAD, "Android stream VAD loader start failed: %s", strerror(error));
        else DEBUG_INFO(DEBUG_CATEGORY_VAD, "Android stream loading VAD in background, audio continues");
    }
    struct audio_compressor_vad *vad = atomic_load_explicit(&codec->detector, memory_order_acquire);
    if (!enabled && codec->vad_enabled && vad) audio_compressor_vad_reset(vad);
    codec->vad_enabled = enabled;
    int speech = enabled && vad ? audio_compressor_vad_process(vad, pcm, count) : 0;
    if (speech < 0) {
        DEBUG_ERROR(DEBUG_CATEGORY_VAD, "Android stream VAD processing failed, keeping gain growth disabled");
        atomic_store(&codec->detector, NULL);
        audio_compressor_vad_destroy(vad);
    }
    audio_compressor_set_external_vad(codec->compressor, enabled, speech > 0);
    return speech > 0;
}

/* Новый кодер после разрыва PCM. Загрузчик Silero продолжает работу независимо от состояния кодера. */
static int stream_open_encoder(struct android_stream_encoder *codec) {
    if (codec->block_frames == ANDROID_STREAM_LC3_INPUT_FRAMES) {
        codec->lc3plus = android_lc3_create(1);
        if (!codec->lc3plus) { DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "Android stream LC3plus encoder open failed"); return -1; }
    } else {
        codec->opus = opus_codec_encoder_create(48000, STREAM_AUDIO_CHANNELS);
        if (!codec->opus || opus_codec_encoder_application_set(codec->opus, OPUS_CODEC_APP_AUDIO) < 0
            || opus_codec_encoder_bitrate_set(codec->opus, 128000) < 0) {
            DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "Android stream Opus encoder open failed"); return -1;
        }
    }
    return 0;
}

/* Один кодер на audio worker. Декодер принадлежит stream_playback_audio. */
JNIEXPORT jlong JNICALL Java_com_utun_chat_data_NativeLib_streamAudioEncoderCreate(JNIEnv *env, jobject obj, jboolean lc3plus) {
    (void)env; (void)obj;
    struct android_stream_encoder *codec = u_calloc(1, sizeof(*codec));
    if (!codec) { DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "JNI stream encoder allocation failed"); return 0; }
    codec->block_frames = lc3plus ? ANDROID_STREAM_LC3_INPUT_FRAMES : STREAM_AUDIO_FRAMES;
    atomic_init(&codec->detector, NULL);
    if (stream_open_encoder(codec)) goto fail;
    codec->compressor = audio_compressor_create();
    if (!codec->compressor) goto fail;
    DEBUG_INFO(DEBUG_CATEGORY_STREAM, "JNI stream encoder created codec=%s rate=48000 channels=2 input_frames=%u packet_frames=%u",
               lc3plus ? "LC3plus" : "Opus", codec->block_frames,
               lc3plus ? STREAM_MEDIA_LC3PLUS_SAMPLES : STREAM_AUDIO_FRAMES);
    return (jlong)(intptr_t)codec;
fail:
    DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "JNI stream encoder initialization failed lc3plus=%d", lc3plus);
    android_lc3_destroy(codec->lc3plus); opus_codec_encoder_destroy(codec->opus); u_free(codec); return 0;
}

JNIEXPORT jboolean JNICALL Java_com_utun_chat_data_NativeLib_streamAudioEncoderReset(JNIEnv *env, jobject obj, jlong handle) {
    (void)env; (void)obj;
    struct android_stream_encoder *codec = (struct android_stream_encoder *)(intptr_t)handle;
    if (!codec) { DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "Android stream encoder reset without handle"); return JNI_FALSE; }
    android_lc3_destroy(codec->lc3plus); codec->lc3plus = NULL;
    opus_codec_encoder_destroy(codec->opus); codec->opus = NULL;
    audio_compressor_reset(codec->compressor); codec->reported_clips = 0;
    struct audio_compressor_vad *vad = atomic_load_explicit(&codec->detector, memory_order_acquire);
    if (vad) audio_compressor_vad_reset(vad);
    DEBUG_DEBUG(DEBUG_CATEGORY_STREAM, "Android stream encoder reset frames=%u VAD_ready=%d", codec->block_frames, !!vad);
    return stream_open_encoder(codec) == 0;
}

JNIEXPORT jbyteArray JNICALL Java_com_utun_chat_data_NativeLib_nativeStreamAudioEncode(
    JNIEnv *env, jobject obj, jlong handle, jshortArray samples, jboolean enabled, jint max_gain_db, jint rise_rate, jbooleanArray vad) {
    (void)obj;
    struct android_stream_encoder *codec = (struct android_stream_encoder *)(intptr_t)handle;
    const unsigned frames = codec ? codec->block_frames : 0;
    const unsigned count = frames * STREAM_AUDIO_CHANNELS;
    const int size = samples ? (*env)->GetArrayLength(env, samples) : 0;
    if (!codec || (!codec->opus && !codec->lc3plus) || !codec->compressor || size != (int)count || !vad || (*env)->GetArrayLength(env, vad) != 1) {
        DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "JNI stream audio encode invalid handle/frame samples=%d expected=%u", size, count); return NULL;
    }
    if (codec->compressor_enabled != !!enabled || codec->max_gain_db != max_gain_db || codec->rise_rate != rise_rate) {
        if (audio_compressor_configure_live(codec->compressor, 48000, STREAM_AUDIO_CHANNELS, enabled, max_gain_db, rise_rate, frames, 1)) {
            DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "JNI stream compressor configuration failed codec=%p", (void *)codec); return NULL;
        }
        codec->compressor_enabled = !!enabled; codec->max_gain_db = max_gain_db; codec->rise_rate = rise_rate; codec->reported_clips = 0;
        DEBUG_INFO(DEBUG_CATEGORY_STREAM,
                   "JNI stream compressor applied codec=%p enabled=%d max_gain=%ddB rise=%d release=%d shared_target=1 history=200ms delay=0ms",
                   (void *)codec, !!enabled, max_gain_db, rise_rate, rise_rate * 5);
    }
    int16_t pcm[STREAM_AUDIO_SAMPLES]; uint8_t packet[STREAM_MEDIA_MAX_OPUS];
    (*env)->GetShortArrayRegion(env, samples, 0, count, pcm);
    if ((*env)->ExceptionCheck(env)) { DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "JNI stream PCM read failed"); return NULL; }
    int report = codec->frames % (48000 / frames) == 0, input_peak = 0, output_peak = 0, stereo_difference = 0;
    if (report) {
        for (unsigned i = 0; i < count; i++) if (abs((int)pcm[i]) > input_peak) input_peak = abs((int)pcm[i]);
        for (unsigned i = 0; i < frames; i++) stereo_difference += abs((int)pcm[2 * i] - pcm[2 * i + 1]);
    }
    jboolean speech = stream_detect_speech(codec, pcm, count) ? JNI_TRUE : JNI_FALSE;
    if (audio_compressor_process_frame(codec->compressor, pcm, pcm, count) != 0) {
        DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "JNI stream compressor processing failed codec=%p", (void *)codec); return NULL;
    }
    int length = 0;
    if (codec->lc3plus) {
        /* Один вызов JNI на готовый блок микрофона. Пакеты остаются независимыми до и после JNI. */
        _Static_assert(ANDROID_STREAM_LC3_INPUT_FRAMES * STREAM_AUDIO_CHANNELS <= STREAM_AUDIO_SAMPLES, "LC3plus input");
        _Static_assert(ANDROID_STREAM_LC3_INPUT_FRAMES % STREAM_MEDIA_LC3PLUS_SAMPLES == 0, "LC3plus frame alignment");
        _Static_assert(ANDROID_STREAM_LC3_INPUT_FRAMES / STREAM_MEDIA_LC3PLUS_SAMPLES * STREAM_MEDIA_LC3PLUS_BYTES <= sizeof(packet), "LC3plus output");
        for (unsigned i = 0; i < frames; i += STREAM_MEDIA_LC3PLUS_SAMPLES) {
            if (android_lc3_encode(codec->lc3plus, pcm + i * STREAM_AUDIO_CHANNELS, packet + length) < 0) return NULL;
            length += STREAM_MEDIA_LC3PLUS_BYTES;
        }
    } else {
        length = opus_codec_encode(codec->opus, pcm, STREAM_AUDIO_FRAMES, packet, sizeof(packet));
        if (length <= 0) { DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "JNI stream Opus encode failed result=%d", length); return NULL; }
    }
    (*env)->SetBooleanArrayRegion(env, vad, 0, 1, &speech);
    if ((*env)->ExceptionCheck(env)) { DEBUG_ERROR(DEBUG_CATEGORY_VAD, "JNI stream audio VAD status write failed"); return NULL; }
    codec->frames++;
    if (report) {
        for (unsigned i = 0; i < count; i++) if (abs((int)pcm[i]) > output_peak) output_peak = abs((int)pcm[i]);
        uint32_t clips = audio_compressor_clip_count(codec->compressor);
        DEBUG_DEBUG(DEBUG_CATEGORY_STREAM,
                    "JNI stream audio codec=%p frames=%llu channels=2 enabled=%d gain=%.1fdB peaks=%d->%d lrDifference=%d clips=%u packet=%d",
                    (void *)codec, (unsigned long long)codec->frames, codec->compressor_enabled,
                    audio_compressor_gain_db(codec->compressor), input_peak, output_peak, stereo_difference / (int)frames, clips, length);
        if (clips != codec->reported_clips) DEBUG_WARN(DEBUG_CATEGORY_STREAM, "JNI stream audio clipped codec=%p samples=%u gain=%.1fdB",
            (void *)codec, clips - codec->reported_clips, audio_compressor_gain_db(codec->compressor));
        codec->reported_clips = clips;
    }
    jbyteArray output = (*env)->NewByteArray(env, length);
    if (output) (*env)->SetByteArrayRegion(env, output, 0, length, (const jbyte *)packet);
    else DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "JNI stream audio output allocation failed");
    return output;
}

JNIEXPORT void JNICALL Java_com_utun_chat_data_NativeLib_streamAudioEncoderClose(JNIEnv *env, jobject obj, jlong handle) {
    (void)env; (void)obj;
    struct android_stream_encoder *codec = (struct android_stream_encoder *)(intptr_t)handle;
    if (!codec) return;
    stream_playback_audio_source_vad(0, stream_latency_now());
    if (codec->loader_started > 0) {
        int error = pthread_join(codec->loader, NULL);
        if (error) {
            DEBUG_ERROR(DEBUG_CATEGORY_VAD, "Android stream VAD join failed: %s, retaining encoder", strerror(error));
            jclass exception = (*env)->FindClass(env, "java/lang/IllegalStateException");
            if (exception) (*env)->ThrowNew(env, exception, "Stream VAD worker join failed");
            return;
        }
    }
    audio_compressor_vad_destroy(atomic_load(&codec->detector));
    DEBUG_INFO(DEBUG_CATEGORY_STREAM, "JNI stream encoder released codec=%s blocks=%llu",
               codec->lc3plus ? "LC3plus" : "Opus", (unsigned long long)codec->frames);
    audio_compressor_destroy(codec->compressor);
    android_lc3_destroy(codec->lc3plus); opus_codec_encoder_destroy(codec->opus); u_free(codec);
}
#endif
