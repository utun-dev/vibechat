/* Редкие замеры live playback. У каждого producer своё ограниченное SPSC-кольцо.
 * Чтение UI-снимка и запись журнала выполняются вне audio/decoder threads. */
#pragma once

#include "../../../src/stream/stream_latency.h"
#include "../../../src/stream/stream_wire.h"
#include "stream_video_trace.h"
#include <array>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

class StreamLatencyReport {
public:
    enum Producer { Decoder, AudioDevice, Renderer, Gpu, ProducerCount };
    enum Track { Audio, Video, TrackCount };
    enum Stage { Total, Capture, InputWait, Encode, Pack, Delivery, DecodeWait, Decode, Prepare, WriteWait, Output, StageCount };
    struct Snapshot {
        std::array<int64_t, StageCount> us;
        uint64_t at, pts, generation;
    };
    static constexpr uint64_t AudioTraceUs = 10000000;
    static constexpr int64_t AudioGraphPeriodUs = 60000; // Локальные метки и обновление мини-графика, независимо от сети.
    struct AudioPoint {
        uint64_t at, generation; // Время представления PCM (мкс), и поколение аудиовыхода.
        int64_t delayUs;          // -1 — метка без достоверного времени выхода.
        bool estimated;
    };
    struct AudioTrace {
        std::vector<AudioPoint> points;
        std::vector<uint64_t> gaps; // Метки начала недобора, мкс.
        AudioPoint current{0, 0, -1, false}; // Свежий замер текущего поколения либо ближайшая оценка выхода.
    };

    ~StreamLatencyReport();
    void start(uint64_t id, uint64_t epoch); // GUI один раз; до старта producer уже может положить событие.
    void stop(); // После завершения producers дописать сводки и остановить worker.
    void reset(Track track, uint64_t generation); // Сбрасывает только снимки изменившегося трека.
    void sample(Producer producer, const stream_latency_sample& sample);
    // Успешная подача Low Latency из Renderer или Gpu. Не блокирует вывод, даже при полном кольце.
    void video(Producer producer, const StreamVideoTrace& frame);
    void event(Producer producer, const stream_latency_event& event);
    void path(const stream_telemetry& chain, stream_address viewer); // GUI: последний снимок цепочки для редкой сводки.
    Snapshot snapshot(Track track, uint64_t now);
    AudioTrace audioTrace(uint64_t now); // GUI: история до now за AudioTraceUs и отдельно текущее значение.

private:
    template<class T, unsigned Size> struct Queue {
        std::array<T, Size> ring;
        std::atomic<uint64_t> head{0}, tail{0};
        bool push(const T& item) {
            uint64_t at = head.load(std::memory_order_relaxed);
            if (at - tail.load(std::memory_order_acquire) == Size) return false;
            ring[at % Size] = item;
            head.store(at + 1, std::memory_order_release);
            return true;
        }

        bool pop(T& item) {
            uint64_t at = tail.load(std::memory_order_relaxed);
            if (at == head.load(std::memory_order_acquire)) return false;
            item = ring[at % Size];
            tail.store(at + 1, std::memory_order_release);
            return true;
        }
    };
    struct Event {
        stream_latency_event value;
        uint64_t generation;
    };
    struct Channel {
        Queue<stream_latency_sample, 32> samples;
        Queue<Event, 64> events;
        std::atomic<uint64_t> droppedSamples{0};
        std::array<std::atomic<uint64_t>, STREAM_LATENCY_EVENT_COUNT> droppedEvents{};
    };
    std::array<Channel, ProducerCount> m_channels;
    struct VideoChannel {
        Queue<StreamVideoTrace, 32> frames;
        std::atomic<uint64_t> lost{0};
    };
    std::array<VideoChannel, 2> m_video; // По одному producer на Qt и нативный вывод.
    std::array<std::atomic<uint64_t>, TrackCount> m_generation{1, 1};
    std::mutex m_lock;
    std::array<Snapshot, TrackCount> m_latest{};
    std::deque<AudioPoint> m_audioPoints; // Worker добавляет под m_lock. GUI получает копию ограниченного окна.
    std::deque<uint64_t> m_audioGaps;
    stream_telemetry m_chain{};
    stream_address m_viewer{};
    uint64_t m_chainAt = 0;
    uint64_t m_id = 0, m_epoch = 0;
    std::thread m_thread;
    std::atomic<bool> m_running{false};
    std::mutex m_waitLock;
    std::condition_variable m_wake;
    void run();
};
