#include "acoustic_latency_test.h"
#include <QCoreApplication>
#include "../../lib/debug_config.h"

static QString testDevice(const QVector<SoundManager::DeviceInfo>& devices, const QString& selected) {
    for (const auto& d : devices) if (selected.isEmpty() ? d.isDefault : selected == d.id) return d.id;
    return {};
}

QString AcousticLatencyTest::fail(const char* reason) {
    enabled = false;
    DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "acoustic: stopped after %lld ms: %s", (long long)elapsed(), reason);
    return QCoreApplication::translate("ChatGui", reason);
}

QString AcousticLatencyTest::start(const QString& playback, const QString& capture, int mode) {
    clock.start();
    auto* sound = SoundManager::instance();
    if (sound->outputDemanded() || AudioCapture::busyForLatencyTest())
        return fail("Stop playback and microphone use before testing.");
    if (!sound->context()) return fail("Audio devices are unavailable.");
    outputId = testDevice(sound->enumeratePlaybackDevices(), playback);
    inputId = testDevice(sound->enumerateCaptureDevices(), capture);
    if ((!playback.isEmpty() && outputId.isEmpty()) || (!capture.isEmpty() && inputId.isEmpty()))
        return fail("Selected audio device is unavailable.");
#ifdef __linux__
    ma_device_id id;
    if (sound->context()->backend == ma_backend_pulseaudio && sound->deviceId(inputId, &id) &&
        QString::fromUtf8(id.pulse).endsWith(".monitor")) return fail("Select a microphone instead of a playback monitor.");
#endif
    if (!output.init() || !output.context() || output.context()->backend != sound->context()->backend)
        return fail("Audio devices are unavailable.");
#ifdef __linux__
    directIn = mode == 2;
    directOut = mode != 0;
    output.setLinuxAudioRouting(outputId, inputId, directOut, directIn);
#else
    output.setDevices(outputId, inputId);
#endif
    output.addHardwareReference(this, {}, [this](const int16_t*, unsigned, int64_t, uint64_t, bool, AudioReferenceGap gap) {
        if (enabled && (gap == AudioReferenceGap::AlsaUnderrun || gap == AudioReferenceGap::WaveRtUnderrun)) loop.xrun();
    });
    attached = output.attachTimedStream(1, [this](float* out, unsigned n, const StreamMixTiming& timing) {
        if (enabled && timing.generation == generation) loop.render(out, n);
    }, 0);
    if (!attached) return fail("Could not start the audio mixer.");
    input.open(inputId, AudioCapture::Role::Latency, 2, 1, [](int, int) { return true; }, [] {}, [this](const AudioCapture::Frame& f) {
        if (enabled) loop.capture(f.missing ? nullptr : f.pcm, f.frames, f.channels, f.gapBefore);
    }, true, {}, directIn);
    if (!input.subscribed()) return fail("Could not start the microphone.");
    DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "acoustic: opening mode=%d default_input=%d default_output=%d", mode, capture.isEmpty(), playback.isEmpty());
    return {};
}

QString AcousticLatencyTest::updateMeasurements() {
    if (AudioCapture::busyForLatencyTest()) return fail("Stop playback and microphone use before testing.");
    const auto now = elapsed();
    if (!enabled) {
        input.recover();
        if (output.outputAvailable() && (output.actualPlaybackRoute() != outputId || (directOut && !output.exclusiveOutput())))
            return fail("Selected audio route is unavailable.");
        if (!output.outputAvailable() || !output.m_output.started() || input.awaitingDecision() || !input.running()) {
            if (now > 15000) return fail("Could not open the selected audio devices.");
            return {};
        }
        generation = output.m_outputGeneration.load();
        progressAt = now;
        enabled = true;
        DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "acoustic: measuring generation=%llu direct_input=%d direct_output=%d direct_marker=1",
                   (unsigned long long)generation, directIn, directOut);
    }
    if (generation != output.m_outputGeneration.load() || !output.outputAvailable() || !input.running())
        return fail("Audio route changed. Restart the test.");
    latest = loop.collect();
    if (checkedIn != latest.captured && checkedOut != latest.rendered) {
        progressAt = now;
        checkedIn = latest.captured;
        checkedOut = latest.rendered;
    }
    if (now - progressAt > 3000) return fail("Audio device stopped responding.");
    if (now - loggedAt >= 5000) { logStats(); loggedAt = now; }
    return {};
}

void AcousticLatencyTest::logStats() const {
    const auto& s = latest;
    DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "acoustic: elapsed_ms=%lld in=%llu out=%llu last_ms=%.3f median_ms=%.3f p95_ms=%.3f"
               " detected=%llu missed=%llu broken=%llu input_gaps=%llu xruns=%llu dropped=%llu",
               (long long)elapsed(), (unsigned long long)s.captured, (unsigned long long)s.rendered, s.last, s.median, s.p95,
               (unsigned long long)s.detected, (unsigned long long)s.missed, (unsigned long long)s.broken, (unsigned long long)s.inputGaps,
               (unsigned long long)s.xruns, (unsigned long long)s.dropped);
}

void AcousticLatencyTest::finish() {
    if (!attached) return;
    enabled = false;
    input.close();
    output.detachStream(1);
    attached = false;
    output.removeHardwareReference(this);
    output.shutdown();
    // У окна анализа четыре обычных слота. После закрытия новые метки уже не поступают.
    latest = loop.collect(true);
    logStats();
    DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "acoustic: devices closed");
}

AcousticLatencyTest::~AcousticLatencyTest() { finish(); }
