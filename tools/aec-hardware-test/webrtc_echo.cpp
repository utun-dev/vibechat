#include "webrtc_echo.h"

#include "debug_config.h"
#include "timed_aec.h"

#ifdef AEC_TEST_HAVE_WEBRTC
#include "api/audio/audio_processing.h"
#endif

namespace aec_test {

#ifdef AEC_TEST_HAVE_WEBRTC

struct WebRtcEcho::Impl {
    rtc::scoped_refptr<webrtc::AudioProcessing> apm;
    const webrtc::StreamConfig capture{Rate, 1}, render{Rate, 2};
    std::array<int16_t, MumbleFrame * 2> reverseOutput{};
    bool initialized = false;
};

bool WebRtcEcho::available() { return true; }

WebRtcEcho::WebRtcEcho(bool agc) : m(std::make_unique<Impl>()) {
    webrtc::AudioProcessing::Config config;
    config.pipeline.multi_channel_render = true;
    config.high_pass_filter.enabled = true;
    config.echo_canceller.enabled = true;
    config.echo_canceller.mobile_mode = false;
    config.noise_suppression.enabled = true;
    config.noise_suppression.level = webrtc::AudioProcessing::Config::NoiseSuppression::kModerate;
    config.gain_controller2.enabled = agc;
    config.gain_controller2.adaptive_digital.enabled = agc;
    m->apm = webrtc::AudioProcessingBuilder().SetConfig(config).Create();
    if (reset()) DEBUG_INFO(DEBUG_CATEGORY_AEC, "webrtc-aec: APM 2.1 ready aec3=1 ns=moderate hpf=1 agc2=%d rate=%u "
                            "frame=%u render=2 capture=1 pcm_offset_frames=%u", agc, Rate, MumbleFrame, captureDelayFrames());
}

bool WebRtcEcho::valid() const { return m->initialized; }

bool WebRtcEcho::reset() {
    m->initialized = false;
    if (!m->apm) {
        DEBUG_ERROR(DEBUG_CATEGORY_AEC, "webrtc-aec: cannot create AudioProcessing");
        return false;
    }
    const webrtc::ProcessingConfig streams = {{m->capture, m->capture, m->render, m->render}};
    const int rc = m->apm->Initialize(streams);
    m->initialized = rc == webrtc::AudioProcessing::kNoError;
    if (!m->initialized) DEBUG_ERROR(DEBUG_CATEGORY_AEC, "webrtc-aec: Initialize failed rc=%d", rc);
    return m->initialized;
}

bool WebRtcEcho::process(const MumbleMicFrame& mic, const int16_t* stereo, int16_t* clean) {
    if (!valid()) return false;
    auto& apm = *m->apm;
    const int reverse = apm.ProcessReverseStream(stereo, m->render, m->render, m->reverseOutput.data());
    if (reverse != webrtc::AudioProcessing::kNoError) {
        DEBUG_ERROR(DEBUG_CATEGORY_AEC, "webrtc-aec: reverse failed rc=%d", reverse);
        return false;
    }
    // AEC3 имеет собственный оценщик задержки. Блоки уже согласованы относительно очередей устройств.
    const int capture = apm.ProcessStream(mic.pcm.data(), m->capture, m->capture, clean);
    if (capture != webrtc::AudioProcessing::kNoError) {
        DEBUG_ERROR(DEBUG_CATEGORY_AEC, "webrtc-aec: capture failed rc=%d", capture);
        return false;
    }
    return true;
}

WebRtcEchoStats WebRtcEcho::stats() const {
    if (!valid()) return {};
    const auto stats = m->apm->GetStatistics();
    return {stats.delay_ms, stats.echo_return_loss, stats.echo_return_loss_enhancement};
}

#else

struct WebRtcEcho::Impl {};

bool WebRtcEcho::available() { return false; }
WebRtcEcho::WebRtcEcho(bool) { DEBUG_ERROR(DEBUG_CATEGORY_AEC, "webrtc-aec: profile unavailable (build with WebRTC support)"); }
bool WebRtcEcho::valid() const { return false; }
bool WebRtcEcho::reset() { return false; }
bool WebRtcEcho::process(const MumbleMicFrame&, const int16_t*, int16_t*) { return false; }
WebRtcEchoStats WebRtcEcho::stats() const { return {}; }

#endif

WebRtcEcho::~WebRtcEcho() = default;

} // namespace aec_test
