#include "hihat_alignment.h"
#include "hihat_filter.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <numbers>
#include <vector>

using namespace aec_test;

#define CHECK(condition) do { if (!(condition)) { std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition); std::exit(1); } } while (false)

namespace {
constexpr int Frame = MumbleFrame, Rate = 48000;
using Mic = std::array<int16_t, Frame>;
using Ref = std::array<int16_t, Frame * 2>;

struct Fixture {
    std::vector<std::array<float, 2>> ref;
    uint32_t seed = 157;
    explicit Fixture(unsigned n) : ref(n) {
        for (auto& sample : ref) sample = {noise(), noise()};
    }
    float noise() { seed = seed * 1664525u + 1013904223u; return (float(seed >> 16) - 32768.f) / 32768.f; }
    float at(int t, unsigned ch) const { return t < 0 ? 0.f : ref[t][ch]; }
    void fill(int base, float delay, Mic& mic, Ref& reference, bool echo = true, bool quiet = false) {
        const int lag = int(std::floor(delay));
        for (int i = 0; i < Frame; ++i) {
            const int t = base + i;
            const auto src = std::lerp(at(t - lag, 1), at(t - lag - 1, 1), delay - lag);
            // Независимая речь/шум, DC и более позднее, слабое отражение.
            const float m = echo ? -.30f * src + .06f * at(t - lag - 241, 1) : 0;
            mic[i] = quiet ? 0 : int16_t((m + .17f * noise() + .10f * std::sin(.041f * t)) * 22000);
            reference[2 * i] = quiet ? 0 : int16_t(ref[t][0] * 20000);
            reference[2 * i + 1] = quiet ? 0 : int16_t(ref[t][1] * 20000);
        }
    }
};

void testTracking() {
    HihatAlignment align(4000);
    CHECK(align.valid());
    Fixture source(440 * Frame);
    Mic mic;
    Ref ref;
    // Два маршрута с разным акустическим лагом, без изменения FFT эффекта.
    for (int block = 0; block < 130; ++block) {
        source.fill(block * Frame, block < 65 ? 1372.25f : 1037.6f, mic, ref);
        align.push(mic.data(), ref.data(), Frame);
        if (block == 15) CHECK(!align.status().locked);
        if (block == 39) CHECK(align.status().locked && std::abs(align.status().lagSamples - 1372.25f) < .6f);
        if (block == 118) CHECK(align.status().locked && std::abs(align.status().lagSamples - 1037.6f) < .6f);
    }
    for (int block = 130; block < 190; ++block) {
        // Близкие отражения то доминируют, то исчезают. Это не повод глушить sidechain на 50–100 мс.
        source.fill(block * Frame, (block / 5) % 2 ? 1037.6f : 1087.6f, mic, ref);
        align.push(mic.data(), ref.data(), Frame);
        CHECK(align.status().locked && std::abs(align.status().lagSamples - 1037.6f) < 52.f);
    }
    for (int block = 190; block < 420; ++block) {
        source.fill(block * Frame, 1037.6f, mic, ref, false, true);
        align.push(mic.data(), ref.data(), Frame);
    }
    CHECK(!align.status().locked);
    align.reset();
    CHECK(!align.status().locked && align.status().lagSamples == 0);
    // Периодический сигнал создаёт ложные однозначные пики в нескольких миллисекундах друг от друга.
    for (int block = 0; block < 50; ++block) {
        for (int i = 0; i < Frame; ++i) {
            const int s = block * Frame + i;
            ref[2 * i] = ref[2 * i + 1] = int16_t(12000 * std::sin(s * std::numbers::pi / 3));
            mic[i] = int16_t(3000 * std::sin((s - 1367) * std::numbers::pi / 3));
        }
        align.push(mic.data(), ref.data(), Frame);
        CHECK(!align.status().locked);
    }
}

void testAttack() {
    constexpr int echoLag = 1383;
    constexpr int onset = 117 * Frame + 20;
    auto run = [&](bool automatic, int phase) {
        HihatConfig c;
        c.autoDelay = automatic; c.delayMs = 80;
        HihatFilter filter(c);
        Fixture data(133 * Frame);
        Mic mic, clean;
        Ref ref;
        double dryPower = 0, outPower = 0;
        auto hat = [&](int sample) {
            const int t = sample - onset - phase;
            if (t < 0) return 0.;
            return std::min(t / 12., 1.) * std::exp(-t / 96.) * std::sin(2 * std::numbers::pi * t / 6);
        };
        for (int block = 0; block < 133; ++block) {
            data.fill(block * Frame, echoLag, mic, ref);
            for (int i = 0; i < Frame; ++i) {
                const int t = block * Frame + i;
                if (block >= 64) {
                    ref[2 * i] = ref[2 * i + 1] = int16_t(15000 * hat(t));
                    mic[i] = int16_t(4500 * hat(t - echoLag));
                }
                clean[i] = int16_t(4500 * hat(t - echoLag));
            }
            const auto& out = filter.process(mic.data(), clean.data(), ref.data(), true, false);
            if (block == 63 && automatic) CHECK(filter.alignment().locked && std::abs(filter.alignment().lagSamples - echoLag) < .6f);
            for (int i = 0; i < Frame; ++i) {
                const auto t = block * Frame + i - int(filter.latencyFrames()) - echoLag;
                if (t < onset + phase || t >= onset + phase + 48) continue;
                const double dry = int16_t(4500 * hat(t)) / 32768.;
                dryPower += dry * dry; outPower += double(out[i]) * out[i];
            }
        }
        return 10 * std::log10(dryPower / outPower);
    };
    float minCut = 100;
    for (int phase = 0; phase < Frame; phase += 24) {
        const double automatic = run(true, phase), stale = run(false, phase);
        if (std::abs(stale) >= .1 || automatic <= 12)
            std::fprintf(stderr, "phase=%d auto=%.3f stale=%.3f\n", phase, automatic, stale);
        CHECK(std::abs(stale) < .1 && automatic > 12);
        minCut = std::min(minCut, float(automatic));
    }
    std::printf("Auto alignment: worst first-ms reduction %.1f dB; stale manual 80 ms: 0 dB\n", minCut);
}
} // namespace

int main() {
    testTracking();
    testAttack();
}
