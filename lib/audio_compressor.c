#include "audio_compressor.h"
#include "debug_config.h"
#include "mem.h"
#include "silero_vad.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

enum { VAD_GAIN_REWIND_MS = 200, VAD_GAIN_RAMP_MS = 10, VAD_GAIN_HISTORY = VAD_GAIN_REWIND_MS + 1 };

/* История и задержанные блоки ограничены окном настройки. Только запись накапливает output. */
struct audio_compressor {
    audio_compressor_config_t cfg;
    int enabled, configured, failed, block_samples, lookback_blocks, lookahead_blocks;
    int gain_growth; /* Разрешение повышать gain; снижение не блокируется. */
    float rise_factor_per_block, release_factor_per_block, max_gain, gain_smoothed;
    int vad_gate; /* Внешний или внутренний VAD ограничивает рост. */
    uint64_t gain_frames; /* PCM-кадры от начала истории; в кольце один снимок на миллисекунду. */
    float gain_history[VAD_GAIN_HISTORY];
    float rewind_from, rewind_to;
    unsigned rewind_left; /* Остаток линейного возврата в PCM-кадрах, одинакового для всех каналов. */
    float* block_levels;
    size_t levels_cap, blocks_seen;
    int16_t* pending;
    size_t pending_cap, pending_head, pending_count, accum_count;
    size_t pcm_count; /* Частичный блок без задержки; pending хранит исходный PCM для VAD. */
    double pcm_sum_sq;
    float pcm_peak;
    int16_t* output;
    size_t output_size, output_cap;
    uint32_t clip_count;
    unsigned dbg_counter;
    unsigned shared_settings;
    int speech_only, live_mic;
    unsigned mic_settings;
    unsigned preview_mic, preview_dynamics; /* Ненулевые только у изолированного измерителя. */
    struct audio_compressor_vad* vad;
};

struct audio_compressor_vad {
    silero_vad_t* model;
    struct audio_compressor* agc; /* Собственный AGC, без общей цели и ограничения роста. */
    int16_t* pcm;
    float window[SILERO_VAD_WINDOW_SAMPLES], sum, probability;
    unsigned count, phase, samples;
    int speech, live_mic, detector_enabled;
    unsigned preview_mic;
};

/* Атомарный снимок: биты 0..5 — target_db+40, 6 — рост при речи, 7..12 — VAD max gain, старшие — поколение. */
static unsigned g_shared_settings = 37u | (10u << 7); /* -3 dBFS, VAD-ограничение выключено, AGC детектора +10 dB. */

enum { MIC_COMPRESSOR = 1u, MIC_DETECTOR_AGC = 2u, MIC_VAD_GROWTH = 4u, MIC_SET = 8u };
static unsigned g_mic_settings; /* Нулевой снимок сохраняет поведение клиентов без новых настроек. */

static unsigned g_live_dynamics; /* 0 — использовать настройки конкретного источника. */

void audio_compressor_set_live_dynamics(int max_gain_db, int rise_rate) {
    if (max_gain_db < 1 || max_gain_db > 60 || rise_rate < 1 || rise_rate > 100) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "compressor: invalid live gain=%d rise=%d", max_gain_db, rise_rate);
        return;
    }
    __atomic_store_n(&g_live_dynamics, (unsigned)max_gain_db | ((unsigned)rise_rate << 8), __ATOMIC_RELEASE);
    DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "compressor: live gain=%ddB rise=%dx/s", max_gain_db, rise_rate);
}

static unsigned mic_flags(int enabled, int detector, int speech) {
    return MIC_SET | (enabled ? MIC_COMPRESSOR : 0u) | (detector ? MIC_DETECTOR_AGC : 0u) | (speech ? MIC_VAD_GROWTH : 0u);
}

int audio_compressor_preview(struct audio_compressor* ac, int enabled, int detector, int speech, int gain, int rise) {
    if (!ac || !ac->configured || gain < 1 || gain > 60 || rise < 1 || rise > 100) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "Invalid compressor preview gain=%d rise=%d", gain, rise);
        return -1;
    }
    audio_compressor_use_live_mic_settings(ac, 0);
    audio_compressor_set_enabled(ac, enabled);
    ac->preview_mic = mic_flags(enabled, detector, speech);
    ac->preview_dynamics = (unsigned)gain | ((unsigned)rise << 8);
    return 0;
}

void audio_compressor_set_live_mic_settings(int compressor, int detector_agc, int vad_growth) {
    unsigned config = mic_flags(compressor, detector_agc, vad_growth);
    __atomic_store_n(&g_mic_settings, config, __ATOMIC_RELEASE);
    DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "compressor: live mic output=%d detector_agc=%d vad_growth=%d",
               !!compressor, !!detector_agc, !!vad_growth);
}

int audio_compressor_mic_output_enabled(int default_value) {
    unsigned config = __atomic_load_n(&g_mic_settings, __ATOMIC_ACQUIRE);
    return config & MIC_SET ? !!(config & MIC_COMPRESSOR) : default_value;
}

int audio_compressor_mic_vad_growth(int default_value) {
    unsigned config = __atomic_load_n(&g_mic_settings, __ATOMIC_ACQUIRE);
    if (default_value < 0) default_value = (__atomic_load_n(&g_shared_settings, __ATOMIC_ACQUIRE) >> 6) & 1;
    return config & MIC_SET ? !!(config & MIC_VAD_GROWTH) : default_value;
}

void audio_compressor_use_live_mic_settings(struct audio_compressor* ac, int use) {
    if (!ac || ac->live_mic == !!use) return;
    ac->live_mic = !!use;
    ac->shared_settings = UINT32_MAX;
}

void audio_compressor_vad_use_live_mic_settings(struct audio_compressor_vad* vad) {
    if (vad) vad->live_mic = 1;
}

static void publish_settings(unsigned value, unsigned mask) {
    unsigned previous = __atomic_load_n(&g_shared_settings, __ATOMIC_RELAXED), next;
    do {
        next = ((previous + 8192u) & ~8191u) | (previous & 8191u & ~mask) | (value & mask);
    } while (!__atomic_compare_exchange_n(&g_shared_settings, &previous, next, 0, __ATOMIC_RELEASE, __ATOMIC_RELAXED));
}

int audio_compressor_set_shared_settings(int target_db, int speech_only) {
    if (target_db < -40 || target_db > 0 || (speech_only != 0 && speech_only != 1)) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "compressor: invalid shared target=%ddBFS speech_only=%d", target_db, speech_only);
        return -1;
    }
    publish_settings((unsigned)(target_db + 40) | ((unsigned)speech_only << 6), 127u);
    DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "compressor: shared target=%ddBFS gain_growth=%s", target_db, speech_only ? "speech" : "always");
    return 0;
}

float audio_compressor_shared_target_level(void) {
    int db = (int)(__atomic_load_n(&g_shared_settings, __ATOMIC_ACQUIRE) & 63) - 40;
    return powf(10.0f, db / 20.0f);
}

int audio_compressor_shared_vad_max_gain(void) {
    return (int)((__atomic_load_n(&g_shared_settings, __ATOMIC_ACQUIRE) >> 7) & 63u);
}

int audio_compressor_set_vad_max_gain(int max_gain_db) {
    if (max_gain_db < 1 || max_gain_db > 60) {
        DEBUG_ERROR(DEBUG_CATEGORY_VAD, "compressor: invalid VAD max gain=%ddB", max_gain_db); return -1;
    }
    publish_settings((unsigned)max_gain_db << 7, 63u << 7);
    DEBUG_INFO(DEBUG_CATEGORY_VAD, "compressor: shared VAD max gain=%ddB target=-12dBFS growth=always", max_gain_db);
    return 0;
}

void audio_compressor_vad_destroy(struct audio_compressor_vad* vad) {
    if (!vad) return;
    silero_vad_destroy(vad->model); audio_compressor_destroy(vad->agc); u_free(vad->pcm); u_free(vad);
}

void audio_compressor_vad_reset(struct audio_compressor_vad* vad) {
    if (!vad) return;
    vad->count = vad->phase = vad->samples = 0; vad->sum = 0; vad->speech = 0;
    vad->probability = -1;
    silero_vad_reset(vad->model); audio_compressor_reset(vad->agc);
}

/* Начальное усиление в середине диапазона в дБ. */
static float initial_gain(float max_gain) { return max_gain > 0.0f ? sqrtf(max_gain) : 1.0f; }

struct audio_compressor* audio_compressor_create(void) {
    struct audio_compressor* ac = u_calloc(1, sizeof(*ac));
    if (!ac) { DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "compressor: state allocation failed"); return NULL; }
    ac->enabled = 1;
    ac->gain_growth = 1;
    ac->shared_settings = UINT32_MAX;
    return ac;
}

void audio_compressor_destroy(struct audio_compressor* ac) {
    if (!ac) return;
    audio_compressor_vad_destroy(ac->vad);
    u_free(ac->pending); u_free(ac->block_levels); u_free(ac->output); u_free(ac);
}

static void reset_gain_history(struct audio_compressor* ac) {
    ac->gain_frames = 0; ac->gain_history[0] = ac->gain_smoothed; ac->rewind_left = 0;
}

void audio_compressor_reset(struct audio_compressor* ac) {
    if (!ac) return;
    ac->pending_head = ac->pending_count = ac->accum_count = ac->blocks_seen = ac->output_size = 0;
    ac->pcm_count = 0;
    if (!ac->cfg.external_vad) ac->gain_smoothed = initial_gain(ac->max_gain);
    reset_gain_history(ac);
    ac->clip_count = ac->dbg_counter = 0;
    ac->failed = 0;
    audio_compressor_vad_reset(ac->vad);
    ac->gain_growth = !ac->vad_gate;
}

/* Ноль lookahead означает отсутствие задержки; defaults остальных полей задаются явно здесь. */
int audio_compressor_configure(struct audio_compressor* ac, const audio_compressor_config_t* config) {
    if (!ac || !config) { DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "compressor: missing configuration"); return -1; }
    audio_compressor_config_t cfg = *config;
    if (cfg.use_shared_settings) cfg.target_level = audio_compressor_shared_target_level();
    if (!cfg.sample_rate) cfg.sample_rate = 48000;
    if (!cfg.channels) cfg.channels = 1;
    if (!cfg.block_duration_ms) cfg.block_duration_ms = 20;
    if (!cfg.lookback_ms) cfg.lookback_ms = 200;
    if (!cfg.target_level) cfg.target_level = 0.25f;
    if (!cfg.rise_rate_per_sec) cfg.rise_rate_per_sec = 4.0f;
    if (!cfg.release_rate_per_sec) cfg.release_rate_per_sec = cfg.rise_rate_per_sec * 5.0f;
    if (cfg.sample_rate < 8000 || cfg.sample_rate > 192000 || cfg.channels < 1 || cfg.channels > 2 ||
        cfg.block_duration_ms < 1 || cfg.block_duration_ms > 1000 || cfg.block_frames < 0 || cfg.block_frames > cfg.sample_rate ||
        (cfg.block_frames && cfg.block_frames < cfg.sample_rate / 1000) || cfg.lookback_ms < 0 || cfg.lookback_ms > 5000 ||
        cfg.lookahead_ms < 0 || cfg.lookahead_ms > 5000 || !isfinite(cfg.target_level) || cfg.target_level <= 0 ||
        !isfinite(cfg.max_gain_db) || cfg.max_gain_db < 0 || cfg.max_gain_db > 60 ||
        !isfinite(cfg.rise_rate_per_sec) || cfg.rise_rate_per_sec <= 0 ||
        !isfinite(cfg.release_rate_per_sec) || cfg.release_rate_per_sec <= 0) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "compressor: invalid rate=%d ch=%d block_ms=%d block_frames=%d back=%d ahead=%d",
                    cfg.sample_rate, cfg.channels, cfg.block_duration_ms, cfg.block_frames, cfg.lookback_ms, cfg.lookahead_ms);
        return -1;
    }
    int frames = cfg.block_frames ? cfg.block_frames : cfg.sample_rate * cfg.block_duration_ms / 1000;
    int block = frames * cfg.channels;
    int back = cfg.lookback_ms / cfg.block_duration_ms, ahead = cfg.lookahead_ms / cfg.block_duration_ms;
    float duration = (float)cfg.block_duration_ms / 1000;
    if (cfg.block_frames) {
        back = cfg.lookback_ms * cfg.sample_rate / (1000 * frames);
        ahead = cfg.lookahead_ms * cfg.sample_rate / (1000 * frames);
        duration = (float)frames / cfg.sample_rate;
    }
    size_t levels_cap = (size_t)back + ahead + 2, pending_cap = (size_t)ahead + 2;
    float* levels = u_calloc(levels_cap, sizeof(float));
    int16_t* pending = u_calloc(pending_cap * (size_t)block, sizeof(int16_t));
    if (!levels || !pending) {
        u_free(levels); u_free(pending);
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "compressor: buffers allocation failed");
        return -1;
    }
    u_free(ac->block_levels); u_free(ac->pending);
    audio_compressor_vad_destroy(ac->vad); ac->vad = NULL; ac->speech_only = 0; ac->gain_growth = 1;
    ac->cfg = cfg; ac->block_samples = block;
    ac->vad_gate = !!cfg.external_vad;
    ac->lookback_blocks = back; ac->lookahead_blocks = ahead;
    ac->block_levels = levels; ac->levels_cap = levels_cap;
    ac->pending = pending; ac->pending_cap = pending_cap;
    ac->rise_factor_per_block = powf(cfg.rise_rate_per_sec, duration);
    ac->release_factor_per_block = powf(cfg.release_rate_per_sec, duration);
    ac->max_gain = powf(10.0f, cfg.max_gain_db / 20.0f);
    if (cfg.external_vad)
        ac->gain_smoothed = ac->configured ? fminf(ac->gain_smoothed, ac->max_gain) : initial_gain(ac->max_gain);
    ac->configured = 1;
    audio_compressor_reset(ac);
    ac->shared_settings = UINT32_MAX;
    DEBUG_INFO(DEBUG_CATEGORY_MEDIA,
               "compressor: configured rate=%d ch=%d frames=%d ahead=%dms history=%zu target=%.1fdBFS shared=%d external_vad=%d",
               cfg.sample_rate, cfg.channels, frames, cfg.lookahead_ms, levels_cap, 20.0f * log10f(cfg.target_level),
               cfg.use_shared_settings, cfg.external_vad);
    return 0;
}

int audio_compressor_configure_live(struct audio_compressor* ac, int rate, int channels, int enabled,
                                    int max_gain_db, int rise_rate, int frames, int external_vad) {
    if (max_gain_db < 1 || max_gain_db > 60 || rise_rate < 1 || rise_rate > 100) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "live compressor: invalid max_gain=%d rise=%d", max_gain_db, rise_rate);
        return -1;
    }
    audio_compressor_config_t cfg = {
        .sample_rate = rate, .channels = channels, .block_duration_ms = 20, .lookback_ms = 200,
        .max_gain_db = max_gain_db, .rise_rate_per_sec = rise_rate, .use_shared_settings = 1,
        .block_frames = frames, .external_vad = external_vad, .use_live_dynamics = 1
    };
    if (audio_compressor_configure(ac, &cfg)) return -1;
    audio_compressor_set_enabled(ac, enabled);
    audio_compressor_use_live_mic_settings(ac, 1);
    return 0;
}

struct audio_compressor* audio_compressor_clone_config(const struct audio_compressor* source) {
    if (!source || !source->configured) { DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "compressor: cannot clone configuration"); return NULL; }
    struct audio_compressor* copy = audio_compressor_create();
    if (copy && audio_compressor_configure(copy, &source->cfg) != 0) { audio_compressor_destroy(copy); return NULL; }
    if (copy) copy->enabled = source->enabled;
    return copy;
}

void audio_compressor_set_enabled(struct audio_compressor* ac, int enabled) {
    if (!ac || ac->enabled == !!enabled) return;
    ac->enabled = !!enabled;
    audio_compressor_vad_reset(ac->vad);
    reset_gain_history(ac);
    ac->gain_growth = !ac->vad_gate;
}
int audio_compressor_is_enabled(const struct audio_compressor* ac) {
    return ac && (ac->live_mic ? audio_compressor_mic_output_enabled(ac->enabled) : ac->enabled);
}

/* Живое изменение цели не трогает историю и текущую громкость. */
int audio_compressor_set_target_level(struct audio_compressor* ac, float target_level) {
    if (!ac || !ac->configured || !isfinite(target_level) || target_level <= 0) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "compressor: invalid live target=%.4f configured=%d", target_level, ac && ac->configured);
        return -1;
    }
    ac->cfg.target_level = target_level;
    DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "compressor: target=%.1fdBFS gain=%.1fdB history=%zu preserved",
               20.0f * log10f(target_level), audio_compressor_gain_db(ac), ac->blocks_seen);
    return 0;
}

int audio_compressor_set_max_gain(struct audio_compressor* ac, float max_gain_db) {
    if (!ac || !ac->configured || !isfinite(max_gain_db) || max_gain_db < 0 || max_gain_db > 60) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "compressor: invalid live max gain=%.1fdB", max_gain_db); return -1;
    }
    ac->cfg.max_gain_db = max_gain_db; ac->max_gain = powf(10.0f, max_gain_db / 20.0f);
    DEBUG_INFO(DEBUG_CATEGORY_VAD, "compressor: max gain=%.1fdB history preserved", max_gain_db);
    return 0;
}

static void set_vad_gate(struct audio_compressor* ac, int enabled, int speech) {
    int allowed = !enabled || speech;
    if (ac->vad_gate != enabled) {
        ac->vad_gate = enabled;
        reset_gain_history(ac);
    } else if (enabled && ac->gain_growth && !allowed) {
        uint64_t ms = ac->gain_frames * 1000 / ac->cfg.sample_rate;
        uint64_t since = ms > VAD_GAIN_REWIND_MS ? ms - VAD_GAIN_REWIND_MS : 0;
        float earlier = ac->gain_history[since % VAD_GAIN_HISTORY];
        if (earlier < ac->gain_smoothed) {
            ac->rewind_from = ac->gain_smoothed; ac->rewind_to = earlier;
            ac->rewind_left = ac->cfg.sample_rate * VAD_GAIN_RAMP_MS / 1000;
            DEBUG_DEBUG(DEBUG_CATEGORY_VAD, "compressor: speech ended rewind_ms=%llu ramp_ms=%d gain=%.1f->%.1fdB",
                        (unsigned long long)(ms - since), VAD_GAIN_RAMP_MS, 20.0f * log10f(ac->rewind_from), 20.0f * log10f(earlier));
        }
    } else if (allowed) ac->rewind_left = 0;
    if (ac->gain_growth == allowed) return;
    ac->gain_growth = allowed;
    DEBUG_DEBUG(DEBUG_CATEGORY_VAD, "compressor: gain growth=%d gain=%.1fdB", ac->gain_growth, audio_compressor_gain_db(ac));
}

void audio_compressor_set_external_vad(struct audio_compressor* ac, int enabled, int speech) {
    if (!ac || !ac->configured || !ac->cfg.external_vad) {
        DEBUG_ERROR(DEBUG_CATEGORY_VAD, "compressor: external VAD decision on unconfigured/internal compressor"); return;
    }
    set_vad_gate(ac, !!enabled, !!speech);
}

static struct audio_compressor_vad* create_vad(audio_compressor_config_t cfg) {
    struct audio_compressor_vad* vad = u_calloc(1, sizeof(*vad));
    if (!vad) { DEBUG_ERROR(DEBUG_CATEGORY_VAD, "compressor: VAD allocation failed"); return NULL; }
    cfg.lookback_ms = 200; cfg.lookahead_ms = 0; cfg.max_gain_db = (float)audio_compressor_shared_vad_max_gain();
    cfg.rise_rate_per_sec = 6; cfg.release_rate_per_sec = 30; cfg.target_level = 0.25f;
    cfg.use_shared_settings = cfg.external_vad = 0;
    vad->detector_enabled = 1;
    vad->probability = -1;
    vad->agc = audio_compressor_create();
    if (!vad->agc || audio_compressor_configure(vad->agc, &cfg) ||
        !(vad->pcm = u_calloc((size_t)vad->agc->block_samples, sizeof(int16_t))) || !(vad->model = silero_vad_create_default())) {
        DEBUG_ERROR(DEBUG_CATEGORY_VAD, "compressor: VAD branch init failed AGC=%d PCM=%d model=%d",
                    vad->agc != NULL, vad->pcm != NULL, vad->model != NULL);
        audio_compressor_vad_destroy(vad); return NULL;
    }
    return vad;
}

struct audio_compressor_vad* audio_compressor_vad_create(int sample_rate, int channels, int frames) {
    return create_vad((audio_compressor_config_t){.sample_rate = sample_rate, .channels = channels, .block_frames = frames});
}

/* Выбирается более энергичный канал, чтобы противофаза не уничтожала речь. */
int audio_compressor_vad_process(struct audio_compressor_vad* vad, const int16_t* samples, size_t count) {
    if (!vad || !samples || !count || count > (size_t)vad->agc->block_samples) {
        DEBUG_ERROR(DEBUG_CATEGORY_VAD, "compressor: invalid VAD frame count=%zu", count); return -1;
    }
    const size_t block = vad->agc->block_samples;
    const float max_gain = (float)audio_compressor_shared_vad_max_gain();
    if (max_gain != vad->agc->cfg.max_gain_db) audio_compressor_set_max_gain(vad->agc, max_gain);
    unsigned config = vad->live_mic ? __atomic_load_n(&g_mic_settings, __ATOMIC_ACQUIRE) : vad->preview_mic;
    int use_agc = !(config & MIC_SET) || (config & MIC_DETECTOR_AGC);
    if (use_agc != vad->detector_enabled) {
        vad->detector_enabled = use_agc;
        audio_compressor_vad_reset(vad);
    }
    if (use_agc) {
        memcpy(vad->pcm, samples, count * sizeof(int16_t));
        if (count < block) memset(vad->pcm + count, 0, (block - count) * sizeof(int16_t));
        if (audio_compressor_process_frame(vad->agc, vad->pcm, vad->pcm, block)) {
            DEBUG_ERROR(DEBUG_CATEGORY_VAD, "compressor: VAD AGC failed"); return -1;
        }
        samples = vad->pcm;
    }
    const unsigned rate = vad->agc->cfg.sample_rate;
    int channels = vad->agc->cfg.channels, channel = 0;
    if (channels == 2) {
        double left = 0, right = 0;
        for (size_t i = 0; i < count; i += 2) { left += (double)samples[i] * samples[i]; right += (double)samples[i+1] * samples[i+1]; }
        channel = right > left;
    }
    for (size_t i = 0; i < count; i += channels) {
        vad->sum += samples[i + channel] / 32768.0f; ++vad->samples;
        vad->phase += SILERO_VAD_SAMPLE_RATE;
        int emitted = 0;
        while (vad->phase >= rate) {
            vad->phase -= rate; emitted = 1;
            vad->window[vad->count++] = vad->sum / vad->samples;
            if (vad->count != SILERO_VAD_WINDOW_SAMPLES) continue;
            vad->count = 0;
            float probability = 0;
            int result = silero_vad_process(vad->model, vad->window, &probability);
            if (result || !isfinite(probability) || probability < 0 || probability > 1) {
                vad->probability = -1;
                DEBUG_ERROR(DEBUG_CATEGORY_VAD, "compressor: VAD inference failed rc=%d probability=%.3f", result, probability); return -1;
            }
            vad->probability = probability;
            int speech = probability >= 0.5f;
            if (speech != vad->speech) DEBUG_TRACE(DEBUG_CATEGORY_VAD, "compressor: Silero probability=%.3f speech_at_50=%d", probability, speech);
            vad->speech = speech;
        }
        if (emitted) { vad->sum = 0; vad->samples = 0; }
    }
    return vad->speech;
}

float audio_compressor_vad_probability(const struct audio_compressor_vad* vad) { return vad ? vad->probability : -1; }

/* Настройки публикует GUI. Внешний VAD использует общий target, а своё решение публикует отдельно. */
static void update_shared_settings(struct audio_compressor* ac) {
    if (!ac->cfg.use_shared_settings) return;
    unsigned settings = __atomic_load_n(&g_shared_settings, __ATOMIC_ACQUIRE);
    unsigned mic = ac->live_mic ? __atomic_load_n(&g_mic_settings, __ATOMIC_ACQUIRE) : ac->preview_mic;
    const unsigned dynamics = ac->live_mic && ac->cfg.use_live_dynamics ? __atomic_load_n(&g_live_dynamics, __ATOMIC_ACQUIRE) : ac->preview_dynamics;
    if (dynamics) {
        const float max_db = (float)(dynamics & 255), rise = (float)(dynamics >> 8);
        if (max_db != ac->cfg.max_gain_db) {
            ac->cfg.max_gain_db = max_db;
            ac->max_gain = powf(10.f, max_db / 20.f);
            ac->gain_smoothed = fminf(ac->gain_smoothed, ac->max_gain);
        }
        if (rise != ac->cfg.rise_rate_per_sec) {
            const float duration = (float)ac->block_samples / (ac->cfg.channels * ac->cfg.sample_rate);
            ac->cfg.rise_rate_per_sec = rise;
            ac->cfg.release_rate_per_sec = rise * 5;
            ac->rise_factor_per_block = powf(rise, duration);
            ac->release_factor_per_block = powf(rise * 5, duration);
        }
    }
    if (settings == ac->shared_settings && mic == ac->mic_settings) return;
    ac->mic_settings = mic;
    audio_compressor_set_target_level(ac, powf(10.0f, ((int)(settings & 63) - 40) / 20.0f));
    ac->shared_settings = settings;
    if (ac->cfg.external_vad) return;
    int speech_only = mic & MIC_SET ? !!(mic & MIC_VAD_GROWTH) : (settings >> 6) & 1;
    if (speech_only == ac->speech_only && (!speech_only || ac->vad)) {
        if (ac->vad) { ac->vad->live_mic = ac->live_mic; ac->vad->preview_mic = ac->preview_mic; }
        return;
    }
    audio_compressor_vad_destroy(ac->vad);
    ac->speech_only = speech_only; ac->vad = speech_only ? create_vad(ac->cfg) : NULL;
    if (ac->vad) { ac->vad->live_mic = ac->live_mic; ac->vad->preview_mic = ac->preview_mic; }
    set_vad_gate(ac, speech_only, 0);
    DEBUG_INFO(DEBUG_CATEGORY_VAD, "compressor: speech-only growth=%d VAD=%d rate=%d channels=%d",
               speech_only, ac->vad != NULL, ac->cfg.sample_rate, ac->cfg.channels);
}

static void update_speech(struct audio_compressor* ac, const int16_t* samples, size_t count) {
    if (!ac->vad) return;
    int speech = audio_compressor_vad_process(ac->vad, samples, count);
    if (speech < 0) {
        DEBUG_WARN(DEBUG_CATEGORY_VAD, "compressor: gain growth disabled until settings are reapplied");
        audio_compressor_vad_destroy(ac->vad); ac->vad = NULL;
    }
    set_vad_gate(ac, 1, speech > 0);
}

/* Одна оценка для всех каналов сохраняет баланс стерео. */
static void measure_pcm(const int16_t* samples, size_t count, double* sum_sq, float* peak) {
    for (size_t i = 0; i < count; i++) {
        float v = (float)samples[i] / 32768.0f;
        *sum_sq += (double)v * v;
        if (fabsf(v) > *peak) *peak = fabsf(v);
    }
}

static float block_level(double sum_sq, float peak, size_t count) {
    return (2.0f * sqrtf((float)(sum_sq / count)) + peak) / 2.0f;
}

static float compute_block_level(const int16_t* samples, size_t count) {
    double sum_sq = 0;
    float peak = 0;
    measure_pcm(samples, count, &sum_sq, &peak);
    return block_level(sum_sq, peak, count);
}

/* Выход записи растёт только вне аппаратного callback; OOM переводит запись в failed. */
static int reserve_output(struct audio_compressor* ac, size_t count) {
    if (count > SIZE_MAX / sizeof(int16_t) - ac->output_size) goto failed;
    size_t want = ac->output_size + count;
    if (want <= ac->output_cap) return 0;
    size_t capacity = ac->output_cap ? ac->output_cap : 4096;
    while (capacity < want) {
        if (capacity > SIZE_MAX / sizeof(int16_t) / 2) { capacity = want; break; }
        capacity *= 2;
    }
    int16_t* samples = u_realloc(ac->output, capacity * sizeof(int16_t));
    if (!samples) goto failed;
    ac->output = samples; ac->output_cap = capacity;
    return 0;
failed:
    ac->failed = 1;
    DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "compressor: recording output allocation failed samples=%zu", count);
    return -1;
}

/* Общий алгоритм усиления для записи с lookahead и потокового кадра без lookahead. */
static float rewind_ceiling(const struct audio_compressor* ac, size_t frame) {
    unsigned length = ac->cfg.sample_rate * VAD_GAIN_RAMP_MS / 1000;
    float remaining = frame < ac->rewind_left ? (float)(ac->rewind_left - frame - 1) / (length - 1) : 0;
    return ac->rewind_to + (ac->rewind_from - ac->rewind_to) * remaining;
}

static void save_applied_gain(struct audio_compressor* ac, size_t frames) {
    if (!ac->vad_gate) return;
    uint64_t start = ac->gain_frames, end = start + frames, rate = ac->cfg.sample_rate;
    uint64_t from_ms = start * 1000 / rate, to_ms = end * 1000 / rate;
    if (to_ms - from_ms > VAD_GAIN_HISTORY) from_ms = to_ms - VAD_GAIN_HISTORY;
    for (uint64_t ms = from_ms + 1; ms <= to_ms; ++ms) {
        // Снимок хранит коэффициент последнего реально обработанного кадра до границы этой миллисекунды.
        size_t frame = (ms * rate + 999) / 1000 - start - 1;
        ac->gain_history[ms % VAD_GAIN_HISTORY] =
            ac->rewind_left ? fminf(ac->gain_smoothed, rewind_ceiling(ac, frame)) : ac->gain_smoothed;
    }
    if (ac->rewind_left) {
        ac->gain_smoothed = fminf(ac->gain_smoothed, rewind_ceiling(ac, frames - 1));
        ac->rewind_left = frames >= ac->rewind_left ? 0 : ac->rewind_left - frames;
    }
    ac->gain_frames = end;
}

static void apply_gain(struct audio_compressor* ac, int16_t* samples, size_t count, size_t idx,
                       float rise, float release, int end_of_block) {
    size_t begin = idx >= (size_t)ac->lookback_blocks ? idx - ac->lookback_blocks : 0;
    size_t end = idx + ac->lookahead_blocks;
    if (end >= ac->blocks_seen) end = ac->blocks_seen - 1;
    float envelope = 0;
    for (size_t i = begin; i <= end; i++) {
        float level = ac->block_levels[i % ac->levels_cap];
        if (level > envelope) envelope = level;
    }
    if (envelope < 0.0001f) envelope = 0.0001f;

    float G_raw = ac->cfg.target_level / envelope;
    float G_prev = ac->gain_smoothed;

    // Пока идёт 10-мс переход, коэффициент меняется только по кривой возврата.
    if (!ac->rewind_left) {
        if (G_raw > ac->gain_smoothed) {
            if (ac->gain_growth) ac->gain_smoothed = fminf(G_raw, ac->gain_smoothed * rise);
        } else {
            ac->gain_smoothed = fmaxf(G_raw, ac->gain_smoothed / release);
        }
        ac->gain_smoothed = fminf(ac->gain_smoothed, ac->max_gain);
    }

    float gain_db = 20.0f * log10f(ac->gain_smoothed > 0.0001f ? ac->gain_smoothed : 0.0001f);
    float prev_db = 20.0f * log10f(G_prev > 0.0001f ? G_prev : 0.0001f);
    if ((end_of_block && ac->dbg_counter % 25 == 0) || fabsf(gain_db - prev_db) > 3.0f) {
        DEBUG_DEBUG(DEBUG_CATEGORY_GENERAL, "audio_compressor: block %zu level=%.4f envelope=%.4f gainRaw=%.1fdB gain=%.1fdB clip=%u",
                    idx, ac->block_levels[idx % ac->levels_cap], envelope, 20.0f * log10f(G_raw), gain_db, (unsigned)ac->clip_count);
    }
    ac->dbg_counter += end_of_block;

    for (size_t i = 0; i < count; i++) {
        float gain = ac->rewind_left ? fminf(ac->gain_smoothed, rewind_ceiling(ac, i / ac->cfg.channels)) : ac->gain_smoothed;
        float v = (float)samples[i] * gain;
        if (v > 32767.0f) { v = 32767.0f; ac->clip_count++; }
        if (v < -32768.0f) { v = -32768.0f; ac->clip_count++; }
        samples[i] = (int16_t)(int)v;
    }
    save_applied_gain(ac, count / ac->cfg.channels);
}

static void apply_block_gain(struct audio_compressor* ac, int16_t* samples, size_t count, size_t idx) {
    update_shared_settings(ac);
    update_speech(ac, samples, count);
    apply_gain(ac, samples, count, idx, ac->rise_factor_per_block, ac->release_factor_per_block, 1);
}

/* Слить один готовый блок записи. История хранится по абсолютному номеру в кольце. */
static int drain_block(struct audio_compressor* ac, size_t count) {
    if (reserve_output(ac, count) != 0) return -1;
    int16_t* samples = ac->pending + ac->pending_head * ac->block_samples;
    apply_block_gain(ac, samples, count, ac->blocks_seen - ac->pending_count);
    memcpy(ac->output + ac->output_size, samples, count * sizeof(int16_t));
    ac->output_size += count;
    ac->pending_head = (ac->pending_head + 1) % ac->pending_cap;
    --ac->pending_count;
    return 0;
}

/* Ровно один кадр без output-накопителя; включение общего speech-only режима лениво создаёт VAD. in/out могут совпадать. */
int audio_compressor_process_frame(struct audio_compressor* ac, const int16_t* in, int16_t* out, size_t count) {
    if (!ac || !ac->configured || ac->failed || !in || !out || count != (size_t)ac->block_samples ||
        ac->lookahead_blocks || ac->pending_count || ac->accum_count || ac->pcm_count) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "compressor: invalid streaming frame count=%zu", count);
        return -1;
    }
    memmove(out, in, count * sizeof(int16_t));
    if (audio_compressor_is_enabled(ac)) {
        size_t idx = ac->blocks_seen++;
        ac->block_levels[idx % ac->levels_cap] = compute_block_level(out, count);
        apply_block_gain(ac, out, count, idx);
    } else if (ac->gain_frames || ac->rewind_left) reset_gain_history(ac);
    return 0;
}

int audio_compressor_detected_speech(const struct audio_compressor* ac) {
    return ac && audio_compressor_is_enabled(ac) && ac->vad && ac->vad->speech;
}

int audio_compressor_process_pcm(struct audio_compressor* ac, int16_t* pcm, size_t count) {
    if (!ac || !ac->configured || ac->failed || (!pcm && count) || count % ac->cfg.channels ||
        ac->lookahead_blocks || ac->pending_count || ac->accum_count || ac->output_size) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "compressor: invalid immediate PCM count=%zu", count);
        return -1;
    }
    if (!audio_compressor_is_enabled(ac)) {
        if (ac->pcm_count) { ac->pcm_count = 0; --ac->blocks_seen; }
        if (ac->gain_frames || ac->rewind_left) reset_gain_history(ac);
        return 0;
    }
    const size_t block = ac->block_samples;
    while (count) {
        if (!ac->pcm_count) { ac->pcm_sum_sq = 0; ac->pcm_peak = 0; ++ac->blocks_seen; }
        size_t take = block - ac->pcm_count;
        if (take > count) take = count;
        update_shared_settings(ac);
        // VAD получает полный исходный блок, а кодер сразу получает обработанную часть с прежней меткой времени.
        memcpy(ac->pending + ac->pcm_count, pcm, take * sizeof(*pcm));
        measure_pcm(pcm, take, &ac->pcm_sum_sq, &ac->pcm_peak);
        ac->pcm_count += take;
        size_t idx = ac->blocks_seen - 1;
        ac->block_levels[idx % ac->levels_cap] = block_level(ac->pcm_sum_sq, ac->pcm_peak, ac->pcm_count);
        int complete = ac->pcm_count == block;
        if (complete) { update_speech(ac, ac->pending, block); ac->pcm_count = 0; }
        float seconds = (float)take / ac->cfg.channels / ac->cfg.sample_rate;
        float rise = take == block ? ac->rise_factor_per_block : powf(ac->cfg.rise_rate_per_sec, seconds);
        float release = take == block ? ac->release_factor_per_block : powf(ac->cfg.release_rate_per_sec, seconds);
        apply_gain(ac, pcm, take, idx, rise, release, complete);
        pcm += take; count -= take;
    }
    return 0;
}

int audio_compressor_push(struct audio_compressor* ac, const int16_t* samples, size_t count) {
    if (!ac || !ac->configured || ac->failed || ac->pcm_count || (!samples && count)) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "compressor: invalid recording input"); return -1;
    }
    if (!ac->enabled) {
        if (reserve_output(ac, count) != 0) return -1;
        if (count) memcpy(ac->output + ac->output_size, samples, count * sizeof(int16_t));
        ac->output_size += count;
        return 0;
    }
    while (count) {
        size_t take = (size_t)ac->block_samples - ac->accum_count;
        if (take > count) take = count;
        int16_t* block = ac->pending + ((ac->pending_head + ac->pending_count) % ac->pending_cap) * ac->block_samples;
        memcpy(block + ac->accum_count, samples, take * sizeof(int16_t));
        samples += take; count -= take; ac->accum_count += take;
        if (ac->accum_count == (size_t)ac->block_samples) {
            ac->block_levels[ac->blocks_seen++ % ac->levels_cap] = compute_block_level(block, ac->accum_count);
            ac->accum_count = 0; ++ac->pending_count;
            if (ac->pending_count > (size_t)ac->lookahead_blocks && drain_block(ac, ac->block_samples) != 0) return -1;
        }
    }
    return 0;
}

int audio_compressor_flush(struct audio_compressor* ac) {
    if (!ac || !ac->configured || ac->failed) { DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "compressor: invalid flush"); return -1; }
    if (!ac->enabled) return 0;
    size_t tail = ac->accum_count;
    if (tail) {
        int16_t* block = ac->pending + ((ac->pending_head + ac->pending_count) % ac->pending_cap) * ac->block_samples;
        ac->block_levels[ac->blocks_seen++ % ac->levels_cap] = compute_block_level(block, tail);
        ac->accum_count = 0; ++ac->pending_count;
    }
    while (ac->pending_count) {
        size_t count = tail && ac->pending_count == 1 ? tail : (size_t)ac->block_samples;
        if (drain_block(ac, count) != 0) return -1;
    }
    return 0;
}

const int16_t* audio_compressor_output(const struct audio_compressor* ac) { return ac ? ac->output : NULL; }
size_t audio_compressor_output_size(const struct audio_compressor* ac) { return ac ? ac->output_size : 0; }
void audio_compressor_clear_output(struct audio_compressor* ac) { if (ac) ac->output_size = 0; }
uint32_t audio_compressor_clip_count(const struct audio_compressor* ac) { return ac ? ac->clip_count : 0; }
void audio_compressor_measure(const struct audio_compressor* ac, const int16_t* in, const int16_t* out, size_t count, float levels[4]) {
    int before = 0, after = 0;
    for (size_t i = 0; i < count; ++i) {
        int a = abs((int)in[i]), b = abs((int)out[i]);
        if (a > before) before = a;
        if (b > after) after = b;
    }
    levels[0] = before ? 20.f * log10f(before / 32768.f) : -96.f;
    levels[1] = after ? 20.f * log10f(after / 32768.f) : -96.f;
    levels[2] = audio_compressor_gain_db(ac);
    levels[3] = (float)audio_compressor_detected_speech(ac);
}

float audio_compressor_gain_db(const struct audio_compressor* ac) {
    return audio_compressor_is_enabled(ac) && ac->configured ? 20.0f * log10f(ac->gain_smoothed) : 0.0f;
}
