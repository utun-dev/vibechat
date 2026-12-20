// API 33+ файлового плеера. Старые системы загружают тот же libutun без вызова этих функций.
#define __ANDROID_UNAVAILABLE_SYMBOLS_ARE_WEAK__
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <android/bitmap.h>
#include <android/data_space.h>
#include <android/hardware_buffer_jni.h>
#include <android/imagedecoder.h>
#include "mem.h"

struct jpeg_output {
    unsigned char *data;
    size_t size, capacity;
};

static bool jpeg_append(void *opaque, const void *data, size_t size) {
    struct jpeg_output *out = opaque;
    if (size > INT32_MAX - out->size) return false;
    size_t end = out->size + size;
    if (end > out->capacity) {
        size_t capacity = end * 2;
        void *next = u_realloc(out->data, capacity);
        if (!next) return false;
        out->data = next;
        out->capacity = capacity;
    }
    memcpy(out->data + out->size, data, size);
    out->size = end;
    return true;
}

// Воркер владеет слотом до синхронного unlock. Ошибки с номером кадра журналирует FileGpuCache.
JNIEXPORT jbyteArray JNICALL Java_com_utun_chat_data_FileGpuCache_transcode(
        JNIEnv *env, jobject self, jobject slot, jbyteArray jpeg) {
    if (__builtin_available(android 30, *)) { } else return NULL;
    AHardwareBuffer *buffer = AHardwareBuffer_fromHardwareBuffer(env, slot);
    if (!buffer) return NULL;
    AHardwareBuffer_Desc desc;
    AHardwareBuffer_describe(buffer, &desc);
    void *pixels = NULL;
    uint64_t usage = jpeg ? AHARDWAREBUFFER_USAGE_CPU_WRITE_RARELY : AHARDWAREBUFFER_USAGE_CPU_READ_RARELY;
    int rc = AHardwareBuffer_lock(buffer, usage, -1, NULL, &pixels);
    const char *stage = "lock";
    if (!rc) {
        uint32_t stride = desc.stride * 4;
        if (jpeg) {
            stage = "decode";
            jbyte *data = (*env)->GetByteArrayElements(env, jpeg, NULL);
            rc = -1;
            if (data) {
                AImageDecoder *decoder = NULL;
                rc = AImageDecoder_createFromBuffer(data, (*env)->GetArrayLength(env, jpeg), &decoder);
                if (!rc) {
                    rc = AImageDecoder_decodeImage(decoder, pixels, stride, (size_t)stride * desc.height);
                    AImageDecoder_delete(decoder);
                }
                (*env)->ReleaseByteArrayElements(env, jpeg, data, JNI_ABORT);
            }
        } else {
            stage = "encode";
            AndroidBitmapInfo info = {desc.width, desc.height, stride, ANDROID_BITMAP_FORMAT_RGBA_8888, ANDROID_BITMAP_FLAGS_ALPHA_OPAQUE};
            struct jpeg_output out = {0};
            rc = AndroidBitmap_compress(&info, ADATASPACE_SRGB, pixels, ANDROID_BITMAP_COMPRESS_FORMAT_JPEG, 90, &out, jpeg_append);
            if (!rc) {
                jpeg = (*env)->NewByteArray(env, out.size);
                if (jpeg) (*env)->SetByteArrayRegion(env, jpeg, 0, out.size, (jbyte *)out.data);
            }
            if (out.data) u_free(out.data);
        }
        int unlocked = AHardwareBuffer_unlock(buffer, NULL);
        if (unlocked) {
            stage = "unlock";
            rc = unlocked;
        }
    }
    if (rc && !(*env)->ExceptionCheck(env)) {
        char error[128];
        snprintf(error, sizeof(error), "HardwareBuffer JPEG %s failed rc=%d stride=%u", stage, rc, desc.stride);
        (*env)->ThrowNew(env, (*env)->FindClass(env, "java/lang/IllegalStateException"), error);
    }
    return jpeg;
}
