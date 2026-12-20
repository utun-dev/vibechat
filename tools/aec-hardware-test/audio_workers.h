/* Рабочие потоки стенда. Устройства только читают/копируют PCM, GUI получает редкие снимки. */
#pragma once

#include "audio_event_queue.h"
#include "timed_aec.h"
#include "mumble_echo.h"
#include "webrtc_echo.h"
#include "localvqe_echo.h"
#include "hihat_filter.h"
#include "miniaudio.h"
#include "tx_sender.h"

#include <QString>

#include <atomic>
#include <memory>
#include <mutex>
#include <thread>

namespace aec_test {

class Mp3Player {
public:
    ~Mp3Player();
    QString start(const QString& path, bool repeat, uint64_t startFrame = 0, uint64_t playFrames = 0);
    void stop(); // После остановки render consumer.
    void fill(int16_t* stereo, unsigned frames) noexcept; // Ровно один consumer, на EOF выдаёт тишину.
    void setVolume(int percent) { m_volume = percent; }
    bool primed() const { return m_end || m_pcm.readable() >= 10; }
    bool ended() const { return m_playedEnd; }
    ma_result error() const { return m_error; }
    uint64_t starved() const { return m_starved; }

private:
    void decode(bool repeat, uint64_t playFrames);
    ma_decoder m_decoder{};
    bool m_open = false;
    std::thread m_thread;
    AudioEventQueue<AudioChunk, 72> m_pcm;
    AudioChunk m_readBlock;
    unsigned m_readAt = 0; // Только render consumer.
    std::atomic<bool> m_running{false}, m_end{false}, m_playedEnd{false};
    std::atomic<int> m_volume{35};
    std::atomic<ma_result> m_error{MA_SUCCESS};
    std::atomic<uint64_t> m_starved{0};
};

struct AudioStats {
    double rawDb = -120, cleanDb = -120; // Уровни только по кадрам с действительным референсом.
    double txMeanMs = 0, txMaxMs = 0; // Возраст первого семпла к успешной постановке в RTLA.
    uint64_t cleanBlocks = 0, silentBlocks = 0, missedRefBlocks = 0;
    uint64_t bypassBlocks = 0; // Блоки, выбранные для передачи без AEC.
    uint64_t captureDrops = 0, referenceDrops = 0, captureGaps = 0, referenceGaps = 0, txMissed = 0;
    bool aligned = false, captureBackendTime = false, renderBackendTime = false;
};

class MicWorker {
public:
    ~MicWorker();
    QString start(rtla::TxSender& sender, int offsetUs, bool bypassAec = false, bool residualEcho = false,
                  AecProfile profile = AecProfile::legacy, bool agc = false, const HihatConfig& hihat = {}, const QString& localModel = {});
    void stop(); // После остановки аппаратных producers.
    void setOffset(int microseconds) { m_offsetUs = microseconds; }
    void setBypassAec(bool bypass) { m_bypassAec = bypass; } // Меняет только PCM для RTLA, фильтр продолжает адаптацию.
    void setHihatEnabled(bool enabled) { m_hihatEnabled = enabled; }
    bool takeSpectrum(SpectrumColumn& column) { return m_spectrum.pop(column); } // Только GUI consumer.
    // У одного направления не больше одного producer. missing допускает pcm=nullptr.
    void capture(const int16_t* pcm, unsigned frames, int64_t firstUs, uint64_t route, bool gap, bool missing, bool backendTime) noexcept;
    void render(const int16_t* pcm, unsigned frames, int64_t firstUs, uint64_t route, bool gap, bool backendTime) noexcept;
    AudioStats stats() const;

private:
    void enqueue(bool render, const int16_t* pcm, unsigned frames, int64_t firstUs, uint64_t route, bool gap, bool missing, bool backendTime) noexcept;
    void process(rtla::TxSender& sender);
    void processPaired(rtla::TxSender& sender);
    AudioEventQueue<AudioChunk, 128> m_capture, m_render;
    struct Event {
        AudioChunk chunk;
        bool render = false;
    };
    AudioEventQueue<Event, 128> m_events; // Mumble: сохраняет взаимный порядок событий двух устройств.
    AecProfile m_profile = AecProfile::legacy; // Не меняется после старта producers.
    std::unique_ptr<MumbleEcho> m_mumble;
    std::unique_ptr<WebRtcEcho> m_webrtc;
    std::unique_ptr<LocalVqeEcho> m_localvqe;
    std::unique_ptr<HihatFilter> m_hihat;
    AudioEventQueue<SpectrumColumn, 128> m_spectrum;
    std::atomic<bool> m_hihatEnabled{false};
    uint64_t m_capturePosition = 0, m_renderPosition = 0; // Только producer своего направления.
    std::atomic<uint64_t> m_captureDrops{0}, m_renderDrops{0};
    std::atomic<bool> m_running{false};
    std::atomic<bool> m_bypassAec{false};
    std::atomic<int> m_offsetUs{0};
    std::unique_ptr<TimedAec> m_aec;
    std::thread m_thread;
    mutable std::mutex m_statsMutex;
    AudioStats m_stats;
};

} // namespace aec_test
