#include "timed_aec.h"
#include "debug_config.h"
#include "echo_probe.h"

#include <algorithm>
#include <cmath>
#include <numbers>
#include <cstdio>
#include <cstdlib>

#define REQUIRE(cond) do { if (!(cond)) { std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #cond); std::exit(1); } } while (0)

using namespace aec_test;

static void checkAcousticProbe(int groupsOfDelay, unsigned stride = 1) {
    EchoProbe probe;
    constexpr int groups = 1800, pad = 100;
    std::array<std::array<int16_t, 2>, groups + 2 * pad> reference{};
    uint32_t rng = 7331;
    for (auto& pair : reference) for (auto& sample : pair) {
        rng = rng * 1664525u + 1013904223u;
        sample = int16_t((rng >> 16 & 8191) - 4096);
    }
    for (int first = 0; first < groups; first += Frame / 24) {
        std::array<int16_t, Frame * 2> raw{}, clean{};
        std::array<int16_t, Frame * 2> speaker{};
        for (unsigned i = 0; i < Frame; ++i) {
            const auto group = first + pad + int(i / 24);
            raw[i * stride] = reference[group - groupsOfDelay][1]; clean[i * stride] = raw[i * stride] / 4;
            speaker[2 * i] = reference[group][0]; speaker[2 * i + 1] = reference[group][1];
        }
        probe.append(raw.data(), clean.data(), speaker.data(), Frame, stride);
    }
    const auto match = probe.measure();
    REQUIRE(match && match->channel == 1 && match->delayMs == groupsOfDelay / 2.);
    REQUIRE(match->rawCorrelation > .99 && std::abs(match->correlatedAttenuationDb - 12.04) < .02);
}

int main() {
    debug_config_init();
    checkAcousticProbe(24);
    checkAcousticProbe(-19);
    checkAcousticProbe(24, 2);
    TimedAec aec(true);
    REQUIRE(aec.valid());
    std::array<int16_t, Frame> mic{}, out{};
    mic.fill(1234); out.fill(7654);
    constexpr int64_t start = 10000000;
    REQUIRE(aec.process(mic.data(), start, 0, true, out.data()) == EchoResult::waiting);
    REQUIRE(aec.process(mic.data(), start, 0, false, out.data()) == EchoResult::referenceMissing);
    REQUIRE(std::all_of(out.begin(), out.end(), [](int16_t sample) { return !sample; }));

    constexpr unsigned frames = 260, acousticDelay = 267;
    std::vector<std::array<int16_t, 2>> far(frames * Frame);
    uint32_t rng = 0x86f12380;
    for (auto& sample : far) for (auto& channel : sample) {
        rng = rng * 1664525u + 1013904223u;
        channel = int16_t(int((rng >> 16) & 0x3fff) - 0x2000);
    }

    unsigned rendered = 0, nextSize = 0;
    double echo = 0, residual = 0, postPower = 0, near = 0, actual = 0, cross = 0, postNear = 0, postSpeech = 0, postCross = 0;
    std::array<int16_t, Frame> previousSpeech{};
    for (unsigned frame = 0; frame < frames; ++frame) {
        const auto first = frame * Frame;
        while (rendered < first + Frame) {
            AudioChunk block;
            block.position = rendered; block.firstUs = start + frameUs(rendered); block.route = 42;
            block.frames = std::min(first + Frame - rendered, std::array{30u, 239u, 73u, 128u}[nextSize++ % 4]);
            for (unsigned i = 0; i < block.frames; ++i) {
                block.pcm[2 * i] = far[rendered + i][0]; block.pcm[2 * i + 1] = far[rendered + i][1];
            }
            REQUIRE(!aec.render(block));
            rendered += block.frames;
        }
        std::array<int16_t, Frame> speech{};
        const bool talking = frame >= 180 && frame < 210;
        for (unsigned i = 0; i < Frame; ++i) {
            const auto abs = first + i;
            const int16_t feedback = abs < acousticDelay ? 0 :
                int16_t(far[abs - acousticDelay][0] * 0.55 - far[abs - acousticDelay][1] * 0.35);
            speech[i] = talking ? int16_t(3000 * std::sin(2 * std::numbers::pi * 440 * abs / Rate)) : 0;
            mic[i] = feedback + speech[i];
            if (frame >= 220) echo += double(feedback) * feedback;
        }
        REQUIRE(aec.process(mic.data(), start + frameUs(first), 0, true, out.data()) == EchoResult::clean);
        for (unsigned i = 0; i < Frame; ++i) {
            if (frame >= 220) residual += double(out[i]) * out[i];
            if (!talking) continue;
            near += double(speech[i]) * speech[i]; actual += double(out[i]) * out[i]; cross += double(speech[i]) * out[i];
        }
        REQUIRE(aec.applyResidual(out.data()) == 0);
        for (unsigned i = 0; i < Frame; ++i) {
            if (frame > 220) postPower += double(out[i]) * out[i];
            if (frame <= 180 || frame > 210) continue;
            postNear += double(previousSpeech[i]) * previousSpeech[i]; postSpeech += double(out[i]) * out[i];
            postCross += double(previousSpeech[i]) * out[i];
        }
        previousSpeech = speech;
    }
    const auto correlation = cross / std::sqrt(near * actual);
    const auto postCorrelation = postCross / std::sqrt(postNear * postSpeech);
    std::printf("Stereo acoustic timeline residual=%.5f double-talk correlation=%.3f\n", residual / echo, correlation);
    REQUIRE(echo > 0 && residual < echo * 0.05 && correlation > 0.7);
    std::printf("Spectral postfilter residual=%.5f double-talk correlation=%.3f\n", postPower / echo, postCorrelation);
    REQUIRE(postPower < echo * 0.05 && postCorrelation > 0.7);

    AudioChunk next;
    next.position = rendered + 12; next.firstUs = start + frameUs(next.position);
    next.frames = 240; next.route = 42; next.gap = true;
    REQUIRE(aec.render(next));
    REQUIRE(aec.process(mic.data(), start + frameUs(rendered - Frame + 12), 0, false, out.data()) == EchoResult::referenceMissing);
    REQUIRE(std::all_of(out.begin(), out.end(), [](int16_t sample) { return !sample; }));
    return 0;
}
