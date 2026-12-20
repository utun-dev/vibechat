/* Синтетический ADC проверяет worker и общее время bypass, включая потерю референса. */
#include "../src/mic_capture_dsp.h"
#include "../src/stream_aec_levels.h"
#include "../src/stream_mic_vad.h"
#include "voice_dsp/mic_processor.h"
#include "debug_config.h"
#include <cstdio>
#include <cstring>

#include <array>
#include <cassert>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <vector>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

using namespace voice_dsp;
using ReferenceSource = MicCaptureDsp::ReferenceSource;

static void checkAecBandResponse() {
    constexpr std::array<std::pair<int, double>, 6> response{{{100, -19.14}, {300, -3.01}, {800, -.18}, {1500, -3.02}, {3000, -18.38}, {4000, -26.09}}};
    for (const auto& test : response) {
        AecBandMeter meter;
        std::optional<AecBandEnergy> level;
        for (unsigned i = 0; i < 20 * AecBandMeter::WindowFrames; ++i) {
            const double x = std::sin(6.283185307179586 * test.first * i / Rate);
            level = meter.push(x, x / 2);
        }
        assert(level && std::abs(10 * std::log10(2 * level->before) - test.second) < .02);
        assert(std::abs(level->after / level->before - .25) < 1e-12);
    }
}

static void checkAecBandAlignment() {
    for (bool postfilter : {false, true}) {
        MicProcessor measured(2), baseline(2);
        MumbleEcho l(2), r(2);
        AecBandMeter expectedMeter;
        MumbleMicFrame micL{}, micR{};
        std::array<int16_t, MumbleFrame> linear{}, cleanL{}, cleanR{};
        std::array<int16_t, 2 * MumbleFrame> pcm{}, previous{}, out{}, bypass{}, ref{};
        std::optional<AecBandEnergy> expected;
        unsigned windows = 0;
        bool different = false;
        for (unsigned block = 0; block < 24; ++block) {
            for (unsigned i = 0; i < MumbleFrame; ++i) {
                const auto tone = int16_t(3000 * std::sin(6.283185307179586 * 800 * i / Rate));
                const auto impulse = block == 4 && i == MumbleFrame - 1 ? 25000 : 0;
                pcm[2 * i] = micL.pcm[i] = tone + impulse;
                pcm[2 * i + 1] = micR.pcm[i] = block < 5 ? -tone : tone / 2;
            }
            std::optional<AecBandEnergy> energy;
            const auto flags = postfilter ? Echo | Noise | Spikes : 0u;
            const auto* render = postfilter ? ref.data() : nullptr;
            const bool ready = measured.push(pcm.data(), render, flags, out.data(), nullptr, &energy);
            assert(ready == baseline.push(pcm.data(), render, flags, bypass.data()) && out == bypass);
            assert(energy.has_value() == expected.has_value());
            if (energy) {
                assert(std::abs(energy->before - expected->before) < 1e-12 && std::abs(energy->after - expected->after) < 1e-12);
                different |= std::abs(energy->before - energy->after) > 1e-8;
                ++windows;
            }
            expected.reset();
            if (postfilter) {
                assert(l.process(micL, render, linear.data(), cleanL.data()) && r.process(micR, render, linear.data(), cleanR.data()));
            }
            if (block) for (unsigned i = 0; i < MumbleFrame; ++i) {
                const int sum = int(previous[2 * i]) + previous[2 * i + 1];
                const int clean = postfilter ? int(cleanL[i]) + cleanR[i] : sum;
                if (const auto e = expectedMeter.push(sum / 65536.0, clean / 65536.0)) expected = e;
            }
            previous = pcm;
        }
        assert(windows == 24 - MicProcessor::delayBlocks && different == postfilter);
        assert(measured.reset());
        std::optional<AecBandEnergy> energy;
        for (unsigned i = 0; i < 6; ++i) {
            measured.push(pcm.data(), nullptr, 0, out.data(), nullptr, &energy);
            assert(energy.has_value() == (i >= MicProcessor::delayBlocks));
        }
    }
    std::puts("AEC band: frequency response, aligned windows, mono downmix and unchanged PCM passed");
}

static void checkStreamAecLevels() {
    StreamAecLevels meter;
    const auto energy = [](double before, double after) { return AecBandEnergy{std::pow(10, before / 10), std::pow(10, after / 10)}; };
    for (unsigned i = 1; i < StreamAecLevels::Blocks; ++i) {
        const auto reading = meter.push(energy(-60, -69));
        assert(reading.deltaDb10 == -90 && !reading.aboveNoiseDb10);
    }
    assert(meter.push(energy(-60, -69)).aboveNoiseDb10 == 0);
    const auto step = meter.push(energy(-42, -39));
    assert(step.deltaDb10 == 30); // Один блок, без ожидания окна входа.
    const double mean = (49 + std::pow(10, 1.8)) / 50;
    assert(step.aboveNoiseDb10 == std::lround(100 * std::log10(mean)));
    for (unsigned i = 1; i < StreamAecLevels::Blocks; ++i) meter.push(energy(-42, -51));
    const auto loud = meter.push(energy(-42, -51));
    assert(loud.aboveNoiseDb10 == 180 && loud.deltaDb10 == -90);
    meter.clearWindow(); // Переход на тот же микрофон в другом режиме.
    for (unsigned i = 1; i < StreamAecLevels::Blocks; ++i) assert(!meter.push(energy(-42, -51)).aboveNoiseDb10);
    assert(meter.push(energy(-42, -51)).aboveNoiseDb10 == 180);
    meter.resetNoiseFloor();
    const auto old = meter.push(energy(-90, -90), false);
    assert(!old.aboveNoiseDb10 && old.deltaDb10 == 0 && !meter.noiseFloorDb());
    for (unsigned i = 1; i < StreamAecLevels::Blocks; ++i) assert(!meter.push(energy(-42, -51)).aboveNoiseDb10);
    assert(meter.push(energy(-42, -51)).aboveNoiseDb10 == 0);
    for (unsigned i = 0; i < StreamAecLevels::Blocks; ++i) meter.push(energy(-68, -77));
    assert(meter.noiseFloorDb() && std::abs(*meter.noiseFloorDb() + 68) < 1e-8);
}

static void checkVadEnvelope() {
    using Mode = StreamGateMode;
    for (int db : {0, StreamMicVad::DefaultDb, StreamMicVad::MaxDb}) {
        StreamMicVad gate;
        const StreamMicVadSettings settings{Mode::Silero, db};
        assert(gate.step({}, false) == 1 && gate.state() == StreamVadState::Off);
        assert(gate.step(settings, true) == 1 && gate.state() == StreamVadState::Speech);
        for (unsigned i = 0; i < StreamMicVad::HoldFrames; ++i) assert(gate.step(settings, false) == 1);
        assert(gate.state() == StreamVadState::Holding);
        double last = 1;
        for (unsigned i = 0; i < StreamMicVad::FadeFrames; ++i) {
            const double next = gate.step(settings, false);
            assert(next <= last); last = next;
            if (db && i + 1 < StreamMicVad::FadeFrames) assert(next > std::pow(10., -db / 20.));
        }
        assert(last == std::pow(10., -db / 20.) && gate.state() == StreamVadState::Reduced);
        for (unsigned i = 0; i < StreamMicVad::RiseFrames; ++i) {
            const double next = gate.step(settings, true);
            assert(next >= last - 1e-10); last = next;
            if (db && i + 1 < StreamMicVad::RiseFrames) assert(next < 1);
        }
        assert(last == 1);
    }
    StreamMicVad gate;
    const StreamMicVadSettings settings{Mode::Silero, 15};
    for (unsigned i = 0; i < 2 * StreamMicVad::HoldFrames; ++i) gate.step(settings, i == 48000 || i == 144000);
    assert(gate.state() == StreamVadState::Holding);
    for (unsigned i = 0; i < 80000; ++i) gate.step(settings, false);
    assert(gate.state() == StreamVadState::Fading);
    const double resumed = gate.step(settings, true);
    assert(resumed > std::pow(10., -15 / 20.) && resumed < 1);
    for (unsigned i = 1; i < StreamMicVad::RiseFrames; ++i) gate.step(settings, true);
    assert(gate.step(settings, std::nullopt) == 1 && gate.state() == StreamVadState::Unavailable);
}

static void checkLevelGate() {
    using Mode = StreamGateMode;
    const auto decision = [](int delta, std::optional<int> above) { return StreamAecLevels::Reading{delta, above}.gateOpen(); };
    assert(!decision(-49, {}));
    assert(decision(-50, 101) == false && decision(-49, 100) == false && decision(-49, 101) == true);
    const double quiet = streamGateGain(12);
    const double halfway = streamGateGain(6);
    for (int openingMs : {20, 40, 60, 80}) {
        StreamMicVad gate;
        StreamMicVadSettings settings{Mode::Levels, 12};
        settings.levelsOpenMs = openingMs; settings.levelsReleaseHoldDs = 0;
        const auto step = [&](bool speech) { return gate.step(settings, speech); };
        for (unsigned i = 0; i < 4800; ++i) {
            const auto gain = step(false);
            assert(i == 4799 ? gain == quiet : gain > quiet);
        }
        double previous = quiet;
        for (int i = 0; i < openingMs * 24; ++i) {
            const auto gain = step(true);
            assert(gain > previous); previous = gain;
        }
        assert(std::abs(previous - halfway) < 1e-7);
        for (unsigned i = 0; i < 2400; ++i) {
            const auto gain = step(false);
            assert(gain < previous); previous = gain;
        }
        assert(gate.state() == StreamVadState::Reduced && previous == quiet);
        for (int i = 0; i < openingMs * 48; ++i) {
            const auto gain = step(true);
            assert(i + 1 == openingMs * 48 ? gain == 1 : gain < 1);
            assert(gain > previous); previous = gain;
        }
        assert(step(false) < 1 && gate.state() == StreamVadState::Fading); // Нулевая выдержка после полного открытия.
    }
}

static void checkLevelsClosingTimes() {
    using Mode = StreamGateMode;
    for (int closeMs = 20; closeMs <= 160; closeMs += 20) {
        StreamMicVad gate;
        StreamMicVadSettings settings{Mode::Levels, 12};
        settings.levelsOpenMs = 20; settings.levelsPartialCloseMs = closeMs;
        for (int i = 0; i < closeMs * 48; ++i) gate.step(settings, false);
        for (int i = 0; i < 20 * 24; ++i) gate.step(settings, true);
        // От середины огибающей до полного приглушения ровно половина выбранного времени, без выдержки.
        const double quiet = streamGateGain(12);
        for (int i = 0; i < closeMs * 24; ++i) {
            const auto gain = gate.step(settings, false);
            assert(gate.levelsFullCloseFrames() == 0);
            if (i + 1 == closeMs * 12) assert(std::abs(gain - streamGateGain(9)) < 1e-7);
            assert(i + 1 == closeMs * 24 ? gain == quiet : gain > quiet);
        }
    }

    constexpr std::pair<int, int> fullClose[] = {{0, 7680}, {1, 7680}, {7, 11200}, {30, 48000}};
    for (const auto& [holdDs, closeFrames] : fullClose) {
        StreamMicVad gate;
        StreamMicVadSettings settings{Mode::Levels, 12};
        settings.levelsReleaseHoldDs = holdDs; settings.levelsPartialCloseMs = 20;
        assert(gate.step(settings, true) == 1);
        for (int i = 0; i < holdDs * 4800; ++i) assert(gate.step(settings, false) == 1 && gate.state() == StreamVadState::Holding);
        for (int i = 0; i < closeFrames; ++i) {
            const auto gain = gate.step(settings, false);
            assert(gate.levelsFullCloseFrames() == unsigned(closeFrames));
            if (i + 1 == closeFrames / 2) assert(std::abs(gain - streamGateGain(6)) < 1e-7); // Середина спада в дБ, не в PCM gain.
            if (i + 1 < closeFrames) assert(gain > streamGateGain(12) && gate.state() == StreamVadState::Fading);
            else assert(gain == streamGateGain(12) && gate.state() == StreamVadState::Reduced);
        }
    }
}

static void checkLevelsReleaseHold() {
    using Mode = StreamGateMode;
    static constexpr int OpeningMs = 20, OpeningFrames = OpeningMs * 48, HoldDs = 7, Hold = HoldDs * 4800;
    StreamMicVad gate;
    const auto step = [&](std::optional<bool> speech, int holdDs = StreamMicVadSettings::DefaultLevelsReleaseHoldDs) {
        StreamMicVadSettings settings{Mode::Levels, 15};
        settings.levelsReleaseHoldDs = holdDs; settings.levelsOpenMs = OpeningMs;
        return gate.step(settings, speech);
    };
    const auto expectHold = [&](int frames, int durationDs = StreamMicVadSettings::DefaultLevelsReleaseHoldDs) {
        for (int i = 0; i < frames; ++i) assert(step(false, durationDs) == 1 && gate.state() == StreamVadState::Holding);
    };
    const auto open = [&] {
        double gain = 0;
        for (int i = 0; i < OpeningFrames; ++i) gain = step(true);
        assert(gain == 1 && gate.state() == StreamVadState::Speech);
    };
    // При старте без речи гейт ещё не заслужил выдержку. Несколько разворотов на середине тоже её не запускают.
    assert(step(false) < 1 && gate.state() == StreamVadState::Fading);
    for (unsigned i = 1; i < 4800; ++i) step(false);
    for (int i = 0; i < OpeningFrames / 2; ++i) step(true);
    for (unsigned i = 0; i < 8; ++i) {
        const auto rising = step(true);
        assert(rising < 1 && step(false) < rising && gate.state() == StreamVadState::Fading);
    }
    open();
    expectHold(Hold);
    assert(step(false) < 1 && gate.state() == StreamVadState::Fading);

    open(); expectHold(Hold - 1);
    assert(step(true) == 1 && gate.state() == StreamVadState::Speech);
    expectHold(Hold); // Новая речь во время выдержки отменяет прежний отсчёт.
    assert(step(false) < 1 && gate.state() == StreamVadState::Fading);

    open();
    expectHold(4800);
    expectHold(Hold, HoldDs + 1);
    assert(step(false, HoldDs + 1) < 1 && gate.state() == StreamVadState::Fading);
    open();
    expectHold(4801);
    const auto fading = step(false, 1);
    assert(fading < 1 && gate.state() == StreamVadState::Fading);
    assert(step(false, HoldDs + 1) < fading); // После начала спада увеличение выдержки не откроет гейт снова.

    open(); expectHold(1);
    assert(step(std::nullopt) == 1 && gate.state() == StreamVadState::Unavailable);
    assert(step(false) < 1 && gate.state() == StreamVadState::Fading);
    open(); expectHold(1);
    assert(gate.step({}, false) == 1 && gate.state() == StreamVadState::Off);
    assert(step(false) < 1 && gate.state() == StreamVadState::Fading);
}

static void checkAdaptiveDelay() {
    using Block = std::array<int16_t, 2 * MumbleFrame>;
    const Block render{};
    Block pcm{}, out{}, dry{};
    for (unsigned flags = 0; flags <= MicPreset; ++flags) {
        MicProcessor dsp(2, MicProcessor::Mode::Adaptive), baseline(2, MicProcessor::Mode::Adaptive);
        const auto delay = unsigned(bool(flags & Noise));
        for (unsigned i = 0; i < 12; ++i) {
            for (unsigned sample = 0; sample < pcm.size(); ++sample) pcm[sample] = int16_t((sample * 107 + i * 819) % 5000 - 2500);
            std::optional<AecBandEnergy> band;
            const auto back = dsp.pushAdaptive(pcm.data(), render.data(), flags, out.data(), nullptr, &band);
            assert(back.has_value() == (i >= delay) && band.has_value() == back.has_value());
            if (back) assert(*back == delay);
            if (!flags) assert(out == pcm && band->before == band->after);
            assert(baseline.pushAdaptive(pcm.data(), render.data(), flags & ~Spikes, dry.data()) == back);
            if (back) assert(out == dry);
        }
    }
    MicProcessor dsp(2, MicProcessor::Mode::Adaptive);
    // Только постфильтр меняет очередь. Переключение полки внутри каждого режима не меняет последовательность.
    const std::array<unsigned, 10> flags{0, Spikes, MicPreset, MicPreset, Noise, MicPreset, Noise, Noise, Spikes, 0};
    const std::array<int, 10> expected{0, 1, -1, 2, 3, 4, 5, 6, 8, 9};
    for (unsigned i = 0; i < flags.size(); ++i) {
        const auto back = dsp.pushAdaptive(pcm.data(), render.data(), flags[i], out.data());
        assert((back ? int(i - *back) : -1) == expected[i]);
    }
}

static void checkHighShelf() {
    using Block = std::array<int16_t, 2 * MumbleFrame>;
    MicProcessor dsp(2, MicProcessor::Mode::Adaptive);
    uint32_t random = 1;
    const auto tone = [](unsigned i, unsigned hz) { return std::sin(6.283185307179586 * i * hz / Rate); };
    Block ref{}, mic{}, out{};
    for (unsigned block = 0; block < 150; ++block) {
        const bool burst = block == 45;
        for (unsigned i = 0; i < MumbleFrame; ++i) {
            random = random * 1664525u + 1013904223u;
            const auto noise = (int(random >> 20) - 2048) * (burst ? 5 : 1) / (burst ? 1 : 32);
            ref[2 * i] = ref[2 * i + 1] = int16_t(noise);
            mic[2 * i] = int16_t(noise);
            mic[2 * i + 1] = int16_t(std::lround(4000 * (tone(i, 400) + tone(i, 16000))));
        }
        MicMetrics metrics;
        const auto back = dsp.pushAdaptive(mic.data(), ref.data(), Spikes, out.data(), &metrics);
        assert(back && !*back);
        if (block < 45 || block == 149) assert(out == mic);
        if (burst) {
            assert(metrics.alignment.locked && metrics.shelfRefDb && *metrics.shelfRefDb > -25 && metrics.shelfCutDb > 20);
            const auto power = [&](unsigned hz) {
                double s = 0, c = 0;
                for (unsigned i = MumbleFrame / 2; i < MumbleFrame; ++i) {
                    s += out[2 * i + 1] * tone(i, hz);
                    c += out[2 * i + 1] * std::cos(6.283185307179586 * i * hz / Rate);
                }
                return std::hypot(s, c) / (MumbleFrame / 4 * 4000);
            };
            assert(power(400) > .98 && power(16000) < .20);
        }
    }
}

static void checkBypass() {
    struct Result { int64_t time; uint64_t route; bool gap; int16_t l, r; bool band; unsigned lost; };
    std::mutex lock;
    std::condition_variable wake;
    std::vector<Result> output;
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    const int64_t origin = std::chrono::duration_cast<std::chrono::microseconds>(now).count() - 150000;
    MicCaptureDsp capture;
    capture.setBandMeterEnabled(true);
    MicCaptureDsp::setStages(0);
    assert(capture.start(2, 1, [&](const AudioCapture::Frame& frame) {
        assert(frame.frames == MumbleFrame && frame.channels == 2);
        {
            std::lock_guard guard(lock);
            output.push_back({frame.timeUs, frame.route, frame.gapBefore, frame.pcm[0], frame.pcm[1], frame.aecBand.has_value(), frame.lostBefore});
        }
        wake.notify_one();
    }));
    auto push = [&](unsigned i, uint64_t route, bool gap = false) {
        std::array<int16_t, 2 * MumbleFrame> pcm;
        for (unsigned j = 0; j < MumbleFrame; ++j) {
            pcm[2 * j] = int16_t(300 + i); pcm[2 * j + 1] = int16_t(-900 - int(i));
        }
        capture.capture({pcm.data(), 91, 2, origin + frameUs(i * MumbleFrame), route, true, false, gap});
        capture.capture({pcm.data() + 182, MumbleFrame - 91, 2, origin + frameUs(i * MumbleFrame + 91), route, true, false, false});
    };
    auto waitFor = [&](unsigned count) {
        std::unique_lock guard(lock);
        if (!wake.wait_for(guard, std::chrono::seconds(2), [&] { return output.size() >= count; }) || output.size() != count) {
            std::fprintf(stderr, "expected=%u actual=%zu\n", count, output.size());
            for (const auto& frame : output)
                std::fprintf(stderr, "ts=%lld route=%llu gap=%d pcm=%d/%d\n",
                             (long long)(frame.time - origin), (unsigned long long)frame.route, frame.gap, frame.l, frame.r);
            assert(false);
        }
    };
    for (unsigned i = 0; i < 6; ++i) push(i, 1);
    waitFor(6);
    // Включены AEC и полка, устройство остановило ref. PCM и PTS всё равно выходят без пропусков.
    capture.setReferenceExpected(true);
    MicCaptureDsp::setStages(Echo | Spikes);
    const std::array<int16_t, 2 * MumbleFrame> silence{};
    capture.reference(silence.data(), MumbleFrame, origin, 7, AudioReferenceGap::None, ReferenceSource::System);
    for (unsigned i = 6; i < 12; ++i) push(i, 1);
    waitFor(12);
    for (unsigned i = 12; i < 18; ++i) push(i, 2, i == 12);
    waitFor(18);
    MicCaptureDsp::setStages(0);
    push(18, 2); push(19, 2);
    waitFor(20);
    capture.stop();
    for (unsigned i = 0; i < output.size(); ++i) {
        assert(output[i].route == (i < 12 ? 1u : 2u));
        assert(output[i].gap == (i == 12));
        assert(!output[i].lost);
        assert(output[i].time == origin + frameUs(i * MumbleFrame));
        assert(output[i].band); // Оценка в каждом 10-мс блоке, в том числе после разрыва.
        assert(output[i].l == 300 + int(i) && output[i].r == -900 - int(i));
    }
}

/* Модель живого лога: monitor 480/10 мс, ADC 1200/46 мс. Порядок событий зависит
 * от времени доставки, склейка референса — только от времени исходных сэмплов. */
enum class MonitorTiming { OnTime, BiasedStamp, LateDelivery };

// Все значения записывает worker, читаем после stop()/join.
static uint64_t timingReports, timingPairs, timingWaitBlocks, timingWaitMaxUs;
static unsigned retainedUnderruns, changedRoutes, reanchoredClocks, missingPairsResets, badUnderrunTimes;
static void captureTimingLog(int, const char*, const char* message) {
    if (!std::strstr(message, "reference timing session=2 ")) return;
    unsigned long long pairs = 0, waits = 0, maxUs = 0;
    const auto* paired = std::strstr(message, "pairs=");
    const auto* waiting = std::strstr(message, "ref_wait_blocks=");
    const auto* peak = std::strstr(message, "ref_wait_max_us=");
    if (!paired || !waiting || !peak || std::sscanf(paired, "pairs=%llu", &pairs) != 1 ||
        std::sscanf(waiting, "ref_wait_blocks=%llu", &waits) != 1 || std::sscanf(peak, "ref_wait_max_us=%llu", &maxUs) != 1) return;
    ++timingReports; timingPairs += pairs; timingWaitBlocks += waits; timingWaitMaxUs = std::max(timingWaitMaxUs, uint64_t(maxUs));
}

static void recoveryLog(int level, const char* category, const char* message) {
    captureTimingLog(level, category, message);
    if (std::strstr(message, "underrun filter=retain")) ++retainedUnderruns;
    if (std::strstr(message, "filter=reset") && std::strstr(message, "route_changed=1")) ++changedRoutes;
    if (std::strstr(message, "reason=clock_reanchor filter=reset")) ++reanchoredClocks;
    if (std::strstr(message, "reason=missing_pairs blocks=4")) ++missingPairsResets;
    if (std::strstr(message, "underrun filter=reset") &&
        (std::strstr(message, "delta_us=35000 ") || std::strstr(message, "delta_us=-1000 "))) ++badUnderrunTimes;
}

/* Выход опережает ADC на блок. В середине кванта ЦАП пропадает 1 мс.
 * Завершённые пары перед разрывом доступны, блок поперёк границы не интерполируется. */
static void checkOutputUnderruns(AudioReferenceGap underrun) {
    constexpr unsigned blocks = 500;
    auto gapAt = [](unsigned b) { return b == 340 || b == 370 || b == 373 || b == 376 || (b >= 410 && b <= 413); };
    std::vector<int16_t> ref((blocks + 1) * MumbleFrame * 2), mic(blocks * MumbleFrame);
    uint32_t random = 17;
    for (unsigned i = 0; i < ref.size(); ++i) {
        random = random * 1664525u + 1013904223u;
        const auto offset = i / 2 % MumbleFrame;
        const auto frame = i / 2;
        const bool longHole = frame >= 300 * MumbleFrame + 240 && frame < 303 * MumbleFrame + 144;
        ref[i] = longHole || (gapAt(frame / MumbleFrame) && offset >= 240 && offset < 288) ? 0 : int(random >> 19) - 4096;
    }
    for (unsigned i = 168; i < mic.size(); ++i) mic[i] = ref[2 * (i - 72)] / 2 + ref[2 * (i - 168) + 1] / 3;
    const auto origin = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    MicCaptureDsp capture;
    MicCaptureDsp::setStages(Echo); capture.setExclusiveReference(true); capture.setReferenceExpected(true);
    timingReports = timingPairs = timingWaitBlocks = timingWaitMaxUs = 0;
    retainedUnderruns = changedRoutes = reanchoredClocks = missingPairsResets = badUnderrunTimes = 0;
    debug_set_category_level(DEBUG_CATEGORY_AEC, DEBUG_LEVEL_DEBUG); debug_set_log_hook(recoveryLog);
    std::array<double, blocks> input{}, output{};
    std::mutex lock;
    std::condition_variable wake;
    unsigned received = 0, rendered = 0;
    assert(capture.start(1, 2, [&](const AudioCapture::Frame& frame) {
        std::lock_guard guard(lock);
        assert(received < blocks && frame.pcm && !frame.missing && !frame.gapBefore && frame.frames == MumbleFrame);
        assert(frame.timeUs == origin + 10000LL * received);
        for (unsigned i = 0; i < MumbleFrame; ++i) {
            const double dry = mic[received * MumbleFrame + i], wet = frame.pcm[i];
            input[received] += dry * dry; output[received] += wet * wet;
        }
        ++received; wake.notify_one();
    }));
    for (unsigned b = 0; b < blocks; ++b) {
        while (rendered <= b + 1) {
            const auto time = origin + 10000LL * rendered;
            const auto* pcm = ref.data() + 2 * MumbleFrame * rendered;
            const uint64_t route = rendered < 440 ? 7 : 8;
            if (rendered >= 465 && rendered < 468) { ++rendered; continue; }
            if (rendered == 300) {
                capture.reference(pcm, 240, time, route, AudioReferenceGap::None, ReferenceSource::Direct);
            } else if (rendered == 301 || rendered == 302) {
                ++rendered; continue;
            } else if (rendered == 303) {
                capture.reference(pcm + 288, 48, time + 3000, route, underrun, ReferenceSource::Direct);
                capture.reference(pcm + 404, MumbleFrame - 202, time + 4208, route, underrun, ReferenceSource::Direct);
            } else if (rendered == 468) {
                capture.reference(pcm + 480, MumbleFrame - 240, time + 5000, route, underrun, ReferenceSource::Direct);
            } else if (rendered == 485) {
                capture.reference(pcm, MumbleFrame, time - 1000, route, underrun, ReferenceSource::Direct);
            } else if (rendered == 431 && underrun == AudioReferenceGap::AlsaUnderrun) {
                capture.reference(pcm, MumbleFrame, time - 450, route, underrun, ReferenceSource::Direct);
            } else if (gapAt(rendered)) {
                capture.reference(pcm, 240, time, route, AudioReferenceGap::None, ReferenceSource::Direct);
                capture.reference(pcm + 2 * 288, MumbleFrame - 288, time + 6000, route, underrun, ReferenceSource::Direct);
            } else {
                const auto boundary = rendered == 440 ? underrun :
                                      rendered == 450 ? AudioReferenceGap::ClockReanchor : AudioReferenceGap::None;
                capture.reference(pcm, MumbleFrame, time, route, boundary, ReferenceSource::Direct);
            }
            ++rendered;
        }
        capture.capture({mic.data() + b * MumbleFrame, MumbleFrame, 1, origin + 10000LL * b, 1, true, false, false});
        std::unique_lock guard(lock);
        assert(wake.wait_for(guard, std::chrono::seconds(1), [&] { return received == b + 1; }));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1030));
    capture.stop(); debug_set_log_hook(nullptr); debug_set_category_level(DEBUG_CATEGORY_AEC, DEBUG_LEVEL_WARN);
    // Восемь коротких дыр, четыре блока вокруг длинной, ещё три пары теряются на жёстких границах.
    std::fprintf(stderr, "%s pairs=%llu waits=%llu retained=%u route_changes=%u reanchors=%u missing_resets=%u bad_times=%u\n",
        audioReferenceGapName(underrun), (unsigned long long)timingPairs, (unsigned long long)timingWaitBlocks,
        retainedUnderruns, changedRoutes, reanchoredClocks, missingPairsResets, badUnderrunTimes);
    assert(timingPairs == blocks - 19 - (underrun == AudioReferenceGap::AlsaUnderrun) && !timingWaitBlocks && !timingWaitMaxUs);
    assert(retainedUnderruns == 10 + (underrun == AudioReferenceGap::AlsaUnderrun));
    assert(changedRoutes == 1 && reanchoredClocks == 1 && missingPairsResets == 1 && badUnderrunTimes == 2);
    for (const unsigned start : {304u, 341u, 377u}) {
        double dry = 0, wet = 0;
        for (unsigned b = start; b < start + 10; ++b) { dry += input[b]; wet += output[b]; }
        const auto cut = 10 * std::log10(dry / wet);
        std::printf("%s after %s: first paired 100 ms %.1f dB, ref_wait_blocks=%llu\n",
                    audioReferenceGapName(underrun), start == 304 ? "28ms gap" : start == 341 ? "single gap" : "burst",
                    cut, (unsigned long long)timingWaitBlocks);
        assert(cut > 10.);
    }
}

static void checkAdcUnderrun() {
    constexpr unsigned blocks = 335, lost = 48;
    std::vector<int16_t> ref((blocks + 3) * MumbleFrame * 2), mic(ref.size() / 2);
    uint32_t random = 37;
    for (auto& sample : ref) { random = random * 1664525u + 1013904223u; sample = int(random >> 19) - 4096; }
    for (unsigned i = 168; i < mic.size(); ++i) mic[i] = ref[2 * (i - 72)] / 2 + ref[2 * (i - 168) + 1] / 3;
    const auto t = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    MicCaptureDsp capture;
    MicCaptureDsp::setStages(Echo); capture.setExclusiveReference(true); capture.setReferenceExpected(true);
    unsigned received = 0;
    std::mutex lock;
    std::condition_variable wake;
    double dry = 0, wet = 0;
    const auto at = [](unsigned block) { return block * MumbleFrame + (block >= 300 ? lost : 0); };
    assert(capture.start(1, 21, [&](const AudioCapture::Frame& f) {
        std::lock_guard guard(lock);
        assert(f.timeUs == t + int64_t(at(received)) * 1000 / 48 && f.gapBefore == (received == 300));
        if (received >= 300 && received < 310) for (unsigned i = 0; i < MumbleFrame; ++i) {
            dry += double(mic[at(received) + i]) * mic[at(received) + i]; wet += double(f.pcm[i]) * f.pcm[i];
        }
        ++received; wake.notify_one();
    }));
    unsigned rendered = 0;
    for (unsigned b = 0; b < blocks; ++b) {
        while (rendered <= b + 1) {
            capture.reference(ref.data() + 2 * rendered * MumbleFrame, MumbleFrame, t + 10000LL * rendered, 7,
                              AudioReferenceGap::None, ReferenceSource::Direct);
            ++rendered;
        }
        capture.capture({mic.data() + at(b), MumbleFrame, 1, t + int64_t(at(b)) * 1000 / 48, 1, true, false, b == 300, b == 300 ? lost : 0});
        std::unique_lock guard(lock);
        assert(wake.wait_for(guard, std::chrono::seconds(1), [&] { return received == b + 1; }));
    }
    capture.stop();
    const double cut = 10 * std::log10(dry / wet);
    std::printf("ADC loss 48 frames: first 100 ms %.1f dB\n", cut);
    assert(cut > 10.);
}

/* Неполная порция годится для пары. Следующий блок не ждёт в монопольном режиме или с одной полкой. */
static void checkReferenceFragments() {
    MicCaptureDsp capture;
    MicCaptureDsp::setStages(Echo);
    capture.setExclusiveReference(true); capture.setReferenceExpected(true);
    timingReports = timingPairs = timingWaitBlocks = timingWaitMaxUs = 0;
    debug_set_category_level(DEBUG_CATEGORY_AEC, DEBUG_LEVEL_DEBUG);
    debug_set_log_hook(captureTimingLog);
    std::mutex lock;
    std::condition_variable wake;
    unsigned delivered = 0;
    assert(capture.start(1, 2, [&](const AudioCapture::Frame& frame) {
        assert(frame.pcm && frame.frames == MumbleFrame);
        { std::lock_guard guard(lock); ++delivered; }
        wake.notify_one();
    }));
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    const auto t = std::chrono::duration_cast<std::chrono::microseconds>(now).count();
    std::array<int16_t, 2 * MumbleFrame> pcm{};
    const auto send = [&](ReferenceSource source, int64_t first, uint64_t route, unsigned expected) {
        capture.reference(pcm.data(), MumbleFrame, first, route, AudioReferenceGap::Discontinuity, source);
        capture.reference(pcm.data(), MumbleFrame / 2, first + 10000, route, AudioReferenceGap::None, source);
        capture.capture({pcm.data(), MumbleFrame, 1, first + 5000, route + 1, true, false, false});
        capture.capture({pcm.data(), MumbleFrame, 1, first + 15000, route + 1, true, false, false});
        std::unique_lock guard(lock);
        assert(wake.wait_for(guard, std::chrono::seconds(1), [&] { return delivered == expected; }));
    };
    send(ReferenceSource::Direct, t, 3, 2);
    MicCaptureDsp::setStages(Spikes);
    capture.setExclusiveReference(false);
    send(ReferenceSource::System, t + 50000, 5, 4);
    std::this_thread::sleep_for(std::chrono::milliseconds(1030));
    capture.stop();
    debug_set_log_hook(nullptr); debug_set_category_level(DEBUG_CATEGORY_AEC, DEBUG_LEVEL_WARN);
    assert(timingReports && timingPairs == 2 && !timingWaitBlocks && !timingWaitMaxUs);
    std::printf("reference fragments (exclusive AEC, shared shelf): pairs=%llu ref_wait_blocks=%llu ref_wait_max_us=%llu\n",
                (unsigned long long)timingPairs, (unsigned long long)timingWaitBlocks, (unsigned long long)timingWaitMaxUs);
}

static double checkDelayedCapture(bool echo, ReferenceSource source, bool faults = false, MonitorTiming timing = MonitorTiming::OnTime,
                                  bool mixedRoute = false, bool earlyMonitorAnchor = false) {
    const bool realTime = timing == MonitorTiming::LateDelivery, lateMonitor = timing != MonitorTiming::OnTime;
    const unsigned micChunk = realTime ? MumbleFrame : 1200;
    constexpr unsigned refChunk = MumbleFrame, history = 1920;
    const unsigned warmup = faults || mixedRoute ? 288000 : 144000, total = warmup + 96000;
    std::vector<int16_t> ref((total + history + 2 * refChunk) * 2), mic(total);
    uint32_t random = 0x7abcd;
    for (auto& sample : ref) {
        random = random * 1664525u + 1013904223u;
        sample = int16_t(int(random >> 19) - 4096);
    }
    const unsigned leftLag = lateMonitor ? 144 : 480, rightLag = lateMonitor ? 240 : 720;
    for (unsigned i = 0; i < mic.size(); ++i)
        mic[i] = ref[2 * (history + i - leftLag)] / 2 + ref[2 * (history + i - rightLag) + 1] / 3;

    const auto start = std::chrono::steady_clock::now() + (realTime ? std::chrono::milliseconds(50) : std::chrono::milliseconds(0));
    const int64_t origin = std::chrono::duration_cast<std::chrono::microseconds>(start.time_since_epoch()).count();
    const bool checkTiming = echo && (realTime || (!faults && !mixedRoute && source == ReferenceSource::System && !lateMonitor));
    if (checkTiming) {
        timingReports = timingPairs = timingWaitBlocks = timingWaitMaxUs = 0;
        debug_set_category_level(DEBUG_CATEGORY_AEC, DEBUG_LEVEL_DEBUG);
        debug_set_log_hook(captureTimingLog);
    }
#ifdef _WIN32
    // Обычный sleep может квантоваться по 15,6 мс. Это больше запаса в тесте доставки на 26-й мс.
    constexpr DWORD HighResolutionTimer = 0x00000002;
    HANDLE timer = realTime ? CreateWaitableTimerExW(nullptr, nullptr, HighResolutionTimer, TIMER_ALL_ACCESS) : nullptr;
    assert(!realTime || timer);
#endif
    const auto sleepTo = [&](int64_t offset) {
        if (!realTime) return;
        const auto deadline = start + std::chrono::microseconds(offset);
#ifdef _WIN32
        const auto left = std::chrono::duration_cast<std::chrono::microseconds>(deadline - std::chrono::steady_clock::now()).count();
        if (left > 0) {
            LARGE_INTEGER due; due.QuadPart = -left * 10;
            assert(SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE));
            assert(WaitForSingleObject(timer, INFINITE) == WAIT_OBJECT_0);
        }
#else
        std::this_thread::sleep_until(deadline);
#endif
    };
    unsigned sent = 0, rendered = 0, received = 0;
    double outputPower = 0;
    std::mutex lock;
    std::condition_variable wake;
    MicCaptureDsp capture;
    MicCaptureDsp::setStages(echo ? unsigned(Echo) : 0u);
    capture.setReferenceExpected(true);
    if (source == ReferenceSource::PulseMonitor) capture.setSharedPulseCaptureRoute(1);
    assert(capture.start(1, 2, [&](const AudioCapture::Frame& frame) {
        std::lock_guard guard(lock);
        assert(frame.pcm && frame.frames == MumbleFrame && frame.channels == 1 && !frame.missing && !frame.gapBefore);
        assert(frame.timeUs == origin + frameUs(received));
        for (unsigned i = 0; i < frame.frames; ++i) {
            if (!echo) assert(frame.pcm[i] == mic[received + i]);
            if (received + i >= warmup) outputPower += double(frame.pcm[i]) * frame.pcm[i];
        }
        received += frame.frames; wake.notify_one();
    }));
    while (sent < total) {
        const auto captureAt = frameUs(sent) + (realTime ? 10000 : 46000);
        auto renderAt = [&] { return frameUs(int64_t(rendered) - history) + (realTime ? 26000 : 10000); };
        while (renderAt() <= captureAt) {
            sleepTo(renderAt());
            const bool switched = faults && rendered >= 96000;
            const auto* pcm = faults && rendered == 48000 ? nullptr : ref.data() + 2 * rendered;
            // Снимки задержки постепенно уезжают и возвращаются, сам PCM идёт без разрывов.
            const auto bias = realTime ? 8700 : lateMonitor ? 8000 + (rendered / refChunk % 100) * 30 : 0;
            const auto earlyStamp = earlyMonitorAnchor && rendered < 4 * refChunk ? 16000 : 0;
            const auto time = origin + frameUs(int64_t(rendered) - history) + bias - earlyStamp;
            const auto renderSource = switched ? ReferenceSource::Direct : mixedRoute && rendered < 96000 ? ReferenceSource::App : source;
            const auto gap = switched && rendered == 96000 ? AudioReferenceGap::Discontinuity : AudioReferenceGap::None;
            capture.reference(pcm, refChunk, time, switched ? 8 : 7, gap, renderSource, true);
            rendered += refChunk;
        }
        const bool badClock = faults && sent == 120000;
        const auto timestamp = origin + frameUs(sent);
        const auto estimate = mixedRoute ? timestamp : 0;
        sleepTo(captureAt);
        capture.capture({mic.data() + sent, micChunk, 1, timestamp, 1, !badClock && !mixedRoute, false, false, 0, estimate, badClock});
        sent += micChunk;
        if (realTime) continue; // Пары завершаются после следующих callbacks, а не до очередного ADC.
        const unsigned wanted = sent / MumbleFrame * MumbleFrame;
        std::unique_lock guard(lock);
        assert(wake.wait_for(guard, std::chrono::seconds(2), [&] { return received == wanted; }));
    }
    if (realTime) {
        std::unique_lock guard(lock);
        assert(wake.wait_for(guard, std::chrono::seconds(2), [&] { return received == total; }));
    }
#ifdef _WIN32
    if (timer) CloseHandle(timer);
#endif
    if (checkTiming && !realTime) std::this_thread::sleep_until(start + std::chrono::milliseconds(1050));
    capture.stop();
    if (checkTiming) {
        debug_set_log_hook(nullptr); debug_set_category_level(DEBUG_CATEGORY_AEC, DEBUG_LEVEL_WARN);
        std::printf("reference timing: pairs=%llu ref_wait_blocks=%llu ref_wait_max_us=%llu%s\n",
                    (unsigned long long)timingPairs, (unsigned long long)timingWaitBlocks, (unsigned long long)timingWaitMaxUs,
                    realTime ? " (late callback)" : "");
        assert(timingReports && timingPairs);
        if (realTime) assert(timingWaitBlocks && timingWaitMaxUs);
        else assert(!timingWaitBlocks && !timingWaitMaxUs);
    }
    return outputPower;
}

static unsigned resumed;
static void switchLog(int, const char*, const char* message) {
    if (std::strstr(message, "AEC resumed")) ++resumed;
    if (std::strstr(message, "filter=") || std::strstr(message, "pulse clock") || std::strstr(message, "missing_pairs"))
        std::fprintf(stderr, "%s\n", message);
}

// Физический путь эха неизменен. Опережение записи в DAC, запаздывание callback
// микрофона и начало новой шкалы monitor меняются независимо от времени самих сэмплов.
static void checkLatencySwitch(bool pulse) {
    using Change = MicCaptureDsp::ReferenceChange;
    constexpr unsigned blocks = 480;
    const auto name = pulse ? "ALSA/Pulse" : "WaveRT/WASAPI";
    std::vector<int16_t> ref((blocks + 4) * MumbleFrame * 2), mic(ref.size() / 2);
    uint32_t random = 17;
    for (auto& sample : ref) { random = random * 1664525u + 1013904223u; sample = int(random >> 19) - 4096; }
    for (unsigned i = 168; i < mic.size(); ++i) mic[i] = ref[2 * (i - 72)] / 2 + ref[2 * (i - 168) + 1] / 3;
    constexpr int64_t origin = 10000000;
    auto pause = [&](unsigned b) { return !pulse && b >= 440 ? 50000 : 0; };
    auto adc = [&](unsigned b) { return origin + frameUs(b * MumbleFrame) + pause(b); };
    auto delivery = [&](unsigned b) { return adc(b) + (b < 325 || b >= 420 ? 3000 : b < 380 ? 30000 : 60000); };
    std::mutex lock;
    std::condition_variable wake;
    unsigned received = 0, rendered = 0;
    std::array<double, blocks> dry{}, wet{};
    auto consume = [&](const AudioCapture::Frame& f) {
        std::lock_guard guard(lock);
        const auto b = received++;
        assert(b < blocks && f.pcm && f.frames == MumbleFrame);
        assert(f.timeUs == delivery(b) && f.captureEstimateUs == adc(b));
        for (unsigned i = 0; i < MumbleFrame; ++i) {
            const auto x = mic[b * MumbleFrame + i];
            // Опоры нет 200 мс, микрофон продолжает работать. Не подмешивать хвост прошлого выхода.
            if (b >= 325 && b < 345) assert(f.pcm[i] == x);
            dry[b] += double(x) * x; wet[b] += double(f.pcm[i]) * f.pcm[i];
        }
        wake.notify_one();
    };
    MicCaptureDsp capture;
    resumed = 0;
    debug_set_log_hook(switchLog);
    MicCaptureDsp::setStages(Echo);
    capture.setExclusiveReference(true);
    capture.setReferenceExpected(true);
    assert(capture.start(1, 23, consume));
    for (unsigned b = 0; b < blocks; ++b) {
        const bool shared = b >= 325 && b < 420;
        const auto source = !shared ? ReferenceSource::Direct : pulse ? ReferenceSource::PulseMonitor : ReferenceSource::System;
        const uint64_t inputRoute = b < 380 || b >= 420 ? 1 : 2;
        const uint64_t route = !shared ? 7 : pulse ? 8 : 0; // У WASAPI loopback нет ключа Pulse.
        if (b == 325) {
            capture.setExclusiveReference(true, Change::Pause);
            // Последний вызов закрываемого драйвера с формально подходящим временем.
            capture.reference(ref.data(), MumbleFrame, adc(b), 7, AudioReferenceGap::None, ReferenceSource::Direct);
            rendered = b * MumbleFrame;
        }
        if (b == 335 || b == 380 || b == 420 || b == 460) {
            if (b == 380 || b == 420) {
                capture.stop(true); // Автоматическое увеличение периода, затем ручная смена обоих backend.
                assert(capture.start(1, 23, consume));
            }
            capture.setExclusiveReference(!shared, b == 460 ? Change::NewDevice : Change::SameDevice);
            capture.setSharedPulseCaptureRoute(pulse && shared ? inputRoute : 0);
            rendered = b * MumbleFrame;
        }
        const bool periodChanged = !pulse && b == 440;
        if (periodChanged) rendered = b * MumbleFrame;
        if (b >= 325 && b < 345) {
            if (b == 335) capture.reference(nullptr, MumbleFrame, adc(b), route, AudioReferenceGap::Discontinuity, source);
            rendered += MumbleFrame;
        } else {
            // Рост запаса на один квант без разрыва DAC не сдвигает физическое эхо.
            const unsigned lead = shared ? 960 : pulse ? (b < 300 ? 120 : 150) : (b < 300 ? 144 : 192);
            const auto end = (b + 1) * MumbleFrame + lead;
            while (rendered < end) {
                const auto n = std::min(240u, end - rendered);
                const bool first = (b == 345 || b == 380 || b == 420 || b == 460 || periodChanged) && rendered == b * MumbleFrame;
                const auto gap = !first ? AudioReferenceGap::None : periodChanged ? AudioReferenceGap::PeriodChange :
                                 shared ? AudioReferenceGap::Discontinuity : AudioReferenceGap::Start;
                const int bias = shared && pulse ? 12000 - (rendered < 347 * MumbleFrame ? 16000 : 0) : 0;
                capture.reference(ref.data() + 2 * rendered, n, origin + frameUs(rendered) + bias + pause(b), route, gap, source, true);
                rendered += n;
            }
        }
        capture.capture({mic.data() + b * MumbleFrame, MumbleFrame, 1, delivery(b), inputRoute,
                         true, false, b == 366 || b == 380 || b == 420 || periodChanged, periodChanged ? 2400u : 0u, adc(b)}, periodChanged);
        std::unique_lock guard(lock);
        assert(wake.wait_for(guard, std::chrono::seconds(2), [&] { return received == b + 1; }));
    }
    capture.stop();
    debug_set_log_hook(nullptr);
    assert(resumed == (pulse ? 3u : 4u));
    auto cut = [&](unsigned b, const char* phase) {
        double input = 0, output = 0;
        for (unsigned j = b; j < b + 10; ++j) { input += dry[j]; output += wet[j]; }
        const double db = 10 * std::log10(input / output);
        std::fprintf(stderr, "%s %s first 100 ms %.1f dB\n", name, phase, db);
        return db;
    };
    assert(cut(290, "baseline") > 10.);
    assert(cut(300, "larger DMA reserve") > 10.);
    assert(cut(pulse ? 354 : 345, "system after pause") > 10.);
    assert(cut(366, "capture overrun before resize") > 10.);
    assert(cut(pulse ? 392 : 380, "reopened, longer callback delay") > 10.);
    assert(cut(420, "back to direct") > 10.);
    if (!pulse) assert(cut(440, "driver period change with 50 ms pause") > 10.);
    assert(cut(460, "different device") < 5.);
}

int main(int argc, char** argv) {
    debug_set_category_level(DEBUG_CATEGORY_AEC, DEBUG_LEVEL_WARN);
    if (argc == 2 && std::strcmp(argv[1], "--latency-switch") == 0) {
        debug_set_category_level(DEBUG_CATEGORY_AEC, DEBUG_LEVEL_INFO);
        checkLatencySwitch(false); checkLatencySwitch(true); return 0;
    }
    if (argc == 2 && std::strcmp(argv[1], "--wavert-underrun") == 0) {
        checkOutputUnderruns(AudioReferenceGap::WaveRtUnderrun); checkAdcUnderrun(); return 0;
    }
    checkAecBandResponse(); checkAecBandAlignment(); checkStreamAecLevels(); checkLevelGate(); checkAdaptiveDelay(); checkHighShelf(); checkBypass();
    if (argc == 2 && std::strcmp(argv[1], "--band-only") == 0) return 0;
    checkVadEnvelope(); checkLevelsReleaseHold(); checkLevelsClosingTimes();
    checkReferenceFragments();
    checkOutputUnderruns(AudioReferenceGap::AlsaUnderrun);
    const double bypass = checkDelayedCapture(false, ReferenceSource::System);
    for (auto source : {ReferenceSource::System, ReferenceSource::Direct}) {
        const auto aec = checkDelayedCapture(true, source);
        std::printf("delayed capture 25/10 ms source=%d: suppression %.1f dB\n", int(source), 10 * std::log10(bypass / aec));
        assert(bypass > 0 && aec < bypass * 0.1);
    }
    const auto recovered = checkDelayedCapture(true, ReferenceSource::System, true);
    std::printf("delayed capture after reference loss, route change and invalid QPC: suppression %.1f dB\n", 10 * std::log10(bypass / recovered));
    assert(recovered < bypass * 0.1);
    const auto lateBypass = checkDelayedCapture(false, ReferenceSource::PulseMonitor, false, MonitorTiming::BiasedStamp);
    const auto uncorrected = checkDelayedCapture(true, ReferenceSource::System, false, MonitorTiming::BiasedStamp);
    const auto causal = checkDelayedCapture(true, ReferenceSource::PulseMonitor, false, MonitorTiming::BiasedStamp);
    std::printf("late Pulse monitor: timestamp alignment %.1f dB, causal reference %.1f dB\n",
                10 * std::log10(lateBypass / uncorrected), 10 * std::log10(lateBypass / causal));
    assert(uncorrected > lateBypass * 0.5 && causal < lateBypass * 0.1);
    const auto anchored = checkDelayedCapture(true, ReferenceSource::PulseMonitor, false, MonitorTiming::BiasedStamp, false, true);
    std::printf("Pulse monitor first stamps 16 ms early: suppression %.1f dB after anchoring\n", 10 * std::log10(lateBypass / anchored));
    assert(anchored < lateBypass * 0.1);
    const auto mixedBypass = checkDelayedCapture(false, ReferenceSource::PulseMonitor, false, MonitorTiming::BiasedStamp, true);
    const auto mixed = checkDelayedCapture(true, ReferenceSource::PulseMonitor, false, MonitorTiming::BiasedStamp, true);
    std::printf("direct capture, app fallback to Pulse monitor: %.1f dB\n", 10 * std::log10(mixedBypass / mixed));
    assert(mixed < mixedBypass * 0.1);
    // Быстрый ADC: при старом таймауте не хватает ещё 3,3 мс PCM. Нужный блок приходит через 26 мс, после старого дедлайна.
    const auto lateDelivery = checkDelayedCapture(true, ReferenceSource::PulseMonitor, false, MonitorTiming::LateDelivery);
    std::printf("Pulse monitor delivery after 26 ms: suppression %.1f dB\n", 10 * std::log10(lateBypass / lateDelivery));
    std::fflush(stdout);
    assert(lateDelivery < lateBypass * 0.1);
    MicCaptureDsp::setStages(MicPreset);
}
