#include "hihat_alignment.h"

#include <algorithm>
#include <array>
#include <cmath>

#include "debug_config.h"
#include "hihat_fft.h"
#include "mumble_echo.h"

namespace voice_dsp {
namespace {

constexpr unsigned FftSize = 8192, Window = 2304, MaxLag = Rate * 120 / 1000;
constexpr unsigned Span = Window + MaxLag, MeasureEvery = Rate / 20;
constexpr unsigned LockAge = Rate * 2, AmbiguityZone = Rate / 1000;
constexpr float SamePathSamples = Rate * .002f; // Соседние ранние отражения не означают смену маршрута.
constexpr float MinCorr = .22f, DistinctRatio = 1.10f, AgreeSamples = 16;
static_assert(Span <= FftSize);

using Time = std::array<float, FftSize>;
using Spectrum = std::array<kiss_fft_cpx, FftSize / 2 + 1>;

struct HighPass {
    float a = 0, last1 = 0, last2 = 0, out1 = 0, out2 = 0;
    float run(float x) {
        out1 = a * (out1 + x - last1); last1 = x;
        out2 = a * (out2 + out1 - last2); last2 = out1;
        return out2;
    }
};

struct Match {
    float lag = 0, corr = 0, competing = 0;
    unsigned channel = 0;
};

} // namespace

struct HihatAlignment::Impl {
    HihatFftPlan forward, inverse;
    std::array<Time, 3> samples{};
    std::array<HighPass, 3> hipass{};
    Time input{}, inverseBuffer{};
    Spectrum microphone{}, reference{};
    std::array<double, Span + 1> power{};
    std::array<std::array<float, MaxLag + 1>, 2> corr{};
    HihatAlignmentStatus view{0, 0, true, false};
    uint64_t count = 0, next = Span, confirmedAt = 0;
    float pole = 0, pendingLag = 0;
    unsigned agrees = 0;

    explicit Impl(int startHz) {
        constexpr float Pi = 3.14159265359f;
        const float cutoff = std::clamp(startHz * .7f, 1600.f, 5500.f);
        pole = std::exp(-2 * Pi * cutoff / Rate);
        forward.init(FftSize, false); inverse.init(FftSize, true);
        reset();
    }

    void reset() {
        for (auto& f : hipass) f = HighPass{pole};
        count = confirmedAt = 0; next = Span; agrees = 0;
        view = {0, 0, true, false};
    }

    float at(unsigned signal, uint64_t index) const { return samples[signal][index & (FftSize - 1)]; }

    Match measure() {
        const auto first = count - Span;
        double micPower = 0;
        input.fill(0);
        for (unsigned i = MaxLag; i < Span; ++i) {
            input[i] = at(0, first + i);
            micPower += double(input[i]) * input[i];
        }
        // Тишина в микрофоне не должна породить ложный пик корреляции.
        if (micPower < Window * 1e-8) return {};
        kiss_fftr(forward.cfg, input.data(), microphone.data());

        Match best;
        unsigned bestLag = 0;
        for (unsigned ch = 0; ch < 2; ++ch) {
            power[0] = 0;
            for (unsigned i = 0; i < Span; ++i) {
                input[i] = at(ch + 1, first + i);
                power[i + 1] = power[i] + double(input[i]) * input[i];
            }
            if (power[Span] < Window * 1e-8) { corr[ch].fill(0); continue; }
            kiss_fftr(forward.cfg, input.data(), reference.data());
            for (unsigned k = 0; k < reference.size(); ++k) {
                const auto x = microphone[k], r = reference[k];
                reference[k] = {x.r * r.r + x.i * r.i, x.i * r.r - x.r * r.i};
            }
            kiss_fftri(inverse.cfg, reference.data(), inverseBuffer.data());
            for (unsigned lag = 0; lag <= MaxLag; ++lag) {
                // P_{ref} только на тех же семплах, которые участвовали в корреляции.
                const double refPower = power[Span - lag] - power[MaxLag - lag];
                const float val = refPower >= Window * 1e-8
                    ? float(std::abs(inverseBuffer[lag]) / (FftSize * std::sqrt(micPower * refPower))) : 0;
                corr[ch][lag] = val;
                if (val > best.corr) { best.corr = val; best.channel = ch; bestLag = lag; }
            }
        }

        // Узкополосный/повторяющийся звук даёт много одинаковых максимумов — такой сдвиг не подтверждаем.
        // Сравниваем пики внутри выигравшего канала: у L и R могут быть разные акустические пути.
        const auto& c = corr[best.channel];
        for (unsigned lag = 0; lag <= MaxLag; ++lag)
            if (std::abs(int(lag) - int(bestLag)) > int(AmbiguityZone)) best.competing = std::max(best.competing, c[lag]);
        best.lag = float(bestLag);
        if (bestLag && bestLag < MaxLag) {
            const float a = c[bestLag - 1], b = c[bestLag], d = c[bestLag + 1], denom = a - 2 * b + d;
            if (denom < -1e-6f) best.lag += std::clamp(.5f * (a - d) / denom, -.5f, .5f);
        }
        return best;
    }

    void update() {
        const auto match = measure();
        view.correlation = match.corr;
        const bool distinct = match.corr >= MinCorr && match.corr >= match.competing * DistinctRatio && match.lag < MaxLag - 1;
        if (distinct) {
            const float delta = match.lag - view.lagSamples;
            if (view.locked && std::abs(delta) <= SamePathSamples) {
                confirmedAt = count; agrees = 0;
                // Отдельные пики L/R могут меняться с содержимым музыки. Не скачем от стены к стене.
                view.lagSamples += std::clamp(.20f * delta, -4.f, 4.f);
                return;
            }
            agrees = agrees && std::abs(pendingLag - match.lag) <= AgreeSamples ? agrees + 1 : 1;
            pendingLag = match.lag;
            if (agrees >= 2) {
                const bool changed = view.locked;
                const float oldLag = view.lagSamples;
                confirmedAt = count; view.locked = true; view.lagSamples = match.lag; agrees = 0;
                DEBUG_INFO(DEBUG_CATEGORY_AEC, "hihat-align: %s delay_samples=%.2f delay_ms=%.3f old_samples=%.2f "
                           "corr=%.3f second=%.3f channel=%c", changed ? "realigned" : "locked",
                           match.lag, match.lag * 1000 / Rate, oldLag, match.corr, match.competing, match.channel ? 'R' : 'L');
                return;
            }
        } else agrees = 0;

        if (view.locked && count - confirmedAt >= LockAge) {
            view.locked = false;
            DEBUG_WARN(DEBUG_CATEGORY_AEC, "hihat-align: lock expired last_samples=%.2f corr=%.3f second=%.3f",
                       view.lagSamples, match.corr, match.competing);
        }
    }
};

HihatAlignment::HihatAlignment(int startHz) : m(std::make_unique<Impl>(startHz)) {}
HihatAlignment::~HihatAlignment() = default;
bool HihatAlignment::valid() const { return m->forward.cfg && m->inverse.cfg; }
void HihatAlignment::reset() { m->reset(); }

void HihatAlignment::push(const int16_t* mic, const int16_t* stereo, unsigned frames) {
    for (unsigned i = 0; i < frames; ++i) {
        const auto index = m->count++ & (FftSize - 1);
        m->samples[0][index] = m->hipass[0].run(mic[i] / 32768.f);
        m->samples[1][index] = m->hipass[1].run(stereo[2 * i] / 32768.f);
        m->samples[2][index] = m->hipass[2].run(stereo[2 * i + 1] / 32768.f);
    }
    if (m->count >= m->next) { m->next += MeasureEvery; m->update(); }
}

HihatAlignmentStatus HihatAlignment::status() const { return m->view; }

} // namespace voice_dsp
