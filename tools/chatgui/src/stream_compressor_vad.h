/* Общая ветка Silero трансляции и превью. Один владелец подаёт PCM и читает оценку
 * без ожидания. Рабочий поток владеет моделью и анализирует только копию. */
#pragma once

#include "audio_event_queue.h"
#include "audio_compressor.h"
#include "debug_config.h"
#include "stream_mic_vad.h"
#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstring>
#include <memory>
#include <system_error>
#include <thread>

class StreamCompressorVad {
public:
    explicit StreamCompressorVad(uint64_t id, const char* role = "live") : m_id(id), m_role(role) {
        try { m_worker = std::thread([this] { run(); }); }
        catch (const std::system_error& error) {
            m_available = false;
            DEBUG_ERROR(DEBUG_CATEGORY_VAD, "stream Silero worker start failed id=%llu role=%s error=%s",
                        (unsigned long long)m_id, m_role, error.what());
        }
    }

    ~StreamCompressorVad() {
        m_stopping = true; wake();
        if (m_worker.joinable()) m_worker.join();
    }

    void reset() {
        m_used = 0;
        m_speech = false; m_hadReading = false;
        // Пробел в номерах сбрасывает модель и сразу обесценивает прежний результат.
        m_validFrom = ++m_lastBlock + 1;
    }

    void submit(const int16_t* pcm, unsigned frames, unsigned channels = 2) {
        if (!m_available.load(std::memory_order_relaxed)) return;
        if (!pcm || channels < 1 || channels > 2) {
            DEBUG_WARN(DEBUG_CATEGORY_VAD, "stream Silero invalid PCM id=%llu role=%s channels=%u", (unsigned long long)m_id, m_role, channels);
            reset(); return;
        }
        while (frames) {
            const unsigned take = std::min(frames, blockFrames - m_used);
            auto* dst = m_pending.pcm.data() + m_used * 2;
            if (channels == 2) std::memcpy(dst, pcm, take * 2 * sizeof(*pcm));
            else for (unsigned i = 0; i < take; ++i) dst[2 * i] = dst[2 * i + 1] = pcm[i];
            m_used += take; pcm += take * channels; frames -= take;
            if (m_used != blockFrames) continue;
            m_pending.sequence = ++m_lastBlock;
            m_used = 0;
            if (m_queue.push(m_pending)) { m_overflow = false; wake(); }
            else {
                if (!m_overflow) DEBUG_WARN(DEBUG_CATEGORY_VAD, "stream Silero queue full id=%llu role=%s sequence=%llu",
                                            (unsigned long long)m_id, m_role, (unsigned long long)m_pending.sequence);
                m_overflow = true; reset();
            }
        }
    }

    std::optional<StreamVadReading> reading(int start, int hold) {
        const uint64_t result = m_result.load(std::memory_order_acquire);
        const uint64_t block = result >> 32;
        if (block < m_validFrom || m_lastBlock - block > 1) {
            if (m_hadReading && block >= m_validFrom)
                DEBUG_DEBUG(DEBUG_CATEGORY_VAD, "stream Silero stale id=%llu role=%s lag_blocks=%llu",
                            (unsigned long long)m_id, m_role, (unsigned long long)(m_lastBlock - block));
            m_speech = false; m_hadReading = false;
            return std::nullopt;
        }
        if (start != m_start || hold != m_hold) { m_start = start; m_hold = hold; m_speech = false; }
        const float probability = std::bit_cast<float>(uint32_t(result));
        const bool speech = probability >= (m_speech ? hold : start) / 100.f;
        if (!m_hadReading || speech != m_speech)
            DEBUG_DEBUG(DEBUG_CATEGORY_VAD, "stream Silero id=%llu role=%s probability=%.3f speech=%d start/hold=%d/%d",
                        (unsigned long long)m_id, m_role, probability, speech, start, hold);
        m_speech = speech; m_hadReading = true;
        return StreamVadReading{int(std::lround(probability * 100)), speech};
    }

private:
    static constexpr unsigned blockFrames = 960; // Такой же блок детекторного AGC, как в обычном тракте.
    struct Block { uint64_t sequence = 0; std::array<int16_t, blockFrames * 2> pcm{}; };

    void wake() { ++m_wake; m_wake.notify_one(); }

    void run() {
        std::unique_ptr<audio_compressor_vad, decltype(&audio_compressor_vad_destroy)> vad(nullptr, audio_compressor_vad_destroy);
        Block block;
        uint64_t previous = 0;
        bool slow = false;
        while (!m_stopping) {
            const auto version = m_wake.load();
            if (!m_queue.pop(block)) {
                if (!m_stopping) m_wake.wait(version);
                continue;
            }
            if (!vad) {
                vad.reset(audio_compressor_vad_create(48000, 2, blockFrames));
                if (!vad) break;
                audio_compressor_vad_use_live_mic_settings(vad.get());
                DEBUG_INFO(DEBUG_CATEGORY_VAD, "stream Silero ready id=%llu role=%s window_ms=32 added_delay_us=0",
                           (unsigned long long)m_id, m_role);
            }
            if (block.sequence != previous + 1) audio_compressor_vad_reset(vad.get());
            previous = block.sequence;
            const auto began = std::chrono::steady_clock::now();
            if (audio_compressor_vad_process(vad.get(), block.pcm.data(), block.pcm.size()) < 0) break;
            const float probability = audio_compressor_vad_probability(vad.get());
            m_result.store(probability < 0 ? 0 : (block.sequence << 32) | std::bit_cast<uint32_t>(probability), std::memory_order_release);
            const auto us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - began).count();
            if (us >= 20000 && !slow)
                DEBUG_WARN(DEBUG_CATEGORY_VAD, "stream Silero overran input block id=%llu role=%s analysis_us=%lld",
                           (unsigned long long)m_id, m_role, (long long)us);
            slow = us >= 20000;
        }
        m_result.store(0, std::memory_order_release);
        m_available = false;
        if (!m_stopping)
            DEBUG_ERROR(DEBUG_CATEGORY_VAD, "stream Silero unavailable id=%llu role=%s attenuation bypassed gain_growth_blocked=1",
                        (unsigned long long)m_id, m_role);
    }

    uint64_t m_id;
    const char* m_role;
    AudioEventQueue<Block, 10> m_queue; // Два блока анализа. Переполнение затрагивает только детектор.
    std::atomic<uint64_t> m_wake{0}, m_result{0};
    std::atomic<bool> m_stopping{false}, m_available{true};
    Block m_pending;
    uint64_t m_lastBlock = 0, m_validFrom = 1;
    unsigned m_used = 0;
    int m_start = 0, m_hold = 0;
    bool m_overflow = false, m_speech = false, m_hadReading = false;
    std::thread m_worker;
};
