#include "mic_capture_dsp.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <semaphore>
#include <thread>
#include "../transport/audio_diagnostics.h"
#include "audio_event_queue.h"
#include "debug_config.h"
#ifdef __linux__
#include "u_async.h"
#endif
#include "voice_capture_clock.h"
#include "voice_dsp/echo_probe.h"
#include "voice_dsp/mic_processor.h"

extern "C" ma_result audio_pulse_monitor_id(ma_context* system, const ma_device_id* selected, ma_device_id* out);
extern "C" uint64_t audio_route_key(const char* name);
extern "C" int64_t audio_stream_frame_time(ma_device* device, unsigned frames, int* measured);
extern "C" int64_t audio_stream_capture_estimate(ma_device* device, unsigned frames);
extern "C" uint64_t audio_stream_route(ma_device* device, int capture);
extern "C" int audio_stream_capture_missing(ma_device* device);

namespace {
using namespace voice_dsp;
using AudioFrame = AudioCapture::Frame;
using ReferenceSource = MicCaptureDsp::ReferenceSource;
using ReferenceChange = MicCaptureDsp::ReferenceChange;
constexpr unsigned Chunk = 240;
constexpr int64_t WaitUs = 20000, ClockJumpUs = 20000;
constexpr int64_t BlockUs = MumbleFrame * 1000000 / Rate;
/* При общей фазе на HDA измерили запаздывание метки monitor на 8–9 мс.
 * Берём следующую порцию monitor с небольшим запасом, чтобы фильтр видел уже прозвучавший сигнал. */
constexpr int64_t SharedPulseAdvanceUs = 12000;
constexpr size_t PendingBlocks = 1 + (WaitUs + SharedPulseAdvanceUs + BlockUs - 1) / BlockUs;
std::atomic<unsigned> stages{MicPreset};

int64_t nowUs() {
    return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

struct Event {
    AudioFrame info{};
    int64_t queuedUs = 0; // От публикации микрофонного PCM до чтения на DSP-потоке.
    std::array<int16_t, Chunk * 2> pcm{};
    bool reference = false;
    ReferenceSource source = ReferenceSource::System;
    ReferenceChange change = ReferenceChange::CheckMode; // Команда смены опоры упорядочена с PCM обоих устройств.
    AudioReferenceGap gap = AudioReferenceGap::None;
};

struct Block {
    AudioFrame info{};
    std::array<int16_t, MumbleFrame * 2> pcm{};
    int64_t time = 0, ready = 0, refWaitSince = 0; // Время для DSP и срок ожидания, отдельно от исходного PTS.
};

/* Не привязываем PCM к очередности callbacks. Плавно ведём часы по позиции сэмплов;
 * реальный разрыв обрабатывает владелец, мелкий джиттер не разрывает историю. */
struct PcmClock {
    VoiceCaptureClock clock;
    uint64_t position = 0;
    int64_t next = 0;
    bool jumped(int64_t first) const { return next && std::abs(first - next) > ClockJumpUs; }
    int64_t append(int64_t first, unsigned frames, bool shared) {
        if (!first) { position += frames; if (next) next += frameUs(frames); return 0; }
        // На одном PCM новые latency-снимки нужны для поиска разрыва, а не для изменения шага отсчётов.
        int64_t time;
        if (shared && clock.initialized) {
            time = clock.originUs + frameUs(position - clock.originSequence) + std::llround(clock.phaseUs);
            clock.previousSequence = position; clock.errorUs = first - time;
        } else time = clock.map(position, first);
        position += frames; next = first + frameUs(frames);
        return time;
    }
};

/* PCM и границы фрагментов в отдельных кольцах. Запись видна сразу, без накопления 480 кадров. */
class ReferenceHistory {
public:
    enum Result { Matched, Idle, Empty, TooOld, Ahead, Unavailable, Gap, Count };
    using Pcm = std::array<int16_t, MumbleFrame * 2>;
    void clear() { head = size = written = 0; }
    void append(int64_t first, const int16_t* pcm, unsigned frames, bool boundary) {
        // Оценки времени по обе стороны XRUN могут перекрыться. Новый сегмент владеет временем от first.
        if (boundary) while (size && at(size - 1).time >= first) --size;
        while (size && (size == blocks.size() || written + frames - at(0).sequence > HistoryFrames)) {
            head = (head + 1) % blocks.size(); --size;
        }
        blocks[(head + size++) % blocks.size()] = {first, written, frames, boundary};
        for (unsigned i = 0; i < frames; ++i) {
            const auto offset = ((written + i) % HistoryFrames) * 2;
            samples[offset] = pcm[2 * i]; samples[offset + 1] = pcm[2 * i + 1];
        }
        written += frames;
    }
    void shift(int64_t delta) {
        for (size_t i = 0; i < size; ++i) blocks[(head + i) % blocks.size()].time += delta;
    }
    int64_t end() const { return size ? at(size - 1).time + frameUs(at(size - 1).frames) : 0; }
    Result read(int64_t first, int64_t silenceSince, Pcm& out) const {
        if (silenceSince && first >= silenceSince) { out.fill(0); return Idle; }
        if (!size) return Empty;
        if (first < at(0).time) return TooOld;
        size_t lo = 0, hi = size;
        while (hi - lo > 1) {
            const auto i = (hi + lo) / 2;
            if (at(i).time <= first) lo = i; else hi = i;
        }
        size_t index = lo;
        for (unsigned i = 0; i < MumbleFrame; ++i) {
            const double time = double(first) + i * (1000000. / Rate);
            if (silenceSince && time >= silenceSince) { out[2 * i] = out[2 * i + 1] = 0; continue; }
            while (index + 1 < size && at(index + 1).time <= time) {
                if (at(++index).boundary) return Gap;
            }
            const auto& block = at(index);
            const bool next = index + 1 < size && !at(index + 1).boundary;
            const double span = next ? double(at(index + 1).time - block.time) : block.frames * (1000000. / Rate);
            const double pos = std::max(0., (time - block.time) * block.frames / span);
            if (!next && pos > block.frames - 1 + .05 && (!silenceSince || pos >= block.frames))
                return index + 1 < size ? Gap : Ahead;
            const unsigned sample = std::min(unsigned(pos), block.frames - 1);
            const auto a = ((block.sequence + sample) % HistoryFrames) * 2;
            const auto b = ((block.sequence + sample + (sample + 1 < block.frames || next)) % HistoryFrames) * 2;
            for (unsigned ch = 0; ch < 2; ++ch)
                out[2 * i + ch] = int16_t(std::lround(samples[a + ch] + (samples[b + ch] - samples[a + ch]) * (pos - sample)));
        }
        return Matched;
    }
private:
    static constexpr unsigned HistoryFrames = 32 * MumbleFrame;
    struct Entry { int64_t time; uint64_t sequence; unsigned frames; bool boundary; };
    std::array<Entry, 1024> blocks;
    std::array<int16_t, 2 * HistoryFrames> samples;
    size_t head = 0, size = 0;
    uint64_t written = 0;
    const Entry& at(size_t index) const { return blocks[(head + index) % blocks.size()]; }
};

double db(double energy, uint64_t samples) {
    return 10 * std::log10(std::max(energy / std::max(samples, uint64_t(1)), 1e-12));
}

} // namespace

struct MicCaptureDsp::Impl {
    AudioEventQueue<Event, 128> events;
    std::atomic<bool> running{false}, expected{false};
    std::atomic<unsigned> bandMeterMode{0}; // Младший бит: включено, остальные меняются между подписками.
    std::atomic<uint64_t> lost{0};
    std::atomic<uint64_t> sharedPulseCaptureRoute{0};
    bool exclusive = false; // Только владелец, worker получает снимок при старте и команды через events.
    std::binary_semaphore wake{0};
    std::atomic<bool> notified{false};
    std::thread worker;
    Consumer consumer;
    std::unique_ptr<MicProcessor> dsp;
    unsigned channels = 0;
    uint64_t id = 0;

    // Уведомление остаётся доступным, даже если пришло между проверкой пустой очереди и ожиданием.
    void notify() {
        if (!notified.exchange(true)) wake.release();
    }

    void push(AudioFrame frame, bool ref, ReferenceSource source = ReferenceSource::System, AudioReferenceGap gap = AudioReferenceGap::None) {
        if (!running.load(std::memory_order_relaxed)) return;
        for (unsigned offset = 0; offset < frame.frames;) {
            Event event;
            unsigned n = std::min(frame.frames - offset, Chunk);
            event.info = frame;
            event.info.frames = n; event.info.missing |= !frame.pcm;
            if (offset) {
                if (frame.timeUs) event.info.timeUs += frameUs(offset);
                if (frame.captureEstimateUs) event.info.captureEstimateUs += frameUs(offset);
                event.info.gapBefore = false; event.info.lostBefore = 0;
            }
            event.reference = ref; event.source = source;
            if (!offset) event.gap = gap;
            if (frame.pcm && !frame.missing) std::copy_n(frame.pcm + offset * frame.channels, n * frame.channels, event.pcm.begin());
            event.info.pcm = nullptr;
            if (!ref) event.queuedUs = nowUs();
            if (!events.push(event)) lost.fetch_add(n, std::memory_order_relaxed);
            offset += n;
        }
        notify();
    }

    void run(bool exclusiveEpoch) {
        ReferenceHistory reference;
        std::array<Block, PendingBlocks> pending;
        size_t head = 0, count = 0;
        std::array<PcmClock, 2> clocks{};
        Block partial;
        unsigned filled = 0;
        std::array<uint64_t, 2> routes{};
        std::array<AudioFrame, MicProcessor::delayBlocks + 1> history{};
        struct DiagnosticFrame { ReferenceHistory::Pcm raw, ref; bool paired = false; };
        std::array<DiagnosticFrame, MicProcessor::delayBlocks + 1> diagnostic{};
        std::array<EchoProbe, 2> echoProbe;
        unsigned index = 0, lastStages = ~0u;
        unsigned lastBandMode = 0;
        uint64_t inputSequence = 0, nextOutput = 0;
        uint64_t refWaitBlocks = 0, refWaitTotalUs = 0, refWaitMaxUs = 0, refInputs = 0;
        // Возраст первого сэмпла 10-мс блока до ожидания reference и непосредственно перед потребителем.
        int64_t readyAgeUs = 0, outputAgeUs = 0;
        uint64_t timedInputs = 0, timedOutputs = 0;
        int64_t queueUs = 0, maxQueueUs = 0, queued = 0;
        uint64_t frames = 0, refs = 0, dropped = 0;
        std::array<uint64_t, ReferenceHistory::Count> matches{};
        int64_t report = nowUs(), lastDirect = 0, lastRenderAt = 0, maxAge = 0;
        int64_t silenceSince = 0;
        std::array<double, 6> energy{};
        MicMetrics shelf{};
        HihatAlignmentStatus alignment{};
        bool gap = false, referenceFault = false, hasReference = false, reportedFault = false, usedWaitReserve = false;
        auto source = exclusiveEpoch ? ReferenceSource::Direct : ReferenceSource::System;
        bool paused = false;
        unsigned skipped = 0;
        auto sourceName = [&] {
            switch (source) {
                case ReferenceSource::System: return "loopback";
                case ReferenceSource::App: return "app";
                case ReferenceSource::Direct: return "direct";
                case ReferenceSource::PulseMonitor: return "pulse-monitor";
            }
            return "unknown";
        };
        auto sharedClock = [&] {
            return source == ReferenceSource::PulseMonitor && routes[0] && routes[0] == sharedPulseCaptureRoute.load(std::memory_order_relaxed);
        };
        auto advance = [&] { return sharedClock() ? SharedPulseAdvanceUs : int64_t(0); };
        bool measuredMic = false, measuredRef = false;
        // Стартовый latency snapshot Pulse бывает смещён. Берём одну устойчивую привязку
        // на эпоху, после неё ведём общий аппаратный ход по позиции PCM без скачков.
        std::array<int64_t, 24> pulseStartupError{};
        unsigned pulseStartupCount = 0;
        bool idle = false;
        unsigned consecutiveMisses = 0, gapRuns = 0, longestGap = 0;
        int64_t firstMissAt = 0, shortGapStart = 0, shortGapEnd = 0;
        int64_t processedMicEnd = 0;
        int64_t lastFaultReport = 0;
        struct {
            int64_t refShortUs = 0, blockAgeUs = 0, refWaitUs = 0, renderIdleUs = 0, adcErrorUs = 0, refErrorUs = 0, advanceUs = 0, waitLimitUs = 0;
            const char* cause = nullptr;
        } latestMiss;

        auto resetProbe = [&] {
            for (auto& frame : diagnostic) frame.paired = false;
            for (auto& probe : echoProbe) probe.reset();
        };
        auto clearReference = [&](bool retainEcho = false) {
            reference.clear(); clocks[1] = {}; lastRenderAt = silenceSince = 0; pulseStartupCount = 0;
            shortGapStart = shortGapEnd = 0;
            usedWaitReserve = false;
            dsp->invalidateReference(retainEcho); resetProbe();
        };
        auto clearCapture = [&](bool retainEcho = false) {
            head = count = filled = index = 0; clocks[0] = {}; history = {}; gap = true; inputSequence = nextOutput = 0;
            if (!retainEcho) processedMicEnd = 0;
            resetProbe();
            if (!dsp->reset(retainEcho)) DEBUG_ERROR(DEBUG_CATEGORY_AEC, "mic-capture: DSP reset failed session=%llu", (unsigned long long)id);
        };
        auto process = [&](const Block& mic, const int16_t* ref, unsigned flags, bool endOfShortGap) {
            processedMicEnd = mic.time ? mic.time + BlockUs : 0;
            if (flags != lastStages) {
                DEBUG_INFO(DEBUG_CATEGORY_AEC, "mic-capture: session=%llu aec=%d ns=%d fft=%d dsp_ms=%u",
                           (unsigned long long)id, bool(flags & Echo), bool(flags & Noise), bool(flags & Spikes),
                           10 * MicProcessor::adaptiveDelay(flags));
                lastStages = flags;
                resetProbe();
            }
            std::array<int16_t, MumbleFrame * 2> out;
            MicMetrics metrics;
            bool debug = debug_should_output(DEBUG_LEVEL_DEBUG, DEBUG_CATEGORY_AEC);
            const auto bandMode = bandMeterMode.load(std::memory_order_relaxed);
            if (bandMode != lastBandMode) {
                dsp->resetBandMeter(); lastBandMode = bandMode;
                DEBUG_INFO(DEBUG_CATEGORY_AEC, "mic-capture: band meter session=%llu enabled=%d band_hz=300..1500 block_us=%u",
                           (unsigned long long)id, bool(bandMode & 1), AecBandMeter::BlockUs);
            }
            std::optional<AecBandEnergy> band;
            const auto back = dsp->pushAdaptive(mic.pcm.data(), ref, flags, out.data(), debug ? &metrics : nullptr,
                                                bandMode & 1 ? &band : nullptr, endOfShortGap);
            const auto current = index;
            history[current] = mic.info;
            auto& monitored = diagnostic[current];
            monitored.paired = debug && ref;
            if (monitored.paired) {
                std::copy_n(mic.pcm.data(), MumbleFrame * channels, monitored.raw.data());
                std::copy_n(ref, MumbleFrame * 2, monitored.ref.data());
            }
            index = (index + 1) % history.size();
            const auto sequence = inputSequence++;
            if (!back) return;
            const auto outputIndex = (current + history.size() - *back) % history.size();
            auto info = history[outputIndex];
            const auto skipped = sequence - *back - nextOutput;
            nextOutput = sequence - *back + 1;
            if (skipped) {
                DEBUG_INFO(DEBUG_CATEGORY_AEC, "mic-capture: live DSP latency change session=%llu skipped_ms=%llu output_delay_ms=%u",
                           (unsigned long long)id, (unsigned long long)(skipped * 10), *back * 10);
                info.lostBefore += unsigned(skipped * MumbleFrame);
                gap = true; resetProbe();
            }
            if (debug) {
                const auto& output = diagnostic[outputIndex];
                for (unsigned ch = 0; ch < channels; ++ch) {
                    if (output.paired) echoProbe[ch].append(output.raw.data() + ch, out.data() + ch, output.ref.data(), MumbleFrame, channels);
                    else echoProbe[ch].reset();
                }
            }
            info.frames = MumbleFrame; info.pcm = out.data(); info.aecBand = band;
            info.gapBefore |= gap; gap = false;
            const auto adc = info.captureEstimateUs ? info.captureEstimateUs : info.timeUs;
            if (adc > 0) { outputAgeUs += nowUs() - adc; ++timedOutputs; }
            if (debug) {
                for (unsigned i = 0; i < energy.size(); ++i) energy[i] += metrics.energy[i];
                if (!shelf.shelfRefDb || (metrics.shelfRefDb && metrics.shelfCutDb >= shelf.shelfCutDb)) shelf = metrics;
                alignment = metrics.alignment;
                if (info.timeUs > 0) maxAge = std::max(maxAge, nowUs() - info.timeUs);
                frames += MumbleFrame;
            }
            consumer(info);
        };
        auto release = [&](bool force) {
            const unsigned flags = stages.load(std::memory_order_relaxed);
            const bool enabled = flags & (Echo | Spikes);
            while (count) {
                auto& mic = pending[head];
                ReferenceHistory::Pcm ref;
                const auto refAdvanceUs = advance();
                // Запрос более поздних сэмплов не должен съедать запас на доставку monitor.
                const auto waitLimitUs = WaitUs + refAdvanceUs;
                // Первые latency-снимки Pulse могут быть смещены. До устойчивой метки не меняем сохранённые веса.
                const bool resuming = dsp->waitingForPair();
                const bool anchoring = resuming && sharedClock() && measuredRef && pulseStartupCount < pulseStartupError.size();
                const auto match = enabled && mic.time && !anchoring
                    ? reference.read(mic.time + refAdvanceUs, (source == ReferenceSource::App || source == ReferenceSource::Direct) ? silenceSince : 0, ref) : ReferenceHistory::Unavailable;
                const bool valid = match == ReferenceHistory::Matched || (!resuming && match == ReferenceHistory::Idle);
                const auto now = nowUs();
                const bool refExpected = expected.load(std::memory_order_relaxed);
                const auto waitUs = now - mic.ready, renderIdleUs = lastRenderAt ? now - lastRenderAt : -1;
                const bool recentRender = lastRenderAt && renderIdleUs < 2 * WaitUs;
                if (!force && (flags & Echo) && source != ReferenceSource::Direct && !exclusiveEpoch &&
                    match == ReferenceHistory::Ahead && refExpected && recentRender && waitUs < waitLimitUs) {
                    if (!mic.refWaitSince) mic.refWaitSince = now;
                    break;
                }
                ++refInputs;
                const auto adc = mic.info.captureEstimateUs ? mic.info.captureEstimateUs : mic.info.timeUs;
                if (adc > 0) { readyAgeUs += mic.ready - adc; ++timedInputs; }
                const auto refWaitUs = mic.refWaitSince ? uint64_t(now - mic.refWaitSince) : 0;
                if (mic.refWaitSince) {
                    ++refWaitBlocks; refWaitTotalUs += refWaitUs; refWaitMaxUs = std::max(refWaitMaxUs, refWaitUs);
                }
                if (match == ReferenceHistory::Matched && refAdvanceUs && refWaitUs >= WaitUs && !usedWaitReserve) {
                    DEBUG_INFO(DEBUG_CATEGORY_AEC, "mic-capture: late reference paired session=%llu source=%s ref_wait_us=%llu wait_limit_us=%lld",
                               (unsigned long long)id, sourceName(), (unsigned long long)refWaitUs, (long long)waitLimitUs);
                    usedWaitReserve = true;
                }
                if (resuming && !valid) ++skipped;
                else if (enabled) ++matches[match];
                if ((match == ReferenceHistory::Idle) != idle) {
                    idle = match == ReferenceHistory::Idle;
                    if (idle) DEBUG_INFO(DEBUG_CATEGORY_AEC, "mic-capture: idle reference session=%llu", (unsigned long long)id);
                }
                bool endOfShortGap = false;
                if (!enabled || valid) {
                    consecutiveMisses = 0; referenceFault = false; hasReference = enabled;
                    if (mic.time >= shortGapEnd) shortGapStart = shortGapEnd = 0;
                } else if (!resuming && (hasReference || refExpected)) {
                    if (!consecutiveMisses) firstMissAt = mic.time;
                    ++consecutiveMisses;
                    longestGap = std::max(longestGap, consecutiveMisses);
                    // Дыра до 30 мс может пересечь четыре блока по 10 мс. Первая и последняя пары тогда неполные.
                    endOfShortGap = shortGapStart >= firstMissAt && shortGapStart < firstMissAt + BlockUs &&
                        shortGapEnd > mic.time && shortGapEnd <= mic.time + BlockUs;
                    if (!referenceFault && consecutiveMisses > MicProcessor::referenceHoldBlocks + unsigned(endOfShortGap)) {
                        referenceFault = true; ++gapRuns;
                    }
                    if (match == ReferenceHistory::Ahead) {
                        const auto refShortUs = mic.time + refAdvanceUs + BlockUs - reference.end();
                        if (!latestMiss.cause || refShortUs >= latestMiss.refShortUs) {
                            const char* cause = (exclusiveEpoch || source == ReferenceSource::Direct) ? "exclusive_pcm_missing" :
                                                force ? "discontinuity_or_full" : !refExpected ? "not_expected" :
                                                !recentRender ? "render_stalled" : "wait_expired";
                            latestMiss = {refShortUs, waitUs, int64_t(refWaitUs), renderIdleUs, clocks[0].clock.errorUs, clocks[1].clock.errorUs,
                                          refAdvanceUs, waitLimitUs, cause};
                        }
                    }
                }
                if (resuming && valid) DEBUG_INFO(DEBUG_CATEGORY_AEC,
                    "mic-capture: AEC resumed session=%llu source=%s adc_us=%lld ref_us=%lld advance_us=%lld skipped_blocks=%u filter=retain",
                    (unsigned long long)id, sourceName(), (long long)mic.time, (long long)(mic.time + refAdvanceUs),
                    (long long)refAdvanceUs, skipped);
                if (valid) skipped = 0;
                process(mic, valid ? ref.data() : nullptr, flags, endOfShortGap);
                head = (head + 1) % pending.size(); --count;
            }
        };
        auto log = [&] {
            const auto now = nowUs();
            if (now - report < 1000000) return;
            const auto gapBlocks = matches[ReferenceHistory::Gap];
            const auto misses = matches[2] + matches[3] + matches[4] + matches[5] + gapBlocks;
            if (gapRuns || (referenceFault && misses) || (misses >= 4 && matches[0])) {
                if (!reportedFault || now - lastFaultReport >= 5000000) {
                    DEBUG_WARN(DEBUG_CATEGORY_AEC, "mic-capture: reference gaps session=%llu source=%s runs=%u longest=%u blocks=%llu "
                               "paired=%llu miss(empty/old/ahead/no_clock/gap)=%llu/%llu/%llu/%llu/%llu ahead_cause=%s "
                               "ref_short_us=%lld block_age_us=%lld ref_wait_us=%lld render_idle_us=%lld stamp_error_adc/ref_us=%lld/%lld ref_advance_us=%lld wait_limit_us=%lld",
                               (unsigned long long)id, sourceName(), gapRuns, longestGap, (unsigned long long)misses,
                               (unsigned long long)matches[0], (unsigned long long)matches[2], (unsigned long long)matches[3],
                               (unsigned long long)matches[4], (unsigned long long)matches[5], (unsigned long long)gapBlocks,
                               latestMiss.cause ? latestMiss.cause : "-",
                               (long long)latestMiss.refShortUs, (long long)latestMiss.blockAgeUs, (long long)latestMiss.refWaitUs,
                               (long long)latestMiss.renderIdleUs,
                               (long long)latestMiss.adcErrorUs, (long long)latestMiss.refErrorUs,
                               (long long)latestMiss.advanceUs, (long long)latestMiss.waitLimitUs);
                    lastFaultReport = now; reportedFault = true;
                }
            } else if (reportedFault && !misses && (matches[0] || matches[1])) {
                DEBUG_INFO(DEBUG_CATEGORY_AEC, "mic-capture: reference stable session=%llu source=%s", (unsigned long long)id, sourceName());
                reportedFault = false;
            }
            if (dropped) DEBUG_WARN(DEBUG_CATEGORY_AEC, "mic-capture: session=%llu queue_drop=%llu",
                                    (unsigned long long)id, (unsigned long long)dropped);
            if (queued) {
                DEBUG_DEBUG(DEBUG_CATEGORY_CALL, "mic-capture: worker session=%llu chunks=%lld queue_avg_us=%lld queue_max_us=%lld",
                            (unsigned long long)id, (long long)queued, (long long)(queueUs / queued), (long long)maxQueueUs);
                queueUs = maxQueueUs = queued = 0;
            }
            if (refInputs) {
                DEBUG_DEBUG(DEBUG_CATEGORY_CALL, "mic-capture: latency session=%llu source=%s blocks=%llu adc_to_block_avg_us=%lld "
                            "ref_wait_avg_us=%llu ref_wait_max_us=%llu dsp_delay_us=%u adc_to_output_avg_us=%lld",
                            (unsigned long long)id, sourceName(), (unsigned long long)refInputs,
                            timedInputs ? (long long)(readyAgeUs / int64_t(timedInputs)) : -1LL,
                            (unsigned long long)(refWaitTotalUs / refInputs), (unsigned long long)refWaitMaxUs,
                            unsigned(BlockUs * MicProcessor::adaptiveDelay(lastStages)),
                            timedOutputs ? (long long)(outputAgeUs / int64_t(timedOutputs)) : -1LL);
                readyAgeUs = outputAgeUs = 0; timedInputs = timedOutputs = 0;
                DEBUG_DEBUG(DEBUG_CATEGORY_AEC, "mic-capture: reference timing session=%llu source=%s blocks=%llu pairs=%llu idle=%llu "
                            "miss=%llu ref_wait_blocks=%llu ref_wait_total_us=%llu ref_wait_max_us=%llu",
                            (unsigned long long)id, sourceName(), (unsigned long long)refInputs, (unsigned long long)matches[0],
                            (unsigned long long)matches[1], (unsigned long long)misses, (unsigned long long)refWaitBlocks,
                            (unsigned long long)refWaitTotalUs, (unsigned long long)refWaitMaxUs);
            }
            refInputs = refWaitBlocks = refWaitTotalUs = refWaitMaxUs = 0;
            if (frames) {
                const auto n = frames * channels;
                DEBUG_DEBUG(DEBUG_CATEGORY_AEC, "mic-capture: session=%llu ch=%u pcm_dbfs=%.1f/%.1f/%.1f/%.1f ref_lr=%.1f/%.1f "
                            "pairs=%llu idle=%llu ref_miss(empty/old/ahead/no_clock/gap)=%llu/%llu/%llu/%llu/%llu render=%llu source=%s clock_adc/ref=%d/%d "
                            "ref_advance_us=%lld align=%s lag_samples=%.1f corr=%.3f oldest_us=%lld",
                            (unsigned long long)id, channels, db(energy[0], n), db(energy[1], n), db(energy[2], n), db(energy[3], n),
                            db(energy[4], n), db(energy[5], n), (unsigned long long)matches[0], (unsigned long long)matches[1],
                            (unsigned long long)matches[2], (unsigned long long)matches[3], (unsigned long long)matches[4], (unsigned long long)matches[5],
                            (unsigned long long)gapBlocks, (unsigned long long)refs, sourceName(), measuredMic, measuredRef, (long long)advance(),
                            alignment.locked ? "locked" : "search", alignment.lagSamples, alignment.correlation, (long long)maxAge);
                if (lastStages & Spikes) DEBUG_DEBUG(DEBUG_CATEGORY_AEC,
                            "mic-capture: high shelf session=%llu fft_frames=%u ref_available=%d ref_hf_dbfs=%.1f floor_dbfs=%.1f shelf_cut_db=%.1f",
                            (unsigned long long)id, MumbleFrame, bool(shelf.shelfRefDb), shelf.shelfRefDb.value_or(-100),
                            shelf.shelfFloorDb, shelf.shelfCutDb);
                for (unsigned ch = 0; ch < channels; ++ch) {
                    if (const auto match = echoProbe[ch].measure()) {
                        DEBUG_DEBUG(DEBUG_CATEGORY_AEC, "mic-capture: echo session=%llu mic=%u ref=%c lag_ms=%.1f raw_corr=%.3f out_corr=%.3f echo_cut_db=%.1f",
                                    (unsigned long long)id, ch, "LR"[match->channel], match->delayMs,
                                    match->rawCorrelation, match->cleanCorrelation, match->correlatedAttenuationDb);
                    } else {
                        DEBUG_DEBUG(DEBUG_CATEGORY_AEC, "mic-capture: echo session=%llu mic=%u insufficient_correlation", (unsigned long long)id, ch);
                    }
                }
            }
            report = now; frames = refs = dropped = 0; matches = {}; maxAge = 0; energy = {}; shelf = {};
            gapRuns = longestGap = 0; latestMiss = {};
        };

#ifdef __linux__
        uasync_request_realtime_worker("mic-dsp", 8);
#endif
        while (running.load(std::memory_order_relaxed)) {
#ifdef __linux__
            uasync_realtime_checkpoint();
#endif
            if (const auto lostFrames = lost.exchange(0)) {
                dropped += lostFrames; clearCapture(); clearReference(); lastDirect = 0;
            }
            Event event;
            if (!events.pop(event)) {
                release(false); log();
                // Таймаут нужен для срока ожидания опоры AEC. Входящий PCM будит сразу.
                if (wake.try_acquire_for(std::chrono::milliseconds(2))) notified.exchange(false);
                continue;
            }

            if (event.change != ReferenceChange::CheckMode) {
                release(true);
                paused = event.change == ReferenceChange::Pause;
                clearReference(paused || event.change == ReferenceChange::SameDevice);
                if (!dsp->waitingForPair()) skipped = 0;
                routes[1] = 0; lastDirect = 0; consecutiveMisses = 0;
                source = event.source; exclusiveEpoch = source == ReferenceSource::Direct;
                DEBUG_INFO(DEBUG_CATEGORY_AEC, "mic-capture: output mode session=%llu exclusive=%d paused=%d filter=%s",
                           (unsigned long long)id, exclusiveEpoch, paused, dsp->waitingForPair() ? "hold" : "reset");
                continue;
            }
            if (event.queuedUs) {
                const auto age = nowUs() - event.queuedUs;
                queueUs += age; maxQueueUs = std::max(maxQueueUs, age); ++queued;
            }
            const auto& in = event.info;
            const unsigned side = event.reference;
            if (side && paused) continue; // Последние callbacks закрываемого устройства не могут возобновить MDF.
            if (side && !in.frames) {
                silenceSince = in.timeUs; release(false); continue;
            }
            if (side && exclusiveEpoch && event.source != ReferenceSource::Direct) continue;
            if (side && event.source == ReferenceSource::Direct && !in.missing) lastDirect = std::max(lastDirect, in.timeUs + frameUs(in.frames));
            if (side && event.source != ReferenceSource::Direct && lastDirect && in.timeUs < lastDirect + 20000) continue;
            const bool sameRoute = in.route && routes[side] == in.route;
            const bool routeChanged = routes[side] && !sameRoute;
            routes[side] = in.route;
            const int64_t first = in.aecClockMissing ? 0 : in.captureEstimateUs ? in.captureEstimateUs : in.timeUs;
            const bool jumped = first && clocks[side].jumped(first);
            const bool periodChanged = event.gap == AudioReferenceGap::PeriodChange && sameRoute && first && !in.missing;
            bool restartSegment = false;
            if (side) {
                if (routeChanged || in.gapBefore || jumped || event.source != source || (!first && clocks[1].next) ||
                    (in.missing && clocks[1].next)) {
                    const auto previousEnd = reference.end();
                    const auto delta = previousEnd && first ? first - previousEnd : 0;
                    const bool underrun = event.gap == AudioReferenceGap::AlsaUnderrun || event.gap == AudioReferenceGap::WaveRtUnderrun;
                    // При XRUN ALSA на ALC274 оценка следующего DAC-блока перекрывала старую на 145–450 мкс.
                    const int minDelta = event.gap == AudioReferenceGap::AlsaUnderrun ? -500 : 0;
                    restartSegment = underrun && event.source == ReferenceSource::Direct &&
                        source == event.source && sameRoute && !in.missing && !silenceSince &&
                        previousEnd && first && delta >= minDelta && delta <= MicProcessor::referenceHoldBlocks * BlockUs;
                    const char* reason = audioReferenceGapName(event.gap);
                    if (event.gap == AudioReferenceGap::None) {
                        if (routeChanged) reason = "route_change";
                        else if (event.source != source) reason = "source_change";
                        else if (in.missing) reason = "missing_pcm";
                        else reason = first ? "clock_jump" : "missing_clock";
                    }
                    release(true);
                    if (restartSegment) {
                        clocks[1] = {};
                        // Соседние XRUN до первой полной пары образуют один интервал с тем же пределом 30 мс.
                        if (!shortGapStart || previousEnd < shortGapStart || first - shortGapStart > MicProcessor::referenceHoldBlocks * BlockUs)
                            shortGapStart = previousEnd;
                        shortGapEnd = first;
                    }
                    else clearReference((dsp->waitingForPair() && !routeChanged) ||
                                        (periodChanged && event.source == ReferenceSource::Direct && source == event.source));
                    source = event.source;
                    DEBUG_INFO(DEBUG_CATEGORY_AEC, "mic-capture: reference epoch session=%llu route=%016llx source=%s reason=%s "
                               "filter=%s delta_us=%lld route_changed=%d clock_jump=%d missing=%d",
                               (unsigned long long)id, (unsigned long long)in.route, sourceName(), reason,
                               restartSegment ? "retain" : dsp->waitingForPair() ? "hold" : "reset",
                               (long long)delta, routeChanged, jumped, in.missing);
                }
                measuredRef = in.measured;
                if (in.missing || !first) continue;
                silenceSince = 0;
            } else if (routeChanged || in.gapBefore || in.missing || periodChanged) {
                release(true);
                if (in.missing) {
                    if (!gap || routeChanged) clearCapture(dsp->waitingForPair() && !routeChanged);
                    auto missing = in;
                    consumer(missing);
                    continue;
                }
                const auto delta = clocks[0].next && first ? first - clocks[0].next : 0;
                const bool shortLoss = sameRoute && in.gapBefore && in.lostBefore && in.lostBefore <= MumbleFrame &&
                    clocks[0].next && !jumped && std::abs(delta - frameUs(in.lostBefore)) <= 1000 &&
                    processedMicEnd && first >= processedMicEnd && first - processedMicEnd <= MicProcessor::referenceHoldBlocks * BlockUs;
                // WASAPI/Pulse сообщают overrun до увеличения периода, без счётчика потерянных кадров.
                // Нужны прежний endpoint и аппаратная метка первого блока после сбоя.
                const bool overrun = sameRoute && in.gapBefore && !in.lostBefore && (in.measured || in.captureEstimateUs) &&
                    processedMicEnd && first >= processedMicEnd && first - processedMicEnd <= MicProcessor::referenceHoldBlocks * BlockUs;
                const bool retain = shortLoss || overrun || periodChanged || (dsp->waitingForPair() && !routeChanged);
                DEBUG_WARN(DEBUG_CATEGORY_AEC, "mic-capture: ADC discontinuity session=%llu route=%016llx gap=%d lost=%u period_change=%d "
                           "delta_us=%lld clock_jump=%d filter=%s", (unsigned long long)id, (unsigned long long)in.route,
                           in.gapBefore, in.lostBefore, periodChanged, (long long)delta, jumped, retain ? "retain" : "reset");
                if (periodChanged) dsp->invalidateReference(true);
                clearCapture(retain);
            } else if (jumped) {
                DEBUG_WARN(DEBUG_CATEGORY_AEC, "mic-capture: ADC clock reanchor session=%llu jump_us=%lld",
                           (unsigned long long)id, (long long)(first - clocks[0].next));
                release(true); clocks[0] = {}; partial.time = 0; dsp->invalidateReference(dsp->waitingForPair()); resetProbe();
            }

            int64_t pcmTime = clocks[side].append(first, in.frames, sharedClock());
            if (side) {
                if (sharedClock() && measuredRef && pulseStartupCount < pulseStartupError.size()) {
                    auto& clock = clocks[1].clock;
                    pulseStartupError[pulseStartupCount++] = clock.errorUs;
                    if (pulseStartupCount == pulseStartupError.size()) {
                        std::sort(pulseStartupError.begin(), pulseStartupError.end());
                        const auto median = pulseStartupError[pulseStartupCount / 2];
                        const auto lower = pulseStartupError[pulseStartupCount / 4], upper = pulseStartupError[pulseStartupCount * 3 / 4];
                        if (std::abs(median) >= 1000 && (lower > 0 || upper < 0)) {
                            const auto delta = std::clamp(median, -ClockJumpUs, ClockJumpUs);
                            clock.originUs += delta; clock.errorUs -= delta; pcmTime += delta; reference.shift(delta);
                            dsp->invalidateReference(dsp->waitingForPair()); resetProbe();
                            DEBUG_INFO(DEBUG_CATEGORY_AEC, "mic-capture: pulse clock anchored session=%llu delta_us=%lld quartiles_us=%lld/%lld",
                                       (unsigned long long)id, (long long)delta, (long long)lower, (long long)upper);
                        } else {
                            DEBUG_DEBUG(DEBUG_CATEGORY_AEC, "mic-capture: pulse clock kept session=%llu median_us=%lld quartiles_us=%lld/%lld",
                                        (unsigned long long)id, (long long)median, (long long)lower, (long long)upper);
                        }
                    }
                }
                ++refs; lastRenderAt = nowUs();
                reference.append(pcmTime, event.pcm.data(), in.frames, restartSegment);
                release(false); log(); continue;
            }

            measuredMic = in.measured || in.captureEstimateUs;
            for (unsigned offset = 0; offset < in.frames;) {
                auto& b = partial;
                if (!filled) {
                    b.info = in; b.info.timeUs += frameUs(offset);
                    b.time = pcmTime ? pcmTime + frameUs(offset) : 0;
                    if (in.captureEstimateUs) b.info.captureEstimateUs += frameUs(offset);
                    if (offset) { b.info.lostBefore = 0; b.info.gapBefore = false; }
                }
                if (!pcmTime) b.time = 0;
                const unsigned n = std::min(MumbleFrame - filled, in.frames - offset);
                std::copy_n(event.pcm.data() + offset * in.channels, n * in.channels, b.pcm.data() + filled * in.channels);
                offset += n; filled += n;
                if (filled != MumbleFrame) continue;
                filled = 0;
                if (count == pending.size()) release(true);
                b.ready = nowUs(); b.refWaitSince = 0; pending[(head + count++) % pending.size()] = b;
            }
            release(false); log();
        }
    }
};

MicCaptureDsp::MicCaptureDsp() : m(std::make_unique<Impl>()) {}
MicCaptureDsp::~MicCaptureDsp() { stop(); }

bool MicCaptureDsp::start(unsigned channels, uint64_t session, Consumer consumer) {
    if (m->running) return true;
    const bool reuse = m->dsp && m->channels == channels && m->dsp->waitingForPair();
    m->channels = channels; m->id = session; m->consumer = std::move(consumer);
    try {
        if (!reuse) m->dsp = std::make_unique<MicProcessor>(channels, MicProcessor::Mode::Adaptive);
        if (!m->dsp->valid()) {
            DEBUG_ERROR(DEBUG_CATEGORY_AEC, "mic-capture: preset initialization failed session=%llu channels=%u", (unsigned long long)session, channels);
            return false;
        }
        m->events.reset(); m->lost = 0; m->running = true;
        m->worker = std::thread([this, exclusive = m->exclusive] { m->run(exclusive); });
    } catch (const std::exception& e) {
        m->running = false;
        DEBUG_ERROR(DEBUG_CATEGORY_AEC, "mic-capture: worker start failed session=%llu: %s", (unsigned long long)session, e.what());
        return false;
    }
    DEBUG_INFO(DEBUG_CATEGORY_AEC, "mic-capture: started session=%llu ch=%u frame=480 tail_ms=120 fft=960 bands=8 max_cut_db=25 dsp_ms=%u filter=%s",
               (unsigned long long)session, channels, 10 * MicProcessor::adaptiveDelay(stages.load(std::memory_order_relaxed)), reuse ? "hold" : "new");
    return true;
}

void MicCaptureDsp::stop(bool retainEcho) {
    m->running = false; m->notify();
    if (m->worker.joinable()) m->worker.join();
    if (retainEcho && m->dsp) {
        m->dsp->invalidateReference(true);
        if (m->dsp->waitingForPair()) {
            if (m->dsp->reset(true)) return;
            DEBUG_ERROR(DEBUG_CATEGORY_AEC, "mic-capture: cannot preserve AEC session=%llu", (unsigned long long)m->id);
        }
    }
    m->dsp.reset();
}

void MicCaptureDsp::capture(const AudioCapture::Frame& frame, bool periodChanged) {
    m->push(frame, false, ReferenceSource::System, periodChanged ? AudioReferenceGap::PeriodChange : AudioReferenceGap::None);
}

void MicCaptureDsp::reference(const int16_t* pcm, unsigned frames, int64_t firstUs, uint64_t route, AudioReferenceGap gap,
                              ReferenceSource source, bool measured) {
    m->push({pcm, frames, 2, firstUs, route, measured, false, gap != AudioReferenceGap::None}, true, source, gap);
}

void MicCaptureDsp::referenceSilence(int64_t firstUs, ReferenceSource source) {
    if (!m->running || !firstUs) return;
    Event event; event.info.timeUs = firstUs; event.reference = true; event.source = source;
    if (!m->events.push(event, true)) DEBUG_ERROR(DEBUG_CATEGORY_AEC, "mic-capture: cannot enqueue idle reference session=%llu",
                                                (unsigned long long)m->id);
    m->notify();
}

void MicCaptureDsp::setExclusiveReference(bool enabled, ReferenceChange change) {
    if (m->exclusive == enabled && change == ReferenceChange::CheckMode) return;
    m->exclusive = enabled;
    if (!m->running) return;
    Event event;
    event.source = enabled ? ReferenceSource::Direct : ReferenceSource::System;
    event.change = change == ReferenceChange::CheckMode ? ReferenceChange::NewDevice : change;
    if (!m->events.push(event, true)) {
        DEBUG_ERROR(DEBUG_CATEGORY_AEC, "mic-capture: mode command overflow session=%llu", (unsigned long long)m->id);
        m->lost.fetch_add(1, std::memory_order_relaxed);
    }
    m->notify();
}
void MicCaptureDsp::setReferenceExpected(bool expected) { m->expected = expected; }
void MicCaptureDsp::setBandMeterEnabled(bool enabled) {
    const auto mode = m->bandMeterMode.load(std::memory_order_relaxed);
    if (bool(mode & 1) != enabled) m->bandMeterMode.store(mode + 1, std::memory_order_relaxed);
}
void MicCaptureDsp::setSharedPulseCaptureRoute(uint64_t route) { m->sharedPulseCaptureRoute = route; }
void MicCaptureDsp::setStages(unsigned flags) { stages = flags & MicPreset; }
bool MicCaptureDsp::stagesEnabled() { return stages.load() != 0; }

bool MicLoopback::open(ma_backend backend, const ma_device_id& selected, MicCaptureDsp& dsp, uint64_t sharedCaptureRoute) {
    close();
    if (backend != ma_backend_pulseaudio && backend != ma_backend_wasapi) return false;
    auto context = std::make_unique<ma_context>();
    ma_result result = ma_context_init(&backend, 1, nullptr, context.get());
    if (result != MA_SUCCESS) {
        DEBUG_WARN(DEBUG_CATEGORY_AEC, "mic-capture: loopback context failed backend=%s rc=%d", ma_get_backend_name(backend), result);
        return false;
    }
    m_context = std::move(context);
    ma_device_id id = selected;
    if (backend == ma_backend_pulseaudio && (result = audio_pulse_monitor_id(m_context.get(), &selected, &id)) != MA_SUCCESS) {
        DEBUG_WARN(DEBUG_CATEGORY_AEC, "mic-capture: monitor not found sink=%s rc=%d", selected.pulse, result); close(); return false;
    }
    auto config = ma_device_config_init(backend == ma_backend_pulseaudio ? ma_device_type_capture : ma_device_type_loopback);
    config.capture.pDeviceID = &id; config.capture.channels = 2; config.capture.format = ma_format_s16; config.sampleRate = Rate;
    config.periodSizeInMilliseconds = 10; config.noFixedSizedCallback = MA_TRUE;
    config.pulse.pStreamNameCapture = "VibeChat echo reference";
    config.pUserData = this;
    config.notificationCallback = [](const ma_device_notification* e) {
        if (e->type == ma_device_notification_type_rerouted || e->type == ma_device_notification_type_capture_overrun)
            static_cast<MicLoopback*>(e->pDevice->pUserData)->m_gap = true;
    };
    config.dataCallback = [](ma_device* device, void*, const void* input, ma_uint32 frames) {
        auto& self = *static_cast<MicLoopback*>(device->pUserData);
        int measured = 0;
        const int64_t t = audio_stream_frame_time(device, frames, &measured);
        const auto estimate = audio_stream_capture_estimate(device, frames);
        const auto firstUs = estimate ? estimate : t ? t : nowUs() - frameUs(frames);
        const auto route = audio_stream_route(device, 1);
        const auto backend = device->pContext->backend;
        const bool missing = audio_stream_capture_missing(device) || (backend == ma_backend_wasapi && !estimate);
        self.m_dsp->reference(missing ? nullptr : static_cast<const int16_t*>(input), frames, firstUs, route,
                              self.m_gap.exchange(false) ? AudioReferenceGap::Discontinuity : AudioReferenceGap::None,
                              route && route == self.m_monitorRoute ? ReferenceSource::PulseMonitor : ReferenceSource::System,
                              measured || estimate);
    };
    auto device = std::make_unique<ma_device>();
    m_dsp = &dsp; m_gap = true;
    m_monitorRoute = backend == ma_backend_pulseaudio && sharedCaptureRoute ? audio_route_key(id.pulse) : 0;
    dsp.setSharedPulseCaptureRoute(sharedCaptureRoute);
    result = ma_device_init(m_context.get(), &config, device.get());
    if (result == MA_SUCCESS) {
        m_device = std::move(device);
        audio_diag_label(m_device.get(), sharedCaptureRoute, "aec-reference");
        result = ma_device_start(m_device.get());
        if (result == MA_SUCCESS) {
            DEBUG_INFO(DEBUG_CATEGORY_AEC, "mic-capture: system loopback started backend=%s shared_adc_route=%016llx",
                       ma_get_backend_name(backend), (unsigned long long)sharedCaptureRoute); return true;
        }
    }
    DEBUG_WARN(DEBUG_CATEGORY_AEC, "mic-capture: system loopback failed backend=%s rc=%d", ma_get_backend_name(backend), result);
    close(); return false;
}

void MicLoopback::close() {
    if (m_device) { ma_device_uninit(m_device.get()); m_device.reset(); }
    if (m_context) { ma_context_uninit(m_context.get()); m_context.reset(); }
    if (m_dsp) m_dsp->setSharedPulseCaptureRoute(0);
    m_dsp = nullptr; m_monitorRoute = 0;
}
