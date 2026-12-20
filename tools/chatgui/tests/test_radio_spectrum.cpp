/* Синтетический PCM с известной частотой. Проверяем FFT без устройств, GUI и зависимости от хода системных часов. */
#include "../src/radio_spectrum.h"
#include "debug_config.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <numbers>

#define REQUIRE(x) do { if (!(x)) { fprintf(stderr, "radio spectrum:%d %s\n", __LINE__, #x); abort(); } } while (0)

static float peak(const RadioSpectrum::Levels& levels) {
    return *std::max_element(levels.begin(), levels.end());
}

int main() {
    debug_config_init(); debug_set_level(DEBUG_LEVEL_DEBUG);
    using Spectrum = RadioSpectrum;
    static_assert(Spectrum::Window * 3 == Spectrum::Hop * 10);
    Spectrum spectrum;
    int64_t frame = 0;
    auto now = [&] { return 1000000 + frame * 1000000 / Spectrum::Rate; };
    auto feed = [&](int frames, int channels, bool tx, int chunk, auto sample) {
        while (frames) {
            std::array<int16_t, 1920> pcm{};
            const int count = std::min(frames, chunk);
            for (int i = 0; i < count; ++i) {
                const double phase = 2 * std::numbers::pi * (frame + i) / Spectrum::Rate;
                for (int ch = 0; ch < channels; ++ch) pcm[i * channels + ch] = int16_t(sample(phase, ch));
            }
            frame += count; frames -= count;
            spectrum.push(tx, pcm.data(), count, channels, now());
            spectrum.updateLevels(now());
        }
        return spectrum.updateLevels(now());
    };
    auto tone = [&](int hz, int frames, int channels = 1, bool tx = false, int chunk = 960) {
        return feed(frames, channels, tx, chunk, [hz](double phase, int ch) {
            return (ch ? -12000 : 12000) * std::sin(hz * phase); // Противофаза не должна убивать спектр.
        });
    };
    REQUIRE(!spectrum.accepts(false));
    spectrum.watch(true); spectrum.watch(true); spectrum.watch(false);
    REQUIRE(spectrum.accepts(false) && !spectrum.accepts(true));
    REQUIRE(peak(tone(1000, Spectrum::Window - 1)) == 0 && spectrum.windows() == 0);
    const auto first = peak(tone(1000, 1));
    REQUIRE(first > .3f && first < 1.f && spectrum.windows() == 1);
    tone(1000, Spectrum::Hop - 1); REQUIRE(spectrum.windows() == 1);
    REQUIRE(peak(tone(1000, 1)) > first && spectrum.windows() == 2);
    const auto steady = tone(1000, Spectrum::Hop * 20, 1, false, 137);
    REQUIRE(spectrum.windows() == 22 && peak(steady) > .85f);
    const auto fall = peak(tone(0, Spectrum::Window));
    REQUIRE(fall < peak(steady) && fall > .45f);
    REQUIRE(peak(tone(0, Spectrum::Rate)) < .01f);
    puts("radio spectrum: exact 30% hop across split PCM, attack and release PASS");

    // Гул ниже шкалы не должен поднимать первый столбик и управлять общим усилением.
    auto measure = [&](auto sample, int channels = 1) {
        spectrum.reset();
        return feed(Spectrum::Rate / 2, channels, false, 960, sample);
    };
    for (int hz : {0, 40, 50, 60, 65, 75}) {
        for (int amp : {300, 12000}) {
            const auto v = measure([=](double phase, int) { return 8000 + amp * std::sin(hz * phase); });
            printf("radio spectrum: hum %d Hz amplitude %d + DC, first %.3f peak %.3f\n", hz, amp, v[0], peak(v));
            REQUIRE(peak(v) < .01f);
        }
    }
    for (int hz : {100, 125, 150, 175}) {
        const auto v = measure([hz](double phase, int) { return 300 * std::sin(hz * phase); });
        const int expected = hz < 150 ? 0 : 1;
        REQUIRE(v[expected] == peak(v) && peak(v) > .8f);
    }
    const auto mixed = measure([](double phase, int) { return 12000 * std::sin(75 * phase) + 300 * std::sin(1000 * phase); });
    REQUIRE(mixed[0] < .01f && peak(mixed) > .8f);
    const auto split = measure([](double phase, int ch) { return ch ? 300 * std::sin(100 * phase) : 12000 * std::sin(75 * phase); }, 2);
    REQUIRE(split[0] == peak(split) && split[0] > .7f);
    puts("radio spectrum: low frequency leakage, low voice, mixed and independent channels PASS");

    int last = -1;
    for (int hz : {125, 250, 500, 1000, 2000, 4000, 7500}) {
        spectrum.reset();
        const auto levels = tone(hz, Spectrum::Window + Spectrum::Hop * 20, 2);
        const int bar = int(std::max_element(levels.begin(), levels.end()) - levels.begin());
        printf("radio spectrum: %d Hz -> bar %d peak %.3f\n", hz, bar, peak(levels));
        REQUIRE(bar > last && peak(levels) > .8f);
        if (hz == 1000) REQUIRE(std::abs(peak(levels) - peak(steady)) < .01f);
        last = bar;
    }
    for (int hz : {25, 12000}) {
        spectrum.reset();
        REQUIRE(peak(tone(hz, Spectrum::Window * 3)) < .01f);
    }
    spectrum.reset(); REQUIRE(peak(tone(750, Spectrum::Window, 1, true)) == 0);
    spectrum.setTransmitting(true);
    REQUIRE(spectrum.accepts(true) && !spectrum.accepts(false));
    REQUIRE(peak(tone(750, Spectrum::Window)) == 0);
    REQUIRE(peak(tone(750, Spectrum::Window, 1, true)) > .3f);
    REQUIRE(peak(spectrum.updateLevels(now() + 1000000)) == 0);
    frame += Spectrum::Rate;
    REQUIRE(peak(tone(750, 960, 1, true)) == 0);
    spectrum.watch(false); REQUIRE(!spectrum.accepts(true) && peak(spectrum.updateLevels(now())) == 0);
    spectrum.watch(true); spectrum.setTransmitting(false);
    std::array<int16_t, 960> pcm{};
    for (int i = 0; i < 32; ++i) spectrum.push(false, pcm.data(), 960, 1, now());
    REQUIRE(!peak(spectrum.updateLevels(now())) && !spectrum.windows());
    REQUIRE(peak(tone(2500, Spectrum::Window)) > .3f);
    spectrum.watch(false);
    puts("radio spectrum: band limits, opposite stereo phase, TX/RX isolation, idle and overflow recovery PASS");
}
