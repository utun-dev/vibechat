#include "voice_gap.h"
#include "paul_stretch.h"
#include "debug_config.h"
#include <cstring>

struct gap_dsp {
    PaulStretch stretch;
    int16_t pcm[8192 * 2]; // Максимальный render-блок, включая повторные peek до commit.
    float block[512 * 2];
    explicit gap_dsp(unsigned channels) : stretch(VOICE_GAP_HISTORY, channels) {}
};

static float gain_at(unsigned frame) {
    if (frame < VOICE_GAP_HOLD) return 1.f;
    if (frame >= VOICE_GAP_TAIL) return 0.f;
    return std::pow(10.f, -3.f * (frame - VOICE_GAP_HOLD) / (VOICE_GAP_TAIL - VOICE_GAP_HOLD - 1));
}


static unsigned min_u(unsigned a, unsigned b) { return a < b ? a : b; }
static float curve(float t) { return t * t * (3.0f - 2.0f * t); }
static float fraction(unsigned at, unsigned n) { return n <= 1 ? 1.0f : (float)at / (n - 1); }
static int16_t blend(int16_t a, int16_t b, float t) { return (int16_t)(a * (1.0f - t) + b * t); }

static int16_t past(const struct voice_gap* g, unsigned back, unsigned ch) {
    return g->history[((g->head + VOICE_GAP_HISTORY - back) % VOICE_GAP_HISTORY) * g->channels + ch];
}

int voice_gap_audible(const struct voice_gap* g) {
    const unsigned n = min_u(720, g->kept);
    uint64_t energy = 0;
    for (unsigned back = 1; back <= n; ++back)
        for (unsigned ch = 0; ch < g->channels; ++ch) {
            int32_t x = past(g, back, ch); energy += x * x;
        }
    return n >= 96 && energy >= (uint64_t)n * g->channels * 33 * 33;
}

void voice_gap_init(voice_gap* g, unsigned channels) {
    voice_gap_reset(g, channels);
    try {
        g->dsp = new gap_dsp(channels);
        if (g->dsp->stretch.forward.fft && g->dsp->stretch.inverse.fft) {
            DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "PaulStretch ready channels=%u hold=400ms fade=800ms end=-60dB", channels);
            return;
        }
        delete g->dsp; g->dsp = nullptr;
    } catch (const std::bad_alloc&) {}
    DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "PaulStretch initialization failed channels=%u, gaps will be silent", channels);
}

void voice_gap_destroy(voice_gap* g) {
    delete g->dsp;
    *g = {};
}

void voice_gap_reset(voice_gap* g, unsigned channels) {
    auto* dsp = g->dsp;
    *g = {};
    g->dsp = dsp;
    g->channels = channels;
}

void voice_gap_history(struct voice_gap* g, const int16_t* pcm, unsigned frames) {
    if (!frames) return;
    if (g->active) {
        DEBUG_TRACE(DEBUG_CATEGORY_MEDIA, "PaulStretch resumed channels=%u offset=%u returning=%d", g->channels, g->offset, g->returning);
        g->head = g->kept = 0;
    }
    unsigned n = min_u(frames, VOICE_GAP_HISTORY), first = min_u(n, VOICE_GAP_HISTORY - g->head);
    pcm += (frames - n) * g->channels;
    memcpy(g->history + g->head * g->channels, pcm, first * g->channels * sizeof(*pcm));
    memcpy(g->history, pcm + first * g->channels, (n - first) * g->channels * sizeof(*pcm));
    g->head = (g->head + n) % VOICE_GAP_HISTORY;
    g->kept = min_u(VOICE_GAP_HISTORY, g->kept + n);
    voice_gap_local_edge(g, pcm + (n - 1) * g->channels);
    g->active = g->returning = 0; g->length = g->offset = 0; g->gain = 1;
}

void voice_gap_live(voice_gap* g, int16_t* pcm, unsigned frames) {
    if (!frames) return;
    if (g->active) {
        memcpy(g->from, g->edge, sizeof(g->from));
        g->rise = 96;
    }
    voice_gap_history(g, pcm, frames);
    for (unsigned i = 0; i < frames && g->rise; ++i, --g->rise) {
        float weight = curve(fraction(96 - g->rise, 96));
        for (unsigned ch = 0; ch < g->channels; ++ch) {
            auto& x = pcm[i * g->channels + ch];
            x = blend(g->from[ch], x, weight);
        }
    }
    voice_gap_local_edge(g, pcm + (frames - 1) * g->channels);
}

// Короткое окно продолжаем зеркально, чтобы в спектр не попал скачок на стыке.
static int16_t window_sample(const voice_gap* g, unsigned index, unsigned ch) {
    unsigned back = (VOICE_GAP_HISTORY - index - 1) % (2 * g->kept);
    return past(g, back < g->kept ? back + 1 : 2 * g->kept - back, ch);
}

void voice_gap_begin(voice_gap* g) {
    if (g->active) return;
    g->active = 1;
    g->gain = 0;
    g->base = g->generated = 0;
    if (!g->dsp || !voice_gap_audible(g)) return;
    g->length = VOICE_GAP_TAIL;
    g->gain = 1;
    auto& stretch = g->dsp->stretch;
    stretch.reset();
    // Прогреть перекрытие, чтобы первое окно не начиналось с тишины.
    const auto center = [] { return VOICE_GAP_HISTORY / 2; };
    const auto sample = [g](int i, int ch) { return window_sample(g, i, ch); };
    stretch.render(nullptr, stretch.hop, g->channels, center, sample);
    DEBUG_TRACE(DEBUG_CATEGORY_MEDIA, "PaulStretch gap channels=%u history=%u", g->channels, g->kept);
}

static void generate(voice_gap* g, unsigned end) {
    auto& d = *g->dsp;
    if (end - g->base > 8192) {
        memmove(d.pcm, d.pcm + (g->offset - g->base) * g->channels, (g->generated - g->offset) * g->channels * sizeof(int16_t));
        g->base = g->offset;
    }
    while (g->generated < end) {
        unsigned n = min_u(512, end - g->generated);
        d.stretch.render(d.block, n, g->channels, [] { return VOICE_GAP_HISTORY / 2; },
                         [g](int i, int ch) { return window_sample(g, i, ch); });
        for (unsigned i = 0; i < n; ++i) {
            unsigned at = g->generated++;
            float gain = gain_at(at);
            for (unsigned ch = 0; ch < g->channels; ++ch) {
                int16_t value = (int16_t)(d.block[i * g->channels + ch] * 32767.f * gain);
                if (at < 96) value = blend(past(g, at + 1, ch), value, curve(fraction(at, 96)));
                d.pcm[(at - g->base) * g->channels + ch] = value;
            }
        }
    }
}

void voice_gap_resume(struct voice_gap* g, const int16_t* next) {
    if (!g->active || g->returning) return;
    g->returning = 1; g->offset = 0; g->length = 0;
    g->base = g->generated = 0;
    if (!g->dsp || !voice_gap_audible(g)) return;
    g->length = min_u(g->kept, (unsigned)(VOICE_GAP_LEAD * (1 - g->gain) + .5f));
    g->generated = g->length = std::max(96u, g->length);
    unsigned entry = min_u(96, g->length / 4), exit = min_u(48, g->length);
    for (unsigned i = 0; i < g->length; ++i) {
        float gain = g->gain + (1 - g->gain) * curve(fraction(i, g->length));
        for (unsigned ch = 0; ch < g->channels; ++ch) {
            int16_t sample = (int16_t)(past(g, g->length - i, ch) * gain);
            if (i < entry) sample = blend(g->edge[ch], sample, curve(fraction(i, entry)));
            if (i >= g->length - exit) sample = blend(sample, next[ch], curve(fraction(i + exit - g->length, exit)));
            g->dsp->pcm[i * g->channels + ch] = sample;
        }
    }
}

unsigned voice_gap_peek(struct voice_gap* g, int16_t* out, unsigned frames) {
    unsigned n = min_u(min_u(frames, 8192), g->length - g->offset);
    if (n && !g->returning) generate(g, g->offset + n);
    if (n) memcpy(out, g->dsp->pcm + (g->offset - g->base) * g->channels, n * g->channels * sizeof(*out));
    return n;
}

void voice_gap_commit(struct voice_gap* g, unsigned frames) {
    if (!frames) return;
    g->offset += frames;
    voice_gap_local_edge(g, g->dsp->pcm + (g->offset - g->base - 1) * g->channels);
    if (!g->returning) {
        g->gain = g->offset == VOICE_GAP_TAIL ? 0.f : gain_at(g->offset - 1);
        if (g->offset == VOICE_GAP_TAIL) DEBUG_TRACE(DEBUG_CATEGORY_MEDIA, "PaulStretch faded after 1200ms");
    }
}

void voice_gap_local_edge(struct voice_gap* g, const int16_t* last) {
    for (unsigned ch = 0; ch < g->channels; ++ch) g->edge[ch] = last[ch];
}
