#include "audio_path.h"
#include "miniaudio.h"
#include "soundtouch/SoundTouch.h"

#include "sound_manager.h"
#include "video_pcm.h"
#include "video_compressor.h"
#include "../../cgathui_common/video/video_scrub_audio.h"
#include "../../cgathui_common/mp3/mp3_network_sink.h"
#include "../../../src/stream/stream_playback_audio.h"
#include "../transport/mp3_seek_index.h"
#include "voice_audio_io.h"
#include "../transport/audio_diagnostics.h"
#include <QFile>
#include <QCoreApplication>
#include <QDebug>
#include <QScopedValueRollback>
#include <algorithm>
#include <chrono>
#include <cerrno>
#include <cstring>
#include <cmath>
#include <utility>
#include <thread>
#include "../../lib/debug_config.h"
#include "u_async.h"
#ifdef __linux__
#include "alsa_mix_source.h"
#endif

struct SoundManager::StreamInput {
    TimedStreamMix render;
    unsigned reserve;
#ifdef __linux__
    std::unique_ptr<AlsaMixSource> producer;
    void start(uint64_t id) {
        if (reserve) producer = std::make_unique<AlsaMixSource>(id, reserve, render);
    }
#endif
};

#ifdef __linux__
// Callback владеет сеансом до join потока ALSA. Подготовка источников и остановка — только в GUI.
struct SoundManager::AlsaSession {
    SoundManager* owner = nullptr;
    struct Track {
        ma_node_graph graph{}; // Один вход, без устройства и ресурсных потоков miniaudio.
        std::atomic<uint64_t> end{UINT64_MAX}; // Позиция после последней порции PCM.
        std::unique_ptr<AlsaMixSource> producer;
        bool drained() const { return end.load() <= producer->status().position; }
    };
    std::map<PcmSession*, std::unique_ptr<Track>> tracks;
    std::unique_ptr<AlsaMixSource> music;
    bool add(PcmSession& pcm, bool play);
    void remove(PcmSession& pcm);
    bool startMusic() {
        if (music) return true;
        try {
            auto render = [sound = owner](float* out, unsigned count, const StreamRender& timing) {
                sound->m_renderErrors.fetch_add(sound->renderEngine(out, count, timing.firstUs, true, true));
            };
            music = std::make_unique<AlsaMixSource>(0, StreamMixBuffer::DefaultReserve, std::move(render), AlsaMixSource::Clock::Local);
            owner->publishStreamList();
            return true;
        } catch (const std::exception& e) {
            DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "ALSA music initialization failed: %s", e.what());
            return false;
        }
    }
    void stopMusic() {
        if (!music) return;
        auto retiring = std::move(music);
        owner->publishStreamList();
    }
    void report() {
        if (music) music->report();
        for (auto it = tracks.begin(); it != tracks.end();) {
            auto& [pcm, track] = *it++;
            track->producer->report();
            if (track->drained()) remove(*pcm);
        }
    }
    bool start(SoundManager* sound) {
        owner = sound;
        owner->m_alsaSession = this;
        try {
            for (auto& [id, pcm] : owner->m_pcmSessions)
                if (pcm->sound && ma_sound_is_playing(pcm->sound) && !add(*pcm, false)) return false;
            for (const auto& sound : std::as_const(owner->m_sounds))
                if (sound.pcm && sound.pcm->sound && ma_sound_is_playing(sound.pcm->sound) && !add(*sound.pcm, false)) return false;
            if (owner->m_music && !startMusic()) return false;
            for (auto& [id, input] : owner->m_streams) input->start(id);
        } catch (const std::exception& e) {
            DEBUG_ERROR(DEBUG_CATEGORY_CALL, "ALSA source initialization failed: %s", e.what());
            return false;
        }
        return true;
    }
    ~AlsaSession() {
        if (!owner) return;
        owner->m_alsaSession = nullptr;
        owner->publishStreamList();
        music.reset();
        while (!tracks.empty()) remove(*tracks.begin()->first);
        for (auto& [id, input] : owner->m_streams) input->producer.reset();
    }
};
#endif

SoundManager* SoundManager::instance() {
    static SoundManager s;
    return &s;
}

SoundManager::~SoundManager() {
    DEBUG_DEBUG(DEBUG_CATEGORY_GENERAL, "SoundManager: static destructor entered");
    shutdown();
}

extern "C" int audio_context_failed(ma_context* context);

static uint64_t pulse_output_key(const QString& key) {
    ma_device_id id{};
    if (!SoundManager::deviceId(key, &id)) return 0;
    uint64_t hash = UINT64_C(14695981039346656037);
    for (const char* name = id.pulse; *name; ++name) { hash ^= (unsigned char)*name; hash *= UINT64_C(1099511628211); }
    return hash;
}

static constexpr qint64 OutputIdleCloseMs = 500;
static constexpr unsigned MusicFadeMs = 150;

/* Одна огибающая для обоих декодеров. Настройка из GUI синхронизирована с чтением графа. */
struct SoundManager::MusicFade {
    MusicFade(unsigned sampleRate, float initialGain, SoundManager* owner)
        : length(int(sampleRate * MusicFadeMs / 1000)), volume(sampleRate, initialGain), owner(owner) {}

    ma_node_base node{}; // Первый член для callback miniaudio.
    int length, position = 0; // Диапазон 0..length в кадрах микшера, сохраняется при смене направления.
    int direction = 1; // +1 к полной громкости, -1 к нулю.
    unsigned channels = 0;
    Mp3SpectrumTap* spectrum = nullptr;
    Mp3VolumeSlew volume; // Регулятор общий для активного и резервного декодера.
    SoundManager* owner; // Живёт дольше графа. Обновляет общую огибающую обоих декодеров MP3.

    static void process(ma_node* node, const float**, ma_uint32*, float** output, ma_uint32* frames) {
        auto& fade = *static_cast<MusicFade*>(node);
        auto* pcm = output[0]; // PASSTHROUGH уже записал вход сюда.
        if (fade.position == 0 && fade.direction < 0) {
            std::fill_n(pcm, *frames * fade.channels, 0.0f);
            return;
        }
        if (fade.position != fade.length || fade.direction < 0) {
            auto* frame = pcm;
            for (unsigned i = 0; i < *frames; ++i) {
                const float gain = mp3LogGain(float(fade.position) / fade.length);
                for (unsigned ch = 0; ch < fade.channels; ++ch) *frame++ *= gain;
                fade.position = std::clamp(fade.position + fade.direction, 0, fade.length);
            }
        }
        fade.spectrum->append(pcm, *frames); // Огибающая Play/Pause влияет на спектр, громкость ползунка — нет.
        fade.owner->updateMusicVadDuck();
        auto& duck = fade.owner->m_musicDuck;

        if (fade.volume.moving() || duck.moving()) {
            for (unsigned i = 0; i < *frames; ++i) {
                const float gain = fade.volume.nextGain() * duck.nextGain();
                for (unsigned ch = 0; ch < fade.channels; ++ch) *pcm++ *= gain;
            }
        } else if (fade.volume.muted()) {
            std::fill_n(pcm, *frames * fade.channels, 0.0f);
        } else if (const float gain = fade.volume.gainAt() * duck.gain(); gain != 1.f) {
            for (unsigned i = 0; i < *frames * fade.channels; ++i) pcm[i] *= gain;
        }
    }
};

static void referenceWaveRt(const std::array<VoiceAudioIo*, 2>& voices, const int16_t* pcm, unsigned frames, int64_t first) {
    if (!voices[0] && !voices[1]) return;
    std::array<float, 480> stereo;
    for (unsigned offset = 0; offset < frames;) {
        const unsigned count = std::min(frames - offset, unsigned(stereo.size() / 2));
        for (unsigned i = 0; i < 2 * count; ++i) stereo[i] = pcm[2 * offset + i] / 32768.0f;
        for (auto* voice : voices) if (voice) voice->reference(stereo.data(), count, first + int64_t(offset) * 1000 / 48);
        offset += count;
    }
}

SoundManager::SoundManager() : m_musicSpectrum(std::make_unique<Mp3SpectrumTap>()) {
    m_clock.start();
    m_recoveryTimer.setInterval(200);
    connect(&m_recoveryTimer, &QTimer::timeout, this, &SoundManager::recoverAudio);
    m_musicSeekTimer.setSingleShot(true);
    m_musicSeekTimer.setInterval(5);
    connect(&m_musicSeekTimer, &QTimer::timeout, this, [this] {
        if (m_musicSeek) drainMusicSeek();
        else startPreparedMusic();
    });
}

/* Спрос относится только к общему выходу: отдельные voice routes имеют собственный жизненный цикл. */
bool SoundManager::outputDemanded() {
    if (m_music && ((!m_musicPaused && (m_musicStartPending || m_musicPreroll)) ||
                    (ma_sound_is_playing(m_music) && !ma_sound_at_end(m_music)))) return true;
    for (auto* voice : m_voices) if (voice && voice->outputDemanded()) return true;
    for (const auto& sound : m_sounds)
        if (sound.pcm && sound.pcm->sound && ma_sound_is_playing(sound.pcm->sound)) return true;
    for (const auto& [id, session] : m_pcmSessions)
        if (session->videoPaused || (session->sound && ma_sound_is_playing(session->sound))) return true;
    std::lock_guard guard(m_streamLock);
    return !m_streams.empty();
}

/* Новый источник не должен ждать следующего recovery-тика; работающее устройство не переоткрываем. */
void SoundManager::startOutputIfNeeded() {
    if (!m_initialized || !m_context || m_resetting || !m_output.retryReady() || !outputDemanded()) return;
    m_outputIdleSince = -1;
    openOutput(m_outputSleeping);
}

bool SoundManager::init() {
    if (m_initialized) return true;
    // У акустической проверки отдельный микшер. Общей диагностикой владеет только основной.
    if (this == instance()) audio_diag_start();
    auto resources = std::make_unique<ma_resource_manager>();
    auto resourcesConfig = ma_resource_manager_config_init();
    resourcesConfig.jobThreadCount = 2;
    resourcesConfig.decodedFormat = ma_format_f32;
    resourcesConfig.decodedSampleRate = 48000;
    ma_result result = ma_resource_manager_init(&resourcesConfig, resources.get());
    if (result != MA_SUCCESS) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "SoundManager: resource manager init failed result=%d", result);
        if (this == instance()) audio_diag_stop();
        return false;
    }
    ma_engine_config config = ma_engine_config_init();
    config.noDevice = MA_TRUE; /* Микшер не владеет контекстом/устройством; его PCM и звуки переживают recovery. */
    config.channels = 2;
    config.sampleRate = Mp3SpectrumTap::Rate;
    config.pResourceManager = resources.get();
    auto* engine = new ma_engine{};
    result = ma_engine_init(&config, engine);
    if (result != MA_SUCCESS) {
        DEBUG_ERROR(DEBUG_CATEGORY_GENERAL, "SoundManager: ma_engine_init failed (%d)", result);
        delete engine;
        ma_resource_manager_uninit(resources.get());
        if (this == instance()) audio_diag_stop();
        return false;
    }
    m_engine = engine;
    m_musicResources = resources.release();
    m_initialized = true;
    m_contextRetryAt = 0;
    recoverAudio();
    m_recoveryTimer.start();
    DEBUG_INFO(DEBUG_CATEGORY_CALL, "SoundManager: mixer initialized independently of output");
    return true;
}

bool SoundManager::openContext() {
    auto* context = new ma_context{};
    ma_result result = ma_context_init(m_backendSelected ? &m_backend : nullptr, m_backendSelected ? 1 : 0, nullptr, context);
    if (result != MA_SUCCESS) {
        DEBUG_ERROR(DEBUG_CATEGORY_CALL, "SoundManager: context init failed result=%d retry=%dms", result, m_contextRetryDelay);
        delete context;
        m_contextRetryAt = m_clock.elapsed() + m_contextRetryDelay;
        m_contextRetryDelay = std::min(m_contextRetryDelay * 2, 2000);
        return false;
    }
    m_context = context;
    m_backend = context->backend;
    m_backendSelected = true;
    m_contextRetryDelay = 250;
    DEBUG_INFO(DEBUG_CATEGORY_CALL, "SoundManager: context ready backend=%s", ma_get_backend_name(m_backend));
    m_resetting = false;
    emit contextRestored();
    return true;
}

void SoundManager::openOutput(bool idleResume, OutputOpenMode mode) {
#ifdef __linux__
    if (!m_alsaOutputHandoff.ready()) return;
#endif
    if (idleResume) DEBUG_INFO(DEBUG_CATEGORY_CALL, "SoundManager: resume idle output without voice playback reset");
    else for (auto* voice : m_voices) if (voice) voice->resetPlayback();
    ++m_outputGeneration;
    if (m_output.initialized() && m_output.start()) { m_outputSleeping = false; return; }
    m_restoreSelections = true;
    ma_device_config config = ma_device_config_init(ma_device_type_playback);
    config.playback.format = ma_format_f32;
    config.playback.channels = 2;
    config.sampleRate = 48000;
    ma_device_id id;
    bool selected = deviceId(m_playbackId, &id);
    if (selected) config.playback.pDeviceID = &id;
    const auto resolved = resolveOutput(m_playbackId);
    auto render = [this, previousRoute = uint64_t(0), previousWave = 0u](void* out, unsigned frames, bool acceptedReference) mutable {
        uint64_t route = m_output.route();
        const auto waveGeneration = m_output.waveRtGeneration();
        if (previousRoute && (route != previousRoute || waveGeneration != previousWave)) {
            ++m_outputGeneration;
            for (auto* voice : m_voices) if (voice) voice->resetPlayback();
        }
        previousRoute = route; previousWave = waveGeneration;
        const bool wave = m_output.usingWaveRt();
        const int64_t first = m_output.callbackTimeUs();
        auto* pcm = static_cast<float*>(out);
        m_renderErrors.fetch_add(renderOutput(m_engine, m_voices, pcm, frames, first, m_output.timingMeasured(), this, wave, acceptedReference));
        if (!acceptedReference) m_appReferenceEndUs = first + int64_t(frames) * 1000 / 48;
        if (!acceptedReference && m_hardwareReferenceCount.load(std::memory_order_relaxed)) {
            std::array<int16_t, 480> stereo;
            for (unsigned offset = 0; offset < frames;) {
                const unsigned count = std::min(frames - offset, unsigned(stereo.size() / 2));
                for (unsigned i = 0; i < count * 2; ++i)
                    stereo[i] = int16_t(std::clamp(std::lround(pcm[2 * offset + i] * 32768.f), -32768L, 32767L));
                hardwareReference({}, stereo.data(), count, first + int64_t(offset) * 1000 / 48, route, false);
                offset += count;
            }
        }
    };
    auto reference = [this, resolved](const int16_t* pcm, unsigned frames, int64_t first, AudioReferenceGap gap) {
        referenceWaveRt(m_voices, pcm, frames, first);
        m_appReferenceEndUs = first + int64_t(frames) * 1000 / 48;
        hardwareReference(resolved, pcm, frames, first, m_output.route(), true, gap);
    };
#ifdef __linux__
    if (m_directAlsa && !m_exclusiveFailed) {
        auto session = std::make_shared<AlsaSession>();
        const auto hwCallback = [render, session](const void*, void* out, unsigned frames) mutable { render(out, frames, true); };
        const char* endpoint = !selected ? "default" : m_backend == ma_backend_pulseaudio ? id.pulse :
            m_backend == ma_backend_alsa ? id.alsa : "selected";
        int error = 0;
        const bool waiting = m_alsaOutputHandoff.waiting();
        if (m_output.initExclusiveOutput(m_context, selected ? &id : nullptr, hwCallback, reference, error) && session->start(this) && m_output.start()) {
            if (waiting) DEBUG_INFO(DEBUG_CATEGORY_CALL, "audio: ALSA playback handoff complete output=%s elapsed_ms=%lld",
                                    endpoint, (long long)m_alsaOutputHandoff.elapsedMs());
            m_alsaOutputHandoff.begin(0);
            m_outputSleeping = false; m_actualOutput = resolved; m_exclusiveOutputReason.clear(); setOutputWarning({}); return;
        }
        m_output.close();
        if (error == -EBUSY && m_alsaOutputHandoff.deferBusy()) {
            if (!waiting) DEBUG_INFO(DEBUG_CATEGORY_CALL, "audio: ALSA playback busy after system close output=%s; retrying up to %dms",
                                     endpoint, AlsaHandoff::TimeoutMs);
            DEBUG_DEBUG(DEBUG_CATEGORY_CALL, "audio: ALSA playback busy output=%s elapsed_ms=%lld retry_ms=%d",
                        endpoint, (long long)m_alsaOutputHandoff.elapsedMs(), m_alsaOutputHandoff.delayMs());
            return;
        }
        if (waiting) DEBUG_WARN(DEBUG_CATEGORY_CALL, "audio: ALSA playback handoff failed output=%s elapsed_ms=%lld error=%d",
                                endpoint, (long long)m_alsaOutputHandoff.elapsedMs(), error ? error : -EIO);
        m_alsaOutputHandoff.begin(0);
        if (error == -EBUSY) m_exclusiveOutputReason = QCoreApplication::translate("ChatGui", "The ALSA playback device is busy.");
        else if (error == -EACCES || error == -EPERM)
            m_exclusiveOutputReason = QCoreApplication::translate("ChatGui", "Access to the ALSA playback device was denied.");
        else if (error == -ENODEV || error == -ENOENT)
            m_exclusiveOutputReason = QCoreApplication::translate("ChatGui", "This output has no direct ALSA device.");
        else m_exclusiveOutputReason = QCoreApplication::translate("ChatGui", "Could not start direct ALSA playback (error %1).").arg(error ? error : -EIO);
        m_exclusiveFailed = true;
        if (mode == OutputOpenMode::ProbeExclusive) { setOutputWarning(m_exclusiveOutputReason); return; }
        DEBUG_WARN(DEBUG_CATEGORY_CALL, "audio: exclusive ALSA mixer unavailable error=%d; opening the selected system output", error ? error : -EIO);
    }
#endif
    auto callback = [this, render](const void*, void* out, unsigned frames) mutable { render(out, frames, m_output.usingWaveRt()); };
    const auto reportMode = [this] {
        QString warning;
        if (useCommonOutputForDirectStream() && !m_output.exclusiveOutput()) {
#ifdef _WIN32
            const auto outcome = !outputAvailable() ? QCoreApplication::translate("ChatGui", "System audio is also unavailable.")
                : m_backend == ma_backend_wasapi ? QCoreApplication::translate("ChatGui", "Using shared WASAPI audio.")
                : QCoreApplication::translate("ChatGui", "Using system audio.");
            warning = m_exclusiveOutputReason + QLatin1Char(' ') + outcome;
#else
            warning = outputAvailable() ? QCoreApplication::translate("ChatGui", "Exclusive output unavailable. Using system audio.")
                                        : QCoreApplication::translate("ChatGui", "Exclusive and system output are unavailable.");
#ifdef __linux__
            if (!m_exclusiveOutputReason.isEmpty()) warning = m_exclusiveOutputReason + QLatin1Char(' ') + warning;
#endif
#endif
        }
        setOutputWarning(warning);
    };
    using WaveRtMode = AudioDevice::WaveRtMode;
    const auto start = [&](WaveRtMode waveRt) {
        const bool opened = m_output.init(m_context, config, "sound-engine", 0, callback, reference, waveRt);
#ifdef _WIN32
        const bool openedWaveRt = opened && m_output.usingWaveRt(); // Неудачный start уже закрывает устройство.
#endif
        const bool ready = opened && m_output.start();
#ifdef _WIN32
        if (waveRt != WaveRtMode::Disabled && useCommonOutputForDirectStream()) {
            m_exclusiveOutputReason.clear();
            if (m_output.waveRtOpenFailure() == WaveRtOpenFailure::Busy)
                m_exclusiveOutputReason = QCoreApplication::translate("ChatGui", "The WaveRT playback device is busy.");
            else if (m_output.waveRtOpenFailure() == WaveRtOpenFailure::AccessDenied)
                m_exclusiveOutputReason = QCoreApplication::translate("ChatGui", "Access to the WaveRT playback device was denied.");
            else if (!ready && openedWaveRt)
                m_exclusiveOutputReason = QCoreApplication::translate("ChatGui", "Could not start WaveRT playback.");
            else if (!openedWaveRt)
                m_exclusiveOutputReason = QCoreApplication::translate("ChatGui", "Could not open WaveRT playback.");
        }
#endif
        return ready;
    };
    const auto waveRt = m_exclusiveFailed ? WaveRtMode::Disabled :
        mode == OutputOpenMode::ProbeExclusive ? WaveRtMode::Required : WaveRtMode::Preferred;
    if (start(waveRt)) {
        m_outputSleeping = false; m_actualOutput = resolved; reportMode(); return;
    }
#ifdef _WIN32
    if (mode == OutputOpenMode::ProbeExclusive) { setOutputWarning(m_exclusiveOutputReason); return; }
    if (useCommonOutputForDirectStream() && !m_exclusiveFailed) {
        m_output.close(); m_exclusiveFailed = true;
        DEBUG_WARN(DEBUG_CATEGORY_CALL, "audio: exclusive WaveRT mixer could not start; reopening the selected system output");
        if (start(WaveRtMode::Disabled)) { m_outputSleeping = false; m_actualOutput = resolved; reportMode(); return; }
    }
#endif
    if (!selected || useCommonOutputForDirectStream()) { reportMode(); return; }
    DEBUG_WARN(DEBUG_CATEGORY_CALL, "SoundManager: selected output unavailable, trying default");
    config.playback.pDeviceID = nullptr;
    if (m_output.init(m_context, config, "sound-engine", 0, callback, reference, waveRt) && m_output.start()) {
        m_outputSleeping = false; m_actualOutput = resolveOutput({});
    }
}

bool SoundManager::useCommonOutputForDirectStream() const {
#ifdef __linux__
    return m_directAlsa;
#elif defined(_WIN32)
    return wavert_enabled();
#else
    return false;
#endif
}

void SoundManager::setOutputWarning(const QString& warning) {
    if (m_outputWarning == warning) return;
    m_outputWarning = warning; emit outputWarningChanged();
}

void SoundManager::closeIdleOutput(qint64 idleMs) {
    const bool exclusive = m_output.exclusiveOutput();
    m_output.close(); m_actualOutput.clear(); m_outputIdleSince = -1; m_outputSleeping = true;
    if (const auto end = m_appReferenceEndUs.exchange(0)) hardwareReference({}, nullptr, 0, end, 0, exclusive);
    for (auto* voice : m_voices) if (voice) voice->referenceSilence();
    DEBUG_INFO(DEBUG_CATEGORY_CALL, "SoundManager: output closed without sources idle_ms=%lld", (long long)idleMs);
}

#if defined(__linux__) || defined(_WIN32)
void SoundManager::retryOutput() {
    if (m_retryingOutput || m_outputWarning.isEmpty() || !useCommonOutputForDirectStream()) return;
    if (!m_initialized || !context()) {
        DEBUG_WARN(DEBUG_CATEGORY_CALL, "audio: manual output retry unavailable while context is recovering");
        return;
    }
    ma_device_id selected{};
    if (!m_playbackId.isEmpty() && !deviceId(m_playbackId, &selected)) {
        DEBUG_WARN(DEBUG_CATEGORY_CALL, "audio: cannot retry the selected playback device");
        setOutputWarning(QCoreApplication::translate("ChatGui", "The selected audio output is unavailable."));
        return;
    }
    QScopedValueRollback<bool> retrying(m_retryingOutput, true);
    const auto route = actualPlaybackRoute();
    const bool idle = !outputDemanded();
    emit outputRetrying(route, true);
    m_output.close(); m_actualOutput.clear(); m_outputIdleSince = -1;
    m_exclusiveFailed = false; m_output.retryNow();
#ifdef _WIN32
    if (m_backend == ma_backend_wasapi) wavert_allow_render_retry(m_playbackId.isEmpty() ? nullptr : selected.wasapi);
#endif
    if (idle) openOutput(true, OutputOpenMode::ProbeExclusive);
    else openOutput();
    const bool exclusive = exclusiveOutput(), available = outputAvailable();
    m_exclusiveFailed = !exclusive;
    if (idle && available) closeIdleOutput(0);
    emit outputRetrying(route, false);
    DEBUG_INFO(DEBUG_CATEGORY_CALL, "audio: manual output retry mode=%s idle=%d reason=%s",
               exclusive ? "exclusive" : available && !idle ? "system" : "closed", idle, qPrintable(m_exclusiveOutputReason));
}
#endif

void SoundManager::recoverAudio() {
    if (!m_initialized) return;
#ifdef __linux__
    if (m_alsaSession) {
        m_alsaSession->report();
        for (const auto& [id, input] : m_streams) if (input->producer) input->producer->report();
    }
#endif
    unsigned errors = m_renderErrors.exchange(0);
    if (errors) DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "audio: mixer read failures=%u; local source replaced with silence", errors);
    if (auto count = m_referenceSkipped.exchange(0))
        DEBUG_WARN(DEBUG_CATEGORY_AEC, "ALSA output: AEC reference busy, skipped frames=%u", count);
    for (auto it = m_pcmSessions.begin(); it != m_pcmSessions.end();) {
        if (it->second->transient && !isPcmPlaying(it->first)) it = m_pcmSessions.erase(it);
        else ++it;
    }
    if (m_context && audio_context_failed(m_context)) {
        DEBUG_ERROR(DEBUG_CATEGORY_CALL, "SoundManager: context failed, closing dependent devices");
        m_resetting = true;
        emit contextAboutToReset();
        m_output.close(); m_outputSleeping = false;
#ifdef __linux__
        m_linuxDirectSwitchAt = 0; m_alsaOutputHandoff.begin(0);
#endif
        for (auto& [key, route] : m_voiceRoutes) route->device.close();
        ma_context_uninit(m_context); delete m_context; m_context = nullptr;
        m_contextRetryAt = m_clock.elapsed() + 250;
    }
    if (!m_context && m_clock.elapsed() >= m_contextRetryAt) openContext();
    if (!m_context) return;
    bool defaultChanged = false;
#if defined(__linux__) || defined(_WIN32)
    QString reopening;
#endif
    if (m_output.needsRecovery(&defaultChanged)) {
#if defined(__linux__) || defined(_WIN32)
        // Растёт период общего устройства или прямой выход переходит на системный.
        // Отделяем старую шкалу DAC до остановки драйвера, даже если backend останется тем же.
        if (!defaultChanged && (m_output.resizingBuffer() || m_output.exclusiveOutput())) {
            reopening = actualPlaybackRoute();
            if (!reopening.isEmpty()) emit outputRetrying(reopening, true);
        }
#endif
        if (m_output.exclusiveOutput() && !defaultChanged) {
            m_exclusiveFailed = true;
#ifdef __linux__
            m_exclusiveOutputReason = QCoreApplication::translate("ChatGui", "Direct ALSA playback stopped unexpectedly.");
#elif defined(_WIN32)
            m_exclusiveOutputReason = QCoreApplication::translate("ChatGui", "WaveRT playback stopped unexpectedly.");
#endif
            DEBUG_WARN(DEBUG_CATEGORY_CALL, "audio: exclusive mixer failed; reopening system audio");
        }
        m_output.close(); m_outputSleeping = false;
        for (auto* voice : m_voices) if (voice) voice->resetPlayback();
        if (defaultChanged) m_output.retryNow(); else m_output.retryLater();
    }
    if (outputDemanded()) {
        m_outputIdleSince = -1;
        if (m_output.retryReady()) openOutput(m_outputSleeping);
        startPreparedMusic();
    } else if (m_output.initialized()) {
        qint64 now = m_clock.elapsed();
        if (m_outputIdleSince < 0) m_outputIdleSince = now;
        else if (now - m_outputIdleSince >= OutputIdleCloseMs) closeIdleOutput(now - m_outputIdleSince);
    } else {
        m_outputIdleSince = -1; m_actualOutput.clear();
    }
#if defined(__linux__) || defined(_WIN32)
    if (!reopening.isEmpty()) emit outputRetrying(reopening, false);
#endif
    for (auto& [key, route] : m_voiceRoutes) {
        if (route->device.needsRecovery()) {
            route->device.close();
            for (auto* voice : route->voices) if (voice) voice->resetPlayback();
            route->device.retryLater();
        }
        if (route->device.retryReady()) openVoiceRoute(*route);
    }
    mergeVoiceRoutes();
    if (m_restoreSelections && m_output.initialized() && (m_backend != ma_backend_pulseaudio || m_output.route())) {
        m_restoreSelections = false;
        auto voices = m_voices;
        for (auto* voice : voices) if (voice) {
            QString wanted = m_voiceSelections.at(voice);
            bool same = m_backend == ma_backend_pulseaudio && !m_output.exclusiveOutput() ? pulse_output_key(wanted) == m_output.route() : wanted == m_actualOutput;
            if (!wanted.isEmpty() && wanted == resolveOutput(wanted) && !same) attachVoice(voice, wanted);
        }
    }
}

static int64_t steady_us() {
    using namespace std::chrono;
    return duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count();
}

int64_t SoundManager::networkPresentationTime(int64_t steadyUs) {
    const auto now = steady_us();
    return int64_t(get_time_us()) + (steadyUs - now);
}

/* Локальный граф с декодерами и SoundTouch. В ALSA это отдельный источник готового PCM. */
unsigned SoundManager::renderEngine(float* out, unsigned count, int64_t firstTimeUs, bool timed, bool musicOnly) {
    const auto mixAt = steady_us();
    const auto networkFirstUs = networkPresentationTime(firstTimeUs);
    std::lock_guard guard(m_engineRenderLock);
    const uint64_t frame = ma_engine_get_time_in_pcm_frames(m_engine);
    const auto generation = m_outputGeneration.load();
    auto& preroll = m_musicPreroll;
    if (preroll && !preroll->renderedUs && !preroll->invalid && preroll->generation != generation) {
        ma_sound_stop(m_music);
        preroll->invalid = true;
    }
    m_pcmLeadMs = timed ? std::max<int64_t>(0, firstTimeUs - mixAt) / 1000. : 0.;
    if (!musicOnly) for (auto& [id, probe] : m_videoResumes)
        if (!probe.callback && mixAt >= probe.start) probe.callback = mixAt;
    m_musicSpectrum->beginBlock(firstTimeUs, generation);
    if (ma_engine_read_pcm_frames(m_engine, out, count, nullptr) != MA_SUCCESS) {
        std::fill_n(out, count * 2, 0.0f);
        return 1;
    }
    if (!musicOnly) for (auto& [id, probe] : m_videoResumes) {
        if (!probe.signal || probe.mix) continue;
        const auto sample = std::find_if(out, out + count * 2, [](float v) { return v != 0.f; });
        if (sample == out + count * 2) continue;
        probe.mix = steady_us();
        probe.measured = timed;
        probe.output = firstTimeUs + (sample - out) / 2 * 1000000LL / Mp3SpectrumTap::Rate;
    }
    m_outputClock = {generation, ma_engine_get_time_in_pcm_frames(m_engine),
                     networkFirstUs + int64_t(count) * 1000000 / Mp3SpectrumTap::Rate};
    if (preroll && !preroll->renderedUs && !preroll->invalid && preroll->frame < frame + count) {
        const auto first = std::max(preroll->frame, frame) - frame;
        preroll->renderedUs = networkFirstUs + int64_t(first) * 1000000 / Mp3SpectrumTap::Rate;
    }
    return 0;
}

/* Последнее смешивание и ограничение: тот же PCM передаётся устройству и всем AEC этого выхода. */
unsigned SoundManager::renderOutput(ma_engine* engine, const std::array<VoiceAudioIo*, 2>& voices,
                                    float* out, unsigned frames, int64_t firstTimeUs, bool measured, SoundManager* streams, bool waveRt, bool acceptedReference) {
    unsigned errors = 0;
    const auto mixAt = streams ? steady_us() : 0;
    for (unsigned offset = 0; offset < frames;) {
        unsigned count = std::min(frames - offset, 960u);
        float* destination = out + offset * 2;
        std::fill_n(destination, count * 2, 0.0f);
        if (engine && streams && (!acceptedReference || waveRt)) {
            const auto time = firstTimeUs + int64_t(offset) * 1000000 / Mp3SpectrumTap::Rate;
            errors += streams->renderEngine(destination, count, time, measured || waveRt);
        }
        for (auto* voice : voices) if (voice)
            voice->mix(destination, count, firstTimeUs + (int64_t)offset * 1000000 / 48000, measured, frames,
                       waveRt || acceptedReference, acceptedReference && !waveRt);
        if (streams) {
            streams->m_streamReaders.fetch_add(1, std::memory_order_seq_cst);
            const auto* snapshot = streams->m_rtStreams.load(std::memory_order_seq_cst);
            auto& device = streams->m_output;
            const auto* native = device.device(); // Callback выполняется до uninit устройства.
            const auto output = waveRt ? StreamOutput::WaveRt : device.exclusiveOutput() ? StreamOutput::Alsa
                : native && native->pContext->backend == ma_backend_wasapi ? StreamOutput::Wasapi : StreamOutput::System;
            const auto at = firstTimeUs + int64_t(offset) * 1000000 / 48000;
            int64_t queue;
            const auto lead = device.wasapiOutputEstimateUs(queue);
            if (measured || acceptedReference || waveRt) queue = std::max<int64_t>(0, firstTimeUs - mixAt);
            const StreamRender timing{output, frames, streams->m_outputGeneration.load(), at,
                measured || acceptedReference || waveRt ? at : lead >= 0 ? at + lead : 0, queue,
                waveRt && !offset ? device.callbackMissedFrames() : 0};
#ifdef __linux__
            if (snapshot) for (auto* source : snapshot->local) source->mix(destination, count, timing);
#endif
            const bool haveStreams = snapshot && !snapshot->streams.empty();
            if (haveStreams) for (const auto& [id, input] : snapshot->streams) {
#ifdef __linux__
                if (input->producer) { input->producer->mix(destination, count, timing); continue; }
#endif
                input->render(destination, count, timing);
            }
            streams->m_streamReaders.fetch_sub(1, std::memory_order_seq_cst);
            if (!waveRt && (haveStreams || streams->m_streamLimiter < 0.9999f)) {
                for (unsigned i = 0; i < count; ++i) {
                    float peak = std::max(std::abs(destination[i * 2]), std::abs(destination[i * 2 + 1]));
                    float target = peak > 1.0f ? 1.0f / peak : 1.0f;
                    streams->m_streamLimiter = std::min(target, streams->m_streamLimiter + (1.0f - streams->m_streamLimiter) / 4800.0f);
                    destination[i * 2] *= streams->m_streamLimiter; destination[i * 2 + 1] *= streams->m_streamLimiter;
                }
            }
        }
        if (!waveRt) {
            for (unsigned i = 0; i < count * 2; ++i) {
                float value = destination[i];
                destination[i] = std::isfinite(value) ? std::clamp(value, -1.0f, 1.0f) : 0.0f;
            }
            for (auto* voice : voices) if (voice && !acceptedReference)
                voice->reference(destination, count, firstTimeUs + (int64_t)offset * 1000000 / 48000);
        }
        offset += count;
    }
    return errors;
}

bool SoundManager::attachStream(uint64_t id, StreamMix mix, unsigned reserve) {
    if (!mix) { DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "audio stream attach missing callback"); return false; }
    return attachTimedStream(id, [mix = std::move(mix)](float* out, unsigned frames, const StreamRender& timing) {
        mix(out, frames, timing.firstUs, timing.generation);
    }, reserve);
}

bool SoundManager::attachTimedStream(uint64_t id, TimedStreamMix mix, unsigned reserve) {
    if (!id || !mix || !m_initialized) { DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "audio stream attach invalid/uninitialized"); return false; }
    {
        std::lock_guard<std::mutex> guard(m_streamLock);
        if (m_streams.count(id)) {
            DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "audio stream duplicate id=%llu", (unsigned long long)id); return false;
        }
        auto input = std::make_shared<StreamInput>();
        input->render = std::move(mix);
        input->reserve = reserve;
#ifdef __linux__
        if (m_alsaSession) {
            try { input->start(id); }
            catch (const std::exception& e) {
                DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "ALSA source start failed id=%llu: %s", (unsigned long long)id, e.what());
                return false;
            }
        }
#endif
        m_streams.emplace(id, std::move(input));
        publishStreamList();
        DEBUG_INFO(DEBUG_CATEGORY_STREAM, "audio stream attached id=%llu count=%zu", (unsigned long long)id, m_streams.size());
    }
    startOutputIfNeeded();
    return true;
}

#ifdef __linux__
bool SoundManager::setStreamReserve(uint64_t id, unsigned frames) {
    const auto it = m_streams.find(id);
    if (it == m_streams.end() || !it->second->reserve || frames < AlsaMixSource::MinReserve ||
        frames > std::max(48000u, it->second->reserve)) {
        DEBUG_WARN(DEBUG_CATEGORY_STREAM, "ALSA invalid stream reserve id=%llu frames=%u", (unsigned long long)id, frames);
        return false;
    }
    auto& input = *it->second;
    if (input.producer && !input.producer->setReserve(frames)) return false;
    input.reserve = frames;
    return true;
}

std::optional<StreamMixBuffer> SoundManager::streamBuffer(uint64_t id) const {
    const auto it = m_streams.find(id);
    if (it == m_streams.end() || !it->second->producer) return std::nullopt;
    return it->second->producer->status();
}
#endif

void SoundManager::detachStream(uint64_t id) {
    std::lock_guard<std::mutex> guard(m_streamLock);
    if (m_streams.erase(id)) {
        publishStreamList();
        DEBUG_INFO(DEBUG_CATEGORY_STREAM, "audio stream detached id=%llu count=%zu", (unsigned long long)id, m_streams.size());
    }
}

void SoundManager::publishStreamList() {
    auto next = std::make_unique<StreamSnapshot>();
    next->streams = m_streams;
#ifdef __linux__
    if (m_alsaSession) {
        if (m_alsaSession->music) next->local.push_back(m_alsaSession->music.get());
        for (const auto& [pcm, track] : m_alsaSession->tracks) next->local.push_back(track->producer.get());
    }
#endif
    m_rtStreams.store(next.get(), std::memory_order_seq_cst);
    // Только GUI ждёт завершения читателей. Realtime не получает ownership и ничего не освобождает.
    while (m_streamReaders.load(std::memory_order_seq_cst)) std::this_thread::sleep_for(std::chrono::microseconds(50));
    m_streamSnapshot = std::move(next);
}

/* Default и явный ID одного устройства получают один микшер. */
QString SoundManager::resolveOutput(const QString& requested) {
    auto devices = enumeratePlaybackDevices();
    for (const auto& device : devices) if (device.id == requested) return requested;
    for (const auto& device : devices) if (device.isDefault) return device.id;
    return {};
}

bool SoundManager::openVoiceRoute(VoiceRoute& route) {
    if (!m_context || m_resetting) return false;
    for (auto* voice : route.voices) if (voice) voice->resetPlayback();
    if (route.device.initialized() && route.device.start()) return true;
    ma_device_config config = ma_device_config_init(ma_device_type_playback);
    config.playback.format = ma_format_f32; config.playback.channels = 2; config.sampleRate = 48000;
    ma_device_id id;
    bool selected = deviceId(route.wanted, &id);
    if (selected) config.playback.pDeviceID = &id;
    auto callback = [this, &route, previousRoute = uint64_t(0)](const void*, void* out, unsigned frames) mutable {
        uint64_t physical = route.device.route();
        if (previousRoute && physical != previousRoute) for (auto* voice : route.voices) if (voice) voice->resetPlayback();
        previousRoute = physical;
        if (physical && physical == m_output.route()) {
            std::fill_n(static_cast<float*>(out), frames * 2, 0.0f); return; // GUI объединит совпавшие маршруты.
        }
        renderOutput(nullptr, route.voices, static_cast<float*>(out), frames, route.device.callbackTimeUs(), route.device.timingMeasured(),
                     nullptr, route.device.usingWaveRt());
    };
    auto reference = [&route](const int16_t* pcm, unsigned frames, int64_t first, AudioReferenceGap) {
        referenceWaveRt(route.voices, pcm, frames, first);
    };
    if (route.device.init(m_context, config, "voice-output", 0, callback, reference) && route.device.start()) {
        route.actual = resolveOutput(route.wanted); return true;
    }
    if (!selected) return false;
    DEBUG_WARN(DEBUG_CATEGORY_CALL, "audio: voice output unavailable, trying default");
    config.playback.pDeviceID = nullptr;
    if (route.device.init(m_context, config, "voice-output", 0, callback, reference) && route.device.start()) {
        route.actual = resolveOutput({}); return true;
    }
    return false;
}

bool SoundManager::attachVoice(VoiceAudioIo* voice, const QString& output) {
    detachVoice(voice);
    if (!voice || !m_initialized || !m_context || m_resetting) return false;
    size_t attached = std::count_if(m_voices.begin(), m_voices.end(), [](auto* v) { return v != nullptr; });
    for (const auto& [key, route] : m_voiceRoutes)
        attached += std::count_if(route->voices.begin(), route->voices.end(), [](auto* v) { return v != nullptr; });
    if (attached >= 2) { DEBUG_ERROR(DEBUG_CATEGORY_CALL, "audio: only one call and one radio source are supported"); return false; }
    QString key = resolveOutput(output);
    QString root = m_actualOutput.isEmpty() ? resolveOutput(m_playbackId) : m_actualOutput;
    bool same = key == root;
    if (m_backend == ma_backend_pulseaudio && m_output.route() && !m_output.exclusiveOutput()) same = pulse_output_key(key) == m_output.route();
    if (same) {
        m_output.pause();
        auto slot = std::find(m_voices.begin(), m_voices.end(), nullptr);
        if (slot == m_voices.end()) { DEBUG_ERROR(DEBUG_CATEGORY_CALL, "audio: too many voice sources on output"); openOutput(); return false; }
        *slot = voice; voice->resetPlayback();
        openOutput(m_outputSleeping);
    } else {
        auto& route = m_voiceRoutes[key];
        if (!route) { route = std::make_unique<VoiceRoute>(); route->wanted = key; }
        route->device.pause();
        auto slot = std::find(route->voices.begin(), route->voices.end(), nullptr);
        if (slot == route->voices.end()) { DEBUG_ERROR(DEBUG_CATEGORY_CALL, "audio: too many voice sources on separate output"); openVoiceRoute(*route); return false; }
        *slot = voice; voice->resetPlayback();
        openVoiceRoute(*route);
        mergeVoiceRoutes();
    }
    DEBUG_INFO(DEBUG_CATEGORY_CALL, "audio: voice attached to shared output default=%d", output.isEmpty());
    m_voiceSelections[voice] = output;
    refreshDirectReferenceRoutes();
    return true;
}

void SoundManager::detachVoice(VoiceAudioIo* voice) {
    if (!voice) return;
    m_voiceSelections.erase(voice);
    auto slot = std::find(m_voices.begin(), m_voices.end(), voice);
    if (slot != m_voices.end()) {
        m_output.pause(); *slot = nullptr;
        if (m_initialized && m_context && !m_resetting && !m_outputSleeping) openOutput();
    }
    for (auto it = m_voiceRoutes.begin(); it != m_voiceRoutes.end();) {
        auto& route = *it->second;
        auto entry = std::find(route.voices.begin(), route.voices.end(), voice);
        if (entry == route.voices.end()) { ++it; continue; }
        route.device.pause(); *entry = nullptr;
        if (std::all_of(route.voices.begin(), route.voices.end(), [](auto* v) { return !v; })) it = m_voiceRoutes.erase(it);
        else { if (!m_resetting) openVoiceRoute(route); ++it; }
    }
    refreshDirectReferenceRoutes();
}

void SoundManager::refreshDirectReferenceRoutes() {
    std::array<std::pair<VoiceAudioIo*, QString>, 2> current{};
    size_t count = 0;
    if (!m_voiceSelections.empty()) {
        QString root = m_actualOutput.isEmpty() ? resolveOutput(m_playbackId) : m_actualOutput;
        for (auto* voice : m_voices) if (voice && count < current.size()) current[count++] = {voice, root};
        for (const auto& [key, route] : m_voiceRoutes)
            for (auto* voice : route->voices)
                if (voice && count < current.size()) current[count++] = {voice, route->actual.isEmpty() ? key : route->actual};
    }
    std::lock_guard guard(m_directReferenceLock);
    m_directReferenceRoutes = std::move(current);
}

void SoundManager::addHardwareReference(const void* owner, const QString& route, HardwareReference callback) {
    std::lock_guard guard(m_directReferenceLock);
    m_hardwareReferences.insert_or_assign(owner, std::make_pair(route, std::move(callback)));
    m_hardwareReferenceCount.store(unsigned(m_hardwareReferences.size()), std::memory_order_relaxed);
}

void SoundManager::removeHardwareReference(const void* owner) {
    std::lock_guard guard(m_directReferenceLock);
    m_hardwareReferences.erase(owner);
    m_hardwareReferenceCount.store(unsigned(m_hardwareReferences.size()), std::memory_order_relaxed);
}

void SoundManager::hardwareReference(const QString& route, const int16_t* pcm, unsigned frames, int64_t firstTimeUs, uint64_t device,
                                     bool direct, AudioReferenceGap gap) {
    std::unique_lock guard(m_directReferenceLock, std::defer_lock);
    if (direct && frames) {
        if (!guard.try_lock()) {
            m_referenceSkipped += frames;
            m_referenceInterrupted = true;
            return;
        }
        if (m_referenceInterrupted && gap == AudioReferenceGap::None) gap = AudioReferenceGap::Discontinuity;
        m_referenceInterrupted = false;
    } else guard.lock();
    for (const auto& entry : m_hardwareReferences)
        if (route.isEmpty() || entry.second.first.isEmpty() || entry.second.first == route) entry.second.second(pcm, frames, firstTimeUs, device, direct, gap);
}

void SoundManager::referenceStream(const QString& route, const int16_t* pcm, unsigned frames, int64_t firstTimeUs) {
    std::lock_guard guard(m_directReferenceLock);
    for (const auto& [voice, key] : m_directReferenceRoutes)
        if (voice && key == route) voice->referenceDirect(pcm, frames, firstTimeUs);
}

/* Fallback на уже используемый выход не оставляет два независимых референса одного динамика. */
void SoundManager::mergeVoiceRoutes() {
    if (m_resetting || !m_output.initialized()) return;
    for (auto first = m_voiceRoutes.begin(); first != m_voiceRoutes.end(); ++first) {
        auto& target = *first->second;
        for (auto next = std::next(first); next != m_voiceRoutes.end();) {
            auto& source = *next->second;
            uint64_t physical = target.device.route();
            if (!physical || physical != source.device.route()) { ++next; continue; }
            target.device.pause(); source.device.close();
            for (auto* voice : source.voices) if (voice) {
                auto slot = std::find(target.voices.begin(), target.voices.end(), nullptr);
                if (slot == target.voices.end()) { DEBUG_ERROR(DEBUG_CATEGORY_CALL, "audio: voice route merge capacity exceeded"); return; }
                *slot = voice;
            }
            next = m_voiceRoutes.erase(next);
            DEBUG_INFO(DEBUG_CATEGORY_CALL, "audio: merged voice streams on physical route=%016llx", (unsigned long long)physical);
            openVoiceRoute(target);
        }
    }
    for (auto it = m_voiceRoutes.begin(); it != m_voiceRoutes.end();) {
        auto& route = *it->second;
        bool same = m_backend == ma_backend_pulseaudio && !m_output.exclusiveOutput() ? m_output.route() && m_output.route() == route.device.route()
                                                      : route.actual == m_actualOutput;
        if (!route.device.initialized() || !same) { ++it; continue; }
        m_output.pause(); route.device.close();
        for (auto* voice : route.voices) if (voice) {
            auto slot = std::find(m_voices.begin(), m_voices.end(), nullptr);
            if (slot == m_voices.end()) { DEBUG_ERROR(DEBUG_CATEGORY_CALL, "audio: output merge capacity exceeded"); break; }
            *slot = voice; voice->resetPlayback();
        }
        it = m_voiceRoutes.erase(it);
        DEBUG_INFO(DEBUG_CATEGORY_CALL, "audio: merged voice fallback with shared output");
        openOutput();
    }
}

void SoundManager::setDevices(const QString& output, const QString& input) {
#ifdef __linux__
    setLinuxAudioRouting(output, input, m_directAlsa, m_directCapture);
#else
    if (output == m_playbackId && input == m_captureId) return;
    bool outputChanged = output != m_playbackId;
    m_playbackId = output; m_captureId = input;
    DEBUG_INFO(DEBUG_CATEGORY_CALL, "audio: device selection changed output_default=%d input_default=%d", output.isEmpty(), input.isEmpty());
    if (outputChanged) {
        m_exclusiveFailed = false; m_output.close(); m_actualOutput.clear(); m_outputSleeping = false; m_output.retryNow();
#ifdef _WIN32
        m_exclusiveOutputReason.clear(); setOutputWarning({});
#endif
    }
    emit devicesChanged();
    recoverAudio();
    refreshDirectReferenceRoutes();
#endif
}

#ifdef __linux__
void SoundManager::setDirectAlsa(bool direct) {
    setLinuxAudioRouting(m_playbackId, m_captureId, direct, direct);
}

void SoundManager::setLinuxAudioRouting(const QString& output, const QString& input, bool directOutput, bool directInput) {
    const bool switchOutput = m_directAlsa != directOutput, switchInput = m_directCapture != directInput;
    const bool modeChanged = switchOutput || switchInput;
    const bool outputChanged = m_playbackId != output, inputChanged = m_captureId != input;
    if (!modeChanged && !outputChanged && !inputChanged) return;
    if (modeChanged) emit linuxAudioModeAboutToChange(directInput, switchOutput);
    if (switchOutput || outputChanged) {
        m_output.close(); m_actualOutput.clear(); m_outputSleeping = false; m_outputIdleSince = -1; m_output.retryNow();
        m_exclusiveFailed = false; m_exclusiveOutputReason.clear();
    }
    m_playbackId = output; m_captureId = input; m_directAlsa = directOutput; m_directCapture = directInput;
    const auto switchAt = modeChanged && m_context ? AlsaHandoff::nowMs() : 0;
    if (switchInput || inputChanged) m_linuxDirectSwitchAt = switchInput && directInput ? switchAt : 0;
    if (switchOutput || outputChanged) {
        m_alsaOutputHandoff.begin(switchOutput && directOutput ? switchAt : 0);
        setOutputWarning({});
    }
    if ((switchInput || inputChanged) && !m_captureWarnings.isEmpty()) {
        m_captureWarnings.clear(); emit captureWarningChanged();
    }
    DEBUG_INFO(DEBUG_CATEGORY_CALL, "audio: Linux routing applied output=%s input=%s switch_output=%d switch_input=%d devices_changed=%d/%d",
               directOutput ? "alsa-hw" : "system", directInput ? "alsa-hw" : "shared", switchOutput, switchInput, outputChanged, inputChanged);
    if (outputChanged || inputChanged) emit devicesChanged();
    if (modeChanged) emit linuxAudioModeChanged();
    recoverAudio();
    refreshDirectReferenceRoutes();
}

QString SoundManager::resolveCaptureDevice(const QString& input) {
    if (!input.isEmpty()) return input;
    for (const auto& device : enumerateCaptureDevices()) if (device.isDefault) return device.id;
    return {};
}

void SoundManager::setCaptureWarning(const QString& input, const QString& warning) {
    if (m_captureWarnings.value(input) == warning) return;
    if (warning.isEmpty()) m_captureWarnings.remove(input);
    else m_captureWarnings.insert(input, warning);
    emit captureWarningChanged();
}
#endif

#ifdef _WIN32
void SoundManager::setWaveRt(bool enabled) {
    if (wavert_enabled() == enabled) return;
    emit waveRtAboutToChange();
    m_exclusiveFailed = false;
    wavert_set_enabled(enabled);
    m_output.close(); m_actualOutput.clear(); m_outputSleeping = false; m_output.retryNow();
    for (auto& [key, route] : m_voiceRoutes) { route->device.close(); route->device.retryNow(); }
    m_exclusiveOutputReason.clear(); setOutputWarning({});
    emit waveRtChanged();
    recoverAudio();
}
#endif

// Потоковый источник для видео. При обычном темпе SoundTouch задаёт часы, при джоге читаем по часам видео.
struct SoundManager::PcmSession::Tempo : ma_data_source_base {
    VideoResume* resume = nullptr; // Узел m_videoResumes, только под блокировкой читающего графа.
    soundtouch::SoundTouch dsp;
    std::unique_ptr<VideoScrubAudio> scrub;
    VideoPcm* video = nullptr; // Владелец — сессия. При обычном playRawPcm память не меняется.
    VideoCompressor* compressor = nullptr; // Заимствован у видео до отсоединения узла.
    double outputSpeed = 0; // Фактическая скорость последнего render, включая джог и разгон.
    const int16_t* data = nullptr;
    uint64_t base = 0, available = 0, length = 0, inputFrame = 0; // Абсолютные PCM-кадры, available — конец готового окна.
    struct Request {
        float speed = 1;
        VideoAudioMode mode = VideoAudioMode::Repeat;
        VideoPlaybackClock clock{};
        std::chrono::steady_clock::time_point stamp{};
        bool scrubbing() const { return videoScrubs(mode, speed); }
    };
    Request command, active; // Только GUI и только микшер соответственно.
    // Одна ожидающая команда. Третий слот позволяет GUI заменить её, пока микшер читает предыдущую.
    Request slotsPcm[3];
    static constexpr unsigned Dirty = 4;
    unsigned writer = 0, reader = 2;
    std::atomic<unsigned> published{1};
    void publish() {
        command.stamp = std::chrono::steady_clock::now();
        slotsPcm[writer] = command;
        writer = published.exchange(writer | Dirty, std::memory_order_acq_rel) & ~Dirty;
    }
    const Request& receive() {
        if (published.load(std::memory_order_acquire) & Dirty) reader = published.exchange(reader, std::memory_order_acq_rel) & ~Dirty;
        return slotsPcm[reader];
    }

    uint64_t target() const { return uint64_t(std::llround(std::max(0., command.clock.position) * rate / 1000.)); }
    double nextMs = 0, lastElapsed = -1; // Фаза следующего блока точной траектории Scratch, только микшер.
    VideoPlaybackClock::Kind previousKind = VideoPlaybackClock::Linear;
    VideoTempoReturn previousCoast;
    const double* leadMs = nullptr; // Время до вывода первого блока на устройстве.
    std::vector<float> tail, pending; // 10 мс продолжения старого сигнала, включая незавершённую склейку.
    unsigned fade = 0, remaining = 0;
    std::atomic<uint64_t> cursor{0}; // Выданная часть исходной дорожки для видеочасов.
    std::atomic<uint64_t> ready{UINT64_MAX}; // Правая граница выданного видео, обновляет GUI.
    std::atomic<float> scale{1}; // Доля темпа по текущему запасу видеокадров.
    float level = 1; // Короткое затухание при исчерпании видеокадров.
    double position = 0; // Исходные фреймы с дробной частью, только в потоке микшера.
    float speed = 1; // Темп уже готовых выходных блоков SoundTouch.
    unsigned channels = 0, rate = 0;
    bool initialized = false;

    uint64_t blocks = 0, videoSilence = 0, pcmSilence = 0, switches = 0, windows = 0;
    struct Gap {
        uint64_t frame = 0, edge = 0, source = 0, missing = 0, changes = 0;
        double anchor = 0;
        bool video = false;
    } firstGap;
    // Собираем числа в микшере, пишем лог уже после отсоединения узла.
    void gap(uint64_t frame, uint64_t edge, uint64_t missing, bool videoLimit) {
        if (resume) resume->gaps += missing;
        if (!firstGap.missing) firstGap = {frame, edge, available, missing, switches, active.clock.position, videoLimit};
        if (videoLimit) videoSilence += missing;
        else pcmSilence += missing;
    }

    ~Tempo() {
        if (firstGap.missing) DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO,
            "Video PCM: first gap cause=%s at=%.2fms videoEnd=%.2fms pcmEnd=%.2fms anchor=%.2fms missing=%llu afterSwitch=%llu",
            firstGap.video ? "video" : "pcm",
            firstGap.frame * 1000. / rate, firstGap.edge == UINT64_MAX ? -1. : firstGap.edge * 1000. / rate,
            firstGap.source * 1000. / rate, firstGap.anchor,
            (unsigned long long)firstGap.missing, (unsigned long long)firstGap.changes);
        if (video && blocks) DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO,
            "Video PCM: blocks=%llu videoSilence=%llu pcmSilence=%llu switches=%llu windows=%llu rate=%u",
            (unsigned long long)blocks, (unsigned long long)videoSilence, (unsigned long long)pcmSilence,
            (unsigned long long)switches, (unsigned long long)windows, rate);
        if (initialized) ma_data_source_uninit(static_cast<ma_data_source_base*>(this));
    }

    // Окно неизменно до следующего render. Перед сменой источника его хвост уже сохранён в pending.
    void select(uint64_t frame, float velocity) {
        if (!video) return;
        const auto& w = video->select(frame, velocity);
        length = video->frames.load();
        available = w.end();
        if (data != w.pcm.data() || base != uint64_t(w.start)) {
            ++windows;
            scrub->rebind(w.pcm.data(), w.start - int64_t(base));
            base = w.start;
            data = w.pcm.data();
        }
        scrub->setReadableFrames(available - base);
    }

    bool feed() {
        constexpr unsigned block = 1024;
        if (inputFrame < base || (inputFrame >= available && inputFrame < length)) return false;
        const auto count = inputFrame < available ? unsigned(std::min<uint64_t>(block, available - inputFrame)) : 0u;
        float samples[block * 2];
        if (count) {
            ma_pcm_s16_to_f32(samples, data + (inputFrame - base) * channels, count * channels, ma_dither_mode_none);
            inputFrame += count;
        } else std::fill_n(samples, block * channels, 0.f);
        dsp.putSamples(samples, count ? count : block);
        return true;
    }

    static Tempo& self(ma_data_source* source) { return *static_cast<Tempo*>(static_cast<ma_data_source_base*>(source)); }

    // Курсор на момент вывода блока. Между событиями мыши экстраполируем только очередь устройства.
    double lead() const {
        if (active.clock.kind == VideoPlaybackClock::Drag) return *leadMs;
        return *leadMs + std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - active.stamp).count();
    }

    void renderScrub(float* output, ma_uint64 count, double dt) {
        const auto& clock = active.clock;
        const auto p = clock.at(dt);
        const auto frame = int64_t(std::llround(p.ms * rate / 1000.));
        if (frame < int64_t(base) || frame >= int64_t(available)) {
            if (output) std::fill_n(output, count * channels, 0.f);
            if (frame >= 0 && frame < int64_t(length)) gap(frame, ready.load(std::memory_order_relaxed), count, false);
            lastElapsed = -1;
            return;
        }
        scrub->moveTo(frame - base, clock.kind == VideoPlaybackClock::Drag);
        scrub->setSpeed(float(p.speed));
        if (active.mode != VideoAudioMode::Scratch || clock.kind == VideoPlaybackClock::Linear || clock.kind == VideoPlaybackClock::Drag) {
            lastElapsed = -1;
            scrub->render(output, count);
            return;
        }
        // Учитываем аппаратную очередь один раз, следующие блоки ведём по отсчётам без джиттера GUI.
        if (lastElapsed < 0 || clock.elapsed < lastElapsed || previousKind != clock.kind || previousCoast != clock.coast) {
            nextMs = clock.elapsed + dt;
            previousKind = clock.kind;
            previousCoast = clock.coast;
        }
        lastElapsed = clock.elapsed;
        float steps[256];
        for (ma_uint64 offset = 0; offset < count;) {
            const auto n = unsigned(std::min<ma_uint64>(count - offset, std::size(steps)));
            if (clock.kind == VideoPlaybackClock::Return) {
                nextMs = clock.coast.steps(steps, n, rate, nextMs, float(clock.scale));
            } else {
                const double step = 1000. / rate;
                double from = clock.at(nextMs - clock.elapsed).ms;
                for (unsigned i = 0; i < n; ++i) {
                    nextMs += step;
                    const double to = clock.at(nextMs - clock.elapsed).ms;
                    steps[i] = float((to - from) / step);
                    from = to;
                }
            }
            scrub->render(output ? output + offset * channels : nullptr, n, steps);
            offset += n;
        }
    }

    static ma_uint64 render(Tempo& s, float* output, ma_uint64 count) {
        if (s.active.scrubbing()) {
            const auto dt = s.lead();
            const auto point = s.active.clock.at(dt);
            s.outputSpeed = point.speed;
            s.select(uint64_t(std::max(0., point.ms) * s.rate / 1000.), float(point.speed));
            s.renderScrub(output, count, dt);
            return count;
        }
        s.select(uint64_t(s.position), s.active.speed);
        const auto end = std::min<ma_uint64>(s.length, s.ready.load(std::memory_order_relaxed));
        ma_uint64 takenFrames = 0;
        while (takenFrames < count && s.position < end) {
            // Доедаем старый блок на его скорости. SoundTouch сам совмещает следующий
            // с сохранённым концом предыдущего, не обнуляя фазу и не отсоединяя узел.
            if (!s.dsp.numSamples()) {
                const float speed = std::max(.25f, s.active.speed * s.scale.load(std::memory_order_relaxed));
                if (speed != s.speed) {
                    s.dsp.setTempo(speed);
                    s.speed = speed;
                }
                if (!s.feed()) break;
                continue;
            }
            const auto left = ma_uint64(std::llround((end - s.position) / s.speed));
            if (!left) { s.position = end; break; }
            const auto n = unsigned(std::min<ma_uint64>({s.dsp.numSamples(), count - takenFrames, left}));
            const auto taken = output ? s.dsp.receiveSamples(static_cast<float*>(output) + takenFrames * s.channels, n) : s.dsp.receiveSamples(n);
            takenFrames += taken;
            s.position = taken == left ? double(end) : s.position + double(taken) * s.speed;
        }
        s.outputSpeed = s.speed;
        return takenFrames;
    }

    void blend(float* output, ma_uint64 count) {
        const auto n = unsigned(std::min<ma_uint64>(count, remaining));
        for (unsigned i = 0; output && i < n; ++i) {
            const unsigned offset = fade - remaining + i;
            const float t = float(offset) / fade;
            const float weight = t * t * (3.f - 2.f * t);
            for (unsigned ch = 0; ch < channels; ++ch) {
                const auto a = tail[offset * channels + ch];
                auto& b = output[i * channels + ch];
                b = a + weight * (b - a);
            }
        }
        remaining -= n;
    }

    static ma_result read(ma_data_source* source, void* output, ma_uint64 count, ma_uint64* read) {
        auto& s = self(source);
        const auto& next = s.receive();
        ++s.blocks;
        if (next.scrubbing() != s.active.scrubbing() || (next.scrubbing() && s.active.mode != next.mode)) {
            ++s.switches;
            const auto n = render(s, s.pending.data(), s.fade);
            std::fill(s.pending.begin() + n * s.channels, s.pending.end(), 0.f);
            s.blend(s.pending.data(), s.fade);
            s.tail.swap(s.pending);
            s.remaining = s.fade;
            if (next.scrubbing()) s.scrub->reset(next.mode);
            else {
                s.dsp.clear();
                s.position = s.inputFrame = uint64_t(std::llround(next.clock.position * s.rate / 1000.));
            }
        }
        s.active = next;
        auto* samples = static_cast<float*>(output);
        *read = render(s, samples, count);
        s.blend(samples, *read);
        const auto rendered = *read;
        if (!next.scrubbing()) {
            s.cursor.store(uint64_t(s.position), std::memory_order_relaxed);
            const auto edge = s.ready.load(std::memory_order_relaxed);
            const bool limited = edge < s.length;
            if (samples && ((limited && edge - s.position < s.speed * (s.rate * .003 + *read)) || s.level < 1.f)) {
                const double fade = std::max(1., s.rate * .003);
                const double left = limited ? (double(edge) - s.position) / s.speed : fade;
                for (ma_uint64 i = 0; i < *read; ++i) {
                    s.level = std::min(float(std::clamp((left + (*read - i - 1)) / fade, 0., 1.)), s.level + float(1. / fade));
                    for (unsigned c = 0; c < s.channels; ++c) samples[i * s.channels + c] *= s.level;
                }
            }
            // Ожидание данных не является EOF. Не продвигаем курсор и не блокируем микшер.
            if (*read < count && s.position < s.length) {
                s.gap(uint64_t(s.position), edge, count - *read, s.position >= edge);
                if (samples) std::fill(samples + *read * s.channels, samples + count * s.channels, 0.f);
                s.level = 0;
                *read = count;
            }
        }
        if (s.compressor) s.compressor->process(samples, rendered, s.rate, s.channels, s.outputSpeed);
        if (auto* probe = s.resume; probe && !probe->signal && samples && *read) {
            if (!probe->pcm) {
                probe->pcm = steady_us();
                probe->mode = next.scrubbing() ? int(next.mode) : 3; // 3 — SoundTouch.
            }
            if (std::any_of(samples, samples + *read * s.channels, [](float v) { return v != 0.f; })) probe->signal = steady_us();
        }
        return *read ? MA_SUCCESS : MA_AT_END;
    }

    static ma_result format(ma_data_source* source, ma_format* fmt, ma_uint32* channels, ma_uint32* rate, ma_channel* map, size_t capacity) {
        auto& s = self(source);
        if (fmt) *fmt = ma_format_f32;
        if (channels) *channels = s.channels;
        if (rate) *rate = s.rate;
        if (map) ma_channel_map_init_standard(ma_standard_channel_map_default, map, capacity, s.channels);
        return MA_SUCCESS;
    }

    bool init(const PcmSession& session) {
        static const ma_data_source_vtable callbacks{read, nullptr, format, nullptr, nullptr, nullptr, 0};
        auto config = ma_data_source_config_init();
        config.vtable = &callbacks;
        const auto result = ma_data_source_init(&config, static_cast<ma_data_source_base*>(this));
        initialized = result == MA_SUCCESS;
        if (!initialized || session.rate > 192000) {
            DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "SoundTouch: source init failed result=%d rate=%d", result, session.rate);
            return false;
        }
        video = session.video.get();
        compressor = session.compressor.get();
        data = video ? video->windows[0].pcm.data() : static_cast<const int16_t*>(session.buffer->ref.pData);
        channels = video ? video->channels : session.buffer->ref.channels;
        rate = session.rate;
        length = available = session.frames;
        command = {session.speed, session.mode, {VideoPlaybackClock::Linear, session.origin * 1000. / rate, session.speed}};
        command.stamp = std::chrono::steady_clock::now();
        slotsPcm[reader] = active = command;
        fade = std::max(1u, rate / 100);
        tail.resize(fade * channels);
        pending.resize(tail.size());
        scrub = std::make_unique<VideoScrubAudio>(data, video ? video->capacity : session.frames, rate, channels);
        scrub->reset(session.mode);
        position = inputFrame = session.origin;
        select(session.origin, session.speed);
        cursor.store(session.origin, std::memory_order_relaxed);
        speed = active.scrubbing() ? 1.f : session.speed;
        dsp.setSampleRate(rate);
        dsp.setChannels(channels);
        dsp.setTempo(speed);
        dsp.setSetting(SETTING_USE_QUICKSEEK, 1);
        // Общее окно для всего диапазона, включая ¼×. Ограничиваем задержку смены темпа одной порцией DSP.
        dsp.setSetting(SETTING_SEQUENCE_MS, 40);
        dsp.setSetting(SETTING_SEEKWINDOW_MS, 12);
        if (active.scrubbing()) {
            DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "Video scrub: mode=%d speed=%.2fx rate=%u channels=%u origin=%llu",
                        int(active.mode), active.speed, rate, channels, (unsigned long long)session.origin);
            return true;
        }
        while (position < length && !dsp.numSamples() && feed()) {}
        DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "SoundTouch: tempo=%.2fx rate=%u channels=%u origin=%llu sequence=%dms seek=%dms",
                    speed, rate, channels, (unsigned long long)session.origin,
                    dsp.getSetting(SETTING_SEQUENCE_MS), dsp.getSetting(SETTING_SEEKWINDOW_MS));
        return true;
    }
};

#ifdef __linux__
// Перенаправляем отдельный выход узла в собственный граф. Остальные декодеры и устройство продолжают работу.
bool SoundManager::AlsaSession::add(PcmSession& pcm, bool play) {
    if (pcm.alsa) return !play || ma_sound_start(pcm.sound) == MA_SUCCESS;
    const auto id = reinterpret_cast<uintptr_t>(&pcm);
    auto track = std::make_unique<Track>();
    auto config = ma_node_graph_config_init(2);
    auto result = ma_node_graph_init(&config, nullptr, &track->graph);
    if (result != MA_SUCCESS) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "ALSA PCM graph initialization failed result=%d", result);
        return false;
    }
    result = ma_node_attach_output_bus(pcm.sound, 0, ma_node_graph_get_endpoint(&track->graph), 0);
    if (result != MA_SUCCESS) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "ALSA PCM graph attachment failed result=%d", result);
        ma_node_graph_uninit(&track->graph, nullptr);
        return false;
    }
    if (pcm.tempo) pcm.tempo->leadMs = &pcm.leadMs;
    pcm.alsa = this;
    auto* entry = track.get();
    tracks.emplace(&pcm, std::move(track));
    auto render = [entry, &pcm, sound = owner](float* out, unsigned count, const StreamRender& timing) {
        if (entry->end.load() != UINT64_MAX) return;
        std::lock_guard guard(pcm.renderLock);
        pcm.leadMs = timing.queueUs / 1000.;
        auto* probe = pcm.tempo ? pcm.tempo->resume : nullptr;
        if (probe && !probe->callback) probe->callback = steady_us();
        if (ma_node_graph_read_pcm_frames(&entry->graph, out, count, nullptr) != MA_SUCCESS) {
            std::fill_n(out, count * 2, 0.f);
            ++sound->m_renderErrors;
        }
        if (probe && probe->signal && !probe->mix) {
            const auto first = std::find_if(out, out + 2 * count, [](float v) { return v != 0.f; });
            if (first != out + 2 * count) {
                probe->mix = steady_us();
                probe->measured = true;
                probe->output = timing.firstUs + (first - out) / 2 * 1000 / 48;
            }
        }
        if (!ma_sound_is_playing(pcm.sound)) entry->end = entry->producer->status().next + count;
    };
    try {
        const auto clock = pcm.video ? AlsaMixSource::Clock::Live : AlsaMixSource::Clock::Local;
        entry->producer = std::make_unique<AlsaMixSource>(id, StreamMixBuffer::DefaultReserve, std::move(render), clock);
    } catch (const std::exception& e) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "ALSA PCM worker failed: %s", e.what());
        remove(pcm);
        return false;
    }
    if (play && ma_sound_start(pcm.sound) != MA_SUCCESS) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "ALSA PCM playback failed");
        remove(pcm);
        return false;
    }
    owner->publishStreamList();
    return true;
}

void SoundManager::AlsaSession::remove(PcmSession& pcm) {
    auto track = tracks.extract(&pcm);
    if (owner->m_alsaSession) owner->publishStreamList();
    track.mapped()->producer.reset();
    if (pcm.tempo) pcm.tempo->leadMs = &owner->m_pcmLeadMs;
    pcm.alsa = nullptr;
    const auto result = ma_node_attach_output_bus(pcm.sound, 0, ma_engine_get_endpoint(owner->m_engine), 0);
    if (result != MA_SUCCESS) DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "ALSA PCM graph restore failed result=%d", result);
    ma_node_graph_uninit(&track.mapped()->graph, nullptr);
}
#endif

ma_result SoundManager::startPcmNode(PcmSession& session) {
#ifdef __linux__
    if (m_alsaSession) return m_alsaSession->add(session, true) ? MA_SUCCESS : MA_ERROR;
#endif
    return ma_sound_start(session.sound);
}

void SoundManager::PcmSession::releaseOutput() {
#ifdef __linux__
    if (alsa) alsa->remove(*this);
#endif
}

/* Detach ждёт читателя графа; владелец PCM освобождается последним. */
SoundManager::PcmSession::~PcmSession() {
    releaseOutput();
    if (sound) { ma_sound_uninit(sound); delete sound; }
    tempo.reset();
    if (compressor && compressor->processed)
        DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "Video compressor: final gain=%.2fdB frames=%llu held=%llu peakLimited=%llu", compressor->gainDb(),
                    (unsigned long long)compressor->processed, (unsigned long long)compressor->held, (unsigned long long)compressor->limited);
    if (buffer) { ma_audio_buffer_uninit(buffer); delete buffer; }
}

SoundManager::PcmSession* SoundManager::pcmSession(PlaybackId id) const {
    auto it = m_pcmSessions.find(id);
    return it == m_pcmSessions.end() ? nullptr : it->second.get();
}

/* Новый узел имеет пустой read/resampler cache; общий PCM и handle сохраняются. */
bool SoundManager::createPcmNode(PcmSession& session, bool playing) {
    session.tempo.reset();
    ma_data_source* source = session.buffer;
    if (session.adjustable) {
        session.tempo = std::make_unique<PcmSession::Tempo>();
        session.tempo->leadMs = &m_pcmLeadMs;
        if (!session.tempo->init(session)) return false;
        source = static_cast<ma_data_source_base*>(session.tempo.get());
    }
    auto* sound = new ma_sound{};
    ma_result result = ma_sound_init_from_data_source(m_engine, source, 0, nullptr, sound);
    if (result != MA_SUCCESS) {
        delete sound;
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "playback: node init failed result=%d", result);
        return false;
    }
    session.sound = sound;
    session.detached = false;
    ma_sound_set_volume(sound, m_volume * session.gain);
    if (playing && startPcmNode(session) != MA_SUCCESS) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "playback: node start failed");
        ma_sound_uninit(sound); delete sound; session.sound = nullptr;
        return false;
    }
    return true;
}

void SoundManager::shutdown() {
    if (!m_initialized) return;
    m_recoveryTimer.stop();
    m_initialized = false;
    m_resetting = true;
    emit contextAboutToReset();
    m_output.close(); m_outputSleeping = false; m_outputIdleSince = -1;
#if defined(__linux__) || defined(_WIN32)
    m_exclusiveFailed = false; m_exclusiveOutputReason.clear();
#endif
#ifdef __linux__
    m_linuxDirectSwitchAt = 0; m_alsaOutputHandoff.begin(0);
    if (!m_captureWarnings.isEmpty()) { m_captureWarnings.clear(); emit captureWarningChanged(); }
#endif
    setOutputWarning({});
    m_voiceRoutes.clear(); m_voices = {}; m_voiceSelections.clear();
    refreshDirectReferenceRoutes();
    m_pcmSessions.clear();
    m_videoResumes.clear();
    stopMusic();

    m_sounds.clear();

    DEBUG_DEBUG(DEBUG_CATEGORY_GENERAL, "SoundManager: before ma_engine_uninit engine=%p", (void*)m_engine);
    if (m_engine) { ma_engine_uninit(m_engine); delete m_engine; m_engine = nullptr; }
    if (m_musicResources) { ma_resource_manager_uninit(m_musicResources); delete m_musicResources; m_musicResources = nullptr; }
    DEBUG_DEBUG(DEBUG_CATEGORY_GENERAL, "SoundManager: after ma_engine_uninit");
    if (m_context) { ma_context_uninit(m_context); delete m_context; m_context = nullptr; }
    if (this == instance()) audio_diag_stop();
    m_loopName.clear();
}

void SoundManager::setEnabled(bool enabled) { m_enabled = enabled; }

bool SoundManager::isEnabled() const { return m_enabled; }

void SoundManager::setVolume(float volume) {
    if (volume < 0.0f) volume = 0.0f;
    if (volume > 1.0f) volume = 1.0f;
    m_volume = volume;
}

float SoundManager::volume() const { return m_volume; }

void SoundManager::setEvent(const QString& name, bool enabled, float volume) {
    if (volume < 0.0f) volume = 0.0f;
    if (volume > 1.0f) volume = 1.0f;
    EventSettings es;
    es.enabled = enabled;
    es.volume = volume;
    m_eventSettings[name] = es;
    DEBUG_DEBUG(DEBUG_CATEGORY_GENERAL, "SoundManager: event '%s' enabled=%d vol=%.2f",
                qPrintable(name), enabled, volume);
}

SoundManager::EventSettings SoundManager::eventSettings(const QString& name) const {
    return m_eventSettings.value(name);
}

bool SoundManager::loadSound(const QString& name, const QString& filePath) {
    if (!m_initialized) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "SoundManager: not initialized, cannot load '%s'", qPrintable(name));
        return false;
    }
    if (m_sounds.contains(name)) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "SoundManager: sound '%s' already loaded", qPrintable(name));
        return false;
    }

    QFile f(filePath);
    if (!f.open(QIODevice::ReadOnly)) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "SoundManager: cannot open '%s'", qPrintable(filePath));
        return false;
    }

    QByteArray encoded = f.readAll();
    f.close();
    /* Декодируем короткие сигналы при загрузке, до playback: hardware callback читает только PCM. */
    ma_decoder_config decConfig = ma_decoder_config_init(ma_format_s16, 2, 48000);
    ma_uint64 frames = 0; void* decoded = nullptr;
    ma_result result = ma_decode_memory(encoded.constData(), encoded.size(), &decConfig, &frames, &decoded);
    if (result != MA_SUCCESS || !frames) {
        ma_free(decoded, &decConfig.allocationCallbacks);
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "SoundManager: decode '%s' failed result=%d frames=%llu",
                    qPrintable(name), result, (unsigned long long)frames);
        return false;
    }
    LoadedSound ls;
    ls.pcm = std::make_shared<PcmSession>();
    ls.pcm->frames = frames; ls.pcm->rate = 48000;
    ma_audio_buffer_config bufferConfig = ma_audio_buffer_config_init(ma_format_s16, 2, frames, decoded, nullptr);
    bufferConfig.sampleRate = 48000;
    ls.pcm->buffer = new ma_audio_buffer{};
    result = ma_audio_buffer_init_copy(&bufferConfig, ls.pcm->buffer);
    ma_free(decoded, &decConfig.allocationCallbacks);
    if (result != MA_SUCCESS) {
        delete ls.pcm->buffer; ls.pcm->buffer = nullptr;
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "SoundManager: signal PCM init failed result=%d", result);
        return false;
    }
    if (!createPcmNode(*ls.pcm, false)) return false;
    m_sounds.insert(name, ls);
    DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "SoundManager: predecoded '%s' frames=%llu rate=48000 ch=2",
               qPrintable(name), (unsigned long long)frames);
    return true;
}

void SoundManager::play(const QString& name) {
    if (!m_enabled) return;
    const EventSettings es = m_eventSettings.value(name);
    if (es.enabled) preview(name, m_volume * es.volume);
}

bool SoundManager::preview(const QString& name, float volume) {
    if (!m_initialized) { DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "Sound preview: mixer not initialized event=%s", qPrintable(name)); return false; }
    auto it = m_sounds.find(name);
    if (it == m_sounds.end()) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "Sound preview: event not loaded name=%s", qPrintable(name)); return false;
    }
    auto& pcm = *it->pcm;
    pcm.releaseOutput();
    if (pcm.sound) { ma_sound_uninit(pcm.sound); delete pcm.sound; pcm.sound = nullptr; }
    ma_audio_buffer_seek_to_pcm_frame(pcm.buffer, 0);
    if (!createPcmNode(pcm, false)) return false;
    ma_sound_set_volume(pcm.sound, std::clamp(volume, 0.0f, 1.0f));
    const ma_result result = startPcmNode(pcm);
    if (result != MA_SUCCESS) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "Sound preview: start failed event=%s result=%d", qPrintable(name), result); return false;
    }
    startOutputIfNeeded();
    DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "Sound preview: event=%s volume=%.2f", qPrintable(name), volume);
    return true;
}

void SoundManager::playLoop(const QString& name) {
    if (!m_enabled) return;
    if (!m_initialized) { DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "SoundManager::playLoop: not initialized"); return; }

    /* остановить предыдущий цикл (иначе call_connecting + call_ringing звучат вместе) */
    stopLoop();

    EventSettings es = m_eventSettings.value(name);
    if (!es.enabled) return;

    auto it = m_sounds.find(name);
    if (it == m_sounds.end()) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "SoundManager::playLoop: sound '%s' not loaded", qPrintable(name));
        return;
    }

    auto& pcm = *it->pcm;
    pcm.releaseOutput();
    if (pcm.sound) { ma_sound_uninit(pcm.sound); delete pcm.sound; pcm.sound = nullptr; }
    ma_audio_buffer_seek_to_pcm_frame(pcm.buffer, 0);
    if (!createPcmNode(pcm, false)) return;
    ma_sound* s = pcm.sound;
    ma_sound_stop(s);
    ma_sound_set_volume(s, m_volume * es.volume);
    ma_sound_set_looping(s, MA_TRUE);
    if (startPcmNode(pcm) != MA_SUCCESS) { DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "SoundManager: loop start failed '%s'", qPrintable(name)); return; }
    m_loopName = name;
    startOutputIfNeeded();
}

void SoundManager::stopLoop() {
    if (m_loopName.isEmpty()) return;
    auto it = m_sounds.find(m_loopName);
    m_loopName.clear();
    if (it == m_sounds.end()) return;
    ma_sound* s = it->pcm->sound;
    if (!s) return;
    ma_sound_stop(s);
    it->pcm->releaseOutput();
    ma_sound_set_looping(s, MA_FALSE);
    ma_sound_seek_to_pcm_frame(s, 0);
}

ma_context* SoundManager::context() {
    return m_context;
}

SoundManager::PlaybackId SoundManager::playRawPcm(const int16_t* pcm, int frameCount, int sampleRate, int channels,
                                                  std::shared_ptr<std::vector<int16_t>> owner, bool transient,
                                                  float gain, std::optional<float> speed, VideoAudioMode mode) {
    if (!m_engine || !m_initialized || !pcm || frameCount <= 0 || sampleRate <= 0 || channels < 1 || channels > 2) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "playback: invalid PCM frames=%d rate=%d ch=%d ready=%d",
                    frameCount, sampleRate, channels, m_initialized);
        return 0;
    }
    if (owner && (pcm != owner->data() || (size_t)frameCount > owner->size() / channels)) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "playback: PCM owner does not contain requested frames");
        return 0;
    }
    auto session = std::make_unique<PcmSession>();
    session->owner = std::move(owner);
    session->gain = std::clamp(gain, 0.f, 1.f);
    session->adjustable = speed.has_value();
    session->mode = mode;
    session->speed = std::clamp(speed.value_or(1.f), -3.f, 3.f);
    session->frames = frameCount; session->rate = sampleRate; session->transient = transient;
    ma_audio_buffer_config config = ma_audio_buffer_config_init(ma_format_s16, channels, frameCount, pcm, nullptr);
    config.sampleRate = sampleRate;
    auto* buffer = new ma_audio_buffer{};
    ma_result result = session->owner ? ma_audio_buffer_init(&config, buffer) : ma_audio_buffer_init_copy(&config, buffer);
    if (result != MA_SUCCESS) {
        delete buffer;
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "playback: PCM buffer init failed result=%d", result);
        return 0;
    }
    session->buffer = buffer;
    if (!createPcmNode(*session, true)) return 0;
    PlaybackId id = ++m_nextPlaybackId;
    m_pcmSessions.emplace(id, std::move(session));
    startOutputIfNeeded();
    DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "playback: started id=%llu frames=%d rate=%d ch=%d transient=%d",
               (unsigned long long)id, frameCount, sampleRate, channels, transient);
    return id;
}

SoundManager::PlaybackId SoundManager::playVideoPcm(std::shared_ptr<VideoPcm> pcm, uint64_t frame, float gain, float speed, VideoAudioMode mode) {
    if (!m_engine || !m_initialized || !pcm) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "Video PCM: mixer or source unavailable");
        return 0;
    }
    auto session = std::make_unique<PcmSession>();
    session->video = std::move(pcm);
    session->compressor = std::make_unique<VideoCompressor>();
    session->rate = session->video->rate;
    session->frames = session->video->frames.load();
    session->origin = std::min(frame, session->frames);
    session->gain = gain;
    session->speed = speed;
    session->mode = mode;
    session->adjustable = true;
    if (!createPcmNode(*session, false)) return 0;
    const auto id = ++m_nextPlaybackId;
    m_pcmSessions.emplace(id, std::move(session));
    DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "Video PCM: prepared id=%llu frame=%llu", (unsigned long long)id, (unsigned long long)frame);
    return id;
}

void SoundManager::setVideoCompressor(PlaybackId id, int db) {
    auto* session = pcmSession(id);
    if (!session || !session->compressor) {
        DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "Video compressor: missing video id=%llu", (unsigned long long)id);
        return;
    }
    float gain;
    {
        std::lock_guard guard(session->alsa ? session->renderLock : m_engineRenderLock);
        session->compressor->configure(db);
        gain = session->compressor->gainDb();
    }
    DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "Video compressor: id=%llu max=%ddB gain=%.2fdB rise=2 release=10 minSpeed=0.1",
                (unsigned long long)id, db, gain);
}

void SoundManager::beginVideoResume(PlaybackId id, int64_t startUs, qint64 pauseMs) {
    auto* session = pcmSession(id);
    if (!session || !session->tempo) {
        DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "Video resume: missing PCM id=%llu", (unsigned long long)id);
        return;
    }
    const bool cold = !m_output.started();
    std::lock_guard guard(session->alsa ? session->renderLock : m_engineRenderLock);
    auto& probe = m_videoResumes[id];
    probe = {};
    probe.start = startUs;
    probe.pauseMs = pauseMs;
    probe.cold = cold;
    session->tempo->resume = &probe;
}

void SoundManager::reportVideoResume(PlaybackId id, int64_t frameUs, const char* reason) {
    auto* session = pcmSession(id);
    VideoResume probe;
    {
        std::lock_guard guard(session && session->alsa ? session->renderLock : m_engineRenderLock);
        const auto it = m_videoResumes.find(id);
        if (it == m_videoResumes.end()) return;
        if (session && session->tempo) session->tempo->resume = nullptr;
        probe = it->second;
        m_videoResumes.erase(it);
    }
    const auto ms = [&](int64_t at) { return at ? (at - probe.start) / 1000. : -1.; };
    DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "Video resume: id=%llu pause=%lldms cold=%d from_play_ms: started=%.1f callback=%.1f "
               "video=%.1f pcm=%.1f signal=%.1f mix=%.1f output=%.1f measured=%d dsp=%d gain=%.3f gap_frames=%llu report=%s",
               (unsigned long long)id, (long long)probe.pauseMs, probe.cold, ms(probe.started), ms(probe.callback),
               ms(frameUs), ms(probe.pcm), ms(probe.signal), ms(probe.mix), ms(probe.output), probe.measured, probe.mode,
               session ? m_volume * session->gain : 0.f, (unsigned long long)probe.gaps, reason);
}

void SoundManager::setVideoPaused(PlaybackId id, bool paused) {
    auto* session = pcmSession(id);
    if (!session || !session->video) {
        DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "Video pause: missing session id=%llu", (unsigned long long)id);
        return;
    }
    if (session->videoPaused == paused) return;
    session->videoPaused = paused;
    DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "Video pause: id=%llu holdOutput=%d started=%d generation=%llu",
                (unsigned long long)id, paused, m_output.started(), (unsigned long long)m_outputGeneration.load());
}

void SoundManager::pausePcm(PlaybackId id) {
    auto* session = pcmSession(id);
    if (!session || !session->sound) return;
    ma_result result = ma_sound_stop(session->sound);
    session->releaseOutput();
    /* Stop меняет флаг; detach также ждёт уже начатое чтение и фиксирует cursor. */
    if (result == MA_SUCCESS && !session->detached) {
        result = ma_node_detach_output_bus(session->sound, 0);
        if (result == MA_SUCCESS) session->detached = true;
    }
    if (result != MA_SUCCESS) DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "playback: pause failed id=%llu result=%d", (unsigned long long)id, result);
}

void SoundManager::resumePcm(PlaybackId id) {
    auto* session = pcmSession(id);
    if (!session || !session->sound) return;
    ma_result result = MA_SUCCESS;
    if (session->detached) {
        result = ma_node_attach_output_bus(session->sound, 0, ma_engine_get_endpoint(m_engine), 0);
        if (result == MA_SUCCESS) session->detached = false;
    }
    // Пауза не входит в интервал экстраполяции координаты.
    if (session->tempo && videoScrubs(session->mode, session->speed)) session->tempo->publish();
    if (result == MA_SUCCESS) result = startPcmNode(*session);
    if (result != MA_SUCCESS) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "playback: resume failed id=%llu result=%d", (unsigned long long)id, result); return;
    }
    startOutputIfNeeded();
    if (m_output.started() && m_videoResumes.count(id)) {
        std::lock_guard guard(session->alsa ? session->renderLock : m_engineRenderLock);
        auto& probe = m_videoResumes.at(id);
        if (!probe.started) probe.started = steady_us();
    }
}

void SoundManager::stopPcm(PlaybackId id) {
    if (m_videoResumes.count(id)) reportVideoResume(id, 0, "stop");
    if (m_pcmSessions.erase(id)) DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "playback: stopped id=%llu", (unsigned long long)id);
}

uint64_t SoundManager::PcmSession::cursor(uint64_t rendered) const {
    if (tempo) return videoScrubs(mode, speed) ? tempo->target() : tempo->cursor.load(std::memory_order_relaxed);
    const auto offset = uint64_t(double(rendered) * rate * speed / 48000);
    return std::min(frames, origin + offset);
}

uint64_t SoundManager::pcmCursor(PlaybackId id) const {
    auto* session = pcmSession(id);
    if (!session || !session->sound) return 0;
    return session->cursor(ma_sound_get_time_in_pcm_frames(session->sound));
}

void SoundManager::setPcmMix(PlaybackId id, float gain, float speed, VideoAudioMode mode, std::optional<double> anchorMs) {
    auto* session = pcmSession(id);
    if (!session || !session->sound) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "playback: mix missing id=%llu", (unsigned long long)id);
        return;
    }
    session->gain = std::clamp(gain, 0.f, 1.f);
    ma_sound_set_volume(session->sound, m_volume * session->gain);
    speed = std::clamp(speed, -3.f, 3.f);
    if (speed == session->speed && mode == session->mode) return;
    const bool scrub = videoScrubs(mode, speed);
    if (session->tempo) {
        auto& tempo = *session->tempo;
        const bool wasScrub = videoScrubs(session->mode, session->speed);
        const auto frame = anchorMs ? uint64_t(std::llround(std::max(0., *anchorMs) * tempo.rate / 1000.)) : pcmCursor(id);
        if (wasScrub && !scrub) tempo.cursor.store(frame, std::memory_order_relaxed);
        if (scrub != wasScrub || mode != session->mode)
            DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "Video audio: id=%llu %.3fx -> %.3fx mode=%d scrub=%d anchor=%.2fms crossfade=%u frames",
                        (unsigned long long)id, session->speed, speed, int(mode), scrub, frame * 1000. / tempo.rate, tempo.fade);
        session->speed = speed;
        session->mode = mode;
        tempo.command = {speed, mode, {VideoPlaybackClock::Linear, frame * 1000. / tempo.rate, speed}};
        tempo.publish();
        DEBUG_TRACE(DEBUG_CATEGORY_MEDIA, "Video audio: id=%llu speed=%.3fx", (unsigned long long)id, speed);
        return;
    }
    session->adjustable = true;
    session->mode = mode;
    const bool playing = ma_sound_is_playing(session->sound);
    if (playing) pausePcm(id);
    const auto frame = pcmCursor(id);
    session->speed = speed;
    if (!seekPcm(id, frame)) return;
    if (playing && (scrub || frame < session->frames)) resumePcm(id);
    DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "playback: id=%llu rate=%.2fx frame=%llu",
                (unsigned long long)id, speed, (unsigned long long)session->origin);
}

bool SoundManager::isPcmPlaying(PlaybackId id) const {
    auto* session = pcmSession(id);
#ifdef __linux__
    if (session && session->alsa) return !session->alsa->tracks.at(session)->drained();
#endif
    return session && session->sound && ma_sound_is_playing(session->sound);
}

int SoundManager::pcmSampleRate(PlaybackId id) const {
    auto* session = pcmSession(id);
    return session ? session->rate : 0;
}

void SoundManager::limitPcm(PlaybackId id, uint64_t ready, float scale) {
    auto* session = pcmSession(id);
    if (!session || !session->tempo) return;
    session->tempo->ready.store(ready, std::memory_order_relaxed);
    session->tempo->scale.store(scale, std::memory_order_relaxed);
}

void SoundManager::fadePcm(PlaybackId id, float from, float to, int ms) {
    auto* session = pcmSession(id);
    if (!session || !session->sound) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "Video fade: missing PCM id=%llu", (unsigned long long)id);
        return;
    }
    ma_sound_set_fade_in_milliseconds(session->sound, from, to, std::max(0, ms));
    DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "Video fade: id=%llu from=%.3f to=%.3f duration=%dms", (unsigned long long)id, from, to, ms);
}

bool SoundManager::jogPcm(PlaybackId id, const VideoPlaybackClock& clock) {
    auto* session = pcmSession(id);
    if (!session || !session->tempo || !videoScrubs(session->mode, session->speed)) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "Video jog: no scrub source id=%llu", (unsigned long long)id);
        return false;
    }
    auto& tempo = *session->tempo;
    tempo.command.clock = clock;
    tempo.publish();
    DEBUG_TRACE(DEBUG_CATEGORY_MEDIA, "Video jog: ms=%.2f rate=%.3fx phase=%d", clock.position, clock.rate, int(clock.kind));
    return true;
}

bool SoundManager::seekPcm(PlaybackId id, uint64_t frame) {
    auto* session = pcmSession(id);
    if (!session || !session->sound) { DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "playback: seek missing id=%llu", (unsigned long long)id); return false; }
    if (session->tempo && videoScrubs(session->mode, session->speed)) {
        const auto speed = session->speed * session->tempo->scale.load(std::memory_order_relaxed);
        return jogPcm(id, {VideoPlaybackClock::Linear, frame * 1000. / session->rate, speed});
    }
    bool playing = ma_sound_is_playing(session->sound);
    session->releaseOutput();
    ma_sound_uninit(session->sound); delete session->sound; session->sound = nullptr;
    session->origin = std::min(frame, session->frames);
    ma_result result = session->video ? MA_SUCCESS : ma_audio_buffer_seek_to_pcm_frame(session->buffer, session->origin);
    if (result != MA_SUCCESS || !createPcmNode(*session, playing)) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "playback: seek failed id=%llu frame=%llu result=%d",
                    (unsigned long long)id, (unsigned long long)frame, result);
        return false;
    }
    DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "playback: seek id=%llu frame=%llu", (unsigned long long)id, (unsigned long long)session->origin);
    return true;
}

// Переводить кадры с округлением до ближайшего, не умножая позицию целиком на частоту.
static bool scaleMusicFrame(uint64_t frame, uint32_t from, uint32_t to, uint64_t& scaled) {
    const uint64_t tail = ((frame % from) * to + from / 2) / from;
    const uint64_t whole = frame / from;
    if (whole > (UINT64_MAX - tail) / to) return false;
    scaled = whole * to + tail;
    return true;
}

ma_sound* SoundManager::openMusicDeck(const QString& path, uint32_t& rate) {
    auto sound = std::make_unique<ma_sound>();
    const auto filename = path.toStdWString();
    // Длина уже проверена при импорте. UNKNOWN_LENGTH не даёт повторному скану MP3 блокировать GUI.
    const auto flags = MA_SOUND_FLAG_STREAM | MA_SOUND_FLAG_UNKNOWN_LENGTH | MA_SOUND_FLAG_NO_SPATIALIZATION | MA_SOUND_FLAG_NO_PITCH;
    auto result = ma_sound_init_from_file_w(m_engine, filename.c_str(), flags, nullptr, nullptr, sound.get());
    if (result != MA_SUCCESS) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "MP3 audio: stream init failed path=%s result=%d", qPrintable(path), result);
        return nullptr;
    }

    // Ресурсный декодер может преобразовать частоту файла в частоту микшера.
    ma_uint32 streamRate = 0;
    result = ma_sound_get_data_format(sound.get(), nullptr, nullptr, &streamRate, nullptr, 0);
    if (result != MA_SUCCESS || !streamRate) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "MP3 audio: format failed path=%s result=%d stream_rate=%u", qPrintable(path), result, streamRate);
        ma_sound_uninit(sound.get());
        return nullptr;
    }
    rate = streamRate;
    result = ma_node_attach_output_bus(sound.get(), 0, m_musicFade.get(), 0);
    if (result != MA_SUCCESS) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "MP3 audio: attach to fade node failed path=%s result=%d", qPrintable(path), result);
        ma_sound_uninit(sound.get());
        return nullptr;
    }
    return sound.release();
}

bool SoundManager::playMusic(const QString& path, uint64_t frames, int rate, float volume, bool fadeIn, uint64_t startFrame,
                             std::function<bool()> preroll) {
    stopMusic();
    if (!m_engine || !m_initialized || path.isEmpty() || rate <= 0 || (startFrame && startFrame >= frames)) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "MP3 audio: cannot open path=%s mixer_ready=%d rate=%d start_frame=%llu",
                    qPrintable(path), m_initialized, rate, (unsigned long long)startFrame);
        return false;
    }

    auto fade = std::make_unique<MusicFade>(ma_engine_get_sample_rate(m_engine), volume, this);
    fade->channels = ma_engine_get_channels(m_engine);
    fade->spectrum = m_musicSpectrum.get();
    fade->position = fadeIn ? 0 : fade->length;
    static const ma_node_vtable vtable{MusicFade::process, nullptr, 1, 1, MA_NODE_FLAG_PASSTHROUGH};
    auto config = ma_node_config_init();
    config.vtable = &vtable; config.pInputChannels = config.pOutputChannels = &fade->channels;
    auto result = ma_node_init(ma_engine_get_node_graph(m_engine), &config, nullptr, fade.get());
    if (result != MA_SUCCESS) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "MP3 audio: fade node init failed path=%s result=%d", qPrintable(path), result);
        return false;
    }
    result = ma_node_attach_output_bus(fade.get(), 0, ma_engine_get_endpoint(m_engine), 0);
    if (result != MA_SUCCESS) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "MP3 audio: fade node attach failed path=%s result=%d", qPrintable(path), result);
        ma_node_uninit(fade.get(), nullptr);
        return false;
    }
    m_musicFade = std::move(fade);
    uint32_t streamRate = 0, standbyRate = 0;
    m_music = openMusicDeck(path, streamRate);
    if (!m_music) { stopMusic(); return false; }
    m_musicStandby = openMusicDeck(path, standbyRate);
    if (!m_musicStandby || streamRate != standbyRate) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "MP3 audio: missing compatible standby path=%s active_rate=%u standby_rate=%u",
                    qPrintable(path), streamRate, standbyRate);
        stopMusic();
        return false;
    }
    const auto indexResult = chatgui_mp3_index_start(m_music, path.toStdWString().c_str(), frames);
    if (indexResult != MA_SUCCESS) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "MP3 audio: fast seek unavailable path=%s result=%d", qPrintable(path), indexResult);
    } else {
        const auto share = chatgui_mp3_index_share(m_musicStandby, m_music);
        if (share != MA_SUCCESS) {
            DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "MP3 audio: standby index attach failed path=%s result=%d", qPrintable(path), share);
            stopMusic();
            return false;
        }
    }
    m_musicSourceRate = uint32_t(rate);
    m_musicStreamRate = streamRate;
    m_musicStartPending = true;
    m_musicStartFadeIn = fadeIn;
    if (!startFrame) m_musicPrerollRequested = std::move(preroll);
    DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "MP3 audio: stream prepared path=%s source_rate=%u stream_rate=%u frame=%llu output_ready=%d",
               qPrintable(path), m_musicSourceRate, m_musicStreamRate, (unsigned long long)startFrame, m_output.playbackReady());
    if (startFrame) {
        m_musicStartingAtSeek = true;
        if (!seekMusic(startFrame)) { stopMusic(); return false; }
    }
    startOutputIfNeeded();
    return startPreparedMusic();
}

bool SoundManager::cancelPrerollLocked() {
    if (!m_musicPreroll) return false;
    const bool waiting = !m_musicPreroll->renderedUs;
    if (waiting) {
        ma_sound_stop(m_music);
        ma_sound_reset_start_time(m_music);
    }
    m_musicPreroll.reset();
    return waiting;
}

bool SoundManager::startPreparedMusic() {
    if (!m_music || m_musicPaused || m_musicSeek) return true;
#ifdef __linux__
    if (m_alsaSession && !m_alsaSession->startMusic()) return false;
#endif
    bool cancelled = false, tracking = false;
    std::optional<MusicPreroll> started;
    {
        std::lock_guard guard(m_engineRenderLock);
        if (m_musicPreroll && !m_musicPreroll->renderedUs) {
            if (m_musicPreroll->invalid || m_musicPreroll->generation != m_outputGeneration.load() || !m_output.started()) {
                cancelled = cancelPrerollLocked();
                m_musicStartPending = true;
            } else tracking = true;
        } else if (m_musicPreroll && !m_musicPreroll->reported) {
            started = *m_musicPreroll;
            m_musicPreroll->reported = true;
        }
    }
    if (cancelled) {
        DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "MP3 audio: announced start cancelled after output change");
        emit musicPrerollCancelled(true);
    }
    if (started) {
        m_musicPrerollRequested = {};
        DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "MP3 audio: scheduled PCM rendered frame=%llu output=%llu delta_us=%lld",
                   (unsigned long long)started->frame, (unsigned long long)started->generation,
                   (long long)(started->renderedUs - started->atUs));
    }
    if (tracking) {
        if (!m_musicSeekTimer.isActive()) m_musicSeekTimer.start();
        return true;
    }
    if (!m_musicStartPending) return true;
    if (!m_output.playbackReady()) {
        // Если устройство ещё не открылось, повтором открытия занимается recoverAudio с backoff.
        if (m_output.started() && !m_musicSeekTimer.isActive()) m_musicSeekTimer.start();
        return true;
    }
    ma_result result;
    uint64_t frame;
    int64_t scheduledUs = 0;
    const bool usePreroll = m_musicPrerollRequested && m_musicPrerollRequested();
    {
        std::lock_guard guard(m_engineRenderLock);
        if (usePreroll && m_outputClock.generation != m_outputGeneration.load()) {
            if (!m_musicSeekTimer.isActive()) m_musicSeekTimer.start();
            return true;
        }
        m_musicFade->position = m_musicStartFadeIn ? 0 : m_musicFade->length;
        m_musicFade->direction = 1;
        ma_sound_reset_stop_time(m_music);
        if (usePreroll) {
            using namespace Mp3NetworkAudio;
            const auto now = int64_t(get_time_us());
            const auto nextFrame = ma_engine_get_time_in_pcm_frames(m_engine);
            const auto firstUs = m_outputClock.endUs + (int64_t(nextFrame) - int64_t(m_outputClock.endFrame)) * 1000000 / int64_t(Rate);
            const auto bounded = std::clamp(firstUs, now, now + int64_t(MaxFutureStartUs - ScheduledStartUs));
            const auto start = nextFrame + Rate * ScheduledStartUs / 1000000;
            scheduledUs = bounded + ScheduledStartUs;
            m_musicPreroll = MusicPreroll{m_outputClock.generation, start, scheduledUs};
            ma_sound_set_start_time_in_pcm_frames(m_music, start);
            if (bounded != firstUs) DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "MP3 audio: bounded output clock first_us=%lld now_us=%lld",
                                               (long long)firstUs, (long long)now);
        }
        result = ma_sound_start(m_music);
        frame = ma_sound_get_time_in_pcm_frames(m_music);
    }
    if (result != MA_SUCCESS) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "MP3 audio: prepared stream start failed result=%d", result);
        stopMusic();
        return false;
    }
    m_musicStartPending = false;
    if (scheduledUs) {
        m_musicSeekTimer.start();
        DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "MP3 audio: start scheduled anchor_us=%lld preroll_ms=500 stream_frame=%llu",
                   (long long)scheduledUs, (unsigned long long)frame);
    } else {
        m_musicSeekTimer.stop();
        m_musicPrerollRequested = {};
        DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "MP3 audio: stream started output_ready=1 stream_frame=%llu fade_ms=%u",
                   (unsigned long long)frame, m_musicStartFadeIn ? MusicFadeMs : 0);
    }
    emit musicStarted();
    return true;
}

bool SoundManager::setMusicPaused(bool paused, bool fade) {
    if (!m_music) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "MP3 audio: pause requested without a stream paused=%d", paused);
        return false;
    }
    ma_result result = MA_SUCCESS;
    int fadeFrames = 0;
    {
        std::lock_guard guard(m_engineRenderLock);
        if (paused == m_musicPaused) return true;
        if (paused) {
            m_musicPrerollRequested = {};
            cancelPrerollLocked();
        }
        const bool fadingAudio = ma_sound_is_playing(m_music) && !ma_sound_at_end(m_music);
        if (paused) {
            fadeFrames = fade && fadingAudio && m_output.started() ? m_musicFade->position : 0;
            m_musicFade->direction = -1;
            if (fadeFrames > 0) ma_sound_set_stop_time_in_pcm_frames(m_music, ma_engine_get_time_in_pcm_frames(m_engine) + fadeFrames);
            else { m_musicFade->position = 0; result = ma_sound_stop(m_music); }
        } else {
            if (!fadingAudio) {
                m_musicFade->position = fade ? 0 : m_musicFade->length;
                m_musicSpectrum->reset();
                m_musicStartPending = true;
                m_musicStartFadeIn = fade;
            } else if (!fade) m_musicFade->position = m_musicFade->length;
            m_musicFade->direction = 1;
            fadeFrames = m_musicFade->length - m_musicFade->position;
            ma_sound_reset_stop_time(m_music);
        }
        if (result == MA_SUCCESS) {
            m_musicPaused = paused;
            m_musicSpectrum->envelopeChanged();
        }
    }
    if (result == MA_SUCCESS) {
        DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "MP3 audio: %s fade_frames=%d rate=%u", paused ? "pause" : "resume",
                    fadeFrames, ma_engine_get_sample_rate(m_engine));
        if (!paused) {
            startOutputIfNeeded();
            return startPreparedMusic();
        }
    } else DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "MP3 audio: pause failed paused=%d result=%d", paused, result);
    return result == MA_SUCCESS;
}

bool SoundManager::seekMusic(uint64_t frame) {
    if (!m_music) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "MP3 audio: seek requested without a stream frame=%llu", (unsigned long long)frame);
        return false;
    }

    uint64_t streamFrame = 0;
    if (!scaleMusicFrame(frame, m_musicSourceRate, m_musicStreamRate, streamFrame) || streamFrame == UINT64_MAX) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "MP3 audio: seek target out of range source_frame=%llu source_rate=%u stream_rate=%u",
                    (unsigned long long)frame, m_musicSourceRate, m_musicStreamRate);
        return false;
    }

    bool cancelled;
    {
        std::lock_guard guard(m_engineRenderLock);
        m_musicPrerollRequested = {};
        cancelled = cancelPrerollLocked();
        if (cancelled && !m_musicPaused) m_musicStartPending = true;
    }
    if (cancelled) {
        DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "MP3 audio: announced start cancelled by seek frame=%llu", (unsigned long long)frame);
        emit musicPrerollCancelled(false);
    }
    if (m_musicSeek && m_musicSeek->stream != streamFrame) {
        m_musicPrepared.reset();
        if (chatgui_mp3_seek_busy(m_musicStandby)) chatgui_mp3_index_interrupt_seek(m_musicStandby);
    }
    m_musicSeek = MusicSeek{frame, streamFrame};
    return drainMusicSeek();
}

bool SoundManager::holdMusicSeek() const {
    if (!m_musicOrigin || m_musicPaused || ma_sound_at_end(m_music)) return false;
    const auto time = ma_sound_get_time_in_pcm_frames(m_music);
    return time > *m_musicOrigin && time - *m_musicOrigin < (ma_engine_get_sample_rate(m_engine) + 9) / 10;
}

bool SoundManager::drainMusicSeek() {
    if (!m_music || !m_musicSeek) return true;
    const auto seek = *m_musicSeek;
    ma_result result = MA_SUCCESS;
    if (!m_musicPrepared) {
        result = chatgui_mp3_prepare_seek(m_musicStandby, seek.stream);
        if (result == MA_SUCCESS) m_musicPrepared = seek.stream;
    }
    if (result == MA_SUCCESS) result = chatgui_mp3_seek_ready(m_musicStandby, Mp3SpectrumTap::Radius);
    if (result == MA_SUCCESS) {
        std::lock_guard guard(m_engineRenderLock);
        // Если пользователь перематывает уже на паузе, затухает старый звук, а не сдвигается новая позиция.
        const bool fadingOut = m_musicPaused && m_output.started() && ma_sound_is_playing(m_music) && !ma_sound_at_end(m_music);
        if (fadingOut || holdMusicSeek()) result = MA_BUSY;
        else {
            const bool playNow = !m_musicPaused && !m_musicStartPending && m_output.playbackReady();
            if (playNow) {
                ma_sound_reset_stop_time(m_musicStandby);
                result = ma_sound_start(m_musicStandby);
            }
            if (result == MA_SUCCESS) {
                ma_sound_stop(m_music);
                std::swap(m_music, m_musicStandby);
                m_musicOrigin = seek.stream;
                m_musicSpectrum->reset();
                if (!m_musicPaused && !playNow && !m_musicStartPending) { m_musicStartPending = true; m_musicStartFadeIn = false; }
            }
        }
    }
    if (result == MA_BUSY) {
        if (!m_musicSeekTimer.isActive()) m_musicSeekTimer.start();
        return true;
    }
    m_musicSeekTimer.stop();
    m_musicSeek.reset(); m_musicPrepared.reset();
    const bool starting = std::exchange(m_musicStartingAtSeek, false);
    if (result != MA_SUCCESS) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "MP3 audio: new block rejected source_frame=%llu stream_frame=%llu starting=%d result=%d",
                    (unsigned long long)seek.source, (unsigned long long)seek.stream, starting, result);
        if (starting) stopMusic();
        return false;
    }
    if (starting) DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "MP3 audio: restored frame=%llu paused=%d", (unsigned long long)seek.source, m_musicPaused);
    DEBUG_TRACE(DEBUG_CATEGORY_MEDIA, "MP3 audio: switched to prepared block source_frame=%llu", (unsigned long long)seek.source);
    if (!m_musicPaused) startOutputIfNeeded();
    return startPreparedMusic();
}

bool SoundManager::musicPosition(MusicPosition& position) const {
    std::lock_guard guard(m_engineRenderLock);
    ma_uint64 streamFrame = 0;
    const auto result = m_music ? ma_sound_get_cursor_in_pcm_frames(m_music, &streamFrame) : MA_INVALID_OPERATION;
    if (result != MA_SUCCESS) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "MP3 audio: cursor unavailable stream=%d result=%d", m_music != nullptr, result);
        return false;
    }
    uint64_t sourceFrame = 0;
    if (!scaleMusicFrame(streamFrame, m_musicStreamRate, m_musicSourceRate, sourceFrame)) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "MP3 audio: cursor out of range stream_frame=%llu source_rate=%u stream_rate=%u",
                    (unsigned long long)streamFrame, m_musicSourceRate, m_musicStreamRate);
        return false;
    }
    uint64_t playingFrame = 0;
    if (!scaleMusicFrame(ma_sound_get_time_in_pcm_frames(m_music), m_musicStreamRate, m_musicSourceRate, playingFrame)) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "MP3 audio: played cursor out of range source_rate=%u stream_rate=%u",
                    m_musicSourceRate, m_musicStreamRate);
        return false;
    }
    const auto scheduledUs = m_musicPreroll && !m_musicPreroll->invalid ? m_musicPreroll->atUs : 0;
    const auto firstUs = m_musicPreroll && m_musicPreroll->renderedUs ? m_musicPreroll->renderedUs : scheduledUs;
    const bool waiting = m_musicPreroll && (!m_musicPreroll->renderedUs || int64_t(get_time_us()) < firstUs);
    const bool ended = !m_musicSeek && !m_musicStartPending && !waiting && ma_sound_at_end(m_music);
    if (waiting) sourceFrame = playingFrame = 0;
    const auto presentationUs = m_outputClock.generation == m_outputGeneration.load() ? m_outputClock.endUs : 0;
    position = {m_musicSeek ? m_musicSeek->source : sourceFrame, ended, playingFrame, m_musicSeek.has_value(),
                m_musicPaused && !ended && ma_sound_is_playing(m_music), m_musicStartPending || waiting, scheduledUs, presentationUs};
    return true;
}

void SoundManager::updateMusicVadDuck() {
    if (!m_musicDuckDb && !m_musicDuck.targetDb() && !m_musicDuck.moving()) return;
    const auto now = stream_latency_now();
    bool stream = false, preview = false;
    if (m_musicDuckDb && now) {
        const auto snapshot = m_streamPreviewVad.load(std::memory_order_relaxed);
        const auto last = snapshot >> 1;
        const uint64_t previewHoldUs = uint64_t(m_musicDuckHoldMs) * 1000;
        // Если захват пропал без завершающего кадра, активная отметка истечёт сама, как VAD просматриваемого потока.
        preview = last && (((snapshot & 1) && now < last + 100000) || now < last + previewHoldUs);
        stream = stream_playback_audio_vad_duck(now, m_musicDuckHoldMs);
    }
    const int target = stream || preview ? m_musicDuckDb : 0;
    if (bool(m_musicDuck.targetDb()) != bool(target))
        DEBUG_DEBUG(DEBUG_CATEGORY_VAD, "MP3 host: VAD duck target_db=%d hold_ms=%d stream=%d preview=%d", target, m_musicDuckHoldMs, stream, preview);
    // Быстрая смена трека сохраняет усиление, но после длинной тишины не проигрываем давнее восстановление.
    if (!target && m_musicDuckAtUs && now > m_musicDuckAtUs + Mp3VadDuck::ReleaseMs * 1000) m_musicDuck = {};
    else m_musicDuck.target(target);
    m_musicDuckAtUs = now;
}

void SoundManager::setMusicVadDuck(int db, int holdMs) {
    if (db < 0 || db > Mp3NetworkAudio::MaxDuckDb || holdMs < 0 || holdMs > Mp3NetworkAudio::MaxDuckHoldMs) {
        DEBUG_WARN(DEBUG_CATEGORY_VAD, "MP3 host: invalid VAD duck depth_db=%d hold_ms=%d", db, holdMs); return;
    }
    std::lock_guard guard(m_engineRenderLock);
    m_musicDuckDb = db; m_musicDuckHoldMs = holdMs;
}

void SoundManager::publishStreamPreviewVad(bool active) {
    const auto now = active ? stream_latency_now() : 0;
    const uint64_t bit = 1;
    const auto old = now ? m_streamPreviewVad.exchange((now << 1) | bit, std::memory_order_relaxed)
                         : m_streamPreviewVad.fetch_and(~bit, std::memory_order_relaxed);
    if (bool(old & bit) != bool(now))
        DEBUG_DEBUG(DEBUG_CATEGORY_VAD, "MP3 host: stream preview VAD active=%d sample_us=%llu", !!now, (unsigned long long)(now ? now : old >> 1));
}

void SoundManager::observeMusic(Mp3SpectrumTap::Observer observer) {
    std::lock_guard guard(m_engineRenderLock);
    m_musicSpectrum->observe(observer);
}

void SoundManager::setMusicVolume(float volume) {
    if (!m_music || !m_musicFade) return;
    bool audible;
    {
        std::lock_guard guard(m_engineRenderLock);
        auto& fade = *m_musicFade;
        if (!fade.volume.setTarget(volume)) return;
        audible = ma_sound_is_playing(m_music) && !ma_sound_at_end(m_music) && (fade.direction > 0 || fade.position > 0);
        if (!audible) fade.volume.settle();
    }
    DEBUG_TRACE(DEBUG_CATEGORY_MEDIA, "MP3 audio: volume gain=%.3f slew=%u ms full scale", volume, audible ? Mp3VolumeSlew::FullScaleMs : 0);
}

Mp3SpectrumTap::Status SoundManager::readMusicSpectrum(int64_t now, Mp3SpectrumTap::Window& window) {
    using Status = Mp3SpectrumTap::Status;
    if (!m_music || !m_musicFade) return Status::Idle;
    std::unique_lock lock(m_engineRenderLock, std::try_to_lock);
    if (!lock.owns_lock()) return Status::Waiting;
    return m_musicSpectrum->read(now, window, [&](float* out, unsigned count) {
        const auto& fade = *m_musicFade;
        const unsigned audible = fade.direction < 0 ? std::min(count, unsigned(fade.position)) : count;
        if (audible && !ma_sound_at_end(m_music)) {
            const auto result = chatgui_mp3_peek_stereo(m_music, out, audible);
            if (result != MA_SUCCESS && result != MA_BUSY && result != m_musicSpectrumReadError) {
                DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "MP3 spectrum: cannot read decoded PCM result=%d frames=%u", result, audible);
            }
            if (result != MA_BUSY) m_musicSpectrumReadError = result;
            if (result != MA_SUCCESS) return false;
        } else std::fill_n(out, 2 * audible, 0.0f);
        for (unsigned i = 0; i < audible; ++i) {
            const int position = std::clamp(fade.position + int(i) * fade.direction, 0, fade.length);
            const float gain = mp3LogGain(float(position) / fade.length);
            out[2 * i] *= gain; out[2 * i + 1] *= gain;
        }
        std::fill_n(out + 2 * audible, 2 * (count - audible), 0.0f);
        return true;
    });
}

void SoundManager::stopMusic() {
#ifdef __linux__
    if (m_alsaSession) m_alsaSession->stopMusic();
#endif
    {
        std::lock_guard guard(m_engineRenderLock);
        cancelPrerollLocked();
    }
    m_musicPrerollRequested = {};
    m_musicSeekTimer.stop();
    m_musicSeek.reset(); m_musicPrepared.reset(); m_musicOrigin.reset(); m_musicPaused = m_musicStartingAtSeek = false;
    m_musicStartPending = m_musicStartFadeIn = false;
    chatgui_mp3_index_cancel(m_music);
    for (auto** deck : {&m_music, &m_musicStandby}) {
        if (!*deck) continue;
        ma_sound_uninit(*deck);
        delete *deck;
        *deck = nullptr;
    }
    if (m_musicFade) { ma_node_uninit(m_musicFade.get(), nullptr); m_musicFade.reset(); }
    m_musicSpectrum->reset();
    m_musicSourceRate = m_musicStreamRate = 0;
}

static QString decodeDeviceName(const char* name) {
    QString s = QString::fromUtf8(name);
    if (s.contains(QChar(0xFFFD)))
        s = QString::fromLocal8Bit(name);
    return s;
}

static QString deviceKey(ma_context* context, const ma_device_id& id) {
    QByteArray bytes(reinterpret_cast<const char*>(&id), sizeof(id));
    return QString::fromLatin1(ma_get_backend_name(context->backend)) + '/' + QString::fromLatin1(bytes.toBase64());
}

QVector<SoundManager::DeviceInfo> SoundManager::enumeratePlaybackDevices() {
    QVector<DeviceInfo> result;
    ma_context* ctx = instance()->m_context;
    if (!ctx) return result;

    ma_device_info* pDevices = nullptr;
    ma_uint32 count = 0;
    ma_result status = ma_context_get_devices(ctx, &pDevices, &count, nullptr, nullptr);
    if (status != MA_SUCCESS) { DEBUG_ERROR(DEBUG_CATEGORY_CALL, "audio: output enumeration failed result=%d", status); return result; }
    for (ma_uint32 i = 0; i < count; i++)
        result.append({decodeDeviceName(pDevices[i].name), pDevices[i].isDefault != MA_FALSE, deviceKey(ctx, pDevices[i].id)});
    return result;
}

QVector<SoundManager::DeviceInfo> SoundManager::enumerateCaptureDevices() {
    QVector<DeviceInfo> result;
    ma_context* ctx = instance()->m_context;
    if (!ctx) return result;

    ma_device_info* pDevices = nullptr;
    ma_uint32 count = 0;
    ma_result status = ma_context_get_devices(ctx, nullptr, nullptr, &pDevices, &count);
    if (status != MA_SUCCESS) { DEBUG_ERROR(DEBUG_CATEGORY_CALL, "audio: input enumeration failed result=%d", status); return result; }
    for (ma_uint32 i = 0; i < count; i++)
        result.append({decodeDeviceName(pDevices[i].name), pDevices[i].isDefault != MA_FALSE, deviceKey(ctx, pDevices[i].id)});
    return result;
}

bool SoundManager::deviceId(const QString& key, ma_device_id* id) {
    if (key.isEmpty()) return false;
    ma_context* context = instance()->context();
    if (!context) return false;
    QString prefix = QString::fromLatin1(ma_get_backend_name(context->backend)) + '/';
    QByteArray bytes = QByteArray::fromBase64(key.mid(prefix.size()).toLatin1());
    if (!key.startsWith(prefix) || bytes.size() != sizeof(*id) || QString::fromLatin1(bytes.toBase64()) != key.mid(prefix.size())) {
        DEBUG_WARN(DEBUG_CATEGORY_CALL, "audio: invalid or different-backend device ID, using default backend=%s",
                   ma_get_backend_name(context->backend));
        return false;
    }
    std::memcpy(id, bytes.constData(), sizeof(*id));
    /* Сохранённая строка должна иметь terminator внутри соответствующего поля backend. */
    bool valid = true;
    switch (context->backend) {
        case ma_backend_pulseaudio: valid = std::memchr(id->pulse, 0, sizeof(id->pulse)); break;
        case ma_backend_alsa: valid = std::memchr(id->alsa, 0, sizeof(id->alsa)); break;
        case ma_backend_coreaudio: valid = std::memchr(id->coreaudio, 0, sizeof(id->coreaudio)); break;
        case ma_backend_sndio: valid = std::memchr(id->sndio, 0, sizeof(id->sndio)); break;
        case ma_backend_audio4: valid = std::memchr(id->audio4, 0, sizeof(id->audio4)); break;
        case ma_backend_oss: valid = std::memchr(id->oss, 0, sizeof(id->oss)); break;
        case ma_backend_wasapi: valid = std::find(std::begin(id->wasapi), std::end(id->wasapi), 0) != std::end(id->wasapi); break;
        default: break;
    }
    if (!valid) DEBUG_WARN(DEBUG_CATEGORY_CALL, "audio: unterminated device ID, using default");
    return valid;
}
