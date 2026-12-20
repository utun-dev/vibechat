// Copyright (C) The Mumble Developers. Адаптация AudioInput.cpp, см. LICENSE.mumble.
#include <algorithm>
#include <cmath>

#include <speex/speex_echo.h>
#include <speex/speex_preprocess.h>

#include "debug_config.h"
#include "mumble_echo.h"
#include "speex_ns.h"

namespace voice_dsp {

MumbleEcho::MumbleEcho(unsigned referenceChannels, bool agc) : m_channels(int(referenceChannels)), m_agc(agc) {
    reset();
}

MumbleEcho::~MumbleEcho() { close(); }

void MumbleEcho::close() {
    if (m_pre) speex_preprocess_state_destroy(m_pre);
    if (m_echo) speex_echo_state_destroy(m_echo);
    m_pre = nullptr; m_echo = nullptr;
}

static constexpr int NoiseDb = SPEEX_NS_LIVE_DB, NominalLag = 2, FilterFrames = 10 + NominalLag;

bool MumbleEcho::reset() {
    close();
    m_gain = m_speech = 0;
    m_cancel = m_denoise = true;
    m_echo = speex_echo_state_init_mc(MumbleFrame, MumbleFrame * FilterFrames, 1, m_channels);
    m_pre = speex_preprocess_state_init(MumbleFrame, Rate);
    const int minLoudness = 1000;
    int on = 1, agc = m_agc, rate = Rate, target = 30000, decrease = -60, noise = NoiseDb;
    int maxGain = int(std::floor(20 * std::log10(double(target) / minLoudness)));
    if (!valid() || speex_echo_ctl(m_echo, SPEEX_ECHO_SET_SAMPLING_RATE, &rate) ||
        speex_preprocess_ctl(m_pre, SPEEX_PREPROCESS_SET_ECHO_STATE, m_echo) ||
        speex_preprocess_ctl(m_pre, SPEEX_PREPROCESS_SET_DENOISE, &on) ||
        speex_preprocess_ctl(m_pre, SPEEX_PREPROCESS_SET_NOISE_SUPPRESS, &noise) ||
        speex_preprocess_ctl(m_pre, SPEEX_PREPROCESS_SET_VAD, &on) ||
        speex_preprocess_ctl(m_pre, SPEEX_PREPROCESS_SET_AGC, &agc) ||
        speex_preprocess_ctl(m_pre, SPEEX_PREPROCESS_SET_AGC_TARGET, &target) ||
        speex_preprocess_ctl(m_pre, SPEEX_PREPROCESS_SET_AGC_MAX_GAIN, &maxGain) ||
        speex_preprocess_ctl(m_pre, SPEEX_PREPROCESS_SET_AGC_DECREMENT, &decrease) ||
        speex_preprocess_ctl(m_pre, SPEEX_PREPROCESS_SET_DEREVERB, &on)) {
        DEBUG_ERROR(DEBUG_CATEGORY_AEC, "mumble-aec: Speex init failed frame=%u rate=%u render_channels=%d", MumbleFrame, Rate, m_channels);
        close();
        return false;
    }
    DEBUG_INFO(DEBUG_CATEGORY_AEC, "mumble-aec: Speex ready frame=%u tail_ms=%d render_channels=%d noise_db=%d agc=%d agc_target=%d agc_max_db=%d vad=1",
               MumbleFrame, FilterFrames * 10, m_channels, noise, agc, target, maxGain);
    return true;
}

void MumbleEcho::resetEcho() {
    if (m_echo) speex_echo_state_reset(m_echo);
}

void MumbleEcho::clearHistory() {
    if (m_echo) speex_echo_state_clear_history(m_echo);
}

bool MumbleEcho::process(const MumbleMicFrame& mic, const int16_t* stereo, int16_t* linear, int16_t* clean, bool cancel, bool denoise) {
    if (!valid() || (m_agc && speex_preprocess_ctl(m_pre, SPEEX_PREPROCESS_GET_AGC_GAIN, &m_gain))) {
        DEBUG_ERROR(DEBUG_CATEGORY_AEC, "mumble-aec: Speex unavailable or AGC query failed");
        return false;
    }
    if (cancel != m_cancel) {
        speex_echo_state_reset(m_echo);
        if (speex_preprocess_ctl(m_pre, SPEEX_PREPROCESS_SET_ECHO_STATE, cancel ? m_echo : nullptr)) {
            DEBUG_ERROR(DEBUG_CATEGORY_AEC, "mumble-aec: failed to change residual echo state enabled=%d", cancel); return false;
        }
        m_cancel = cancel;
    }
    if (denoise != m_denoise) {
        int enabled = denoise;
        if (speex_preprocess_ctl(m_pre, SPEEX_PREPROCESS_SET_DENOISE, &enabled)) {
            DEBUG_ERROR(DEBUG_CATEGORY_AEC, "mumble-aec: failed to change postfilter enabled=%d", denoise); return false;
        }
        m_denoise = denoise;
    }
    int noise = NoiseDb - m_gain;
    if (speex_preprocess_ctl(m_pre, SPEEX_PREPROCESS_SET_NOISE_SUPPRESS, &noise)) {
        DEBUG_ERROR(DEBUG_CATEGORY_AEC, "mumble-aec: Speex noise suppression setup failed db=%d", noise);
        return false;
    }
    std::array<int16_t, MumbleFrame> mixed;
    if (cancel && stereo && m_channels == 1) {
        for (unsigned i = 0; i < MumbleFrame; ++i) mixed[i] = (int(stereo[2 * i]) + stereo[2 * i + 1]) / 2;
    }
    if (cancel && stereo) speex_echo_cancellation(m_echo, mic.pcm.data(), m_channels == 1 ? mixed.data() : stereo, linear);
    else std::copy(mic.pcm.begin(), mic.pcm.end(), linear);
    std::copy_n(linear, MumbleFrame, clean);
    speex_preprocess_run(m_pre, clean);
    if (speex_preprocess_ctl(m_pre, SPEEX_PREPROCESS_GET_PROB, &m_speech)) {
        DEBUG_ERROR(DEBUG_CATEGORY_AEC, "mumble-aec: Speex speech probability query failed");
        return false;
    }
    return true;
}

} // namespace voice_dsp
