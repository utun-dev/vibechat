#include "stream_lc3plus.h"
#include "../../../src/stream/stream_media.h"
#include "../../../lib/debug_config.h"
#include "../../../lib/mem.h"

#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QLibrary>
#include <cstring>
#include <mutex>

namespace {
constexpr int rate = 48000, channels = 2, bitrate = 256000;
// ABI floating-point LC3plus ETSI V1.9.2 в TS 103 634 V1.7.1.
constexpr int version = 0x010902, frameDuration = 1, advancedPlc = 1, concealed = 2;
struct CodecApi {
    QLibrary library;
    std::mutex lock;
    QElapsedTimer lastAttempt;
    QString missingPath;
    bool ready = false;
    int (*encSize)(int, int) = nullptr, (*decSize)(int, int) = nullptr;
    int (*encFree)(void*) = nullptr, (*decFree)(void*) = nullptr;
    int (*encInit)(void*, int, int, int, int32_t*) = nullptr, (*decInit)(void*, int, int, int, int) = nullptr;
    int (*encFrame)(void*, int) = nullptr, (*decFrame)(void*, int) = nullptr, (*encRate)(void*, int) = nullptr;
    int (*encSamples)(const void*) = nullptr, (*decSamples)(const void*) = nullptr, (*encBytes)(const void*) = nullptr;
    int (*encDelay)(const void*) = nullptr;
    int (*encode)(void*, int16_t**, void*, int*, void*) = nullptr, (*decode)(void*, void*, int, int16_t**, void*, int) = nullptr;

    template<class T> bool resolve(T& out, const char* name) {
        out = reinterpret_cast<T>(library.resolve(name));
        if (out) return true;
        DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "LC3plus missing symbol %s: %s", name, qPrintable(library.errorString()));
        return false;
    }

    bool load() {
        std::lock_guard guard(lock);
        if (ready) return true;
        if (lastAttempt.isValid() && lastAttempt.elapsed() < 1000) return false;
        lastAttempt.start();
        auto path = qEnvironmentVariable("UTUN_LC3PLUS_LIBRARY");
        if (!path.isEmpty() && !QDir::isAbsolutePath(path)) {
            DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "LC3plus library path must be absolute: %s", qPrintable(path)); return false;
        }
        if (path.isEmpty()) {
#ifdef _WIN32
            path = QCoreApplication::applicationDirPath() + QStringLiteral("/libLC3plus.dll");
#else
            path = QCoreApplication::applicationDirPath() + QStringLiteral("/libLC3plus.so");
#endif
        }
        if (!QFileInfo(path).isFile()) {
            if (missingPath != path) DEBUG_WARN(DEBUG_CATEGORY_STREAM, "LC3plus library file is missing: %s", qPrintable(path));
            missingPath = path; return false;
        }
        missingPath.clear();
        library.setFileName(path);
        if (!library.load()) {
            DEBUG_WARN(DEBUG_CATEGORY_STREAM, "LC3plus unavailable path=%s error=%s", qPrintable(path), qPrintable(library.errorString()));
            return false;
        }
        ready = resolveApi();
        if (ready) DEBUG_INFO(DEBUG_CATEGORY_STREAM, "LC3plus library loaded version=%#x path=%s", version, qPrintable(path));
        else if (!library.unload()) DEBUG_WARN(DEBUG_CATEGORY_STREAM, "LC3plus failed to release invalid library: %s", qPrintable(path));
        return ready;
    }

    bool resolveApi() {
#ifdef __linux__
        if (library.resolve("mdct_init")) {
            DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "LC3plus exposes internal symbols; rebuild using prepare_dependencies.py: %s",
                        qPrintable(library.fileName()));
            return false;
        }
#endif
        int (*getVersion)() = nullptr;
        if (!resolve(getVersion, "lc3plus_version")) return false;
        if (getVersion() != version) {
            DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "LC3plus unsupported library version=%#x required=%#x", getVersion(), version); return false;
        }
        resolve(encDelay, "lc3plus_enc_get_delay");
        return resolve(encSize, "lc3plus_enc_get_size") && resolve(decSize, "lc3plus_dec_get_size")
            && resolve(encFree, "lc3plus_enc_free_memory") && resolve(decFree, "lc3plus_dec_free_memory")
            && resolve(encInit, "lc3plus_enc_init") && resolve(decInit, "lc3plus_dec_init")
            && resolve(encFrame, "lc3plus_enc_set_frame_dms") && resolve(decFrame, "lc3plus_dec_set_frame_dms")
            && resolve(encRate, "lc3plus_enc_set_bitrate") && resolve(encBytes, "lc3plus_enc_get_num_bytes")
            && resolve(encSamples, "lc3plus_enc_get_input_samples") && resolve(decSamples, "lc3plus_dec_get_output_samples")
            && resolve(encode, "lc3plus_enc16") && resolve(decode, "lc3plus_dec16");
    }
};

CodecApi& codec() { static CodecApi api; return api; }
struct CodecState {
    void* memory;
    int bytes; // Длина текущего профиля кодера.
    int (*release)(void*);
};
}

bool streamLc3Available() { return codec().load(); }

void* streamLc3Create(bool encoder) {
    auto& api = codec();
    if (!api.load()) return nullptr;
    int size = encoder ? api.encSize(rate, channels) : api.decSize(rate, channels);
    auto* state = size > 0 ? static_cast<CodecState*>(u_calloc(1, sizeof(CodecState))) : nullptr;
    if (state) state->memory = u_calloc(1, size);
    if (!state || !state->memory) {
        u_free(state);
        DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "LC3plus invalid state size/allocation failed encoder=%d size=%d", encoder, size); return nullptr;
    }
    void* memory = state->memory;
    int result = encoder ? api.encInit(memory, rate, channels, 0, nullptr) : api.decInit(memory, rate, channels, advancedPlc, 0);
    if (!result) {
        state->release = encoder ? api.encFree : api.decFree;
        result = (encoder ? api.encFrame : api.decFrame)(memory, frameDuration);
    }
    if (!result && encoder) result = api.encRate(memory, bitrate);
    int samples = result ? 0 : (encoder ? api.encSamples : api.decSamples)(memory);
    int bytes = result || !encoder ? STREAM_MEDIA_LC3PLUS_BYTES : api.encBytes(memory);
    if (result || samples != STREAM_MEDIA_LC3PLUS_SAMPLES || bytes != STREAM_MEDIA_LC3PLUS_BYTES) {
        DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "LC3plus profile refused encoder=%d result=%d samples=%d bytes=%d", encoder, result, samples, bytes);
        streamLc3Destroy(state); return nullptr;
    }
    state->bytes = bytes;
    DEBUG_INFO(DEBUG_CATEGORY_STREAM, "LC3plus %s rate=%d stereo=1 frame_us=1250 bitrate=%d bytes=%d",
        encoder ? "encoder" : "decoder", rate, bitrate, bytes);
    return state;
}

void streamLc3Destroy(void* opaque) {
    auto* state = static_cast<CodecState*>(opaque);
    if (!state) return;
    if (state->release && state->release(state->memory))
        DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "LC3plus state release failed");
    u_free(state->memory); u_free(state);
}

int streamLc3EncoderDelay(void* state) {
    auto delay = codec().encDelay;
    return state && delay ? delay(static_cast<CodecState*>(state)->memory) : -1;
}

int streamLc3Encode(void* state, const int16_t* pcm, uint8_t* packet, int kbps, size_t capacity) {
    auto* encoder = static_cast<CodecState*>(state);
    if ((kbps != 256 && kbps != 320 && kbps != 384) || capacity < size_t(kbps * 5 / 32)) {
        DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "LC3plus invalid bitrate or short buffer kbps=%d capacity=%zu", kbps, capacity);
        return -1;
    }
    const int expected = kbps * 5 / 32;
    if (expected != encoder->bytes) {
        const int error = codec().encRate(encoder->memory, kbps * 1000);
        const int actual = codec().encBytes(encoder->memory);
        if (error || actual != expected) {
            DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "LC3plus bitrate change failed kbps=%d bytes=%d result=%d", kbps, actual, error);
            return -1;
        }
        encoder->bytes = actual;
        DEBUG_INFO(DEBUG_CATEGORY_STREAM, "LC3plus live bitrate=%dkbps bytes=%d", kbps, actual);
    }
    int16_t left[STREAM_MEDIA_LC3PLUS_SAMPLES], right[STREAM_MEDIA_LC3PLUS_SAMPLES], *planes[] = {left, right};
    for (unsigned i = 0; i < STREAM_MEDIA_LC3PLUS_SAMPLES; ++i) { left[i] = pcm[i * 2]; right[i] = pcm[i * 2 + 1]; }
    int bytes = 0, result = codec().encode(static_cast<CodecState*>(state)->memory, planes, packet, &bytes, nullptr);
    if (result || bytes != expected) {
        DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "LC3plus encode failed result=%d bytes=%d", result, bytes); return -1;
    }
    return bytes;
}

int streamLc3Decode(void* state, const uint8_t* packet, size_t bytes, int16_t* pcm) {
    if ((packet && !stream_media_lc3plus_bytes_valid(bytes)) || (!packet && bytes)) {
        DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "LC3plus invalid input bytes=%zu", bytes); return -1;
    }
    uint8_t data[STREAM_MEDIA_LC3PLUS_MAX_BYTES]{};
    if (packet) std::memcpy(data, packet, bytes);
    int16_t left[STREAM_MEDIA_LC3PLUS_SAMPLES], right[STREAM_MEDIA_LC3PLUS_SAMPLES], *planes[] = {left, right};
    int result = codec().decode(static_cast<CodecState*>(state)->memory, data, (int)bytes, planes, nullptr, !packet);
    if (result && result != concealed) {
        DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "LC3plus decode failed result=%d bytes=%zu", result, bytes); return -1;
    }
    if (result == concealed && packet) DEBUG_WARN(DEBUG_CATEGORY_STREAM, "LC3plus concealed invalid received frame");
    for (unsigned i = 0; i < STREAM_MEDIA_LC3PLUS_SAMPLES; ++i) { pcm[i * 2] = left[i]; pcm[i * 2 + 1] = right[i]; }
    return STREAM_MEDIA_LC3PLUS_SAMPLES;
}
