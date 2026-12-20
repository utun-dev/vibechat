#include "localvqe_echo.h"
#include "timed_aec.h"
#include "debug_config.h"

#include <algorithm>
#include <cmath>
#include <chrono>
#include <thread>
#include <cstdio>
#include <cstdlib>
#include <numbers>
#include <vector>

using namespace aec_test;

#define CHECK(condition) do { if (!(condition)) { std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition); std::exit(1); } } while (false)

// Несколько формант и меняющаяся высота тона дают непериодичный, похожий на речь тестовый сигнал.
static float voiced(unsigned at) {
    const double t = double(at) / Rate;
    const double st = std::fmod(t, .21);
    const double envelope = std::clamp(std::min(st * 46, (.164 - st) * 55), 0., 1.);
    const double phase = 2 * std::numbers::pi * (154 * t + 7 * t * t + .7 * std::sin(7 * t));
    const auto f1 = std::sin(3 * phase), f2 = std::sin(7 * phase), f3 = std::sin(13 * phase), f4 = std::sin(19 * phase);
    return float(envelope * (5100 * f1 + 3100 * f2 + 1200 * f3 + 550 * f4));
}

int main(int argc, char** argv) {
    debug_config_init();
    debug_set_level(DEBUG_LEVEL_INFO);
    debug_enable_console(1);
    CHECK(argc == 2 && LocalVqeEcho::available());
    LocalVqeEcho vqe(argv[1]);
    CHECK(vqe.valid());
    constexpr unsigned Blocks = 220;
    std::vector<int16_t> in(Blocks * MumbleFrame), out(in.size());
    MumbleMicFrame mic;
    std::array<int16_t, 2 * MumbleFrame> ref{};
    auto due = std::chrono::steady_clock::now();
    for (unsigned frame = 0; frame < Blocks; ++frame) {
        due += std::chrono::milliseconds(10);
        std::this_thread::sleep_until(due);
        const auto start = frame * MumbleFrame;
        for (unsigned i = 0; i < MumbleFrame; ++i) mic.pcm[i] = in[start + i] = int16_t(voiced(start + i));
        const bool ok = vqe.process(mic, ref.data(), out.data() + start);
        if (!ok) {
            const auto stats = vqe.stats();
            std::fprintf(stderr, "frame=%u processed_hops=%llu max_model_ms=%.2f\n", frame, (unsigned long long)stats.hops, stats.maxMs);
        }
        CHECK(ok);
    }
    const auto stats = vqe.stats();
    CHECK(stats.hops > 120 && stats.maxMs > 0);
    int delay = 0;
    double best = 0, power = 0;
    for (unsigned d = LocalVqeEcho::captureDelayFrames() - 160; d <= LocalVqeEcho::captureDelayFrames() + 160; ++d) {
        double dot = 0, outPower = 0, inPower = 0;
        for (unsigned t = Rate / 4; t < 2 * Rate; ++t) {
            dot += double(in[t]) * out[t + d];
            inPower += double(in[t]) * in[t]; outPower += double(out[t + d]) * out[t + d];
        }
        const double corr = dot / std::sqrt(std::max(1., inPower * outPower));
        if (corr > best) { best = corr; delay = int(d); power = outPower / inPower; }
    }
    std::printf("LocalVQE PCM offset %d samples, near-end correlation %.3f, gain %.1f dB; inference max %.2f ms (%llu hops)\n",
                delay, best, 10 * std::log10(power), stats.maxMs, (unsigned long long)stats.hops);
    // Нейросеть меняет форму синтетических формант, поэтому этот тест ловит
    // ошибку целого блока, а не требует совпадения пика изменённого сигнала до семпла.
    CHECK(best > .3 && std::abs(delay - int(LocalVqeEcho::captureDelayFrames())) <= 128);
    CHECK(vqe.reset() && vqe.valid());
    // При сбросе старый звук не должен оказаться в новой сессии.
    mic.pcm.fill(0);
    std::array<int16_t, MumbleFrame> silence;
    CHECK(vqe.process(mic, ref.data(), silence.data()));
    for (const auto sample : silence) CHECK(sample == 0);
}
