#include "hardware_session.h"
#include "audio_diagnostics.h"
#include "debug_config.h"

#include <QCoreApplication>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <exception>
#include <string_view>

#ifdef __linux__
#include <poll.h>
#include <sys/eventfd.h>
#include <unistd.h>
extern "C" ma_result audio_pulse_monitor_id(ma_context* system, const ma_device_id* selected, ma_device_id* out);
extern "C" ma_result audio_alsa_capture_id(ma_context* system, const ma_device_id* selected, ma_device_id* out);
#endif

extern "C" int64_t audio_stream_frame_time(ma_device* device, unsigned frames, int* valid);
extern "C" int audio_stream_capture_missing(ma_device* device);
extern "C" uint64_t audio_stream_route(ma_device* device, int capture);
extern "C" void audio_stream_log_route(ma_device* device, int capture);

namespace aec_test {
namespace {

#ifdef __linux__
constexpr ma_backend SystemBackend = ma_backend_pulseaudio;
const QString SystemName = QStringLiteral("PulseAudio / PipeWire");
constexpr unsigned AlsaInputPeriod = 120, AlsaInputPeriods = 4, AlsaInputQuantum = 30;
#else
constexpr ma_backend SystemBackend = ma_backend_wasapi;
const QString SystemName = QStringLiteral("WASAPI Shared");
#endif

ma_result openContext(ma_backend backend, ma_context& context) {
    const ma_result rc = ma_context_init(&backend, 1, nullptr, &context);
    if (rc != MA_SUCCESS) return rc;
    if (context.backend == backend) return MA_SUCCESS;
    ma_context_uninit(&context);
    return MA_NO_BACKEND;
}

QString deviceError(const QString& backend, bool input, ma_result error) {
    return QStringLiteral("%1 · не удалось открыть %2 · %3 (%4)")
        .arg(backend, input ? QStringLiteral("микрофон") : QStringLiteral("выход"),
             QString::fromUtf8(ma_result_description(error))).arg(error);
}

} // namespace

HardwareSession::~HardwareSession() { stop(); }

QString HardwareSession::enumerate(std::vector<AudioRoute>& inputs, std::vector<AudioRoute>& outputs) {
    inputs.clear(); outputs.clear();
    ma_context context{};
    auto rc = openContext(SystemBackend, context);
    if (rc != MA_SUCCESS) {
        DEBUG_ERROR(DEBUG_CATEGORY_CALL, "aec-test: enumerate backend=%s init result=%d", ma_get_backend_name(SystemBackend), rc);
        return QStringLiteral("%1 недоступен · %2").arg(SystemName, QString::fromUtf8(ma_result_description(rc)));
    }
    ma_device_info *capture = nullptr, *playback = nullptr;
    ma_uint32 captureN = 0, playbackN = 0;
    rc = ma_context_get_devices(&context, &playback, &playbackN, &capture, &captureN);
    if (rc == MA_SUCCESS) {
        auto copy = [](std::vector<AudioRoute>& routes, const ma_device_info* records, unsigned count) {
            for (unsigned i = 0; i < count; ++i) {
#ifdef __linux__
                const std::string_view id(records[i].id.pulse);
                if (id.ends_with(".monitor") || id == "auto_null") continue;
#endif
                routes.push_back({records[i].id, QString::fromUtf8(records[i].name), bool(records[i].isDefault)});
            }
        };
        copy(inputs, capture, captureN); copy(outputs, playback, playbackN);
    }
    ma_context_uninit(&context);
    if (rc != MA_SUCCESS || inputs.empty() || outputs.empty()) {
        DEBUG_WARN(DEBUG_CATEGORY_CALL, "aec-test: device enumeration result=%d inputs=%zu outputs=%zu", rc, inputs.size(), outputs.size());
        return rc == MA_SUCCESS ? QStringLiteral("Не найден микрофон или выход.")
                                : QStringLiteral("Не удалось получить устройства · %1").arg(QString::fromUtf8(ma_result_description(rc)));
    }
    DEBUG_INFO(DEBUG_CATEGORY_CALL, "aec-test: found inputs=%zu outputs=%zu backend=%s", inputs.size(), outputs.size(), ma_get_backend_name(SystemBackend));
    return {};
}

QString HardwareSession::start(const Settings& settings) {
    stop();
    m_settings = settings;
    m_durationReached = false;
    m_startedAt = nowUs();
    m_reportedStarved = m_reportedXruns = 0; m_outputXruns = 0;
    m_lastOutputReport = m_startedAt;
    m_inputRoute = m_outputRoute = 0; m_routeChanged = false;
    m_inputFrames = 0; m_reportedCapture = false;
    m_loopbackFrames = 0; m_loopbackAt = 0; m_loopbackRoute = 0; m_loopbackGap = false;
    m_useLoopback = settings.profile != AecProfile::legacy && !settings.lowLatency;
    m_player.setVolume(settings.volume);
    if (const auto error = m_player.start(settings.file, settings.repeat, uint64_t(settings.startAtMs) * Rate / 1000,
                                          uint64_t(settings.durationMs) * Rate / 1000); !error.isEmpty()) return fail(error);
    if (const auto error = m_sender.start(settings.tx, Rate, 1, settings.profile == AecProfile::legacy ? Frame : MumbleFrame); !error.empty()) return fail(QString::fromStdString(error));
    m_state = State::starting;
    DEBUG_INFO(DEBUG_CATEGORY_CALL, "aec-test: starting low_latency=%d input=%s output=%s offset_ms=%d volume=%d bypass=%d "
               "profile=%s agc=%d residual=%d start_ms=%d duration_ms=%d rtla=%s", settings.lowLatency, qUtf8Printable(settings.input.name),
               qUtf8Printable(settings.output.name), settings.offsetMs, settings.volume, settings.bypassAec,
               profileName(settings.profile), settings.agc, settings.residualEcho, settings.startAtMs, settings.durationMs, rtla::endpointText(settings.tx.to[0]).c_str());
    return {};
}

QString HardwareSession::advance() {
    if (m_state == State::idle) return {};
    const auto status = m_sender.status();
    if (status.state == rtla::TxState::failed) return fail(QStringLiteral("RTLA · %1").arg(QString::fromStdString(status.detail)));
    if (m_player.error() != MA_SUCCESS)
        return fail(QStringLiteral("Декодирование MP3 · %1").arg(QString::fromUtf8(ma_result_description(m_player.error()))));
    if (m_state == State::starting) {
        if (status.state == rtla::TxState::ready && m_player.primed()) {
            if (const auto error = openAudio(); !error.isEmpty()) return fail(error);
            m_runningAt = nowUs();
            m_state = State::running;
            DEBUG_INFO(DEBUG_CATEGORY_CALL, "aec-test: running %s", qUtf8Printable(m_routes));
        } else if (nowUs() - m_startedAt > 5000000) return fail(QStringLiteral("Истекло время запуска декодера или RTLA."));
        return {};
    }
    if (m_routeChanged) return fail(QStringLiteral("Аудиобэкенд сменил маршрут. Выберите устройства заново."));
    const auto now = nowUs();
    if (m_settings.durationMs && now - m_runningAt >= int64_t(m_settings.durationMs) * 1000) {
        m_durationReached = true;
        DEBUG_INFO(DEBUG_CATEGORY_CALL, "aec-test: duration reached elapsed_ms=%.1f limit_ms=%d",
                   (now - m_runningAt) / 1000., m_settings.durationMs);
        stop();
        return {};
    }
    if (m_loopbackOpened && (!ma_device_is_started(&m_loopback) || now - m_loopbackAt.load() > 3000000))
        return fail(QStringLiteral("Loopback выбранного выхода не выдаёт PCM · %1 кадров").arg(m_loopbackFrames.load()));
    const auto captured = m_inputFrames.load(std::memory_order_relaxed);
    if (!captured) {
        if (!m_input.started() || now - m_captureStarted > 3000000)
            return fail(QStringLiteral("Микрофон не выдал PCM после запуска · %1 мс · %2")
                        .arg((now - m_captureStarted) / 1000).arg(m_settings.input.name));
    } else {
        if (!m_reportedCapture) {
            m_reportedCapture = true;
            DEBUG_INFO(DEBUG_CATEGORY_CALL, "aec-test: first capture observed frames=%llu startup_ms=%.1f route=%016llx",
                       (unsigned long long)captured, (now - m_captureStarted) / 1000., (unsigned long long)m_inputRoute.load());
        }
        if (m_input.captureTimedOut() || m_input.needsRecovery())
            return fail(QStringLiteral("Прервался захват микрофона после %1 кадров.").arg(captured));
    }
#ifdef __linux__
    if (m_direct) {
        if (const int error = m_directError.load())
            return fail(QStringLiteral("Direct ALSA · ошибка вывода %1 (%2)").arg(error).arg(QString::fromLocal8Bit(std::strerror(-error))));
        if (nowUs() - m_directProgress.load() > 1000000) return fail(QStringLiteral("Direct ALSA · остановилась передача на выход."));
    } else
#endif
    if (m_output.needsRecovery()) return fail(QStringLiteral("Прервалась работа аудиовыхода."));
    if (now - m_lastOutputReport >= 1000000) {
        const auto starved = m_player.starved(), xruns = m_outputXruns.load();
        if (starved != m_reportedStarved || xruns != m_reportedXruns)
            DEBUG_WARN(DEBUG_CATEGORY_CALL, "aec-test: render xruns=%llu (+%llu) decoder_starvation_frames=%llu (+%llu)",
                       (unsigned long long)xruns, (unsigned long long)(xruns - m_reportedXruns),
                       (unsigned long long)starved, (unsigned long long)(starved - m_reportedStarved));
        m_reportedStarved = starved; m_reportedXruns = xruns; m_lastOutputReport = now;
    }
    return {};
}

QString HardwareSession::fail(const QString& reason) {
    DEBUG_ERROR(DEBUG_CATEGORY_CALL, "aec-test: %s", qUtf8Printable(reason));
    stop();
    return reason;
}

QString HardwareSession::describe(const AudioDevice& device, bool capture) const {
    const auto period = device.nativePeriodFrames();
    unsigned rate = Rate;
    if (const auto* native = device.device())
        rate = capture ? native->capture.internalSampleRate : native->playback.internalSampleRate;
    return rate && period ? QStringLiteral("%1 кадр. / %2 мс @ %3 Гц").arg(period).arg(period * 1000. / rate, 0, 'f', 2).arg(rate)
                          : QStringLiteral("период неизвестен");
}

QString HardwareSession::openLoopback(const ma_device_id& output) {
    auto id = output;
#ifdef __linux__
    const auto lookup = audio_pulse_monitor_id(&m_system, &output, &id);
    if (lookup != MA_SUCCESS) {
        DEBUG_ERROR(DEBUG_CATEGORY_CALL, "aec-test: monitor lookup failed sink=%s rc=%d", output.pulse, lookup);
        return QStringLiteral("Не найден PulseAudio monitor выбранного выхода · %1").arg(QString::fromUtf8(ma_result_description(lookup)));
    }
    auto config = ma_device_config_init(ma_device_type_capture);
    config.pulse.pStreamNameCapture = "AEC speaker monitor";
    DEBUG_INFO(DEBUG_CATEGORY_CALL, "aec-test: loopback sink=%s monitor=%s", output.pulse, id.pulse);
#else
    auto config = ma_device_config_init(ma_device_type_loopback);
#endif
    config.capture.pDeviceID = &id;
    config.capture.channels = 2; config.capture.format = ma_format_s16; config.sampleRate = Rate;
    config.periodSizeInMilliseconds = 10; config.noFixedSizedCallback = MA_TRUE;
    config.pUserData = this;
    config.notificationCallback = [](const ma_device_notification* event) {
        auto& self = *static_cast<HardwareSession*>(event->pDevice->pUserData);
        if (event->type == ma_device_notification_type_rerouted) self.m_routeChanged = true;
        if (event->type == ma_device_notification_type_capture_overrun) self.m_loopbackGap = true;
    };
    config.dataCallback = [](ma_device* device, void*, const void* input, ma_uint32 frames) {
        auto& self = *static_cast<HardwareSession*>(device->pUserData);
        const auto now = nowUs();
        int measured = 0;
        const int64_t measuredFirst = audio_stream_frame_time(device, frames, &measured);
        const auto firstUs = measuredFirst ? measuredFirst : now - frameUs(frames);
        const auto route = audio_stream_route(device, 1);
        if (route && route != self.m_loopbackRoute.load(std::memory_order_relaxed)) {
            self.observeRoute(self.m_loopbackRoute, route);
            audio_stream_log_route(device, 1);
        }
        const bool gap = self.m_loopbackGap.exchange(false, std::memory_order_relaxed);
        const auto* pcm = static_cast<const int16_t*>(input);
        if (!pcm || audio_stream_capture_missing(device)) {
            // Monitor в отсутствие вывода может отдавать hole вместо PCM. Сохраняем его длительность.
            const std::array<int16_t, ChunkFrames * 2> zeros{};
            for (unsigned offset = 0; offset < frames;) {
                const auto n = std::min(frames - offset, ChunkFrames);
                self.m_mic.render(zeros.data(), n, firstUs + frameUs(offset), route, gap && !offset, measured);
                offset += n;
            }
        } else self.m_mic.render(pcm, frames, firstUs, route, gap, measured);
        self.m_loopbackFrames.fetch_add(frames, std::memory_order_relaxed);
        self.m_loopbackAt.store(now, std::memory_order_relaxed);
    };
    auto rc = ma_device_init(&m_system, &config, &m_loopback);
    if (rc == MA_SUCCESS) {
        m_loopbackOpened = true;
        audio_diag_label(&m_loopback, uint64_t(m_startedAt), "aec-test-loopback");
        m_loopbackAt = nowUs();
        rc = ma_device_start(&m_loopback);
    }
    if (rc != MA_SUCCESS)
        return QStringLiteral("Не удалось запустить loopback выбранного выхода · %1 (%2)")
            .arg(QString::fromUtf8(ma_result_description(rc))).arg(rc);
    DEBUG_INFO(DEBUG_CATEGORY_CALL, "aec-test: loopback ready backend=%s rate=%u period=%u channels=%u",
               ma_get_backend_name(m_system.backend), m_loopback.capture.internalSampleRate, m_loopback.capture.internalPeriodSizeInFrames,
               m_loopback.capture.internalChannels);
    return {};
}

QString HardwareSession::openAudio() {
    auto rc = openContext(SystemBackend, m_system);
    if (rc != MA_SUCCESS) return deviceError(SystemName, true, rc);
    m_systemOpened = true;
    auto inputId = m_settings.input.id;
    auto outputId = m_settings.output.id;
    ma_context* inputContext = &m_system;
    auto in = ma_device_config_init(ma_device_type_capture);
    in.sampleRate = Rate; in.capture.format = ma_format_s16; in.capture.channels = 1;
    in.capture.pDeviceID = &inputId; in.periodSizeInMilliseconds = m_settings.profile == AecProfile::legacy ? 20 : 10;
    QString backend = SystemName;
#ifdef __linux__
    if (m_settings.lowLatency) {
        backend = QStringLiteral("Direct ALSA");
        rc = audio_alsa_capture_id(&m_system, &m_settings.input.id, &inputId);
        if (rc != MA_SUCCESS || std::strncmp(inputId.alsa, "hw:", 3) != 0)
            return QStringLiteral("Выбранный микрофон не имеет прямого маршрута ALSA hw:.");
        rc = openContext(ma_backend_alsa, m_alsa);
        if (rc != MA_SUCCESS) return deviceError(backend, true, rc);
        m_alsaOpened = true;
        inputContext = &m_alsa;
        in.periodSizeInMilliseconds = 0; in.periodSizeInFrames = AlsaInputPeriod; in.periods = AlsaInputPeriods;
        in.capture.shareMode = ma_share_mode_exclusive; in.alsa.captureFrameQuantum = AlsaInputQuantum;
        DEBUG_INFO(DEBUG_CATEGORY_CALL, "aec-test: Direct ALSA selected source=%s pcm=%s", m_settings.input.id.pulse, inputId.alsa);
    }
#else
    wavert_set_enabled(m_settings.lowLatency);
    if (m_settings.lowLatency) backend = QStringLiteral("WaveRT");
#endif
    const auto model = QCoreApplication::applicationDirPath() + QStringLiteral("/localvqe-v1.3-4.8M-f32.gguf");
    if (const auto error = m_mic.start(m_sender, m_settings.offsetMs * 1000, m_settings.bypassAec, m_settings.residualEcho,
                                       m_settings.profile, m_settings.agc, m_settings.hihat, model); !error.isEmpty()) return error;
    if (!m_input.init(inputContext, in, "aec-test-capture", uint64_t(m_startedAt), [this](const void* pcm, void*, unsigned frames) {
            capture(static_cast<const int16_t*>(pcm), frames);
        })) return deviceError(backend, true, m_input.lastResult());
#ifdef _WIN32
    if (m_settings.lowLatency && !m_input.usingWaveRt()) return QStringLiteral("WaveRT недоступен для выбранного микрофона.");
#endif

    QString renderPeriod;
#ifdef __linux__
    if (m_settings.lowLatency) {
        if (const auto error = openAlsaOutput(); !error.isEmpty()) return error;
        const auto details = stream_audio_device_state(m_direct);
        if (details.error || !details.period) return QStringLiteral("Direct ALSA · не удалось получить период выхода.");
        // CPU-инференс LocalVQE может занять несколько ядер одновременно.
        // Поддерживаем 5 мс в уже открытом прямом кольце, не меняя такт чтения карты.
        const unsigned wanted = m_settings.profile == AecProfile::localvqe ? 240u : STREAM_ALSA_DEADLINE_TARGET;
        m_directTarget = std::min(wanted, details.capacity);
        DEBUG_INFO(DEBUG_CATEGORY_CALL, "aec-test: Direct ALSA render target_frames=%u capacity_frames=%u profile=%s",
                   m_directTarget, details.capacity, profileName(m_settings.profile));
        renderPeriod = QStringLiteral("%1 кадр. / %2 мс @ 48000 Гц · %3")
            .arg(details.period).arg(details.period * 1000. / Rate, 0, 'f', 2).arg(QString::fromLocal8Bit(details.route));
    } else
#endif
    {
        auto out = ma_device_config_init(ma_device_type_playback);
        out.sampleRate = Rate; out.playback.format = ma_format_f32; out.playback.channels = 2;
        out.playback.pDeviceID = &outputId; out.periodSizeInMilliseconds = m_settings.profile == AecProfile::legacy ? 20 : 10;
        auto data = [this](const void*, void* pcm, unsigned frames) { playback(static_cast<float*>(pcm), frames); };
        auto reference = [this](const int16_t* pcm, unsigned frames, int64_t firstUs) {
            const bool gap = m_output.takePlaybackGap();
            const auto route = m_output.route();
            observeRoute(m_outputRoute, route);
            if (gap) m_outputXruns.fetch_add(1, std::memory_order_relaxed);
            m_mic.render(pcm, frames, firstUs, route, gap, true);
        };
        if (!m_output.init(&m_system, out, "aec-test-render", uint64_t(m_startedAt), data, reference))
            return deviceError(backend, false, m_output.lastResult());
#ifdef _WIN32
        if (m_settings.lowLatency && !m_output.usingWaveRt()) return QStringLiteral("WaveRT недоступен для выбранного выхода.");
#endif
        if (m_useLoopback) {
            if (const auto error = openLoopback(outputId); !error.isEmpty()) return error;
        }
        if (!m_output.start()) return deviceError(backend, false, m_output.lastResult());
        renderPeriod = describe(m_output, false);
    }

#ifdef __linux__
    if (m_direct) {
        m_directError = 0; m_directProgress = nowUs(); m_directRun = true;
        try { m_directThread = std::thread(&HardwareSession::playAlsa, this); }
        catch (const std::exception& e) {
            DEBUG_ERROR(DEBUG_CATEGORY_CALL, "aec-test: Direct ALSA feeder failed: %s", e.what());
            return QStringLiteral("Не удалось запустить поток вывода Direct ALSA.");
        }
    }
#endif
    m_captureStarted = nowUs();
    if (!m_input.start()) return deviceError(backend, true, m_input.lastResult());
    m_routes = QStringLiteral("%1\nВход · %2 · %3\nВыход · %4 · %5")
        .arg(backend, m_settings.input.name, describe(m_input, true), m_settings.output.name, renderPeriod);
    m_routes += QStringLiteral("\nAEC · %1 · %2").arg(QString::fromLatin1(profileName(m_settings.profile)),
        m_useLoopback ? QStringLiteral("loopback") : m_settings.lowLatency ? QStringLiteral("прямой выход") : QStringLiteral("PCM приложения"));
#ifdef __linux__
    if (m_settings.lowLatency) m_routes += QStringLiteral("\nALSA capture PCM · %1").arg(QString::fromLocal8Bit(inputId.alsa));
#endif
    return {};
}

void HardwareSession::capture(const int16_t* pcm, unsigned frames) noexcept {
    const auto estimate = m_input.captureEstimateUs();
    const auto firstUs = estimate ? estimate : m_input.callbackTimeUs();
    const auto route = m_input.route();
    observeRoute(m_inputRoute, route);
    const bool real = m_input.timingMeasured() || estimate;
    const auto lost = m_input.takeCaptureLost();
    if (lost) m_mic.capture(nullptr, lost, firstUs - frameUs(lost), route, true, true, real);
    const bool gap = m_input.takeCaptureGap();
    const bool missing = m_input.captureMissing();
    if (pcm && !missing) m_inputFrames.fetch_add(frames, std::memory_order_relaxed);
    m_mic.capture(pcm, frames, firstUs, route, gap && !lost, missing, real);
}

void HardwareSession::playback(float* pcm, unsigned frames) noexcept {
    std::array<int16_t, ChunkFrames * 2> scratch;
    const bool waveRt = m_output.usingWaveRt();
    const bool gap = !waveRt && m_output.takePlaybackGap();
    const auto route = m_output.route();
    if (!waveRt) observeRoute(m_outputRoute, route);
    if (gap) m_outputXruns.fetch_add(1, std::memory_order_relaxed);
    for (unsigned offset = 0; offset < frames;) {
        const auto n = std::min(frames - offset, ChunkFrames);
        m_player.fill(scratch.data(), n);
        for (unsigned i = 0; i < 2 * n; ++i) pcm[2 * offset + i] = scratch[i] / 32768.f;
        if (!waveRt && !m_useLoopback) m_mic.render(scratch.data(), n, m_output.callbackTimeUs() + frameUs(offset),
                                  route, gap && !offset, m_output.timingMeasured());
        offset += n;
    }
}

void HardwareSession::observeRoute(std::atomic<uint64_t>& slot, uint64_t route) noexcept {
    if (!route) return;
    const auto old = slot.exchange(route, std::memory_order_relaxed);
    if (old && old != route) m_routeChanged = true;
}

#ifdef __linux__
QString HardwareSession::openAlsaOutput() {
    m_wake = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (m_wake < 0) return QStringLiteral("Direct ALSA · не удалось создать событие остановки · %1").arg(QString::fromLocal8Bit(std::strerror(errno)));
    m_direct = stream_audio_device_open_alsa_deadline(SystemBackend, &m_settings.output.id, m_wake);
    return m_direct ? QString{} : QStringLiteral("Direct ALSA недоступен для выбранного выхода. Проверьте, не занят ли он другим приложением.");
}

void HardwareSession::playAlsa() {
    const unsigned target = m_directTarget;
    constexpr unsigned quantum = STREAM_ALSA_DEADLINE_QUANTUM;
    std::array<int16_t, STREAM_ALSA_DEADLINE_RING * 2> initial;
    std::array<int16_t, quantum * 2> pcm;
    unsigned primed = 0, filled = 0, offset = 0;
    bool started = false, gap = false;
    auto reset = [&] {
        started = false; primed = 0; gap = true;
        m_outputXruns.fetch_add(1, std::memory_order_relaxed);
    };
    auto wait = [&](int64_t us) {
        pollfd wake{m_wake, POLLIN, 0};
        const timespec delay{0, us * 1000};
        if (ppoll(&wake, 1, &delay, nullptr) < 0 && errno != EINTR) m_directError = -errno;
    };
    while (m_directRun && !m_directError) {
        auto device = stream_audio_device_state(m_direct);
        if (device.error) { m_directError = device.error; break; }
        if (device.underrun) reset();
        const unsigned queued = started ? device.queued : primed;
        const unsigned n = std::min(quantum, target - std::min(queued, target));
        if (!n || (started && offset == filled && n < quantum) || !device.writable) {
            const int waitFrames = std::max(0, int(queued) - int(target - quantum));
            wait(std::max<int64_t>(125, frameUs(waitFrames) - 80));
            continue;
        }
        if (offset == filled) { offset = 0; filled = n; m_player.fill(pcm.data(), filled); }
        const auto* begin = pcm.data() + 2 * offset;
        const int sent = stream_audio_device_write(m_direct, begin, std::min({n, filled - offset, device.writable}));
        if (sent < 0) { m_directError = sent; break; }
        if (!sent) { wait(125); continue; }
        offset += unsigned(sent);
        m_directProgress = nowUs();
        if (!started) {
            std::copy_n(begin, 2 * sent, initial.data() + 2 * primed);
            primed += unsigned(sent);
            if (primed < target) continue;
            const auto rc = stream_audio_device_start(m_direct);
            if (rc < 0) { m_directError = rc; break; }
            started = true;
        }
        device = stream_audio_device_state(m_direct);
        const auto snapshotUs = nowUs();
        if (device.error) { m_directError = device.error; break; }
        if (device.underrun) { reset(); continue; }
        const unsigned count = primed ? primed : unsigned(sent);
        // delay измерен относительно конца уже принятых кадров, референс начинается на count кадров раньше.
        const auto at = snapshotUs + frameUs(int64_t(device.output_delay) - count);
        m_mic.render(primed ? initial.data() : begin, count, at, 1, gap, true);
        gap = false; primed = 0;
    }
    if (const int error = m_directError.load())
        DEBUG_ERROR(DEBUG_CATEGORY_CALL, "aec-test: Direct ALSA render stopped error=%d (%s)", error, std::strerror(-error));
}
#endif

void HardwareSession::stop() {
    const bool wasActive = m_state != State::idle;
#ifdef __linux__
    m_directRun = false;
    if (m_directThread.joinable()) {
        const uint64_t one = 1;
        if (write(m_wake, &one, sizeof(one)) < 0 && errno != EAGAIN)
            DEBUG_WARN(DEBUG_CATEGORY_CALL, "aec-test: Direct ALSA stop wake errno=%d", errno);
        m_directThread.join();
    }
    if (m_direct) { stream_audio_device_close(m_direct); m_direct = nullptr; }
    if (m_wake >= 0) { close(m_wake); m_wake = -1; }
#endif
    m_output.close(); m_input.close();
    if (m_loopbackOpened) { ma_device_uninit(&m_loopback); m_loopbackOpened = false; }
    m_mic.stop(); m_player.stop();
    if (wasActive) {
        const auto tx = m_sender.status();
        const auto signal = m_mic.stats();
        DEBUG_INFO(DEBUG_CATEGORY_CALL, "aec-test: RTLA summary address=%s packets=%llu send_errors=%llu dropped_frames=%llu "
                   "clean_blocks=%llu bypass_blocks=%llu silent_blocks=%llu",
                   rtla::endpointText(m_settings.tx.to[0]).c_str(), (unsigned long long)tx.datagrams,
                   (unsigned long long)tx.sendErrors, (unsigned long long)tx.droppedFrames, (unsigned long long)signal.cleanBlocks,
                   (unsigned long long)signal.bypassBlocks, (unsigned long long)signal.silentBlocks);
    }
    m_sender.stop();
#ifdef __linux__
    if (m_alsaOpened) { ma_context_uninit(&m_alsa); m_alsaOpened = false; }
#endif
    if (m_systemOpened) { ma_context_uninit(&m_system); m_systemOpened = false; }
    m_state = State::idle;
    if (wasActive) DEBUG_INFO(DEBUG_CATEGORY_CALL, "aec-test: stopped output_xruns=%llu decode_starved_frames=%llu",
                              (unsigned long long)m_outputXruns.load(), (unsigned long long)m_player.starved());
}

} // namespace aec_test
