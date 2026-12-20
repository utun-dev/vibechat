/* Таймлайн PCM для спектра MP3. Уже выданный звук хранится здесь, будущий читается из
 * того же буфера декодера, из которого играет микшер. Все операции, кроме enabled/reset,
 * выполняются под существующей блокировкой владельца звука. FFT под ней не выполняется. */
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>

class Mp3SpectrumTap {
public:
    // Необязательный потребитель последовательного PCM до ползунка громкости. Подключать и снимать
    // под блокировкой рендера. Данные действуют только до возврата функции, ожидание запрещено.
    struct Observer {
        void* context = nullptr;
        void (*copy)(void*, const float*, unsigned, int64_t, uint64_t, bool) noexcept = nullptr;
    };
    void observe(Observer observer) { m_observer = observer; }
    bool wantsPcm() const { return m_observer.copy || enabled(); }

    static constexpr unsigned Rate = 48000;
    static constexpr std::array<unsigned, 3> Sizes{24576, 6144, 2048};
    static constexpr std::array<unsigned, 3> Hops{Sizes[0] / 4, Sizes[1] / 4, Sizes[2] / 4}; // Перекрытие 75% в каждой полосе.
    static constexpr unsigned Radius = Sizes[0] / 2 + Hops[0]; // Половина басс-окна плюс следующий центр для интерполяции.
    static constexpr unsigned WindowFrames = 2 * Radius;
    static constexpr unsigned HistoryFrames = 65536; // Включает PCM, уже выданный, но ещё не прозвучавший.
    enum class Status { Idle, Waiting, Ready };
    struct Window {
        std::array<float, 2 * WindowFrames> pcm; // Stereo 48 кГц, кадр frame лежит ровно на Radius.
        uint64_t frame = 0; // Номер реально звучащего кадра внутри поколения.
        uint32_t epoch = 0; // Смена трека, позиции или физического аудиовыхода.
        uint32_t revision = 0; // Изменилась огибающая будущих кадров, не трогаем проигранную историю.
    };

    static int64_t nowUs() {
        return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    // GUI: захват нужен только видимому окну. Предыдущий показ не использует оставшиеся кадры.
    void setEnabled(bool value) {
        if (value == enabled()) return;
        if (value) m_epoch.fetch_add(1, std::memory_order_relaxed);
        m_enabled.store(value, std::memory_order_release);
    }

    bool enabled() const { return m_enabled.load(std::memory_order_acquire); }

    void reset() { m_epoch.fetch_add(1, std::memory_order_relaxed); ++m_streamEpoch; } // Следующая порция начнёт новый PCM-таймлайн.

    void envelopeChanged() { m_revision.fetch_add(1, std::memory_order_relaxed); } // Инвалидировать только рассчитанные окна FFT.

    // Микшер: время воспроизведения первого кадра блока, в шкале steady_clock.
    void beginBlock(int64_t firstUs, uint64_t outputGeneration) {
        if (outputGeneration != m_outputGeneration) { m_outputGeneration = outputGeneration; reset(); }
        m_blockUs = firstUs; m_blockFrames = 0;
    }

    // Микшер: дописать соответствующий выданным кадрам stereo PCM после переходов, до громкости.
    void append(const float* pcm, unsigned frames, bool missing = false) {
        if (!frames) return;
        if (m_observer.copy)
            m_observer.copy(m_observer.context, pcm, frames, m_blockUs + frameTime(m_blockFrames), m_streamEpoch.load(), missing);
        if (!enabled()) { m_blockFrames += frames; return; }
        const auto epoch = m_epoch.load(std::memory_order_relaxed);
        if (m_historyEpoch != epoch) {
            m_historyEpoch = epoch; m_written = 0;
            m_startUs = m_blockUs + frameTime(m_blockFrames);
        }
        for (unsigned i = 0; i < frames; ++i) {
            auto* target = m_history.data() + 2 * ((m_written + i) % HistoryFrames);
            target[0] = pcm[2 * i]; target[1] = pcm[2 * i + 1];
        }
        m_written += frames; m_blockFrames += frames;
        m_endUs = m_blockUs + frameTime(m_blockFrames);
    }

    // GUI: скопировать окно вокруг воспроизводимого кадра. readAhead дописывает
    // count кадров из текущей позиции декодированного буфера, включая нули на EOF.
    template<class ReadAhead>
    Status read(int64_t now, Window& out, ReadAhead&& readAhead) const {
        constexpr int64_t IdleUs = 90000;
        if (!m_written || now - m_endUs > IdleUs) return Status::Idle;
        if (now < m_startUs || m_historyEpoch != m_epoch.load(std::memory_order_relaxed)) return Status::Waiting;

        const auto delayUs = std::max<int64_t>(0, m_endUs - now);
        if (delayUs >= frameTime(HistoryFrames - Radius)) return Status::Waiting;
        const auto behind = std::min<uint64_t>(m_written, delayUs * Rate / 1000000);
        out.frame = m_written - behind;
        out.epoch = m_historyEpoch;
        out.revision = m_revision.load(std::memory_order_relaxed);
        const unsigned future = behind < Radius ? Radius - unsigned(behind) : 0;
        const unsigned past = WindowFrames - future;
        const auto end = m_written - (behind > Radius ? behind - Radius : 0);
        const auto count = unsigned(std::min<uint64_t>(past, end));
        if (future && !readAhead(out.pcm.data() + 2 * past, future)) return Status::Waiting;
        std::fill_n(out.pcm.begin(), 2 * (past - count), 0.0f);
        const unsigned offset = (end - count) % HistoryFrames;
        const unsigned first = std::min(count, HistoryFrames - offset);
        auto* target = out.pcm.data() + 2 * (past - count);
        std::copy_n(m_history.data() + 2 * offset, 2 * first, target);
        std::copy_n(m_history.data(), 2 * (count - first), target + 2 * first);
        return Status::Ready;
    }

private:
    static int64_t frameTime(unsigned frames) { return int64_t(frames) * 1000000 / Rate; }
    std::array<float, 2 * HistoryFrames> m_history;
    std::atomic<uint32_t> m_epoch{1}, m_revision{0};
    std::atomic_bool m_enabled{false};
    Observer m_observer;
    std::atomic<uint64_t> m_streamEpoch{1}; // Показ/скрытие обычного спектра не прерывает анализ.
    uint64_t m_written = 0, m_outputGeneration = 0;
    uint32_t m_historyEpoch = 0;
    int64_t m_blockUs = 0, m_startUs = 0, m_endUs = 0;
    unsigned m_blockFrames = 0;
};
