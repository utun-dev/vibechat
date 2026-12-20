#include "webrtc_echo.h"
#include "timed_aec.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <numbers>
#include <vector>

using namespace aec_test;

#define CHECK(condition) do { if (!(condition)) { std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition); std::exit(1); } } while (false)

int main() {
    CHECK(WebRtcEcho::available());
    WebRtcEcho apm(false);
    CHECK(apm.valid());
    constexpr unsigned Blocks = 1050, DelayL = 1143, DelayR = 1271, Samples = Blocks * MumbleFrame;
    std::vector<std::array<int16_t, 2>> far(Samples);
    uint32_t rng = 4504593;
    auto noise = [&] { rng = rng * 1664525u + 1013904223u; return int(rng >> 17) - 16384; };
    for (auto& f : far) f = {int16_t(noise()), int16_t(noise())};
    MumbleMicFrame mic;
    std::array<int16_t, MumbleFrame * 2> stereo;
    std::array<int16_t, MumbleFrame> clean;
    double rawPower = 0, outPower = 0;
    for (unsigned frame = 0; frame < Blocks; ++frame) {
        for (unsigned i = 0; i < MumbleFrame; ++i) {
            const unsigned t = frame * MumbleFrame + i;
            stereo[2 * i] = far[t][0];
            stereo[2 * i + 1] = far[t][1];
            mic.pcm[i] = int16_t((t >= DelayL ? far[t - DelayL][0] / 3 : 0) + (t >= DelayR ? far[t - DelayR][1] / 4 : 0) + noise() / 120);
        }
        CHECK(apm.process(mic, stereo.data(), clean.data()));
        if (frame < Blocks - 100) continue;
        for (unsigned i = 0; i < MumbleFrame; ++i) {
            rawPower += double(mic.pcm[i]) * mic.pcm[i];
            outPower += double(clean[i]) * clean[i];
        }
    }
    const double cut = 10 * std::log10(rawPower / outPower);
    const auto stats = apm.stats();
    std::printf("WebRTC AEC3 synthetic stereo echo suppression %.1f dB; APM ERLE %.1f dB; APM delay %d ms\n",
                cut, stats.erleDb.value_or(-1), stats.delayMs.value_or(-1));
    CHECK(cut > 15);
    CHECK(stats.delayMs && *stats.delayMs > 0);
    CHECK(apm.reset() && apm.valid());
    stereo.fill(0);
    // В тишине рендера измеряем внутренний сдвиг интерфейса PCM у AEC3+NS.
    std::vector<int16_t> probe(100 * MumbleFrame), response(probe.size());
    for (auto& sample : probe) sample = int16_t(noise() / 2);
    for (size_t base = 0; base < probe.size(); base += MumbleFrame) {
        for (size_t i = 0; i < MumbleFrame; ++i) mic.pcm[i] = probe[base + i];
        CHECK(apm.process(mic, stereo.data(), response.data() + base));
    }
    double strongest = 0;
    int delay = -1;
    for (int d = 0; d < 1400; ++d) {
        double dot = 0;
        for (size_t t = 5000; t < 18000; ++t) dot += double(probe[t]) * response[t + d];
        if (dot > strongest) { strongest = dot; delay = d; }
    }
    std::printf("WebRTC AEC3+NS capture PCM offset %d samples\n", delay);
    CHECK(delay == int(WebRtcEcho::captureDelayFrames()));
    CHECK(apm.reset() && apm.valid());
    stereo.fill(0);
    bool nearAudible = false;
    for (unsigned frame = 0; frame < 60; ++frame) {
        for (unsigned i = 0; i < MumbleFrame; ++i) {
            const double t = (frame * MumbleFrame + i) / double(Rate);
            mic.pcm[i] = int16_t(3500 * std::sin(2 * std::numbers::pi * (220 + 100 * t) * t) * std::sin(2 * std::numbers::pi * 5 * t));
        }
        CHECK(apm.process(mic, stereo.data(), clean.data()));
        if (frame > 10) for (auto s : clean) nearAudible |= std::abs(int(s)) > 500;
    }
    CHECK(nearAudible);
}
