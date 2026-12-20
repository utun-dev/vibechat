/* SHARED AAudio. Один reader выгребает PCM без ожидания DSP. Один потребитель
 * вызывает read/close, не конкурируя с другим JNI-потоком. На потере входа
 * сообщаем об ошибке владельцу, не склеивая два участка микрофонного PCM. */
#include <aaudio/AAudio.h>
#include <jni.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <memory>
#include <thread>
#include <sys/resource.h>
#include <time.h>
#include "debug_config.h"

namespace {
constexpr unsigned chunks = 128;
struct Packet {
    int16_t pcm[960];
    int count;
    int64_t at, frame, ns, endFrame, unread;
};

struct Input {
    AAudioStream* stream = nullptr;
    int device = 0, burst = 0, size = 0, capacity = 0;
    std::array<Packet, chunks> ring{};
    std::atomic<unsigned> head{0}, tail{0};
    std::atomic<bool> stop{false}, consuming{false};
    int64_t origin = 0; // Устанавливает reader до публикации первого пакета, затем только чтение.
    std::atomic<int> error{0};
    int offset = 0;
    std::thread worker;
    ~Input() {
        stop = true;
        if (worker.joinable()) worker.join();
        if (stream) {
            const int rc = AAudioStream_close(stream);
            if (rc < 0) DEBUG_ERROR(DEBUG_CATEGORY_CALL, "AAudio input close=%d", rc);
        }
    }
    void drain() {
        if (setpriority(PRIO_PROCESS, 0, -16)) DEBUG_WARN(DEBUG_CATEGORY_CALL, "AAudio input priority errno=%d", errno);
        int64_t frame = -1, ns = -1, nextStamp = 0, total = 0, unread = -1;
        const timespec pause{0, std::clamp<long>(burst * 1000000000L / 48000 / 4, 250000, 2000000)};
        while (!stop && !error) {
            const auto write = head.load(std::memory_order_relaxed);
            if (write - tail.load(std::memory_order_acquire) == chunks) {
                DEBUG_ERROR(DEBUG_CATEGORY_CALL, "AAudio reader queue full packets=%u burst=%d startupFrames=%lld",
                            chunks, burst, (long long)origin);
                error = AAUDIO_ERROR_WOULD_BLOCK;
                break;
            }
            auto& block = ring[write % chunks];
            const int result = AAudioStream_read(stream, block.pcm, 960, 0);
            if (result < 0) { error = result; break; }
            if (!result) { nanosleep(&pause, nullptr); continue; }
            timespec now{};
            clock_gettime(CLOCK_MONOTONIC, &now);
            block.at = now.tv_sec * 1000000000LL + now.tv_nsec;
            total += result;
            block.endFrame = total;
            if (block.at >= nextStamp) {
                // Только reader обращается к позициям потока. Снимок после чтения, без дополнительного ожидания.
                const auto read = AAudioStream_getFramesRead(stream);
                const auto written = AAudioStream_getFramesWritten(stream);
                unread = read >= 0 && written >= read ? written - read : -1;
                if (AAudioStream_getDeviceId(stream) != device) { error = AAUDIO_ERROR_DISCONNECTED; break; }
                int64_t f = 0, t = 0;
                if (AAudioStream_getTimestamp(stream, CLOCK_MONOTONIC, &f, &t) == AAUDIO_OK && t > 0) {
                    frame = f; ns = t;
                }
                nextStamp = block.at + (ns > 0 ? 20000000 : 2000000);
            }
            // Пока Android подтверждает маршрут и открывает выход, продолжаем читать микрофон.
            // Начало шкалы PCM — первый блок для потребителя. После него пропускать блоки нельзя.
            if (!consuming.load(std::memory_order_acquire)) {
                origin = total;
                continue;
            }
            block.unread = unread;
            block.frame = frame >= origin ? frame - origin : -1;
            block.ns = ns;
            block.count = result;
            head.store(write + 1, std::memory_order_release);
        }
        if (error) DEBUG_WARN(DEBUG_CATEGORY_CALL, "AAudio input stopped error=%d", error.load());
    }
};
}

extern "C" {
JNIEXPORT jlong JNICALL Java_com_utun_chat_data_FastInput_open(JNIEnv*, jobject, jint device, jint preset, jint capacity) {
    if (capacity <= 0) {
        DEBUG_ERROR(DEBUG_CATEGORY_CALL, "Invalid AAudio input capacity=%d", capacity);
        return 0;
    }
    if (__builtin_available(android 28, *)) {
        try {
            auto in = std::make_unique<Input>();
            AAudioStreamBuilder* b = nullptr;
            int rc = AAudio_createStreamBuilder(&b);
            if (rc < 0) { DEBUG_WARN(DEBUG_CATEGORY_CALL, "AAudio input builder=%d", rc); return 0; }
            AAudioStreamBuilder_setDirection(b, AAUDIO_DIRECTION_INPUT);
            AAudioStreamBuilder_setDeviceId(b, device);
            AAudioStreamBuilder_setFormat(b, AAUDIO_FORMAT_PCM_I16);
            AAudioStreamBuilder_setSampleRate(b, 48000);
            AAudioStreamBuilder_setChannelCount(b, 1);
            AAudioStreamBuilder_setBufferCapacityInFrames(b, capacity);
            AAudioStreamBuilder_setSharingMode(b, AAUDIO_SHARING_MODE_SHARED);
            AAudioStreamBuilder_setPerformanceMode(b, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
            AAudioStreamBuilder_setInputPreset(b, preset);
            AAudioStreamBuilder_setErrorCallback(b, [](AAudioStream*, void* p, aaudio_result_t error) {
                static_cast<Input*>(p)->error = error;
            }, in.get());
            rc = AAudioStreamBuilder_openStream(b, &in->stream);
            if (int del = AAudioStreamBuilder_delete(b); del < 0) DEBUG_WARN(DEBUG_CATEGORY_CALL, "AAudio input builder delete=%d", del);
            if (rc < 0) { DEBUG_WARN(DEBUG_CATEGORY_CALL, "AAudio mic open preset=%d rc=%d", preset, rc); return 0; }
            auto* s = in->stream;
            in->burst = AAudioStream_getFramesPerBurst(s);
            in->device = device;
            if (AAudioStream_getSharingMode(s) != AAUDIO_SHARING_MODE_SHARED || AAudioStream_getSampleRate(s) != 48000 ||
                AAudioStream_getFormat(s) != AAUDIO_FORMAT_PCM_I16 || AAudioStream_getChannelCount(s) != 1 ||
                AAudioStream_getInputPreset(s) != preset || in->burst <= 0) {
                DEBUG_WARN(DEBUG_CATEGORY_CALL, "AAudio input format or preset rejected preset=%d", preset); return 0;
            }
            rc = AAudioStream_requestStart(s);
            if (rc < 0 || AAudioStream_getDeviceId(s) != device) {
                DEBUG_WARN(DEBUG_CATEGORY_CALL, "AAudio input start=%d device=%d expected=%d", rc, AAudioStream_getDeviceId(s), device);
                return 0;
            }
            in->capacity = AAudioStream_getBufferCapacityInFrames(s);
            in->size = AAudioStream_getBufferSizeInFrames(s);
            in->worker = std::thread(&Input::drain, in.get());
            DEBUG_INFO(DEBUG_CATEGORY_CALL, "AAudio mic SHARED device=%d preset=%d burst=%d requested=%d size=%d capacity=%d",
                       device, preset, in->burst, capacity, in->size, in->capacity);
            return reinterpret_cast<jlong>(in.release());
        } catch (const std::exception& e) { DEBUG_ERROR(DEBUG_CATEGORY_CALL, "AAudio mic start: %s", e.what()); }
    }
    return 0;
}

JNIEXPORT jint JNICALL Java_com_utun_chat_data_FastInput_read(JNIEnv* env, jobject, jlong handle,
                                                              jshortArray out, jint offset, jlongArray meta) {
    auto& in = *reinterpret_cast<Input*>(handle);
    if (in.error.load()) return in.error.load();
    if (!in.consuming.load(std::memory_order_relaxed)) in.consuming.store(true, std::memory_order_release);
    const auto index = in.tail.load(std::memory_order_relaxed), end = in.head.load(std::memory_order_acquire);
    if (index == end) return 0;
    const auto& p = in.ring[index % chunks];
    const int count = std::min(p.count - in.offset, env->GetArrayLength(out) - offset);
    if (offset < 0 || count <= 0 || env->GetArrayLength(meta) < 10) {
        DEBUG_ERROR(DEBUG_CATEGORY_CALL, "AAudio input invalid read offset=%d count=%d", offset, count); return AAUDIO_ERROR_ILLEGAL_ARGUMENT;
    }
    // Пакеты переменной длины. Позиции читаются до освобождения tail, в том числе при частичной выдаче.
    const auto& latest = in.ring[(end - 1) % chunks];
    const auto remaining = latest.endFrame - p.endFrame + p.count - in.offset - count;
    const jlong values[] = {p.frame, p.ns, p.at, in.burst, remaining, AAudioStream_getXRunCount(in.stream),
                            in.size, in.capacity, latest.unread, in.origin};
    env->SetShortArrayRegion(out, offset, count, p.pcm + in.offset);
    env->SetLongArrayRegion(meta, 0, std::size(values), values);
    in.offset += count;
    if (in.offset == p.count) { in.offset = 0; in.tail.store(index + 1, std::memory_order_release); }
    return count;
}

JNIEXPORT void JNICALL Java_com_utun_chat_data_FastInput_close(JNIEnv*, jobject, jlong handle) {
    delete reinterpret_cast<Input*>(handle);
}

// Нормированная корреляция акустического маркера с целым окном записи. Слабые пики отбрасываем.
JNIEXPORT jint JNICALL Java_com_utun_chat_data_FastInput_locate(JNIEnv* env, jobject, jshortArray signal, jshortArray mic, jint count) {
    const int n = env->GetArrayLength(signal);
    if (n != 960 || count < n || count > env->GetArrayLength(mic)) return -1;
    auto* a = env->GetShortArrayElements(signal, nullptr);
    if (!a) return -1;
    auto* b = env->GetShortArrayElements(mic, nullptr);
    if (!b) { env->ReleaseShortArrayElements(signal, a, JNI_ABORT); return -1; }
    double xx[4]{}, peak = 0;
    int best = -1;
    for (int i = 0; i < n; ++i) xx[i / 240] += double(a[i]) * a[i];
    for (int k = 0; k <= count - n; ++k) {
        double coeff = 0;
        int signs = 0;
        // На слабом входе Q8 одиночный пик среди тысяч смещений даёт ложные совпадения.
        // Требуем отклик одинаковой полярности во всех четырёх независимых частях маркера.
        for (int part = 0; part < 4; ++part) {
            int64_t dot = 0, power = 0;
            for (int i = part * 240; i < part * 240 + 240; ++i) {
                dot += int64_t(a[i]) * b[i+k];
                power += int64_t(b[i+k]) * b[i+k];
            }
            const double r = double(dot) / std::sqrt(1 + xx[part] * power);
            if (power < 240 * 4 || std::abs(r) < .10 || signs * r < 0) break;
            signs += r > 0 ? 1 : -1;
            coeff += r;
        }
        if (std::abs(signs) != 4) continue;
        const double corr = std::abs(coeff) * .25;
        if (corr > peak) { peak = corr; best = k; }
    }
    env->ReleaseShortArrayElements(signal, a, JNI_ABORT);
    env->ReleaseShortArrayElements(mic, b, JNI_ABORT);
    return peak > .21 ? best : -1;
}
}
