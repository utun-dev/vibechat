/* Общий вход Linux для эфира с низкой задержкой. open проверяет поступление PCM с именованного
 * источника PipeWire. После start каждый сигнал готовности вычитывает очередь в порядке захвата.
 * Управление — из одного потока, приём — из собственного цикла PipeWire, отдельно от RT-графа.
 * Уничтожение останавливает оба обработчика до освобождения callback. */
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>

class PipeWireCapture {
public:
    // PCM s16 interleaved, 48 кГц. Указатель действителен только при вызове.
    // firstUs — время первого кадра по монотонным часам, measured — есть снимок PipeWire.
    // gap — перед этими данными обнаружен разрыв.
    using Receive = std::function<void(const int16_t* pcm, unsigned frames, int64_t firstUs, bool measured, bool gap)>;

    // Явное имя входа, один либо два канала. При ошибке возвращает nullptr для отката к системному пути.
    static std::unique_ptr<PipeWireCapture> open(const char* name, unsigned channels, Receive receive);
    ~PipeWireCapture();
    PipeWireCapture(const PipeWireCapture&) = delete;
    PipeWireCapture& operator=(const PipeWireCapture&) = delete;

    void start(); // Разрешает выдачу после подготовки потребителей. Накопленное до старта пропускается.
    void report(); // Вывести накопленные сводки при проверке состояния из управляющего потока.
    bool healthy() const { return !m_failed.load(); } // Ошибка потока требует переоткрытия.
    unsigned period() const { return m_frames.load(); } // Последнее число кадров на канал в одном буфере.
private:
    struct Impl;
    explicit PipeWireCapture(Receive receive);
    std::unique_ptr<Impl> m; // Потоки, буферы и состояние чтения.
    std::atomic<bool> m_failed{false}; // Ошибка соединения или возврата буфера.
    std::atomic<unsigned> m_frames{0}; // Размер последнего исправного блока.
};
