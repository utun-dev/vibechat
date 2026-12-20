/* Сравнение PCM чата с последовательностью прежних шагов стенда, без RTLA и аппаратных часов. */
#include "mumble_echo.h"
#include "voice_dsp/mic_processor.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>

#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); std::exit(1); } } while (0)

using namespace voice_dsp;
using Pcm = std::array<int16_t, MumbleFrame>;
using Stereo = std::array<int16_t, 2 * MumbleFrame>;

int main() {
    MicProcessor chat(1);
    aec_test::MumbleEcho speex(aec_test::AecProfile::mumbleStereo, false);
    HihatFilter filter(microphonePreset());
    CHECK(chat.valid() && speex.valid() && filter.valid());
    MumbleMicFrame mic{}, previous{};
    Pcm linear{}, clean{}, actual{};
    Stereo ref{}, previousRef{};
    std::array<int16_t, 754> echoPath{};
    uint32_t random = 17;
    bool hadLock = false;
    float cutDb = 0;
    for (unsigned block = 0; block < 700; ++block) {
        for (unsigned i = 0; i < MumbleFrame; ++i) {
            random = 1664525u * random + 1013904223u;
            const auto render = int16_t((int(random >> 16) - 32768) / (block % 17 < 2 ? 3 : 55));
            const unsigned at = (block * MumbleFrame + i) % echoPath.size();
            ref[2 * i] = render; ref[2 * i + 1] = -render;
            mic.pcm[i] = echoPath[at] / 2;
            echoPath[at] = render;
        }
        CHECK(speex.process(mic, ref.data(), linear.data(), clean.data()));
        MicMetrics metrics;
        const bool available = chat.push(mic.pcm.data(), ref.data(), MicPreset, actual.data(), &metrics);
        CHECK(available == (block >= MicProcessor::delayBlocks));
        if (block) {
            const auto& expected = filter.process(previous.pcm.data(), clean.data(), previousRef.data(), true, false, ref.data());
            if (available) {
                hadLock |= metrics.alignment.locked;
                cutDb = std::max(cutDb, *std::max_element(metrics.cutDb.begin(), metrics.cutDb.end()));
                for (unsigned i = 0; i < MumbleFrame; ++i)
                    CHECK(actual[i] == std::clamp(std::lround(expected[i] * 32768.f), -32768L, 32767L));
            }
        }
        previous = mic; previousRef = ref;
    }
    CHECK(hadLock && cutDb > 1 && cutDb <= 25);
    std::printf("bench vs chat: PCM equal, lock=%d peak_cut=%.2fdB\n", hadLock, cutDb);

    MicProcessor stereo(2);
    Stereo stereoIn{}, stereoOut{};
    std::array<Stereo, MicProcessor::delayBlocks> history{};
    for (unsigned block = 0; block < 12; ++block) {
        for (unsigned i = 0; i < MumbleFrame; ++i) {
            stereoIn[2 * i] = int16_t(block + i * 31);
            stereoIn[2 * i + 1] = int16_t(block - int(i) * 17);
        }
        const unsigned slot = block % history.size();
        const bool ready = stereo.push(stereoIn.data(), nullptr, 0, stereoOut.data());
        CHECK(ready == (block >= history.size()));
        if (ready) CHECK(stereoOut == history[slot]);
        history[slot] = stereoIn;
    }
    CHECK(stereo.reset());
    CHECK(!stereo.push(stereoIn.data(), nullptr, MicPreset, stereoOut.data()));
    CHECK(!stereo.push(stereoIn.data(), nullptr, Echo | Spikes, stereoOut.data()));
    CHECK(stereo.push(stereoIn.data(), nullptr, Noise, stereoOut.data()));
    return 0;
}
