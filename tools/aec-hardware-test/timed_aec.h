/* Стереореференс DAC и моно PCM ADC на общей монотонной шкале. Работает только в DSP-потоке. */
#pragma once

#include "speex_aec.h"
#include "voice_dsp/mumble_echo.h"
#include "voice_capture_clock.h"

#include <array>
#include <vector>

namespace aec_test {

using voice_dsp::Rate;
using voice_dsp::frameUs;
constexpr unsigned Frame = 960, ChunkFrames = 240;
int64_t nowUs();

// PCM, скопированный из аппаратного колбэка. Независимые sequence для входа и выхода.
struct AudioChunk {
    uint64_t position = 0, route = 0;
    int64_t firstUs = 0;
    unsigned frames = 0;
    bool gap = false, missing = false, backendTime = false;
    std::array<int16_t, ChunkFrames * 2> pcm{};
};

enum class EchoResult { waiting, referenceMissing, clean, error };

struct ReferenceStatus {
    const char* reason = "empty";
    int64_t fromUs = 0, toUs = 0, wantedUs = 0; // Диапазон истории и запрошенное начало референса.
};

class TimedAec {
public:
    explicit TimedAec(bool residual = false);
    ~TimedAec();
    TimedAec(const TimedAec&) = delete;
    TimedAec& operator=(const TimedAec&) = delete;
    bool valid() const { return m_aec != nullptr; }
    bool usesResidual() const { return m_residual; }
    int applyResidual(int16_t* pcm); // Поверх линейного AEC, только если включён в конструкторе.
    // Возвращает true при разрыве уже начавшейся истории. Принимает только фактический stereo s16.
    bool render(AudioChunk block);
    void resetFilter();
    // raw/out содержат Frame моно отсчётов. Положительная поправка выбирает более ранний референс.
    // waiting допускается только при mayWait. При потере референса или ошибке out содержит тишину.
    // alignedReference при успехе получает Frame стерео кадров, фактически поданных в фильтр.
    EchoResult process(const int16_t* raw, int64_t firstUs, int offsetUs, bool mayWait, int16_t* out, int16_t* alignedReference = nullptr);
    const ReferenceStatus& referenceStatus() const { return m_referenceStatus; }

private:
    const AudioChunk& item(size_t index) const { return m_history[(m_head + index) % m_history.size()]; }
    // Ищет дробную позицию в непрерывном префиксе истории, начиная с index.
    EchoResult positionAt(int64_t time, size_t& index, double& position) const;
    speex_aec_t* m_aec;
    std::vector<AudioChunk> m_history;
    size_t m_head = 0, m_size = 0;
    VoiceCaptureClock m_clock;
    int64_t m_expectedUs = 0;
    bool m_aligned = false;
    bool m_residual;
    ReferenceStatus m_referenceStatus;
};

} // namespace aec_test
