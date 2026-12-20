#include "video_scrub_audio.h"
#include "debug_config.h"
#include "../../../src/call/paul_stretch.h"

VideoScrubAudio::VideoScrubAudio(const int16_t* pcm, int64_t frames, int rate, int channels)
    : m_spectrum(std::make_unique<PaulStretch>(rate <= 24000 ? 2048 : rate <= 48000 ? 4096 : 8192, channels)),
      m_pcm(pcm), m_frames(frames), m_rate(rate), m_channels(channels),
      m_overlap(std::max(1, rate * 18 / 1000)), m_hop(std::max(1, rate * 30 / 1000)), m_offset(m_hop) {
    if (!m_spectrum->forward.fft || !m_spectrum->inverse.fft) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "Video stretch: FFT init failed, using repeat");
        m_spectrum.reset();
    }
}

VideoScrubAudio::~VideoScrubAudio() = default;

void VideoScrubAudio::reset(VideoAudioMode mode) {
    m_mode = mode == VideoAudioMode::Stretch && !m_spectrum ? VideoAudioMode::Repeat : mode;
    m_part = 0;
    m_current = m_tail = m_anchor = -1;
    m_offset = m_hop;
    m_level = 0;
    m_release[0] = m_release[1] = m_last[0] = m_last[1] = 0;
    if (m_mode == VideoAudioMode::Stretch) {
        m_spectrum->reset();
    }
}

void VideoScrubAudio::scratch(float* output, uint64_t count, const float* steps) {
    const auto anchor = position();
    const double speed = m_speed.load(std::memory_order_relaxed);
    const double smooth = std::min(1., 500. / m_rate);
    if (m_anchor < 0) { m_head = anchor; m_step = speed; }
    // При заданном темпе рассинхрон тиков GUI и блоков PCM не должен модулировать высоту тона.
    double step = speed;
    if (anchor != m_anchor) {
        const double error = anchor - m_head;
        if (std::abs(error) > m_rate * .05 * std::max(1., std::abs(speed))) {
            for (int ch = 0; ch < m_channels; ++ch) m_release[ch] = m_last[ch];
            m_head = anchor;
            m_level = 0;
        } else if (speed && m_jog.load(std::memory_order_relaxed)) {
            step += std::clamp(error / (.05 * m_rate), -std::abs(speed) * .2, std::abs(speed) * .2);
        }
        DEBUG_TRACE(DEBUG_CATEGORY_MEDIA, "Scratch: rate=%.4fx step=%.4fx error=%.2fms", speed, step, error * 1000. / m_rate);
        m_anchor = anchor;
    }
    for (uint64_t i = 0; i < count; ++i) {
        // На выбеге траектория уже сглажена. Повторный фильтр внёс бы задержку и сместил переход через ноль.
        if (steps) m_step = steps[i];
        else m_step += (step - m_step) * smooth;
        const bool moving = steps ? steps[i] != 0 : speed != 0;
        const bool valid = m_head >= 0 && m_head < m_frames;
        m_level += float(((valid && moving ? 1. : 0.) - m_level) * smooth);
        if (!moving && m_level < 1e-6f) m_level = m_step = 0;
        if (output) {
            const auto idx = int64_t(m_head);
            const float mix = float(m_head - idx);
            for (int ch = 0; ch < m_channels; ++ch) {
                const float a = sample(idx, 0, ch), b = sample(idx, 1, ch);
                const float value = valid ? (a + mix * (b - a)) * (m_level / 32768.f) : 0.f;
                if (!valid && m_level > 0) { m_release[ch] = m_last[ch]; }
                m_release[ch] *= float(1. - smooth);
                if (std::abs(m_release[ch]) < 1e-6f) m_release[ch] = 0;
                *output++ = m_last[ch] = value + m_release[ch];
            }
        }
        m_head += m_step;
    }
}

void VideoScrubAudio::stretch(float* output, uint64_t count) {
    bool valid = false;
    m_spectrum->render(output, count, m_channels, [&] {
        const auto center = position();
        valid = center < m_frames;
        return center;
    }, [&](int64_t index, int ch) { return valid ? sample(index, 0, ch) : 0.f; });
}
