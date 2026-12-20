#include "timed_aec.h"
#include "debug_config.h"

#include <algorithm>
#include <chrono>
#include <cmath>

namespace aec_test {

int64_t nowUs() {
    return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

TimedAec::TimedAec(bool residual) : m_aec(nullptr), m_history(1024), m_residual(residual) {
    m_aec = speex_aec_create_mc(Rate, Frame, 14400, 1, 1, 2);
    if (m_aec && m_residual && speex_aec_enable_residual(m_aec)) { speex_aec_destroy(m_aec); m_aec = nullptr; }
}
TimedAec::~TimedAec() { speex_aec_destroy(m_aec); }

int TimedAec::applyResidual(int16_t* pcm) {
    return m_residual ? speex_aec_process_residual(m_aec, pcm, Frame) : 0;
}
void TimedAec::resetFilter() {
    if (m_aligned) speex_aec_reset(m_aec);
    m_aligned = false;
}

bool TimedAec::render(AudioChunk block) {
    if (!block.frames || block.frames > ChunkFrames || !block.firstUs) {
        DEBUG_ERROR(DEBUG_CATEGORY_AEC, "aec-test: invalid reference frames=%u time_us=%lld", block.frames, (long long)block.firstUs);
        m_head = m_size = 0;
        m_clock.reset();
        resetFilter();
        return true;
    }
    bool gap = false;
    if (m_size) {
        const auto& last = item(m_size - 1);
        gap = block.gap || block.position != last.position + last.frames || block.route != last.route
            || std::abs(block.firstUs - m_expectedUs) > 20000;
        if (gap) {
            DEBUG_DEBUG(DEBUG_CATEGORY_AEC, "aec-test: reference discontinuity expected=%llu actual=%llu clock_jump_us=%lld gap=%d",
                        (unsigned long long)(last.position + last.frames), (unsigned long long)block.position,
                        (long long)(block.firstUs - m_expectedUs), block.gap);
            m_head = m_size = 0;
            m_clock.reset();
            resetFilter();
        }
    }
    m_expectedUs = block.firstUs + frameUs(block.frames);
    block.firstUs = m_clock.map(block.position, block.firstUs);
    if (m_size == m_history.size()) { m_head = (m_head + 1) % m_history.size(); --m_size; }
    m_history[(m_head + m_size++) % m_history.size()] = block;
    return gap;
}

EchoResult TimedAec::positionAt(int64_t time, size_t& index, double& position) const {
    if (!m_size) return EchoResult::waiting;
    if (time < item(0).firstUs) return EchoResult::referenceMissing;
    while (index + 1 < m_size && item(index + 1).firstUs <= time) ++index;
    const auto& block = item(index);
    const double duration = index + 1 < m_size ? double(item(index + 1).firstUs - block.firstUs) : double(block.frames) * 1000000 / Rate;
    const double offset = (time - block.firstUs) * block.frames / duration;
    if (index + 1 == m_size && offset > block.frames - 0.99) return EchoResult::waiting;
    position = double(block.position - item(0).position) + std::min(offset, double(block.frames - 1) + 0.999);
    return EchoResult::clean;
}

EchoResult TimedAec::process(const int16_t* raw, int64_t firstUs, int offsetUs, bool mayWait, int16_t* out, int16_t* alignedReference) {
    size_t beginIndex = 0;
    double begin = 0, end = 0;
    const auto wanted = firstUs - offsetUs;
    auto match = positionAt(wanted, beginIndex, begin);
    if (match == EchoResult::clean) {
        size_t endIndex = beginIndex;
        match = positionAt(wanted + frameUs(Frame - 1), endIndex, end);
    }
    m_referenceStatus = {!m_size ? "empty" : match == EchoResult::referenceMissing ? "history_too_new" :
                        match == EchoResult::waiting ? "render_not_ready" : "aligned",
                        m_size ? item(0).firstUs : 0, m_size ? item(m_size - 1).firstUs + frameUs(item(m_size - 1).frames) : 0, wanted};
    if (match != EchoResult::clean) {
        if (mayWait && match == EchoResult::waiting) return match;
        resetFilter();
        std::fill_n(out, Frame, 0);
        return EchoResult::referenceMissing;
    }
    const auto origin = item(0).position;
    const double step = (end - begin) / (Frame - 1);
    int16_t localReference[Frame * 2];
    int16_t* ref = alignedReference ? alignedReference : localReference;
    for (unsigned i = 0; i < Frame; ++i) {
        const double pos = begin + step * i;
        const uint64_t sample = origin + uint64_t(pos);
        while (beginIndex + 1 < m_size && item(beginIndex + 1).position <= sample) ++beginIndex;
        const auto& block = item(beginIndex);
        const unsigned j = unsigned(sample - block.position);
        const auto* second = j + 1 < block.frames ? &block.pcm[2 * (j + 1)] :
            beginIndex + 1 < m_size ? item(beginIndex + 1).pcm.data() : &block.pcm[2 * j];
        const double fraction = pos - std::floor(pos);
        for (unsigned ch = 0; ch < 2; ++ch) ref[2 * i + ch] = int16_t(std::lround(block.pcm[2 * j + ch] * (1 - fraction) + second[ch] * fraction));
    }
    speex_aec_feed_playback(m_aec, ref, Frame * 2);
    if (speex_aec_process_capture(m_aec, raw, Frame, out) != Frame) {
        DEBUG_ERROR(DEBUG_CATEGORY_AEC, "aec-test: SpeexDSP failed to process a complete frame");
        resetFilter();
        std::fill_n(out, Frame, 0);
        return EchoResult::error;
    }
    m_aligned = true;
    return EchoResult::clean;
}

} // namespace aec_test
