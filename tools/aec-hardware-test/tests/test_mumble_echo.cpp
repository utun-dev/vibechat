#include "mumble_echo.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <vector>

using namespace aec_test;

#define CHECK(condition) do { if (!(condition)) { std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition); std::exit(1); } } while (false)

static void test_sync() {
    MumbleResynchronizer sync;
    MumbleMicFrame mic, out;
    auto push = [&](int64_t n) { mic.firstUs = n; return sync.addMic(mic); };
    auto pull = [&](int64_t n) { return sync.takeMicForSpeaker(out) && out.firstUs == n; };
    CHECK(!sync.takeMicForSpeaker(out)); // S0.
    CHECK(!push(1) && sync.depth() == 1);
    CHECK(!sync.takeMicForSpeaker(out)); // S1a: накапливаем стартовый запас.
    CHECK(!push(2) && pull(1) && sync.depth() == 1);
    CHECK(pull(2) && !sync.takeMicForSpeaker(out)); // S1b: можно исчерпать запас.
    for (int i = 3; i <= 7; ++i) CHECK(!push(i));
    CHECK(push(8) && sync.depth() == 5 && pull(4) && sync.depth() == 4);
    CHECK(push(9) && sync.depth() == 4 && pull(6)); // S4b: удерживаем границу гистерезиса.
    CHECK(pull(7) && pull(8) && pull(9) && !sync.takeMicForSpeaker(out));
    CHECK(!push(10));
    sync.reset();
    CHECK(sync.depth() == 0 && !sync.takeMicForSpeaker(out));
}

static void test_speex() {
    // Два независимых канала и разные акустические пути, плюс тихий несвязанный сигнал.
    constexpr unsigned Blocks = 850, LagL = 627, LagR = 872;
    constexpr unsigned Samples = Blocks * MumbleFrame;
    std::vector<std::array<int16_t, 2>> far(Samples);
    uint32_t rng = 4504593;
    auto noise = [&] {
        rng = rng * 1664525u + 1013904223u;
        return int(rng >> 17) - 16384;
    };
    for (auto& f : far) f = {int16_t(noise()), int16_t(noise())};
    MumbleEcho echo(AecProfile::mumbleStereo);
    CHECK(echo.valid());
    MumbleMicFrame mic;
    std::array<int16_t, MumbleFrame * 2> stereo;
    std::array<int16_t, MumbleFrame> mdf, clean;
    double rawPower = 0, mdfPower = 0, txPower = 0;
    for (unsigned frame = 0; frame < Blocks; ++frame) {
        for (unsigned i = 0; i < MumbleFrame; ++i) {
            const unsigned t = frame * MumbleFrame + i;
            stereo[2 * i] = far[t][0];
            stereo[2 * i + 1] = far[t][1];
            mic.pcm[i] = int16_t((t >= LagL ? far[t - LagL][0] / 3 : 0) + (t >= LagR ? far[t - LagR][1] / 4 : 0) + noise() / 120);
        }
        CHECK(echo.process(mic, stereo.data(), mdf.data(), clean.data()));
        CHECK(echo.speechPercent() >= 0 && echo.speechPercent() <= 100);
        if (frame < Blocks - 100) continue;
        for (unsigned i = 0; i < MumbleFrame; ++i) {
            rawPower += double(mic.pcm[i]) * mic.pcm[i];
            mdfPower += double(mdf[i]) * mdf[i];
            txPower += double(clean[i]) * clean[i];
        }
    }
    const auto linear = 10 * std::log10(rawPower / mdfPower), post = 10 * std::log10(rawPower / txPower);
    std::printf("Mumble stereo AEC synthetic ERLE: linear %.1f dB, processed %.1f dB\n", linear, post);
    CHECK(linear > 18 && post > 10);
    CHECK(echo.reset() && echo.gainDb() == 0);
    MumbleEcho mixed(AecProfile::mumbleMixed);
    CHECK(mixed.valid() && mixed.process(mic, stereo.data(), mdf.data(), clean.data()));
}

int main() {
    test_sync();
    test_speex();
}
