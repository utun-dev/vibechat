/* PaulStretch для моно/стерео PCM. Создать до запуска вывода, reset при смене источника.
 * render запрашивает окно в центре cursor() с шагом в пол-окна. За границей PCM sample возвращает ноль. */
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#ifndef FLOATING_POINT
#define FLOATING_POINT
#endif
#include "../../lib/speexdsp/kiss_fftr.h"
#include <cstddef>

#include <vector>

// Окно около 85 мс при 48 кГц. Один поворот на частоту для обоих каналов сохраняет фазу стереопары.
struct PaulStretch {
    struct Plan {
        std::vector<std::max_align_t> storage;
        kiss_fftr_cfg fft = nullptr;
        Plan(int n, bool inverse) {
            size_t bytes = 0;
            kiss_fftr_alloc(n, inverse, nullptr, &bytes);
            storage.resize((bytes + sizeof(std::max_align_t) - 1) / sizeof(std::max_align_t));
            if (bytes) fft = kiss_fftr_alloc(n, inverse, storage.data(), &bytes);
        }
    };
    const int n, hop;
    Plan forward, inverse;
    std::vector<float> window, time, tail, block;
    std::vector<kiss_fft_cpx> bins, circle, rotation;
    uint32_t random = 0x673d59a1;
    int offset;

    PaulStretch(int size, int channels) : n(size), hop(n / 2), forward(n, false), inverse(n, true),
        window(n), time(n), tail(hop * channels), block(hop * channels), bins(hop + 1), circle(n), rotation(hop), offset(hop) {
        for (int i = 0; i < n; ++i) {
            const float phase = 3.14159265358979323846f * i / n;
            window[i] = std::sin(phase);
            circle[i] = {std::cos(2 * phase), std::sin(2 * phase)};
        }
    }

    void reset() {
        offset = hop;
        std::fill(tail.begin(), tail.end(), 0.f);
    }

    // output — чередующиеся float либо nullptr для пропуска. sample(index, channel) возвращает амплитуду s16.
    template<class Cursor, class Sample>
    void render(float* output, uint64_t count, int channels, Cursor cursor, Sample sample) {
        auto& s = *this;
        while (count) {
            if (s.offset == s.hop) {
                const auto center = cursor();
                for (int k = 1; k < s.hop; ++k) {
                    s.random ^= s.random << 13;
                    s.random ^= s.random >> 17;
                    s.random ^= s.random << 5;
                    s.rotation[k] = s.circle[s.random & (s.n - 1)];
                }
                for (int ch = 0; ch < channels; ++ch) {
                    for (int i = 0; i < s.n; ++i)
                        s.time[i] = sample(center + i - s.hop, ch) * s.window[i] / 32768.f;
                    kiss_fftr(s.forward.fft, s.time.data(), s.bins.data());
                    s.bins[0] = s.bins[s.hop] = {};
                    for (int k = 1; k < s.hop; ++k) {
                        const auto a = s.bins[k], b = s.rotation[k];
                        s.bins[k] = {a.r * b.r - a.i * b.i, a.r * b.i + a.i * b.r};
                    }
                    kiss_fftri(s.inverse.fft, s.bins.data(), s.time.data());
                    const float gain = 1.4142135623730950488f / s.n;
                    for (int i = 0; i < s.hop; ++i) {
                        const int j = i * channels + ch;
                        s.block[j] = std::clamp(s.tail[j] + s.time[i] * s.window[i] * gain, -1.f, 1.f);
                        s.tail[j] = s.time[i + s.hop] * s.window[i + s.hop] * gain;
                    }
                }
                s.offset = 0;
            }
            const int n = int(std::min<uint64_t>(count, s.hop - s.offset));
            if (output) output = std::copy_n(s.block.data() + s.offset * channels, n * channels, output);
            s.offset += n;
            count -= n;
        }
    }
};
