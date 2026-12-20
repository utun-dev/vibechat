/* Совмещение референса с реальным эхом микрофона @ 48 кГц, независимо от смещения часов устройств.
 * На входе непрерывные пары моно сырого микрофона и стереореференса. Владелец — DSP-поток. */
#pragma once

#include <cstdint>
#include <memory>

namespace voice_dsp {

struct HihatAlignmentStatus {
    float lagSamples = 0, correlation = 0;
    bool automatic = false, locked = false;
};

class HihatAlignment {
public:
    explicit HihatAlignment(int startHz);
    ~HihatAlignment();
    bool valid() const;
    void reset(); // Разрыв кадров или смена пары каналов делает предыдущую оценку недействительной.
    void push(const int16_t* mic, const int16_t* stereo, unsigned frames);
    HihatAlignmentStatus status() const;

private:
    struct Impl;
    std::unique_ptr<Impl> m;
};

} // namespace voice_dsp
