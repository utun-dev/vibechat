/* Общий пресет микрофона @ 48 кГц, строго один DSP-поток на экземпляр.
 * PCM: 480 отсчётов на канал, mono или interleaved stereo, ref всегда interleaved stereo.
 * Fixed/push задерживает PCM на два блока. Adaptive/pushAdaptive задерживает только для постфильтра Speex.
 * Метаданные исходного блока хранит вызывающий. */
#pragma once

#include <array>
#include <cstdint>
#include <memory>

#include "hihat_filter.h"
#include "aec_band_meter.h"

namespace voice_dsp {

enum Stage : unsigned {
    Echo = 1u << 0, Noise = 1u << 1, Spikes = 1u << 2,
    MicPreset = Echo | Noise | Spikes
};

struct MicMetrics {
    HihatAlignmentStatus alignment{};
    std::array<float, HihatBands> cutDb{}; // Фактический срез по полосам текущего шага.
    std::array<double, 6> energy{}; // Микрофон, MDF, постфильтр, выход, референс L/R; сумма квадратов [-1..1].
    std::optional<float> shelfRefDb; // Энергия верхов в выровненном референсе, если окно доступно.
    float shelfFloorDb = -60, shelfCutDb = 0;
};

class MicProcessor {
public:
    enum class Mode { Fixed, Adaptive };
    explicit MicProcessor(unsigned micChannels, Mode mode = Mode::Fixed);
    ~MicProcessor();
    bool valid() const;
    // Удалить старую опору без потери микрофонного PCM. При смене режима той же пары
    // retainEcho приостанавливает MDF до первого полного блока с новой привязкой ADC/DAC.
    void invalidateReference(bool retainEcho = false);
    bool waitingForPair() const { return m_waitingForPair; } // Адаптация сохранена, новая опора ещё не подтверждена.
    static constexpr unsigned referenceHoldBlocks = 3; // Сколько 10-мс блоков без пары сохраняют адаптацию.
    // Новая история PCM. retainEcho сохраняет адаптацию для прежней акустической пары в Adaptive.
    bool reset(bool retainEcho = false);
    void resetBandMeter(); // Сбросить только измерительное ответвление при смене подписчика.

    /* reference == nullptr — нет пары, а не аппаратная тишина. NS работает независимо.
     * out и необязательные измерения доступны при true. band — последнее 50-мс окно, заканчивается на out. */
    bool push(const int16_t* pcm, const int16_t* reference, unsigned flags, int16_t* out, MicMetrics* metrics = nullptr,
              std::optional<AecBandEnergy>* band = nullptr);
    static constexpr unsigned delayBlocks = 2;
    static constexpr unsigned adaptiveDelay(unsigned flags) { return bool(flags & Noise); }

    /* Desktop. Один результат на входной блок или nullopt при наборе окна.
     * endOfShortGap — блок пересекает подтверждённый конец той же короткой дыры в PCM.
     * Возвращает число блоков до исходного PCM. Не смешивать с push() на одном экземпляре. */
    std::optional<unsigned> pushAdaptive(const int16_t* pcm, const int16_t* ref, unsigned flags, int16_t* out,
                                         MicMetrics* metrics = nullptr, std::optional<AecBandEnergy>* band = nullptr, bool endOfShortGap = false);

private:
    struct Channel;
    struct Shelf;
    const unsigned m_channels;
    const Mode m_mode;
    std::array<std::unique_ptr<Channel>, 2> m_state;
    std::unique_ptr<Shelf> m_shelf;
    struct Input {
        unsigned flags = 0;
        bool paired = false;
        std::array<int16_t, MumbleFrame * 2> reference{};
        HihatAlignmentStatus alignment{};
        std::optional<float> shelfRefDb;
        float shelfFloorDb = -60, shelfCutDb = 0;
    };
    void updateReference(bool available, bool endOfShortGap = false);
    std::array<Input, delayBlocks + 1> m_input{};
    uint64_t m_inputCount = 0, m_nextOutput = 0;
    unsigned m_seen = 0;
    unsigned m_missingRef = 0;
    bool m_hadReference = false, m_refActive = false;
    bool m_waitingForPair = false; // Подтверждённая пауза при переоткрытии той же пары.
    AecBandMeter m_bandMeter;
    std::optional<AecBandEnergy> m_bandPending; // Постфильтр на один блок опережает итоговый PCM.
    bool m_bandEnabled = false;
};

} // namespace voice_dsp
