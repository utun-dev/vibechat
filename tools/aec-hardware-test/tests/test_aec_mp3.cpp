#include "audio_workers.h"
#include "debug_config.h"

#include <QCoreApplication>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <thread>

#define REQUIRE(cond) do { if (!(cond)) { std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #cond); std::exit(1); } } while (0)

using namespace std::chrono_literals;
using namespace aec_test;

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    REQUIRE(app.arguments().size() == 3);
    debug_config_init();
    Mp3Player player;
    player.setVolume(100);
    const auto stereoFile = app.arguments()[1], monoFile = app.arguments()[2];
    REQUIRE(!player.start(monoFile, false).isEmpty());
    REQUIRE(!player.start(stereoFile + QStringLiteral(".missing"), false).isEmpty());
    REQUIRE(player.start(stereoFile, false).isEmpty());
    int total = 0, nonzeroL = 0, nonzeroR = 0;
    auto consume = [&] {
        std::array<int16_t, ChunkFrames * 2> pcm;
        player.fill(pcm.data(), ChunkFrames);
        for (unsigned i = 0; i < ChunkFrames; ++i) {
            nonzeroL += pcm[2 * i] != 0; nonzeroR += pcm[2 * i + 1] != 0;
        }
        total += ChunkFrames;
        return pcm;
    };
    auto waitFor = [](auto predicate) {
        const auto until = std::chrono::steady_clock::now() + 2s;
        while (!predicate() && std::chrono::steady_clock::now() < until) std::this_thread::sleep_for(2ms);
        REQUIRE(predicate());
    };
    waitFor([&] { return player.primed(); });
    for (auto tick = std::chrono::steady_clock::now(); !player.ended() && total < int(12 * Rate);) {
        consume();
        std::this_thread::sleep_until(tick += 5ms);
    }
    REQUIRE(player.ended() && player.error() == MA_SUCCESS);
    REQUIRE(nonzeroL > 100 && nonzeroR > 100);
    const auto silence = consume();
    REQUIRE(std::all_of(silence.begin(), silence.end(), [](int16_t sample) { return !sample; }));
    player.stop();

    const int firstPass = total;
    REQUIRE(player.start(stereoFile, true).isEmpty());
    waitFor([&] { return player.primed(); });
    total = nonzeroL = nonzeroR = 0;
    for (auto tick = std::chrono::steady_clock::now(); total < firstPass + int(ChunkFrames * 10);) {
        consume();
        std::this_thread::sleep_until(tick += 5ms);
    }
    REQUIRE(!player.ended() && player.error() == MA_SUCCESS);
    REQUIRE(nonzeroL > 100 && nonzeroR > 100);
    player.stop();

    constexpr unsigned tail = 37;
    REQUIRE(player.start(stereoFile, true, Rate / 4, ChunkFrames * 2 + tail).isEmpty());
    waitFor([&] { return player.primed(); });
    consume();
    consume();
    const auto limited = consume();
    REQUIRE(player.ended() && player.error() == MA_SUCCESS);
    REQUIRE(std::all_of(limited.begin() + 2 * tail, limited.end(), [](int16_t sample) { return !sample; }));
    player.stop();

    std::puts("MP3: stereo decoding, invalid input, EOF silence and repeat: PASS");
}
