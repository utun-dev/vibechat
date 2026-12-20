/* Измеряем путь от начала смешивания до появления того же PCM на сыром входе.
 * Время AAudio/DSP и разность счётчиков двух независимо запущенных устройств не заменяют этот замер. */
#include <aaudio/AAudio.h>
#include <dlfcn.h>
#include <jni.h>
#include <pthread.h>
#include <sched.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <random>
#include <thread>
#include <vector>

#include "debug_config.h"
#include "mix_pcm_queue.h"
#include "voice_dsp/mic_processor.h"

namespace {
using namespace voice_dsp;
constexpr int Block = MumbleFrame;

int64_t nowUs() {
    timespec t{};
    clock_gettime(CLOCK_MONOTONIC, &t);
    return int64_t(t.tv_sec) * 1000000 + t.tv_nsec / 1000;
}

bool check(const char* operation, aaudio_result_t result) {
    if (result >= 0) return true;
    DEBUG_ERROR(DEBUG_CATEGORY_CALL, "acoustic %s result=%d %s", operation, result, AAudio_convertResultToText(result));
    return false;
}

// Политика действует на весь процесс стенда. Возвращаем её до открытия микрофона, в том числе при ошибке выхода.
bool openLegacyOutput(AAudioStreamBuilder* builder, AAudioStream** device) {
    auto get = reinterpret_cast<int32_t (*)()>(dlsym(RTLD_DEFAULT, "AAudio_getMMapPolicy"));
    auto set = reinterpret_cast<aaudio_result_t (*)(int32_t)>(dlsym(RTLD_DEFAULT, "AAudio_setMMapPolicy"));
    if (!get || !set) {
        DEBUG_ERROR(DEBUG_CATEGORY_CALL, "acoustic cannot select legacy output, AAudio MMAP policy API unavailable");
        return false;
    }
    constexpr int32_t never = 1; // AAUDIO_POLICY_NEVER в LineageOS, отсутствует в заголовке NDK r29.
    const auto previous = get();
    if (!check("get MMAP policy", previous) || !check("disable output MMAP", set(never))) return false;
    const bool opened = check("open legacy output", AAudioStreamBuilder_openStream(builder, device));
    if (!check("restore MMAP policy", set(previous))) return false;
    DEBUG_INFO(DEBUG_CATEGORY_CALL, "acoustic legacy output requested, restored process MMAP policy=%d", previous);
    return opened;
}

// Один писатель на направление. До close читателям доступен только опубликованный неизменяемый префикс.
struct Stream {
    AAudioStream* device = nullptr;
    std::vector<int16_t> pcm;
    std::vector<int64_t> at;
    std::atomic<int> frames{0}, error{0};
    int rate = Rate;
    int bursts = 0, peak = 0, initialXruns = -1;
    int64_t maxGapUs = 0;
    bool started = false;

    // Отдельная шкала позиций Android. Не участвует в акустическом измерении.
    struct Anchor { int frame; int64_t epochUs; };
    std::vector<Anchor> anchors;
    int badTimestamps = 0;

    Stream(int capacity, int channels) : pcm(capacity * channels), at(capacity) {
        anchors.reserve(capacity / 960 + 1);
    }
    ~Stream() { close(); }

    bool close() {
        if (!device) return true;
        const bool stopped = !started || check("stop", AAudioStream_requestStop(device));
        const bool closed = check("close", AAudioStream_close(device));
        device = nullptr;
        return stopped && closed;
    }

    bool room(int first, int count) {
        if (count > 0 && count <= int(at.size()) - first) return true;
        error = AAUDIO_ERROR_OUT_OF_RANGE;
        return false;
    }

    void publish(int first, int count, int64_t time) {
        if (first >= int(Rate)) maxGapUs = std::max(maxGapUs, time - at[first - 1]);
        std::fill_n(at.data() + first, count, time);
        ++bursts;
        peak = std::max(peak, count);
        frames.store(first + count, std::memory_order_release);
    }

    static void failed(AAudioStream*, void* ctx, aaudio_result_t result) { static_cast<Stream*>(ctx)->error = result; }

    bool open(int id, bool input, bool exclusive, AAudioStream_dataCallback callback, void* context, int buffer, int quantum,
              int profile, bool legacy = false, bool nativeRate = false, int periods = 0, bool session = false) {
        AAudioStreamBuilder* b = nullptr;
        if (!check("builder", AAudio_createStreamBuilder(&b))) return false;
        AAudioStreamBuilder_setDirection(b, input ? AAUDIO_DIRECTION_INPUT : AAUDIO_DIRECTION_OUTPUT);
        AAudioStreamBuilder_setDeviceId(b, id);
        if (session) AAudioStreamBuilder_setSessionId(b, AAUDIO_SESSION_ID_ALLOCATE);
        if (!nativeRate) AAudioStreamBuilder_setSampleRate(b, Rate);
        // Пока requestStart выхода удерживает поток, микрофон уже пишет. После старта сразу вычитываем накопленное.
        if (input) AAudioStreamBuilder_setBufferCapacityInFrames(b, 16384);
        AAudioStreamBuilder_setChannelCount(b, input ? 1 : 2);
        AAudioStreamBuilder_setFormat(b, AAUDIO_FORMAT_PCM_I16);
        AAudioStreamBuilder_setPerformanceMode(b, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
        AAudioStreamBuilder_setSharingMode(b, exclusive ? AAUDIO_SHARING_MODE_EXCLUSIVE : AAUDIO_SHARING_MODE_SHARED);
        if (input) AAudioStreamBuilder_setInputPreset(b, profile);
        else {
            AAudioStreamBuilder_setUsage(b, profile);
            const bool voice = profile == AAUDIO_USAGE_VOICE_COMMUNICATION;
            AAudioStreamBuilder_setContentType(b, voice ? AAUDIO_CONTENT_TYPE_SPEECH : AAUDIO_CONTENT_TYPE_MUSIC);
            if (__builtin_available(android 32, *))
                AAudioStreamBuilder_setSpatializationBehavior(b, AAUDIO_SPATIALIZATION_BEHAVIOR_NEVER);
        }
        if (callback) AAudioStreamBuilder_setDataCallback(b, callback, context);
        if (quantum) AAudioStreamBuilder_setFramesPerDataCallback(b, quantum);
        AAudioStreamBuilder_setErrorCallback(b, failed, this);
        const bool opened = legacy ? openLegacyOutput(b, &device)
                                   : check(input ? "open mic" : "open speaker", AAudioStreamBuilder_openStream(b, &device));
        check("delete builder", AAudioStreamBuilder_delete(b));
        if (!opened) return false;
        const int burst = AAudioStream_getFramesPerBurst(device);
        if (burst <= 0) {
            DEBUG_ERROR(DEBUG_CATEGORY_CALL, "acoustic invalid burst=%d input=%d", burst, input);
            return false;
        }
        const int size = buffer ? buffer : (periods ? periods : 2) * burst;
        if (!input && !check("buffer", AAudioStream_setBufferSizeInFrames(device, size))) return false;
        auto mmap = reinterpret_cast<bool (*)(AAudioStream*)>(dlsym(RTLD_DEFAULT, "AAudioStream_isMMapUsed"));
        const int actual = AAudioStream_getDeviceId(device);
        rate = AAudioStream_getSampleRate(device);
        DEBUG_INFO(DEBUG_CATEGORY_CALL, "acoustic %s id=%d exclusiveRequested=%d exclusive=%d mmap=%d performance=%d "
                   "burst=%d buffer=%d capacity=%d callback=%d quantum=%d session=%d presetOrUsage=%d rate=%d",
                   input ? "input" : "output", actual, exclusive, AAudioStream_getSharingMode(device) == AAUDIO_SHARING_MODE_EXCLUSIVE,
                   mmap ? int(mmap(device)) : -1, AAudioStream_getPerformanceMode(device), burst, AAudioStream_getBufferSizeInFrames(device),
                   AAudioStream_getBufferCapacityInFrames(device), callback != nullptr, quantum,
                   AAudioStream_getSessionId(device), input ? AAudioStream_getInputPreset(device) : AAudioStream_getUsage(device), rate);
        if (exclusive && AAudioStream_getSharingMode(device) != AAUDIO_SHARING_MODE_EXCLUSIVE)
            DEBUG_WARN(DEBUG_CATEGORY_CALL, "acoustic Android granted shared mode id=%d", actual);
        if (AAudioStream_getFormat(device) != AAUDIO_FORMAT_PCM_I16 || (rate != Rate && !(nativeRate && rate == 44100)) ||
            AAudioStream_getChannelCount(device) != (input ? 1 : 2) || (actual && actual != id) ||
            (legacy && (!mmap || mmap(device))) ||
            (input && AAudioStream_getInputPreset(device) != profile)) {
            DEBUG_ERROR(DEBUG_CATEGORY_CALL, "acoustic wrong format, source or route requested=%d actual=%d", id, actual);
            return false;
        }
        if (!actual) DEBUG_INFO(DEBUG_CATEGORY_CALL, "acoustic device pending until start input=%d requested=%d", input, id);
        return true;
    }

    bool start() {
        started = check("start", AAudioStream_requestStart(device));
        return started;
    }

    bool sampleClock() {
        int64_t frame, ns;
        auto r = AAudioStream_getTimestamp(device, CLOCK_MONOTONIC, &frame, &ns);
        if (r != AAUDIO_OK || frame < 0 || ns <= 0) { ++badTimestamps; return false; }
        anchors.push_back({frames.load(), ns / 1000 - frame * 1000000 / rate});
        return true;
    }

    // Устройство хранит PCM и метки в своей шкале. AEC и корреляция читают принятую часть на шкале 48 кГц.
    int referenceFrames() const {
        const int n = frames.load(std::memory_order_acquire);
        return n > 0 ? int(int64_t(n - 1) * Rate / rate) + 1 : 0;
    }

    int deviceFrame(int ref) const { return int(int64_t(ref) * rate / Rate); }

    // Для стендового шума интерполируем только копию опоры. Абсолютный индекс сохраняет фазу между порциями.
    const int16_t* reference(int first, int count, int16_t* scratch) const {
        if (rate == Rate) return pcm.data() + 2 * first;
        for (int i = 0; i < count; ++i) {
            const int64_t pos = int64_t(first + i) * rate;
            const int frame = int(pos / Rate), fraction = int(pos % Rate);
            for (int ch = 0; ch < 2; ++ch) {
                const int a = pcm[2 * frame + ch];
                const int b = fraction ? pcm[2 * (frame + 1) + ch] : a;
                scratch[2 * i + ch] = int16_t(a + (int64_t(b - a) * fraction) / Rate);
            }
        }
        return scratch;
    }

    // Последняя оценка AAudio вблизи рассматриваемого окна. Начала потоков могут различаться.
    int64_t epochAt(int first) const {
        auto after = std::upper_bound(anchors.begin(), anchors.end(), first, [](int f, const Anchor& a) { return f < a.frame; });
        if (after == anchors.begin() || first - (after - 1)->frame > rate / 10) return 0;
        return (after - 1)->epochUs;
    }

    void clockStats(bool input) const {
        if (badTimestamps || anchors.empty())
            DEBUG_WARN(DEBUG_CATEGORY_CALL, "acoustic timestamps input=%d available=%zu bad=%d", input, anchors.size(), badTimestamps);
        if (anchors.empty()) return;
        std::vector<int64_t> origin;
        for (auto& sample : anchors) origin.push_back(sample.epochUs);
        std::sort(origin.begin(), origin.end());
        auto p = [&](int percentile) { return origin[(origin.size() - 1) * percentile / 100]; };
        DEBUG_INFO(DEBUG_CATEGORY_CALL, "acoustic clock input=%d anchors=%zu frames=%d spreadP05P95Us=%lld spreadMaxUs=%lld",
                   input, origin.size(), frames.load(), (long long)(p(95) - p(5)), (long long)(p(100) - p(0)));
        // Эта оценка остаётся доступной, даже если системный AEC подавил тестовый сигнал.
        // Измеряет только отрезок до метки выхода или от метки входа, без акустической части.
        const int end = frames.load() - rate / 4;
        int64_t total = 0;
        int count = 0;
        for (int first = rate * 2; first < end; first += rate / 100) {
            const auto epoch = epochAt(first);
            if (!epoch) continue;
            const int limit = std::min(first + rate / 100, end);
            for (int i = first; i < limit; ++i) {
                const auto stamp = epoch + int64_t(i) * 1000000 / rate;
                total += input ? at[i] - stamp : stamp - at[i];
                ++count;
            }
        }
        if (count) DEBUG_INFO(DEBUG_CATEGORY_CALL, "acoustic clockSegment input=%d meanUs=%.1f frames=%d/%d",
                              input, double(total) / count, count, end - rate * 2);
        if (!count || count < end - rate * 2 || total < 0)
            DEBUG_WARN(DEBUG_CATEGORY_CALL, "acoustic unreliable clock segment input=%d valid=%d totalUs=%lld", input, count, (long long)total);
    }
};

struct Source {
    MixPcmQueue queue;
    std::vector<float> data;
    std::minstd_rand random;
    float previous = 0, smooth = 0;
    // AudioTrack при старте VoIP может запросить подряд несколько порций по 960 кадров.
    // Здесь запас только генератора сигнала. Время замера начинается при извлечении из queue.
    explicit Source(unsigned seed) : queue(8 * Block), data(queue.writable() * 2), random(seed) {}

    // Две независимые непериодические дорожки. Небольшая полоса сглаживания для динамика.
    bool fill() {
        const unsigned n = queue.writable();
        for (unsigned i = 0; i < n; ++i) {
            const float x = float(random()) / float(random.max()) - .5f;
            smooth = .55f * smooth + .45f * (x + previous);
            previous = x;
            data[2 * i] = data[2 * i + 1] = .26f * smooth;
        }
        return queue.write(data.data(), n) == n;
    }
};

struct Trial {
    Stream input, output;
    Source a, b;
    const int channel; // 0 — оба, 1 — только L, 2 — только R.
    const float gain; // Для шкалы громкости звонка снижаем уровень теста до формирования опоры AEC.
    MicProcessor dsp{1, MicProcessor::Mode::Adaptive};
    int missing = 0, pairs = 0, maxDspUs = 0;
    double rawEnergy = 0, cleanEnergy = 0;
    std::atomic<bool> stop{false};
    std::atomic<int64_t> originDeltaUs{INT64_MIN}; // Начало входа минус начало выхода, CLOCK_MONOTONIC.

    Trial(int capacity, int channel, float gain)
        : input(capacity, 1), output(capacity, 2), a(123), b(321), channel(channel), gain(gain) {}

    int pending = 0;
    int64_t mixedAt = 0, lastStep = 0, lastHead = -1;
    int64_t maxLoopUs = 0;
    int minDepth = 100000;
    int64_t acceptedUs = 0, consumedUs = 0;
    int accepted = 0, consumed = 0;

    void mix(int16_t* pcm, int n) {
        for (int i = 0; i < n; i += Block) {
            std::array<float, Block * 2> mix{};
            const int count = std::min(n - i, Block);
            missing += a.queue.mix(mix.data(), count);
            missing += b.queue.mix(mix.data(), count);
            if (channel) {
                for (int j = 2 - channel; j < count * 2; j += 2) mix[j] = 0;
            }
            for (int j = 0; j < count * 2; ++j)
                pcm[2 * i + j] = int16_t(std::clamp(std::lround(32768.f * gain * mix[j]), -32768L, 32767L));
        }
    }

    // Читаем позицию AAudio перед смешиванием. Короткая запись остаётся в том же буфере.
    bool pump(int target, int quantum) {
        auto* device = output.device;
        // Пока первая метка MMAP не получена, getFramesRead может стоять. Обслуживаем события AAudio и без write.
        aaudio_stream_state_t state;
        auto rc = AAudioStream_waitForStateChange(device, AAUDIO_STREAM_STATE_UNKNOWN, &state, 0);
        if (rc < 0 || state == AAUDIO_STREAM_STATE_DISCONNECTED) {
            output.error = rc < 0 ? rc : AAUDIO_ERROR_DISCONNECTED;
            return false;
        }
        for (;;) {
            const int first = output.frames.load(std::memory_order_relaxed);
            if (!pending) {
                const auto now = nowUs();
                const auto head = AAudioStream_getFramesRead(device);
                const auto depth = AAudioStream_getFramesWritten(device) - head;
                if (head != lastHead) {
                    // Когда модель AAudio впервые показала, что порция покинула очередь клиента.
                    const int end = int(std::min<int64_t>(head, first));
                    for (int i = int(std::max<int64_t>(lastHead, Rate * 2)); i < end; ++i) {
                        consumedUs += now - output.at[i];
                        ++consumed;
                    }
                    lastStep = now;
                    lastHead = head;
                }
                const int burst = AAudioStream_getFramesPerBurst(device);
                // Стартуем с запасом на набор аппаратных меток. Дальше дробим период без опережения следующего.
                const bool warm = first < int(Rate) / 2;
                const int limit = warm ? std::max(target, burst * 2) : target;
                if (depth + quantum > limit) return true;
                if (!warm) {
                    minDepth = std::min(minDepth, int(depth));
                    const int part = int(depth) - (limit - burst);
                    if (part > 0 && now - lastStep < frameUs(part)) return true;
                }
                if (!output.room(first, quantum)) return false;
                mixedAt = nowUs();
                mix(output.pcm.data() + 2 * first, quantum);
                pending = quantum;
            }
            int n = AAudioStream_write(device, output.pcm.data() + 2 * first, pending, 0);
            if (n < 0) { output.error = n; return false; }
            if (!n) return true;
            if (first >= int(Rate) * 2) {
                acceptedUs += (nowUs() - mixedAt) * n;
                accepted += n;
            }
            output.publish(first, n, mixedAt);
            pending -= n;
        }
    }

    static aaudio_data_callback_result_t render(AAudioStream*, void* ctx, void* buffer, int32_t n) {
        auto& self = *static_cast<Trial*>(ctx);
        auto& out = self.output;
        const auto begin = nowUs();
        const int first = out.frames.load(std::memory_order_relaxed);
        if (!out.room(first, n)) return AAUDIO_CALLBACK_RESULT_STOP;
        auto* pcm = static_cast<int16_t*>(buffer);
        self.mix(pcm, n);
        std::copy_n(pcm, n * 2, out.pcm.data() + first * 2);
        out.publish(first, n, begin);
        return AAUDIO_CALLBACK_RESULT_CONTINUE;
    }

    static aaudio_data_callback_result_t capture(AAudioStream*, void* ctx, void* buffer, int32_t n) {
        auto& in = static_cast<Trial*>(ctx)->input;
        const auto time = nowUs();
        const int first = in.frames.load(std::memory_order_relaxed);
        if (!in.room(first, n)) return AAUDIO_CALLBACK_RESULT_STOP;
        std::copy_n(static_cast<const int16_t*>(buffer), n, in.pcm.data() + first);
        in.publish(first, n, time);
        return AAUDIO_CALLBACK_RESULT_CONTINUE;
    }

    bool drain() {
        for (;;) {
            const int first = input.frames.load(std::memory_order_relaxed);
            const int limit = std::min(960, int(input.at.size()) - first);
            if (!input.room(first, limit)) return false;
            const int n = AAudioStream_read(input.device, input.pcm.data() + first, limit, 0);
            if (n < 0) { input.error = n; return false; }
            if (!n) return true;
            input.publish(first, n, nowUs());
        }
    }

    void process(bool appAec) {
        pthread_setname_np(pthread_self(), "probe-dsp");
        int mic = -1, ref = -1;
        while (!stop.load()) {
            if (!a.fill() || !b.fill()) { output.error = AAUDIO_ERROR_INTERNAL; break; }
            if (!appAec) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                continue;
            }
            const int in = input.frames.load(), out = output.referenceFrames();
            // Сопоставляем первый блок AEC с временем воспроизведения. Очередь AudioTrack может быть длиннее хвоста AEC.
            if (mic < 0 && std::min(in, out) >= 24000) {
                const int64_t delta = originDeltaUs.load();
                const int aligned = (delta > -2000000 && delta < 2000000) ? in + int(delta * Rate / 1000000) : -1;
                const bool timed = aligned > 0 && aligned <= out && out - aligned < int(Rate) / 2;
                if (!timed) DEBUG_WARN(DEBUG_CATEGORY_AEC, "acoustic AEC clocks unavailable or inconsistent in=%d out=%d ref=%d", in, out, aligned);
                mic = in;
                ref = timed ? aligned : out;
                DEBUG_INFO(DEBUG_CATEGORY_AEC, "acoustic AEC start mic=%d ref=%d timed=%d historyFrames=%d deltaUs=%lld", mic, ref, timed, out - ref,
                           (long long)(input.at[mic - 1] - output.at[output.deviceFrame(ref - 1)]));
            }
            while (mic >= 0 && mic + Block <= in && ref + Block <= out) {
                const auto before = nowUs();
                std::array<int16_t, Block> clean{};
                MicMetrics metrics{};
                std::array<int16_t, Block * 2> scratch;
                const auto* stereo = output.reference(ref, Block, scratch.data());
                auto age = dsp.pushAdaptive(input.pcm.data() + mic, stereo, Echo, clean.data(), &metrics);
                if (!age || *age) {
                    DEBUG_ERROR(DEBUG_CATEGORY_AEC, "acoustic no current AEC result pair=%d", pairs);
                    input.error = AAUDIO_ERROR_INTERNAL;
                    return;
                }
                ++pairs;
                if (pairs > 150) { rawEnergy += metrics.energy[0]; cleanEnergy += metrics.energy[3]; }
                maxDspUs = std::max(maxDspUs, int(nowUs() - before));
                mic += Block;
                ref += Block;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
};

// Независимые эпохи входа и выхода. Находим одно и то же непериодическое окно по PCM,
// затем берём разность времени чтения и начала микса для каждого отсчёта окна.
bool analyze(const Stream& in, const Stream& out, int channel, bool clean) {
    constexpr int Window = 1920;
    std::array<int16_t, Window * 2> scratch;
    int offset = 0, jumps = 0, lost = 0, windows = 0;
    int minOffset = INT32_MAX, maxOffset = INT32_MIN;
    double minCorr = 1, total = 0, polarity = 0;
    std::vector<int> times;
    constexpr int begin = Rate * 2;
    int silence = 0, zeros = 0;
    int64_t render = 0, gap = 0, capture = 0, timed = 0;
    for (int i = begin; i < in.frames - int(Rate) / 4; ++i) {
        zeros = in.pcm[i] ? 0 : zeros + 1;
        silence = std::max(silence, zeros);
    }
    for (int first = begin; first + Window <= out.referenceFrames() - int(Rate) / 4; first += Window) {
        const auto* reference = out.reference(first, Window, scratch.data()) + (channel == 2 ? 1 : 0);
        const auto mixed = out.at[out.deviceFrame(first)];
        const auto start = in.at.begin(), end = start + in.frames;
        const int low = int(std::lower_bound(start, end, mixed) - start);
        const int high = std::min(int(std::upper_bound(start, end, mixed + 250000) - start), in.frames - Window + 1);
        double xx = 0, best = 0, sign = 0, previousCorr = 0;
        int pos = 0;
        for (int i = 0; i < Window; ++i) {
            double x = reference[i * 2];
            xx += x * x;
        }
        auto search = [&](int from, int to) {
            for (int at = from; at < to; ++at) {
                double xy = 0, yy = 0;
                for (int i = 0; i < Window; ++i) {
                    const double y = in.pcm[at + i];
                    xy += y * reference[i * 2];
                    yy += y * y;
                }
                const auto corr = (polarity ? polarity * xy : std::abs(xy)) / std::sqrt(std::max(1., xx * yy));
                if (at == first + offset) previousCorr = corr;
                if (corr > best) { best = corr; pos = at; sign = xy < 0 ? -1 : 1; }
            }
        };
        if (!times.empty()) search(std::max(low, first + offset - 24), std::min(high, first + offset + 25));
        if (best < .18) search(low, high);
        ++windows;
        minCorr = std::min(minCorr, best);
        total += best;
        if (best < .18) {
            if (++lost <= 3) DEBUG_WARN(DEBUG_CATEGORY_CALL, "acoustic weak signal frame=%d corr=%.3f candidateShift=%d",
                                        first, best, pos - first);
            if (lost >= 5) break;
            continue;
        }
        if (!times.empty() && std::abs(pos - first - offset) > 4) {
            if (++jumps <= 12) DEBUG_WARN(DEBUG_CATEGORY_CALL,
                "acoustic discontinuity frame=%d shift=%d corr=%.4f previousCorr=%.4f offset=%d",
                first, pos - first - offset, best, previousCorr, pos - first);
        }
        polarity = sign;
        offset = pos - first;
        minOffset = std::min(minOffset, offset);
        maxOffset = std::max(maxOffset, offset);
        const int64_t outBase = out.epochAt(out.deviceFrame(first)), inBase = in.epochAt(pos);
        for (int i = 0; i < Window; ++i) {
            const auto time = out.at[out.deviceFrame(first + i)];
            times.push_back(int(in.at[pos + i] - time));
            if (outBase && inBase) {
                const auto play = outBase + frameUs(first + i), record = inBase + frameUs(pos + i);
                render += play - time;
                gap += record - play;
                capture += in.at[pos + i] - record;
                ++timed;
            }
        }
    }
    if (times.empty()) {
        DEBUG_ERROR(DEBUG_CATEGORY_CALL, "acoustic no match windows=%d lost=%d", windows, lost);
        return false;
    }
    if (timed) {
        const double count = double(timed);
        DEBUG_INFO(DEBUG_CATEGORY_CALL, "acoustic estimatedMeanUs mixToOut=%.1f outToIn=%.1f inToRead=%.1f total=%.1f samples=%lld/%zu",
                   render / count, gap / count, capture / count, (render + gap + capture) / count, (long long)timed, times.size());
        if (render < 0 || gap < 0 || capture < 0 || size_t(timed) != times.size())
            DEBUG_WARN(DEBUG_CATEGORY_CALL, "acoustic incomplete or inconsistent Android clocks, use correlation for totals");
    }
    std::sort(times.begin(), times.end());
    DEBUG_INFO(DEBUG_CATEGORY_CALL, "acoustic offset rangeFrames=%d..%d span=%d", minOffset, maxOffset, maxOffset - minOffset);
    auto q = [&](int p) { return times[(times.size() - 1) * p / 100]; };
    DEBUG_INFO(DEBUG_CATEGORY_CALL, "ACOUSTIC windows=%d weak=%d jumps=%d corrMinMean=%.3f/%.3f min_p50_p95_p99_max_us=%d/%d/%d/%d/%d",
               windows, lost, jumps, minCorr, total / windows, q(0), q(50), q(95), q(99), q(100));
    const auto late = times.end() - std::lower_bound(times.begin(), times.end(), 10000);
    clean = clean && !lost && !jumps && silence < 48 && q(0) > 0;
    DEBUG_INFO(DEBUG_CATEGORY_CALL, "ACOUSTIC maxSilentFrames=%d atLeast10ms=%lld/%zu clean=%d under10ms=%d",
               silence, (long long)late, times.size(), clean, clean && !late);
    return clean;
}
} // namespace

extern "C" JNIEXPORT jboolean JNICALL Java_com_utun_audioprobe_AcousticActivity_measure(
    JNIEnv* env, jobject self, jint speaker, jint mic, jint seconds, jint buffer, jint quantum,
    jboolean sharedOut, jboolean exclusiveIn, jboolean callbackIn, jint usage, jint target, jboolean spin,
    jboolean legacyOut, jint channel, jint preset, jboolean nativeRate, jint periods, jint effect) try {
    const bool appAec = preset != AAUDIO_INPUT_PRESET_VOICE_COMMUNICATION;
    if (periods < 0 || periods > 8 || (periods && buffer) || effect < -1 || effect > 1 || (appAec && effect >= 0)) {
        DEBUG_ERROR(DEBUG_CATEGORY_CALL, "acoustic invalid periods=%d buffer=%d effect=%d preset=%d", periods, buffer, effect, preset);
        return false;
    }
    if (preset != AAUDIO_INPUT_PRESET_UNPROCESSED && preset != AAUDIO_INPUT_PRESET_VOICE_RECOGNITION &&
        preset != AAUDIO_INPUT_PRESET_VOICE_PERFORMANCE && appAec) {
        DEBUG_ERROR(DEBUG_CATEGORY_CALL, "acoustic invalid input preset=%d", preset);
        return false;
    }
    if (channel < 0 || channel > 2 || ((legacyOut || nativeRate) && target) || (spin && !target) ||
        target < 0 || target > 1920 || (target && (quantum <= 0 || quantum > target)) ||
        (usage != AAUDIO_USAGE_MEDIA && usage != AAUDIO_USAGE_GAME && usage != AAUDIO_USAGE_VOICE_COMMUNICATION &&
         usage != AAUDIO_USAGE_NOTIFICATION_RINGTONE) ||
        seconds < 4 || seconds > 60 || buffer < 0 || buffer > 4096 || quantum < 0 || quantum > 960) {
        DEBUG_ERROR(DEBUG_CATEGORY_CALL, "acoustic invalid seconds=%d buffer=%d quantum=%d target=%d usage=%d spin=%d legacyOut=%d channel=%d",
                    seconds, buffer, quantum, target, usage, spin, legacyOut, channel);
        return false;
    }
    auto cancelled = env->GetFieldID(env->GetObjectClass(self), "cancelled", "Z");
    if (!cancelled) {
        DEBUG_ERROR(DEBUG_CATEGORY_CALL, "acoustic cancellation field missing");
        return false;
    }
    Trial t((seconds + 3) * Rate, channel, usage == AAUDIO_USAGE_NOTIFICATION_RINGTONE ? 0.125f : 1.f);
    auto& in = t.input;
    auto& out = t.output;
    if ((appAec && !t.dsp.valid()) || !t.a.fill() || !t.b.fill()) {
        DEBUG_ERROR(DEBUG_CATEGORY_AEC, "acoustic cannot initialize DSP or sources");
        return false;
    }
    if (!out.open(speaker, false, !sharedOut && !legacyOut, target ? nullptr : Trial::render, &t, buffer,
                  target ? 0 : quantum, usage, legacyOut, nativeRate, periods) ||
        !in.open(mic, true, exclusiveIn, callbackIn ? Trial::capture : nullptr, &t, 0, 0, preset, false, false, 0, effect >= 0)) return false;
    if (effect >= 0) {
        auto configure = env->GetMethodID(env->GetObjectClass(self), "configureAec", "(IZ)V");
        if (!configure) {
            DEBUG_ERROR(DEBUG_CATEGORY_AEC, "acoustic platform AEC method missing");
            return false;
        }
        env->CallVoidMethod(self, configure, jint(AAudioStream_getSessionId(in.device)), jboolean(effect));
        if (env->ExceptionCheck()) {
            DEBUG_ERROR(DEBUG_CATEGORY_AEC, "acoustic platform AEC setup failed requested=%d", effect);
            return false;
        }
    }
    if (target && (target < AAudioStream_getFramesPerBurst(out.device) || target > AAudioStream_getBufferSizeInFrames(out.device) ||
                   target % quantum || AAudioStream_getFramesPerBurst(out.device) % quantum)) {
        DEBUG_ERROR(DEBUG_CATEGORY_CALL, "acoustic invalid queue target=%d quantum=%d burst=%d buffer=%d", target, quantum,
                    AAudioStream_getFramesPerBurst(out.device), AAudioStream_getBufferSizeInFrames(out.device));
        return false;
    }
    DEBUG_INFO(DEBUG_CATEGORY_CALL, "acoustic pump target=%d quantum=%d seconds=%d spin=%d channel=%d gain=%.3f",
               target, quantum, seconds, spin, channel, t.gain);
    std::thread worker(&Trial::process, &t, appAec);
    if (prctl(PR_SET_TIMERSLACK, 1UL, 0UL, 0UL, 0UL) != 0) DEBUG_WARN(DEBUG_CATEGORY_CALL, "acoustic timer slack errno=%d", errno);
    const auto startIn = nowUs();
    bool ok = in.start();
    const auto startOut = nowUs();
    ok = ok && out.start();
    const auto start = nowUs();
    auto nextCheck = start, last = start;
    int incidents = 0;
    struct Incident { int64_t elapsed, gap; int in, out; };
    std::array<Incident, 8> history{};
    int xrIn = 0, xrOut = 0;
    while (ok && !in.error && !out.error) {
        auto now = nowUs();
        if (now - start >= seconds * 1000000LL) break;
        const auto elapsed = now - start;
        if (elapsed >= 1000000) t.maxLoopUs = std::max(t.maxLoopUs, now - last);
        if (now >= nextCheck) {
            if (env->GetBooleanField(self, cancelled)) break;
            nextCheck = now + 20000;
            if (elapsed >= 300000) {
                const bool micReady = in.sampleClock();
                const bool speakerReady = out.sampleClock();
                if (micReady && speakerReady) t.originDeltaUs = in.anchors.back().epochUs - out.anchors.back().epochUs;
            }
            if (elapsed >= 1000000 && in.initialXruns < 0) {
                in.initialXruns = xrIn;
                out.initialXruns = xrOut;
            }
            if (elapsed > 1000000 && (std::min(in.frames.load(), out.referenceFrames()) < (elapsed - 500000) * Rate / 1000000 ||
                                      AAudioStream_getDeviceId(in.device) != mic || AAudioStream_getDeviceId(out.device) != speaker)) {
                DEBUG_ERROR(DEBUG_CATEGORY_CALL, "acoustic stalled or rerouted mic=%d/%d speaker=%d/%d elapsedUs=%lld",
                            AAudioStream_getDeviceId(in.device), in.frames.load(), AAudioStream_getDeviceId(out.device), out.frames.load(),
                            (long long)elapsed);
                ok = false;
                break;
            }
        }
        if (target && !t.pump(target, quantum)) break;
        if (!callbackIn && !t.drain()) break;
        const auto x = AAudioStream_getXRunCount(in.device), y = AAudioStream_getXRunCount(out.device);
        if (x != xrIn || y != xrOut) {
            if (incidents < int(history.size())) history[incidents] = {elapsed, now - last, x, y};
            ++incidents;
            xrIn = x;
            xrOut = y;
        }
        last = now;
        // Непрерывный опрос только по явной команде стенду. Нагрузка близка к одному ядру.
        if (!spin) std::this_thread::sleep_for(std::chrono::microseconds(target ? 80 : callbackIn ? 10000 : 150));
    }
    ok = out.close() && ok;
    ok = in.close() && ok;
    t.stop = true;
    worker.join();
    DEBUG_INFO(DEBUG_CATEGORY_CALL, "acoustic requestStartUs input=%lld output=%lld", (long long)(startOut - startIn),
               (long long)(start - startOut));
    if (sched_getscheduler(0) == SCHED_RR) {
        sched_param normal{};
        if (sched_setscheduler(0, SCHED_OTHER, &normal)) DEBUG_WARN(DEBUG_CATEGORY_CALL, "acoustic reset RR errno=%d", errno);
    }
    if (setpriority(PRIO_PROCESS, 0, 0) != 0) DEBUG_WARN(DEBUG_CATEGORY_CALL, "acoustic normal priority errno=%d", errno);
    in.clockStats(true);
    out.clockStats(false);
    if (t.accepted && t.consumed)
        DEBUG_INFO(DEBUG_CATEGORY_CALL, "acoustic outputMeanUs mixToWrite=%.1f mixToHead=%.1f accepted=%d consumed=%d",
                   double(t.acceptedUs) / t.accepted, double(t.consumedUs) / t.consumed, t.accepted, t.consumed);
    DEBUG_INFO(DEBUG_CATEGORY_CALL, "acoustic pumped=%d minDepth=%d maxLoopUs=%lld maxMicGapUs=%lld maxOutputGapUs=%lld incidents=%d",
               target != 0, target ? t.minDepth : -1, (long long)t.maxLoopUs, (long long)in.maxGapUs, (long long)out.maxGapUs, incidents);
    for (int i = 0; i < std::min(int(history.size()), incidents); ++i) {
        const auto& h = history[i];
        DEBUG_WARN(DEBUG_CATEGORY_CALL, "acoustic XRUN elapsedUs=%lld loopUs=%lld input=%d output=%d",
                   (long long)h.elapsed, (long long)h.gap, h.in, h.out);
    }
    if (appAec) DEBUG_INFO(DEBUG_CATEGORY_AEC, "acoustic app AEC attenuationDb=%.2f", 10 * std::log10((1e-10 + t.rawEnergy) / (1e-10 + t.cleanEnergy)));
    DEBUG_INFO(DEBUG_CATEGORY_CALL, "acoustic reads=%d peak=%d renders=%d peak=%d missing=%d AECpairs=%d peakDspUs=%d appAec=%d "
               "xruns=%d/%d warm=%d/%d", in.bursts, in.peak, out.bursts, out.peak, t.missing, t.pairs, t.maxDspUs, appAec,
               xrIn, xrOut, in.initialXruns, out.initialXruns);
    ok = check("input", in.error) && ok;
    ok = check("output", out.error) && ok;
    if (!ok || env->GetBooleanField(self, cancelled)) return false;
    const int required = appAec ? (seconds - 1) * int(Rate) / Block : 0;
    if (t.missing || t.pairs < required)
        DEBUG_WARN(DEBUG_CATEGORY_CALL, "acoustic missing frames=%d AEC pairs=%d required=%d", t.missing, t.pairs, required);
    return analyze(in, out, channel, !t.missing && t.pairs >= required && !incidents && xrIn == 0 && xrOut == 0);
} catch (const std::exception& e) {
    DEBUG_ERROR(DEBUG_CATEGORY_CALL, "acoustic setup failed: %s", e.what());
    return false;
}
