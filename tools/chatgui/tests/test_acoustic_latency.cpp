/* Локальная акустическая петля Low Latency. Метка подменяет PCM на входе DSP.
 * Сырой микрофон остаётся только у измерителя, на динамики попадает тестовый сигнал.
 * Начало и возврат отсчитываем в сэмплах одного входа, без часов драйвера.
 * io — общий PipeWire, io-alsa — mmap_readi, io-readi — контроль без mmap.
 * io-dma — прямое чтение доступной части кольца. Частота входа задаётся после шага проверки.
 * Пример для микрофона 192 кГц и микшера 48 кГц: --acoustic-latency <source> 3 io-dma 10 64 192000.
 * --io-stability <source> io|io-dma <секунды> [пауза мкс] — только тишина, без сохранения PCM микрофона.
 * Пауза один раз задерживает читателя после двух секунд работы. Недобор даже при проверке паузы даёт код 3. */
#include "../src/audio_realtime_linux.h"
#include "../src/acoustic_loop.h"
#include "../transport/pipewire_cycles.h"
#include <cstring>
#include <ctime>
#include "../src/audio_event_queue.h"
#include "../src/mic_capture_dsp.h"
#include "../src/mix_pcm_queue.h"
#include "../src/sound_manager.h"
#include "../src/stream_lc3plus.h"
#include "../src/stream_mixed_audio.h"
#include "audio_compressor.h"
#include "stream/stream_live_policy.h"
#include "stream/stream_media.h"
#include "u_async.h"

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QScopeGuard>
#include <QThread>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <climits>
#include <cmath>
#include <memory>
#include <numeric>
#include <semaphore>
#include <thread>
#include <vector>

namespace {
constexpr unsigned block = 480, packet = STREAM_MEDIA_LC3PLUS_SAMPLES;
using namespace acoustic;
constexpr unsigned probes = 16, warmup = 48000;
static_assert(window + Sweep{}.size() < interval && block % packet == 0);

int64_t nowUs() {
    using namespace std::chrono;
    return duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count();
}


// Метка микшера соответствует последнему отсчёту каждой группы из 1, 2 или 4 кадров.
// Фаза привязана к началу захвата, в том числе при разрыве группы на границе DMA-кольца.
// Этот выбор отсчётов используется только измерителем, звук микрофона не воспроизводится.
struct ProbeSlice {
    unsigned first, count;
    ProbeSlice(unsigned start, unsigned frames, unsigned ratio)
        : first(ratio - 1 - start % ratio), count((start % ratio + frames) / ratio) {}
};

// Только после остановки входа. На 192 кГц шум выше звукового диапазона маскирует метку при прореживании.
// Симметричный фильтр 12 кГц с окном Ханна центрируем на той же позиции, что и при выдаче метки микшеру.
std::vector<int16_t> probeWindows(const std::vector<int16_t>& native, unsigned ratio) {
    constexpr double pi = 3.141592653589793;
    const int radius = 12 * int(ratio), width = int(interval * ratio);
    std::vector<double> taps(2 * radius + 1);
    for (int j = -radius; j <= radius; ++j) {
        const double x = pi * j / (2 * ratio);
        taps[j + radius] = (j ? std::sin(x) / x : 1.) * (1 + std::cos(pi * j / radius));
    }
    const double scale = 1. / std::accumulate(taps.begin(), taps.end(), 0.);
    std::vector<int16_t> filtered(native.size() / ratio);
    for (size_t base = 0; base < native.size(); base += width) {
        const auto* in = native.data() + base;
        for (unsigned i = 0; i < interval; ++i) {
            const int center = int((i + 1) * ratio - 1);
            const int left = std::max(-radius, -center), right = std::min(radius, width - 1 - center);
            const auto sum = std::inner_product(in + (center + left), in + (center + right + 1), taps.begin() + (radius + left), 0.);
            filtered[base / ratio + i] = int16_t(std::clamp(std::lround(sum * scale), -32768L, 32767L));
        }
    }
    return filtered;
}

struct Block {
    std::array<int16_t, block * 2> pcm;
    int64_t adc, ready;
};

// Один экземпляр на поток. Сводку читаем только после остановки обоих устройств.
struct Cadence {
    int64_t previous = 0, longest = 0, sum = 0, worst = 0;
    unsigned callbacks = 0, timed = 0;
    void observe(int64_t now, int64_t delay) {
        if (previous) longest = std::max(longest, now - previous);
        previous = now;
        ++callbacks;
        if (delay >= 0) { sum += delay; worst = std::max(worst, delay); ++timed; }
    }
    double mean() const { return timed ? double(sum) / timed : -1.; }
};

// Единственный producer — рабочий поток микрофона. Пишем ровно полученную порцию.
// Единственный consumer — штатный RT-микшер. После старта его часы идут даже при недоборе.
struct IoPath {
    IoPath(unsigned frames, unsigned spacing, unsigned duration) : target(frames), stride(spacing), duration(duration) {}
    MixPcmQueue queue{8192, MixPcmQueue::Clock::Live, 0};
    const unsigned target, stride, duration;
    // Потоки пишут каждый свою пару меток. Читаем только после остановки обоих.
    struct Stamp { int64_t adc = 0, input = 0, mix = 0, dac = 0; };
    std::array<Stamp, probes> stamps{};
    unsigned inputIndex = 0, outputIndex = 0;
    unsigned minimum = UINT_MAX, maximum = 0, initial = 0;
    uint64_t firstGap = 0, lastGap = 0;
    uint64_t underruns = 0, missing = 0, warmupUnderruns = 0;
    unsigned breaks = 0, longestMissing = 0, tailMissing = 0;
    // Остаток в кадрах после выдачи кванта. Сравниваем секунду после прогрева и последнюю секунду.
    struct Depth {
        unsigned minimum = UINT_MAX, maximum = 0, calls = 0;
        uint64_t sum = 0;
        void add(unsigned n) {
            minimum = std::min(minimum, n);
            maximum = std::max(maximum, n);
            sum += n;
            ++calls;
        }
        double mean() const { return calls ? double(sum) / calls : -1.; }
    } steady, early, late;
    bool started = false;

    bool write(const int16_t* signal, unsigned frames, int64_t now, int64_t first) {
        const auto start = queue.next();
        while (inputIndex < probes && warmup + inputIndex * stride < start + frames) {
            const auto offset = warmup + inputIndex * stride - start;
            auto& stamp = stamps[inputIndex++];
            stamp.adc = first ? first + int64_t(offset) * 1000 / 48 : 0;
            stamp.input = now;
        }
        std::array<float, 960 * 2> pcm;
        if (!signal) pcm.fill(0.f);
        while (frames) {
            const auto part = std::min(frames, 960u);
            if (signal) {
                for (unsigned i = 0; i < 2 * part; ++i) pcm[i] = signal[i] / 32768.f;
                signal += part * 2;
            }
            if (queue.write(pcm.data(), part) != part) return false;
            frames -= part;
        }
        return true;
    }

    void render(float* out, unsigned n, int64_t now, int64_t first) {
        const auto ready = queue.buffered();
        if (!started && ready < std::max(n, target)) return;
        if (!started) { initial = ready; started = true; }
        minimum = std::min(minimum, ready);
        maximum = std::max(maximum, ready);
        const auto start = queue.position();
        const auto gap = queue.mix(out, n);
        if (start >= warmup) {
            const auto left = queue.buffered();
            steady.add(left);
            if (start < 2 * warmup) early.add(left);
            if (start + warmup >= duration) late.add(left);
        }
        if (outputIndex < probes && warmup + outputIndex * stride < start + n) {
            const auto offset = warmup + outputIndex * stride - start;
            auto& stamp = stamps[outputIndex++];
            if (offset < n - gap) {
                stamp.mix = now;
                stamp.dac = first ? first + int64_t(offset) * 1000 / 48 : 0;
            }
        }
        if (gap < n) tailMissing = 0;
        if (gap) {
            if (!tailMissing) ++breaks;
            tailMissing += gap;
            longestMissing = std::max(longestMissing, tailMissing);
            lastGap = queue.position() - gap;
            if (!underruns) firstGap = lastGap;
            ++underruns;
            missing += gap;
            if (queue.position() <= warmup) ++warmupUnderruns;
        }
    }
};

struct Loop {
    explicit Loop(bool raw) : chunk(raw ? packet : block) {}
    const unsigned chunk;
    StreamMixedAudio mixed;
    StreamMixedAudio::Status status{};
    std::unique_ptr<IoPath> io;
    Cadence input, output;
    AudioEventQueue<Block, 32> fifo;
    std::counting_semaphore<64> wake{0};
    std::atomic<bool> stop{false}, failed{false};
    std::atomic<unsigned> quantum{0}, xruns{0};
    std::atomic<uint64_t> generation{0}, accepted{0};
    int outputPeak = 0;
    unsigned dspGaps = 0, blocks = 0;
    int64_t dspAge = 0, codecTime = 0, wakeTime = 0, firstPacketAge = 0;
    int64_t peakDsp = 0, peakWake = 0, peakCodec = 0;
    unsigned timed = 0;
    uint64_t warmupUnderruns = 0;

    // В обычном режиме берём тот же минимум PCM, что и у плеера. В raw проверяем нижний предел.
    unsigned pcmFloor() const {
        if (chunk != packet) return stream_mix_reserve::liveFloor(StreamMixOutput::Alsa, quantum, packet, status.safety);
        const auto frames = std::max(packet, 2 * quantum) + status.safety;
        return StreamMixTiming::pcmTarget(StreamMixOutput::Alsa, frames, 0, packet);
    }

    void render(float* out, unsigned n, const StreamMixTiming& timing) {
        if (timing.output != StreamMixOutput::Alsa) {
            if (generation) failed = true;
            return;
        }
        quantum = timing.quantum;
        const auto previous = generation.exchange(timing.generation);
        if (previous && previous != timing.generation) failed = true;
        if (failed || stop) return;
        const auto now = nowUs();
        output.observe(now, timing.firstUs - now);
        if (io) io->render(out, n, now, timing.firstUs);
        else mixed.render(out, n, timing, 1, now, 0.30f);
        for (unsigned i = 0; i < 2 * n; ++i) out[i] = std::clamp(out[i], -0.15f, 0.15f);
    }

    void processed(const AudioCapture::Frame& frame) {
        if (failed) return;
        if (!frame.pcm || frame.frames != chunk || frame.channels != 2 || frame.missing) {
            qCritical("acoustic: invalid DSP frame %u x %d missing=%d", frame.frames, frame.channels, frame.missing);
            failed = true;
            return;
        }
        if (frame.gapBefore || frame.lostBefore) ++dspGaps;
        Block b{};
        std::copy_n(frame.pcm, chunk * 2, b.pcm.begin());
        b.adc = frame.captureEstimateUs;
        b.ready = nowUs();
        if (fifo.push(b)) wake.release();
        else { qCritical("acoustic: LC3plus queue overflow"); failed = true; }
    }

    // Вместо сети передаём каждый готовый пакет прямо декодеру. RT-микшер читает только готовый PCM.
    void codec(void* encoder, stream_playback_audio* audio, unsigned targetMs, unsigned floor, stream_playback_audio_push_state control) {
        std::unique_ptr<audio_compressor, decltype(&audio_compressor_destroy)> compressor(audio_compressor_create(), audio_compressor_destroy);
        if (!compressor || audio_compressor_configure_live(compressor.get(), 48000, 2, 1, 20, 2, packet, 1)) {
            qCritical("acoustic: cannot initialize stream compressor");
            failed = true;
            return;
        }
        audio_compressor_set_external_vad(compressor.get(), 1, 0); // Метка не является речью, рост усиления закрыт.
        uasync_request_realtime_worker("stream-lc3", 7);
        const auto goal = stream_mix_reserve::pcmFrames(targetMs, floor, 0);
        bool play = false;
        int64_t pts = 0;
        while (!failed) {
            uasync_realtime_checkpoint();
            wake.acquire();
            if (stop) return;
            Block b;
            if (!fifo.pop(b)) { qCritical("acoustic: LC3plus queue detached"); failed = true; return; }
            const auto start = nowUs();
            if (b.adc) {
                dspAge += b.ready - b.adc;
                peakDsp = std::max(peakDsp, b.ready - b.adc);
                ++timed;
            }
            wakeTime += start - b.ready;
            peakWake = std::max(peakWake, start - b.ready);
            mixed.read(status);
            if (blocks * chunk < warmup) warmupUnderruns = status.gap.count;
            const auto nextFloor = pcmFloor();
            control.live_pts_us = pts;
            if (stream_playback_audio_prepare_push(audio, &control) ||
                (nextFloor != floor && stream_playback_audio_set_target_frames(audio, nextFloor))) {
                qCritical("acoustic: cannot update live PCM floor=%u", nextFloor);
                failed = true;
                return;
            }
            floor = nextFloor;
            for (unsigned offset = 0; offset < chunk; offset += packet) {
                uint8_t bytes[STREAM_MEDIA_LC3PLUS_BYTES];
                auto* pcm = b.pcm.data() + 2 * offset;
                if (audio_compressor_process_frame(compressor.get(), pcm, pcm, 2 * packet)) {
                    qCritical("acoustic: compressor failed pts_us=%lld", (long long)pts);
                    failed = true;
                    return;
                }
                const int size = streamLc3Encode(encoder, pcm, bytes);
                if (!offset && b.adc) firstPacketAge += nowUs() - b.adc;
                const int rc = size > 0 ? stream_playback_audio_feed_push(audio, pts, bytes, size) : -1;
                if (rc != 0) {
                    qCritical("acoustic: LC3plus loop failed pts_us=%lld bytes=%d result=%d", (long long)pts, size, rc);
                    failed = true;
                    return;
                }
                pts += packet * 1000 / 48;
            }
            const auto elapsed = nowUs() - start;
            codecTime += elapsed;
            peakCodec = std::max(peakCodec, elapsed);
            if (elapsed > chunk * 1000 / 48) qWarning("acoustic: slow codec block=%u elapsed_us=%lld", blocks, (long long)elapsed);
            ++blocks;
            play |= stream_playback_audio_buffered(audio) >= goal;
            mixed.publish({audio, 1, generation.load(), 1, pts, pts - packet * 1000 / 48, targetMs, floor, play});
        }
    }
};

bool waitFor(int timeoutMs, auto ready) {
    QElapsedTimer timer;
    timer.start();
    while (!ready() && timer.elapsed() < timeoutMs) {
        QCoreApplication::processEvents();
        QThread::msleep(5);
    }
    return ready();
}

int report(const Sweep& sweep, const std::vector<int16_t>& mic, double targetMs, const QString& mode, bool continuous, const IoPath* io = nullptr) {
    std::vector<unsigned> delays;
    double input = 0, queue = 0, output = 0, other = 0;
    unsigned timed = 0;
    for (unsigned i = 0; i < probes; ++i) {
        const auto peak = locate(sweep, mic.data() + i * interval);
        qInfo("acoustic: probe=%u frames=%u ms=%.3f correlation=%.3f accepted=%d",
              i + 1, peak.frames, peak.frames / 48., peak.score, peak.valid());
        if (!peak.valid()) continue;
        delays.push_back(peak.frames);
        if (!io || !continuous) continue;
        const auto& s = io->stamps[i];
        if (!s.adc || !s.input || !s.mix || !s.dac) continue;
        input += s.input - s.adc;
        queue += s.mix - s.input;
        output += s.dac - s.mix;
        other += peak.frames * 1000. / 48 - (s.dac - s.adc);
        ++timed;
    }
    if (delays.size() < probes * 3 / 4 || !continuous) {
        qCritical("acoustic: invalid series continuous=%d detected=%zu/%u", continuous, delays.size(), probes);
        return 1;
    }
    std::sort(delays.begin(), delays.end());
    const auto n = delays.size();
    if (timed) qInfo("acoustic: stamps=%u adc_to_input_us=%.1f input_to_mix_us=%.1f mix_to_dac_us=%.1f residual_us=%.1f total_us=%.1f",
                     timed, input / timed, queue / timed, output / timed, other / timed, (input + queue + output + other) / timed);
    qInfo("acoustic: mode=%s reserve_ms=%.3f detected=%zu/%u min_ms=%.3f median_ms=%.3f p95_ms=%.3f max_ms=%.3f",
          qPrintable(mode), targetMs, n, probes, delays.front() / 48., (delays[n / 2] + delays[(n - 1) / 2]) / 96.,
          delays[(95 * n - 1) / 100] / 48., delays.back() / 48.);
    return 0;
}
} // namespace

static int checkAcousticMix(unsigned period, unsigned initial) {
    if (!period || period > 64) { qCritical("acoustic: invalid test input period=%u", period); return 1; }
    // За секунду проходят несколько оборотов кольца. Проверяем каждую позицию поверх уже звучащего канала.
    IoPath path(StreamMixBuffer::DefaultReserve, interval, warmup + 960);
    for (unsigned at = 0; at < warmup + 960; at += 2) {
        const auto start = 1000000 + at * 1000 / 48;
        if (at % period == 0) {
            std::array<int16_t, 128> pcm;
            for (unsigned i = 0; i < period; ++i) pcm[i * 2] = pcm[i * 2 + 1] = (at + i) % 8191;
            if (!path.write(pcm.data(), period, start + 1400, start)) { qCritical("acoustic: synthetic input overflow at=%u", at); return 1; }
        }
        if (at % 30 != 0) continue;
        std::array<float, 60> mix;
        mix.fill(0.25f);
        path.render(mix.data(), 30, start + 1400, start + 3400);
        for (unsigned i = 0; i < 30; ++i) {
            const auto value = at < 150 ? 0u : (at - 150 + i) % 8191;
            const float expected = 0.25f + value / 32768.f;
            if (mix[i * 2] != expected || mix[i * 2 + 1] != expected) {
                qCritical("acoustic: stereo mix diverged at=%u frame=%u expected=%f", at, i, expected);
                return 1;
            }
        }
    }
    if (path.underruns || path.initial != initial || path.queue.buffered() != 150) {
        qCritical("acoustic: PCM timing mismatch period=%u initial=%u queued=%u underruns=%llu",
                  period, path.initial, path.queue.buffered(), (unsigned long long)path.underruns);
        return 1;
    }
    const auto& stamp = path.stamps.front();
    if (stamp.input - stamp.adc != 1400 || stamp.mix - stamp.input != 3125 || stamp.dac - stamp.mix != 2000) {
        qCritical("acoustic: unexpected capture, mix or output timestamp");
        return 1;
    }
    qInfo("acoustic: %u-frame capture and 30-frame mixer passed with %u initial frames", period, initial);
    return 0;
}

// Из 180 кадров готовы только 144. Нехватка в двух квантах составляет один разрыв на 36 кадров.
// После догоняющего чтения нужны кадры с позиции 180. Остальные дорожки звучат всё это время.
static int checkLateInput() {
    IoPath path(144, interval, 5 * warmup);
    std::array<float, 60> mix;
    if (!path.write(nullptr, 144, 0, 0)) { qCritical("acoustic: silent prefill failed"); return 1; }
    for (unsigned i = 0; i < 6; ++i) {
        mix.fill(0.25f);
        path.render(mix.data(), 30, 0, 0);
        if (!std::all_of(mix.begin(), mix.end(), [](float v) { return v == 0.25f; })) {
            qCritical("acoustic: stalled input modified another channel at quantum=%u", i);
            return 1;
        }
    }
    if (path.breaks != 1 || path.underruns != 2 || path.tailMissing != 36 || path.longestMissing != 36 || path.missing != 36) {
        qCritical("acoustic: incorrect shortage count breaks=%u longest=%u tail=%u", path.breaks, path.longestMissing, path.tailMissing);
        return 1;
    }
    std::array<int16_t, 288> delayed;
    for (unsigned i = 0; i < delayed.size(); ++i) delayed[i] = 144 + i / 2;
    if (!path.write(delayed.data(), 144, 0, 0)) { qCritical("acoustic: catch-up write failed"); return 1; }
    mix.fill(0.25f);
    path.render(mix.data(), 30, 0, 0);
    for (unsigned i = 0; i < mix.size(); ++i) {
        if (mix[i] != 0.25f + (180 + i / 2) / 32768.f || path.tailMissing || path.queue.buffered() != 78) {
            qCritical("acoustic: recovery diverged sample=%u tail=%u buffered=%u", i, path.tailMissing, path.queue.buffered());
            return 1;
        }
    }
    qInfo("acoustic: late input skipped 36 expired frames and resumed at frame 180");
    return 0;
}

static int checkContinuousLoop() {
    auto loop = std::make_unique<AcousticLoop>();
    // Виртуальная петля 240 кадров (5 мс). Запас трансляции не должен сдвигать метку.
    std::array<int16_t, 240> echo{};
    const int before = audio_path::queue.get();
    for (unsigned i = 0; i < 7300; ++i) {
        std::array<float, 60> mix{};
        auto* mic = echo.data() + (30 * i) % echo.size();
        if (i == 801) audio_path::queue.set(80);
        if (i == 4500) loop->xrun();
        const int64_t us = i * 625;
        loop->capture(mic, 30, 1, i == 3250, us);
        loop->render(mix.data(), 30, us);
        for (unsigned j = 0; j < 30; ++j) mic[j] = i >= 2000 && i < 2500 ? 0 : int16_t(mix[2 * j] * 32768);
        if (i % 200 == 0) loop->collect();
    }
    audio_path::queue.set(before);
    const auto s = loop->collect(true);
    qInfo("acoustic: direct matched=%llu missed=%llu broken=%llu min=%.3f last=%.3f",
          qulonglong(s.detected), qulonglong(s.missed), qulonglong(s.broken), s.minimum, s.last);
    if (s.detected != 3 || s.missed != 1 || s.broken != 2 || s.inputGaps != 1 || s.xruns != 1 ||
        s.minimum != 5.0 || s.maximum != 5.0 || loop->probes() != 6 || s.dropped != 0) {
        qCritical("acoustic: incorrect direct delay, missed gap/XRUN or stale marker");
        return 1;
    }
    return 0;
}

int acousticEstimatorTest() {
    PipeWireCycles cycles;
    int64_t cycleUs = 1000000;
    auto tick = [&](int delta, bool broken = false) { return cycles.observe(cycleUs += 1333 + delta, 64, broken); };
    tick(0);
    if (!tick(1333).forward || !tick(-1333).backward || tick(0).confirmed ||
        tick(1333, true).forward || tick(0).confirmed || !tick(1333).forward || !tick(0).confirmed ||
        cycles.largerPeriod() || !tick(1333).forward || !tick(0).confirmed || !cycles.largerPeriod()) {
        qCritical("acoustic: PipeWire cycle compensation or promotion error");
        return 1;
    }
    if (checkContinuousLoop()) return 1;
    for (unsigned ratio : {1u, 2u, 4u}) {
        unsigned start = 0, selected = 0;
        for (unsigned n : {1u, 2u, 33u, 7u, 1u, 112u}) {
            const ProbeSlice slice(start, n, ratio);
            for (unsigned i = 0; i < slice.count; ++i) {
                const auto offset = slice.first + i * ratio;
                if (offset >= n || start + offset + 1 != (selected + 1) * ratio) {
                    qCritical("acoustic: incorrect input phase ratio=%u start=%u offset=%u", ratio, start, offset);
                    return 1;
                }
                ++selected;
            }
            start += n;
            if (selected != start / ratio) { qCritical("acoustic: missing input sample ratio=%u start=%u", ratio, start); return 1; }
        }
    }
    // В обоих случаях 144 кадра достигаются после получения блока с позицией 128.
    if (checkAcousticMix(32, 160) || checkAcousticMix(64, 192) || checkLateInput()) return 1;
    const auto sweep = makeSweep();
    for (unsigned ratio : {2u, 4u}) {
        constexpr unsigned lag = 417;
        std::vector<int16_t> native(interval * ratio);
        for (unsigned i = 0; i < native.size(); ++i)
            native[i] = int16_t(18000 * std::sin(2 * 3.141592653589793 * i * 45000 / (48000 * ratio)));
        for (unsigned i = 0; i < sweep.size(); ++i) native[(lag + i + 1) * ratio - 1] += sweep[i];
        const auto filtered = probeWindows(native, ratio);
        const auto peak = locate(sweep, filtered.data());
        if (!peak.valid() || peak.frames != lag) {
            qCritical("acoustic: high rate ratio=%u expected=%u actual=%u correlation=%.3f", ratio, lag, peak.frames, peak.score);
            return 1;
        }
    }
    std::vector<int16_t> mic(interval);
    if (locate(sweep, mic.data()).valid()) { qCritical("acoustic: silence accepted"); return 1; }
    for (unsigned lag : {0u, 1193u, 3107u, window}) {
        unsigned rng = 5;
        for (unsigned i = 0; i < mic.size(); ++i) {
            rng = 1664525 * rng + 1013904223;
            mic[i] = int(3000 * std::sin(i * 0.00654)) + int(rng >> 24) - 128; // Гул 50 Гц и белый шум.
        }
        if (locate(sweep, mic.data()).valid()) { qCritical("acoustic: noise accepted"); return 1; }
        for (unsigned i = 0; i < sweep.size(); ++i) mic[lag + i] -= sweep[i] / 16;
        const auto peak = locate(sweep, mic.data());
        if (!peak.valid() || peak.frames != lag) {
            qCritical("acoustic: expected=%u actual=%u correlation=%.3f", lag, peak.frames, peak.score);
            return 1;
        }
    }
    qInfo("acoustic: estimator passed silence, noise, inverted sweep and window boundaries");
    return 0;
}

int acousticLatency(SoundManager* manager, const QString& source, double selectedMs, const QString& mode,
                    unsigned seconds, unsigned quantum, unsigned inputRate, int pauseUs) {
    const bool silent = pauseUs >= 0;
    const bool direct = mode == "io-alsa" || mode == "io-readi" || mode == "io-dma";
    const bool io = mode == "io" || direct, raw = io || mode == "raw";
    const auto reserveMs = unsigned(selectedMs);
    const unsigned duration = seconds ? seconds * 48000 : warmup + probes * interval;
    const unsigned stride = (duration - warmup - interval) / (probes - 1);
    QString key;
    ma_device_id input{};
    for (const auto& device : manager->enumerateCaptureDevices()) {
        if (manager->deviceId(device.id, &input) && source == QString::fromUtf8(input.pulse)) { key = device.id; break; }
    }
    if (key.isEmpty() || source.endsWith(".monitor")) {
        qCritical("acoustic: physical microphone required, got %s", qPrintable(source));
        return 2;
    }
    std::unique_ptr<void, decltype(&streamLc3Destroy)> encoder(nullptr, streamLc3Destroy);
    stream_playback_audio* audio = nullptr;
    if (!io) {
        encoder.reset(streamLc3Create(true));
        std::unique_ptr<void, decltype(&streamLc3Destroy)> decoder(streamLc3Create(false), streamLc3Destroy);
        if (!encoder || !decoder) { qCritical("acoustic: LC3plus unavailable"); return 1; }
        audio = stream_playback_audio_create_direct(0, 320, packet, decoder.get(), streamLc3Decode, streamLc3Destroy);
        if (!audio) { qCritical("acoustic: cannot create decoder queue"); return 1; }
        decoder.release();
    }
    const auto release = qScopeGuard([&] { stream_playback_audio_destroy(audio); });

    const auto sweep = makeSweep();
    const unsigned ratio = inputRate / 48000;
    std::vector<int16_t> signal(silent ? 0 : duration * 2), mic(silent ? 0 : probes * interval * ratio);
    // Слабый фон между метками, как у работающего микрофона. Не подмешиваем реальный вход.
    unsigned rng = 43;
    for (auto& sample : signal) { rng = 1664525 * rng + 1013904223; sample = int(rng >> 25) - 64; }
    for (unsigned i = 0; !silent && i < probes; ++i) {
        const auto start = warmup + i * stride;
        for (unsigned j = 0; j < sweep.size(); ++j) signal[2 * (start + j)] = signal[2 * (start + j) + 1] = sweep[j];
    }

    Loop loop(raw);
    if (io) loop.io = std::make_unique<IoPath>(unsigned(std::lround(selectedMs * 48)), stride, duration);
    manager->setLinuxAudioRouting({}, key, true, false);
    if (!manager->attachTimedStream(1, [&](float* out, unsigned n, const StreamMixTiming& timing) { loop.render(out, n, timing); }, 0)) {
        qCritical("acoustic: cannot attach stream to SoundManager");
        return 1;
    }
    auto detach = qScopeGuard([&] { manager->detachStream(1); });
    if (!waitFor(AlsaHandoff::TimeoutMs + 1600, [&] { return loop.generation && manager->exclusiveOutput(); })) {
        qCritical("acoustic: no direct ALSA mixer, aborting before probe");
        return 1;
    }
    const unsigned floor = io ? std::max(loop.quantum.load(), loop.io->target) : loop.pcmFloor();
    stream_playback_audio_push_state control{};
    control.realtime = 1;
    control.policy = stream_live_policy::audio;
    control.input_limit_frames = stream_mix_reserve::prepareLimit(std::max(floor, reserveMs * 48));
    if (!io && (stream_playback_audio_prepare_push(audio, &control) || stream_playback_audio_set_target_frames(audio, floor))) {
        qCritical("acoustic: cannot prepare live PCM floor=%u", floor);
        return 1;
    }

    if (!io) AudioCapture::setMicStages({!raw, mode == "postfilter", !raw, true, true, true});
    MicCaptureDsp dsp;
    if (!raw) {
        if (!dsp.start(2, 1, [&](const AudioCapture::Frame& frame) { loop.processed(frame); })) {
            qCritical("acoustic: microphone DSP unavailable");
            return 1;
        }
        dsp.setExclusiveReference(true);
        dsp.setReferenceExpected(true);
        dsp.setBandMeterEnabled(true);
    }
    manager->addHardwareReference(&dsp, manager->actualPlaybackRoute(),
        [&](const int16_t* pcm, unsigned n, int64_t first, uint64_t route, bool direct, AudioReferenceGap gap) {
            if (!direct || !n) return;
            if (gap == AudioReferenceGap::AlsaUnderrun) ++loop.xruns;
            loop.accepted += n;
            if (pcm) for (unsigned i = 0; i < 2 * n; ++i) loop.outputPeak = std::max(loop.outputPeak, std::abs(int(pcm[i])));
            if (!raw) dsp.reference(pcm, n, first, route, gap, MicCaptureDsp::ReferenceSource::Direct);
        });

    std::atomic<unsigned> captured{0};
    unsigned gaps = 0, clippedWarmup = 0;
    unsigned pauseFrame = 0;
    int64_t actualPauseUs = 0;
    ma_context alsa{};
    bool alsaReady = false;
    auto releaseAlsa = qScopeGuard([&] { if (alsaReady) ma_context_uninit(&alsa); });
    AudioDevice device;
    unsigned smallest = UINT_MAX, largest = 0, nativeAt = 0;
    int64_t timedFrames = 0, ageSum = 0, cpuStart = -1, cpuEnd = -1;
    auto cpuNs = []() -> int64_t {
        timespec t{};
        if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t)) return -1;
        return int64_t(t.tv_sec) * 1000000000 + t.tv_nsec;
    };
    auto capture = [&](const void* inputPcm, void*, unsigned nativeFrames) {
        const unsigned at = captured.load();
        if (at == duration) return;
        if (loop.failed) return;
        if (!inputPcm || !nativeFrames || device.captureMissing()) {
            qCritical("acoustic: missing microphone input at frame %u", at);
            loop.failed = true;
            return;
        }
        const auto now = nowUs();
        const auto head = device.captureEstimateUs();
        if (!nativeAt) cpuStart = cpuNs();
        smallest = std::min(smallest, nativeFrames);
        largest = std::max(largest, nativeFrames);
        loop.input.observe(now, head ? now - head : -1);
        nativeFrames = std::min(nativeFrames, duration * ratio - nativeAt);
        if (head > 0) {
            // Считаем возраст всех отсчётов на аппаратной частоте, до выбора меток на сетке микшера.
            ageSum += int64_t(nativeFrames) * ((now - head) * (inputRate / 1000) - int64_t(nativeFrames - 1) * 500);
            timedFrames += nativeFrames;
        }
        const bool gap = device.takeCaptureGap();
        if (nativeAt && gap) ++gaps;
        // Храним только окна поиска в ОЗУ, на исходной частоте, без фильтрации в RT-потоке.
        for (unsigned i = 0; !silent && i < nativeFrames; ++i) {
            const auto sample = static_cast<const int16_t*>(inputPcm)[2 * i];
            if (nativeAt + i < warmup * ratio) { clippedWarmup += std::abs(int(sample)) >= 32767; continue; }
            const auto pos = nativeAt + i - warmup * ratio;
            const auto probe = pos / (stride * ratio), offset = pos % (stride * ratio);
            if (probe < probes && offset < interval * ratio) mic[probe * interval * ratio + offset] = sample;
        }
        const ProbeSlice slice(nativeAt, nativeFrames, ratio);
        nativeAt += nativeFrames;
        const unsigned n = slice.count;
        if (!n) return;
        const auto adc = head ? head + int64_t(slice.first) * 1000000 / inputRate : 0;
        AudioCapture::Frame frame{silent ? nullptr : signal.data() + 2 * at, n, 2, device.callbackTimeUs(), device.route(), device.timingMeasured(),
                                  false, gap, device.takeCaptureLost(), adc, device.captureAecClockMissing()};
        if (io) {
            if (pauseUs > 0 && !pauseFrame && at >= 2 * warmup) {
                pauseFrame = at;
                const auto before = nowUs();
                QThread::usleep(pauseUs);
                actualPauseUs = nowUs() - before;
            }
            if (!loop.io->write(frame.pcm, n, now, adc)) { qCritical("acoustic: input queue overflow at=%u", at); loop.failed = true; }
            if (at + n == duration) loop.stop = true;
        } else if (!raw) dsp.capture(frame);
        else {
            // Сигнал непрерывен в памяти. Разрешаем кодирование только после прихода последнего сэмпла пакета.
            frame.frames = packet;
            for (unsigned pos = at - at % packet; pos + packet <= at + n; pos += packet) {
                frame.pcm = signal.data() + 2 * pos;
                const auto offsetUs = (int64_t(pos) - at) * 1000 / 48;
                frame.timeUs = device.callbackTimeUs() + offsetUs;
                frame.captureEstimateUs = adc ? adc + offsetUs : 0;
                loop.processed(frame);
            }
        }
        if (at + n == duration) cpuEnd = cpuNs();
        captured = at + n;
    };
    const int lc3Delay = io ? 0 : streamLc3EncoderDelay(encoder.get());
    std::thread worker;
    if (!io) worker = std::thread([&] { loop.codec(encoder.get(), audio, reserveMs, floor, control); });
    auto openCapture = [&] {
        if (!direct) return device.initPipeWireCapture(manager->context(), &input, 2, "acoustic", capture);
        ma_device_id hardware{};
        const auto mapped = audio_alsa_capture_id(manager->context(), &input, &hardware);
        if (mapped != MA_SUCCESS || std::strncmp(hardware.alsa, "hw:", 3)) {
            qCritical("acoustic: cannot resolve ALSA input result=%d", mapped);
            return false;
        }
        const ma_backend backend = ma_backend_alsa;
        const auto rc = ma_context_init(&backend, 1, nullptr, &alsa);
        alsaReady = rc == MA_SUCCESS;
        if (!alsaReady || alsa.backend != backend) {
            qCritical("acoustic: cannot initialize ALSA result=%d", rc);
            return false;
        }
        auto config = ma_device_config_init(ma_device_type_capture);
        config.capture.pDeviceID = &hardware;
        config.capture.format = ma_format_s16;
        config.capture.channels = 2;
        config.sampleRate = inputRate;
        configureAlsaCapture(config);
        config.periodSizeInFrames *= ratio; // Сохраняем период 2,5 мс и кольцо 10 мс.
        if (mode != "io-dma") {
            config.alsa.noMMap = mode == "io-readi";
            config.alsa.captureDrain = MA_FALSE;
            config.alsa.captureFrameQuantum = 30; // Контрольные режимы до перехода на выдачу неполных порций.
        }
        if (quantum) config.alsa.captureFrameQuantum = quantum;
        if (!device.init(&alsa, config, "acoustic", 0, capture)) return false;
        const auto& pcm = *device.device();
        const bool mmap = pcm.alsa.isUsingMMapCapture;
        const bool draining = pcm.alsa.captureRingFrames != 0;
        const char* access = draining ? "mmap-drain" : mmap ? "mmap-readi" : "readi";
        qInfo("acoustic: ALSA input=%s access=%s quantum=%u period=%u periods=%u rate=%u channels=%u format=%s",
              hardware.alsa, access, pcm.alsa.captureFrameQuantum, pcm.capture.internalPeriodSizeInFrames,
              pcm.capture.internalPeriods, pcm.capture.internalSampleRate, pcm.capture.internalChannels,
              ma_get_format_name(pcm.capture.internalFormat));
        if (pcm.capture.internalSampleRate != inputRate || pcm.sampleRate != inputRate) {
            qCritical("acoustic: requested %u Hz, hardware=%u client=%u", inputRate, pcm.capture.internalSampleRate, pcm.sampleRate);
            return false;
        }
        if (mmap != (mode != "io-readi") || draining != (mode == "io-dma")) {
            qCritical("acoustic: requested input access unavailable");
            return false;
        }
        requestAlsaRoundRobin(pcm.alsa.captureThreadId, "acoustic");
        return true;
    };
    if (openCapture() && device.start()) {
        qInfo("acoustic: source=%s input_period=%u alsa_quantum=%u floor=%u reserve_ms=%.3f mode=%s lc3_delay_frames=%d",
              qPrintable(source), device.nativePeriodFrames(), loop.quantum.load(), floor, selectedMs, qPrintable(mode), lc3Delay);
        if (!waitFor(duration / 48 + 3000, [&] { return loop.failed || captured == duration; })) qCritical("acoustic: capture timed out");
    } else qCritical("acoustic: cannot start microphone source=%s mode=%s", qPrintable(source), qPrintable(mode));

    device.close();
    qInfo("acoustic: input_rate=%u input_frames=%u mixer_rate=48000 ratio=%u", inputRate, nativeAt, ratio);
    qInfo("acoustic: input_chunk_min=%u input_chunk_max=%u", largest ? smallest : 0, largest);
    if (cpuStart < 0 || cpuEnd < cpuStart || !timedFrames) qWarning("acoustic: incomplete capture CPU or clock statistics");
    qInfo("acoustic: timed_frames=%lld sample_age_us=%.2f reader_cpu_pct=%.3f",
          (long long)timedFrames, timedFrames ? double(ageSum) / timedFrames / (inputRate / 1000) : -1.,
          cpuStart >= 0 && cpuEnd >= cpuStart ? (cpuEnd - cpuStart) * 0.0048 / duration : -1.);
    manager->removeHardwareReference(&dsp);
    if (!raw) dsp.stop();
    loop.stop = true;
    if (worker.joinable()) { loop.wake.release(); worker.join(); }
    manager->detachStream(1);
    detach.dismiss();
    if (!io) loop.mixed.retire();
    const auto& status = loop.status; // Последний снимок до остановки источника.
    const auto micPower = std::inner_product(mic.begin(), mic.end(), mic.begin(), int64_t(0));
    const auto clipped = [](int s) { return std::abs(s) >= 32767; };
    if (silent) {
        qInfo("acoustic: silent=1 speaker_peak=%d pause_request_us=%d pause_frame=%u pause_actual_us=%lld",
              loop.outputPeak, pauseUs, pauseFrame, (long long)actualPauseUs);
        if (loop.outputPeak || (pauseUs && !pauseFrame)) { qCritical("acoustic: invalid silent test"); return 1; }
    } else qInfo("acoustic: speaker_peak=%d mic_rms=%.1f clipped_warmup=%u clipped=%zu",
                 loop.outputPeak, std::sqrt(double(micPower) / mic.size()), clippedWarmup, size_t(std::count_if(mic.begin(), mic.end(), clipped)));
    if (ratio > 1) {
        mic = probeWindows(mic, ratio);
        const auto power = std::inner_product(mic.begin(), mic.end(), mic.begin(), int64_t(0));
        qInfo("acoustic: filtered_rms=%.1f filtered_clipped=%zu", std::sqrt(double(power) / mic.size()),
              size_t(std::count_if(mic.begin(), mic.end(), clipped)));
    }
    const auto& in = loop.input;
    const auto& out = loop.output;
    qInfo("acoustic: input_calls=%u max_interval_us=%lld adc_age_us=%.1f max_adc_age_us=%lld "
          "mix_calls=%u max_mix_interval_us=%lld dac_lead_us=%.1f max_dac_lead_us=%lld",
          in.callbacks, (long long)in.longest, in.mean(), (long long)in.worst,
          out.callbacks, (long long)out.longest, out.mean(), (long long)out.worst);
    if (io) {
        const auto& path = *loop.io;
        qInfo("acoustic: capture=%u gaps=%u queued_min=%u queued_max=%u alsa_frames=%llu xruns=%u pcm_underruns=%llu "
              "underruns_during_warmup=%llu missing=%llu",
              captured.load(), gaps, path.minimum, path.maximum, (unsigned long long)loop.accepted.load(), loop.xruns.load(),
              (unsigned long long)path.underruns, (unsigned long long)path.warmupUnderruns, (unsigned long long)path.missing);
        qInfo("acoustic: initial_frames=%u consumed_frames=%llu", path.initial, (unsigned long long)path.queue.position());
        qInfo("acoustic: remaining_min=%u remaining_avg=%.2f remaining_max=%u early_avg=%.2f late_avg=%.2f "
              "interruptions=%u longest_missing=%u tail_missing=%u",
              path.steady.calls ? path.steady.minimum : 0, path.steady.mean(), path.steady.maximum, path.early.mean(), path.late.mean(),
              path.breaks, path.longestMissing, path.tailMissing);
        const bool interrupted = path.underruns || loop.xruns;
        if (interrupted) qWarning("acoustic: interrupted I/O playback first_gap_ms=%.3f last_gap_ms=%.3f",
                                  path.firstGap / 48., path.lastGap / 48.);
        if (loop.failed || captured != duration || !loop.accepted || !path.started) { qCritical("acoustic: incomplete I/O run"); return 1; }
        if (silent) {
            if (gaps || !path.early.calls || !path.late.calls) { qCritical("acoustic: discontinuous or incomplete I/O timing"); return 1; }
        } else if (report(sweep, mic, selectedMs, mode, !gaps, &path)) return 1;
        return interrupted ? 3 : 0;
    }
    qInfo("acoustic: timed=%u adc_to_first_packet_us=%.1f", loop.timed, double(loop.firstPacketAge) / std::max(loop.timed, 1u));
    qInfo("acoustic: max_adc_to_dsp_us=%lld max_wake_us=%lld max_codec_loop_us=%lld",
          (long long)loop.peakDsp, (long long)loop.peakWake, (long long)loop.peakCodec);
    if (status.gap.count || status.dropped || loop.xruns)
        qWarning("acoustic: interrupted playback underruns_during_warmup=%llu total_underruns=%llu xruns=%u dropped_frames=%u",
                 (unsigned long long)loop.warmupUnderruns, (unsigned long long)status.gap.count, loop.xruns.load(), status.dropped);
    qInfo("acoustic: capture=%u gaps=%u dsp_blocks=%u dsp_gaps=%u adc_to_dsp_us=%.1f wake_us=%.1f codec_loop_us=%.1f "
          "alsa_frames=%llu xruns=%u pcm_underruns=%llu missing=%llu dropped=%u resync=%d failed=%d",
          captured.load(), gaps, loop.blocks, loop.dspGaps, double(loop.dspAge) / std::max(loop.timed, 1u),
          double(loop.wakeTime) / std::max(loop.blocks, 1u), double(loop.codecTime) / std::max(loop.blocks, 1u),
          (unsigned long long)loop.accepted.load(), loop.xruns.load(), (unsigned long long)status.gap.count,
          (unsigned long long)status.gap.missing, status.dropped, status.resync, loop.failed.load());
    if (loop.failed || captured != duration || !loop.accepted || !status.played || status.resync) {
        qCritical("acoustic: incomplete measurement or route change");
        return 1;
    }
    return report(sweep, mic, reserveMs, mode, !gaps && !loop.dspGaps);
}
