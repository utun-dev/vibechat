/* Догон декодированного PCM 48 кГц, один producer. Все размеры — кадры на канал.
 * Не знает о PTS, кодеке и устройстве. После pull владелец публикует PCM и исходный интервал вместе. */
#pragma once

#include <cstdint>
#include "soundtouch/SoundTouch.h"

class PcmCatchup {
public:
    explicit PcmCatchup(unsigned channels);
    PcmCatchup(const PcmCatchup&) = delete;
    PcmCatchup& operator=(const PcmCatchup&) = delete;
    void reset();
    unsigned writable() const;
    bool push(const int16_t* pcm, unsigned frames);

    enum class Mode { Copy, Resample, Stretch };
    struct Block {
        unsigned frames = 0, need = 0; // need > 0: можно достроить окно, не получив PCM сейчас.
        double first = 0, last = 0;   // Полуоткрытый интервал исходных кадров от reset().
        Mode mode = Mode::Copy;
        const char* reason = "target";
    };
    // gain — максимум новых лишних исходных кадров. Готовый DSP-блок уже учтён и дочитывается при любом gain.
    // mayPrime разрешает временно запросить вход вместо отдачи fallback; false никогда не ждёт DSP.
    Block pull(int16_t* pcm, unsigned limit, unsigned gain, int tempo, bool mayPrime, int fallback = 1000, unsigned rampFrames = 0);
    unsigned lookahead(int tempo);

    unsigned available() const { return (unsigned)(written - cursor); }

    unsigned pending() const { return stageCount - stageRead; }

    uint64_t inputEnd() const { return written; }

    uint64_t sourceEnd() const { return cursor; }

    double stagedGain() const { return stageCount ? stageGain * (double)pending() / stageCount : 0; }

    double acceptedGain() const { return totalGain; }

private:
    static constexpr unsigned capacity = 4096, context = 16, stageCapacity = 1920;
    unsigned channels;
    soundtouch::SoundTouch dsp;
    int16_t raw[capacity * 2], stage[stageCapacity * 2];
    float samples[capacity * 2];
    uint64_t written = 0, cursor = 0, dspBase = 0, fed = 0, copyEnd = 0, stageFrom = 0;
    unsigned latency = 0, minimumGain = 1, trim = 0, stageCount = 0, stageRead = 0;
    double stageGain = 0, totalGain = 0, fraction = 0, extra = 0;
    int dspTempo = 0;
    bool dspAvailable = false, active = false, firstSpan = false, lastCopy = false, sourceInvalid = false;
    bool primeTried = false;
    void source(const soundtouch::SourceSpan& span);
    void endStretch();
    bool stretch(unsigned gain);
    unsigned needed() const;
    void copy(uint64_t at, int16_t* dst, unsigned frames) const;
};
