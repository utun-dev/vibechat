/* Управляющий поток GUI владеет сеансом, выбором устройств и запуском/остановкой всех producers. */
#pragma once

#include "audio_device.h"
#include "audio_workers.h"

#include <vector>

#ifdef __linux__
#include "stream_audio_device.h"
#endif

namespace aec_test {

struct AudioRoute {
    ma_device_id id{};
    QString name;
    bool preferred = false;
};

struct Settings {
    QString file;
    AudioRoute input, output;
    rtla::TxConfig tx;
    AecProfile profile = AecProfile::mumbleMixed;
    HihatConfig hihat;
    bool lowLatency = false, repeat = true, bypassAec = false, residualEcho = false, agc = false;
    int volume = 35, offsetMs = 0;
    int startAtMs = 0, durationMs = 0; // 0 duration — без заданного лимита.
};

class HardwareSession {
public:
    enum class State { idle, starting, running };
    ~HardwareSession();
    // Возвращает список явных системных маршрутов, пригодных для сравнения на том же устройстве.
    static QString enumerate(std::vector<AudioRoute>& inputs, std::vector<AudioRoute>& outputs);
    // Открывает декодер и RTLA. advance продолжает запуск, когда оба готовы.
    QString start(const Settings& settings);
    QString advance(); // Проверяет запуск, устройства и worker. При ошибке останавливает сеанс и возвращает причину.
    void stop();
    State state() const { return m_state; }
    rtla::TxStatus txStatus() const { return m_sender.status(); }
    AudioStats stats() const { return m_mic.stats(); }
    QString routes() const { return m_routes; }
    void setOffset(int ms) { m_settings.offsetMs = ms; m_mic.setOffset(ms * 1000); }
    void setVolume(int percent) { m_player.setVolume(percent); }
    void setBypassAec(bool bypass) { m_settings.bypassAec = bypass; m_mic.setBypassAec(bypass); }
    void setHihatEnabled(bool enabled) { m_settings.hihat.enabled = enabled; m_mic.setHihatEnabled(enabled); }
    bool takeSpectrum(SpectrumColumn& column) { return m_mic.takeSpectrum(column); }
    bool fileEnded() const { return m_player.ended(); }
    bool durationReached() const { return m_durationReached; }
    uint64_t playbackDrops() const { return m_player.starved(); }
    uint64_t playbackXruns() const { return m_outputXruns; }

private:
    QString openAudio();
    QString openLoopback(const ma_device_id& output);
    QString fail(const QString& reason);
    void capture(const int16_t* pcm, unsigned frames) noexcept;
    void playback(float* pcm, unsigned frames) noexcept;
    void observeRoute(std::atomic<uint64_t>& slot, uint64_t route) noexcept;
    QString describe(const AudioDevice& device, bool capture) const;
#ifdef __linux__
    QString openAlsaOutput();
    void playAlsa();
    ma_context m_alsa{};
    bool m_alsaOpened = false;
    struct stream_audio_device* m_direct = nullptr;
    int m_wake = -1;
    unsigned m_directTarget = STREAM_ALSA_DEADLINE_TARGET;
    std::thread m_directThread;
    std::atomic<bool> m_directRun{false};
    std::atomic<int> m_directError{0};
    std::atomic<int64_t> m_directProgress{0};
#endif
    Settings m_settings;
    State m_state = State::idle;
    int64_t m_startedAt = 0, m_captureStarted = 0, m_runningAt = 0;
    bool m_durationReached = false;
    QString m_routes;
    ma_context m_system{};
    bool m_systemOpened = false;
    ma_device m_loopback{};
    bool m_loopbackOpened = false, m_useLoopback = false;
    std::atomic<int64_t> m_loopbackAt{0};
    std::atomic<uint64_t> m_loopbackFrames{0}, m_loopbackRoute{0};
    std::atomic<bool> m_loopbackGap{false};
    AudioDevice m_input, m_output;
    rtla::TxSender m_sender;
    Mp3Player m_player;
    MicWorker m_mic;
    std::atomic<uint64_t> m_outputXruns{0};
    std::atomic<uint64_t> m_inputRoute{0}, m_outputRoute{0};
    std::atomic<uint64_t> m_inputFrames{0};
    std::atomic<bool> m_routeChanged{false};
    bool m_reportedCapture = false;
    uint64_t m_reportedStarved = 0, m_reportedXruns = 0;
    int64_t m_lastOutputReport = 0;
};

} // namespace aec_test
