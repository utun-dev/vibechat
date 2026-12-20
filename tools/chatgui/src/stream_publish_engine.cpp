#include "audio_path.h"
#include "stream_publish_engine.h"
#include "sound_manager.h"
#include "audio_event_queue.h"
#include "stream_aec_levels.h"
#include "stream_compressor_vad.h"
#include "stream_input_frame_rate.h"
#include "stream_publish_video_queue.h"
#include "stream_stripe_fifo.h"
#include "stream_key_schedule.h"
#include "stream_video_stripes.h"
#ifdef HAVE_USB_GPU_VIDEO
#include "usb_publish_link.h"
#endif
#include "stream_qp_control.h"
#include "stream_lc3plus.h"
#include "../../../src/stream/stream_playback_audio.h"
#include "../../../src/stream/stream_speech_history.h"
#include "stream_rtla_input.h"
#include "video_capture.h"
#include "video_capture_protocol.h"
#ifdef HAVE_STREAM_CAPTURE
#include "live_video_pixels.h"
#endif
#ifdef HAVE_STREAM_OBS
#include "stream_obs_input.h"
#endif
#include "../transport/stream_bridge.h"
#include "debug_config.h"
#ifdef __linux__
#include "u_async.h"
#endif
#include <QGuiApplication>
#include <QRandomGenerator>
#include <QEventLoop>
#include <QScopeGuard>
#include <array>
#include <deque>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <chrono>
#include <atomic>
#include <cmath>
#include <cstring>
#include <climits>
#include <algorithm>
#include <optional>
#include <utility>
#ifdef Q_OS_WIN
#include <qt_windows.h>
#endif
extern "C" {
#include "opus_codec.h"
#include "audio_compressor.h"
#include "stream/stream.h"
#include "../../../src/call/call_video_playout.h"
}

namespace {
#ifdef HAVE_USB_GPU_VIDEO
enum class UsbStartup { Idle, ReleaseEncoder, OpenCapture };
#endif
constexpr int64_t MicrophoneTimeoutUs = 300000;
constexpr int64_t FirstMicGraceUs = 20000; // Два блока DSP по 10 мс до подстановки тишины. Живой звук отправляем сразу.
constexpr int64_t VideoKeyPeriodUs = StreamKeySchedule::PeriodUs;
constexpr int64_t StripePollUs = 1000, StripeOutputTimeoutUs = 500000;
#ifdef HAVE_STREAM_OBS
constexpr int64_t ObsVideoWaitUs = StreamObsTelemetry::MaxWaitUs, ObsOpusUs = 20000, ObsPcmUs = ObsOpusUs / 2;
constexpr size_t ObsVideoBytes = 256 * 1024 * 1024, ObsStagedPcm = 24;
#endif
using AudioInput = StreamAudioInput;
using RtlaMode = StreamRtlaInput::Mode;
constexpr uint64_t RtlaModeMask = 3;
static_assert(unsigned(RtlaMode::Mix) == RtlaModeMask);
const char* inputName(AudioInput input) {
    switch (input) {
    case AudioInput::None: return "none";
    case AudioInput::Microphone: return "microphone";
    case AudioInput::Obs: return "obs";
    }
    return "unknown";
}
const char* rtlaModeName(RtlaMode mode) {
    switch (mode) {
    case RtlaMode::Off: return "off";
    case RtlaMode::Preview: return "preview";
    case RtlaMode::Network: return "udp-only";
    case RtlaMode::Mix: return "microphone+udp";
    }
    return "unknown";
}
int64_t monotonicUs() { return call_video_playout_now_us(); }
QString text(const char* value) { return QCoreApplication::translate("ChatGui", value); }

double stepMicVad(StreamMicVad& gate, const StreamMicVadSettings& settings, std::optional<bool> speech, const char* path) {
    const auto previous = gate.mode() == StreamGateMode::Levels ? gate.state() : StreamVadState::Off;
    const auto gain = gate.step(settings, speech);
    const auto state = gate.state();
    const char* event = nullptr;
    if (settings.mode != StreamGateMode::Levels) {
        if (previous == StreamVadState::Holding) event = "mode changed";
    } else if (state != previous) {
        if (state == StreamVadState::Holding) event = "started";
        else if (previous == StreamVadState::Holding)
            event = !speech ? "no decision" : *speech ? "speech resumed" : "ended";
        else if (previous == StreamVadState::Speech && speech && !*speech)
            event = gate.levelsFullCloseFrames() ? "zero hold" : "skipped partial opening";
    }
    if (event) DEBUG_DEBUG(DEBUG_CATEGORY_VAD, "stream microphone levels hold path=%s event=%s hold_ms=%d gain_db=%.1f "
                           "partial_close_ms=%d full_close_frames=%u", path, event, settings.levelsReleaseHoldDs * 100,
                           20.0 * std::log10(gain), settings.levelsPartialCloseMs, gate.levelsFullCloseFrames());
    return gain;
}

void resetMicVad(StreamMicVad& gate, const char* path, const char* reason) {
    if (gate.mode() == StreamGateMode::Levels && gate.state() == StreamVadState::Holding)
        DEBUG_DEBUG(DEBUG_CATEGORY_VAD, "stream microphone levels hold path=%s event=reset reason=%s", path, reason);
    gate = {};
}

const char* stripedSoftwareEncoder(int codec) {
    if (codec == STREAM_MEDIA_H264) return "libx264";
    if (codec == STREAM_MEDIA_H265) return "libx265";
    if (codec == STREAM_MEDIA_VP9) return "libvpx-vp9";
    if (codec == STREAM_MEDIA_AV1) return "libaom-av1";
    return nullptr;
}

stream_media_format outputFormat(const StreamPublishConfig& config, uint32_t revision) {
    stream_media_format f{uint16_t(config.video.width), uint16_t(config.video.height), uint16_t(config.video.rotation),
        uint8_t(config.video.codec), uint8_t(config.stripes ? STREAM_MEDIA_LC3PLUS_STEREO : STREAM_MEDIA_OPUS_STEREO),
        revision, uint8_t(config.stripes), {}};
    if (f.stripes >= 2 && f.stripes <= STREAM_MEDIA_STRIPES_MAX && f.height >= f.stripes * 16) {
        int previous = 0;
        for (int i = 1; i < f.stripes; ++i) {
            const int nearest = ((f.height * i / f.stripes + 7) / 16) * 16;
            const int last = (f.height / 16 - (f.stripes - i)) * 16;
            previous = std::clamp(nearest, previous + 16, last);
            f.stripe_y[i - 1] = uint16_t(previous);
        }
    }
    return f;
}

bool validStripeConfig(const StreamPublishConfig& config) {
    if (!config.stripes) return true;
    if (config.stripes > STREAM_MEDIA_STRIPES_MAX
        || config.video.width < 16 || config.video.width > 4096 || config.video.height > 4096
        || config.video.height < int(config.stripes) * 16 || config.video.bitrate < int(config.stripes) * StreamVideoStripes::MinBitrate
        || config.adaptiveQp || config.video.maxQp >= 0) return false;
    const auto format = outputFormat(config, 1);
    return stream_media_layout_valid(&format);
}

bool configureCameraRate(StreamPublishConfig& config) {
    if (config.source.kind != StreamVideoSource::Camera && !config.cameraFps) return true;
    const int input = config.inputFps();
    if (!input || input > VideoCaptureRate::High || (config.cameraFps && (config.source.kind != StreamVideoSource::Camera
        || config.cameraFps <= VideoCaptureRate::Standard || config.source.modes.isEmpty()))) {
        DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "desktop camera mode unavailable source=%s size=%dx%d requested_fps=%d",
            config.source.id.constData(), config.video.width, config.video.height, config.requestedFps());
        return false;
    }
    if (config.cameraFps) config.video.fps = VideoCaptureRate::Standard;
    DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "desktop camera mode source=%s size=%dx%d capture_fps=%d stream_fps=%d pacing=%d",
        config.source.id.constData(), config.video.width, config.video.height, input, config.video.fps, input > config.video.fps);
    return true;
}

#ifdef HAVE_STREAM_CAPTURE
class VideoPipelineReport {
public:
    enum Stage { Pace, PaceReady, FrameWait, StripeWait, InputFirst, InputLast, ReadyToEncode, Rate, Status, Fit, Encode, CameraAssembly,
        EncodedToQueue, QueueToPublisher, BridgeLock, Admission, Count };

    void add(Stage stage, uint64_t us) {
        auto& sample = m_samples[stage]; ++sample.calls; sample.total += us; sample.peak = std::max(sample.peak, us);
    }
    void range(Stage stage, uint64_t start, uint64_t end) {
        if (start && end >= start) add(stage, end - start);
    }
    void input(uint64_t captured, uint64_t ready, uint64_t started, bool first, bool last) {
        if (first) range(InputFirst, captured, ready);
        if (last) range(InputLast, captured, ready);
        range(ReadyToEncode, ready, started);
    }
    void queue(uint64_t encoded, uint64_t enqueued, uint64_t received, unsigned depth) {
        range(EncodedToQueue, encoded, enqueued);
        range(QueueToPublisher, enqueued, received);
        m_peakDepth = std::max(m_peakDepth, depth);
    }
    void feed(const StreamPublishFeedTiming& timing) {
        add(BridgeLock, timing.bridgeWaitUs);
        add(Admission, timing.admissionUs);
    }
    void report(uint64_t id, uint64_t generation, unsigned revision, const StreamPublishConfig& config, const QString& encoder, bool usb) {
        const auto now = stream_latency_now();
        if (!m_at) { m_at = now; m_cpuAt = workerCpuUs(); return; }
        if (now - m_at < 1000000) return;
        static constexpr std::array<const char*, Count> Names{"pace", "pace_with_ready", "frame_wait", "stripe_wait",
            "capture_to_ready_first", "capture_to_ready_last", "ready_to_encode", "rate", "status", "fit", "encode", "camera_to_assembly",
            "encoded_to_queue", "queue_to_publisher", "bridge_lock", "admission"};
        QByteArray stages;
        for (size_t i = 0; i < m_samples.size(); ++i) {
            const auto& sample = m_samples[i];
            stages += ' '; stages += Names[i]; stages += '=';
            stages += QByteArray::number(qulonglong(sample.total)) + '/' + QByteArray::number(qulonglong(sample.peak))
                + '/' + QByteArray::number(sample.calls);
        }
        const auto cpu = workerCpuUs();
        const auto used = cpu < 0 || m_cpuAt < 0 ? -1 : cpu - m_cpuAt;
        DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO,
            "desktop video pipeline id=%llu generation=%llu revision=%u backend=%s codec=%d direct_usb=%d stripes=%u "
            "fps_target=%d interval_us=%llu worker_cpu_us=%lld usb_peak_units=%u stages(total_us/peak_us/calls):%s",
            (unsigned long long)id, (unsigned long long)generation, revision, qPrintable(encoder), config.video.codec, usb,
            std::max(1u, config.stripes), config.video.fps, (unsigned long long)(now - m_at), (long long)used, m_peakDepth, stages.constData());
        m_samples = {}; m_at = now; m_cpuAt = cpu; m_peakDepth = 0;
    }

private:
    struct Sample { uint64_t total = 0, peak = 0; unsigned calls = 0; };
    std::array<Sample, Count> m_samples{};
    unsigned m_peakDepth = 0;
    uint64_t m_at = 0;
    int64_t m_cpuAt = -1;

    static int64_t workerCpuUs() {
#ifdef Q_OS_WIN
        FILETIME created{}, exited{}, kernel{}, user{};
        if (GetThreadTimes(GetCurrentThread(), &created, &exited, &kernel, &user)) {
            const auto ticks = [](FILETIME t) { return uint64_t(t.dwHighDateTime) << 32 | t.dwLowDateTime; };
            return (ticks(kernel) + ticks(user)) / 10;
        }
#endif
        return -1;
    }
};

class StreamEncoder {
    std::array<std::unique_ptr<LiveVideoEncoder>, STREAM_MEDIA_STRIPES_MAX> encoders;
    stream_media_format layout{};
    int currentRate = 0;
    QString failure;

    int rateFor(int target, unsigned stripe) const {
        return StreamVideoStripes::bitrate(target, layout.stripes, layout.height, top(stripe), bottom(stripe));
    }
public:
    int top(unsigned stripe) const { return stripe ? layout.stripe_y[stripe - 1] : 0; }
    int bottom(unsigned stripe) const { return stream_media_last_stripe(&layout, stripe) ? layout.height : layout.stripe_y[stripe]; }

    bool open(const StreamPublishConfig& config, LiveVideoEncoder::Backend backend) {
        layout = outputFormat(config, 1);
        const unsigned count = layout.stripes ? layout.stripes : 1;
        const auto names = !layout.stripes ? QStringList{config.video.backend} : backend == LiveVideoEncoder::Backend::HardwareOnly
            ? LiveVideoEncoder::registeredEncoders(config.video.codec, backend) : QStringList{QString::fromLatin1(stripedSoftwareEncoder(config.video.codec))};
        QStringList failures;
        // Все полосы должны пройти пробу на одном backend, включая отличающиеся высоты.
        for (const auto& name : names) {
            encoders = {};
            unsigned i = 0;
            for (; i < count; ++i) {
                auto video = config.video;
                video.backend = name; video.fastPixelPreparation = true;
                StreamVideoStripes::configure(video, layout.stripes, top(i), bottom(i));
                encoders[i] = std::make_unique<LiveVideoEncoder>();
                if (encoders[i]->open(video, backend)) continue;
                const auto details = encoders[i]->error();
                if (layout.stripes) {
                    DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "desktop stripe encoder rejected name=%s codec=%d stripe=%u/%u size=%dx%d fps=%d bitrate=%d: %s",
                        qPrintable(name), video.codec, i + 1, count, video.width, video.height, video.fps, video.bitrate, qPrintable(details));
                    failures.append(QStringLiteral("%1 [%2/%3, %4×%5]: %6").arg(name).arg(i + 1).arg(count).arg(video.width).arg(video.height).arg(details));
                } else failures.append(details);
                break;
            }
            if (i != count) continue;
            if (layout.stripes) DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "desktop stripe encoders ready name=%s hardware=%d codec=%d stripes=%u size=%dx%d fps=%d",
                qPrintable(name), backend == LiveVideoEncoder::Backend::HardwareOnly, config.video.codec, count, layout.width, layout.height, config.video.fps);
            currentRate = config.video.bitrate; failure.clear(); return true;
        }
        encoders = {};
        failure = names.isEmpty() ? text("No hardware encoder for %1 is registered.").arg(LiveVideoEncoder::codecName(config.video.codec))
            : failures.join(QStringLiteral("\n\n"));
        DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "desktop stream encoder unavailable codec=%d stripes=%u backend=%d: %s",
            config.video.codec, config.stripes, int(backend), qPrintable(failure));
        return false;
    }
    bool setBitrate(int target) {
        unsigned count = layout.stripes ? layout.stripes : 1;
        for (unsigned i = 0; i < count; ++i) {
            if (encoders[i]->setBitrate(rateFor(target, i))) continue;
            for (unsigned j = 0; j < i; ++j) {
                if (!encoders[j]->setBitrate(rateFor(currentRate, j)))
                    DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "desktop stripe bitrate rollback failed stripe=%u", j);
            }
            return false;
        }
        currentRate = target; return true;
    }
    bool canSetMaxQp() const { return encoders[0]->canSetMaxQp(); }
    bool asyncStrips() const { return layout.stripes && encoders[0]->asyncStripeOutput(); }
    unsigned pendingStripe(unsigned stripe) const { return encoders[stripe]->pendingFrames(); }
    bool setMaxQp(int qp) { return encoders[0]->setMaxQp(qp); }
    QString name() const { return encoders[0]->name(); }
    QString error() const { return failure.isEmpty() ? encoders[0]->error() : failure; }
    bool encode(const QImage& frame, uint64_t pts, bool key, unsigned stripe, QList<LiveEncodedFrame>& output) {
        if (encoders[stripe]->encode(frame, pts, key, output)) return true;
        failure = encoders[stripe]->error(); return false;
    }
    bool encode(const LiveNv12Frame& frame, uint64_t pts, bool key, QList<LiveEncodedFrame>& output) {
        if (encoders[0]->encodeNv12(frame, pts, key, output)) return true;
        failure = encoders[0]->error(); return false;
    }
};
#endif

}
struct StreamPublishEngine::Impl {
    struct Audio {
        int64_t pts = 0, created = 0, firstAge = -1, captured = 0;
        uint64_t route = 0; bool network = false, obs = false, microphone = false; // Поколение производителя PCM.
        uint64_t sequence = 0; unsigned frames = 0; int16_t pcm[1920]{};
        std::optional<bool> levelGate;
        int64_t levelEpoch = 0; // Снимок resetAt для соответствующего PCM.
    };
    std::mutex lock;
    std::condition_variable wake;
    std::atomic<uint64_t> audioWake{0};
    void notifyAudio() { ++audioWake; audioWake.notify_one(); }
    std::thread videoThread, audioThread, joinThread;
    std::atomic<bool> workersJoined{false}, videoExited{false}, audioExited{false};
    bool stopping = false, destroying = false;
    int64_t stopStarted = 0, stopReport = 0;
    std::atomic<bool> running{false}, muted{false};
    std::atomic<int64_t> firstUnmutedUs{0}; // Только физический микрофон, в монотонной шкале ADC.
    std::atomic<unsigned> audioDropped{0}, audioMissing{0};
    std::atomic<uint32_t> audioPeaks{0}; // Два пика S16 в одном атомике, сбрасываются при чтении UI.
    StreamSpeechHistory speech;
    static constexpr uint32_t packVad(StreamMicVadSettings s) {
        static_assert(StreamMicVadSettings::MaxLevelsReleaseHoldDs <= 31);
        constexpr int step = StreamMicVadSettings::LevelsTimeStepMs;
        static_assert(StreamMicVadSettings::MaxLevelsOpenMs <= 4 * step && StreamMicVadSettings::MaxLevelsPartialCloseMs <= 8 * step);
        const uint32_t opening = s.levelsOpenMs / step - 1, partialClose = s.levelsPartialCloseMs / step - 1;
        const uint32_t base = uint32_t(s.attenuationDb) | (uint32_t(s.mode) << 6) | (uint32_t(s.startPercent) << 8) | (uint32_t(s.holdPercent) << 15);
        return base | (uint32_t(s.levelsReleaseHoldDs) << 22) | (opening << 27) | (partialClose << 29);
    }
    std::atomic<uint32_t> vadSettings{packVad({})};
    std::atomic<StreamVadState> liveVad{StreamVadState::Unavailable}, previewVad{StreamVadState::Unavailable};
    std::atomic<int64_t> liveVadAt{0}, previewVadAt{0};
    struct VadSnapshot {
        // Одна публикация для вероятности, решения и монотонного времени. 0 — нет оценки.
        std::atomic<uint64_t> packed{0};
        void set(const std::optional<StreamVadReading>& reading, int64_t at) {
            const auto v = reading ? (uint64_t(at) << 8) | (uint64_t(reading->speech) << 7) | uint64_t(reading->percent) : 0;
            packed.store(v, std::memory_order_relaxed);
        }
        void clear() { packed.store(0, std::memory_order_relaxed); }
        std::optional<StreamVadReading> get(int64_t now, int64_t since = 0) const {
            const auto v = packed.load(std::memory_order_relaxed);
            const auto at = int64_t(v >> 8);
            if (!v || at < since || now - at > 300000) return std::nullopt;
            return StreamVadReading{int(v & 127), bool(v & (1u << 7))};
        }
    } liveVadReading, previewVadReading;
    struct AecBandSnapshot {
        // [конец блока, мс:32][эфир:1][поколение:10][над тишиной:10][после − до:11].
        std::atomic<uint64_t> packed{0};
        std::atomic<int64_t> resetAt{0}; // GUI публикует границу по часам АЦП, не трогает расчёт.
        // Превью и эфир взаимоисключающие. ready/stopped меняют состояние только с отсоединённым callback.
        StreamAecLevels levels;
        unsigned generation = 0;
        uint64_t route = 0;
        int64_t appliedReset = 0, lastEnd = 0, lastUnmute = 0;

        void clearWindow() {
            if (lastEnd) ++generation;
            lastEnd = 0; levels.clearWindow(); packed.store(0, std::memory_order_relaxed);
        }
        void detach() { clearWindow(); route = 0; lastUnmute = 0; }

        std::optional<bool> update(const AudioCapture::Frame& frame, bool live, int64_t since = 0, bool muted = false) {
            const auto requested = resetAt.load(std::memory_order_acquire);
            if (appliedReset != requested) {
                levels.resetNoiseFloor(); appliedReset = requested;
            }
            if (since != lastUnmute) { clearWindow(); lastUnmute = since; }
            if (frame.route && route && frame.route != route) {
                clearWindow(); levels.resetNoiseFloor();
                DEBUG_INFO(DEBUG_CATEGORY_AEC, "stream band noise floor reset: capture route changed previous=%llx route=%llx",
                           (unsigned long long)route, (unsigned long long)frame.route);
            }
            if (frame.route) route = frame.route;
            if (frame.gapBefore) clearWindow();
            if (muted || !frame.aecBand || !frame.pcm || frame.missing || frame.timeUs <= 0 || frame.timeUs < since) {
                if (lastEnd) clearWindow();
                return std::nullopt;
            }
            const int64_t endUs = frame.timeUs + int64_t(frame.frames) * 1000000 / 48000;
            if (lastEnd && (endUs <= lastEnd || endUs - lastEnd > 3 * voice_dsp::AecBandMeter::BlockUs)) clearWindow();
            lastEnd = endUs;
            const auto previousFloor = levels.noiseFloorDb();
            const auto reading = levels.push(*frame.aecBand, frame.timeUs >= requested);
            if (!previousFloor && reading.aboveNoiseDb10)
                DEBUG_INFO(DEBUG_CATEGORY_AEC, "stream band noise floor measured live=%d level_dbfs=%.1f window_ms=500", live, *levels.noiseFloorDb());
            const uint64_t value = (uint64_t(uint32_t(endUs / 1000)) << 32) | (uint64_t(live) << 31)
                | (uint64_t(generation & 1023) << 21) | (uint64_t(reading.aboveNoiseDb10.value_or(1023)) << 11)
                | uint64_t(reading.deltaDb10 + 900);
            packed.store(value, std::memory_order_relaxed);
            return reading.gateOpen();
        }
        std::optional<StreamAecBandReading> get(int64_t now, bool live, int64_t since = 0) const {
            const auto value = packed.load(std::memory_order_relaxed);
            const auto nowMs = now / 1000;
            const uint32_t age = uint32_t(nowMs) - uint32_t(value >> 32);
            if (!value || age > 300 || bool(value & (1ull << 31)) != live) return std::nullopt;
            const int64_t endUs = (nowMs - age) * 1000;
            if (since && endUs - voice_dsp::AecBandMeter::BlockUs < since) return std::nullopt;
            const int above = int((value >> 11) & 1023);
            const auto cutoff = resetAt.load(std::memory_order_acquire);
            const auto noise = above != 1023 && endUs - StreamAecLevels::WindowUs >= cutoff ? std::optional<int>(above) : std::nullopt;
            return StreamAecBandReading{int(value & 2047) - 900, noise, endUs, unsigned((value >> 21) & 1023), live};
        }
    } aecBand;
    StreamMicVad previewGate; // DSP-поток превью; reset в ready/stopped после отсоединения callback.
    std::optional<StreamCompressorVad> previewDetector; // Создаётся и освобождается вне callback.
    bool previewAnalyzing = false;
    bool micPreviewWanted = false, micPreviewUltra = false;
    int64_t micPreviewRetryAt = 0;
    void addAudioPeaks(const void* pcm, unsigned frames, unsigned channels = 2) {
        const auto* bytes = static_cast<const uint8_t*>(pcm);
        unsigned left = 0, right = 0;
        for (unsigned i = 0; i < frames; ++i) {
            int16_t sample[2]; std::memcpy(sample, bytes + sizeof(int16_t) * channels * i, sizeof(int16_t) * channels);
            if (channels == 1) sample[1] = sample[0];
            left = std::max(left, unsigned(std::abs(int(sample[0])))); right = std::max(right, unsigned(std::abs(int(sample[1]))));
        }
        mergeAudioPeaks(left, right);
    }
    void mergeAudioPeaks(unsigned left, unsigned right) {
        auto current = audioPeaks.load(std::memory_order_relaxed);
        for (;;) {
            const auto peak = (std::max(left, current >> 16) << 16) | std::max(right, current & 0xffffu);
            if (peak == current || audioPeaks.compare_exchange_weak(current, peak, std::memory_order_relaxed)) return;
        }
    }
    std::atomic<int64_t> lastAudioAt{0};
    std::atomic<bool> micActive{false};
    std::atomic<uint64_t> micRoute{0}, rtlaRoute{0}; // У RTLA младшие два бита — Mode, остальные — поколение.
    std::atomic<uint64_t> obsAudioRoute{0}; // 0 запрещает PCM OBS, даже если его raw output уже готов.
    std::mutex audioAdmission; // Сериализует финальный feed PCM и границу смены источника.
    bool holdAudio = false;
    int64_t audioFloor = 0;
    // На прямом входе приходят в том числе порции по 8 кадров. Ёмкость не задаёт задержку старта.
    AudioEventQueue<Audio, 128> audio;
    QString group;
    uint64_t id = 0, generation = 0, sourceGeneration = 0, confirmedGeneration = 0, frameGeneration = 0, audioSequence = 0;
    int64_t origin = 0, started = 0, framePts = -1;
    uint64_t frameCaptured = 0, frameInput = 0;
    struct CameraAssembly { uint64_t generation = 0, at = 0, us = 0; } cameraAssembly; // Под lock.
    int64_t audioAnchor = -1;
    uint64_t audioFrames = 0;
    int64_t lastAudioPts = -1; // Последний отправленный PTS текущей эпохи, переживает замену audio worker.
    uint64_t rtlaSequence = 0; // Только таймер RTLA; micRoute/audioSequence принадлежат захвату.
    uint64_t capturedFrames = 0;
    uint64_t convertedCaptureFrames = 0;
    int64_t captureReport = 0;
    uint64_t captureReportRaw = 0, captureReportConverted = 0, captureReportEncoded = 0, captureReportDelivered = 0;
    std::atomic<const char*> videoStage{"stopped"};
    std::atomic<int64_t> videoStageAt{0};
    std::atomic<uint64_t> convertedFrames{0}, encodedFrames{0}, deliveredFrames{0}, repeatedFrames{0};
    std::atomic<uint64_t> encodedBytes{0}, lastKeyBytes{0}; // Видео до сетевой отправки, без повторов транспорта.
    std::atomic<int> videoMaxQp{-1};
    StreamInputFrameRate videoInputRate;
    uint64_t bitrateBytes = 0, videoBitrate = 0;
    int64_t bitrateAt = 0;
    uint64_t cameraQueueDrops = 0; // GUI под lock, только целые кадры, отброшенные из-за занятой очереди.
    int64_t nextCameraQueueWarning = 0; // Монотонные мкс. Ограничивает сообщения до одного за секунду, включая запуск.
    uint64_t captureUsbErrors = 0, captureDrops = 0, obsVideoDrops = 0; // Замеченные потери входа за публикацию, под lock.
    std::atomic<uint64_t> staleCameraDrops{0};
    std::atomic<uint64_t> stripeQueueDrops{0}; // FIFO переполнен до подачи первой полосы нового кадра.
    std::atomic<uint64_t> videoFeedRefused{0}; // Отказы publisher admission после кодирования, отдельно от пропусков камеры.
    StreamVideoDropCounts videoDropCounts() const { // Под lock.
        return {captureUsbErrors, captureDrops + obsVideoDrops + cameraQueueDrops + staleCameraDrops.load()
            + stripeQueueDrops.load() + videoFeedRefused.load() + stats.video_discarded};
    }
    struct VideoHealth {
        uint64_t generation = 0, delivered = 0, dropped = 0, refused = 0;
        int64_t at = 0;
        unsigned slow = 0, healthy = 0;
        bool warning = false;
    } videoHealth;
    void sampleVideoHealth(int64_t now) { // GUI под lock, отсчёт начинается после подтверждения первого кадра поколения.
        auto& health = videoHealth;
        if (!running || stats.state != STREAM_PUBLISHER_LIVE || confirmedGeneration != generation) { health = {}; return; }
        const auto delivered = deliveredFrames.load(), dropped = cameraQueueDrops, refused = videoFeedRefused.load();
        if (!health.at || health.generation != generation) { health = {generation, delivered, dropped, refused, now}; return; }
        const auto elapsed = now - health.at;
        if (elapsed < 1000000) return;
        const int target = wanted.video.fps;
        const double fps = (delivered - health.delivered) * 1000000.0 / elapsed;
        const auto drops = dropped - health.dropped, refusals = refused - health.refused;
        health.slow = fps < 0.8 * target ? std::min(2u, health.slow + 1) : 0;
        health.healthy = !drops && fps >= 0.9 * target ? std::min(3u, health.healthy + 1) : 0;
        const bool previous = health.warning;
        if (drops >= 3 || health.slow >= 2) health.warning = true;
        else if (health.healthy >= 3) health.warning = false;
        if (health.warning || previous || drops || refusals) {
            const auto level = health.warning && !previous ? DEBUG_LEVEL_WARN : previous && !health.warning ? DEBUG_LEVEL_INFO : DEBUG_LEVEL_DEBUG;
            if (debug_should_output(level, DEBUG_CATEGORY_VIDEO))
                debug_output(level, DEBUG_CATEGORY_VIDEO, __func__, __FILE__, __LINE__,
                    "desktop video output health id=%llu generation=%llu stripes=%u delivered_fps=%.1f target_fps=%d "
                    "raw_queue_drops=%llu feed_refused=%llu interval_ms=%lld slow=%u healthy=%u warning=%d cpu_overloaded=%d",
                    (unsigned long long)id, (unsigned long long)generation, std::max(1u, wanted.stripes), fps, target,
                    (unsigned long long)drops, (unsigned long long)refusals, (long long)(elapsed / 1000), health.slow, health.healthy,
                    health.warning, stats.source_overloaded);
        }
        health.delivered = delivered; health.dropped = dropped; health.refused = refused; health.at = now;
    }
    void videoProgress(const char* stage) {
        videoStageAt.store(monotonicUs()); videoStage.store(stage);
    }
    bool hasGood = false, rollingBack = false, ultraAudio = false;
    std::atomic<bool> videoReady{false};
    std::atomic<int64_t> firstVideoPts{-1}; // Первый принятый KEY эпохи задаёт начало тишины при задержке микрофона.
    uint64_t softwareRequest = 0;
    int softwareCodec = 0;
    int64_t microphoneStarted = 0;
    StreamPublishConfig wanted, good;
    QList<int> codecs;
    stream_publisher_status stats{};
#ifdef HAVE_STREAM_CAPTURE
    std::unique_ptr<VideoCapture> capture;
#ifdef CHATGUI_POSE
    bool analysisPreview = false;
#else
    static constexpr bool analysisPreview = false;
#endif
    bool previewEnabled = false; // Видимое окно хочет локальную камеру; отдельное состояние от сетевой публикации.
    StreamPublishConfig previewConfig; // Последний выбор окна для локального захвата.
#ifdef HAVE_USB_GPU_VIDEO
    std::shared_ptr<UsbPublishLink> usbMedia; // Доступ под lock, video worker удерживает свою ссылку на время чтения.
    uint64_t mediaGeneration = 0;
    UsbStartup usbStartup = UsbStartup::Idle; // Под lock. При возврате на GPU сначала освобождаем локальные сессии AMF.
#endif
    std::optional<VideoCaptureConfig> sourceConfig; // Фактически запрошенный источник; GUI-поток, сбрасывается при close/error.
    QList<StreamVideoSource> sources;
    QImage frame, latestImage, previewFrame;
    StreamPublishVideoQueue cameraQueue; // GUI -> video worker под lock; frame отдельно хранит последнее изображение экрана.
    uint64_t cameraSequence = 0;
    void offerCamera(uint64_t number, int64_t pts, uint64_t captured, unsigned count, unsigned index, const QImage& image, uint64_t input) {
        if (const auto unfinished = cameraQueue.fillingFrame(); !index && unfinished) {
            DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "desktop camera missing final stripe generation=%llu frame=%llu next_frame=%llu",
                (unsigned long long)generation, (unsigned long long)unfinished, (unsigned long long)number);
            cameraQueue.abort(unfinished);
        }
        const auto offered = cameraQueue.append(number, pts, captured, count, index, image, input);
        if (offered == StreamPublishVideoQueue::Offer::Replaced) {
            ++cameraQueueDrops;
            const auto now = monotonicUs();
            const auto level = now >= nextCameraQueueWarning ? DEBUG_LEVEL_WARN : DEBUG_LEVEL_TRACE;
            if (level == DEBUG_LEVEL_WARN) nextCameraQueueWarning = now + 1000000;
            if (debug_should_output(level, DEBUG_CATEGORY_VIDEO)) {
                const auto stage = videoStage.load();
                const auto since = videoStageAt.load();
                debug_output(level, DEBUG_CATEGORY_VIDEO, __func__, __FILE__, __LINE__,
                    "desktop replaced unstarted camera frame generation=%llu latest_frame=%llu stripe=%u/%u drops=%llu "
                    "worker_stage=%s stage_age_us=%lld frame_age_us=%lld",
                    (unsigned long long)generation, (unsigned long long)number, index + 1, count, (unsigned long long)cameraQueueDrops,
                    stage, (long long)(since && now >= since ? now - since : 0), (long long)(captured && uint64_t(now) >= captured ? now - captured : 0));
            }
        } else if (offered == StreamPublishVideoQueue::Offer::Invalid) {
            DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "desktop camera queue invalid part generation=%llu frame=%llu stripe=%u/%u",
                (unsigned long long)generation, (unsigned long long)number, index + 1, count);
            cameraQueue.abort(number);
        }
    }
#endif
#ifdef HAVE_STREAM_OBS
    struct ObsVideo {
        LiveNv12Frame frame;
        int64_t pts, received;
    };
    struct ObsAudioSpan { int64_t first, end; }; // Полуоткрытая область уже принятого Opus PCM.
    std::deque<ObsVideo> obsVideo;
    std::deque<ObsAudioSpan> obsPublishedAudio;
    std::deque<Audio> obsStagedAudio;
    StreamObsTelemetry obsStats;
    uint64_t obsReportDrops = 0;
    int64_t obsReportAt = 0, obsSampleAfter = -1;

    // Все операции очереди следуют под lock. Устаревший кадр никогда не передаётся дальше.
    void popObsVideo() {
        obsStats.bytes -= size_t(obsVideo.front().frame.pixels.size()); obsVideo.pop_front();
    }
    void clearObsSync() {
        obsVideo.clear(); obsPublishedAudio.clear(); obsStagedAudio.clear(); obsStats = {};
        obsReportAt = 0; obsReportDrops = 0; obsSampleAfter = -1;
    }
    void expireObsVideo(int64_t now) {
        while (!obsVideo.empty() && now - obsVideo.front().received >= ObsVideoWaitUs) {
            popObsVideo(); ++obsStats.timeoutDrops; ++obsVideoDrops;
        }
    }
    void addObsVideo(const LiveNv12Frame& frame, int64_t pts, int64_t received, int fps) {
        expireObsVideo(received);
        if (obsSampleAfter >= 0 && pts + 1 < obsSampleAfter) return;
        const int64_t period = 1000000 / std::max(1, fps);
        obsSampleAfter = obsSampleAfter < 0 || pts - obsSampleAfter >= period ? pts + period : obsSampleAfter + period;
        const size_t bytes = frame.pixels.size();
        if (bytes > ObsVideoBytes - obsStats.bytes) { ++obsStats.memoryDrops; ++obsVideoDrops; return; }
        obsVideo.push_back({frame, pts, received}); obsStats.bytes += bytes;
    }
    void addObsPublishedAudio(int64_t pts, int64_t now) {
        const int64_t end = pts + ObsOpusUs;
        if (!obsPublishedAudio.empty() && pts <= obsPublishedAudio.back().end) obsPublishedAudio.back().end = end;
        else obsPublishedAudio.push_back({pts, end});
        while (!obsPublishedAudio.empty() && obsPublishedAudio.front().end <= now - origin - ObsVideoWaitUs - 5000000)
            obsPublishedAudio.pop_front(); // Не накапливаем историю интервалов при длительном отсутствии видео.
        while (obsPublishedAudio.size() > 128) obsPublishedAudio.pop_front();
    }
    std::optional<ObsVideo> takeObsVideo(int64_t floor, int64_t now) {
        expireObsVideo(now);
        while (!obsVideo.empty()) {
            const auto pts = obsVideo.front().pts;
            while (!obsPublishedAudio.empty() && obsPublishedAudio.front().end <= pts) obsPublishedAudio.pop_front();
            if (pts <= floor || (!obsPublishedAudio.empty() && pts < obsPublishedAudio.front().first)) {
                popObsVideo(); ++obsStats.gapDrops; ++obsVideoDrops; continue;
            }
            if (obsPublishedAudio.empty()) break;
            auto result = obsVideo.front(); popObsVideo(); return result;
        }
        return {};
    }
    // Начало полной пары 10-мс порций в накопителе целевого OBS до атомарного переключения.
    size_t stagedObsBlock(int64_t pts, int64_t cut) const {
        for (size_t i = 0; i + 1 < obsStagedAudio.size(); ++i) {
            const auto& a = obsStagedAudio[i]; const auto& b = obsStagedAudio[i + 1];
            if (a.pts < cut || b.sequence != a.sequence + 1 || std::abs(b.pts - a.pts - ObsPcmUs) > 100) continue;
            if (pts >= a.pts && pts < a.pts + ObsOpusUs) return i;
            ++i; // Обе порции принадлежат одному кадру Opus.
        }
        return obsStagedAudio.size();
    }
    std::optional<ObsVideo> takeStagedObsVideo(int64_t cut, int64_t now) {
        expireObsVideo(now);
        while (!obsVideo.empty()) {
            const auto pts = obsVideo.front().pts;
            if (pts >= cut && stagedObsBlock(pts, cut) < obsStagedAudio.size()) {
                auto result = obsVideo.front(); popObsVideo(); return result;
            }
            if (pts >= cut && (obsStagedAudio.empty() || pts >= obsStagedAudio.back().pts)) break;
            popObsVideo(); ++obsStats.gapDrops; ++obsVideoDrops;
        }
        return {};
    }
    struct Switch {
        StreamPublishConfig config;
        uint64_t ticket = 0;
        int64_t started = 0, pts = -1;
        bool waitingMicClose = false;
        QImage image;
        LiveNv12Frame nv12;
        int64_t obsCut = -1;
        bool obsPinned = false;
    };
    std::unique_ptr<StreamObsInput> obs;
    std::optional<Switch> pending; // GUI + video worker под lock; до commit m->wanted остаётся прежним.
    uint64_t nextTicket = 1ull << 63, committedTicket = 0;
    uint64_t obsSession = 0;
    bool obsPcmReady = false;
    bool obsPreviewEnabled = false, obsPreviewFailed = false; // Не повторяем отказ на каждом tick; пересмотр при новом выборе/подключении.
    int64_t obsPreviewAt = 0;
    std::atomic<bool> warmMic{false}, warmMicReady{false};
    int warmMicChannels = 2;
    unsigned obsPcmUsed = 0;
    int64_t obsPcmFirst = 0, obsPcmExpected = 0;
    uint64_t obsPcmSequence = 0;
    std::array<int16_t, 960> obsPcm{};
#endif
};

StreamPublishEngine::StreamPublishEngine(QObject* parent, const QString& obsEndpoint) : QObject(parent), m(std::make_unique<Impl>()),
    m_rtla(std::make_unique<StreamRtlaInput>([this](const int16_t* pcm, unsigned frames, int64_t first, uint64_t route, bool gap) {
        captureRtla(pcm, frames, first, route, gap);
    })) {
    m_timer.setTimerType(Qt::PreciseTimer); m_timer.setInterval(100);
    connect(&m_timer, &QTimer::timeout, this, &StreamPublishEngine::tick); m_timer.start();
#ifdef HAVE_STREAM_OBS
    m->obs = std::make_unique<StreamObsInput>(this, obsEndpoint);
    connect(m->obs.get(), &StreamObsInput::availabilityChanged, this, [this] {
        m->obsPreviewFailed = false; updatePreviewSource(); emit sourcesChanged();
    });
    connect(m->obs.get(), &StreamObsInput::video, this, [this](uint64_t session, const LiveNv12Frame& frame, int64_t pts) {
        if (session != m->obsSession || m->destroying) return;
        const auto now = monotonicUs();
        bool liveObs = false;
        {
            const std::lock_guard<std::mutex> guard(m->lock);
            m->obsStats.videoAgeUs = std::max<int64_t>(0, now - pts);
            if (m->running && pts > m->origin) {
                const bool staging = m->pending && m->pending->config.source.kind == StreamVideoSource::Obs;
                const auto& config = staging ? m->pending->config : m->wanted;
                if (config.source.kind == StreamVideoSource::Obs) {
                    m->addObsVideo(frame, pts - m->origin, now, config.video.fps);
                    if (!staging) {
                        liveObs = true;
                        m->framePts = pts - m->origin;
                        if (++m->capturedFrames == 1) DEBUG_INFO(DEBUG_CATEGORY_STREAM, "OBS first video session=%llu age_us=%lld",
                            (unsigned long long)session, (long long)(now - pts));
                    }
                    m->wake.notify_all();
                }
            }
        }
        // У активной трансляции сетка может показывать превью без окна управления.
        if ((m->obsPreviewEnabled || liveObs) && now >= m->obsPreviewAt) {
            m->obsPreviewAt = now + 100000;
            const auto image = LiveVideoEncoder::previewNv12(frame);
            { const std::lock_guard<std::mutex> guard(m->lock); m->previewFrame = image; }
            emit previewVideoChanged(QVariant::fromValue(image));
        }
    });
    connect(m->obs.get(), &StreamObsInput::audio, this, &StreamPublishEngine::captureObsAudio);
    connect(m->obs.get(), &StreamObsInput::failed, this, [this](uint64_t session, const QString& error) {
        if (session != m->obsSession || m->destroying) return;
        m->obsSession = 0; m->obsAudioRoute = 0; m->obsPreviewFailed = true;
        if (!m->running) {
            { const std::lock_guard<std::mutex> guard(m->lock); m->previewFrame = {}; }
            m->audioPeaks.store(0, std::memory_order_relaxed);
            emit previewVideoChanged({});
            if (obsAvailable()) emit errorOccurred(error);
            return;
        }
        uint64_t ticket = 0;
        { const std::lock_guard<std::mutex> guard(m->lock);
          if (m->pending && m->pending->config.source.kind == StreamVideoSource::Obs) ticket = m->pending->ticket; }
        if (ticket) cancelObsSwitch(ticket, error);
        else publicationFailed(m->id, error);
    });
#endif
#ifdef HAVE_STREAM_CAPTURE
    m->capture = std::make_unique<VideoCapture>(this, VideoCapture::Usage::Stream);
    connect(m->capture.get(), &VideoCapture::cameraControlsAvailabilityChanged, this, &StreamPublishEngine::cameraControlsAvailabilityChanged);
    connect(m->capture.get(), &VideoCapture::cameraControlsReceived, this, &StreamPublishEngine::cameraControlsReceived);
    connect(m->capture.get(), &VideoCapture::devicesChanged, this, [this](const VideoCaptureDevices& devices) {
        QList<StreamVideoSource> sources; sources.reserve(devices.size());
        for (const auto& device : devices) {
            StreamVideoSource source;
            source.kind = static_cast<StreamVideoSource::Kind>(device.kind);
            source.id = device.id; source.name = device.id == "portal" ? text("Screen (system selection)") : device.name;
            source.size = device.size; source.modes = device.modes;
            sources.append(source);
        }
        if (sources == m->sources) return;
        m->sources = std::move(sources);
        DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "desktop capture source snapshot count=%lld", (long long)m->sources.size());
        emit sourcesChanged();
    });
    connect(m->capture.get(), &VideoCapture::failed, this, [this](const QString& error, bool usbMediaFault) {
        const uint64_t sourceGeneration = m->sourceGeneration;
        const bool camera = m->sourceConfig && m->sourceConfig->kind == VideoCaptureKind::Camera;
        // Ошибка параметров может возникнуть внутри configure: rollback выполняется после возврата команды.
        QMetaObject::invokeMethod(this, [this, sourceGeneration, error, camera, usbMediaFault] {
            if (sourceGeneration != m->sourceGeneration || m->destroying) return;
            m->sourceConfig.reset();
#ifdef HAVE_USB_GPU_VIDEO
            std::optional<StreamPublishConfig> retry;
            bool staged = false;
            {
                const std::lock_guard guard(m->lock);
                if (m->running && usbMediaFault && m->usbMedia) {
                    m->usbMedia->setState(UsbPublishLink::Fallback);
                    retry = m->wanted;
#ifdef HAVE_STREAM_OBS
                    if (m->pending && m->pending->ticket == m->mediaGeneration) {
                        staged = true; retry = m->pending->config; m->pending->started = monotonicUs();
                    }
#endif
                    m->started = monotonicUs();
                }
            }
            if (retry) {
                DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "USB GPU capture worker failed, reopening raw capture source=%s reason=%s",
                    retry->source.id.constData(), qUtf8Printable(error));
                openNativeSource(*retry, staged); return;
            }
#endif
#ifdef HAVE_STREAM_OBS
            uint64_t ticket = 0;
            { const std::lock_guard<std::mutex> guard(m->lock);
              if (m->pending && m->pending->config.source.kind != StreamVideoSource::Obs) ticket = m->pending->ticket; }
            if (ticket) { cancelObsSwitch(ticket, error); return; }
            if (m->wanted.source.kind == StreamVideoSource::Obs) return;
#endif
            if (m->running) sourceFailed(m->generation, error, camera);
            else if (m->previewEnabled) {
                m->previewEnabled = false; closeSource();
                DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "desktop local preview failed source_generation=%llu reason=%s",
                    (unsigned long long)sourceGeneration, qUtf8Printable(error));
                emit errorOccurred(text("Camera connection error: %1").arg(error));
            }
        }, Qt::QueuedConnection);
    });
    connect(m->capture.get(), &VideoCapture::stopped, this, [this] {
        if (m->destroying) return;
#ifdef HAVE_STREAM_OBS
        std::optional<StreamPublishConfig> native;
        { const std::lock_guard<std::mutex> guard(m->lock);
          if (m->pending && m->pending->config.source.kind != StreamVideoSource::Obs) native = m->pending->config; }
        if (native && m->running) { openNativeSource(*native, true); return; }
        if (m->running && m->wanted.source.kind == StreamVideoSource::Obs) return;
#endif
        if (m->running) openSource(config());
        else {
            updatePreviewSource();
            emit sourceCatalogStopped();
        }
    });
    connect(m->capture.get(), &VideoCapture::gpuPreview, this, [this](const QImage& image, qint64 pts) {
        if ((!m->previewEnabled && !m->analysisPreview) || !m->sourceConfig) return;
        { const std::lock_guard guard(m->lock); m->previewFrame = image; }
        emit previewVideoChanged(QVariant::fromValue(image), pts, m->sourceGeneration);
    });
    connect(m->capture.get(), &VideoCapture::stripeReady, this, [this](const QImage& image, quint64 number, qint64 pts, unsigned index) {
        if (!m->running || !m->sourceConfig || index >= m->sourceConfig->stripes) return;
        std::lock_guard<std::mutex> guard(m->lock);
#ifdef HAVE_USB_GPU_VIDEO
        if (m->usbMedia && m->usbMedia->state() != UsbPublishLink::Fallback) return;
#endif
        m->offerCamera(number, std::max<int64_t>(1, pts - m->origin), std::max<int64_t>(0, pts),
            m->sourceConfig->stripes, index, image, stream_latency_now());
        m->wake.notify_all();
    });
    connect(m->capture.get(), &VideoCapture::frameDropped, this, [this](quint64 number, VideoCaptureDropCause cause) {
        if (!m->running || !m->sourceConfig) return;
        std::lock_guard<std::mutex> guard(m->lock);
#ifdef HAVE_USB_GPU_VIDEO
        if (m->usbMedia && m->usbMedia->state() == UsbPublishLink::Hardware) return; // Устарело только превью.
#endif
        if (cause == VideoCaptureDropCause::UsbError) ++m->captureUsbErrors;
        else ++m->captureDrops;
        if (number && m->sourceConfig->stripes && m->cameraQueue.abort(number)) {
            DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "desktop camera capture interrupted queued frame=%llu generation=%llu reason=%s",
                (unsigned long long)number, (unsigned long long)m->generation, cause == VideoCaptureDropCause::UsbError ? "usb" : "stale");
            m->wake.notify_all();
        }
    });
    connect(m->capture.get(), &VideoCapture::frameReady, this, [this](const QImage& image, qint64 pts, qint64) {
        if (!m->sourceConfig || (!m->running && !m->previewEnabled)) return;
        const int64_t now = monotonicUs();
        {
            std::lock_guard<std::mutex> guard(m->lock);
#ifdef HAVE_STREAM_OBS
            if (m->wanted.source.kind == StreamVideoSource::Obs) {
                if (m->pending && m->pending->config.source.kind != StreamVideoSource::Obs && pts > m->origin) {
                    auto& target = *m->pending;
                    // Формат первого кадра фиксирует размеры до KEY. После commit обычный screen path проверит изменения.
                    if (target.pts < 0 && target.config.source.kind == StreamVideoSource::Screen && target.config.source.size != image.size()) {
                        target.config.source.size = image.size();
                        const auto size = stream_video_screen_size(image.size(), target.config.nativeSize ? 4096
                            : std::min(target.config.video.width, target.config.video.height));
                        if (!size.isEmpty()) { target.config.video.width = size.width(); target.config.video.height = size.height(); }
                    }
                    target.image = image; target.pts = pts - m->origin; m->wake.notify_all();
                }
                return;
            }
#endif
            const bool first = m->previewFrame.isNull();
            m->previewFrame = image;
            bool previewOnly = !m->running;
#ifdef HAVE_USB_GPU_VIDEO
            previewOnly |= m->usbMedia && m->usbMedia->state() != UsbPublishLink::Fallback;
#endif
            if (previewOnly) {
                if (first) DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "desktop first local preview frame source_generation=%llu size=%dx%d age_us=%lld",
                    (unsigned long long)m->sourceGeneration, image.width(), image.height(), (long long)(now - pts));
            } else {
                if (m->framePts < 0 && m->wanted.source.id == "portal") m->started = now;
                m->framePts = std::max<int64_t>(1, pts - m->origin); m->frameGeneration = m->generation;
                m->frameCaptured = std::max<int64_t>(0, pts); m->frameInput = now;
                if (!m->sourceConfig->stripes) {
                    m->latestImage = image;
                    if (m->sourceConfig->kind == VideoCaptureKind::Camera)
                        m->offerCamera(++m->cameraSequence, m->framePts, m->frameCaptured, 1, 0, image, now);
                    else m->frame = image;
                }
                ++m->capturedFrames;
                if (!m->convertedCaptureFrames++) DEBUG_INFO(DEBUG_CATEGORY_VIDEO,
                    "desktop first CPU capture frame id=%llu source_generation=%llu size=%dx%d age_us=%lld",
                    (unsigned long long)m->id, (unsigned long long)m->sourceGeneration, image.width(), image.height(), (long long)(now - pts));
            }
        }
        m->wake.notify_all();
        const bool camera = m->sourceConfig->kind == VideoCaptureKind::Camera;
        emit previewVideoChanged(QVariant::fromValue(image), camera ? pts : -1, m->sourceGeneration);
    });
#endif
    m->codecs = supported() ? LiveVideoEncoder::available() : QList<int>();
    auto* sound = SoundManager::instance();
    m_captureId = sound->captureDevice();
    connect(sound, &SoundManager::devicesChanged, this, [this, sound] {
        if (m_captureId == sound->captureDevice()) return;
        const QString previous = m_captureId;
        m_captureId = sound->captureDevice();
        m->aecBand.resetAt.store(monotonicUs(), std::memory_order_release);
        DEBUG_INFO(DEBUG_CATEGORY_AEC, "stream band noise floor reset: selected microphone changed");
        closeMicPreview(); m->micPreviewRetryAt = 0;
#ifdef HAVE_STREAM_OBS
        if (m->warmMic) {
            uint64_t ticket = 0;
            { const std::lock_guard<std::mutex> guard(m->lock); if (m->pending) ticket = m->pending->ticket; }
            if (ticket) cancelObsSwitch(ticket, text("The selected microphone changed during the source switch."));
        }
#endif
        if (m_micWait == MicWait::Start) return; // Откроем уже выбранный вход.
        if (m_micWait == MicWait::Enable) { setAudioInput(AudioInput::None); setAudioInput(AudioInput::Microphone); return; }
        const auto audio = config();
        if (!m->running || audio.audioInput != AudioInput::Microphone) return;
        DEBUG_INFO(DEBUG_CATEGORY_STREAM, "desktop switching microphone id=%llu previous=%s selected=%s",
            (unsigned long long)m->id, qPrintable(previous), qPrintable(m_captureId));
        if (audio.rtlaEnabled) {
            // UDP продолжает идти, пока новый микрофон открывается или ждёт подтверждения.
            if (setAudioInput(AudioInput::None)) setAudioInput(AudioInput::Microphone);
            return;
        }
        m_capture.close();
        ++m->micRoute;
        m->lastAudioAt = 0;
        m_micWait = MicWait::None;
        if (!openMicrophone([this](bool ready) {
            m_micWait = MicWait::None;
            if (!ready) setAudioInput(AudioInput::None);
        })) {
            if (m_capture.awaitingDecision()) { m_micWait = MicWait::Switch; return; }
            DEBUG_WARN(DEBUG_CATEGORY_STREAM, "desktop selected microphone unavailable input=%s; continuing without audio", qPrintable(m_captureId));
            setAudioInput(AudioInput::None); return;
        }
        m->microphoneStarted = monotonicUs();
        DEBUG_INFO(DEBUG_CATEGORY_STREAM, "desktop microphone switched id=%llu selected=%s",
            (unsigned long long)m->id, qPrintable(m_captureId));
    });
    connect(sound, &SoundManager::contextAboutToReset, this, [this] {
        closeMicPreview(true);
#ifdef HAVE_STREAM_OBS
        if (m->warmMic) {
            uint64_t ticket = 0;
            { const std::lock_guard<std::mutex> guard(m->lock); if (m->pending) ticket = m->pending->ticket; }
            if (ticket) cancelObsSwitch(ticket, text("Audio devices were reset during the source switch."));
        }
#endif
        if (m->running && (m->wanted.audioInput == AudioInput::Microphone || m_micWait == MicWait::Enable || m_micWait == MicWait::Close))
            setAudioInput(AudioInput::None);
        m_capture.close(); // Контекст нельзя освободить до завершения фонового закрытия устройства.
    });

}
StreamPublishEngine::~StreamPublishEngine() {
    const int64_t destroyAt = monotonicUs();
    m->destroying = true; blockSignals(true);
    closeMicPreview(true); stop(); updateRtla(); m_timer.stop(); closeSource();
#ifdef HAVE_STREAM_CAPTURE
    // Supervisor переживает GUI-владельца и завершает capture без участия engine/ядра.
    m->capture.reset();
#endif
    if (!finishStop()) {
        QEventLoop loop; QTimer timer;
        connect(&timer, &QTimer::timeout, &loop, [this, &loop] { if (finishStop()) loop.quit(); });
        timer.start(10); loop.exec(QEventLoop::ExcludeUserInputEvents);
    }
    DEBUG_DEBUG(DEBUG_CATEGORY_STREAM, "desktop publisher destruction complete elapsed_ms=%lld",
        (long long)((monotonicUs() - destroyAt) / 1000));
}
bool StreamPublishEngine::supported() {
#ifdef HAVE_STREAM_CAPTURE
    return true;
#else
    return false;
#endif
}
bool StreamPublishEngine::active() const { return m->id != 0; }
bool StreamPublishEngine::running() const { return m->running.load(); }
bool StreamPublishEngine::captureReleased() const {
    return !m->running && !m->stopping && !m_capture.closing()
        && !m_previewCapture.subscribed() && !m_previewCapture.closing() && !m_previewLease.held()
#ifdef HAVE_STREAM_CAPTURE
        && (!m->capture || !m->capture->closing())
#endif
        ;
}
uint64_t StreamPublishEngine::epoch() const { std::lock_guard<std::mutex> guard(m->lock); return m->stats.epoch; }
QString StreamPublishEngine::group() const { return m->group; }
stream_speech_activity StreamPublishEngine::speechActivity(const QString& group, uint64_t generation, uint64_t now) const {
    if (!running() || m->group != group || epoch() != generation) return {};
    return m->speech.snapshot(now);
}
StreamPublishConfig StreamPublishEngine::config() const { std::lock_guard<std::mutex> guard(m->lock); return m->wanted; }
uint64_t StreamPublishEngine::videoBitrate() const { return active() ? m->videoBitrate : 0; }
double StreamPublishEngine::videoEncoderInputFps() const { return active() ? m->videoInputRate.fps(monotonicUs()) : 0; }
int64_t StreamPublishEngine::cameraAssemblyUs() const {
    const std::lock_guard<std::mutex> guard(m->lock);
    const auto& sample = m->cameraAssembly;
    return m->running && sample.at && sample.generation == m->generation && stream_latency_now() - sample.at < 1000000
        ? int64_t(sample.us) : -1;
}
int StreamPublishEngine::videoMaxQp() const { return active() ? m->videoMaxQp.load() : -1; }
StreamVideoDropCounts StreamPublishEngine::videoDropCounts() const {
    std::lock_guard<std::mutex> guard(m->lock);
    return m->videoDropCounts();
}
bool StreamPublishEngine::videoRateWarning() const { return running() && m->videoHealth.warning; }
QVariant StreamPublishEngine::previewFrame() const {
#ifdef HAVE_STREAM_CAPTURE
    std::lock_guard<std::mutex> guard(m->lock); return m->previewFrame.isNull() ? QVariant() : QVariant::fromValue(m->previewFrame);
#else
    return {};
#endif
}
std::array<unsigned, 2> StreamPublishEngine::takeAudioPeaks() {
    const auto peak = m->audioPeaks.exchange(0, std::memory_order_relaxed);
    return {peak >> 16, peak & 0xffffu};
}
void StreamPublishEngine::setMicVadSettings(StreamMicVadSettings s) {
    if (unsigned(s.mode) > unsigned(StreamGateMode::Levels)) {
        DEBUG_WARN(DEBUG_CATEGORY_VAD, "stream mic gate invalid mode=%d", int(s.mode)); s.mode = StreamGateMode::Off;
    }
    if (s.attenuationDb < 0 || s.attenuationDb > StreamMicVad::MaxDb || s.startPercent < 1 || s.startPercent > 99 ||
        s.holdPercent < 1 || s.holdPercent > s.startPercent) {
        DEBUG_WARN(DEBUG_CATEGORY_VAD, "stream microphone VAD settings out of range db=%d start=%d hold=%d",
                   s.attenuationDb, s.startPercent, s.holdPercent);
        s.attenuationDb = std::clamp(s.attenuationDb, 0, StreamMicVad::MaxDb);
        s.startPercent = std::clamp(s.startPercent, 1, 99); s.holdPercent = std::clamp(s.holdPercent, 1, s.startPercent);
    }
    using Vad = StreamMicVadSettings;
    if (s.levelsReleaseHoldDs < 0 || s.levelsReleaseHoldDs > Vad::MaxLevelsReleaseHoldDs) {
        DEBUG_WARN(DEBUG_CATEGORY_VAD, "stream microphone levels hold out of range hold_ds=%d max_ds=%d", s.levelsReleaseHoldDs,
                   Vad::MaxLevelsReleaseHoldDs);
        s.levelsReleaseHoldDs = std::clamp(s.levelsReleaseHoldDs, 0, Vad::MaxLevelsReleaseHoldDs);
    }
    const auto validLevelsTime = [](int ms, int max) { return ms >= Vad::LevelsTimeStepMs && ms <= max && ms % Vad::LevelsTimeStepMs == 0; };
    if (!validLevelsTime(s.levelsOpenMs, Vad::MaxLevelsOpenMs)) {
        DEBUG_WARN(DEBUG_CATEGORY_VAD, "stream microphone levels opening invalid opening_ms=%d default_ms=%d",
                   s.levelsOpenMs, Vad::DefaultLevelsOpenMs);
        s.levelsOpenMs = Vad::DefaultLevelsOpenMs;
    }
    if (!validLevelsTime(s.levelsPartialCloseMs, Vad::MaxLevelsPartialCloseMs)) {
        DEBUG_WARN(DEBUG_CATEGORY_VAD, "stream microphone levels partial closing invalid close_ms=%d default_ms=%d",
                   s.levelsPartialCloseMs, Vad::DefaultLevelsPartialCloseMs);
        s.levelsPartialCloseMs = Vad::DefaultLevelsPartialCloseMs;
    }
    const auto value = Impl::packVad(s), previous = m->vadSettings.exchange(value, std::memory_order_relaxed);
    if ((previous ^ value) & 192) {
        updateMicDelivery();
        m->liveVadReading.clear(); m->previewVadReading.clear();
        SoundManager::instance()->publishStreamPreviewVad(false);
    }
    if (previous != value)
        DEBUG_INFO(DEBUG_CATEGORY_VAD, "stream mic gate mode=%d attenuation_db=%d silero_start/hold=%d/%d levels_db=10,-5 "
                   "levels_hold_ms=%d levels_open_ms=%d levels_partial_close_ms=%d levels_full_close_frames=%u",
                   int(s.mode), s.attenuationDb, s.startPercent, s.holdPercent, s.levelsReleaseHoldDs * 100,
                   s.levelsOpenMs, s.levelsPartialCloseMs, s.levelsFullCloseFrames());
}
StreamMicVadSettings StreamPublishEngine::micVadSettings() const {
    const auto value = m->vadSettings.load(std::memory_order_relaxed);
    constexpr int step = StreamMicVadSettings::LevelsTimeStepMs;
    return {StreamGateMode((value >> 6) & 3), int(value & 63), int((value >> 8) & 127), int((value >> 15) & 127),
            int((value >> 22) & 31), (int((value >> 27) & 3) + 1) * step, (int(value >> 29) + 1) * step};
}
int StreamPublishEngine::micVadSetting() const { const auto s = micVadSettings(); return s.mode != StreamGateMode::Off ? s.attenuationDb : -1; }
StreamVadState StreamPublishEngine::micVadState() const {
    const bool live = active();
    if (live && m->micActive && m->muted) return StreamVadState::Muted;
    const auto at = live ? m->liveVadAt.load() : m->previewVadAt.load();
    if (!at || monotonicUs() - at > 300000 || (live && !m->micActive)) return StreamVadState::Unavailable;
    if (micVadSetting() < 0) return StreamVadState::Off;
    return live ? m->liveVad.load() : m->previewVad.load();
}
std::optional<StreamVadReading> StreamPublishEngine::micVadReading() const {
    if (micVadSettings().mode != StreamGateMode::Silero) return std::nullopt;
    const auto now = monotonicUs();
    if (!active()) return m->previewVadReading.get(now);
    if (!running() || !m->micActive || m->muted) return std::nullopt;
    return m->liveVadReading.get(now, m->firstUnmutedUs.load());
}
std::optional<StreamAecBandReading> StreamPublishEngine::aecBandReading() const {
    const auto now = monotonicUs();
    if (!active()) return m->aecBand.get(now, false);
    if (!running() || !m->micActive || m->muted) return std::nullopt;
    return m->aecBand.get(now, true, m->firstUnmutedUs.load());
}

void StreamPublishEngine::resetAecNoiseFloor() {
    m->aecBand.resetAt.store(monotonicUs(), std::memory_order_release);
    if (micVadSettings().mode == StreamGateMode::Levels) SoundManager::instance()->publishStreamPreviewVad(false);
    DEBUG_INFO(DEBUG_CATEGORY_AEC, "stream band noise floor reset by user");
}

void StreamPublishEngine::setMicPreview(bool enabled, bool ultra) {
    if (enabled && ultra != m->micPreviewUltra) {
        if (m_micWait != MicWait::Start) closeMicPreview();
        m->micPreviewUltra = ultra;
        m->micPreviewRetryAt = 0;
    }
    if (enabled != m->micPreviewWanted) m->micPreviewRetryAt = 0;
    m->micPreviewWanted = enabled;
    updateMicPreview();
}

void StreamPublishEngine::closeMicPreview(bool wait) {
    if (m_previewCapture.subscribed()) {
        m_previewCapture.closeAsync();
        SoundManager::instance()->publishStreamPreviewVad(false);
        m->previewVadAt = 0; m->previewVadReading.clear(); m->audioPeaks = 0;
        DEBUG_INFO(DEBUG_CATEGORY_VAD, "stream microphone preview stopped");
    }
    if (wait) m_previewCapture.close();
    if (!m_previewCapture.subscribed()) m->previewDetector.reset();
    if (!m_previewCapture.closing()) m_previewLease.release();
}

void StreamPublishEngine::updateMicPreview() {
    if (m_micWait == MicWait::Start) return; // До передачи подписки эфиру превью ещё удерживает Session.
    if (!m->micPreviewWanted || m->destroying || !supported() || active() || AudioCaptureLease::phoneReserved.load()) {
        closeMicPreview(); return;
    }
    if (m_previewCapture.closing()) return;
    if (m_previewCapture.subscribed()) { m_previewCapture.recover(); return; }
    const auto now = monotonicUs();
    if (now < m->micPreviewRetryAt) return;
    m->micPreviewRetryAt = now + 2000000;
    if (!m_previewLease.acquire()) return;
    m->previewDetector.emplace(0, "preview");
    const bool ready = m_previewCapture.open(m_captureId, AudioCapture::Role::StreamPreview, 2, 0,
        [this](int channels, int) {
            resetMicVad(m->previewGate, "preview", "capture ready");
            m->previewVadAt = 0; m->previewVadReading.clear();
            m->aecBand.detach();
            m->previewDetector->reset(); m->previewAnalyzing = false;
            DEBUG_INFO(DEBUG_CATEGORY_VAD, "stream microphone preview prepared channels=%d", channels);
            return true;
        }, [this] {
            resetMicVad(m->previewGate, "preview", "capture stopped");
            m->previewVadAt = 0; m->previewVadReading.clear(); m->aecBand.detach();
            SoundManager::instance()->publishStreamPreviewVad(false);
        }, [this](const AudioCapture::Frame& frame) {
            const auto levelGate = m->aecBand.update(frame, false);
            auto& detector = *m->previewDetector;
            if (!frame.pcm || frame.missing || !frame.frames) {
                if (m->previewAnalyzing) detector.reset();
                resetMicVad(m->previewGate, "preview", "missing PCM");
                m->previewAnalyzing = false; m->previewVadAt = 0; m->previewVadReading.clear();
                SoundManager::instance()->publishStreamPreviewVad(false); return;
            }
            if (frame.gapBefore) { resetMicVad(m->previewGate, "preview", "PCM discontinuity"); detector.reset(); }
            const auto settings = micVadSettings();
            const bool useSilero = settings.mode == StreamGateMode::Silero;
            if (useSilero) detector.submit(frame.pcm, frame.frames, frame.channels);
            else if (m->previewAnalyzing) detector.reset();
            m->previewAnalyzing = useSilero;
            const auto reading = useSilero ? detector.reading(settings.startPercent, settings.holdPercent) : std::nullopt;
            const auto speech = settings.mode == StreamGateMode::Levels ? levelGate : reading ? std::optional<bool>(reading->speech) : std::nullopt;
            unsigned peaks[2]{};
            for (unsigned i = 0; i < frame.frames; ++i) {
                const double gain = stepMicVad(m->previewGate, settings, speech, "preview");
                for (int ch = 0; ch < frame.channels; ++ch) {
                    const unsigned sample = i * frame.channels + ch;
                    peaks[ch] = std::max(peaks[ch], unsigned(std::abs(int(StreamMicVad::scale(frame.pcm[sample], gain)))));
                }
            }
            SoundManager::instance()->publishStreamPreviewVad(speech.value_or(false) && micVadSettings().mode == settings.mode);
            m->mergeAudioPeaks(peaks[0], frame.channels == 1 ? peaks[0] : peaks[1]);
            const auto now = monotonicUs();
            m->previewVad = m->previewGate.state(); m->previewVadAt = now; m->previewVadReading.set(reading, now);
        }, m->micPreviewUltra);
    if (!ready && !m_previewCapture.awaitingDecision()) {
        DEBUG_WARN(DEBUG_CATEGORY_VAD, "stream microphone preview not ready input=%s subscribed=%d", qPrintable(m_captureId), m_previewCapture.subscribed());
        if (!m_previewCapture.subscribed()) closeMicPreview();
    }
}
QList<int> StreamPublishEngine::codecs() const { std::lock_guard<std::mutex> guard(m->lock); return m->codecs; }
QList<int> StreamPublishEngine::stripedCodecs() {
    QList<int> result;
    if (!supported()) return result;
    for (int codec : {STREAM_MEDIA_H264, STREAM_MEDIA_H265, STREAM_MEDIA_VP9, STREAM_MEDIA_AV1}) {
        if (LiveVideoEncoder::hasEncoder(stripedSoftwareEncoder(codec))
            || !LiveVideoEncoder::registeredEncoders(codec, LiveVideoEncoder::Backend::HardwareOnly).isEmpty()) result.append(codec);
    }
    return result;
}
bool StreamPublishEngine::cursorSupported(const StreamVideoSource& source) {
#ifdef UTUN_STREAM_PORTAL
    if (source.kind == StreamVideoSource::Screen && source.id == "portal") return true;
#endif
#ifdef UTUN_STREAM_X11_CURSOR
    return source.kind == StreamVideoSource::Screen && source.id != "portal" && QGuiApplication::platformName() == "xcb";
#elif defined(UTUN_STREAM_WIN_CURSOR)
    return source.kind == StreamVideoSource::Screen && QGuiApplication::platformName() == "windows";
#else
    Q_UNUSED(source); return false;
#endif
}
bool StreamPublishEngine::muted() const { return m->muted.load(); }
StreamAudioInput StreamPublishEngine::selectedAudioInput() const {
    return m_micWait == MicWait::Enable || m_micWait == MicWait::Close ? AudioInput::Microphone : config().audioInput;
}
StreamRtlaInput& StreamPublishEngine::rtlaInput() { return *m_rtla; }
bool StreamPublishEngine::setRtlaEnabled(bool enabled) {
    const auto previous = config();
    if (previous.rtlaEnabled == enabled) return true;
    if ((active() && !running()) || AudioCaptureLease::phoneReserved.load()) {
        DEBUG_WARN(DEBUG_CATEGORY_STREAM, "desktop RTLA switch refused id=%llu running=%d phone_reserved=%d",
            (unsigned long long)m->id, running(), int(AudioCaptureLease::phoneReserved.load()));
        return false;
    }
    if (enabled && running() && m->ultraAudio && !streamLc3Available()) {
        DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "desktop enabling RTLA requires LC3plus");
        emit errorOccurred(text("LC3plus is required for low latency audio.")); return false;
    }
    { const std::lock_guard<std::mutex> guard(m->lock); m->wanted.rtlaEnabled = enabled; }
    if (!running()) { updateRtla(); return true; }
    return updateAudio(previous);
}
bool StreamPublishEngine::setRtlaMuteWithMic(bool enabled) {
    const auto previous = config();
    if (previous.rtlaMuteWithMic == enabled) return true;
    if (active() && !running()) {
        DEBUG_WARN(DEBUG_CATEGORY_STREAM, "desktop RTLA mute scope refused during publication transition id=%llu", (unsigned long long)m->id);
        return false;
    }
    { const std::lock_guard<std::mutex> guard(m->lock); m->wanted.rtlaMuteWithMic = enabled; }
    DEBUG_INFO(DEBUG_CATEGORY_STREAM, "desktop RTLA mute scope id=%llu mute_rtla=%d", (unsigned long long)m->id, enabled);
    return !running() || updateAudio(previous);
}
void StreamPublishEngine::setRtlaPreview(bool enabled) {
    if (m_rtlaPreview == enabled) return;
    m_rtlaPreview = enabled; updateRtla();
}
void StreamPublishEngine::updateRtla() {
    auto mode = RtlaMode::Off;
    if (m->wanted.rtlaEnabled && !m->destroying && !AudioCaptureLease::phoneReserved.load()) {
        if (m->running) mode = m->wanted.hasLocalAudio() ? RtlaMode::Mix : RtlaMode::Network;
        else if (m_rtlaPreview) mode = RtlaMode::Preview;
    }
    auto route = m->rtlaRoute.load();
    if ((route & RtlaModeMask) == unsigned(mode)) return;
    route = ((route & ~RtlaModeMask) + RtlaModeMask + 1) | unsigned(mode);
    m->rtlaRoute.store(route);
    m_rtla->setMode(mode, route);
    DEBUG_INFO(DEBUG_CATEGORY_STREAM, "desktop RTLA route id=%llu mode=%s enabled=%d route=%llu",
        (unsigned long long)m->id, rtlaModeName(mode), m->wanted.rtlaEnabled, (unsigned long long)route);
}
void StreamPublishEngine::setMuted(bool muted) {
    const auto audio = config();
    if (!m->running || !audio.hasAudio()) {
        DEBUG_WARN(DEBUG_CATEGORY_STREAM, "desktop stream mute without active audio"); return;
    }
    if (!muted && m->muted.load()) m->firstUnmutedUs = monotonicUs();
    const bool previous = m->muted.exchange(muted);
    const bool sends = audio.sendsAudio(muted);
    if (audio.sendsAudio(previous) != sends && !gui_stream_publish_audio(m->id, sends)) {
        m->muted = previous; publicationFailed(m->id, text("Could not change stream audio")); return;
    }
    if (muted) {
        const std::lock_guard admission(m->audioAdmission);
        m->speech.cursor(stream_latency_now(), false);
        stream_playback_audio_source_vad(0, stream_latency_now());
    }
    DEBUG_INFO(DEBUG_CATEGORY_STREAM, "desktop stream audio id=%llu mute_mic=%d mute_rtla=%d sends_audio=%d",
        (unsigned long long)m->id, muted, muted && audio.rtlaMuteWithMic, sends);
    emit configurationChanged();
}

bool StreamPublishEngine::setAudioInput(AudioInput input) {
    if (!m->running) { DEBUG_WARN(DEBUG_CATEGORY_STREAM, "desktop audio selection without a running stream"); return false; }
    const auto previous = config();
    if (previous.source.kind == StreamVideoSource::Obs || input == AudioInput::Obs || switchingSource()) {
        DEBUG_WARN(DEBUG_CATEGORY_STREAM, "desktop audio selection refused during linked OBS capture or transition"); return false;
    }
    const bool pending = m_micWait == MicWait::Enable || m_micWait == MicWait::Close;
    if ((!pending && input == previous.audioInput) || (pending && input == AudioInput::Microphone)) return true;
    if (input != AudioInput::None && m->ultraAudio && !streamLc3Available()) {
        DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "desktop enabling striped audio failed: LC3plus unavailable input=%s", inputName(input));
        emit errorOccurred(text("LC3plus is required for low latency audio.")); return false;
    }
    DEBUG_INFO(DEBUG_CATEGORY_STREAM, "desktop stream audio switch id=%llu from=%s to=%s muted=%d",
        (unsigned long long)m->id, inputName(previous.audioInput), inputName(input), int(m->muted.load()));
    m_micWait = MicWait::None;
    if (input == AudioInput::None) {
        closeMicPreview();
        m->micActive = false;
        m_capture.closeAsync(); ++m->micRoute; m->lastAudioAt = 0;
        { const std::lock_guard<std::mutex> guard(m->lock); m->wanted.audioInput = AudioInput::None; }
        const bool changed = updateAudio(previous);
        if (!m_capture.closing()) m_microphone.release();
        return changed;
    }
    if (m_capture.closing() || m_previewCapture.closing()) {
        m_micWait = MicWait::Close;
        DEBUG_DEBUG(DEBUG_CATEGORY_STREAM, "desktop waiting for previous microphone close id=%llu", (unsigned long long)m->id);
        return true;
    }
    return openLiveMicrophone();
}

bool StreamPublishEngine::openLiveMicrophone() {
    m_capture.close(); // Предыдущий close либо отсутствует, либо уже отпустил Session.
    if (!m_microphone.acquire()) {
        DEBUG_WARN(DEBUG_CATEGORY_STREAM, "desktop enabling audio blocked: microphone owned by another operation");
        emit errorOccurred(text("The microphone is used by another operation")); emit configurationChanged(); return false;
    }
    if (!openMicrophone([this](bool ready) {
        m_micWait = MicWait::None;
        if (ready) applyAudioInput(AudioInput::Microphone); else audioEnableFailed();
    })) {
        if (m_capture.awaitingDecision()) { m_micWait = MicWait::Enable; return true; }
        audioEnableFailed(); return false;
    }
    return applyAudioInput(AudioInput::Microphone);
}

void StreamPublishEngine::audioEnableFailed() {
    DEBUG_WARN(DEBUG_CATEGORY_STREAM, "desktop enabling microphone failed input=%s", qPrintable(m_captureId));
    m_capture.closeAsync();
    if (!m_capture.closing()) m_microphone.release();
    emit errorOccurred(text("Could not start the microphone. Select another microphone or disable stream audio."));
    emit configurationChanged();
}

bool StreamPublishEngine::applyAudioInput(AudioInput input) {
    const auto previous = config();
    m->microphoneStarted = monotonicUs();
    { const std::lock_guard<std::mutex> guard(m->lock); m->wanted.audioInput = input; }
    if (updateAudio(previous)) return true;
    m_capture.closeAsync();
    if (!m_capture.closing()) m_microphone.release();
    return false;
}

bool StreamPublishEngine::updateAudio(const StreamPublishConfig& previous) {
    const auto current = config();
    updateRtla();
    m->micActive = current.audioInput == AudioInput::Microphone;
    if (!previous.hasAudio() && current.hasAudio()) {
        try { m->audioThread = std::thread(&StreamPublishEngine::audioLoop, this); }
        catch (const std::system_error& error) {
            DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "desktop audio worker start failed input=%s rtla=%d: %s",
                inputName(current.audioInput), current.rtlaEnabled, error.what());
            m->micActive = previous.audioInput == AudioInput::Microphone;
            {
                const std::lock_guard<std::mutex> guard(m->lock);
                m->wanted.audioInput = previous.audioInput; m->wanted.rtlaEnabled = previous.rtlaEnabled;
            }
            updateRtla(); emit errorOccurred(QString::fromUtf8(error.what())); emit configurationChanged(); return false;
        }
    }
    m->wake.notify_all(); m->notifyAudio();
    if (!current.hasAudio() && m->audioThread.joinable()) m->audioThread.join();
    const bool isMuted = muted(), sends = current.sendsAudio(isMuted);
    if (previous.sendsAudio(isMuted) != sends && !gui_stream_publish_audio(m->id, sends)) {
        publicationFailed(m->id, text("Could not change stream audio")); return false;
    }
    DEBUG_INFO(DEBUG_CATEGORY_STREAM, "desktop audio selection id=%llu input=%s rtla=%d mute_mic=%d mute_rtla=%d sends_audio=%d",
        (unsigned long long)m->id, inputName(current.audioInput), current.rtlaEnabled, isMuted, isMuted && current.rtlaMuteWithMic, sends);
    emit configurationChanged(); return true;
}

QList<StreamVideoSource> StreamPublishEngine::sources() const {
#ifdef HAVE_STREAM_CAPTURE
    return m->sources;
#else
    return {};
#endif
}
bool StreamPublishEngine::obsAvailable() const {
#ifdef HAVE_STREAM_OBS
    return m->obs->available();
#else
    return false;
#endif
}

StreamObsTelemetry StreamPublishEngine::obsTelemetry() const {
#ifdef HAVE_STREAM_OBS
    const std::lock_guard<std::mutex> guard(m->lock);
    auto stats = m->obsStats; stats.frames = m->obsVideo.size();
    if (!m->obsVideo.empty()) stats.waitUs = std::max<int64_t>(0, monotonicUs() - m->obsVideo.front().received);
    return stats;
#else
    return {};
#endif
}
bool StreamPublishEngine::switchingSource() const {
#ifdef HAVE_STREAM_OBS
    const std::lock_guard<std::mutex> guard(m->lock); return m->pending.has_value();
#else
    return false;
#endif
}
void StreamPublishEngine::refreshSources() {
#ifdef HAVE_STREAM_CAPTURE
    m->capture->refresh();
#endif
}

bool StreamPublishEngine::cameraControlsAvailable(const QByteArray& device) const {
#ifdef HAVE_STREAM_CAPTURE
    return !m->destroying && (!active() || running()) && !switchingSource() && m->sourceConfig
        && m->sourceConfig->kind == VideoCaptureKind::Camera && m->sourceConfig->device == device && m->capture->cameraControlsAvailable(device);
#else
    Q_UNUSED(device);
    return false;
#endif
}

quint64 StreamPublishEngine::requestCameraControls(const QByteArray& device, quint32 control, qint32 value) {
#ifdef HAVE_STREAM_CAPTURE
    if (cameraControlsAvailable(device)) return m->capture->requestCameraControls(device, control, value);
    DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "desktop stream camera controls unavailable device=%s control=0x%x", device.constData(), control);
#else
    Q_UNUSED(device); Q_UNUSED(control); Q_UNUSED(value);
#endif
    return 0;
}

#ifdef CHATGUI_POSE
QByteArray StreamPublishEngine::cameraDevice() const {
    return m->sourceConfig && m->sourceConfig->kind == VideoCaptureKind::Camera ? m->sourceConfig->device : QByteArray();
}

StreamVideoMode StreamPublishEngine::cameraMode() const {
    if (cameraDevice().isEmpty()) return {};
    const auto& config = *m->sourceConfig;
    return {QSize(config.width, config.height), config.fps};
}

void StreamPublishEngine::setAnalysisPreview(bool enabled) {
    if (m->analysisPreview == enabled) return;
    m->analysisPreview = enabled;
    DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "desktop shared camera pose preview=%d", enabled);
#ifdef HAVE_USB_GPU_VIDEO
    std::lock_guard guard(m->lock);
    if (m->usbMedia) m->usbMedia->setPreview(enabled || m->previewEnabled);
#endif
}
#endif

void StreamPublishEngine::setPreview(bool enabled, const StreamPublishConfig& config) {
    if (AudioCaptureLease::phoneReserved.load()) enabled = false;
#ifdef HAVE_STREAM_OBS
    const bool obs = enabled && config.source.kind == StreamVideoSource::Obs && !m->destroying;
    if (m->obsPreviewEnabled != obs) {
        m->obsPreviewEnabled = obs; m->obsPreviewFailed = false;
        DEBUG_INFO(DEBUG_CATEGORY_STREAM, "OBS preview wanted=%d publication=%d", obs, active());
    }
    if (!obs && !m->running && m->obsSession) closeSource();
#endif
#ifdef HAVE_STREAM_CAPTURE
    enabled = enabled && config.source.kind == StreamVideoSource::Camera && !config.source.id.isEmpty() && !m->destroying;
    if (m->previewEnabled != enabled) DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "desktop local preview enabled=%d publication=%d source=%s",
        enabled, active(), qPrintable(config.source.name));
    m->previewEnabled = enabled;
#ifdef HAVE_USB_GPU_VIDEO
    { std::lock_guard guard(m->lock); if (m->usbMedia) m->usbMedia->setPreview(enabled || m->analysisPreview); }
#endif
    if (enabled) m->previewConfig = config;
    if (!enabled && !m->running && m->sourceConfig) closeSource();
    updatePreviewSource();
#else
    Q_UNUSED(enabled); Q_UNUSED(config);
#endif
}

void StreamPublishEngine::updatePreviewSource() {
#ifdef HAVE_STREAM_CAPTURE
    if (active() || m->destroying) return;
#ifdef HAVE_STREAM_OBS
    if (m->obsPreviewEnabled) {
        if (m->sourceConfig) closeSource();
        if (!m->obsSession && !m->obsPreviewFailed && obsAvailable() && !openObsInput(false)) {
            m->obsPreviewFailed = true; emit errorOccurred(text("Could not start OBS capture."));
        }
        return;
    }
#endif
    if (m->previewEnabled) openSource(m->previewConfig);
    else if (m->sourceConfig) closeSource();
#endif
}

/* Команда не обращается к Qt capture: создание/замена backend происходит в отдельном процессе. */
bool StreamPublishEngine::openSource(const StreamPublishConfig& config) {
#ifdef HAVE_STREAM_OBS
    if (config.source.kind == StreamVideoSource::Obs) {
        if (!openObsInput(true)) return false;
        if (!switchingSource()) m->obsAudioRoute = m->obsSession;
        return true;
    }
#endif
    return openNativeSource(config, false);
}

#ifdef HAVE_STREAM_OBS
bool StreamPublishEngine::openObsInput(bool publishing) {
    m->obs->setAudioRequired(publishing);
    if (publishing && !m->obsAudioRoute) {
        m->obsPcmUsed = 0; m->obsPcmSequence = 0; m->obsPcmExpected = 0;
        const std::lock_guard<std::mutex> guard(m->lock); m->obsPcmReady = false; m->clearObsSync();
    }
    if (!m->obsSession) {
        m->obsPreviewAt = 0;
        m->obsSession = m->obs->start();
    }
    if (m->obsSession) DEBUG_INFO(DEBUG_CATEGORY_STREAM, "OBS input session=%llu mode=%s",
        (unsigned long long)m->obsSession, publishing ? "publish" : "preview");
    return m->obsSession != 0;
}
#endif

bool StreamPublishEngine::openNativeSource(const StreamPublishConfig& config, bool stage) {
#ifdef HAVE_STREAM_CAPTURE
    if (config.source.kind == StreamVideoSource::Obs) return false;
    VideoCaptureConfig source{true, config.source.id, config.video.width, config.video.height, config.inputFps(),
        static_cast<VideoCaptureKind>(config.source.kind), config.showCursor && cursorSupported(config.source)};
    if (config.source.kind == StreamVideoSource::Camera) source.outputFps = config.video.fps;
    if (VideoCaptureProtocol::directUsb(source.device)) source.usbFpsPriority = config.usbFpsPriority;
    if (m->running && config.stripes && VideoCaptureProtocol::directUsb(source.device)) {
        const auto format = outputFormat(config, 1);
        source.stripes = format.stripes;
        std::copy_n(format.stripe_y, source.stripeY.size(), source.stripeY.begin());
    }
    if (m->capture->closing()) {
        DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "desktop capture deferred until process exit publication=%d source=%s", active(), qPrintable(config.source.name));
        return true;
    }
#ifdef HAVE_USB_GPU_VIDEO
    if (m->running && VideoCaptureProtocol::directUsb(source.device) && config.usbHardwareJpeg) {
        std::shared_ptr<UsbPublishLink> channel;
        uint64_t mediaGeneration;
        {
            std::lock_guard guard(m->lock); mediaGeneration = m->generation;
#ifdef HAVE_STREAM_OBS
            if (stage && m->pending) mediaGeneration = m->pending->ticket;
#endif
            if (m->mediaGeneration == mediaGeneration) channel = m->usbMedia;
        }
        if (!channel) {
            channel = std::make_shared<UsbPublishLink>();
            if (!channel->create(config.video, m->origin, config.adaptiveQp, m->previewEnabled || m->analysisPreview)) channel.reset();
        }
        if (channel && (channel->state() != UsbPublishLink::Fallback || (m->sourceConfig && m->sourceConfig->mediaLink == channel->name())))
            source.mediaLink = channel->name();
        { std::lock_guard guard(m->lock); m->usbMedia = std::move(channel); m->mediaGeneration = mediaGeneration; m->usbStartup = UsbStartup::Idle; }
        m->wake.notify_all();
    } else {
        if (m->running && VideoCaptureProtocol::directUsb(source.device))
            DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "USB JPEG software decoding selected, video encoder will be probed separately");
        std::lock_guard guard(m->lock); m->usbMedia.reset(); m->usbStartup = UsbStartup::Idle;
    }
#endif
    if (m->sourceConfig && *m->sourceConfig == source) return true;
    const bool retain = m->sourceConfig && VideoCaptureProtocol::directUsb(source.device) && m->sourceConfig->sameCameraMode(source);
    if (!stage) {
        std::lock_guard<std::mutex> guard(m->lock);
        ++m->sourceGeneration; m->frame = {}; m->latestImage = {}; m->cameraQueue.reset();
        if (!retain) m->previewFrame = {};
        m->framePts = -1; m->capturedFrames = m->convertedCaptureFrames = 0;
        m->captureReportRaw = 0; m->captureReport = 0;
    } else ++m->sourceGeneration;
    if (!stage && !retain) emit previewVideoChanged(QVariant());
    m->sourceConfig = source; m->capture->configure(source);
    DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "desktop capture requested id=%llu source_generation=%llu kind=%d source=%s",
        (unsigned long long)m->id, (unsigned long long)m->sourceGeneration, config.source.kind, qPrintable(config.source.name));
    return true;
#else
    Q_UNUSED(config); Q_UNUSED(stage); return false;
#endif
}

/* Только CPU-данные GUI. Аппаратное закрытие имеет независимое владение и deadline у supervisor. */
void StreamPublishEngine::closeSource() {
    m->audioPeaks.store(0, std::memory_order_relaxed);
#ifdef HAVE_STREAM_OBS
    m->obsAudioRoute = 0; m->obsSession = 0; m->obs->stop();
#endif
#ifdef HAVE_STREAM_CAPTURE
    m->sourceConfig.reset();
    {
        std::lock_guard<std::mutex> guard(m->lock);
        ++m->sourceGeneration; m->frame = {}; m->latestImage = {}; m->previewFrame = {}; m->framePts = -1; m->cameraQueue.reset();
#ifdef HAVE_USB_GPU_VIDEO
        m->usbMedia.reset(); m->usbStartup = UsbStartup::Idle;
#endif
#ifdef HAVE_STREAM_OBS
        m->clearObsSync();
#endif
    }
    if (m->capture) m->capture->stop();
    emit previewVideoChanged(QVariant());
#endif
}

#ifdef HAVE_STREAM_OBS
bool StreamPublishEngine::stageObsSwitch(const StreamPublishConfig& target) {
    const bool toObs = target.source.kind == StreamVideoSource::Obs;
    if (toObs && !obsAvailable()) {
        DEBUG_WARN(DEBUG_CATEGORY_STREAM, "OBS source switch refused: plugin is disconnected");
        emit errorOccurred(text("The OBS plugin is not connected.")); return false;
    }
    uint64_t ticket = 0;
    {
        const std::lock_guard<std::mutex> guard(m->lock);
        if (!m->pending && m->hasGood && m->confirmedGeneration == m->generation && m_micWait == MicWait::None) {
            ticket = ++m->nextTicket;
            m->pending.emplace(); m->pending->config = target; m->pending->ticket = ticket; m->pending->started = monotonicUs();
        }
    }
    if (!ticket) {
        DEBUG_WARN(DEBUG_CATEGORY_STREAM, "linked source switch refused while another change is pending");
        emit errorOccurred(text("Wait for the current source to be ready.")); return false;
    }
    DEBUG_INFO(DEBUG_CATEGORY_STREAM, "linked source preparing ticket=%llu target=%s audio=%s",
        (unsigned long long)ticket, qPrintable(target.source.name), inputName(target.audioInput));
    if (!(toObs ? openSource(target) : openNativeSource(target, true))) {
        cancelObsSwitch(ticket, toObs ? text("Could not start OBS capture.") : text("Could not open the selected capture device.")); return false;
    }
    if (target.audioInput == AudioInput::Microphone) stageSwitchMicrophone(ticket);
    if (!switchingSource()) return false;
    emit configurationChanged();
    emit stateChanged(target.source.id == "portal" ? text("Select a screen in the system dialog") : text("Preparing the new stream source…"));
    m->wake.notify_all(); return true;
}

void StreamPublishEngine::stageSwitchMicrophone(uint64_t ticket) {
    {
        const std::lock_guard<std::mutex> guard(m->lock);
        if (!m->pending || m->pending->ticket != ticket) return;
        m->pending->waitingMicClose = m_capture.closing();
        if (m->pending->waitingMicClose) return;
    }
    m_microphone.release();
    if (!m_microphone.acquire()) { cancelObsSwitch(ticket, text("The microphone is used by another operation.")); return; }
    m->warmMicReady = false; m->warmMic = true;
    if (!openMicrophone([this, ticket](bool ready) {
        if (!ready) cancelObsSwitch(ticket, text("Microphone capture was not started."));
    }) && !m_capture.awaitingDecision()) cancelObsSwitch(ticket, text("Microphone capture was not started."));
}

void StreamPublishEngine::cancelObsSwitch(uint64_t ticket, const QString& error) {
    bool toObs;
    {
        const std::lock_guard<std::mutex> guard(m->lock);
        if (!m->pending || m->pending->ticket != ticket) return;
        toObs = m->pending->config.source.kind == StreamVideoSource::Obs;
#ifdef HAVE_USB_GPU_VIDEO
        if (!toObs) m->usbMedia.reset();
#endif
        m->pending.reset();
        if (toObs) m->clearObsSync();
        if (m->softwareRequest == ticket) m->softwareRequest = 0;
        const std::lock_guard<std::mutex> admission(m->audioAdmission); m->holdAudio = false;
    }
    if (toObs) {
        m->obsSession = 0; m->obs->stop();
    } else {
        m->sourceConfig.reset(); ++m->sourceGeneration; m->capture->stop();
        if (m->warmMic.exchange(false)) m_capture.closeAsync();
    }
    DEBUG_WARN(DEBUG_CATEGORY_STREAM, "linked source rollback ticket=%llu target_obs=%d reason=%s",
        (unsigned long long)ticket, toObs, qPrintable(error));
    m->wake.notify_all(); emit errorOccurred(error); emit configurationChanged(); emit stateChanged(text("Live"));
}

void StreamPublishEngine::commitObsSwitch(uint64_t ticket, uint32_t revision, const LiveEncodedFrame& key) {
    StreamPublishConfig previous, target;
    std::deque<Impl::Audio> stagedAudio;
    int result = 0;
    {
        const std::lock_guard<std::mutex> guard(m->lock);
        if (!m->running || !m->pending || m->pending->ticket != ticket) return;
        const std::lock_guard<std::mutex> admission(m->audioAdmission);
        previous = m->wanted; target = m->pending->config;
        target.rtlaEnabled = previous.rtlaEnabled; target.rtlaMuteWithMic = previous.rtlaMuteWithMic;
        const auto format = outputFormat(target, revision);
        const bool toObs = target.source.kind == StreamVideoSource::Obs;
        const auto block = toObs ? m->stagedObsBlock(key.pts, m->pending->obsCut) : 0;
        if (!toObs || block < m->obsStagedAudio.size()) result = gui_stream_publish_feed(m->id, true, key.pts, true, key.data, &format);
        else DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "OBS commit has no PCM for key ticket=%llu pts=%llu", (unsigned long long)ticket,
            (unsigned long long)key.pts);
        if (result == 1) {
            const auto& pending = *m->pending;
            if (toObs) {
                m->obsStagedAudio.erase(m->obsStagedAudio.begin(), m->obsStagedAudio.begin() + block);
                stagedAudio.swap(m->obsStagedAudio);
            } else m->clearObsSync();
            m->frame = m->latestImage = m->previewFrame = pending.image;
            m->cameraQueue.reset();
            m->framePts = key.pts; m->frameCaptured = uint64_t(key.pts + m->origin); m->frameInput = monotonicUs();
            m->frameGeneration = ++m->generation;
#ifdef HAVE_USB_GPU_VIDEO
            if (toObs) m->usbMedia.reset();
            else if (m->usbMedia) m->mediaGeneration = m->generation;
#endif
            m->confirmedGeneration = m->generation; m->good = m->wanted = target;
            m->pending.reset(); m->hasGood = true; m->rollingBack = false; m->committedTicket = ticket;
            m->micActive = false; m->obsAudioRoute = 0; m->audioFloor = stagedAudio.empty() ? key.pts : stagedAudio.front().pts;
        }
    }
    if (result != 1) { cancelObsSwitch(ticket, text("Could not publish the new source's key frame.")); return; }

    const bool toObs = target.source.kind == StreamVideoSource::Obs;
    if (toObs) {
        m->sourceConfig.reset(); ++m->sourceGeneration; m->capture->stop();
        m_capture.closeAsync(); ++m->micRoute;
    } else {
        m->obsSession = 0; m->obs->stop(); m->warmMic = false;
    }
    if (!updateAudio(previous)) {
        publicationFailed(m->id, text("Could not enable audio for the new source.")); return;
    }
    {
        const std::lock_guard<std::mutex> admission(m->audioAdmission);
        if (toObs) {
            m->obsAudioRoute = m->obsSession;
            for (auto& record : stagedAudio) {
                record.created = monotonicUs();
                if (!m->audio.push(record)) ++m->audioDropped;
            }
        }
        m->holdAudio = false;
    }
    if (target.hasLocalAudio()) emit audioChannelsChanged(toObs ? 2 : m->warmMicChannels);
    emit previewVideoChanged(previewFrame());
    DEBUG_INFO(DEBUG_CATEGORY_STREAM, "linked source committed ticket=%llu target=%s revision=%u pts=%llu audio=%s rtla=%d",
        (unsigned long long)ticket, qPrintable(target.source.name), revision, (unsigned long long)key.pts,
        inputName(target.audioInput), target.rtlaEnabled);
    m->wake.notify_all(); emit stateChanged(text("Live"));
}

void StreamPublishEngine::captureObsAudio(uint64_t session, const QByteArray& pcm, int64_t pts) {
    if (session != m->obsSession || m->destroying) return;
    const auto now = monotonicUs();
    { const std::lock_guard<std::mutex> guard(m->lock); m->obsStats.audioAgeUs = std::max<int64_t>(0, now - pts); }
    if (!m->running) {
        if (m->obsPreviewEnabled) m->addAudioPeaks(pcm.constData(), pcm.size() / 4);
        return;
    }
    if (m->obsPcmExpected && std::abs(pts - m->obsPcmExpected) > 100) {
        DEBUG_WARN(DEBUG_CATEGORY_STREAM, "OBS PCM discontinuity session=%llu pts=%lld expected=%lld",
            (unsigned long long)session, (long long)pts, (long long)m->obsPcmExpected);
        m->obsPcmUsed = 0; ++m->obsPcmSequence;
    }
    constexpr unsigned frames = 480; // PCM порциями по 10 мс для существующего чтения RTLA без дополнительного таймера.
    const unsigned count = pcm.size() / 4;
    for (unsigned offset = 0; offset < count;) {
        if (!m->obsPcmUsed) m->obsPcmFirst = pts + int64_t(offset) * 1000000 / 48000;
        const unsigned take = std::min(frames - m->obsPcmUsed, count - offset);
        std::memcpy(m->obsPcm.data() + 2 * m->obsPcmUsed, pcm.constData() + 4 * offset, 4 * take);
        m->obsPcmUsed += take; offset += take;
        if (m->obsPcmUsed != frames) continue;
        m->obsPcmUsed = 0;
        if (m->obsPcmFirst < m->origin) continue;
        Impl::Audio record;
        record.obs = true; record.route = session; record.sequence = ++m->obsPcmSequence;
        record.frames = frames; record.pts = m->obsPcmFirst - m->origin; record.created = monotonicUs();
        record.firstAge = record.created - m->obsPcmFirst; record.captured = m->obsPcmFirst;
        std::memcpy(record.pcm, m->obsPcm.data(), 4 * frames);
        {
            const std::lock_guard<std::mutex> guard(m->lock);
            if (!m->obsPcmReady) {
                m->obsPcmReady = true;
                DEBUG_INFO(DEBUG_CATEGORY_STREAM, "OBS first PCM session=%llu pts=%lld", (unsigned long long)session, (long long)m->obsPcmFirst);
            }
            if (m->pending && m->pending->config.source.kind == StreamVideoSource::Obs) {
                auto& stage = *m->pending;
                if (record.pts < stage.obsCut) continue;
                if (m->obsStagedAudio.size() == ObsStagedPcm) {
                    if (stage.obsPinned) { ++m->audioDropped; continue; }
                    m->obsStagedAudio.pop_front();
                }
                m->obsStagedAudio.push_back(record); continue;
            }
        }
        if (m->obsAudioRoute != session || !m->videoReady) continue;
        if (!m->audio.push(record)) ++m->audioDropped;
    }
    m->obsPcmExpected = pts + int64_t(count) * 1000000 / 48000;
    m->wake.notify_all();
}
#endif

bool StreamPublishEngine::start(const QString& group, const StreamPublishConfig& requested) {
    if (AudioCaptureLease::phoneReserved.load()) {
        DEBUG_WARN(DEBUG_CATEGORY_STREAM, "publication rejected during phone media ownership"); return false;
    }
    auto config = requested;
    if (!configureCameraRate(config)) { emit errorOccurred(text("Selected camera mode is unavailable")); return false; }
    if (config.source.kind == StreamVideoSource::Obs) {
        if (config.stripes || !obsAvailable()) {
            DEBUG_WARN(DEBUG_CATEGORY_STREAM, "OBS publication refused stripes=%u plugin=%d", config.stripes, obsAvailable());
            emit errorOccurred(config.stripes ? text("OBS is available only in normal latency mode.") : text("The OBS plugin is not connected."));
            return false;
        }
        config.audioInput = AudioInput::Obs;
    } else if (config.audioInput == AudioInput::Obs) config.audioInput = AudioInput::Microphone;
    if (m->destroying) { DEBUG_WARN(DEBUG_CATEGORY_STREAM, "desktop publication start during destruction"); return false; }
    if (active()) { DEBUG_WARN(DEBUG_CATEGORY_STREAM, "desktop publication already active"); emit errorOccurred(text("A stream is already running")); return false; }
    if (!validStripeConfig(config)) {
        DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "desktop invalid striped video size=%dx%d count=%u bitrate=%d",
            config.video.width, config.video.height, config.stripes, config.video.bitrate);
        emit errorOccurred(text("Invalid low latency video settings")); return false;
    }
    if (!supported() || !(config.stripes ? stripedCodecs() : codecs()).contains(config.video.codec)) {
        DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "desktop capture/encoder unavailable codec=%d stripes=%u", config.video.codec, config.stripes);
        emit errorOccurred(text("Video capture or encoder is unavailable")); return false;
    }
    if (config.adaptiveQp && (config.video.maxQp < 0 || config.video.codec > 2)) {
        DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "desktop invalid QP adaptation codec=%d max_qp=%d", config.video.codec, config.video.maxQp);
        emit errorOccurred(text("Select a maximum QP before enabling adaptation")); return false;
    }
    if (config.stripes && config.hasAudio() && !streamLc3Available()) {
        DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "desktop striped publication audio requires LC3plus");
        emit errorOccurred(text("LC3plus is required for low latency audio.")); return false;
    }
    m->liveVadAt = 0; m->liveVadReading.clear();
    m->micPreviewRetryAt = 0;
    if (config.audioInput == AudioInput::Microphone && !m_microphone.acquireFrom(m_previewLease)) {
        DEBUG_WARN(DEBUG_CATEGORY_STREAM, "desktop publication blocked: microphone owned by another operation");
        emit errorOccurred(text("The microphone is used by another operation"));
        if (!config.rtlaEnabled) return false;
        config.audioInput = AudioInput::None;
    }
    if (config.audioInput != AudioInput::Microphone) closeMicPreview();
    { std::lock_guard<std::mutex> guard(m->lock);
      m->wanted = config; m->good = {}; m->hasGood = m->rollingBack = false; m->generation++; m->confirmedGeneration = 0;
      m->firstVideoPts = -1; m->videoReady = false; m->ultraAudio = config.stripes != 0; m->softwareRequest = 0; m->softwareCodec = 0; m->lastAudioAt = 0;
      m->origin = m->started = monotonicUs(); m->stats = {}; }
#ifdef HAVE_STREAM_CAPTURE
    { std::lock_guard<std::mutex> guard(m->lock);
      m->frame = {}; m->latestImage = {}; m->cameraQueue.reset(); m->framePts = -1; m->capturedFrames = m->convertedCaptureFrames = 0; }
#endif
    m->convertedFrames = m->encodedFrames = m->deliveredFrames = m->repeatedFrames = 0;
    m->captureUsbErrors = m->captureDrops = m->obsVideoDrops = m->cameraQueueDrops = 0;
    m->nextCameraQueueWarning = 0;
    m->staleCameraDrops = m->stripeQueueDrops = m->videoFeedRefused = 0; m->videoHealth = {};
    m->encodedBytes = m->lastKeyBytes = 0; m->bitrateBytes = m->videoBitrate = 0; m->bitrateAt = m->origin;
    m->videoMaxQp = config.video.maxQp;
    m->videoInputRate.reset();
    m->videoProgress("starting"); m->captureReport = 0;
    m->captureReportRaw = m->captureReportConverted = m->captureReportEncoded = m->captureReportDelivered = 0;
    m->id = QRandomGenerator::global()->generate64(); if (!m->id) m->id = 1;
    m->group = group; m->audio.reset(); m->audioSequence = 0; m->audioAnchor = m->lastAudioPts = -1; m->muted = config.startMuted; m->firstUnmutedUs = 0;
    m->audioFloor = 0; m->holdAudio = false;
    m->speech.reset();
#ifdef HAVE_STREAM_OBS
    if (config.source.kind != StreamVideoSource::Obs && m->obsSession) closeSource();
#endif
    m->audioPeaks.store(0, std::memory_order_relaxed);
    if (!gui_stream_publish_open(m->id, m->group, outputFormat(config, 1), config.rsLimits)) {
        closeMicPreview();
        m->id = 0; m->group.clear(); m_microphone.release();
        emit errorOccurred(text("Could not start the stream")); emit configurationChanged(); return false;
    }
    m->micActive = config.audioInput == AudioInput::Microphone;
    if (m->micActive) m_micWait = MicWait::Start;
#ifdef HAVE_USB_GPU_VIDEO
    { std::lock_guard guard(m->lock);
      m->usbStartup = VideoCaptureProtocol::directUsb(config.source.id) ? UsbStartup::OpenCapture : UsbStartup::Idle;
      m->usbMedia.reset(); m->mediaGeneration = 0; }
#endif
    m->running = true; updateRtla();
    m->workersJoined = m->videoExited = m->audioExited = false;
    try {
        // Отдельный join ждёт и native TLS Qt; отметки выхода из функции/thread_local для этого недостаточно.
        m->joinThread = std::thread([this] {
            { std::unique_lock<std::mutex> lock(m->lock); m->wake.wait(lock, [this] { return !m->running; }); }
            if (m->videoThread.joinable()) m->videoThread.join();
            m->videoExited = true;
            DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "desktop stop video thread exited");
            if (m->audioThread.joinable()) m->audioThread.join();
            m->audioExited = true;
            DEBUG_INFO(DEBUG_CATEGORY_STREAM, "desktop stop audio thread exited");
            m->workersJoined = true;
        });
        m->videoThread = std::thread([this, config] {
            videoLoop(config);
            m->videoProgress("release-thread-resources");
            DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "desktop video loop returned; releasing thread resources");
        });
        if (config.hasAudio()) m->audioThread = std::thread(&StreamPublishEngine::audioLoop, this);
    } catch (const std::system_error& error) { publicationFailed(m->id, QString::fromUtf8(error.what())); return false; }
    if (!gui_stream_publish_audio(m->id, config.sendsAudio(config.startMuted))) {
        publicationFailed(m->id, text("Could not change stream audio")); return false;
    }
    DEBUG_INFO(DEBUG_CATEGORY_STREAM, "desktop stream initial audio input=%s rtla=%d mute_mic=%d mute_rtla=%d",
        inputName(config.audioInput), config.rtlaEnabled, config.startMuted, config.startMuted && config.rtlaMuteWithMic);
    if (!openSource(config)) {
        sourceFailed(m->generation, config.source.kind == StreamVideoSource::Obs ? text("Could not start OBS capture.")
            : text("Could not open the selected capture device"), config.source.kind == StreamVideoSource::Camera);
        return false;
    }
    if (config.audioInput == AudioInput::Obs) emit audioChannelsChanged(2);
    startMicrophone();
    emit stateChanged(config.source.id == "portal" ? text("Select a screen in the system dialog") : text("Starting stream…"));
    emit configurationChanged(); return true;
}

bool StreamPublishEngine::setRsLimits(etcp_rs_limits limits) {
    if (!etcp_rs_limits_valid(limits) || !m->running || !gui_stream_publish_rs_limits(m->id, limits)) {
        DEBUG_WARN(DEBUG_CATEGORY_STREAM, "desktop live RS change refused id=%llu K=%u R8=%u",
            (unsigned long long)m->id, limits.max_k, limits.parity8);
        return false;
    }
    std::lock_guard<std::mutex> guard(m->lock);
    m->wanted.rsLimits = m->good.rsLimits = limits;
    if (m->pending) m->pending->config.rsLimits = limits;
    return true;
}

bool StreamPublishEngine::reconfigure(const StreamPublishConfig& requested) {
    if (!m->running) return false;
    auto config = requested;
    if (!configureCameraRate(config)) { emit errorOccurred(text("Selected camera mode is unavailable")); return false; }
    StreamPublishConfig previous = this->config();
    config.rsLimits = previous.rsLimits; // Только setRsLimits публикует новый транспортный предел.
    const bool toObs = config.source.kind == StreamVideoSource::Obs, fromObs = previous.source.kind == StreamVideoSource::Obs;
    if (switchingSource()) {
        DEBUG_DEBUG(DEBUG_CATEGORY_STREAM, "desktop video settings deferred during linked source switch"); return false;
    }
    if (toObs) config.audioInput = AudioInput::Obs;
    else if (!fromObs) config.audioInput = previous.audioInput;
    else if (config.audioInput == AudioInput::Obs) config.audioInput = AudioInput::Microphone;
    config.rtlaEnabled = previous.rtlaEnabled;
    config.rtlaMuteWithMic = previous.rtlaMuteWithMic;
    if (config.adaptiveQp && (config.video.maxQp < 0 || config.video.codec > 2)) {
        DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "desktop invalid QP adaptation codec=%d max_qp=%d", config.video.codec, config.video.maxQp);
        emit errorOccurred(text("Select a maximum QP before enabling adaptation")); return false;
    }
    if (config.stripes && config.video.codec != previous.video.codec) {
        DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "desktop rejected live striped codec change current=%d requested=%d",
            previous.video.codec, config.video.codec);
        emit errorOccurred(text("Stop the stream before changing the low latency codec.")); return false;
    }
    if (config.stripes != previous.stripes || !validStripeConfig(config)) {
        DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "desktop rejected striped reconfiguration previous=%u requested=%u size=%dx%d",
            previous.stripes, config.stripes, config.video.width, config.video.height);
        emit errorOccurred(text("Invalid low latency video settings")); return false;
    }
    if (toObs && config.stripes) {
        DEBUG_WARN(DEBUG_CATEGORY_STREAM, "OBS source not supported in striped mode");
        emit errorOccurred(text("OBS is available only in normal latency mode.")); return false;
    }
#ifdef HAVE_STREAM_OBS
    if (toObs != fromObs) return stageObsSwitch(config);
#endif
    if (previous.source.id == "portal" && config.source.sameSource(previous.source) && config.showCursor != previous.showCursor) {
        DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "Wayland capture cursor mode cannot change during a portal session");
        emit errorOccurred(text("Change cursor visibility before starting screen sharing")); return false;
    }
    if (config.showCursor != previous.showCursor)
        DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "desktop cursor selected enabled=%d supported=%d", config.showCursor, cursorSupported(config.source));
    bool releaseEncoder = false;
    bool sourceChange = !toObs && (!config.source.sameSource(previous.source) || config.inputFps() != previous.inputFps()
        || config.video.fps != previous.video.fps
        || (VideoCaptureProtocol::directUsb(config.source.id)
            && (config.usbFpsPriority != previous.usbFpsPriority || config.usbHardwareJpeg != previous.usbHardwareJpeg))
        || config.showCursor != previous.showCursor || (config.source.kind == StreamVideoSource::Camera
        && (config.video.width != previous.video.width || config.video.height != previous.video.height)));
#ifdef HAVE_STREAM_CAPTURE
    // После ошибки worker источник уже закрыт, даже если восстанавливаем тот же режим камеры.
    if (!toObs && !m->sourceConfig && !sourceChange) {
        DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "desktop capture reopening lost source kind=%d device=%s", config.source.kind, config.source.id.constData());
        sourceChange = true;
    }
#endif
    { std::lock_guard<std::mutex> guard(m->lock); m->wanted = config; m->generation++; m->started = monotonicUs(); m->softwareRequest = 0;
#ifdef HAVE_USB_GPU_VIDEO
      if (config.usbHardwareJpeg && VideoCaptureProtocol::directUsb(config.source.id)) {
          auto comparable = config.video;
          comparable.bitrate = previous.video.bitrate;
          sourceChange |= !m->usbMedia || comparable != previous.video || config.adaptiveQp != previous.adaptiveQp;
          if (!sourceChange) m->mediaGeneration = m->generation;
      }
      const bool restartUsb = sourceChange && VideoCaptureProtocol::directUsb(config.source.id);
      releaseEncoder = restartUsb && config.usbHardwareJpeg && (!m->usbMedia || m->usbMedia->state() == UsbPublishLink::Fallback);
      m->usbStartup = releaseEncoder ? UsbStartup::ReleaseEncoder : restartUsb ? UsbStartup::OpenCapture : UsbStartup::Idle;
#endif
#ifdef HAVE_STREAM_CAPTURE
      m->cameraQueue.reset();
      if (!sourceChange) {
          m->frameGeneration = m->generation;
          if (config.source.kind != StreamVideoSource::Camera) m->frame = m->latestImage;
          else if (!m->latestImage.isNull() && m->sourceConfig && !m->sourceConfig->stripes)
              m->offerCamera(++m->cameraSequence, m->framePts, m->frameCaptured, 1, 0, m->latestImage, m->frameInput);
      }
#endif
    }
    if (sourceChange && !releaseEncoder && !openSource(config)) {
        sourceFailed(m->generation, text("Could not open the selected video source"), config.source.kind == StreamVideoSource::Camera);
        return false;
    }
    m->wake.notify_all(); emit stateChanged(text("Applying video settings…")); return true;
}

void StreamPublishEngine::sourceFailed(uint64_t generation, const QString& error, bool cameraError) {
#ifdef HAVE_STREAM_OBS
    uint64_t ticket = 0;
    { const std::lock_guard<std::mutex> guard(m->lock); if (generation == m->generation && m->pending) ticket = m->pending->ticket; }
    if (ticket) cancelObsSwitch(ticket, error);
#endif
    StreamPublishConfig restore; bool rollback;
    { std::lock_guard<std::mutex> guard(m->lock);
      if (generation != m->generation || !m->running) return;
      restore = m->good;
      rollback = m->hasGood && !m->rollingBack;
      m->rollingBack = true; }
    const QString details = rollback ? text("Video settings were restored: %1").arg(error) : error;
    const QString message = cameraError ? text("Camera connection error: %1").arg(details) : details;
    DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "desktop capture failed generation=%llu rollback=%d reason=%s",
        (unsigned long long)generation, rollback, qUtf8Printable(message));
    emit errorOccurred(message);
    if (!rollback || !reconfigure(restore)) stop();
}

/* Ошибку общего audio worker нельзя исправить заменой только video encoder. */
void StreamPublishEngine::publicationFailed(uint64_t id, const QString& error) {
    if (id != m->id || !m->running) return;
    DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "desktop publication failed id=%llu reason=%s", (unsigned long long)id, qPrintable(error));
    emit errorOccurred(error); stop();
}

/* Сначала callbacks; ожидание workers оставляет GUI доступным для освобождения Qt thread-local ресурсов. */
void StreamPublishEngine::stop() {
    if (m_micWait == MicWait::Start) closeMicPreview();
    m_micWait = MicWait::None;
    if (!m->running.exchange(false)) return;
    m->micActive = false;
    {
        const std::lock_guard admission(m->audioAdmission);
        stream_playback_audio_source_vad(0, stream_latency_now());
    }
    updateRtla();
    m->notifyAudio();
    int64_t started = monotonicUs();
    m->stopping = true; m->stopStarted = m->stopReport = started;
    m_timer.setInterval(20); // Сразу заметить короткий FIN без зрителей и выход рабочих потоков.
    DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "desktop stop begin id=%llu video_stage=%s stage_age_ms=%lld converted=%llu encoded=%llu delivered=%llu",
        (unsigned long long)m->id, m->videoStage.load(), (long long)((started - m->videoStageAt.load()) / 1000),
        (unsigned long long)m->convertedFrames.load(), (unsigned long long)m->encodedFrames.load(),
        (unsigned long long)m->deliveredFrames.load());
    { std::lock_guard<std::mutex> guard(m->lock); m->softwareRequest = 0;
#ifdef HAVE_STREAM_OBS
      m->pending.reset();
#endif
    }
#ifdef HAVE_STREAM_CAPTURE
    bool keepObsPreview = false;
#endif
#ifdef HAVE_STREAM_OBS
    m->warmMic = false; m->obsAudioRoute = 0;
    keepObsPreview = m->wanted.source.kind == StreamVideoSource::Obs && m->obsPreviewEnabled
        && m->obsSession && !m->sourceConfig && !m->destroying;
    if (keepObsPreview) {
        { const std::lock_guard<std::mutex> guard(m->lock); m->clearObsSync(); }
        m->obs->setAudioRequired(false);
        DEBUG_INFO(DEBUG_CATEGORY_STREAM, "OBS retained for local preview after publication session=%llu", (unsigned long long)m->obsSession);
    }
#endif
    m->audioPeaks.store(0, std::memory_order_relaxed);
    m->wake.notify_all();
    DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "desktop stop closing video source");
    gui_stream_publish_stop(m->id);
    DEBUG_INFO(DEBUG_CATEGORY_STREAM, "desktop publisher admission closed id=%llu; accepted data drains independently of capture",
        (unsigned long long)m->id);
#ifdef HAVE_STREAM_CAPTURE
    const bool keepPreview = m->previewEnabled && m->sourceConfig && m->sourceConfig->kind == VideoCaptureKind::Camera && !m->destroying;
    if (keepPreview && (m->sourceConfig->stripes || !m->sourceConfig->mediaLink.isEmpty())) openNativeSource(m->wanted, false);
    if (keepPreview) DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "desktop camera retained for local preview after publication id=%llu", (unsigned long long)m->id);
    else if (!keepObsPreview) closeSource();
#else
    closeSource();
#endif
    DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "desktop stop video source close requested elapsed_ms=%lld", (long long)((monotonicUs() - started) / 1000));
    m_capture.closeAsync();
    DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "desktop stop waiting asynchronously for workers stage=%s", m->videoStage.load());
    emit stateChanged(text("Finishing stream…"));
}

/* FIN не обгоняет принятые access units; owner жив до обоих join, включая native TLS destructors. */
bool StreamPublishEngine::finishStop() {
    if (!m->stopping) return true;
    if (monotonicUs() - m->stopReport >= 5000000) {
        m->stopReport = monotonicUs();
        DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "desktop stop still waiting elapsed_ms=%lld video_stage=%s video=%d audio=%d microphone=%d",
            (long long)((m->stopReport - m->stopStarted) / 1000), m->videoStage.load(), !m->videoExited.load(),
            !m->audioExited.load(), m_capture.closing());
    }
    if (m->joinThread.joinable()) {
        if (!m->workersJoined) return false;
        m->joinThread.join();
    }
    if (m_capture.closing() || m_previewCapture.closing()) return false;
#ifdef HAVE_STREAM_CAPTURE
    if (m->capture && m->capture->closing()) return false;
#endif
    m_microphone.release(); m->stopping = false;
    DEBUG_INFO(DEBUG_CATEGORY_STREAM, "desktop publisher producers released id=%llu elapsed_ms=%lld; actor drains independently",
        (unsigned long long)m->id, (long long)((monotonicUs() - m->stopStarted) / 1000));
    return true;
}

uint64_t StreamPublishEngine::softwareEncodingRequest() const {
    std::lock_guard<std::mutex> guard(m->lock); return m->softwareRequest;
}

/* Разрешение относится к кодеку текущей трансляции; устаревший ответ не запускает новый режим. */
void StreamPublishEngine::answerSoftwareEncoding(uint64_t generation, bool allow) {
    bool staged = false;
    { std::lock_guard<std::mutex> guard(m->lock);
#ifdef HAVE_STREAM_OBS
      staged = m->pending && m->pending->ticket == generation;
#endif
      if (!m->running || !generation || m->softwareRequest != generation || (!staged && m->generation != generation)) {
          DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "desktop CPU response ignored generation=%llu", (unsigned long long)generation); return;
      }
      if (allow) {
#ifdef HAVE_STREAM_OBS
          if (staged) { m->softwareCodec = m->pending->config.video.codec; m->pending->started = monotonicUs(); }
          else
#endif
          { m->softwareCodec = m->wanted.video.codec; m->started = monotonicUs(); }
          m->softwareRequest = 0;
      } }
    DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "desktop CPU encoding decision generation=%llu allow=%d", (unsigned long long)generation, allow);
    if (allow) { m->wake.notify_all(); emit stateChanged(text("Starting stream…")); return; }
    const auto message = text("Hardware encoding failed to start in this video mode. CPU encoding was declined.");
#ifdef HAVE_STREAM_OBS
    if (staged) { cancelObsSwitch(generation, message); return; }
#endif
    sourceFailed(generation, message);
}

void StreamPublishEngine::startMicrophone() {
    if (!m->running || m_micWait != MicWait::Start || m_previewCapture.closing() || m_previewCapture.awaitingDecision()) return;
    const auto at = monotonicUs();
    const bool ready = openMicrophone([this](bool opened) {
        m_micWait = MicWait::None;
        if (!opened) {
            DEBUG_WARN(DEBUG_CATEGORY_STREAM, "desktop deferred microphone startup failed id=%llu; continuing video", (unsigned long long)m->id);
            setAudioInput(AudioInput::None);
        }
    });
    closeMicPreview();
    m->microphoneStarted = monotonicUs();
    m_micWait = m_capture.awaitingDecision() ? MicWait::Switch : MicWait::None;
    DEBUG_INFO(DEBUG_CATEGORY_STREAM, "desktop microphone startup id=%llu ready=%d pending=%d elapsed_us=%lld",
        (unsigned long long)m->id, ready, m_capture.awaitingDecision(), (long long)(m->microphoneStarted - at));
    if (!ready && m_micWait == MicWait::None) {
        DEBUG_WARN(DEBUG_CATEGORY_STREAM, "desktop microphone unavailable at start id=%llu input=%s",
            (unsigned long long)m->id, qPrintable(m_captureId));
        setAudioInput(AudioInput::None);
    }
}

void StreamPublishEngine::updateMicDelivery() {
    if (!m->ultraAudio || micVadSettings().mode == StreamGateMode::Levels) {
        m_capture.setStreamChunks({});
        return;
    }
    // Уровни остаются на потоке DSP. Выключенные фильтры не должны задерживать LC3plus до набора 480 кадров.
    m_capture.setStreamChunks([this](const AudioCapture::Frame& frame) {
        if (m->running && m->micActive) m->aecBand.update(frame, true, m->firstUnmutedUs.load(), m->muted.load());
    });
}

bool StreamPublishEngine::openMicrophone(AudioCapture::Decision decision) {
    updateMicDelivery();
    return m_capture.open(m_captureId, AudioCapture::Role::Stream, 2, m->id, [this](int channels, int native) {
        ++m->micRoute;
        m->aecBand.detach();
        m->liveVadAt = 0; m->liveVadReading.clear();
        m->audioAnchor = -1; m->audioFrames = 0;
        m->lastAudioAt = 0; m->microphoneStarted = monotonicUs();
        if (native == 1) DEBUG_WARN(DEBUG_CATEGORY_STREAM, "desktop stream input is mono; stereo transport duplicates the input");
        DEBUG_INFO(DEBUG_CATEGORY_STREAM, "desktop microphone opened requested=%d backend_channels=%d rate=48000", channels, native);
#ifdef HAVE_STREAM_OBS
        if (m->warmMic) { m->warmMicChannels = native == 1 ? 1 : channels; return true; }
#endif
        emit audioChannelsChanged(native == 1 ? 1 : channels); return true;
    }, [this] {
        m->liveVadReading.clear(); m->aecBand.detach();
    },
    [this](const AudioCapture::Frame& frame) { captureAudio(frame); }, m->ultraAudio, std::move(decision), {},
        m_micWait == MicWait::Start ? &m_previewCapture : nullptr);
}

/* Hardware callback копирует максимум 20ms за элемент, без codec/DSP/allocations. */
void StreamPublishEngine::captureAudio(const AudioCapture::Frame& frame) {
    const auto* pcm = frame.pcm;
    unsigned frames = frame.frames;
#ifdef HAVE_STREAM_OBS
    if (m->warmMic && pcm && frames && !frame.missing && !m->warmMicReady.exchange(true)) m->wake.notify_all();
#endif
    if (!m->running || !m->micActive) return;
    const bool chunks = m_capture.streamChunks();
    const auto levelGate = chunks ? std::nullopt : m->aecBand.update(frame, true, m->firstUnmutedUs.load(), m->muted.load());
    const auto levelEpoch = chunks ? 0 : m->aecBand.appliedReset;
    const auto route = m->micRoute.load();
    if (!pcm || !frames || frame.missing) {
        ++m->audioMissing; ++m->audioSequence; m->liveVadAt = 0; m->liveVadReading.clear();
        if (m->ultraAudio) m->audioAnchor = -1;
        return;
    }
    int64_t now = monotonicUs();
    m->lastAudioAt.store(now, std::memory_order_release);
    if (!m->videoReady.load()) { m->wake.notify_all(); return; }
    // В DSP общей с превью сессии ещё могут быть блоки до нажатия «Начать».
    if (frame.timeUs < m->origin) {
        DEBUG_DEBUG(DEBUG_CATEGORY_STREAM, "desktop microphone skipped preview PCM before start age_us=%lld", (long long)(now - frame.timeUs));
        return;
    }
    if (frame.gapBefore) { m->audioAnchor = -1; ++m->audioSequence; }
    int64_t first = frame.timeUs - m->origin;
    int64_t predicted = m->audioAnchor + (int64_t)m->audioFrames * 1000000 / 48000;
    if (m->audioAnchor < 0 || (frame.measured && (!m->ultraAudio || std::abs(first - predicted) > 5000))) {
        if (m->ultraAudio && m->audioAnchor >= 0)
            DEBUG_WARN(DEBUG_CATEGORY_STREAM, "desktop LC3plus capture clock reset delta_us=%lld", (long long)(first - predicted));
        m->audioAnchor = first; m->audioFrames = 0;
    }
    first = m->audioAnchor + (int64_t)m->audioFrames * 1000000 / 48000; m->audioFrames += frames;
    for (unsigned offset = 0; offset < frames;) {
        Impl::Audio record; record.frames = std::min(960u, frames - offset);
        int64_t offsetUs = (int64_t)offset * 1000000 / 48000;
        record.pts = std::max<int64_t>(0, first + offsetUs); record.created = now;
        if (frame.measured) record.firstAge = now - frame.timeUs - offsetUs;
        if (frame.captureEstimateUs > 0) record.captured = frame.captureEstimateUs + offsetUs;
        record.sequence = ++m->audioSequence; record.route = route; record.microphone = true;
        record.levelGate = levelGate; record.levelEpoch = levelEpoch;
        for (unsigned i = 0; i < record.frames; i++) {
            record.pcm[2 * i] = pcm[(offset + i) * frame.channels];
            record.pcm[2 * i + 1] = pcm[(offset + i) * frame.channels + (frame.channels == 2 ? 1 : 0)];
        }
        if (!m->audio.push(record)) m->audioDropped++;
        offset += record.frames;
    }
    if (m->ultraAudio) m->notifyAudio();
    else m->wake.notify_all();
}

void StreamPublishEngine::captureRtla(const int16_t* stereo, unsigned frames, int64_t firstUs, uint64_t route, bool gap) {
    if (!m->running || m->rtlaRoute.load() != route || !m->videoReady) return;
    Impl::Audio record;
    record.frames = frames; record.pts = std::max<int64_t>(0, firstUs - m->origin); record.created = monotonicUs();
    if (gap) ++m->rtlaSequence; // Не объединять Opus-фрагменты по обе стороны пропуска таймера.
    record.network = true; record.route = route; record.sequence = ++m->rtlaSequence;
    std::memcpy(record.pcm, stereo, frames * 2 * sizeof(int16_t));
    if (!m->audio.push(record)) m->audioDropped++;
    if (m->ultraAudio) m->notifyAudio();
    else m->wake.notify_all();
}

void StreamPublishEngine::audioLoop() {
    const uint64_t id = m->id;
    const bool ultra = m->ultraAudio;
    StreamCompressorVad detector(id); // Создаём поток до обработки PCM. Модель открывается по первому блоку.
    if (!m->running || !config().hasAudio()) return;
    const auto warming = monotonicUs();
    const unsigned packetFrames = stream_media_audio_samples(ultra ? STREAM_MEDIA_LC3PLUS_STEREO : STREAM_MEDIA_OPUS_STEREO);
    auto* encoder = ultra ? nullptr : opus_codec_encoder_create(48000, 2);
    auto* lc3 = ultra ? streamLc3Create(true) : nullptr;
    auto* compressor = audio_compressor_create();
    int result = (encoder || lc3) && compressor ? 0 : -1;
    if (encoder && result >= 0) result = opus_codec_encoder_application_set(encoder, OPUS_CODEC_APP_AUDIO);
    int opusKbps = audio_path::streamOpus.get();
    if (encoder && result >= 0) result = opus_codec_encoder_bitrate_set(encoder, opusKbps * 1000);
    if (result < 0) {
        DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "desktop stream audio encoder initialization failed");
        QMetaObject::invokeMethod(this, [this, id] { publicationFailed(id, text("Audio encoder initialization failed")); });
    } else {
        int16_t pcm[1920];
        std::array<int8_t, 960> levels; // -1 нет оценки, 0 закрыто, 1 открыто по каждому фрагменту PCM.
        int64_t levelEpoch = 0;
        StreamMicVad vad;
        int64_t vadReportAt = 0;
        unsigned vadSpeech = 0, vadQuiet = 0, vadUnknown = 0;
        float udpFrame[2][960], udpRecord[2][960]; // Только текущий кадр кодека и порция захвата, без отдельной очереди.
        unsigned used = 0; uint64_t sequence = 0, lastRoute = 0, frameMixRoute = 0;
        bool lastNetwork = false, lastObs = false, frameHasUdp = false;
        bool analyzing = false, publishedVad = false;
        int64_t pts = 0, expected = -1, nextTiming = 0, unmutedAt = 0;
        int settings[4] = {-1, -1, -1, -1};
        auto resetVad = [&](const char* reason) {
            if (analyzing) detector.reset();
            resetMicVad(vad, "live", reason);
            analyzing = false; m->liveVadAt = 0; m->liveVadReading.clear();
            stream_playback_audio_source_vad(0, stream_latency_now());
        };
        uint64_t captured = 0, input = 0;
        int delay = ultra ? streamLc3EncoderDelay(lc3) : -1;
        if (encoder && opus_codec_encoder_delay(encoder, &delay) < 0) delay = -1;
        const auto shift = delay >= 0 && delay < 48000 ? uint16_t(delay) : uint16_t(STREAM_LATENCY_NO_SHIFT);
        DEBUG_INFO(DEBUG_CATEGORY_STREAM, "desktop audio encoder ready id=%llu codec=%s kbps=%d setup_us=%lld video_ready=%d",
            (unsigned long long)id, ultra ? "LC3plus" : "Opus", ultra ? audio_path::lc3.get() : opusKbps,
            (long long)(monotonicUs() - warming), int(m->videoReady.load()));
#ifdef __linux__
        if (ultra) uasync_request_realtime_worker("stream-lc3", 7);
#endif
        { std::unique_lock guard(m->lock);
          m->wake.wait(guard, [this] { return !m->running || !m->wanted.hasAudio() || m->videoReady; }); }
        int64_t nextSettings = 0, report = monotonicUs();
        unsigned sent = 0, refused = 0, measured = 0;
        int64_t ageMax = 0, backendAgeMax = 0;
        uint64_t bridgeWaitMax = 0, admissionMax = 0;
        const int64_t packetUs = int64_t(packetFrames) * 1000000 / 48000;
        bool waitingMic = config().audioInput == AudioInput::Microphone;
        uint64_t liveMicRoute = 0;
        unsigned skippedMicFrames = 0;
        int64_t nextSilence = -1, silenceUntil = -1;
        unsigned silencePackets = 0, skippedSamples = 0;
        const auto current = [this](const Impl::Audio& record) {
            if (record.obs) return record.route == m->obsAudioRoute.load();
            return record.network ? record.route == m->rtlaRoute.load() : m->micActive && record.route == m->micRoute.load();
        };
        // У захвата DMA размер каждой порции свой. Считаем реально опубликованные кадры до первого разрыва.
        const auto newerPacket = [&](uint64_t route) {
            unsigned frames = 0;
            uint64_t previous = 0;
            for (size_t i = 0; const auto* next = m->audio.peek(i); ++i) {
                if (!next->microphone || next->route != route) break;
                if (previous && next->sequence != previous + 1) frames = 0;
                previous = next->sequence;
                frames += next->frames;
                if (frames >= packetFrames) return true;
            }
            return false;
        };
        while (m->running) {
#ifdef __linux__
            if (ultra) uasync_realtime_checkpoint();
#endif
            const auto audio = config();
            if (!audio.hasAudio()) break;
            auto version = m->audioWake.load();
            Impl::Audio record;
            const bool silence = !m->audio.pop(record);
            if (silence) {
                // Драйвер может открыться задолго до первого PCM. У работающего входа превью
                // не перекрываем первый блок тишиной, даже если его ещё обрабатывает DSP.
                if (waitingMic && audio.audioInput == AudioInput::Microphone && (silencePackets || !m->lastAudioAt.load(std::memory_order_acquire))) {
                    const auto now = monotonicUs();
                    const auto key = m->firstVideoPts.load();
                    const auto due = now - m->origin - packetUs;
                    const auto next = std::max({key, nextSilence, FirstMicGraceUs - packetUs});
                    if (key < 0 || due < next) {
                        const auto waitUs = key < 0 ? 1000 : std::min<int64_t>(next - due, ultra ? 1000 : 5000);
                        std::unique_lock guard(m->lock);
                        m->wake.wait_for(guard, std::chrono::microseconds(waitUs));
                        continue;
                    }
                    // Никакого накопления долга за время запуска или вытеснения потока.
                    record.pts = nextSilence < 0 || due >= nextSilence + packetUs ? due : nextSilence;
                    nextSilence = record.pts + packetUs; // Соблюдаем период даже при отказе очереди publisher.
                    record.frames = packetFrames; record.created = now; record.route = m->micRoute.load();
                } else {
                    if (ultra) {
                        if (m->running && config().hasAudio()) m->audioWake.wait(version);
                    } else { std::unique_lock guard(m->lock); m->wake.wait_for(guard, std::chrono::milliseconds(5)); }
                    continue;
                }
            }
            if (!current(record)) continue;
            int64_t age = monotonicUs() - record.created;
            if (record.microphone && record.route != liveMicRoute && newerPacket(record.route)) {
                skippedMicFrames += used + record.frames;
                used = 0; sequence = 0; expected = -1;
                continue;
            }
            if (age > (ultra ? 50000 : 250000)) { m->audioDropped++; used = 0; resetVad("stale PCM"); continue; }
            ageMax = std::max(ageMax, age);
            if (record.firstAge >= 0) { ++measured; backendAgeMax = std::max(backendAgeMax, record.firstAge); }
            unsigned offset = 0;
            if (!silence) {
                waitingMic = false;
                if (silenceUntil >= 0) {
                    // Первый callback часто содержит PCM за уже переданный интервал. Не сдвигаем шкалу АЦП.
                    const auto overlap = std::max<int64_t>(0, silenceUntil - record.pts);
                    offset = unsigned(std::min<int64_t>(record.frames, (overlap * 48000 + 999999) / 1000000));
                    skippedSamples += offset;
                    if (offset == record.frames) continue;
                    DEBUG_INFO(DEBUG_CATEGORY_STREAM, "desktop live audio joined id=%llu silence_packets=%u skipped_samples=%u first_pts=%lld",
                        (unsigned long long)id, silencePackets, skippedSamples, (long long)(record.pts + offset * 1000000LL / 48000));
                    silenceUntil = -1;
                }
            }
            const bool routeChanged = sequence && (record.network != lastNetwork || record.obs != lastObs || record.route != lastRoute);
            if (routeChanged || (sequence && record.sequence != sequence + 1) || (expected >= 0 && std::abs(record.pts - expected) > 5000)) {
                if (routeChanged)
                    DEBUG_DEBUG(DEBUG_CATEGORY_STREAM, "desktop PCM producer changed id=%llu network=%d route=%llu",
                        (unsigned long long)id, record.network, (unsigned long long)record.route);
                else DEBUG_WARN(DEBUG_CATEGORY_STREAM, "desktop stream PCM discontinuity sequence=%llu->%llu PTS=%lld expected=%lld",
                        (unsigned long long)sequence, (unsigned long long)record.sequence, (long long)record.pts, (long long)expected);
                used = 0;
                if (!record.network || !lastNetwork) audio_compressor_reset(compressor);
                resetVad(routeChanged ? "source changed" : "PCM discontinuity");
                if (routeChanged) nextSettings = 0;
            }
            sequence = record.sequence; lastRoute = record.route; lastNetwork = record.network; lastObs = record.obs;
            expected = silence ? -1 : record.pts + (int64_t)record.frames * 1000000 / 48000;
            const auto route = m->rtlaRoute.load();
            const auto mixRoute = !record.network && (route & RtlaModeMask) == unsigned(RtlaMode::Mix) ? route : 0;
            // Сохраняем размер и такт чтения RTLA по захвату, даже если кадр Opus крупнее порции.
            const bool haveUdp = mixRoute && m_rtla->read(udpRecord[0], udpRecord[1], record.frames, mixRoute);
            while (offset < record.frames) {
                if (!used) {
                    int64_t offsetUs = (int64_t)offset * 1000000 / 48000;
                    pts = record.pts + offsetUs; input = record.created;
                    captured = record.captured > 0 && record.captured + offsetUs <= record.created ? record.captured + offsetUs : 0;
                    frameMixRoute = mixRoute; frameHasUdp = false;
                    levelEpoch = record.levelEpoch;
                }
                unsigned take = std::min(packetFrames - used, record.frames - offset);
                std::memcpy(pcm + 2 * used, record.pcm + 2 * offset, take * 2 * sizeof(int16_t));
                if (record.microphone) {
                    if (record.levelEpoch != levelEpoch) levelEpoch = -1;
                    std::fill_n(levels.data() + used, take, record.levelGate ? int(*record.levelGate) : -1);
                }
                if (frameMixRoute && frameMixRoute == mixRoute) {
                    for (unsigned ch = 0; ch < 2; ++ch) {
                        if (haveUdp) std::copy_n(udpRecord[ch] + offset, take, udpFrame[ch] + used);
                        else std::fill_n(udpFrame[ch] + used, take, 0.f);
                    }
                    frameHasUdp |= haveUdp;
                } else frameMixRoute = 0;
                used += take; offset += take;
                if (used < packetFrames) continue;
                if (!current(record)) { used = 0; break; }
                int64_t now = monotonicUs();
                const bool externalVad = record.microphone || ultra;
                if (!silence && !record.network && (!ultra || now >= nextSettings)) {
                    nextSettings = now + 100000;
                    stream_publisher_status stats{};
                    gui_stream_publish_status(m->id, stats);
                    int wanted[] = {stats.compressor_enabled, stats.compressor_max_gain_db ? stats.compressor_max_gain_db : 20,
                        stats.compressor_rise_rate ? stats.compressor_rise_rate : 2, int(externalVad)};
                    if (!std::equal(std::begin(wanted), std::end(wanted), settings)) {
                        if (audio_compressor_configure_live(compressor, 48000, 2, wanted[0], wanted[1], wanted[2],
                                ultra ? (int)packetFrames : 0, externalVad) < 0) {
                            DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "desktop stream compressor configuration failed"); result = -1; break;
                        }
                        std::copy(std::begin(wanted), std::end(wanted), settings);
                        DEBUG_INFO(DEBUG_CATEGORY_STREAM,
                            "desktop microphone compressor enabled=%d max_gain=%d rise=%d frames=%u delay_us=0 gain_vad=%s",
                            wanted[0], wanted[1], wanted[2], packetFrames, externalVad ? "external-silero" : "internal");
                    }
                }
                const bool muted = m->muted;
                const auto unmute = m->firstUnmutedUs.load();
                if (record.microphone && unmute != unmutedAt) { resetVad("unmute"); unmutedAt = unmute; }
                const bool muteMic = muted || (record.microphone && m->origin + pts < unmute);
                const bool muteUdp = muted && audio.rtlaMuteWithMic;
                const bool timed = !silence && pts >= nextTiming && !(record.network ? muteUdp : muteMic);
                const uint64_t process = timed ? stream_latency_now() : 0;
                bool frameVad = false;
                if (!silence && !record.network) {
                    const auto micVad = micVadSettings();
                    const auto mode = record.microphone ? micVad.mode : StreamGateMode::Off;
                    const bool sileroGate = mode == StreamGateMode::Silero;
                    std::optional<StreamVadReading> reading;
                    if (externalVad) {
                        const bool gated = audio_compressor_mic_vad_growth(ultra ? 1 : -1);
                        const bool analyze = !muteMic && (sileroGate || (gated && audio_compressor_is_enabled(compressor)));
                        if (analyze) {
                            detector.submit(pcm, packetFrames);
                            reading = detector.reading(sileroGate ? micVad.startPercent : 50, sileroGate ? micVad.holdPercent : 50);
                        } else if (analyzing) detector.reset();
                        analyzing = analyze;
                        audio_compressor_set_external_vad(compressor, gated, reading && reading->speech);
                    }
                    if (muteMic) std::fill_n(pcm, packetFrames * 2, 0);
                    if (audio_compressor_process_frame(compressor, pcm, pcm, packetFrames * 2) != 0) {
                        DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "desktop microphone compressor processing failed id=%llu frames=%u",
                            (unsigned long long)id, packetFrames);
                        result = -1; break;
                    }
                    if (record.microphone) {
                        m->liveVadReading.set(!muteMic ? reading : std::nullopt, now);
                        if (muteMic) { resetMicVad(vad, "live", "muted"); m->liveVadAt = 0; }
                        else {
                            const auto db = mode != StreamGateMode::Off ? micVad.attenuationDb : -1;
                            const bool levelsValid = levelEpoch == m->aecBand.resetAt.load(std::memory_order_acquire);
                            double gain = 1;
                            for (unsigned i = 0; i < packetFrames; ++i) {
                                const auto decision = mode == StreamGateMode::Levels
                                    ? levelsValid && levels[i] >= 0 ? std::optional<bool>(levels[i] != 0) : std::nullopt
                                    : sileroGate && reading ? std::optional<bool>(reading->speech) : std::nullopt;
                                if (db >= 0) {
                                    frameVad |= decision.value_or(false);
                                    if (!decision) ++vadUnknown;
                                    else if (*decision) ++vadSpeech;
                                    else ++vadQuiet;
                                }
                                gain = stepMicVad(vad, micVad, decision, "live");
                                pcm[2 * i] = StreamMicVad::scale(pcm[2 * i], gain);
                                pcm[2 * i + 1] = StreamMicVad::scale(pcm[2 * i + 1], gain);
                            }
                            m->liveVad = vad.state(); m->liveVadAt = now;
                            if (db >= 0 && now >= vadReportAt) {
                                DEBUG_DEBUG(DEBUG_CATEGORY_VAD, "stream microphone VAD id=%llu speech_frames=%u quiet_frames=%u unknown_frames=%u state=%d gain_db=%.1f",
                                            (unsigned long long)id, vadSpeech, vadQuiet, vadUnknown, int(vad.state()), 20.0 * std::log10(gain));
                                vadReportAt = now + 1000000; vadSpeech = vadQuiet = vadUnknown = 0;
                            }
                        }
                    }
                } else if (muteUdp) std::fill_n(pcm, packetFrames * 2, 0);
                // RTLA продолжает звучать и во время запуска микрофона, если его маршрут не менялся.
                if (!muteUdp && frameHasUdp && frameMixRoute && frameMixRoute == m->rtlaRoute.load())
                    StreamRtlaInput::add(pcm, udpFrame[0], udpFrame[1], packetFrames);
                // Первый вызов обработки мог задержаться уже после чтения очереди. Не меняем
                // состояние кодека старым пакетом, если за это время накопился свежий.
                const bool firstMic = record.microphone && record.route != liveMicRoute;
                if (firstMic && newerPacket(record.route)) {
                    skippedMicFrames += used + record.frames - offset;
                    used = 0; sequence = 0; expected = -1;
                    audio_compressor_reset(compressor); resetVad("microphone startup backlog");
                    break;
                }
                uint8_t packet[STREAM_MEDIA_MAX_OPUS];
                if (ultra) {
                    result = streamLc3Encode(lc3, pcm, packet, audio_path::lc3.get(), sizeof(packet));
                } else {
                    // Применяем между кадрами в потоке кодера, сохраняя историю Opus и PTS.
                    const int requested = audio_path::streamOpus.get();
                    if (requested != opusKbps) {
                        result = opus_codec_encoder_bitrate_set(encoder, requested * 1000);
                        if (result < 0) {
                            DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "desktop Opus bitrate failed id=%llu kbps=%d rc=%d",
                                (unsigned long long)id, requested, result);
                            break;
                        }
                        DEBUG_INFO(DEBUG_CATEGORY_STREAM, "desktop Opus bitrate id=%llu kbps=%d -> %d",
                            (unsigned long long)id, opusKbps, requested);
                        opusKbps = requested;
                    }
                    result = opus_codec_encode(encoder, pcm, packetFrames, packet, sizeof(packet));
                }
                if (result <= 0) { DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "desktop stream audio encoding failed result=%d", result); result = -1; break; }
                std::unique_lock<std::mutex> admission(m->audioAdmission);
                if (!m->running || !current(record) || m->holdAudio || pts < m->audioFloor) { used = 0; break; }
                const bool speaking = frameVad && !m->muted && micVadSettings().mode != StreamGateMode::Off;
                stream_playback_audio_source_vad(speaking, stream_latency_now());
                if (pts > m->lastAudioPts) {
                    const stream_latency_source timing{captured, input, process, timed ? stream_latency_now() : 0, shift};
                    StreamPublishFeedTiming feed{};
                    int admitted = gui_stream_publish_feed(m->id, false, pts, false, QByteArray(reinterpret_cast<const char*>(packet), result),
                                                           nullptr, timed ? &timing : nullptr, ultra ? &feed : nullptr, frameVad);
                    bridgeWaitMax = std::max(bridgeWaitMax, feed.bridgeWaitUs);
                    admissionMax = std::max(admissionMax, feed.admissionUs);
                    if (admitted == 1 && timed) nextTiming = pts + STREAM_LATENCY_PERIOD_US;
                    if (admitted == 1) {
                        if (firstMic) {
                            const auto sentAt = monotonicUs();
                            DEBUG_INFO(DEBUG_CATEGORY_STREAM, "desktop first microphone packet id=%llu route=%llu pts=%lld pts_age_us=%lld "
                                "input_to_feed_us=%lld adc_to_feed_us=%lld skipped_frames=%u queued_blocks=%zu",
                                (unsigned long long)id, (unsigned long long)record.route, (long long)pts, (long long)(sentAt - m->origin - pts),
                                (long long)(sentAt - input), captured ? (long long)(sentAt - captured) : -1LL, skippedMicFrames, m->audio.readable());
                            liveMicRoute = record.route; skippedMicFrames = 0;
                        }
                        if (silence) {
                            silenceUntil = pts + packetUs;
                            if (!silencePackets++) DEBUG_INFO(DEBUG_CATEGORY_STREAM,
                                "desktop sending silence until microphone ready id=%llu pts=%lld packet_us=%lld waiting_for=%s",
                                (unsigned long long)id, (long long)pts, (long long)packetUs, m_micWait == MicWait::None ? "first PCM" : "open");
                        }
                        // Кадры из одного блока PCM могут кодироваться подряд почти в один момент.
                        const uint64_t first = m->origin + pts;
                        const auto end = std::min<uint64_t>(stream_latency_now(), first + uint64_t(packetFrames) * 1000000 / 48000);
                        if (speaking) m->speech.add(first, end);
                        m->speech.cursor(end, speaking);
                        m->lastAudioPts = pts; ++sent; m->addAudioPeaks(pcm, packetFrames);
                        if (publishedVad != frameVad) {
                            publishedVad = frameVad;
                            DEBUG_DEBUG(DEBUG_CATEGORY_VAD, "stream VAD TX id=%llu pts=%lld active=%d samples=%u",
                                        (unsigned long long)id, (long long)pts, frameVad, packetFrames);
                        }
#ifdef HAVE_STREAM_OBS
                        if (record.obs) {
                            admission.unlock(); // Порядок блокировок при переключении источника: lock, затем audioAdmission.
                            const std::lock_guard<std::mutex> guard(m->lock);
                            if (record.route == m->obsAudioRoute) { m->addObsPublishedAudio(pts, monotonicUs()); m->wake.notify_all(); }
                        }
#endif
                    }
                    else ++refused;
                } else DEBUG_WARN(DEBUG_CATEGORY_STREAM, "desktop stream audio stale PTS=%lld last=%lld", (long long)pts, (long long)m->lastAudioPts);
                used = 0;
            }
            if (ultra && monotonicUs() - report >= 1000000) {
                if (refused) DEBUG_WARN(DEBUG_CATEGORY_STREAM, "desktop LC3plus TX frames refused id=%llu count=%u", (unsigned long long)id, refused);
                DEBUG_DEBUG(DEBUG_CATEGORY_STREAM,
                    "desktop LC3plus TX id=%llu frames=%u refused=%u capture_queue_max_us=%lld backend_measured=%u backend_age_max_us=%lld "
                    "bridge_wait_max_us=%llu admission_max_us=%llu pts=%lld",
                    (unsigned long long)id, sent, refused, (long long)ageMax, measured, (long long)backendAgeMax,
                    (unsigned long long)bridgeWaitMax, (unsigned long long)admissionMax, (long long)m->lastAudioPts);
                bridgeWaitMax = admissionMax = 0;
                sent = refused = measured = 0; ageMax = backendAgeMax = 0; report = monotonicUs();
            }
            if (result < 0) {
                QMetaObject::invokeMethod(this, [this, id] { publicationFailed(id, text("Audio encoding failed")); }); break;
            }
        }
    }
    stream_playback_audio_source_vad(0, stream_latency_now());
    streamLc3Destroy(lc3); opus_codec_encoder_destroy(encoder); audio_compressor_destroy(compressor);
}

void StreamPublishEngine::videoLoop(StreamPublishConfig initial) {
#ifdef HAVE_STREAM_CAPTURE
    std::unique_ptr<StreamEncoder> encoder;
    StreamPublishConfig encoding;
    QImage lastImage; uint64_t current = 0; uint32_t revision = 0;
    StreamQpControl qp; uint64_t qpGeneration = 0, failedRateGeneration = 0;
    int qpBitrate = 0, failedBitrate = 0; int64_t retryRateAt = 0;
    int64_t lastPts = -1, lastKey = -VideoKeyPeriodUs, nextScreenFrameAt = 0, report = 0; unsigned count = 0, skipped = 0;
    StreamKeySchedule stripeSchedule;
    uint64_t usbGeneration = 0, usbFrame = 0, usbPts = 0, usbBytes = 0;
    unsigned usbNext = 0, usbKeys = 0;
    bool usbAdmitted = false;
    uint64_t imageCaptured = 0, imageInput = 0, nextTiming = 0;
    struct VideoTiming { uint64_t pts = 0; stream_latency_source marks{}; };
    std::array<VideoTiming, 16> pendingTiming{};
    unsigned timingSlot = 0;
    bool usbTimed = false;
    VideoPipelineReport pipeline;
#ifdef HAVE_USB_GPU_VIDEO
    std::shared_ptr<UsbPublishLink> activeUsb, openingUsb;
    int64_t openStarted = 0;
    UsbPublishLink::Counts remoteCounts{};
    unsigned remoteNext = 0, remoteEpoch = 0;
    unsigned remoteApplied = 0, remoteRejected = 0;
    uint64_t remotePts = 0, remoteBytes = 0;
    bool waitingRemoteKey = true;
    int64_t remoteRateAt = 0;
    unsigned stagedEpoch = 0;
#endif
    StreamStripeFifo stripeFifo;
    int64_t lastAsyncPts = -1;
    bool fifoFull = false;
#ifdef Q_OS_WIN
    HANDLE stripeTimer = nullptr;
    bool stripeTimerTried = false;
    const auto closeStripeTimer = qScopeGuard([&] { if (stripeTimer) CloseHandle(stripeTimer); });
#endif
    const auto waitStripePoll = [&](std::unique_lock<std::mutex>& lock, int64_t delayUs) {
#ifdef Q_OS_WIN
        // На Windows обычный wait_for(1ms) может проспать целый период кадра.
        if (!stripeTimerTried) {
            stripeTimerTried = true;
            constexpr DWORD highResolution = 0x00000002;
            stripeTimer = CreateWaitableTimerExW(nullptr, nullptr, highResolution, TIMER_MODIFY_STATE | SYNCHRONIZE);
            if (!stripeTimer) DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "desktop async AMF high-resolution poll timer unavailable: error=%lu", GetLastError());
        }
        if (stripeTimer) {
            LARGE_INTEGER due; due.QuadPart = -delayUs * 10;
            DWORD error;
            if (SetWaitableTimer(stripeTimer, &due, 0, nullptr, nullptr, FALSE)) {
                lock.unlock();
                const DWORD result = WaitForSingleObject(stripeTimer, INFINITE);
                error = result == WAIT_FAILED ? GetLastError() : result;
                lock.lock();
                if (result == WAIT_OBJECT_0) return;
            } else error = GetLastError();
            DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "desktop async AMF poll timer failed: error=%lu", error);
            CloseHandle(stripeTimer); stripeTimer = nullptr;
        }
#endif
        m->wake.wait_for(lock, std::chrono::microseconds(delayUs));
    };
    const auto assembled = [&](uint64_t generation, uint64_t pts, uint64_t captured, uint64_t ready, bool diagnose) {
        if (!captured || ready < captured) return;
        if (diagnose) pipeline.range(VideoPipelineReport::CameraAssembly, captured, ready);
        DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "desktop camera frame assembled pts=%llu camera_to_assembly_us=%llu",
            (unsigned long long)pts, (unsigned long long)(ready - captured));
        const std::lock_guard<std::mutex> lock(m->lock);
        if (m->generation == generation) m->cameraAssembly = {generation, ready, ready - captured};
    };
    auto accepted = [&](const StreamPublishConfig& config, uint64_t generation, uint64_t outputPts, bool outputKey, uint64_t bytes,
                        bool confirm = true) {
        lastPts = outputPts; count++; m->deliveredFrames++;
        if (!outputKey) return;
        lastKey = outputPts; m->lastKeyBytes = bytes;
        if (!confirm) return; // Продолжается выдача старым комплектом энкодеров.
        bool first;
        { std::lock_guard<std::mutex> guard(m->lock); first = !m->hasGood || m->good.video != config.video || m->rollingBack;
          first |= m->confirmedGeneration != generation;
          if (m->generation == generation) {
              m->good = config; m->hasGood = true; m->rollingBack = false; m->confirmedGeneration = generation;
          } }
        if (first) {
            if (m->firstVideoPts < 0) m->firstVideoPts = int64_t(outputPts);
            const auto elapsed = monotonicUs() - m->origin;
            DEBUG_INFO(DEBUG_CATEGORY_VIDEO,
                "desktop first KEY committed generation=%llu revision=%u PTS=%llu bytes=%llu stripes=%u elapsed_ms=%lld pts_age_us=%lld",
                (unsigned long long)generation, revision, (unsigned long long)outputPts, (unsigned long long)bytes, config.stripes,
                (long long)(elapsed / 1000), (long long)(elapsed - int64_t(outputPts)));
            QMetaObject::invokeMethod(this, [this, generation] {
                if (!m->running || generation != m->generation) return;
                emit configurationChanged(); emit stateChanged(text("Live"));
            });
        }
    };
    const auto discardStripes = [&](const char* reason) {
        DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "desktop async AMF recovery id=%llu revision=%u queued=%u reason=%s",
            (unsigned long long)m->id, revision, stripeFifo.size(), reason);
        stripeFifo.discard(); lastKey = -VideoKeyPeriodUs;
    };
    const auto queueStripes = [&](unsigned index, QList<LiveEncodedFrame>& output, uint64_t encodedAt) {
        for (auto& unit : output) {
            const auto pts = unit.pts;
            const auto result = stripeFifo.store(index, std::move(unit), encodedAt);
            if (result != StreamStripeFifo::Output::Accepted) {
                static constexpr const char* reasons[]{"accepted", "unknown PTS", "stripe not submitted", "duplicate stripe", "unexpected KEY"};
                DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "desktop async AMF output rejected stripe=%u pts=%llu reason=%s queued=%u revision=%u",
                    index + 1, (unsigned long long)pts, reasons[unsigned(result)], stripeFifo.size(), revision);
                return false;
            }
        }
        return true;
    };
    const auto feedStrip = [&](const stream_media_format& format, unsigned index, const LiveEncodedFrame& unit, bool fullKey,
                               const stream_latency_source* timing, bool diagnose) {
        StreamPublishFeedTiming feedTiming;
        m->videoProgress("publish-stripe"); m->encodedBytes += unit.data.size();
        const bool admitted = gui_stream_publish_stripe(m->id, index, unit.pts, unit.key, fullKey, unit.data, format,
            timing, diagnose ? &feedTiming : nullptr) == 1;
        if (diagnose) pipeline.feed(feedTiming);
        if (admitted && unit.key && !fullKey) m->lastKeyBytes = unit.data.size();
        if (!admitted) ++m->videoFeedRefused;
        return admitted;
    };
    const auto flushStripes = [&](const StreamPublishConfig& config, uint64_t generation, bool diagnose) {
        const unsigned all = (1u << config.stripes) - 1;
        const auto format = outputFormat(config, revision);
        while (auto* frame = stripeFifo.publishable()) {
            if (frame->discarded) { stripeFifo.pop(); ++skipped; continue; }
            if (frame->prefix && frame->next == frame->prefix) { stripeFifo.pop(); continue; }
            const unsigned index = frame->next;
            auto& unit = frame->units[index];
            const auto& timing = frame->timing[index];
            const bool fullKey = frame->keys == all;
            if (!feedStrip(format, index, unit, fullKey, timing.input ? &timing : nullptr, diagnose)) {
                lastPts = frame->pts;
                discardStripes("publisher refused stripe");
                continue;
            }
            frame->publishedBytes += unit.data.size();
            unit.data.clear();
            DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "desktop async AMF stripe published pts=%llu stripe=%u/%u ready=%#x",
                (unsigned long long)frame->pts, index + 1, config.stripes, frame->ready);
            if (++frame->next < config.stripes) continue;
            if (frame->capturedAt) {
                uint64_t ready = 0;
                for (unsigned i = 0; i < config.stripes; ++i) ready = std::max(ready, frame->timing[i].encoded);
                assembled(generation, frame->pts, frame->capturedAt, ready, diagnose);
            }
            accepted(config, generation, frame->pts, fullKey, frame->publishedBytes);
            ++m->encodedFrames;
            stripeFifo.pop();
        }
    };
    const auto waitBeforeRetry = [this](uint64_t generation) {
        m->videoProgress("waiting-to-retry");
        std::unique_lock<std::mutex> lock(m->lock);
        m->wake.wait_for(lock, std::chrono::milliseconds(100), [this, generation] {
            return !m->running || m->generation != generation;
        });
    };
#ifdef HAVE_STREAM_OBS
    std::unique_ptr<StreamEncoder> stagedEncoder;
    uint64_t stagedTicket = 0, queuedTicket = 0;
    bool askedCpu = false;
    int64_t cutPts = -1, cutAt = 0, triedPts = -1;
    LiveEncodedFrame stagedKey;
#endif
    while (m->running) {
        const bool diagnose = debug_should_output(DEBUG_LEVEL_DEBUG, DEBUG_CATEGORY_VIDEO);
        const auto stamp = [diagnose]() -> uint64_t { return diagnose ? stream_latency_now() : 0; };
        if (diagnose && encoder)
            pipeline.report(m->id, current, revision, encoding, encoder->name(), VideoCaptureProtocol::directUsb(encoding.source.id));
#ifdef HAVE_STREAM_OBS
        std::optional<Impl::Switch> pending;
        bool stageReady = false, allowCpu = false, waitingCpu = false;
#ifdef HAVE_USB_GPU_VIDEO
        std::shared_ptr<UsbPublishLink> stageMedia;
#endif
        {
            std::unique_lock<std::mutex> guard(m->lock);
            if (queuedTicket) {
                if (m->committedTicket == queuedTicket) {
#ifdef HAVE_USB_GPU_VIDEO
                    activeUsb.reset();
#endif
                    encoder = std::move(stagedEncoder); current = m->generation; encoding = m->wanted; ++revision;
                    lastPts = lastKey = stagedKey.pts; lastImage = {}; nextScreenFrameAt = 0; pendingTiming = {};
                    m->videoInputRate.add(monotonicUs()); // Ключ подготовлен заранее, теперь входит в эфир.
                    ++m->encodedFrames; ++m->deliveredFrames; m->encodedBytes += stagedKey.data.size(); m->lastKeyBytes = stagedKey.data.size();
                } else if (m->pending && m->pending->ticket == queuedTicket) {
                    m->wake.wait_for(guard, std::chrono::milliseconds(5)); continue;
                }
                queuedTicket = 0; stagedKey = {};
            }
            pending = m->pending;
            if (pending) {
                stageReady = pending->config.audioInput == AudioInput::Obs ? m->obsPcmReady && (!m->obsVideo.empty() || pending->obsCut >= 0)
                    : pending->pts >= 0 && (pending->config.audioInput != AudioInput::Microphone || m->warmMicReady.load());
#ifdef HAVE_USB_GPU_VIDEO
                if (VideoCaptureProtocol::directUsb(pending->config.source.id) && m->mediaGeneration == pending->ticket) stageMedia = m->usbMedia;
                if (stageMedia && stageMedia->state() != UsbPublishLink::Fallback)
                    stageReady = stageMedia->state() == UsbPublishLink::Hardware &&
                        (pending->config.audioInput != AudioInput::Microphone || m->warmMicReady.load());
#endif
                allowCpu = m->softwareCodec == pending->config.video.codec;
                waitingCpu = m->softwareRequest == pending->ticket;
            }
        }
        const auto ticket = pending ? pending->ticket : 0;
        if (stagedTicket != ticket) {
            stagedTicket = ticket; stagedEncoder.reset(); askedCpu = false; cutPts = triedPts = -1;
        }
        const auto rollback = [this, ticket](const QString& error) {
            QMetaObject::invokeMethod(this, [this, ticket, error] { cancelObsSwitch(ticket, error); });
        };
        if (stageReady && !waitingCpu) {
            auto& target = pending->config;
#ifdef HAVE_USB_GPU_VIDEO
            if (stageMedia && stageMedia->state() == UsbPublishLink::Hardware) {
                if (cutPts < 0) {
                    const std::lock_guard guard(m->lock);
                    if (!m->pending || m->pending->ticket != ticket) continue;
                    const std::lock_guard admission(m->audioAdmission);
                    m->holdAudio = true; cutAt = monotonicUs();
                    cutPts = std::max(lastPts + 1, m->lastAudioPts < 0 ? int64_t(0) : m->lastAudioPts + ObsOpusUs);
                    stageMedia->recover();
                }
                if (monotonicUs() - cutAt >= ObsVideoWaitUs) {
                    rollback(text("Timed out waiting for the new source's key frame.")); queuedTicket = ticket; continue;
                }
                UsbPublishLink::Unit unit;
                if (!stageMedia->take(unit)) { stageMedia->wait(); continue; }
                if (unit.keyRequest != stageMedia->keyRequest() || !unit.fullKey || unit.frame.pts < uint64_t(cutPts)) continue;
                stagedKey = std::move(unit.frame); stagedEpoch = unit.epoch; queuedTicket = ticket;
                QMetaObject::invokeMethod(this, [this, ticket, rev = revision + 1, key = stagedKey] { commitObsSwitch(ticket, rev, key); });
                continue;
            }
#endif
            if (!stagedEncoder) {
                auto candidate = std::make_unique<StreamEncoder>();
                m->videoProgress("probe-linked-source-encoder");
                bool opened = !askedCpu && candidate->open(target, LiveVideoEncoder::Backend::HardwareOnly);
                if (!opened && allowCpu) opened = candidate->open(target, LiveVideoEncoder::Backend::SoftwareOnly);
                if (!opened && !allowCpu && !askedCpu
                    && LiveVideoEncoder::available(LiveVideoEncoder::Backend::SoftwareOnly).contains(target.video.codec)) {
                    const auto details = candidate->error();
                    { const std::lock_guard<std::mutex> guard(m->lock);
                      if (!m->running || !m->pending || m->pending->ticket != ticket) continue;
                      m->softwareRequest = ticket; }
                    askedCpu = true;
                    QMetaObject::invokeMethod(this, [this, ticket, codec = target.video.codec, details] {
                        if (softwareEncodingRequest() != ticket || !m->running) return;
                        emit stateChanged(text("Waiting for permission to encode on the CPU…"));
                        emit softwareEncodingRequested(ticket, LiveVideoEncoder::codecName(codec), details);
                    });
                } else if (!opened || (target.adaptiveQp && !candidate->canSetMaxQp())
                    || (candidate->canSetMaxQp() && !candidate->setMaxQp(target.video.maxQp < 0 ? 51 : target.video.maxQp))) {
                    rollback(text("Could not prepare the video encoder for the new source: %1").arg(candidate->error()));
                    queuedTicket = ticket; continue;
                } else stagedEncoder = std::move(candidate);
            }
            if (stagedEncoder) {
                const bool toObs = target.source.kind == StreamVideoSource::Obs;
                if (cutPts < 0) {
                    const std::lock_guard<std::mutex> guard(m->lock);
                    if (!m->running || !m->pending || m->pending->ticket != ticket) continue;
                    const std::lock_guard<std::mutex> admission(m->audioAdmission);
                    m->holdAudio = true; cutAt = monotonicUs();
                    cutPts = std::max(lastPts + 1, m->lastAudioPts < 0 ? int64_t(0) : m->lastAudioPts + ObsOpusUs);
                    if (toObs) m->pending->obsCut = cutPts;
                    DEBUG_DEBUG(DEBUG_CATEGORY_STREAM, "linked source waiting for key ticket=%llu cut_pts=%lld",
                        (unsigned long long)ticket, (long long)cutPts);
                }
                if (monotonicUs() - cutAt >= ObsVideoWaitUs) {
                    rollback(text("Timed out waiting for the new source's key frame.")); queuedTicket = ticket; continue;
                }
                if (toObs) {
                    const std::lock_guard<std::mutex> guard(m->lock);
                    if (!m->pending || m->pending->ticket != ticket) continue;
                    auto match = m->takeStagedObsVideo(cutPts, monotonicUs());
                    if (match) {
                        m->pending->obsPinned = true;
                        pending->pts = match->pts; pending->nv12 = std::move(match->frame);
                    }
                }
                if (pending->pts >= cutPts && pending->pts > triedPts) {
                    triedPts = pending->pts;
                    QList<LiveEncodedFrame> output;
                    const bool encoded = !pending->nv12.isNull() ? stagedEncoder->encode(pending->nv12, triedPts, true, output)
                        : stagedEncoder->encode(pending->image, triedPts, true, 0, output);
                    if (!encoded) {
                        rollback(stagedEncoder->error()); queuedTicket = ticket; continue;
                    }
                    auto key = std::find_if(output.begin(), output.end(), [&](const auto& k) { return k.key && k.pts >= uint64_t(cutPts); });
                    if (key != output.end()) {
                        stagedKey = *key; queuedTicket = ticket;
                        QMetaObject::invokeMethod(this, [this, ticket, rev = revision + 1, key = *key] { commitObsSwitch(ticket, rev, key); });
                        continue;
                    }
                }
                std::unique_lock<std::mutex> lock(m->lock); m->wake.wait_for(lock, std::chrono::milliseconds(5)); continue;
            }
        }
#endif
        m->videoProgress("waiting-frame");
        StreamPublishConfig config; uint64_t generation, stripFrame = 0; QImage frame; LiveNv12Frame nv12; int64_t capture = -1;
        uint64_t capturedAt = 0, inputAt = 0;
        unsigned strip = 0;
        bool camera = false, screen = false, usb = false;
        { std::unique_lock<std::mutex> lock(m->lock); config = m->wanted; generation = m->generation;
          camera = config.source.kind == StreamVideoSource::Camera;
          screen = config.source.kind == StreamVideoSource::Screen;
          usb = camera && config.stripes && VideoCaptureProtocol::directUsb(config.source.id);
          if (generation == current && encoder && encoder->asyncStrips() && stripeFifo.size()) {
              lock.unlock();
              QString error;
              for (unsigned index = 0; index < encoding.stripes && error.isEmpty(); ++index) {
                  if (!encoder->pendingStripe(index)) continue;
                  QList<LiveEncodedFrame> output;
                  m->videoProgress("poll-async-stripe");
                  if (!encoder->encode(QImage{}, 0, false, index, output)) error = encoder->error();
                  else if (!queueStripes(index, output, stream_latency_now())) error = text("Strip encoder returned an unexpected access unit");
              }
              if (error.isEmpty()) {
                  flushStripes(encoding, generation, diagnose);
                  const auto* head = stripeFifo.front();
                  if (head && head->submitted != head->ready && monotonicUs() - head->queuedAt >= StripeOutputTimeoutUs) {
                      DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "desktop async AMF stalled pts=%llu submitted=%#x ready=%#x queued=%u revision=%u",
                          (unsigned long long)head->pts, head->submitted, head->ready, stripeFifo.size(), revision);
                      error = text("Timed out waiting for encoded video stripes");
                  }
              }
              if (!error.isEmpty()) {
                  DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "desktop async AMF output failed: %s", qPrintable(error));
                  QMetaObject::invokeMethod(this, [this, generation, error] { sourceFailed(generation, error); });
                  waitBeforeRetry(generation); continue;
              }
              lock.lock();
              if (!m->running || generation != m->generation) continue;
          }
#ifdef HAVE_STREAM_OBS
          if (!m->videoReady && config.audioInput == AudioInput::Obs && !m->obsPcmReady) {
              m->wake.wait_for(lock, std::chrono::milliseconds(5)); continue;
          }
#endif
#ifdef HAVE_USB_GPU_VIDEO
          if (m->usbStartup == UsbStartup::ReleaseEncoder) {
              m->usbStartup = UsbStartup::OpenCapture;
              lock.unlock();
              // На RX 480 второй H.264 1080p60 может получить AMF_ENCODER_NOT_PRESENT, пока занят первый.
              const auto start = monotonicUs();
              encoder.reset(); stripeFifo = {}; current = 0;
              DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "USB GPU switch released local encoder generation=%llu elapsed_us=%lld",
                  (unsigned long long)generation, (long long)(monotonicUs() - start));
              QMetaObject::invokeMethod(this, [this, generation] {
                  if (!m->running || generation != m->generation) return;
                  if (!openSource(this->config())) sourceFailed(generation, text("Could not open the selected video source"), true);
              });
              continue;
          }
          if (m->usbStartup == UsbStartup::OpenCapture) {
              m->wake.wait_for(lock, std::chrono::milliseconds(10)); continue;
          }
          auto media = camera && m->mediaGeneration == generation ? m->usbMedia : nullptr;
          if (media && media->state() != UsbPublishLink::Fallback) {
              if (media->state() == UsbPublishLink::Opening) {
                  if (openingUsb != media) { openingUsb = media; openStarted = monotonicUs(); }
                  lock.unlock();
                  if (monotonicUs() - openStarted >= 4500000) {
                      DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "USB GPU startup timed out generation=%llu, resuming raw capture", (unsigned long long)generation);
                      media->setState(UsbPublishLink::Fallback);
                  } else media->wait();
                  continue;
              }
              openingUsb.reset();
              const bool reconfigured = activeUsb == media && current != generation;
              if (reconfigured) {
                  current = generation; encoding = config; remoteRateAt = 0;
                  DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "USB GPU reuses capture generation=%llu bitrate=%d", (unsigned long long)generation, config.video.bitrate);
              }
              if (activeUsb != media) {
                  const bool staged = current == generation && !encoder && stagedEpoch;
                  activeUsb = media; encoder.reset(); stripeFifo = {}; current = generation; encoding = config; pipeline = {};
                  if (!staged) revision = revision ? revision + 1 : config.video == initial.video ? 1 : 2;
                  remoteCounts = staged ? media->counts() : UsbPublishLink::Counts{};
                  remoteNext = 0; remoteEpoch = staged ? stagedEpoch : 0; stagedEpoch = 0;
                  remoteRateAt = 0; waitingRemoteKey = !staged;
                  remoteApplied = remoteRejected = 0;
                  m->videoReady = true; m->cameraQueue.reset(); m->wake.notify_all();
                  DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "desktop Direct USB GPU publisher generation=%llu revision=%u codec=%d stripes=%u",
                      (unsigned long long)generation, revision, config.video.codec, config.stripes);
              }
              const auto totals = media->counts();
              m->captureDrops += totals.dropped - remoteCounts.dropped;
              m->captureUsbErrors += totals.usbErrors - remoteCounts.usbErrors;
              m->capturedFrames += totals.captured - remoteCounts.captured;
              if (const unsigned converted = totals.converted - remoteCounts.converted) {
                  m->convertedFrames += converted;
                  m->videoInputRate.add(monotonicUs(), converted);
              }
              if (const unsigned encoded = totals.encoded - remoteCounts.encoded) m->encodedFrames += encoded;
              remoteCounts = totals;
              lock.unlock();
              if (diagnose) pipeline.report(m->id, current, revision, encoding, QStringLiteral("USB-GPU"), true);
              const auto now = monotonicUs();
              if (now >= remoteRateAt) {
                  remoteRateAt = now + 100000;
                  int rate = gui_stream_publish_video_rate(m->id, config.automaticBitrate, config.video.bitrate,
                      std::min(config.video.bitrate, std::max(250000, int(config.stripes)*StreamVideoStripes::MinBitrate)));
                  if (rate <= 0) { waitBeforeRetry(generation); continue; }
                  if (reconfigured || rate != media->target().bitrate) media->setBitrate(rate);
                  stream_publisher_status status{};
                  if (!waitingRemoteKey && gui_stream_publish_status(m->id, status) && status.need_key) {
                      media->recover(); waitingRemoteKey = true; remoteNext = 0;
                  }
              }
              const auto target = media->target();
              if (!config.automaticBitrate && remoteRejected != target.request && media->rejected(target.request)) {
                  remoteRejected = target.request;
                  DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "USB encoder rejected manual bitrate=%d request=%u, restoring confirmed settings",
                      target.bitrate, target.request);
                  QMetaObject::invokeMethod(this, [this, generation] {
                      sourceFailed(generation, text("The hardware encoder rejected the new bitrate."));
                  });
              }
              UsbPublishLink::Unit unit;
              if (!media->take(unit)) { m->videoProgress("waiting-encoded-USB"); media->wait(); continue; }
              if (diagnose) {
                  pipeline.queue(unit.encoded, unit.enqueued, stamp(), unit.depth);
                  pipeline.input(unit.captured, unit.ready, unit.submitted, !unit.index, config.stripes && unit.index+1 == config.stripes);
                  pipeline.range(VideoPipelineReport::Encode, unit.submitted, unit.encoded);
              }
              if (unit.keyRequest != media->keyRequest()) { remoteNext = 0; waitingRemoteKey = true; continue; }
              if (remoteEpoch != unit.epoch) {
                  if (remoteEpoch) ++revision;
                  remoteEpoch = unit.epoch; waitingRemoteKey = true; remoteNext = 0;
              }
              if (!unit.index) {
                  remoteNext = 0; remotePts = unit.frame.pts; remoteBytes = 0;
                  if (waitingRemoteKey && !unit.fullKey) continue;
              }
              if (unit.index != remoteNext || unit.frame.pts != remotePts || (waitingRemoteKey && !unit.fullKey)) continue;
              { const std::lock_guard guard(m->lock); if (!m->running || generation != m->generation || m->usbMedia != media) continue; }
              const auto format = outputFormat(config, revision);
              const bool last = unit.index+1 == std::max(1u, config.stripes);
              const stream_latency_source timing{unit.captured, unit.ready, unit.submitted, unit.encoded, 0};
              const bool timed = diagnose || unit.frame.pts >= nextTiming;
              m->videoProgress("publish-encoded-USB");
              bool admitted;
              if (config.stripes) admitted = feedStrip(format, unit.index, unit.frame, unit.fullKey, timed ? &timing : nullptr, diagnose);
              else {
                  m->encodedBytes += unit.frame.data.size();
                  StreamPublishFeedTiming feedTiming;
                  admitted = gui_stream_publish_feed(m->id, true, unit.frame.pts, unit.frame.key, unit.frame.data, &format,
                      timed ? &timing : nullptr, diagnose ? &feedTiming : nullptr) == 1;
                  if (diagnose) pipeline.feed(feedTiming);
                  if (!admitted) ++m->videoFeedRefused;
              }
              if (!admitted) { media->recover(); waitingRemoteKey = true; remoteNext = 0; continue; }
              ++remoteNext; remoteBytes += unit.frame.data.size();
              if (last) {
                  if (timed) nextTiming = unit.frame.pts + STREAM_LATENCY_PERIOD_US;
                  if (unit.fullKey) waitingRemoteKey = false;
                  if (remoteApplied != unit.rate.request) {
                      remoteApplied = unit.rate.request;
                      qp.reset(config.video.maxQp, unit.rate.bitrate, config.adaptiveQp, now);
                      DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "USB publisher accepted encoder bitrate=%d request=%u revision=%u full_key=%d",
                          unit.rate.bitrate, remoteApplied, revision, unit.fullKey);
                  }
                  accepted(config,generation,unit.frame.pts,unit.fullKey,remoteBytes,remoteApplied == target.request);
                  assembled(generation, unit.frame.pts, unit.captured, unit.encoded, diagnose);
                  const int limit = qp.update(remoteBytes, now); media->setQp(limit); m->videoMaxQp = limit;
                  std::lock_guard guard(m->lock);
                  if (generation == m->generation) {
                      m->framePts = unit.frame.pts; m->frameCaptured = unit.captured; m->frameInput = unit.submitted;
                  }
                  remoteNext = 0;
              }
              continue;
          }
          if (activeUsb) { activeUsb.reset(); current = 0; lastKey = -VideoKeyPeriodUs; qpGeneration = 0; pipeline = {}; }
#endif
          const int64_t now = monotonicUs();
          // Только экран повторяет последний кадр. Камера и OBS задают ритм приходом данных.
          if (screen && generation == current && nextScreenFrameAt > now) {
              const auto at = stamp();
              const bool alreadyReady = diagnose && !m->frame.isNull();
              if (stripeFifo.size()) waitStripePoll(lock, std::min(nextScreenFrameAt - now, StripePollUs));
              else m->wake.wait_for(lock, std::chrono::microseconds(nextScreenFrameAt - now));
              const auto end = stamp();
              pipeline.range(VideoPipelineReport::Pace, at, end);
              if (alreadyReady) pipeline.range(VideoPipelineReport::PaceReady, at, end);
              continue;
          }
#ifdef HAVE_STREAM_OBS
          if (config.source.kind == StreamVideoSource::Obs) {
              if (auto match = m->takeObsVideo(lastPts, now)) {
                  capture = match->pts; capturedAt = capture + m->origin; inputAt = match->received; nv12 = std::move(match->frame);
              }
          } else
#endif
          if (!camera && m->frameGeneration == generation) {
              frame = std::move(m->frame);
              capture = m->framePts; capturedAt = m->frameCaptured; inputAt = m->frameInput;
          } }
        if (usbGeneration != generation) {
            if (usbFrame) { lastPts = usbPts; lastKey = -VideoKeyPeriodUs; }
            usbFrame = 0; usbGeneration = generation;
            pendingTiming = {};
            stripeFifo = {}; fifoFull = false;
        }
        // Размер кадра точнее QScreen при HiDPI и единственный доступный после выбора Wayland portal.
        if (config.source.kind == StreamVideoSource::Screen && !frame.isNull() && config.source.size != frame.size()) {
            QSize size = stream_video_screen_size(frame.size(), config.nativeSize ? 4096 : std::min(config.video.width, config.video.height));
            if (size.isEmpty()) {
                DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "desktop screen invalid captured size=%dx%d", frame.width(), frame.height());
                QMetaObject::invokeMethod(this, [this, generation] { sourceFailed(generation, text("Invalid stream video dimensions")); });
                continue;
            }
            config.source.size = frame.size();
            config.video.width = size.width(); config.video.height = size.height();
            if (config.automaticBitrate) config.video.bitrate = std::clamp(size.width() * size.height() * config.video.fps / 11,
                std::max(250000, int(config.stripes) * StreamVideoStripes::MinBitrate), 16000000);
            DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "desktop screen size resolved source=%s raw=%dx%d target=%dx%d native=%d generation=%llu",
                qPrintable(config.source.name), frame.width(), frame.height(), size.width(), size.height(), config.nativeSize,
                (unsigned long long)generation);
            QMetaObject::invokeMethod(this, [this, generation, config] {
                if (generation == m->generation && m->running && reconfigure(config)) emit sourcesChanged();
            });
            // GUI изменяет конфигурацию и возвращает последний preview frame уже с новым поколением.
            std::unique_lock<std::mutex> lock(m->lock);
            m->wake.wait_for(lock, std::chrono::milliseconds(100), [this, generation] { return !m->running || m->generation != generation; });
            continue;
        }
        if (config.source.kind == StreamVideoSource::Screen && config.source.size.isEmpty() && frame.isNull()) {
            std::unique_lock<std::mutex> lock(m->lock); m->wake.wait_for(lock, std::chrono::milliseconds(5)); continue;
        }
        // Пока USB-кадр в работе, не опрашиваем общий publisher ради следующей полосы и не меняем bitrate посередине кадра.
        const auto rateAt = !usbFrame ? stamp() : 0;
        if (!usbFrame) m->videoProgress("publisher-rate");
        int target = usbFrame || stripeFifo.size() ? encoding.video.bitrate : gui_stream_publish_video_rate(m->id, config.automaticBitrate, config.video.bitrate,
            std::min(config.video.bitrate, std::max(250000, int(config.stripes) * StreamVideoStripes::MinBitrate)));
        pipeline.range(VideoPipelineReport::Rate, rateAt, stamp());
        if (target < 0) { waitBeforeRetry(generation); continue; }
        StreamPublishConfig requested = config; requested.video.bitrate = target;
        bool rateChange = target != encoding.video.bitrate && (generation != failedRateGeneration
            || target != failedBitrate || monotonicUs() >= retryRateAt);
        if (generation != current || (rateChange && !usbFrame)) {
            bool adapting = encoder && current == generation;
            auto comparable = requested.video; comparable.bitrate = encoding.video.bitrate;
            bool onlyBitrate = encoder && comparable == encoding.video && config.source.sameSource(encoding.source)
                && config.inputFps() == encoding.inputFps() && (!encoder->asyncStrips() || current == generation);
            if (onlyBitrate && (!config.adaptiveQp || encoder->canSetMaxQp())
                && (requested.video == encoding.video || encoder->setBitrate(target))) {
                current = generation; encoding = requested;
                { std::lock_guard<std::mutex> guard(m->lock);
                  if (m->generation == generation) { m->good = config; m->hasGood = true; m->confirmedGeneration = generation; } }
                QMetaObject::invokeMethod(this, [this, generation] {
                    if (m->running && generation == m->generation) { emit configurationChanged(); emit stateChanged(text("Live")); }
                });
            } else {
                auto candidate = std::make_unique<StreamEncoder>();
                m->videoProgress(config.stripes ? "open-stripe-encoders" : "open-hardware-encoder");
                bool opened = candidate->open(requested, LiveVideoEncoder::Backend::HardwareOnly);
                if (!opened && (config.stripes ? LiveVideoEncoder::hasEncoder(stripedSoftwareEncoder(config.video.codec))
                    : LiveVideoEncoder::available(LiveVideoEncoder::Backend::SoftwareOnly).contains(config.video.codec))) {
                    QString details = candidate->error();
                    std::unique_lock<std::mutex> lock(m->lock);
                    if (!m->running || generation != m->generation) continue;
                    if (m->softwareCodec != config.video.codec && !adapting) {
                        m->softwareRequest = generation;
                        m->videoProgress("waiting-cpu-consent");
                        DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "desktop CPU confirmation required generation=%llu codec=%d stripes=%u reason=%s",
                            (unsigned long long)generation, config.video.codec, config.stripes, qPrintable(details));
                        QMetaObject::invokeMethod(this, [this, generation, codec = config.video.codec, details] {
                            if (softwareEncodingRequest() != generation || !m->running) return;
                            emit stateChanged(text("Waiting for permission to encode on the CPU…"));
                            emit softwareEncodingRequested(generation, LiveVideoEncoder::codecName(codec), details);
                        });
                        m->wake.wait(lock, [this, generation] {
                            return !m->running || m->generation != generation || m->softwareRequest != generation;
                        });
                    }
                    if (!m->running || generation != m->generation) continue;
                    bool allowSoftware = m->softwareCodec == config.video.codec;
                    lock.unlock();
                    m->videoProgress("open-software-encoder");
                    if (allowSoftware)
                        opened = candidate->open(requested, LiveVideoEncoder::Backend::SoftwareOnly);
                }
                if (adapting && (!opened || (config.adaptiveQp && !candidate->canSetMaxQp()))) {
                    failedRateGeneration = generation; failedBitrate = target; retryRateAt = monotonicUs() + 5000000;
                    DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "desktop automatic bitrate replacement failed id=%llu target=%d keep=%d"
                        " opened=%d adaptive_qp=%d retry_ms=5000: %s",
                        (unsigned long long)m->id, target, encoding.video.bitrate, opened, config.adaptiveQp, qPrintable(candidate->error()));
                    continue;
                }
                if (!opened) {
                    QString error = config.stripes ? text("Could not start low latency encoding with %1: %2")
                        .arg(LiveVideoEncoder::codecName(config.video.codec), candidate->error())
                        : text("Could not start video encoding for %1. Choose another codec or video mode.").arg(LiveVideoEncoder::codecName(config.video.codec));
                    QMetaObject::invokeMethod(this, [this, generation, error] { sourceFailed(generation, error); });
                    waitBeforeRetry(generation);
                    continue;
                }
                if (config.adaptiveQp && !candidate->canSetMaxQp()) {
                    DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "desktop QP adaptation unavailable encoder=%s", qPrintable(candidate->name()));
                    QMetaObject::invokeMethod(this, [this, generation] {
                        sourceFailed(generation, text("QP adaptation is unavailable for this encoder. Disable adaptation or choose another codec."));
                    });
                    waitBeforeRetry(generation); continue;
                }
                // Начальный формат publisher уже зарегистрирован; уточнение размера требует новой revision даже до первого KEY.
                revision = revision ? revision + 1 : requested.video == initial.video ? 1 : 2;
                m->videoProgress("replace-encoder");
                encoder = std::move(candidate); current = generation; encoding = requested; lastImage = {}; lastKey = -VideoKeyPeriodUs;
                stripeFifo = {}; fifoFull = false;
                if (encoder->asyncStrips()) DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "desktop async AMF FIFO ready stripes=%u capacity=%u revision=%u",
                    config.stripes, LiveVideoEncoder::AsyncStripeFrames, revision);
                { std::lock_guard<std::mutex> guard(m->lock);
                  if (!m->running || generation != m->generation) continue;
                  m->videoReady = true; }
                m->wake.notify_all();
                DEBUG_INFO(DEBUG_CATEGORY_VIDEO,
                    "desktop video prepared generation=%llu revision=%u encoder=%s target_bps=%d auto_adjustment=%d cadence=%s",
                    (unsigned long long)generation, revision, qPrintable(encoder->name()), target, adapting, screen ? "screen-timer" : "input");
            }
        }
        if (qpGeneration != current || qpBitrate != encoding.video.bitrate) {
            qp.reset(config.video.maxQp, encoding.video.bitrate, config.adaptiveQp, monotonicUs());
            if (encoder->canSetMaxQp() && !encoder->setMaxQp(config.video.maxQp < 0 ? 51 : config.video.maxQp)) {
                QString error = encoder->error();
                QMetaObject::invokeMethod(this, [this, generation, error] { sourceFailed(generation, error); });
                waitBeforeRetry(generation); continue;
            }
            qpGeneration = current; qpBitrate = encoding.video.bitrate; m->videoMaxQp = qp.limit();
            DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "desktop QP control encoder=%s base=%d adaptive=%d target_bps=%d step=1 interval_ms=2000",
                qPrintable(encoder->name()), config.video.maxQp, config.adaptiveQp, encoding.video.bitrate);
        }
#ifdef HAVE_STREAM_OBS
        if (!nv12.isNull() && monotonicUs() - int64_t(inputAt) >= ObsVideoWaitUs) {
            const std::lock_guard<std::mutex> guard(m->lock); ++m->obsStats.timeoutDrops; ++m->obsVideoDrops; ++skipped; continue;
        }
#endif
        bool releaseCamera = false;
        const auto releaseSlot = qScopeGuard([&] {
            if (!releaseCamera) return;
            std::lock_guard<std::mutex> guard(m->lock);
            if (generation == m->generation) m->cameraQueue.finish(stripFrame);
        });
        if (camera) {
            std::unique_lock<std::mutex> lock(m->lock);
            if (!m->running || m->generation != generation) continue;
            auto part = m->cameraQueue.take();
            if (!part) {
                m->videoProgress(usbFrame ? "waiting-camera-stripe" : "waiting-camera-frame");
                const auto at = stamp();
                const auto ready = [&] {
                    if (!m->running || m->generation != generation || m->cameraQueue.hasPart()) return true;
#ifdef HAVE_STREAM_OBS
                    return !pending && m->pending.has_value();
#else
                    return false;
#endif
                };
#ifdef HAVE_STREAM_OBS
                // Пока идёт переключение, также проверяем отдельные условия готовности связанных аудио и видео.
                if (pending && !stripeFifo.size()) m->wake.wait_for(lock, std::chrono::milliseconds(20), ready);
                else
#endif
                if (stripeFifo.size()) waitStripePoll(lock, StripePollUs);
                else m->wake.wait(lock, ready);
                pipeline.range(usbFrame ? VideoPipelineReport::StripeWait : VideoPipelineReport::FrameWait, at, stamp());
                continue;
            }
            stripFrame = part->number; releaseCamera = part->last;
            lock.unlock();
            if (part->aborted) {
                const bool started = usbFrame == stripFrame && usbNext > 0 && usbAdmitted;
                DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "USB encoder capture abort frame=%llu processed_stripes=%u keep_references=%d",
                    (unsigned long long)stripFrame, part->index, started);
                if (started) {
                    if (encoder->asyncStrips()) {
                        if (auto* queued = stripeFifo.find(usbPts)) queued->prefix = usbNext;
                        flushStripes(config, generation, diagnose);
                    } else lastPts = usbPts;
                    // Периодический KEY сдвигает фазу только если полоса уже была подана.
                    if (usbKeys != (1u << config.stripes) - 1)
                        stripeSchedule.submitted(usbPts, config.stripes, usbKeys & ((1u << usbNext) - 1));
                }
                usbFrame = 0; ++skipped; continue;
            }
            strip = part->index; capture = part->pts; capturedAt = part->captured; inputAt = part->input;
            frame = std::move(part->image);
            if (!strip && (capture <= lastPts || monotonicUs() - m->origin - capture > VideoCaptureMaxFrameAgeUs)) {
                ++m->staleCameraDrops;
                DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "desktop raw camera frame skipped frame=%llu pts=%lld last_pts=%lld age_us=%lld reason=stale",
                    (unsigned long long)stripFrame, (long long)capture, (long long)lastPts, (long long)(monotonicUs() - m->origin - capture));
                releaseCamera = true; ++skipped; continue;
            }
        }
        const bool freshInput = !frame.isNull() || !nv12.isNull();
        if (!usb && freshInput) {
            if (!screen && !camera && capture <= lastPts) { ++skipped; continue; }
            lastImage = std::move(frame);
            imageCaptured = capturedAt; imageInput = inputAt;
            m->convertedFrames++;
        } else if (!usb) {
            if (!screen || lastImage.isNull()) {
                const auto at = stamp();
                std::unique_lock<std::mutex> lock(m->lock);
                if (stripeFifo.size()) waitStripePoll(lock, StripePollUs);
                else m->wake.wait_for(lock, std::chrono::milliseconds(5));
                pipeline.range(VideoPipelineReport::FrameWait, at, stamp());
                continue;
            }
            m->repeatedFrames++;
        }
        m->videoProgress("publisher-status");
        int64_t now = monotonicUs(), pts = screen ? now - m->origin : capture;
        if (screen) nextScreenFrameAt = now + 1000000 / config.video.fps;
        bool needsKey = false;
        if (!usb || !strip) {
            const auto at = stamp();
            stream_publisher_status status; needsKey = gui_stream_publish_status(m->id, status) && status.need_key;
            pipeline.range(VideoPipelineReport::Status, at, stamp());
        }
        const bool asyncStrips = encoder->asyncStrips();
        const int64_t newestPts = asyncStrips ? std::max(lastPts, lastAsyncPts) : lastPts;
        const uint64_t inputPts = std::max(newestPts + 1, pts);
        const bool timeFrame = diagnose || inputPts >= nextTiming;
        const auto format = outputFormat(config, revision);
        const unsigned allKeys = (1u << config.stripes) - 1;
        auto stripeKeys = [&](uint64_t framePts) {
            if (needsKey || lastKey < 0) return asyncStrips && stripeFifo.hasKey(allKeys) ? 0u : allKeys;
            return stripeSchedule.keys(framePts, config.stripes);
        };
        uint64_t frameBytes = 0;
        const auto scheduleStripeKey = [&](uint64_t framePts, unsigned keys) {
            if (!keys) return;
            const auto interval = VideoKeyPeriodUs / config.stripes;
            DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "desktop stripe KEY id=%llu revision=%u pts=%llu mask=%#x next_interval_us=%lld async=%d",
                (unsigned long long)m->id, revision, (unsigned long long)framePts, keys, (long long)interval, asyncStrips);
            stripeSchedule.submitted(framePts, config.stripes, keys);
        };
        auto acceptedStripes = [&](uint64_t framePts, unsigned keys, uint64_t bytes) {
            accepted(config, generation, framePts, keys == allKeys, bytes);
            scheduleStripeKey(framePts, keys);
        };
        const auto startAsyncFrame = [&](uint64_t framePts, unsigned keys) {
            const auto captured = camera ? (usb ? capturedAt : imageCaptured) : 0;
            if (!stripeFifo.append(framePts, monotonicUs(), captured, keys)) {
                if (!fifoFull) DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "desktop async AMF FIFO full capacity=%u; skipping new raw frames",
                    LiveVideoEncoder::AsyncStripeFrames);
                fifoFull = true; ++m->stripeQueueDrops; return false;
            }
            if (std::exchange(fifoFull, false)) DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "desktop async AMF FIFO resumed queued=%u", stripeFifo.size());
            lastAsyncPts = framePts;
            if (!usb) scheduleStripeKey(framePts, keys);
            return true;
        };
        auto publishStrip = [&](const QImage& image, unsigned index, uint64_t stripPts, unsigned keys, uint64_t& bytes, QString& error) {
            const bool traceUsb = usb && debug_should_output(DEBUG_LEVEL_TRACE, DEBUG_CATEGORY_VIDEO);
            const bool timed = usb ? usbTimed : timeFrame;
            const uint64_t started = traceUsb || timed || diagnose ? stream_latency_now() : 0;
            uint64_t input = usb ? inputAt : imageInput, captured = usb ? capturedAt : imageCaptured;
            if (captured > input) captured = 0;
            if (asyncStrips) {
                auto* queued = stripeFifo.find(stripPts);
                if (!queued || queued->discarded) return true; // Ранее отменён при отказе публикации.
                queued->submitted |= 1u << index;
                if (timed && input) queued->timing[index] = {captured, input, started, 0, 0};
            }
            if (diagnose && (usb || (!index && freshInput))) pipeline.input(captured, input, started, !index, usb && index + 1 == config.stripes);
            m->videoProgress("encode-stripe");
            QList<LiveEncodedFrame> output;
            const bool forceKey = keys & (1u << index);
            if (!index) m->videoInputRate.add(monotonicUs());
            const bool ok = encoder->encode(image, stripPts, forceKey, index, output);
            const uint64_t encodedAt = started || camera || asyncStrips ? stream_latency_now() : 0;
            if (diagnose) pipeline.range(VideoPipelineReport::Encode, started, encodedAt);
            if (!ok) { error = encoder->error(); return false; }
            if (asyncStrips) {
                if (!queueStripes(index, output, encodedAt)) {
                    error = text("Strip encoder returned an unexpected access unit"); return false;
                }
                flushStripes(config, generation, diagnose); return true;
            }
            if (output.size() != 1 || output.front().pts != stripPts || output.front().key != forceKey) {
                DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "desktop stripe unexpected encoder output pts=%llu stripe=%u requested_key=%d units=%d actual_key=%d",
                    (unsigned long long)stripPts, index + 1, forceKey, int(output.size()), !output.isEmpty() && output.front().key);
                error = text("Strip encoder returned an unexpected access unit"); return false;
            }
            const auto& encoded = output.front();
            if (camera && index + 1 == config.stripes) assembled(generation, stripPts, captured, encodedAt, diagnose);
            bytes += encoded.data.size();
            const stream_latency_source timing{captured, input, started, encodedAt, 0};
            const bool admitted = feedStrip(format, index, encoded, keys == allKeys, timed && input ? &timing : nullptr, diagnose);
            if (traceUsb) {
                const auto fedAt = monotonicUs();
                DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "USB encoder frame=%llu pts=%llu stripe=%u/%u admitted=%d encode_us=%lld feed_us=%lld age_us=%lld",
                    (unsigned long long)stripFrame, (unsigned long long)stripPts, index + 1, config.stripes, admitted,
                    (long long)(encodedAt - started), (long long)(fedAt - encodedAt), (long long)(fedAt - m->origin - capture));
            }
            return admitted;
        };
        if (usb) {
            if (!strip) {
                if (usbFrame) {
                    DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "USB encoder unexpected unfinished frame=%llu strips=%u before frame=%llu",
                        (unsigned long long)usbFrame, usbNext, (unsigned long long)stripFrame);
                    if (asyncStrips) discardStripes("unfinished USB frame");
                    else { lastPts = usbPts; lastKey = -VideoKeyPeriodUs; }
                }
                usbFrame = stripFrame; usbNext = 0; usbBytes = 0;
                usbPts = std::max<int64_t>(newestPts + 1, capture);
                usbTimed = diagnose || usbPts >= nextTiming;
                if (usbTimed) nextTiming = usbPts + STREAM_LATENCY_PERIOD_US;
                usbKeys = stripeKeys(usbPts);
                usbAdmitted = !asyncStrips || startAsyncFrame(usbPts, usbKeys);
            }
            if (usbFrame != stripFrame || usbNext != strip) {
                DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "USB encoder missing stripe frame=%llu stripe=%u expected_frame=%llu expected=%u",
                    (unsigned long long)stripFrame, strip, (unsigned long long)usbFrame, usbNext);
                usbAdmitted = false;
                if (asyncStrips) discardStripes("missing USB stripe");
                else lastKey = -VideoKeyPeriodUs;
                continue;
            }
            ++usbNext;
            QString error;
            if (usbAdmitted) usbAdmitted = publishStrip(frame, strip, usbPts, usbKeys, usbBytes, error);
            if (!error.isEmpty()) {
                if (asyncStrips) discardStripes("USB encode error");
                DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "USB stripe encode failed frame=%llu stripe=%u: %s",
                    (unsigned long long)stripFrame, strip, qPrintable(error));
                QMetaObject::invokeMethod(this, [this, generation, error] { sourceFailed(generation, error); });
            }
            if (usbNext < config.stripes) continue;
            if (asyncStrips) {
                if (usbAdmitted) { ++m->convertedFrames; scheduleStripeKey(usbPts, usbKeys); }
                else ++skipped;
            }
            else if (usbAdmitted) { ++m->convertedFrames; ++m->encodedFrames; acceptedStripes(usbPts, usbKeys, usbBytes); }
            else { lastPts = usbPts; lastKey = -VideoKeyPeriodUs; ++skipped; }
            usbFrame = 0; frameBytes = usbBytes;
        } else if (config.stripes) {
            if (timeFrame) nextTiming = inputPts + STREAM_LATENCY_PERIOD_US;
            QImage canvas = lastImage;
            const QSize size(format.width, format.height);
            if (canvas.size() != size) {
                const auto at = stamp();
                canvas = fitLiveRgb32(lastImage, size, true);
                pipeline.range(VideoPipelineReport::Fit, at, stamp());
            }
            bool complete = !canvas.isNull();
            const unsigned keys = stripeKeys(inputPts);
            QString error;
            if (!complete) error = text("Stream video frame allocation failed");
            if (complete && asyncStrips && !startAsyncFrame(inputPts, keys)) { ++skipped; continue; }
            for (unsigned stripe = 0; complete && stripe < config.stripes; ++stripe) {
                const int top = encoder->top(stripe), height = encoder->bottom(stripe) - top;
                const QImage strip(canvas.constScanLine(top), canvas.width(), height, canvas.bytesPerLine(), canvas.format());
                complete = publishStrip(strip, stripe, inputPts, keys, frameBytes, error);
            }
            if (complete && !asyncStrips) { m->encodedFrames++; acceptedStripes(inputPts, keys, frameBytes); }
            else if (!complete) {
                // Уже переданные полосы остаются в потоке, но следующий полный KEY отменяет незавершённый кадр.
                if (asyncStrips) discardStripes("frame encode error");
                else { lastPts = inputPts; lastKey = -VideoKeyPeriodUs; }
                ++skipped;
                if (!error.isEmpty()) {
                    DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "desktop stripe encode failed pts=%llu: %s",
                        (unsigned long long)inputPts, qPrintable(error));
                    QMetaObject::invokeMethod(this, [this, generation, error] { sourceFailed(generation, error); });
                }
            }
        } else {
            QList<LiveEncodedFrame> output;
            const bool key = pts - lastKey >= VideoKeyPeriodUs || needsKey;
            if (timeFrame && imageInput) {
                nextTiming = inputPts + STREAM_LATENCY_PERIOD_US;
                pendingTiming[timingSlot++ % pendingTiming.size()] = {inputPts,
                    {imageCaptured <= imageInput ? imageCaptured : 0, imageInput, stream_latency_now(), 0, 0}};
            }
            m->videoProgress("encode-frame");
            const auto at = stamp();
            if (diagnose && freshInput) pipeline.input(imageCaptured, imageInput, at, true, false);
            m->videoInputRate.add(monotonicUs());
            const bool ok = nv12.isNull() ? encoder->encode(lastImage, inputPts, key, 0, output) : encoder->encode(nv12, inputPts, key, output);
            pipeline.range(VideoPipelineReport::Encode, at, stamp());
            if (!ok) {
                QString error = encoder->error(); QMetaObject::invokeMethod(this, [this, generation, error] { sourceFailed(generation, error); }); continue;
            }
            m->encodedFrames += output.size();
            m->videoProgress("publish-frame");
            for (const auto& encoded : output) {
                frameBytes += encoded.data.size(); m->encodedBytes += encoded.data.size();
                if (encoded.key) m->lastKeyBytes = encoded.data.size();
                auto timed = std::find_if(pendingTiming.begin(), pendingTiming.end(), [&](const VideoTiming& t) {
                    return t.marks.input && t.pts == encoded.pts;
                });
                if (timed != pendingTiming.end()) timed->marks.encoded = stream_latency_now();
                StreamPublishFeedTiming feedTiming;
                const int admitted = gui_stream_publish_feed(m->id, true, encoded.pts, encoded.key, encoded.data, &format,
                    timed != pendingTiming.end() ? &timed->marks : nullptr, diagnose ? &feedTiming : nullptr);
                if (diagnose) pipeline.feed(feedTiming);
                if (admitted == 1)
                    accepted(config, generation, encoded.pts, encoded.key, encoded.data.size());
                else { ++m->videoFeedRefused; ++skipped; }
                if (timed != pendingTiming.end()) *timed = {};
            }
        }
        const int previousQp = qp.limit(), selectedQp = qp.update(frameBytes, monotonicUs());
        if (selectedQp != previousQp) {
            if (!encoder->setMaxQp(selectedQp)) {
                QString error = encoder->error();
                QMetaObject::invokeMethod(this, [this, generation, error] { sourceFailed(generation, error); });
                waitBeforeRetry(generation); continue;
            }
            m->videoMaxQp = selectedQp;
            DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "desktop QP adapted encoder=%s previous=%d selected=%d base=%d actual_bps=%llu target_bps=%d",
                qPrintable(encoder->name()), previousQp, selectedQp, config.video.maxQp,
                (unsigned long long)qp.bitrate(), encoding.video.bitrate);
        }
        if (now - report >= 1000000) {
            DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "desktop capture generation=%llu encoded=%u skipped=%u frame_age=%lldus encoder=%s",
                (unsigned long long)generation, count, skipped, (long long)(screen ? 0 : now - m->origin - capture), qPrintable(encoder->name()));
            report = now; count = skipped = 0;
        }
        m->videoProgress("release-frame");
    }
    m->videoProgress("close-encoder");
    encoder.reset();
    m->videoProgress("stopped");
    DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "desktop video worker stopped");
#else
    Q_UNUSED(initial);
#endif
}

void StreamPublishEngine::tick() {
    updateMicPreview();
    if (m_micWait == MicWait::Start) startMicrophone();
#ifdef HAVE_STREAM_OBS
    if (m->running && m->obsSession) {
        const auto now = monotonicUs();
        const std::lock_guard<std::mutex> guard(m->lock);
        m->expireObsVideo(now);
        if (now - m->obsReportAt >= 1000000) {
            const auto& s = m->obsStats;
            const auto drops = s.timeoutDrops + s.gapDrops + s.memoryDrops;
            const auto wait = m->obsVideo.empty() ? int64_t(0) : now - m->obsVideo.front().received;
            const auto level = drops != m->obsReportDrops ? DEBUG_LEVEL_WARN : DEBUG_LEVEL_DEBUG;
            if (debug_should_output(level, DEBUG_CATEGORY_STREAM))
                debug_output(level, DEBUG_CATEGORY_STREAM, __func__, __FILE__, __LINE__,
                    "OBS sync session=%llu queued=%zu bytes=%zu wait_us=%lld audio_in_us=%lld video_in_us=%lld timeout=%llu gap=%llu memory=%llu",
                    (unsigned long long)m->obsSession, m->obsVideo.size(), s.bytes, (long long)wait, (long long)s.audioAgeUs,
                    (long long)s.videoAgeUs, (unsigned long long)s.timeoutDrops, (unsigned long long)s.gapDrops, (unsigned long long)s.memoryDrops);
            m->obsReportAt = now; m->obsReportDrops = drops;
        }
    }
#endif
    if (!active()) { updatePreviewSource(); return; }
    if (!finishStop()) return;
    if (!m->running) m_microphone.release();
    stream_publisher_status status;
    if (!gui_stream_publish_status(m->id, status)) {
        stop();
        if (!finishStop()) return;
        m_timer.setInterval(100);
        m_microphone.release(); m->id = 0; m->group.clear(); emit stateChanged(text("Chat service is stopped")); return;
    }
    { std::lock_guard<std::mutex> guard(m->lock); m->stats = status; m->sampleVideoHealth(monotonicUs()); }
    const int64_t bitrateNow = monotonicUs(), bitrateElapsed = bitrateNow - m->bitrateAt;
    if (bitrateElapsed >= 1000000) {
        const uint64_t encodedBytes = m->encodedBytes.load();
        m->videoBitrate = (encodedBytes - m->bitrateBytes) * 8000000 / bitrateElapsed;
        DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "desktop video bitrate id=%llu actual_bps=%llu target_bps=%d bytes=%llu interval_us=%lld "
            "last_key_bytes=%llu queue_bytes=%llu need_key=%d",
            (unsigned long long)m->id, (unsigned long long)m->videoBitrate, config().video.bitrate,
            (unsigned long long)(encodedBytes - m->bitrateBytes), (long long)bitrateElapsed,
            (unsigned long long)m->lastKeyBytes.load(), (unsigned long long)status.video_bytes, status.need_key);
        m->bitrateBytes = encodedBytes; m->bitrateAt = bitrateNow;
    }
    emit telemetryChanged(status);
    if (status.state == STREAM_PUBLISHER_ENDED || status.state == STREAM_PUBLISHER_FAILED) {
        stop();
        if (!finishStop()) return;
        m_timer.setInterval(100);
        DEBUG_INFO(DEBUG_CATEGORY_STREAM, "desktop publication stopped id=%llu elapsed_ms=%lld",
            (unsigned long long)m->id, (long long)((monotonicUs() - m->stopStarted) / 1000));
        m_microphone.release(); m->id = 0; m->group.clear();
        if (status.state == STREAM_PUBLISHER_FAILED) emit errorOccurred(text(status.reason == STREAM_CLOSE_CAPACITY
            ? "This stream exceeds the supported number of required subblocks." : "Stream publication failed"));
        emit stateChanged(text("Stopped")); emit configurationChanged(); return;
    }
    if (m->running) {
#ifdef HAVE_STREAM_OBS
        uint64_t waitingMic = 0, timedOut = 0;
        {
            const std::lock_guard<std::mutex> guard(m->lock);
            if (m->pending) {
                const auto& pending = *m->pending;
                if (pending.waitingMicClose && !m_capture.closing()) waitingMic = pending.ticket;
                if (m->softwareRequest != pending.ticket && !m_capture.awaitingDecision()
                    && (pending.config.source.id != "portal" || pending.pts >= 0)
                    && monotonicUs() - pending.started > 8000000) timedOut = pending.ticket;
            }
        }
        if (timedOut) cancelObsSwitch(timedOut, text("Timed out waiting for the new stream source."));
        else if (waitingMic) stageSwitchMicrophone(waitingMic);
#endif
        if (m_micWait == MicWait::Close && !m_capture.closing() && !m_previewCapture.closing()) {
            m_micWait = MicWait::None; openLiveMicrophone();
            if (!m->running) return;
        }
        int64_t audioAt = m->lastAudioAt.load(std::memory_order_acquire);
        if (m->wanted.audioInput == AudioInput::Microphone && m_micWait == MicWait::None && !m_capture.awaitingDecision() &&
                monotonicUs() - (audioAt ? audioAt : m->microphoneStarted) >= MicrophoneTimeoutUs) {
            DEBUG_WARN(DEBUG_CATEGORY_STREAM, "desktop microphone timeout id=%llu received=%d idle_us=%lld limit_us=%lld; rtla=%d",
                (unsigned long long)m->id, audioAt != 0, (long long)(monotonicUs() - (audioAt ? audioAt : m->microphoneStarted)),
                (long long)MicrophoneTimeoutUs, m->wanted.rtlaEnabled);
            if (!setAudioInput(AudioInput::None)) return;
        }
#ifdef __linux__
        if (m->wanted.audioInput == AudioInput::Microphone && m_micWait == MicWait::None) m_capture.recover();
#endif
        if (m->wanted.audioInput != AudioInput::Microphone && m_micWait == MicWait::None && !m_capture.closing()
#ifdef HAVE_STREAM_OBS
            && !m->warmMic
#endif
        ) m_microphone.release();
        bool confirmed, waitingSelection; int64_t started;
        { std::lock_guard<std::mutex> guard(m->lock); confirmed = m->confirmedGeneration == m->generation; started = m->started;
          waitingSelection = m->wanted.source.id == "portal" && m->framePts < 0; }
        if (!confirmed && !waitingSelection && !softwareEncodingRequest() && monotonicUs() - started > 8000000)
            sourceFailed(m->generation, text("Timed out waiting for the first video frame"));
        { std::lock_guard<std::mutex> guard(m->lock);
          if (monotonicUs() - m->captureReport >= 5000000) {
              int64_t reportAt = monotonicUs();
              double elapsed = m->captureReport ? (reportAt - m->captureReport) / 1000000.0 : 0.0;
              double rawFps = elapsed > 0 ? (m->capturedFrames - m->captureReportRaw) / elapsed : 0.0;
              double convertedFps = elapsed > 0 ? (m->convertedFrames.load() - m->captureReportConverted) / elapsed : 0.0;
              double encodedFps = elapsed > 0 ? (m->encodedFrames.load() - m->captureReportEncoded) / elapsed : 0.0;
              double deliveredFps = elapsed > 0 ? (m->deliveredFrames.load() - m->captureReportDelivered) / elapsed : 0.0;
              m->captureReport = reportAt; m->captureReportRaw = m->capturedFrames;
              m->captureReportConverted = m->convertedFrames.load(); m->captureReportEncoded = m->encodedFrames.load();
              m->captureReportDelivered = m->deliveredFrames.load();
              const auto drops = m->videoDropCounts();
              DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "desktop capture progress source_generation=%llu video_generation=%llu confirmed=%llu "
                  "capture_fps_requested=%d output_fps_target=%d capture_frames=%llu capture_PTS=%lld "
                  "capture_output_fps=%.1f converted=%llu converted_fps=%.1f encoded=%llu encoded_fps=%.1f delivered=%llu delivered_fps=%.1f "
                  "repeated=%llu usb_errors_total=%llu other_drops_total=%llu stage=%s stage_age_ms=%lld "
                  "other_drops(capture/obs/camera_queue/stale/stripe_queue/feed_refused/actor_discarded)=%llu/%llu/%llu/%llu/%llu/%llu/%llu",
                  (unsigned long long)m->sourceGeneration, (unsigned long long)m->generation, (unsigned long long)m->confirmedGeneration,
                  m->wanted.inputFps(), m->wanted.video.fps, (unsigned long long)m->capturedFrames, (long long)m->framePts, rawFps,
                  (unsigned long long)m->convertedFrames.load(), convertedFps, (unsigned long long)m->encodedFrames.load(), encodedFps,
                  (unsigned long long)m->deliveredFrames.load(), deliveredFps, (unsigned long long)m->repeatedFrames.load(),
                  (unsigned long long)drops.usbErrors, (unsigned long long)drops.otherDrops,
                  m->videoStage.load(), (long long)((monotonicUs() - m->videoStageAt.load()) / 1000),
                  (unsigned long long)m->captureDrops, (unsigned long long)m->obsVideoDrops, (unsigned long long)m->cameraQueueDrops,
                  (unsigned long long)m->staleCameraDrops.load(), (unsigned long long)m->stripeQueueDrops.load(),
                  (unsigned long long)m->videoFeedRefused.load(), (unsigned long long)m->stats.video_discarded);
          } }
    }
    unsigned dropped = m->audioDropped.exchange(0);
    if (dropped) DEBUG_WARN(DEBUG_CATEGORY_STREAM, "desktop audio capture discarded blocks=%u", dropped);
    unsigned missing = m->audioMissing.exchange(0);
    if (missing) DEBUG_WARN(DEBUG_CATEGORY_STREAM, "desktop microphone callbacks lack PCM count=%u; waiting for input", missing);
}
