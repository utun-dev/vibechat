/* Стереовыход основного динамика. Kotlin сериализует producer, контроль и close.
 * Callback владеет только смешиванием и фиксированным кольцом копий. Метки и AEC обслуживает producer. */
#include <aaudio/AAudio.h>
#include <jni.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <memory>
#include <time.h>
#include "debug_config.h"
#include "call/call_audio.h"
#include "android_audio_path.h"
#include "../../chatgui/src/mix_pcm_queue.h"

namespace {
constexpr unsigned frame = AndroidReferenceFrames;
constexpr int taps = 32;
constexpr unsigned history = 512; // Около секунды запаса до переполнения, без ожидания на выдаче.
constexpr int quantum = 512;
struct Copy {
    int64_t first;
    int16_t pcm[frame * 2];
};

// 160:147. Непрерывная фаза даже при переменной длине callback. Каузальный sinc, задержка 16 кадров.
struct Rate44100 {
    float fir[147][taps]{}, ring[taps][2]{};
    int64_t read = 0, pos = 0;
    void init() {
        for (int p = 0; p < 147; ++p) {
            double total = 0;
            for (int i = 0; i < taps; ++i) {
                double x = i - 16 + p / 147.;
                double c = (x ? sin(M_PI * .86 * x) / (M_PI * x) : .86) * (.5 + .5 * cos(M_PI * x / 16));
                fir[p][i] = c;
                total += c;
            }
            for (float& c : fir[p]) c /= total;
        }
    }
    int needed(int count) const { return (pos + (count - 1) * 160) / 147 + 1 - read; }
    void convert(const int16_t* src, int16_t* dst, int count) {
        while (count--) {
            while (read <= pos / 147) {
                float* pair = ring[(read++) % taps];
                pair[0] = *src++; pair[1] = *src++;
            }
            float left = 0, right = 0;
            const auto* kernel = fir[pos % 147];
            for (int i = 0; i < taps; ++i) {
                // До заполнения кольца берём нули из его хвоста.
                const auto* pair = ring[(read + taps - 1 - i) % taps];
                left += kernel[i] * pair[0]; right += kernel[i] * pair[1];
            }
            *dst++ = int16_t(std::clamp(left, -32768.f, 32767.f));
            *dst++ = int16_t(std::clamp(right, -32768.f, 32767.f));
            pos += 160;
        }
    }
};

struct Output {
    AAudioStream* stream = nullptr;
    MixPcmQueue voice{8192, MixPcmQueue::Clock::Live, 48};
    MixPcmQueue marker{2048, MixPcmQueue::Clock::Local};
    int rate = 48000, burst = 0, device = 0;
    bool probe = false, keepOpen = false;
    unsigned noise = 53; // Фон от шумового затвора только в медленном общем тестовом тракте.
    float previous = 0, filtered = 0;
    Rate44100 converter;
    std::atomic<int> error{0}, missing{0}, lost{0}, peak{0};
    std::atomic<int64_t> start{-1}, markNs{0};
    int64_t hardware = 0, mixed = 0, origin = 0;
    std::array<Copy, history> copies{};
    Copy pending{};
    unsigned filled = 0;
    std::atomic<unsigned> head{0}, tail{0};
    int64_t owner() const { return -int64_t(reinterpret_cast<intptr_t>(this) & INT64_MAX); }
    int64_t ticks(int64_t frames) const { return frames * 48000 / rate; }
    int delay() const { return rate == 48000 ? 0 : 16; }
    int64_t position(int64_t hw) const {
        const auto first = start.load();
        return first < 0 ? 0 : std::max<int64_t>(0, ticks(hw - first) - delay());
    }
    ~Output() {
        if (stream) {
            const int rc = AAudioStream_close(stream);
            if (rc < 0) DEBUG_ERROR(DEBUG_CATEGORY_CALL, "AAudio output close failed=%d", rc);
            android_audio_forget(owner());
        }
    }
    void mix(int16_t* out, int count) {
        float stereo[2 * (quantum * 2)]{};
        if (marker.buffered()) {
            timespec now{};
            clock_gettime(CLOCK_MONOTONIC, &now);
            if (!markNs.load()) markNs = now.tv_sec * 1000000000LL + now.tv_nsec;
            marker.mix(stereo, count);
        } else if (keepOpen) {
            for (int i = 0; i < count; ++i) {
                noise = noise * 1664525u + 1013904223u;
                const float v = (int(noise >> 16) + int(noise & 65535)) / 65536.f - 1.f;
                filtered = .55f * filtered + .45f * (v + previous);
                previous = v;
                stereo[2*i] = stereo[2*i+1] = 6400.f * filtered;
            }
        }
        if (!probe) missing.fetch_add(voice.mix(stereo, count), std::memory_order_relaxed);
        for (int i = 0; i < count; ++i) {
            if (!filled) pending.first = mixed + i;
            for (int ch = 0; ch < 2; ++ch) {
                const int16_t sample = int16_t(std::clamp(stereo[2*i+ch], -32768.f, 32767.f));
                out[2*i+ch] = pending.pcm[2*filled+ch] = sample;
            }
            if (++filled == frame) {
                const auto index = head.load(std::memory_order_relaxed);
                if (index - tail.load(std::memory_order_acquire) < history) {
                    copies[index % history] = pending;
                    head.store(index + 1, std::memory_order_release);
                } else lost.fetch_add(1, std::memory_order_relaxed);
                filled = 0;
            }
        }
        mixed += count;
    }
    static aaudio_data_callback_result_t render(AAudioStream*, void* context, void* buffer, int32_t count) {
        auto& self = *static_cast<Output*>(context);
        auto* pcm = static_cast<int16_t*>(buffer);
        const auto first = self.hardware;
        self.hardware += count;
        if (self.start.load() < 0) {
            if (!self.probe && !self.voice.buffered()) {
                std::fill_n(pcm, count * 2, 0);
                return AAUDIO_CALLBACK_RESULT_CONTINUE;
            }
            self.start = first;
        }
        int peak = 0;
        while (count > 0) {
            const int part = std::min(count, quantum);
            if (self.rate == 48000) self.mix(pcm, part);
            else {
                int16_t scratch[quantum * 4];
                self.mix(scratch, self.converter.needed(part));
                self.converter.convert(scratch, pcm, part);
            }
            for (int i = 0; i < 2 * part; ++i) peak = std::max(peak, std::abs(int(pcm[i])));
            count -= part; pcm += 2 * part;
        }
        if (peak > self.peak.load(std::memory_order_relaxed)) self.peak.store(peak, std::memory_order_relaxed);
        return AAUDIO_CALLBACK_RESULT_CONTINUE;
    }
    // Только поток записи. Передаём в DSP окончательный микс 48 кГц, учитывая групповую задержку FIR.
    void publish() {
        auto index = tail.load(std::memory_order_relaxed);
        const auto end = head.load(std::memory_order_acquire);
        if (index == end) return;
        int64_t hw, ns;
        if (AAudioStream_getTimestamp(stream, CLOCK_MONOTONIC, &hw, &ns) < 0 || ns <= 0) return;
        const auto base = ns / 1000 - (hw - start.load()) * 1000000 / rate + delay() * 1000 / 48;
        if (!origin || std::abs(base - origin) > 4000) origin = base;
        else origin += std::clamp<int64_t>((base - origin) / 8, -50, 50);
        while (index != end) {
            const auto& block = copies[index++ % history];
            android_audio_reference(owner(), device, origin + block.first * 1000 / 48, block.pcm);
        }
        tail.store(index, std::memory_order_release);
    }
};
static_assert(std::atomic<int64_t>::is_always_lock_free);

std::unique_ptr<Output> openOutput(int device, int fixedRate, bool exclusive, int periods, bool probe) {
    auto o = std::make_unique<Output>();
    AAudioStreamBuilder* b = nullptr;
    int rc = AAudio_createStreamBuilder(&b);
    if (rc < 0) { DEBUG_WARN(DEBUG_CATEGORY_CALL, "AAudio builder failed=%d", rc); return {}; }
    AAudioStreamBuilder_setDirection(b, AAUDIO_DIRECTION_OUTPUT);
    AAudioStreamBuilder_setDeviceId(b, device);
    AAudioStreamBuilder_setChannelCount(b, 2);
    AAudioStreamBuilder_setFormat(b, AAUDIO_FORMAT_PCM_I16);
    if (fixedRate) AAudioStreamBuilder_setSampleRate(b, fixedRate);
    AAudioStreamBuilder_setPerformanceMode(b, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
    AAudioStreamBuilder_setSharingMode(b, exclusive ? AAUDIO_SHARING_MODE_EXCLUSIVE : AAUDIO_SHARING_MODE_SHARED);
    if (__builtin_available(android 28, *)) {
        AAudioStreamBuilder_setUsage(b, AAUDIO_USAGE_VOICE_COMMUNICATION);
        AAudioStreamBuilder_setContentType(b, AAUDIO_CONTENT_TYPE_SPEECH);
    }
    if (__builtin_available(android 32, *))
        AAudioStreamBuilder_setSpatializationBehavior(b, AAUDIO_SPATIALIZATION_BEHAVIOR_NEVER);
    AAudioStreamBuilder_setDataCallback(b, Output::render, o.get());
    AAudioStreamBuilder_setErrorCallback(b, [](AAudioStream*, void* p, aaudio_result_t error) {
        static_cast<Output*>(p)->error = error;
    }, o.get());
    rc = AAudioStreamBuilder_openStream(b, &o->stream);
    if (int result = AAudioStreamBuilder_delete(b); result < 0) DEBUG_WARN(DEBUG_CATEGORY_CALL, "AAudio builder delete=%d", result);
    if (rc < 0) { DEBUG_WARN(DEBUG_CATEGORY_CALL, "AAudio output open=%d exclusive=%d rate=%d", rc, exclusive, fixedRate); return {}; }
    auto* s = o->stream;
    if (!exclusive && AAudioStream_getSharingMode(s) != AAUDIO_SHARING_MODE_SHARED) {
        DEBUG_WARN(DEBUG_CATEGORY_CALL, "AAudio refused shared playback device=%d", device);
        return {};
    }
    o->rate = AAudioStream_getSampleRate(s);
    o->burst = AAudioStream_getFramesPerBurst(s);
    if ((o->rate != 48000 && o->rate != 44100) || o->burst <= 0 || o->burst > 960 ||
        AAudioStream_getChannelCount(s) != 2 || AAudioStream_getFormat(s) != AAUDIO_FORMAT_PCM_I16 ||
        AAudioStream_getPerformanceMode(s) != AAUDIO_PERFORMANCE_MODE_LOW_LATENCY) {
        DEBUG_WARN(DEBUG_CATEGORY_CALL, "AAudio output rejected rate=%d burst=%d performance=%d", o->rate, o->burst, AAudioStream_getPerformanceMode(s));
        return {};
    }
    if (o->rate == 44100) o->converter.init();
    rc = AAudioStream_setBufferSizeInFrames(s, o->burst * periods);
    if (rc <= 0) {
        DEBUG_WARN(DEBUG_CATEGORY_CALL, "AAudio output buffer periods=%d burst=%d result=%d", periods, o->burst, rc);
        return {};
    }
    o->probe = probe;
    o->keepOpen = probe && o->burst >= 480 && AAudioStream_getSharingMode(s) == AAUDIO_SHARING_MODE_SHARED;
    rc = AAudioStream_requestStart(s);
    o->device = AAudioStream_getDeviceId(s);
    if (rc < 0 || o->device != device) {
        DEBUG_WARN(DEBUG_CATEGORY_CALL, "AAudio output start=%d device=%d expected=%d", rc, o->device, device);
        return {};
    }
    DEBUG_INFO(DEBUG_CATEGORY_CALL, "AAudio stereo callback device=%d rate=%d burst=%d buffer=%d requestExclusive=%d shared=%d", device, o->rate,
               o->burst, AAudioStream_getBufferSizeInFrames(s), exclusive, AAudioStream_getSharingMode(s) == AAUDIO_SHARING_MODE_SHARED);
    return o;
}
} // namespace

extern "C" {
JNIEXPORT jlong JNICALL Java_com_utun_chat_data_CallOutputNative_open(
    JNIEnv*, jobject, jint device, jint periods, jboolean fixedRate, jboolean preferExclusive, jboolean probe) {
    try {
        for (const int rate : {0, 48000}) {
            if (fixedRate && !rate) continue;
            for (bool exclusive : {true, false}) {
                if (exclusive && !preferExclusive) continue;
                if (auto output = openOutput(device, rate, exclusive, periods, probe)) return reinterpret_cast<jlong>(output.release());
            }
        }
    } catch (const std::bad_alloc&) { DEBUG_ERROR(DEBUG_CATEGORY_CALL, "AAudio output allocation failed"); }
    return 0;
}

JNIEXPORT jint JNICALL Java_com_utun_chat_data_CallOutputNative_write(
    JNIEnv* env, jobject, jlong handle, jshortArray input, jint offset, jint count, jint reserve) {
    auto& o = *reinterpret_cast<Output*>(handle);
    if (!input || offset < 0 || count <= 0 || count > 960 || offset > env->GetArrayLength(input) - count) {
        DEBUG_ERROR(DEBUG_CATEGORY_CALL, "AAudio invalid write offset=%d count=%d", offset, count);
        return AAUDIO_ERROR_ILLEGAL_ARGUMENT;
    }
    if (o.error.load()) return o.error.load();
    if (AAudioStream_getDeviceId(o.stream) != o.device) return AAUDIO_ERROR_DISCONNECTED;
    o.publish();
    if (o.voice.buffered() > std::max<unsigned>(o.ticks(o.burst), reserve) || o.voice.writable() < unsigned(count)) return 0;
    int16_t pcm[960];
    env->GetShortArrayRegion(input, offset, count, pcm);
    if (env->ExceptionCheck()) { DEBUG_ERROR(DEBUG_CATEGORY_CALL, "AAudio PCM copy failed"); return AAUDIO_ERROR_INTERNAL; }
    float stereo[1920];
    for (int i = 0; i < count; ++i) stereo[2*i] = stereo[2*i+1] = pcm[i];
    return o.voice.write(stereo, count);
}

JNIEXPORT jlong JNICALL Java_com_utun_chat_data_CallOutputNative_marker(JNIEnv* env, jobject, jlong handle, jshortArray data) {
    auto& o = *reinterpret_cast<Output*>(handle);
    if (!o.probe || o.error.load()) return -1;
    if (!data) {
        o.publish();
        return o.markNs.load();
    }
    const int count = env->GetArrayLength(data);
    if (count < 1 || count > 960 || o.marker.buffered()) return -1;
    short pcm[960];
    env->GetShortArrayRegion(data, 0, count, pcm);
    if (env->ExceptionCheck()) return -1;
    float stereo[1920];
    for (int i = 0; i < count; ++i) stereo[2*i] = stereo[2*i+1] = pcm[i];
    o.markNs = 0;
    return o.marker.write(stereo, count) == unsigned(count) ? 0 : -1;
}

JNIEXPORT jlong JNICALL Java_com_utun_chat_data_CallOutputNative_head(JNIEnv*, jobject, jlong handle) {
    auto& o = *reinterpret_cast<Output*>(handle);
    return o.position(AAudioStream_getFramesRead(o.stream));
}

JNIEXPORT void JNICALL Java_com_utun_chat_data_CallOutputNative_sample(JNIEnv* env, jobject, jlong handle, jlongArray out) {
    auto& o = *reinterpret_cast<Output*>(handle);
    auto* s = o.stream;
    int64_t f = -1, ns = -1;
    if (AAudioStream_getTimestamp(s, CLOCK_MONOTONIC, &f, &ns) < 0 || o.start.load() < 0 || f < o.start.load()) ns = -1;
    // Абсолютные позиции устройства, включая тишину и прямую метку. position() переводит в шкалу PCM звонка.
    const auto written = AAudioStream_getFramesWritten(s);
    const auto read = AAudioStream_getFramesRead(s);
    const jlong values[] = {o.position(read), ns < 0 ? -1 : o.position(f), ns,
        AAudioStream_getXRunCount(s), AAudioStream_getBufferSizeInFrames(s), AAudioStream_getBufferCapacityInFrames(s),
        AAudioStream_getDeviceId(s), AAudioStream_getPerformanceMode(s), o.error.load(), o.position(written),
        o.burst, o.rate, o.missing.load(), o.lost.load(), o.voice.buffered(), AAudioStream_getSharingMode(s), o.peak.exchange(0),
        read >= 0 && written >= read ? written - read : -1};
    env->SetLongArrayRegion(out, 0, std::size(values), values);
}

JNIEXPORT jint JNICALL Java_com_utun_chat_data_CallOutputNative_buffer(JNIEnv*, jobject, jlong handle, jint frames) {
    auto& o = *reinterpret_cast<Output*>(handle);
    if (frames < o.burst) { DEBUG_WARN(DEBUG_CATEGORY_CALL, "AAudio invalid buffer=%d", frames); return -1; }
    const int result = AAudioStream_setBufferSizeInFrames(o.stream, frames);
    if (result < 0) DEBUG_WARN(DEBUG_CATEGORY_CALL, "AAudio buffer change=%d", result);
    return result;
}

JNIEXPORT void JNICALL Java_com_utun_chat_data_CallOutputNative_close(JNIEnv*, jobject, jlong handle) {
    delete reinterpret_cast<Output*>(handle);
}

JNIEXPORT void JNICALL Java_com_utun_chat_data_CallOutputNative_suspendClock(JNIEnv*, jobject, jlong id, jlong epoch) {
    call_audio_suspend_device(id, epoch);
}
}
