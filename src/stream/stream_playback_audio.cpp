#include "stream_playback_audio.h"
#include "stream_speech_history.h"
#include "stream_audio_meter.h"
#include "stream_catchup.h"
#include "pcm_catchup.h"
#include "../call/voice_gap.h"
#include "soundtouch/SoundTouch.h"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <new>
#include <thread>

extern "C" {
#include "../../lib/debug_config.h"
#include "../../lib/mem.h"
#include "../../lib/opus_codec.h"
}

namespace {
constexpr unsigned rate = 48000, opusFrames = 960, maxFrames = 8192, mapCapacity = 1024, pcmCapacity = 128;
struct Span {
    double first, last, ptsFirst, ptsLast;
    double gainAtStart = 0, gainAtEnd = 0;
    Span(double begin = 0, double end = 0, double ptsBegin = 0, double ptsEnd = 0)
        : first(begin), last(end), ptsFirst(ptsBegin), ptsLast(ptsEnd) {}
};
double mapped(const Span& span, double position) {
    if (span.last <= span.first) return span.ptsLast;
    double fraction = std::max(0.0, std::min(1.0, (position - span.first) / (span.last - span.first)));
    return span.ptsFirst + fraction * (span.ptsLast - span.ptsFirst);
}
void configureStretch(soundtouch::SoundTouch& dsp, double tempo) {
    dsp.setSampleRate(rate); dsp.setChannels(2); dsp.setTempo(tempo);
    dsp.setSetting(SETTING_USE_QUICKSEEK, 1); dsp.setSetting(SETTING_SEQUENCE_MS, 20);
    dsp.setSetting(SETTING_SEEKWINDOW_MS, 10); dsp.setSetting(SETTING_OVERLAP_MS, 4); dsp.setSetting(SETTING_USE_AA_FILTER, 0);
}
}

/* Decoder публикует задание, worker — независимый кандидат, consumer — подтверждённый префикс.
 * Worker не читает SPSC сырого PCM и не владеет его курсором. */
struct LiveRt {
    static constexpr unsigned window = 3072, lookahead = 48, prefix = 16, blockSize = 1920;
    struct Candidate { uint64_t first = 0, last = 0; unsigned frames = 0; int tempo = 1000; int16_t pcm[blockSize * 2]; };
    struct Job { uint64_t first = 0; unsigned count = 0; int tempo = 1000; int16_t pcm[window * 2]; };
    Job job;
    Candidate candidate;
    std::atomic<unsigned> work{0}; // 0 пусто, 1 задача, 2 остановка
    std::atomic<bool> offered{false};
    std::mutex sleepLock;
    std::condition_variable wake;
    std::thread worker;
    uint64_t lastJobAt = UINT64_MAX;
    std::atomic<int> request{1000};
    std::atomic<int64_t> indexedEdge{-1}; // Последняя граница медиа от realtime-управления.
    std::atomic<PcmCatchup::Mode> activeMode{PcmCatchup::Mode::Copy};
    std::atomic<uint64_t> dspFrames{0}, dspLate{0}, gainFrames{0}, fallbackFrames{0}, dropped{0};

    // Только поток вывода. Префикс остаётся неизменным при частичной записи.
    int16_t selected[blockSize * 2];
    unsigned count = 0, offset = 0;
    double from = 0, to = 0, fraction = 0, rateExtra = 0;
    unsigned stage = 0, stageCount = 0;
    bool useDsp = false;
    int64_t gain = 0;
    unsigned late = 0;
    double fallbackExtra = 0;
    unsigned rampFrames = 0;

    LiveRt() : worker([this] { run(); }) {}
    ~LiveRt() { work.exchange(2, std::memory_order_acq_rel); wake.notify_one(); worker.join(); }

    void run() {
        PcmCatchup dsp(2);
        while (true) {
            if (!work.load(std::memory_order_acquire)) {
                std::unique_lock<std::mutex> lock(sleepLock);
                // Таймаут страхует гонку между predicate и sleep без блокировки decoder.
                wake.wait_for(lock, std::chrono::milliseconds(4), [&] { return work.load(std::memory_order_acquire) != 0; });
            }
            const auto state = work.load(std::memory_order_acquire);
            if (state == 2) break;
            if (!state) continue;
            dsp.reset();
            int16_t scratch[prefix * 2];
            if (dsp.push(job.pcm, job.count)) {
                dsp.pull(scratch, prefix, 0, 1000, false);
                // Первая порция SoundTouch может быть несжатым контекстом. Она уже есть в raw PCM.
                for (unsigned attempt = 0; attempt < 3; ++attempt) {
                    const auto block = dsp.pull(candidate.pcm, blockSize, window, job.tempo, false);
                    if (block.mode != PcmCatchup::Mode::Stretch || !block.frames) break;
                    if (block.last - block.first <= block.frames) continue;
                    candidate.first = job.first + (uint64_t)block.first;
                    candidate.last = job.first + (uint64_t)block.last;
                    candidate.frames = block.frames; candidate.tempo = job.tempo;
                    offered.store(true, std::memory_order_release);
                    break;
                }
            }
            unsigned expected = 1;
            work.compare_exchange_strong(expected, 0, std::memory_order_release, std::memory_order_relaxed);
        }
    }
};

struct LivePcm {
    PcmCatchup pcm{2};
    LiveRt* rt = nullptr;
    stream_playback_audio_push_state control{};
    stream_playback_catchup_policy policy = nullptr;
    double basePts = 0, publishedGainAtSnapshot = 0;
    ~LivePcm() { delete rt; }
    PcmCatchup::Mode reportedMode = PcmCatchup::Mode::Copy;
    int reportedTempo = 0;
    const char* reportedReason = nullptr;
    double pts(double frame) const { return basePts + frame * (1000000.0 / rate); }
};

struct stream_playback_audio {
    struct Marker { double pts; stream_latency_sample sample; } markers[8];
    unsigned markerCount = 0;
    struct Pcm {
        Span spans[8];
        int64_t readyUs = 0, endPts = 0;
        unsigned frames = 0, count = 0;
        stream_latency_sample timing;
        unsigned markerOffset;
    };
    Pcm* ready = nullptr;
    int16_t* readyPcm = nullptr;
    unsigned slots = pcmCapacity, packetFrames = opusFrames;
    int64_t packetUs = 20000;
    void* codecState = nullptr;
    int (*decode)(void*, const uint8_t*, size_t, int16_t*) = nullptr;
    void (*destroy)(void*) = nullptr;
    std::atomic<uint64_t> readyWrite{0}, readyRead{0}, preparedFrames{0}, consumedFrames{0};
    std::atomic<double> consumedGain{0};
    stream_audio_meter* meter = nullptr;
    std::atomic<int64_t> fedEndUs{-1}; // Исходный конец последнего полностью обработанного Opus-пакета.
    unsigned readyOffset = 0; // Только consumer; producer переиспользует слот после readyRead.store(release).
    double preparedOutput = 0, preparedGain = 0; // Только producer.
    opus_codec_decoder_t* opus = nullptr;
    soundtouch::SoundTouch stretch;
    LivePcm* push = nullptr; // Producer Low Latency, до общего SPSC обоих выходов.
    Span input[mapCapacity], output[mapCapacity];
    unsigned inputHead = 0, inputCount = 0, outputHead = 0, outputCount = 0;
    std::atomic<unsigned> bufferFrames{0};
    std::atomic<int> tempo{1000};
    int64_t startPts = 0, expectedPts = -1, endPts = 0; // endPts публикуется через preparedEnd.
    double expectedOutput = 0, producedOutput = 0, lastPts = 0, outputGain = 0;
    uint64_t written = 0, lastAudioFrame = 0; // Consumer: граница последнего PCM до возможной тишины.
    std::atomic<bool> finished{false}, failed{false}, preparedEnd{false};
    std::atomic<bool> buffering{true}; // Consumer ждёт порог PCM при старте и после фактической нехватки.
    bool reportedBuffering = true; // Только producer: переходы логируются вне hardware callback.
    voice_gap gap{}; // Только render_block. Desktop формирует подмену отдельно, в микшере.
    std::atomic<uint64_t> gapTail{0}, gapLead{0}, gapSilence{0};
    int64_t gapLogUs = 0; // Только producer.
    struct VadSpan { int64_t first, end; } vadSpans[1024]; // Только активные участки на исходной шкале PCM, producer.
    unsigned vadFirst = 0, vadCount = 0;
    int64_t vadPlayed = -1, vadLastPts = -1;
    StreamSpeechHistory speech;
    uint64_t vadLastUs = 0, vadUntilUs = 0;
    stream_playback_audio* vadNext = nullptr; // Только под vadLock, список активных зрителей.
    int16_t pcm[opusFrames * 2];
    float samples[maxFrames * 2];
};

// Producer обновляет агрегат, MP3 render читает только атомики. Зависший выход перестаёт считаться активным.
static std::mutex vadLock;
static stream_playback_audio* vadViewers = nullptr;
static std::atomic<uint64_t> vadActiveUntil{0}, vadLastActivity{0};
static std::atomic<uint64_t> vadSourceUntil{0}, vadSourceLast{0}; // Один локальный publisher; не зависит от окна зрителя.
static constexpr uint64_t vadFreshUs = 100000;

static void publishVad(stream_playback_audio* a, uint64_t until) {
    if (!until && !a->vadUntilUs && a->vadLastPts < 0) return;
    std::lock_guard lock(vadLock);
    if (until && !a->vadUntilUs) { a->vadNext = vadViewers; vadViewers = a; }
    if (!until && a->vadUntilUs) {
        auto** link = &vadViewers;
        while (*link != a) link = &(*link)->vadNext;
        *link = a->vadNext; a->vadNext = nullptr;
    }
    a->vadUntilUs = until;
    uint64_t latest = 0;
    for (auto* viewer = vadViewers; viewer; viewer = viewer->vadNext) latest = std::max(latest, viewer->vadUntilUs);
    if (a->vadLastUs > vadLastActivity.load(std::memory_order_relaxed)) vadLastActivity.store(a->vadLastUs, std::memory_order_relaxed);
    vadActiveUntil.store(latest, std::memory_order_release);
}

static void appendVad(stream_playback_audio* a, int64_t first, int64_t end) {
    first = std::max(first, a->startPts);
    if (first >= end) return;
    constexpr unsigned capacity = sizeof(a->vadSpans) / sizeof(*a->vadSpans);
    if (a->vadCount) {
        auto& last = a->vadSpans[(a->vadFirst + a->vadCount - 1) % capacity];
        if (last.end == first) { last.end = end; return; }
    }
    if (a->vadCount == capacity) {
        DEBUG_WARN(DEBUG_CATEGORY_VAD, "stream VAD queue full start_pts=%lld count=%u", (long long)a->startPts, a->vadCount);
        a->vadFirst = (a->vadFirst + 1) % capacity; --a->vadCount;
    }
    a->vadSpans[(a->vadFirst + a->vadCount++) % capacity] = {first, end};
}

static int16_t* slotPcm(const stream_playback_audio* a, uint64_t index) {
    return a->readyPcm + (index % a->slots) * a->packetFrames * 2;
}

static void primeLiveDsp(stream_playback_audio* a) {
    auto& p = *a->push->rt;
    const auto tempo = p.request.load(std::memory_order_relaxed);
    if (tempo <= 1000 || p.work.load(std::memory_order_acquire) || p.offered.load(std::memory_order_acquire)) return;
    auto read = a->readyRead.load(std::memory_order_acquire);
    const auto end = a->readyWrite.load(std::memory_order_relaxed);
    if (read == end) return;
    // Только этот producer может повторно использовать слот. Consumer освобождает его, но не меняет PCM.
    const auto first = std::max(a->consumedFrames.load(std::memory_order_acquire) + LiveRt::lookahead,
                                (uint64_t)a->ready[read % a->slots].spans[0].first);
    if (a->preparedOutput < first + LiveRt::window || (p.lastJobAt != UINT64_MAX && first < p.lastJobAt + 120)) return;
    unsigned copied = 0;
    for (; read != end && copied < LiveRt::window; ++read) {
        const auto& slot = a->ready[read % a->slots];
        const auto at = (uint64_t)slot.spans[0].first;
        if (at + slot.frames <= first) continue;
        const unsigned offset = first > at ? (unsigned)(first - at) : 0;
        const unsigned n = std::min(slot.frames - offset, LiveRt::window - copied);
        std::memcpy(p.job.pcm + 2 * copied, slotPcm(a, read) + 2 * offset, 2 * n * sizeof(int16_t));
        copied += n;
    }
    if (copied != LiveRt::window) return;
    p.lastJobAt = p.job.first = first; p.job.count = copied; p.job.tempo = tempo;
    p.work.store(1, std::memory_order_release); p.wake.notify_one();
}

/* Метка проходит через ту же карту исходных PTS, что и готовый PCM. Только producer. */
static void markPrepared(stream_playback_audio* a, stream_playback_audio::Pcm& slot) {
    slot.timing = {};
    if (!a->markerCount) return;
    unsigned keep = 0;
    for (unsigned i = 0; i < a->markerCount; i++) {
        const auto& marker = a->markers[i];
        if (marker.pts >= slot.spans[slot.count - 1].ptsLast - 0.0001) { a->markers[keep++] = marker; continue; }
        if (!marker.sample.decoded || stream_latency_sample_present(&slot.timing)) continue;
        for (unsigned j = 0; j < slot.count; j++) {
            const auto& span = slot.spans[j];
            if (marker.pts < span.ptsFirst - 0.0001 || marker.pts >= span.ptsLast - 0.0001) continue;
            const auto at = span.first + (marker.pts - span.ptsFirst) * (span.last - span.first) / (span.ptsLast - span.ptsFirst);
            slot.timing = marker.sample;
            slot.timing.prepared = stream_latency_now();
            slot.markerOffset = (unsigned)std::clamp(std::llround(at - slot.spans[0].first), 0LL, (long long)slot.frames - 1);
            break;
        }
    }
    a->markerCount = keep;
}

static bool publishDirect(stream_playback_audio* a, const int16_t* pcm, unsigned frames, double first, double last) {
    const uint64_t write = a->readyWrite.load(std::memory_order_relaxed);
    if (write - a->readyRead.load(std::memory_order_acquire) == a->slots) return false;
    auto& slot = a->ready[write % a->slots];
    slot.readyUs = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    slot.endPts = (int64_t)std::llround(last);
    slot.count = 1; slot.frames = frames;
    slot.spans[0] = {a->preparedOutput, a->preparedOutput + frames, first, last};
    markPrepared(a, slot);
    std::memcpy(slotPcm(a, write), pcm, frames * 2 * sizeof(*pcm));
    a->preparedGain += std::max(0.0, last - first - frames * 1000000.0 / rate);
    a->preparedOutput += frames;
    a->readyWrite.store(write + 1, std::memory_order_release);
    a->preparedFrames.store((uint64_t)a->preparedOutput, std::memory_order_release);
    return true;
}

struct PushBudget {
    int tempo = 1000, requested = 1000, fallback = 1000;
    unsigned ramp = 0;
    unsigned gain = 0;
    int64_t excessUs = 0;
};

static PushBudget pushBudget(const stream_playback_audio* a, unsigned ready) {
    const auto& p = *a->push;
    const auto& s = p.control;
    if (!s.catchup || s.played_pts_us < 0 || s.live_pts_us <= s.played_pts_us || a->finished) return {};
    const int64_t excess = std::max<int64_t>(0, s.live_pts_us - s.played_pts_us - s.target_us);
    // cursor включает весь подготовленный исходный диапазон, в том числе неопубликованный остаток DSP.
    const double pendingUs = (s.unplayed_frames + (uint64_t)ready + p.pcm.pending()) * (1000000.0 / rate);
    const double orderedGainUs = s.have_pending_gain
        ? s.pending_gain_us + (p.pcm.acceptedGain() - p.publishedGainAtSnapshot) * (1000000.0 / rate)
        : p.pcm.inputEnd() ? std::max(0.0, p.pts(p.pcm.sourceEnd()) - s.played_pts_us - pendingUs) : 0.0;
    const bool recentlyLow = stream_catchup::recently_low(s.floor_age_us);
    const auto protectedUs = recentlyLow ? stream_catchup::small_us : 0;
    const double gain = std::clamp(std::floor((excess - protectedUs - orderedGainUs) * (rate / 1000000.0) + 0.00001), 0.0, 60.0 * rate);
    const auto command = p.policy ? p.policy(excess) : stream_playback_catchup_command{1000, 1000, 0};
    const int requested = std::clamp(command.stretch_milli, 1000, 1600);
    return {gain >= 1 ? requested : 1000, requested, gain >= 1 ? std::clamp(command.fallback_milli, 1000, 1020) : 1000,
            command.ramp_frames, (unsigned)gain, excess};
}

static bool canPrime(const LivePcm& p, unsigned ready, unsigned window) {
    // Только уже проиндексированное аудио. Не ждём сетевой пакет и не осушаем последний квант PCM.
    const auto& s = p.control;
    return window > p.pcm.available() && ready >= std::max(1u, s.prime_ready_frames) &&
        p.pts(p.pcm.sourceEnd() + window) <= double(s.live_pts_us);
}

static void preparePush(stream_playback_audio* a) {
    auto& p = *a->push;
    auto& pcm = p.pcm;
    const bool ended = a->finished.load(std::memory_order_relaxed);
    const auto& s = p.control;
    for (;;) {
        const unsigned ready = stream_playback_audio_buffered(a), playable = ready + s.device_frames;
        if ((!ended && playable >= s.input_limit_frames) ||
            a->readyWrite.load(std::memory_order_relaxed) - a->readyRead.load(std::memory_order_acquire) == a->slots) break;
        const auto budget = pushBudget(a, ready);
        const unsigned window = pcm.lookahead(budget.tempo);
        int16_t block[opusFrames * 2];
        const bool drainingDsp = pcm.pending() != 0;
        const auto result = pcm.pull(block, a->packetFrames, budget.gain, budget.tempo, canPrime(p, ready, window), budget.fallback, budget.ramp);
        if (!result.frames) break;
        const int actual = (int)std::lround(1000 * (result.last - result.first) / result.frames);
        // Для маленьких codec blocks мгновенное отношение квантуется. Логируем смену режима, не каждый пакет.
        const int applied = result.mode == PcmCatchup::Mode::Stretch ? budget.tempo :
            result.mode == PcmCatchup::Mode::Resample ? budget.fallback : 1000;
        const bool floorBlocked = s.catchup && stream_catchup::recently_low(s.floor_age_us) && budget.excessUs > 0
            && budget.excessUs <= stream_catchup::small_us;
        const char* reason = floorBlocked ? "recent_floor" : result.reason;
        if (!drainingDsp && (p.reportedMode != result.mode || p.reportedTempo / 10 != applied / 10 || p.reportedReason != reason)) {
            p.reportedMode = result.mode; p.reportedTempo = applied; p.reportedReason = reason;
            DEBUG_DEBUG(DEBUG_CATEGORY_STREAM, "direct audio catchup mode=%s requested_tempo=%d applied_tempo=%d block_tempo=%d "
                "excess_us=%lld gain_frames=%u raw_frames=%u window_frames=%u playable_frames=%u input_limit_frames=%u reason=%s",
                result.mode == PcmCatchup::Mode::Stretch ? "soundtouch" : result.mode == PcmCatchup::Mode::Resample ? "resample" : "direct",
                budget.requested, applied, actual, (long long)budget.excessUs, budget.gain, pcm.available(), window,
                playable, s.input_limit_frames, reason);
        }
        if (!drainingDsp) a->tempo = applied;
        if (!publishDirect(a, block, result.frames, p.pts(result.first), p.pts(result.last))) {
            DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "live PCM publication lost output capacity");
            a->failed = true; break;
        }
    }
    if (ended && !pcm.pending() && !pcm.available()) a->preparedEnd.store(true, std::memory_order_release);
}

/* Между сменами темпа соответствие линейно; точки сохраняют старый темп уже поставленного PCM. */
static bool appendOutput(stream_playback_audio* a, const Span& span) {
    const double gain = std::max(0., span.ptsLast - span.ptsFirst - (span.last - span.first) * 1000000. / rate);
    if (a->outputCount) {
        auto& previous = a->output[(a->outputHead + a->outputCount - 1) % mapCapacity];
        double previousSlope = (previous.ptsLast - previous.ptsFirst) / (previous.last - previous.first);
        double slope = (span.ptsLast - span.ptsFirst) / (span.last - span.first);
        if (std::abs(previous.last - span.first) < 0.000001 && std::abs(previous.ptsLast - span.ptsFirst) < 0.001
            && std::abs(previousSlope - slope) < 0.000001) {
            previous.last = span.last; previous.ptsLast = span.ptsLast; previous.gainAtEnd = (a->outputGain += gain); return true;
        }
    }
    if (a->outputCount == mapCapacity) {
        DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "playback audio output map overflow written=%llu", (unsigned long long)a->written);
        a->failed = true; return false;
    }
    auto& out = a->output[(a->outputHead + a->outputCount++) % mapCapacity];
    out = span; out.gainAtStart = a->outputGain; out.gainAtEnd = (a->outputGain += gain);
    return true;
}

/* Прогрев перед точкой старта не создаёт слышимый PCM; частично перекрытый пакет обрезается по кадрам. */
static int feedPcm(stream_playback_audio* a, int64_t pts, const uint8_t* packet, int length) {
    uint64_t begin = 0;
    if (packet && a->markerCount) begin = stream_latency_now();
    int count = a->decode ? a->decode(a->codecState, packet, length, a->pcm) : opus_codec_decode(a->opus, packet, length, a->pcm, a->packetFrames);
    if (count != (int)a->packetFrames) {
        DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "playback audio decode failed pts=%lld direct=%d result=%d", (long long)pts, a->decode != nullptr, count);
        return -1;
    }
    if (pts + a->packetUs <= a->startPts) return 0;
    unsigned skip = pts < a->startPts ? (unsigned)((a->startPts - pts) * rate + 999999) / 1000000 : 0;
    if (skip >= a->packetFrames) return 0;
    unsigned frames = a->packetFrames - skip;
    double ptsFirst = pts + skip * 1000000.0 / rate, ptsLast = pts + a->packetUs;
    if (!packet && a->markerCount) {
        unsigned keep = 0;
        for (unsigned i = 0; i < a->markerCount; ++i)
            if (a->markers[i].pts >= ptsLast) a->markers[keep++] = a->markers[i];
        a->markerCount = keep;
    }
    if (begin) {
        const auto decoded = stream_latency_now();
        for (unsigned i = 0; i < a->markerCount; i++) {
            auto& marker = a->markers[i];
            if (marker.pts >= ptsFirst && marker.pts < ptsLast) {
                marker.sample.decode_begin = begin;
                marker.sample.decoded = decoded;
            }
        }
    }
    if (a->push) {
        auto& p = *a->push;
        if (p.rt) {
            if (!a->preparedOutput) p.basePts = ptsFirst;
            if (!publishDirect(a, a->pcm + skip * 2, frames, ptsFirst, ptsLast)) {
                DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "live raw PCM full frames=%u", frames); return -1;
            }
            primeLiveDsp(a);
            return 0;
        }
        if (!p.pcm.inputEnd()) p.basePts = ptsFirst;
        if (!p.pcm.push(a->pcm + skip * 2, frames)) return -1;
        return 0;
    }
    double end = a->expectedOutput + frames * 1000.0 / a->tempo;
    if (a->decode) {
        // Ускорение до 2% компенсирует дрейф без накопления будущих PCM. Дробный остаток сохраняется между кадрами.
        unsigned produced = (unsigned)(std::floor(end) - a->preparedOutput);
        if (produced) {
            const int16_t* src = a->pcm + skip * 2;
            int16_t pcm[opusFrames * 2];
            if (produced != frames) for (unsigned i = 0; i < produced; ++i) {
                unsigned source = i * frames / produced, fraction = i * frames % produced;
                unsigned next = std::min(source + 1, frames - 1);
                for (unsigned ch = 0; ch < 2; ++ch) pcm[i * 2 + ch] =
                    (src[source * 2 + ch] * (int)(produced - fraction) + src[next * 2 + ch] * (int)fraction) / (int)produced;
            }
            if (!publishDirect(a, produced == frames ? src : pcm, produced, ptsFirst, ptsLast)) {
                DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "playback direct PCM full pts=%lld slots=%u", (long long)pts, a->slots); return -1;
            }
        }
        a->expectedOutput = end;
        return 0;
    }
    while (a->inputCount && a->input[a->inputHead].last <= a->preparedOutput) {
        a->inputHead = (a->inputHead + 1) % mapCapacity; a->inputCount--;
    }
    if (a->inputCount == mapCapacity) {
        DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "playback audio input map overflow pts=%lld", (long long)pts); return -1;
    }
    a->input[(a->inputHead + a->inputCount++) % mapCapacity] =
        {a->expectedOutput, end, ptsFirst, ptsLast};
    a->expectedOutput = end;
    for (unsigned i = 0; i < frames * 2; i++) a->samples[i] = a->pcm[skip * 2 + i] / 32768.0f;
    a->stretch.putSamples(a->samples, frames);
    return 0;
}

extern "C" {

static void resetGap(struct stream_playback_audio* a) {
    if (a && (a->gap.kept || a->gap.active)) voice_gap_reset(&a->gap, 2);
}

static unsigned peekGap(struct stream_playback_audio* a, int16_t* pcm, unsigned frames, const int16_t* next) {
    if (next) voice_gap_resume(&a->gap, next);
    else {
        if (a->gap.returning) return 0;
        voice_gap_begin(&a->gap);
    }
    return voice_gap_peek(&a->gap, pcm, frames);
}

int stream_playback_audio_set_buffer_ms(struct stream_playback_audio* a, unsigned ms) {
    if (!a || !ms || ms > 1000) { DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "playback invalid prefill=%u", ms); return -1; }
    unsigned frames = rate * ms / 1000, previous = a->bufferFrames.exchange(frames);
    if (frames > previous) {
        stream_audio_meter_reset(a->meter);
        a->buffering = true;
        resetGap(a);
    }
    DEBUG_INFO(DEBUG_CATEGORY_STREAM, "playback prefill changed previous_frames=%u frames=%u", previous, frames);
    return 0;
}

int stream_playback_audio_set_target_frames(struct stream_playback_audio* a, unsigned frames) {
    if (!a || !frames || frames > rate) {
        DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "playback invalid PCM target frames=%u", frames); return -1;
    }
    a->bufferFrames.store(frames);
    return 0;
}

static stream_playback_audio* createAudio(int64_t start, unsigned bufferMs, unsigned frames, bool direct) {
    if (start < 0) { DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "playback audio invalid start=%lld", (long long)start); return nullptr; }
    if (!bufferMs || bufferMs > 1000) {
        DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "playback audio invalid PCM buffer=%ums range=1..1000ms", bufferMs); return nullptr;
    }
    void* memory = u_malloc(sizeof(stream_playback_audio));
    if (!memory) { DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "playback audio allocation failed"); return nullptr; }
    auto* a = new (memory) stream_playback_audio;
    voice_gap_init(&a->gap, 2);
    a->startPts = a->vadPlayed = start; a->lastPts = (double)start; a->bufferFrames = rate * bufferMs / 1000;
    a->packetFrames = frames; a->packetUs = (int64_t)frames * 1000000 / rate;
    if (direct) a->slots = (STREAM_PLAYBACK_DIRECT_FRAMES + frames - 1) / frames;
    a->ready = static_cast<stream_playback_audio::Pcm*>(u_malloc(a->slots * sizeof(*a->ready)));
    a->readyPcm = static_cast<int16_t*>(u_malloc(a->slots * frames * 2 * sizeof(*a->readyPcm)));
    if (!a->ready || !a->readyPcm) {
        DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "playback PCM ring allocation failed slots=%u frames=%u", a->slots, frames);
        stream_playback_audio_destroy(a); return nullptr;
    }
    for (unsigned i = 0; i < a->slots; ++i) new (a->ready + i) stream_playback_audio::Pcm;
    return a;
}

struct stream_playback_audio* stream_playback_audio_create(int64_t start, unsigned bufferMs) {
    auto* a = createAudio(start, bufferMs, opusFrames, false);
    if (!a) return nullptr;
    a->opus = opus_codec_decoder_create(rate, 2);
    if (!a->opus) {
        DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "playback audio Opus initialization failed"); stream_playback_audio_destroy(a); return nullptr;
    }
    configureStretch(a->stretch, 1.0);
    DEBUG_INFO(DEBUG_CATEGORY_STREAM,
        "playback audio created start=%lld stereo=1 tempo=1.0..1.6 PCM_prefill_resume=%ums/%u_frames DSP_latency_us=%lld output=SPSC",
        (long long)start, bufferMs, a->bufferFrames.load(), (long long)stream_playback_audio_latency_us(a));
    return a;
}

struct stream_playback_audio* stream_playback_audio_create_direct(int64_t start, unsigned bufferMs, unsigned frames,
    void* state, int (*decode)(void*, const uint8_t*, size_t, int16_t*), void (*destroy)(void*)) {
    if (!state || !decode || !destroy || !frames || frames > opusFrames || frames * 1000 % 48) {
        DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "playback direct PCM invalid decoder/frame samples=%u", frames); return nullptr;
    }
    auto* a = createAudio(start, bufferMs, frames, true);
    if (!a) return nullptr;
    a->codecState = state; a->decode = decode; a->destroy = destroy;
    DEBUG_INFO(DEBUG_CATEGORY_STREAM, "playback direct PCM start=%lld frame_us=%lld prefill_ms=%u slots=%u DSP_latency_us=0",
        (long long)start, (long long)a->packetUs, bufferMs, a->slots);
    return a;
}

struct stream_playback_audio* stream_playback_audio_create_opus_direct(int64_t start, unsigned bufferMs) {
    auto* opus = opus_codec_decoder_create(rate, 2);
    if (!opus) { DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "direct playback Opus initialization failed"); return nullptr; }
    auto* audio = stream_playback_audio_create_direct(start, bufferMs, opusFrames, opus,
        [](void* state, const uint8_t* data, size_t bytes, int16_t* pcm) {
            return opus_codec_decode(static_cast<opus_codec_decoder_t*>(state), data, (int)bytes, pcm, opusFrames);
        }, [](void* state) { opus_codec_decoder_destroy(static_cast<opus_codec_decoder_t*>(state)); });
    if (!audio) opus_codec_decoder_destroy(opus);
    return audio;
}

void stream_playback_audio_set_meter(struct stream_playback_audio* a, struct stream_audio_meter* meter) {
    if (a) { stream_audio_meter_release(a->meter); a->meter = meter; }
    else stream_audio_meter_release(meter);
}

void stream_playback_audio_destroy(struct stream_playback_audio* a) {
    if (!a) return;
    if (a->vadUntilUs) publishVad(a, 0);
    DEBUG_INFO(DEBUG_CATEGORY_STREAM, "playback audio destroy written=%llu produced=%.0f pts=%.0f failed=%d",
               (unsigned long long)a->written, a->producedOutput, a->lastPts, (int)a->failed.load());
    stream_audio_meter_reset(a->meter); stream_audio_meter_release(a->meter);
    voice_gap_destroy(&a->gap);
    if (a->destroy) a->destroy(a->codecState);
    if (a->push) {
        if (const auto* rt = a->push->rt) DEBUG_INFO(DEBUG_CATEGORY_STREAM,
            "live catchup final gain_frames=%llu dsp_frames=%llu fallback_frames=%llu dsp_late=%llu dropped=%llu",
            (unsigned long long)rt->gainFrames.load(), (unsigned long long)rt->dspFrames.load(),
            (unsigned long long)rt->fallbackFrames.load(), (unsigned long long)rt->dspLate.load(), (unsigned long long)rt->dropped.load());
        a->push->~LivePcm(); u_free(a->push);
    }
    opus_codec_decoder_destroy(a->opus); u_free(a->readyPcm); u_free(a->ready); a->~stream_playback_audio(); u_free(a);
}

static int feedPacket(stream_playback_audio* a, int64_t pts, const uint8_t* packet, size_t length, bool singleFrame,
                      const stream_latency_sample* timing = nullptr, bool vadActive = false) {
    if (!a || !packet || !length || length > 1275 || pts < 0 || pts > INT64_MAX - a->packetUs || a->finished || a->failed) {
        DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "playback audio invalid feed pts=%lld length=%zu", (long long)pts, length); return -1;
    }
    int64_t tolerance = a->packetUs / 2;
    if (a->expectedPts >= 0 && pts < a->expectedPts - tolerance) {
        DEBUG_WARN(DEBUG_CATEGORY_STREAM, "playback audio late packet pts=%lld expected=%lld", (long long)pts, (long long)a->expectedPts);
        return 1;
    }
    int64_t difference = a->expectedPts < 0 ? 0 : pts - a->expectedPts;
    if (difference >= 100000 + tolerance) {
        DEBUG_WARN(DEBUG_CATEGORY_STREAM, "playback audio discontinuity pts=%lld expected=%lld gap_us=%lld",
                   (long long)pts, (long long)a->expectedPts, (long long)difference); return -2;
    }
    int missing = a->expectedPts < 0 ? 0 : (int)((difference + tolerance) / a->packetUs);
    if (missing && singleFrame) {
        DEBUG_TRACE(DEBUG_CATEGORY_STREAM, "playback direct PLC pts=%lld packet_pts=%lld remaining_frames=%d",
                    (long long)a->expectedPts, (long long)pts, missing);
        if (feedPcm(a, a->expectedPts, nullptr, 0) < 0) return -1;
        a->expectedPts += a->packetUs;
        if (a->push) { preparePush(a); if (a->failed) return -1; }
        return STREAM_PLAYBACK_AUDIO_RETRY_PACKET;
    }
    int64_t effectivePts = a->expectedPts < 0 ? pts : a->expectedPts + missing * a->packetUs;
    if (effectivePts > INT64_MAX - a->packetUs) {
        DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "playback audio normalized PTS overflow pts=%lld", (long long)effectivePts); return -1;
    }
    if (missing && a->decode) DEBUG_DEBUG(DEBUG_CATEGORY_STREAM, "playback direct PCM conceal frames=%d pts=%lld", missing, (long long)pts);
    for (int i = 0; i < missing; i++) if (feedPcm(a, a->expectedPts + i * a->packetUs, nullptr, 0) < 0) return -1;
    if (timing && stream_latency_sample_present(timing)) {
        unsigned shift = !timing->source.present || timing->source.shift == STREAM_LATENCY_NO_SHIFT ? 0 : timing->source.shift;
        double marked = effectivePts + shift * (1000000.0 / rate);
        if (marked >= a->startPts) {
            if (a->markerCount < sizeof(a->markers) / sizeof(*a->markers)) a->markers[a->markerCount++] = {marked, *timing};
            else DEBUG_WARN(DEBUG_CATEGORY_STREAM, "playback PCM timing markers full pts=%lld", (long long)effectivePts);
        }
    }
    if (feedPcm(a, effectivePts, packet, (int)length) < 0) return -1;
    a->expectedPts = effectivePts + a->packetUs;
    int result = stream_playback_audio_prepare(a);
    if (!result) {
        if (vadActive) appendVad(a, effectivePts, a->expectedPts);
        a->fedEndUs.store(pts + a->packetUs, std::memory_order_release);
    }
    return result;
}

int stream_playback_audio_feed(struct stream_playback_audio* a, int64_t pts, const uint8_t* packet, size_t length) {
    return feedPacket(a, pts, packet, length, false);
}

int stream_playback_audio_feed_timed(struct stream_playback_audio* a, int64_t pts, const uint8_t* packet, size_t length,
                                     const stream_latency_sample* timing, int boundedGap, int vadActive) {
    return feedPacket(a, pts, packet, length, boundedGap != 0, timing, vadActive != 0);
}

int stream_playback_audio_feed_push(struct stream_playback_audio* a, int64_t pts, const uint8_t* packet, size_t length) {
    return stream_playback_audio_feed_push_timed(a, pts, packet, length, nullptr, 0);
}

int stream_playback_audio_feed_push_timed(struct stream_playback_audio* a, int64_t pts, const uint8_t* packet, size_t length,
                                          const stream_latency_sample* timing, int vadActive) {
    if (!a || !a->decode) {
        DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "playback audio push requires a direct decoder"); return -1;
    }
    return feedPacket(a, pts, packet, length, true, timing, vadActive != 0);
}

void stream_playback_audio_observe_vad(struct stream_playback_audio* a, int64_t pts, uint64_t now) {
    if (!a || !now) return;
    if (pts < 0 || pts <= a->vadPlayed) {
        if (a->vadUntilUs && (pts < 0 || now >= a->vadUntilUs)) {
            a->speech.cursor(now, false);
            publishVad(a, 0);
            DEBUG_DEBUG(DEBUG_CATEGORY_VAD, "stream VAD RX inactive without PCM pts=%lld last_us=%llu",
                        (long long)pts, (unsigned long long)a->vadLastUs);
        }
        return;
    }
    const auto oldPts = a->vadPlayed;
    a->vadPlayed = pts;
    const auto recordPlayed = [&](const stream_playback_audio::VadSpan& span) {
        const auto first = std::max(oldPts, span.first), end = std::min(pts, span.end);
        if (end > first && uint64_t(pts - first) <= now)
            a->speech.add(now - uint64_t(pts - first), now - uint64_t(pts - end));
    };
    const int64_t previous = a->vadLastPts;
    while (a->vadCount && a->vadSpans[a->vadFirst].end <= pts) {
        recordPlayed(a->vadSpans[a->vadFirst]);
        a->vadLastPts = a->vadSpans[a->vadFirst].end;
        a->vadFirst = (a->vadFirst + 1) % (sizeof(a->vadSpans) / sizeof(*a->vadSpans)); --a->vadCount;
    }
    const bool active = a->vadCount && a->vadSpans[a->vadFirst].first <= pts;
    if (active) { recordPlayed(a->vadSpans[a->vadFirst]); a->vadLastPts = pts; }
    if (active || a->vadUntilUs) a->speech.cursor(now, active);
    if (a->vadLastPts != previous) {
        const auto elapsed = (uint64_t)(pts - a->vadLastPts);
        if (elapsed < now) a->vadLastUs = std::max(a->vadLastUs, now - elapsed);
    }
    const bool wasActive = a->vadUntilUs != 0;
    if (active || wasActive || a->vadLastPts != previous) publishVad(a, active ? now + vadFreshUs : 0);
    if (active != wasActive)
        DEBUG_DEBUG(DEBUG_CATEGORY_VAD, "stream VAD RX active=%d pts=%lld last_pts=%lld last_us=%llu",
                    active, (long long)pts, (long long)a->vadLastPts, (unsigned long long)a->vadLastUs);
}

struct stream_speech_activity stream_playback_audio_speech(struct stream_playback_audio* a, uint64_t now) {
    return a ? a->speech.snapshot(now) : stream_speech_activity{};
}

void stream_playback_audio_source_vad(int active, uint64_t now) {
    if (active && now) vadSourceLast.store(now, std::memory_order_relaxed);
    const uint64_t until = active && now ? now + vadFreshUs : 0;
    const auto previous = vadSourceUntil.exchange(until, std::memory_order_release);
    if (bool(previous) != bool(until))
        DEBUG_DEBUG(DEBUG_CATEGORY_VAD, "local stream VAD active=%d sample_us=%llu", !!until, (unsigned long long)now);
}

int stream_playback_audio_vad_duck(uint64_t now, unsigned holdMs) {
    const auto until = std::max(vadActiveUntil.load(std::memory_order_acquire), vadSourceUntil.load(std::memory_order_acquire));
    const auto last = std::max(vadLastActivity.load(std::memory_order_relaxed), vadSourceLast.load(std::memory_order_relaxed));
    return now < until || (last && now < last + uint64_t(holdMs) * 1000);
}

void stream_playback_audio_set_tempo(struct stream_playback_audio* a, int tempo) {
    if (!a || tempo < 1000 || tempo > 1600) {
        DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "playback audio invalid tempo=%d", tempo); return;
    }
    if (a->decode) { a->tempo = std::min(tempo, 1020); return; }
    if (tempo == a->tempo) return;
    a->tempo = tempo; a->stretch.setTempo(tempo / 1000.0);
}

stream_playback_live_stats stream_playback_audio_live_stats(const stream_playback_audio* a) {
    if (!a || !a->push || !a->push->rt) return {};
    const auto& rt = *a->push->rt;
    constexpr auto order = std::memory_order_relaxed;
    return {rt.request.load(order), LiveRt::window + LiveRt::lookahead, rt.dspFrames.load(order),
            rt.fallbackFrames.load(order), rt.gainFrames.load(order), rt.dspLate.load(order)};
}

int stream_playback_audio_tempo(const struct stream_playback_audio* a) {
    return a ? a->tempo.load(std::memory_order_relaxed) : 0;
}

int stream_playback_audio_needs_input(const struct stream_playback_audio* a) {
    return a && !a->finished && !a->failed && stream_playback_audio_buffered(a) < a->bufferFrames;
}

unsigned stream_playback_audio_buffered(const struct stream_playback_audio* a) {
    if (!a) return 0;
    uint64_t consumed = a->consumedFrames.load(std::memory_order_acquire);
    uint64_t prepared = a->preparedFrames.load(std::memory_order_acquire);
    return (unsigned)(prepared > consumed ? prepared - consumed : 0);
}

int64_t stream_playback_audio_next_pts(const struct stream_playback_audio* a) { return a ? a->expectedPts : -1; }

int stream_playback_audio_buffering(const struct stream_playback_audio* a) {
    return a && !a->finished.load(std::memory_order_acquire) && a->buffering.load(std::memory_order_acquire);
}

int64_t stream_playback_audio_latency_us(struct stream_playback_audio* a) {
    return a && !a->decode ? ((int64_t)a->stretch.getSetting(SETTING_INITIAL_LATENCY) * 1000000 + rate - 1) / rate : 0;
}

/* DSP принадлежит producer. Каждый слот содержит PCM и его исходные PTS, включая смены темпа. */
int stream_playback_audio_prepare(struct stream_playback_audio* a) {
    if (!a || a->failed) { DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "playback PCM prepare invalid state"); return -1; }
    if (a->gapTail.load(std::memory_order_relaxed) || a->gapLead.load(std::memory_order_relaxed) || a->gapSilence.load(std::memory_order_relaxed)) {
        int64_t now = (int64_t)stream_latency_now();
        if (now - a->gapLogUs >= 1000000) {
            a->gapLogUs = now;
            auto tail = a->gapTail.exchange(0), lead = a->gapLead.exchange(0), silence = a->gapSilence.exchange(0);
            DEBUG_DEBUG(DEBUG_CATEGORY_STREAM, "playback PCM gap start_pts=%lld missing_ms=%.1f tail_ms=%.1f lead_ms=%.1f silence_ms=%.1f",
                        (long long)a->startPts, (tail + silence) / 48.0, tail / 48.0, lead / 48.0, silence / 48.0);
        }
    }
    bool buffering = stream_playback_audio_buffering(a);
    if (buffering != a->reportedBuffering) {
        DEBUG_INFO(DEBUG_CATEGORY_STREAM, "playback PCM state=%s start=%lld current_frames=%u prefill_frames=%u tempo=%d finished=%d",
            buffering ? "buffering" : "playing", (long long)a->startPts, stream_playback_audio_buffered(a),
            a->bufferFrames.load(), a->tempo.load(), (int)a->finished.load());
        a->reportedBuffering = buffering;
    }
    if (a->decode) {
        if (a->push && !a->push->rt) { preparePush(a); if (a->failed) return -1; }
        else if (a->finished) a->preparedEnd.store(true, std::memory_order_release);
        else if (a->push && a->push->rt) primeLiveDsp(a);
        return 0;
    }
    uint64_t write = a->readyWrite.load(std::memory_order_relaxed);
    while (write - a->readyRead.load(std::memory_order_acquire) < pcmCapacity) {
        double end = a->finished ? std::round(a->expectedOutput) : std::floor(a->expectedOutput);
        unsigned count = (unsigned)std::max(0.0, std::min<double>(opusFrames, end - a->preparedOutput));
        count = std::min(count, a->stretch.numSamples());
        if (!count) break;
        auto& slot = a->ready[write % pcmCapacity]; slot.count = 0;
        auto* pcm = slotPcm(a, write);
        slot.frames = a->stretch.receiveSamples(a->samples, count);
        for (unsigned i = 0; i < slot.frames * 2; i++)
            pcm[i] = (int16_t)std::lrint(std::max(-32768.0f, std::min(32767.0f, a->samples[i] * 32767.0f)));
        double position = a->preparedOutput, until = position + slot.frames;
        for (unsigned i = 0; i < a->inputCount && position < until; i++) {
            const auto& span = a->input[(a->inputHead + i) % mapCapacity];
            if (span.last <= position) continue;
            double next = std::min(until, span.last);
            // EOF округляется до целого выходного frame, последний PTS остаётся концом материала.
            if (a->finished && i + 1 == a->inputCount && until <= std::round(a->expectedOutput)) next = until;
            if (slot.count == 8) {
                DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "playback PCM source map overflow frames=%u", slot.frames);
                a->failed = true; return -1;
            }
            double firstPts = mapped(span, position), lastPts = mapped(span, next);
            if (a->finished && i + 1 == a->inputCount && next == std::round(a->expectedOutput)) lastPts = span.ptsLast;
            slot.spans[slot.count++] = {position, next, firstPts, lastPts};
            a->preparedGain += std::max(0.0, lastPts - firstPts - (next - position) * 1000000.0 / rate);
            position = next;
        }
        if (position != until || !slot.frames) {
            DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "playback PCM source map missing begin=%.0f end=%.0f mapped=%.0f",
                        a->preparedOutput, until, position);
            a->failed = true; return -1;
        }
        markPrepared(a, slot);
        a->preparedOutput = until;
        a->readyWrite.store(++write, std::memory_order_release);
        a->preparedFrames.store((uint64_t)until, std::memory_order_release);
    }
    if (a->finished && a->preparedOutput >= std::round(a->expectedOutput)) a->preparedEnd.store(true, std::memory_order_release);
    return 0;
}

int stream_playback_audio_prepare_push(struct stream_playback_audio* a, const stream_playback_audio_push_state* state) {
    if (!a || !a->decode || !state || !state->input_limit_frames || a->failed || (!a->push && a->preparedOutput)) {
        DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "direct audio invalid push control or decoder already fed"); return -1;
    }
    if (!a->push) {
        void* memory = u_malloc(sizeof(LivePcm));
        if (!memory) { DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "live audio catchup allocation failed"); return -1; }
        a->push = new (memory) LivePcm;
        a->push->policy = state->policy;
        DEBUG_INFO(DEBUG_CATEGORY_STREAM, "live audio catchup configured tempo_max=%d codec_frames=%u", stream_catchup::maximum, a->packetFrames);
    }
    if (state->realtime && !a->push->rt) {
        if (a->preparedOutput) { DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "live realtime requested after publishing PCM"); return -1; }
        try { a->push->rt = new LiveRt; }
        catch (const std::exception& e) { DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "live DSP worker start failed: %s", e.what()); return -1; }
    }
    a->push->control = *state;
    if (const auto* rt = a->push->rt) {
        const int request = rt->request.load(std::memory_order_relaxed), applied = a->tempo.load(std::memory_order_relaxed);
        auto& p = *a->push;
        const auto mode = rt->activeMode.load(std::memory_order_relaxed);
        // Дробная фаза может чередовать кванты со снятым сэмплом и без него. Логируем первый выигрыш, не пилу.
        if (p.reportedMode != mode || (p.reportedTempo <= 1000 && applied > 1000)) {
            p.reportedMode = mode; p.reportedTempo = applied;
            DEBUG_DEBUG(DEBUG_CATEGORY_STREAM,
                "live audio catchup mode=%s requested_tempo=%d applied_tempo=%d gain_frames=%llu dsp_late=%llu dropped=%llu",
                mode == PcmCatchup::Mode::Stretch ? "soundtouch" : mode == PcmCatchup::Mode::Resample ? "resample" : "direct",
                request, applied, (unsigned long long)rt->gainFrames.load(),
                (unsigned long long)rt->dspLate.load(), (unsigned long long)rt->dropped.load());
        }
    }
    a->push->publishedGainAtSnapshot = a->push->pcm.acceptedGain() - a->push->pcm.stagedGain();
    return stream_playback_audio_prepare(a);
}

int stream_playback_audio_push_needs_input(const struct stream_playback_audio* a) {
    if (!a || !a->push || a->finished || a->failed) return 0;
    auto& p = *a->push;
    const auto& s = p.control;
    const unsigned ready = stream_playback_audio_buffered(a), playable = ready + s.device_frames;
    if (p.rt) {
        if (a->readyWrite.load(std::memory_order_relaxed) - a->readyRead.load(std::memory_order_acquire) >= a->slots) return 0;
        const unsigned dspGoal = LiveRt::window + LiveRt::lookahead + a->packetFrames;
        const auto fed = a->fedEndUs.load(std::memory_order_relaxed);
        const auto edge = std::max(s.live_pts_us, p.rt->indexedEdge.load(std::memory_order_relaxed));
        const auto available = fed >= 0 ? std::max<int64_t>(0, edge - fed) * 48 / 1000 : 0;
        const bool canPrime = p.rt->request.load(std::memory_order_relaxed) > 1000 && ready + available >= dspGoal;
        const unsigned goal = canPrime ? std::max(s.input_limit_frames, dspGoal + s.device_frames) : s.input_limit_frames;
        return playable < goal;
    }
    if (p.pcm.writable() < a->packetFrames) return 0;
    const auto budget = pushBudget(a, ready);
    const unsigned window = p.pcm.lookahead(budget.tempo);
    if (window > p.pcm.available() && s.live_pts_us >= p.pts(p.pcm.inputEnd()) + a->packetUs) return 1;
    return playable + p.pcm.pending() < s.input_limit_frames && p.pcm.available() < a->packetFrames;
}

static unsigned rawPeek(const stream_playback_audio* a, int16_t* pcm, unsigned frames) {
    unsigned done = 0, offset = a->readyOffset;
    const auto end = a->readyWrite.load(std::memory_order_acquire);
    for (auto read = a->readyRead.load(std::memory_order_relaxed); read < end && done < frames; ++read) {
        const auto n = std::min(frames - done, a->ready[read % a->slots].frames - offset);
        std::memcpy(pcm + 2 * done, slotPcm(a, read) + 2 * offset, 2 * n * sizeof(*pcm));
        done += n; offset = 0;
    }
    return done;
}

static unsigned selectLive(stream_playback_audio* a, unsigned limit) {
    auto& p = *a->push->rt;
    if (p.offset < p.count) return std::min(limit, p.count - p.offset);
    p.count = p.offset = 0;
    const uint64_t cursor = (uint64_t)a->producedOutput;
    if (!p.stageCount && p.offered.load(std::memory_order_acquire)) {
        const auto& c = p.candidate;
        if (c.first < cursor || c.tempo > p.request.load(std::memory_order_relaxed) ||
            c.last - c.first - c.frames > (uint64_t)p.gain) {
            if (c.first < cursor) p.dspLate.fetch_add(1, std::memory_order_relaxed);
            p.offered.store(false, std::memory_order_release);
        } else if (c.first == cursor) {
            p.stageCount = c.frames; p.stage = 0;
            p.gain -= c.last - c.first - c.frames; p.fraction = p.rateExtra = 0;
        } else limit = (unsigned)std::min<uint64_t>(limit, c.first - cursor);
    }
    if (p.stageCount) {
        const auto& c = p.candidate;
        const double ratio = double(c.last - c.first) / c.frames;
        p.count = std::min(limit, p.stageCount - p.stage); p.useDsp = true;
        p.from = c.first + ratio * p.stage;
        p.to = p.stage + p.count == c.frames ? double(c.last) : c.first + ratio * (p.stage + p.count);
        std::memcpy(p.selected, c.pcm + 2 * p.stage, 2 * p.count * sizeof(int16_t));
        return p.count;
    }
    p.useDsp = false; p.from = cursor;
    const unsigned wanted = std::min(limit, LiveRt::blockSize);
    int16_t raw[(LiveRt::blockSize + 40) * 2];
    unsigned inputLimit = wanted + (p.gain ? (wanted + 49) / 50 : 0);
    if (p.offered.load(std::memory_order_acquire) && p.candidate.first >= cursor)
        inputLimit = (unsigned)std::min<uint64_t>(inputLimit, p.candidate.first - cursor);
    const unsigned available = rawPeek(a, raw, inputLimit);
    if (!available) return 0;
    const unsigned nominal = std::min(wanted, available);
    const double fromRate = std::min(p.rateExtra, p.fallbackExtra);
    const double delta = p.rampFrames ? nominal * p.fallbackExtra / p.rampFrames : .02;
    const double nextRate = p.gain ? std::min(p.fallbackExtra, fromRate + delta) : 0;
    const double speed = p.gain ? (p.rampFrames ? (fromRate + nextRate) / 2 : nextRate) : 0;
    const unsigned cut = (unsigned)std::min<int64_t>({p.gain, (int64_t)(p.fraction + nominal * speed + 1e-8),
        (int64_t)((p.fraction + available * speed) / (1 + speed) + 1e-8), available - 1});
    const unsigned out = std::min(wanted, available - cut), in = out + cut;
    p.count = out; p.to = cursor + in;
    if (!cut) std::memcpy(p.selected, raw, 2 * out * sizeof(int16_t));
    else for (unsigned i = 0; i < out; ++i) {
        const unsigned pos = i * in / out, next = std::min(pos + 1, in - 1), f = i * in % out;
        for (unsigned ch = 0; ch < 2; ++ch)
            p.selected[i * 2 + ch] = (int16_t)((raw[pos * 2 + ch] * int(out - f) + raw[next * 2 + ch] * int(f)) / int(out));
    }
    p.gain -= cut; p.fraction = p.gain ? std::clamp(p.fraction + out * speed - cut, 0., 1.) : 0.;
    p.rateExtra = p.gain ? nextRate : 0;
    return out;
}

static int commitLive(stream_playback_audio* a, unsigned frames, stream_playback_audio_marker* marker) {
    auto& p = *a->push->rt;
    if (frames > p.count - p.offset) {
        DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "live PCM commit exceeds selected block frames=%u", frames); return -1;
    }
    const auto now = p.offset + frames == p.count ? p.to : p.from + (p.to - p.from) * (p.offset + frames) / p.count;
    const auto from = p.from + (p.to - p.from) * p.offset / p.count;
    if (!appendOutput(a, {double(a->written), double(a->written) + frames, a->push->pts(from), a->push->pts(now)})) return -1;
    auto read = a->readyRead.load(std::memory_order_relaxed);
    unsigned rawFrames = (unsigned)((uint64_t)now - (uint64_t)a->producedOutput);
    while (rawFrames) {
        const auto& slot = a->ready[read % a->slots];
        const unsigned n = std::min(rawFrames, slot.frames - a->readyOffset);
        if (marker && stream_latency_sample_present(&slot.timing) && slot.markerOffset >= a->readyOffset && slot.markerOffset < a->readyOffset + n) {
            marker->timing = slot.timing;
            const double at = a->push->pts(from);
            const auto dt = std::max<double>(0, slot.spans[0].ptsFirst + slot.markerOffset * (1000000. / rate) - at);
            marker->frame = a->written + std::min<uint64_t>(frames - 1, (uint64_t)(dt * rate / 1000000.));
        }
        rawFrames -= n; a->readyOffset += n;
        if (a->readyOffset == slot.frames) { a->readyOffset = 0; a->readyRead.store(++read, std::memory_order_release); }
    }
    a->producedOutput = now; a->written += frames; a->lastAudioFrame = a->written; a->lastPts = a->push->pts(now);
    a->consumedFrames.store((uint64_t)now, std::memory_order_release);
    p.offset += frames;
    const auto applied = (int)std::lround(1000 * (now - from) / frames);
    a->tempo.store(applied, std::memory_order_relaxed);
    p.activeMode.store(p.useDsp ? PcmCatchup::Mode::Stretch : p.rateExtra > 0 || applied > 1000 ?
        PcmCatchup::Mode::Resample : PcmCatchup::Mode::Copy, std::memory_order_relaxed);
    if (now - from > frames) {
        p.gainFrames.fetch_add((uint64_t)now - (uint64_t)from - frames, std::memory_order_relaxed);
        if (!p.useDsp) p.fallbackFrames.fetch_add(frames, std::memory_order_relaxed);
    }
    if (p.useDsp) {
        p.stage += frames; p.dspFrames.fetch_add(frames, std::memory_order_relaxed);
        if (p.stage == p.stageCount) { p.stage = p.stageCount = 0; p.offered.store(false, std::memory_order_release); }
    }
    return (int)frames;
}

/* Единственный consumer обновляет PTS только для кадров, принятых выходом. */
static int takeOutput(stream_playback_audio* a, int16_t* pcm, unsigned frames, int64_t limit, stream_playback_audio_marker* marker = nullptr) {
    unsigned done = 0;
    if (a->push && a->push->rt) {
        while (done < frames) {
            const unsigned n = selectLive(a, frames - done);
            if (!n) break;
            auto& p = *a->push->rt;
            if (pcm) std::memcpy(pcm + done * 2, p.selected + p.offset * 2, n * 2 * sizeof(*pcm));
            if (commitLive(a, n, marker) < 0) return -1;
            done += n;
        }
        return (int)done;
    }
    uint64_t read = a->readyRead.load(std::memory_order_relaxed);
    double consumedGain = a->consumedGain.load(std::memory_order_relaxed);
    while (done < frames && read != a->readyWrite.load(std::memory_order_acquire)) {
        const auto& slot = a->ready[read % a->slots];
        double until = a->producedOutput;
        for (unsigned i = 0; i < slot.count; i++) {
            const auto& span = slot.spans[i];
            if (span.last <= a->producedOutput) continue;
            if (limit >= span.ptsLast) until = span.last;
            else if (limit > span.ptsFirst) {
                until = span.first + (limit - span.ptsFirst) * (span.last - span.first) / (span.ptsLast - span.ptsFirst); break;
            } else break;
        }
        unsigned got = std::min(frames - done, (unsigned)std::max(0.0, std::floor(until - a->producedOutput)));
        if (!got) break;
        if (marker && stream_latency_sample_present(&slot.timing) && slot.markerOffset >= a->readyOffset && slot.markerOffset < a->readyOffset + got) {
            marker->timing = slot.timing;
            marker->frame = a->written + slot.markerOffset - a->readyOffset;
        }
        if (pcm) std::memcpy(pcm + done * 2, slotPcm(a, read) + a->readyOffset * 2, got * 2 * sizeof(int16_t));
        double position = a->producedOutput, end = position + got;
        for (unsigned i = 0; i < slot.count && position < end; i++) {
            const auto& span = slot.spans[i];
            if (span.last <= position) continue;
            double next = std::min(end, span.last), firstPts = mapped(span, position), lastPts = mapped(span, next);
            if (!appendOutput(a, {a->written + position - a->producedOutput,
                                  a->written + next - a->producedOutput, firstPts, lastPts})) return -1;
            consumedGain += std::max(0.0, lastPts - firstPts - (next - position) * 1000000.0 / rate);
            a->lastPts = lastPts; position = next;
        }
        a->producedOutput = end; done += got; a->readyOffset += got;
        a->written += got; a->lastAudioFrame = a->written;
        if (a->readyOffset == slot.frames) { a->readyOffset = 0; a->readyRead.store(++read, std::memory_order_release); }
    }
    a->consumedGain.store(consumedGain, std::memory_order_release);
    a->consumedFrames.store((uint64_t)a->producedOutput, std::memory_order_release);
    if (stream_playback_audio_empty(a)) a->lastPts = (double)a->endPts;
    return (int)done;
}

/* Consumer копирует только готовый PCM. Ни Opus, ни SoundTouch, ни producer-lock здесь нет. */
int stream_playback_audio_pull(struct stream_playback_audio* a, int16_t* pcm, unsigned frames, int64_t limit) {
    if (!a || !pcm || frames > maxFrames || a->failed || limit < 0) {
        DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "playback audio invalid pull frames=%u limit=%lld", frames, (long long)limit); return -1;
    }
    if (!frames) return 0;
    if (a->buffering.load(std::memory_order_relaxed)) {
        if (!a->finished.load(std::memory_order_acquire) && stream_playback_audio_buffered(a) < a->bufferFrames) {
            if (a->producedOutput > 0 && limit == INT64_MAX)
                stream_audio_meter_output(a->meter, a->fedEndUs.load(), 0, frames, 0);
            return 0;
        }
        a->buffering.store(false, std::memory_order_release);
    }
    int done = takeOutput(a, pcm, frames, limit);
    if (done < 0) return done;
    bool underrun = (unsigned)done < frames && a->readyRead.load(std::memory_order_relaxed) == a->readyWrite.load(std::memory_order_acquire)
        && !a->finished.load(std::memory_order_acquire);
    if (underrun) a->buffering.store(true, std::memory_order_release);
    if (a->producedOutput > 0 && limit == INT64_MAX && !a->finished)
        stream_audio_meter_output(a->meter, a->fedEndUs.load(), done, frames - done, underrun);
    return done;
}

static int localOutput(stream_playback_audio* a, unsigned frames) {
    if (!frames) return 0;
    if (!appendOutput(a, {(double)a->written, (double)(a->written + frames), a->lastPts, a->lastPts})) return -1;
    a->written += frames;
    return 0;
}

static int commitGap(stream_playback_audio* a, unsigned frames) {
    if (!frames) return 0;
    if (frames > a->gap.length - a->gap.offset) {
        DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "playback audio invalid local commit frames=%u", frames); return -1;
    }
    if (localOutput(a, frames) < 0) return -1;
    voice_gap_commit(&a->gap, frames);
    auto& count = a->gap.returning ? a->gapLead : a->gapTail;
    count.fetch_add(frames, std::memory_order_relaxed);
    return 0;
}

static int renderBlock(struct stream_playback_audio* a, int16_t* pcm, unsigned frames, bool allowGap, bool mixer,
                       struct stream_playback_audio_render* result) {
    if (!a || !pcm || !result || frames > maxFrames || a->failed) {
        DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "playback audio invalid render frames=%u", frames); return -1;
    }
    *result = {};
    if (!frames) return 0;
    const bool finished = a->finished.load(std::memory_order_acquire);
    if (!allowGap || finished) resetGap(a);
    const bool mask = allowGap && !finished && !mixer;
    bool waiting = a->buffering.load(std::memory_order_relaxed) && !finished && stream_playback_audio_buffered(a) < a->bufferFrames;
    if (!waiting) {
        a->buffering.store(false, std::memory_order_release);
        int16_t next[2];
        if (mask && a->gap.active && !a->finished.load(std::memory_order_acquire) && stream_playback_audio_peek(a, next, 1)) {
            result->lead = peekGap(a, pcm, frames, next);
            if (commitGap(a, result->lead) < 0) return -1;
        }
        stream_playback_audio_marker marker{};
        const auto mediaStart = a->written;
        int n = takeOutput(a, pcm + result->lead * 2, frames - result->lead, INT64_MAX, &marker);
        if (stream_latency_sample_present(&marker.timing)) {
            result->timing = marker.timing;
            result->timing_offset = result->lead + (unsigned)(marker.frame - mediaStart);
        }
        if (n < 0) return -1;
        result->media = (unsigned)n;
        if (mask && n) voice_gap_history(&a->gap, pcm + result->lead * 2, (unsigned)n);
    }
    unsigned played = result->lead + result->media;
    unsigned missing = frames - played;
    const bool realtime = a->push && a->push->rt;
    const bool shortage = missing && allowGap && !a->finished.load(std::memory_order_acquire) && a->lastAudioFrame && (!waiting || mixer);
    if (shortage && !waiting && !realtime && a->readyRead.load(std::memory_order_relaxed) == a->readyWrite.load(std::memory_order_acquire))
        a->buffering.store(true, std::memory_order_release);
    if (mixer) {
        // Между публикацией PCM и DMA нельзя выполнять FFT или ждать её результата.
        // Микшер заполняет только суффикс. Часы и потребление зависят исключительно от настоящего PCM.
        result->underrun = shortage;
        if (shortage || played)
            stream_audio_meter_output(a->meter, a->fedEndUs.load(), played, shortage ? missing : 0, shortage && a->lastAudioFrame == a->written);
        return localOutput(a, missing);
    }
    if (missing && mask && a->lastAudioFrame && realtime)
        stream_playback_audio_live_discontinuity(a, missing);
    if (missing && mask && a->lastAudioFrame && !a->finished.load(std::memory_order_acquire) && (!waiting || a->gap.active)) {
        result->underrun = !a->gap.active;
        result->tail = peekGap(a, pcm + played * 2, missing, nullptr);
        if (commitGap(a, result->tail) < 0) return -1;
        a->gapSilence.fetch_add(missing - result->tail, std::memory_order_relaxed);
    }
    if (mask && a->lastAudioFrame)
        stream_audio_meter_output(a->meter, a->fedEndUs.load(), result->media, missing, result->underrun);
    unsigned quiet = missing - result->tail;
    std::memset(pcm + (played + result->tail) * 2, 0, quiet * 2 * sizeof(*pcm));
    if (quiet && a->gap.active) voice_gap_local_edge(&a->gap, pcm + (frames - 1) * 2);
    return localOutput(a, quiet);
}

int stream_playback_audio_render_block(struct stream_playback_audio* a, int16_t* pcm, unsigned frames, int allowGap,
                                      struct stream_playback_audio_render* result) {
    return renderBlock(a, pcm, frames, allowGap != 0, false, result);
}

int stream_playback_audio_render_mixer(struct stream_playback_audio* a, int16_t* pcm, unsigned frames, int expectMedia,
                                     struct stream_playback_audio_render* result) {
    return renderBlock(a, pcm, frames, expectMedia != 0, true, result);
}

int stream_playback_audio_commit_local(struct stream_playback_audio* a, unsigned frames, int first) {
    if (!frames) return 0;
    if (localOutput(a, frames) < 0) return -1;
    stream_audio_meter_output(a->meter, a->fedEndUs.load(), 0, frames, first);
    return 0;
}

static void expireGap(struct stream_playback_audio* a) {
    a->gap.active = 1; a->gap.returning = 0; a->gap.offset = a->gap.length = 0;
    a->gap.gain = 0; a->gap.edge[0] = a->gap.edge[1] = 0;
}

unsigned stream_playback_audio_peek(const stream_playback_audio* a, int16_t* pcm, unsigned frames) {
    if (!a || !pcm || frames > maxFrames || a->failed) return 0;
    if (!frames) return 0;
    if (a->push && a->push->rt) {
        const unsigned n = selectLive(const_cast<stream_playback_audio*>(a), frames);
        const auto& p = *a->push->rt;
        if (n) std::memcpy(pcm, p.selected + p.offset * 2, n * 2 * sizeof(*pcm));
        return n;
    }
    uint64_t read = a->readyRead.load(std::memory_order_relaxed), end = a->readyWrite.load(std::memory_order_acquire);
    unsigned position = a->readyOffset, done = 0;
    while (read < end && done < frames) {
        const unsigned count = std::min(frames - done, a->ready[read % a->slots].frames - position);
        std::memcpy(pcm + done * 2, slotPcm(a, read) + position * 2, count * 2 * sizeof(int16_t));
        done += count;
        position = 0; read++;
    }
    return done;
}

int64_t stream_playback_audio_ready_since(const struct stream_playback_audio* a) {
    if (!a) return 0;
    uint64_t read = a->readyRead.load(std::memory_order_relaxed);
    return read == a->readyWrite.load(std::memory_order_acquire) ? 0 : a->ready[read % a->slots].readyUs;
}

int stream_playback_audio_get_tail(const struct stream_playback_audio* a, struct stream_playback_audio_tail* tail) {
    if (!a || !a->decode || !tail) return 0;
    const uint64_t write = a->readyWrite.load(std::memory_order_acquire);
    if (write == a->readyRead.load(std::memory_order_relaxed)) return 0;
    const auto& slot = a->ready[(write - 1) % a->slots];
    *tail = {slot.readyUs, slot.endPts, a->packetUs, (unsigned)(slot.spans[0].last - a->producedOutput)};
    return 1;
}

void stream_playback_audio_report_hole(struct stream_playback_audio* a, unsigned frames) {
    if (a && frames) {
        a->gapSilence.fetch_add(frames, std::memory_order_relaxed);
        stream_audio_meter_output(a->meter, a->fedEndUs.load(), 0, frames, 1);
    }
}

int stream_playback_audio_commit(stream_playback_audio* a, unsigned accepted) {
    return stream_playback_audio_commit_timed(a, accepted, nullptr);
}

int stream_playback_audio_commit_timed(stream_playback_audio* a, unsigned accepted, stream_playback_audio_marker* marker) {
    if (!a || !accepted || accepted > maxFrames || a->failed || stream_playback_audio_buffered(a) < accepted) {
        DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "playback audio invalid write commit accepted=%u", accepted); return -1;
    }
    if (marker) marker->timing = {};
    const int committed = a->push && a->push->rt ? commitLive(a, accepted, marker)
                                                : takeOutput(a, nullptr, accepted, INT64_MAX, marker);
    if (committed != (int)accepted) {
        DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "playback audio incomplete write commit accepted=%u", accepted); return -1;
    }
    a->buffering.store(false, std::memory_order_release);
    stream_audio_meter_output(a->meter, a->fedEndUs.load(), accepted, 0, 0);
    return 0;
}

void stream_playback_audio_silence(struct stream_playback_audio* a, unsigned frames) {
    if (a) localOutput(a, frames);
}

uint64_t stream_playback_audio_last_media_frame(const struct stream_playback_audio* a) { return a ? a->lastAudioFrame : 0; }

unsigned stream_playback_audio_local_after(const struct stream_playback_audio* a, uint64_t first) {
    if (!a || first >= a->written) return 0;
    unsigned count = 0;
    for (unsigned i = a->outputCount; i; --i) {
        const auto& s = a->output[(a->outputHead + i - 1) % mapCapacity];
        if (s.last <= (double)first) break;
        if (s.ptsFirst == s.ptsLast) count += (unsigned)(s.last - std::max(s.first, (double)first));
    }
    return count;
}

int64_t stream_playback_audio_position(struct stream_playback_audio* a, uint64_t played) {
    if (!a) return -1;
    if (played > a->written) played = a->written;
    while (a->outputCount > 1 && a->output[a->outputHead].last <= played) {
        a->outputHead = (a->outputHead + 1) % mapCapacity; a->outputCount--;
    }
    // Округлённый PCM мог быть опубликован до finish; точный EOF передаётся отдельной immutable границей.
    if (stream_playback_audio_empty(a) && played >= a->lastAudioFrame) return a->endPts;
    if (!a->outputCount) return a->startPts;
    return (int64_t)std::llround(mapped(a->output[a->outputHead], (double)played));
}

int64_t stream_playback_audio_pending_gain(struct stream_playback_audio* a, uint64_t played) {
    if (!a) return 0;
    if (stream_playback_audio_empty(a) && played >= a->lastAudioFrame) return 0;
    double gain = a->push && a->push->rt ? 0. : std::max(0.0, a->preparedGain - a->consumedGain.load(std::memory_order_acquire));
    for (unsigned i = 0; i < a->outputCount; i++) {
        const auto& span = a->output[(a->outputHead + i) % mapCapacity];
        double begin = std::max(span.first, (double)played);
        if (span.last <= begin) continue;
        gain += std::max(0.0, span.ptsLast - mapped(span, begin) - (span.last - begin) * 1000000.0 / rate);
    }
    for (unsigned i = 0; !a->preparedEnd.load(std::memory_order_relaxed) && i < a->inputCount; i++) {
        const auto& span = a->input[(a->inputHead + i) % mapCapacity];
        double begin = std::max(span.first, a->preparedOutput);
        if (span.last <= begin) continue;
        gain += std::max(0.0, span.ptsLast - mapped(span, begin) - (span.last - begin) * 1000000.0 / rate);
    }
    return (int64_t)std::ceil(gain);
}

void stream_playback_audio_live_discontinuity(struct stream_playback_audio* a, unsigned missed) {
    if (!a || !a->push || !a->push->rt || !a->lastAudioFrame || a->finished) return;
    auto& p = *a->push->rt;
    p.late += std::min(missed, 4800u - p.late);
    p.gain = 0; p.fraction = p.rateExtra = 0; p.request.store(1000, std::memory_order_relaxed);
}

static unsigned dropPrepared(stream_playback_audio* a, unsigned frames) {
    unsigned dropped = 0;
    auto read = a->readyRead.load(std::memory_order_relaxed);
    const auto end = a->readyWrite.load(std::memory_order_acquire);
    while (read < end && dropped < frames) {
        const auto n = std::min(frames - dropped, a->ready[read % a->slots].frames - a->readyOffset);
        a->readyOffset += n; dropped += n;
        if (a->readyOffset == a->ready[read % a->slots].frames) { a->readyOffset = 0; ++read; }
    }
    if (dropped) {
        a->producedOutput += dropped;
        a->readyRead.store(read, std::memory_order_release);
        a->consumedFrames.store((uint64_t)a->producedOutput, std::memory_order_release);
    }
    return dropped;
}

int stream_playback_audio_advance_start(struct stream_playback_audio* a, int64_t pts) {
    if (!a || !a->decode || a->push || a->failed || a->finished || a->written || a->tempo != 1000 || pts < a->startPts) {
        DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "playback invalid initial advance pts=%lld start=%lld written=%llu direct=%d push=%d",
            (long long)pts, (long long)(a ? a->startPts : -1), (unsigned long long)(a ? a->written : 0), a && a->decode, a && a->push);
        return -1;
    }
    // В прямом PCM до включения часов каждую миллисекунду занимают ровно 48 стереосэмплов.
    // Считаем от конца, как при обрезке первого неполного пакета в feedPcm.
    const unsigned buffered = stream_playback_audio_buffered(a);
    const auto keepUs = std::clamp<int64_t>(a->expectedPts - pts, 0, (buffered * 1000LL + 47) / 48);
    const unsigned dropped = dropPrepared(a, buffered - unsigned(keepUs * 48 / 1000));
    while (a->vadCount && a->vadSpans[a->vadFirst].end <= pts) {
        a->vadFirst = (a->vadFirst + 1) % (sizeof(a->vadSpans) / sizeof(*a->vadSpans)); --a->vadCount;
    }
    DEBUG_INFO(DEBUG_CATEGORY_STREAM, "playback initial advance start=%lld pts=%lld next=%lld skipped_frames=%u retained_frames=%u",
        (long long)a->startPts, (long long)pts, (long long)a->expectedPts, dropped, buffered - dropped);
    // Вся очередь осталась до точки входа. Пропущенный префикс не является потерей пакетов.
    if (a->expectedPts < pts) a->expectedPts = -1;
    a->startPts = a->vadPlayed = pts;
    a->lastPts = double(pts);
    return 0;
}

static unsigned dropLive(stream_playback_audio* a, unsigned frames) {
    auto& p = *a->push->rt;
    if (p.offset != p.count || p.stageCount) return 0; // Уже выбранный префикс неизменяем.
    const auto dropped = dropPrepared(a, frames);
    if (dropped) {
        p.dropped.fetch_add(dropped, std::memory_order_relaxed);
        expireGap(a);
    }
    return dropped;
}

unsigned stream_playback_audio_skip_expired(struct stream_playback_audio* a, uint64_t frames) {
    if (!frames || !a || !a->push || !a->push->rt) return 0;
    auto& p = *a->push->rt;
    // Уже принятая доля DSP сохранена в producedOutput. Неигранный префикс снова доступен в сыром FIFO.
    p.offset = p.count = 0;
    if (p.stageCount) {
        p.stage = p.stageCount = 0;
        p.offered.store(false, std::memory_order_release);
    }
    p.late = 0; p.gain = 0; p.fraction = p.rateExtra = 0;
    p.request.store(1000, std::memory_order_relaxed);
    // readyOffset указывает на целую часть курсора, в том числе внутри незавершённой порции SoundTouch.
    a->producedOutput = std::floor(a->producedOutput);
    const unsigned dropped = dropLive(a, (unsigned)std::min<uint64_t>(frames, UINT32_MAX));
    if (dropped) a->lastPts = a->push->pts(a->producedOutput);
    return dropped;
}

unsigned stream_playback_audio_live_control(struct stream_playback_audio* a, int64_t edge, uint64_t played,
                                            int64_t target, int enabled, unsigned historyFrames, int64_t hold) {
    if (!a || !a->push || !a->push->rt) return 0;
    auto& p = *a->push->rt;
    p.indexedEdge.store(edge, std::memory_order_relaxed);
    const auto position = stream_playback_audio_position(a, played);
    const auto excess = enabled && !a->finished && position >= 0 && edge > position && target >= 0
        ? std::clamp<int64_t>(edge - position - target - std::max<int64_t>(0, hold), 0, 60000000) : 0;
    double pending = 0;
    if (excess && a->outputCount) {
        const auto& span = a->output[a->outputHead];
        const double at = std::clamp((played - span.first) / (span.last - span.first), 0., 1.);
        pending = std::max(0., a->outputGain - (span.gainAtStart + at * (span.gainAtEnd - span.gainAtStart)));
    }
    unsigned skipped = 0;
    if (p.late && !a->finished && edge >= 0) {
        // Сравниваем с местом следующего вывода, а не с уже принятым устройством префиксом.
        const auto overdue = std::clamp<int64_t>(edge - target - (int64_t)a->push->pts(a->producedOutput), 0, 20000);
        const auto mayDrop = (unsigned)std::min<int64_t>(960, overdue * 48 / 1000);
        skipped = dropLive(a, std::min(p.late, mayDrop));
        p.late -= skipped;
        if (!mayDrop && stream_playback_audio_buffered(a)) p.late = 0;
    }
    const double reserved = p.stageCount ?
        (double(p.candidate.last - p.candidate.first) / p.candidate.frames - 1.) * (p.stageCount - p.stage) :
        p.count ? std::max(0., p.to - p.from - p.count) * (p.count - p.offset) / p.count : 0;
    // PTS передаётся в целых мкс: 20/21 мкс — один и тот же кадр 48 кГц, а не мёртвая зона.
    const auto excessFrames = std::llround(excess * (48. / 1000));
    // История измерена у записи: выигрыш в очереди устройства уже отражён в её PTS.
    const auto available = std::min<double>(historyFrames, excessFrames - pending * 48 / 1000);
    p.gain = std::max<int64_t>(0, (int64_t)std::floor(available - reserved + 1e-8) - skipped);
    const auto command = p.gain && a->push->policy ? a->push->policy(p.gain * 1000 / 48) : stream_playback_catchup_command{1000, 1000, 0};
    p.request.store(std::clamp(command.stretch_milli, 1000, 1600), std::memory_order_relaxed);
    p.fallbackExtra = (std::clamp(command.fallback_milli, 1000, 1020) - 1000) / 1000.;
    p.rampFrames = command.ramp_frames;
    if (!p.gain || (!p.fallbackExtra && command.stretch_milli <= 1000)) p.fraction = p.rateExtra = 0;
    return skipped;
}

uint64_t stream_playback_audio_written(const struct stream_playback_audio* a) { return a ? a->written : 0; }

int64_t stream_playback_audio_written_pts(const struct stream_playback_audio* a) {
    return a ? (int64_t)std::llround(a->lastPts) : -1;
}

int stream_playback_audio_starved(const struct stream_playback_audio* a, uint64_t played) {
    if (!a || a->finished) return 0;
    if (played >= a->written || !a->outputCount) return 1;
    for (unsigned i = 0; i < a->outputCount; i++) {
        const auto& span = a->output[(a->outputHead + i) % mapCapacity];
        if (span.last <= played) continue;
        return span.ptsLast == span.ptsFirst;
    }
    return 1;
}

void stream_playback_audio_finish(struct stream_playback_audio* a) {
    if (!a || a->finished) return;
    a->endPts = std::max(a->startPts, a->expectedPts);
    DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "playback audio finish pts=%lld expected_frames=%.6f prepared_frames=%.0f",
        (long long)a->endPts, a->expectedOutput, a->preparedOutput);
    if (!a->decode) a->stretch.flush();
    a->finished = true; stream_playback_audio_prepare(a);
}

int stream_playback_audio_empty(const struct stream_playback_audio* a) {
    return !a || (a->preparedEnd.load(std::memory_order_acquire) && !stream_playback_audio_buffered(a));
}
}
