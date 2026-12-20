#include "hihat_filter.h"
#include "timed_aec.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <numbers>

using namespace aec_test;

#define CHECK(condition) do { if (!(condition)) { std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition); std::exit(1); } } while (false)

namespace {
using Mic = std::array<int16_t, MumbleFrame>;
using Ref = std::array<int16_t, MumbleFrame * 2>;

double sinAt(int frequency, unsigned sample) {
    return std::sin(2 * std::numbers::pi * frequency * sample / Rate);
}

void testDry(int fft) {
    HihatConfig config;
    config.fft = fft; config.autoDelay = false; config.delayMs = 0;
    HihatFilter filter(config);
    CHECK(filter.valid());
    const unsigned lag = filter.latencyFrames();
    CHECK(lag == unsigned(fft) / 2);
    Mic dry, raw, previous{}, lastRaw{};
    Ref ref{};
    for (unsigned block = 0; block < 12; ++block) {
        for (unsigned i = 0; i < MumbleFrame; ++i) {
            unsigned sample = block * MumbleFrame + i;
            dry[i] = int16_t((sample * 5453) % 49157 - 24578);
            raw[i] = int16_t(dry[i] / 2);
        }
        const bool bypass = block % 2;
        const auto& out = filter.process(raw.data(), dry.data(), ref.data(), true, bypass);
        for (unsigned i = 0; i < MumbleFrame; ++i) {
            const auto v = i < lag ? (bypass ? lastRaw : previous)[MumbleFrame + i - lag] : (bypass ? raw : dry)[i - lag];
            CHECK(out[i] == v / 32768.f);
        }
        for (unsigned i = 0; i < MumbleFrame / lag; ++i) {
            const auto col = filter.spectrum(out, i);
            CHECK(col.step == block * (MumbleFrame / lag) + i && col.hop == lag);
        }
        previous = dry; lastRaw = raw;
    }
    filter.reset();
    const auto& zero = filter.process(raw.data(), dry.data(), ref.data(), false, true);
    for (unsigned i = 0; i < lag; ++i) CHECK(zero[i] == 0);
    CHECK(filter.spectrum(zero, 0).step > 12 * (MumbleFrame / lag));
}

struct Result {
    std::array<double, 4> cut{};
    std::array<float, HihatBands> peak{};
};

Result burst(int fft, int amplitude, bool enabled, bool bypass = false) {
    constexpr std::array frequencies{1000, 3500, 8000, 11000};
    constexpr unsigned start = 25 * MumbleFrame, center = start + 3 * MumbleFrame;
    constexpr int waitMs = 27;
    constexpr unsigned delay = waitMs * Rate / 1000;
    HihatConfig config;
    config.fft = fft; config.autoDelay = false; config.delayMs = waitMs;
    HihatFilter filter(config);
    Mic mic{};
    Ref ref{};
    Result result;
    std::array<double, 4> sum{};
    unsigned amount = 0;
    for (unsigned block = 0; block < 64; ++block) {
        for (unsigned i = 0; i < MumbleFrame; ++i) {
            const auto t = block * MumbleFrame + i;
            const double time = (double(t) - center) / (Rate * .02);
            const auto hat = 10 + amplitude * std::exp(-.5 * time * time);
            ref[2 * i] = int16_t(hat * sinAt(8000, t));
            ref[2 * i + 1] = -ref[2 * i]; // Противофазный сигнал не должен исчезать из детектора.
            double m = 0;
            for (int freq : frequencies) m += 3000 * sinAt(freq, t);
            mic[i] = int16_t(m);
        }
        const auto& out = filter.process(mic.data(), mic.data(), ref.data(), enabled, bypass);
        for (unsigned j = 0; j < MumbleFrame / filter.latencyFrames(); ++j) {
            const auto col = filter.spectrum(out, j);
            for (unsigned b = 0; b < HihatBands; ++b) result.peak[b] = std::max(result.peak[b], col.attenuation[b]);
        }
        for (unsigned i = 0; i < MumbleFrame; ++i) {
            const unsigned outTime = block * MumbleFrame + i;
            if (outTime < start + delay + filter.latencyFrames() + MumbleFrame
                || outTime >= start + delay + filter.latencyFrames() + 4 * MumbleFrame) continue;
            const auto t = outTime - filter.latencyFrames();
            for (unsigned f = 0; f < frequencies.size(); ++f) sum[f] += out[i] * sinAt(frequencies[f], t);
            ++amount;
        }
    }
    for (unsigned f = 0; f < result.cut.size(); ++f) result.cut[f] = -20 * std::log10(std::abs(2 * sum[f] / amount) / (3000. / 32768));
    return result;
}

void testWet(int fft) {
    auto dry = burst(fft, 12000, false);
    auto weak = burst(fft, 220, true), strong = burst(fft, 12000, true);
    auto bypass = burst(fft, 12000, true, true);
    std::printf("FFT=%d cuts %.2f %.2f %.2f %.2f, peaks", fft, strong.cut[0], strong.cut[1], strong.cut[2], strong.cut[3]);
    for (float v : strong.peak) std::printf(" %.2f", v);
    std::puts(""); std::fflush(stdout);
    for (unsigned f = 0; f < 4; ++f) {
        CHECK(std::abs(dry.cut[f]) < .02 && std::abs(bypass.cut[f]) < .02);
        if (f != 2) CHECK(std::abs(strong.cut[f]) < .5);
    }
    CHECK(weak.cut[2] > 1 && strong.cut[2] > weak.cut[2] + 4);
    CHECK(strong.peak[1] > weak.peak[1] + 4 && strong.peak[1] <= 18);
    for (unsigned b = 0; b < HihatBands; ++b) if (b != 1) CHECK(strong.peak[b] < .1);
    std::printf("FFT=%d delay=%d samples: 8 kHz attenuation weak=%.2f dB strong=%.2f dB; other bands <0.5 dB\n",
                fft, fft / 2, weak.cut[2], strong.cut[2]);
}
std::array<int, 2> activeSpan(int fft, int margin, int phase) {
    constexpr int carrier = 8000, burstLen = 6 * Rate / 1000;
    const int onset = 52 * MumbleFrame + phase;
    auto referenceAt = [&](int t) {
        const int past = t - onset;
        if (past < 0 || past >= burstLen) return int16_t(0);
        const double taper = std::sin(std::numbers::pi * past / burstLen);
        return int16_t(12000 * taper * taper * sinAt(carrier, t));
    };
    HihatConfig config;
    config.fft = fft; config.autoDelay = false; config.delayMs = 0; config.marginMs = margin;
    HihatFilter filter(config);
    Mic mic;
    Ref ref{}, next{};
    std::array<int, 2> span{99999, -99999};
    double dry = 0, wet = 0;
    constexpr int Meter = Rate / 2000; // Окна 0,5 мс.
    for (unsigned block = 0; block < 75; ++block) {
        for (unsigned i = 0; i < MumbleFrame; ++i) {
            unsigned sample = block * MumbleFrame + i;
            mic[i] = int16_t(4000 * sinAt(carrier, sample));
            ref[2 * i] = ref[2 * i + 1] = referenceAt(int(sample));
            next[2 * i] = next[2 * i + 1] = referenceAt(int(sample + MumbleFrame));
        }
        const auto& out = filter.process(mic.data(), mic.data(), ref.data(), true, false, next.data());
        for (unsigned i = 0; i < MumbleFrame; ++i) {
            const int sample = int(block * MumbleFrame + i) - int(filter.latencyFrames());
            if (sample < onset - 2 * int(MumbleFrame)) continue;
            const double level = 4000 * sinAt(carrier, unsigned(sample)) / 32768.;
            wet += double(out[i]) * out[i]; dry += level * level;
            if ((sample + 1) % Meter) continue;
            if (wet < .5 * dry) {
                span[0] = std::min(span[0], sample - onset + 1 - Meter);
                span[1] = sample - onset + 1;
            }
            wet = dry = 0;
        }
    }
    return span;
}

void testTimeMargin(int fft) {
    int gained = 0;
    for (int p : {17, 119, 281, 430}) {
        const auto base = activeSpan(fft, 0, p);
        const auto wide = activeSpan(fft, 3, p);
        CHECK(wide[0] <= base[0] && wide[1] >= base[1]);
        gained += (base[0] - wide[0]) + (wide[1] - base[1]);
    }
    CHECK(gained >= int(4 * Rate / 1000));
    std::printf("FFT=%d: 3 ms temporal margin widens the measured >3 dB interval by %.1f ms on average\n",
                fft, gained * 1000. / Rate / 4);
}
} // namespace

int main() {
    for (int fft : {480, 960}) { testDry(fft); testWet(fft); testTimeMargin(fft); }
}
