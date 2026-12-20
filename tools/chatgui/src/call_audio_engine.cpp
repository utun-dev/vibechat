#include "call_audio_engine.h"
#include <chrono>
#include "sound_manager.h"
#include "../transport/gui_bridge.h"
#include "../transport/audio_diagnostics.h"
extern "C" {
#include "call/call_audio.h"
#include "chat/chat_setting.h"
#include "debug_config.h"
#include "speex_ns.h"
}
#include <cstring>
#include <QCoreApplication>

CallAudioEngine* CallAudioEngine::instance() {
    static auto* engine = new CallAudioEngine();
    return engine;
}

CallAudioEngine::CallAudioEngine() {
    m_playbackId = SoundManager::instance()->playbackDevice();
    m_captureId = SoundManager::instance()->captureDevice();
    connect(SoundManager::instance(), &SoundManager::devicesChanged, this, [this]() {
        setPlaybackDevice(SoundManager::instance()->playbackDevice());
        setCaptureDevice(SoundManager::instance()->captureDevice());
    });
#ifdef __linux__
    connect(SoundManager::instance(), &SoundManager::linuxAudioModeChanged, this, [this] {
        if (!m_captureError.isEmpty()) { m_captureError.clear(); emit captureErrorChanged(); }
        if (m_active) recoverDevices();
    });
#endif
    m_recoveryTimer.setInterval(200);
    connect(&m_recoveryTimer, &QTimer::timeout, this, &CallAudioEngine::recoverDevices);
    connect(SoundManager::instance(), &SoundManager::contextAboutToReset, this, &CallAudioEngine::pauseDevices);
    connect(SoundManager::instance(), &SoundManager::contextRestored, this, [this]() {
        m_capture.retryNow();
        if (m_active) recoverDevices();
    });
}

int CallAudioEngine::start(quint64 callId) {
    if (m_active && m_callId == callId && !m_ending) return 0;
    if (m_capture.closing()) { DEBUG_WARN(DEBUG_CATEGORY_CALL, "CallAudio: previous microphone is still closing"); return -1; }
    stop();
    m_captureError.clear(); emit captureErrorChanged();
    if (!m_microphone.acquire()) {
        DEBUG_WARN(DEBUG_CATEGORY_CALL, "CallAudio: microphone owned by another operation"); return -1;
    }
    if (!gui_bridge_get_inst() || call_audio_start_prepared(callId) != 0) {
        DEBUG_ERROR(DEBUG_CATEGORY_CALL, "CallAudio: cannot start call=%016llx", (unsigned long long)callId);
        m_microphone.release();
        return -1;
    }
    ++m_generation;
    m_callId = callId;
    if (!m_voice.start(VoiceAudioIo::Kind::Call, callId)) { call_audio_release(callId); m_callId = 0; m_microphone.release(); return -1; }
    m_muted = false;
    m_ending = false;
    m_active = true;
    m_capture.retryNow();
    recoverDevices();
    m_recoveryTimer.start();
    DEBUG_INFO(DEBUG_CATEGORY_CALL, "CallAudio: session started call=%016llx", (unsigned long long)callId);
    return 0;
}

bool CallAudioEngine::openCapture() {
    return m_capture.open(m_captureId, AudioCapture::Role::Call, 1, m_callId.load(), [this](int channels, int) {
        if (!m_voice.startCapture(channels, false, 0)) return false;
        m_voice.setMuted(m_muted.load());
        return true;
    }, [this] { m_voice.stopCapture(); call_audio_reset_io(m_callId.load(), 0); },
    [this](const AudioCapture::Frame& frame) {
        if (frame.lostBefore) m_voice.capture(nullptr, frame.lostBefore, 0, frame.route, true);
        m_voice.capture(frame.pcm, frame.frames, frame.timeUs, frame.route, frame.missing, frame.gapBefore);
    }, false, [this](bool ready) {
        if (ready) return;
        m_capture.close();
        m_captureError = QCoreApplication::translate("ChatGui", "Microphone capture was not started.");
        emit captureErrorChanged();
    });
}

void CallAudioEngine::recoverDevices() {
    if (!m_active) {
        if (!m_capture.closing()) { m_microphone.release(); m_recoveryTimer.stop(); }
        return;
    }
    auto* manager = SoundManager::instance();
    if (!m_outputAttached && manager->context()) m_outputAttached = manager->attachVoice(&m_voice, m_playbackId);
    if (!m_ending && m_captureError.isEmpty() && m_capture.captureTimedOut()) {
        DEBUG_ERROR(DEBUG_CATEGORY_CALL, "CallAudio: microphone has no PCM for 1000ms call=%016llx; disabling capture",
            (unsigned long long)m_callId.load());
        m_captureError = QCoreApplication::translate("ChatGui", "The microphone is not delivering audio. Select another microphone or restart.");
        m_capture.closeAsync(); m_voice.stopCapture(); call_audio_reset_io(m_callId.load(), 0);
        emit captureErrorChanged();
    }
    if (!m_captureError.isEmpty() || m_capture.closing()) return;
    if (!m_ending) {
        if (m_capture.running() && !m_voice.captureRunning()) m_capture.close();
        if (m_capture.subscribed()) m_capture.recover(); else openCapture();
    }
}

void CallAudioEngine::pauseDevices() {
    m_capture.close(); m_voice.stopCapture();
    SoundManager::instance()->detachVoice(&m_voice); m_outputAttached = false;
    m_voice.resetPlayback();
}

void CallAudioEngine::setMuted(bool muted) {
    if (m_muted.exchange(muted) == muted) return;
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    m_voice.setMuted(muted, std::chrono::duration_cast<std::chrono::microseconds>(now).count());
    DEBUG_INFO(DEBUG_CATEGORY_CALL, "CallAudio: mute=%d", muted);
}

void CallAudioEngine::setPlaybackDevice(const QString& id) {
    if (id == m_playbackId) return;
    m_playbackId = id;
    SoundManager::instance()->detachVoice(&m_voice); m_outputAttached = false;
    if (m_active) recoverDevices();
}

void CallAudioEngine::setCaptureDevice(const QString& id) {
    if (id == m_captureId) return;
    m_captureId = id;
    if (m_capture.closing()) m_capture.closeAsync(); else m_capture.close();
    m_voice.stopCapture(); m_capture.retryNow();
    m_captureError.clear(); emit captureErrorChanged();
    if (m_active) { call_audio_reset_io(m_callId.load(), 0); recoverDevices(); }
}

void CallAudioEngine::beginEnd(quint64 callId) {
    if (!m_active || m_callId != callId || m_ending) return;
    m_ending = true;
    if (m_capture.closing()) m_capture.closeAsync(); else m_capture.close();
    m_voice.stopCapture();
    call_audio_begin_end(callId);
    uint64_t generation = m_generation;
    QTimer::singleShot(500, this, [this, generation]() { if (m_generation == generation) stop(); });
}

void CallAudioEngine::stop() {
    ++m_generation;
    m_active = false;
    if (AudioCaptureLease::phoneReserved.load() || m_capture.closing()) m_capture.closeAsync();
    else m_capture.close();
    m_voice.stopCapture();
    SoundManager::instance()->detachVoice(&m_voice); m_outputAttached = false;
    m_voice.stop();
    if (m_capture.closing()) m_recoveryTimer.start();
    else { m_microphone.release(); m_recoveryTimer.stop(); }
    uint64_t id = m_callId.exchange(0);
    if (id) call_audio_release(id);
    m_muted = false;
    m_ending = false;
    if (id) DEBUG_INFO(DEBUG_CATEGORY_CALL, "CallAudio: session stopped call=%016llx", (unsigned long long)id);
}

#ifndef __linux__

#endif
