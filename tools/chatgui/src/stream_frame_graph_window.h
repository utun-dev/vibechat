/* Графики приёмника. Режим показа независим от playback; измеритель запускается с окном,
 * декодер, GPU renderer и GUI только публикуют локальные отметки, sampler читает их без ожидания. */
#pragma once
#include <QWidget>
#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include "stream_gpu_output.h"
#include "../../../src/stream/stream_frame_meter.h"

class QCloseEvent;

struct StreamFrameGraphBuffers {
    int64_t videoUs = -1, videoTargetUs = -1; // Запас по часам показа и порог догона.
    int64_t decodeBacklogUs = -1, paintBacklogUs = -1; // До последнего RGB и до вывода.
    int64_t pcmUs = -1, deviceUs = -1; // -1 — не измерено/нет трека.
    int readyFrames = -1, mode = -1; // Готовые RGB слоты; mode: 0 — плавный, 1 — низкая задержка.
    uint64_t generation = 0; // Локальное поколение плеера, 0 — нет снимка.
    StreamVideoOutput output = StreamVideoOutput::QtPaint;
};

namespace StreamFrameGraph {
struct Schedule {
    uint64_t base = 0, index = 1;
    unsigned hz = 120; // Два отсчёта на номинальный кадр.
    uint64_t deadline() const { return base + index * 1000000 / hz; }

    // После реального замера переходит к первой ещё не прошедшей границе.
    uint64_t advance(uint64_t now);
};

// Раздельные очереди пропусков сохраняют по одному producer на очередь.
enum LocalStage { Decoded, Painted, DxgiSubmitted, EglSwapped, DecoderSkipped, RendererSkipped, GpuSkipped, LocalCount };
struct FrameTag {
    uint64_t id = 0; // ID источника, 0 если декодер не вернул сопоставимый timestamp.
    stream_frame_kind kind = STREAM_FRAME_DELTA;
};
struct Mark { uint64_t at, pts, generation; FrameTag frame; int64_t lateUs = -1, gpuWaitUs = -1; };
class LocalMarks {
    static constexpr unsigned Capacity = 256;
    struct Queue {
        std::array<Mark, Capacity> marks{};
        std::atomic<unsigned> head{0}, tail{0};
        std::atomic<uint64_t> lost{0};
    };
    std::array<Queue, LocalCount> m_queues;
public:
    std::atomic<bool> enabled{false}; // Только открытое окно активирует запись.
    // По одному producer на stage. Опоздание и ожидание передаёт только GPU renderer.
    void add(LocalStage stage, int64_t pts, uint64_t generation, FrameTag frame = {}, int64_t lateUs = -1, int64_t gpuWaitUs = -1);
    size_t read(LocalStage stage, uint64_t until, Mark* out, size_t capacity, uint64_t& lost); // Один consumer, sampler.
};
}

class StreamFrameGraphWindow final : public QWidget {
public:
    // GUI. buffers выполняется в sampler, не должен менять playback или ждать его блокировок.
    StreamFrameGraphWindow(QWidget* parent, uint64_t id, const QString& source, StreamFrameGraph::LocalMarks& marks,
                           std::function<StreamFrameGraphBuffers()> buffers);

    ~StreamFrameGraphWindow() override;
    void finish(); // GUI: остановить сбор, оставить окно с последним снимком.
protected:
    void closeEvent(QCloseEvent* event) override;
private:
    struct Impl;
    std::unique_ptr<Impl> m;
};
