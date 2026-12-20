#include "mp3_network_audio.h"

#include "miniaudio.h"
#include "opus_codec.h"
#include "debug_config.h"
#include "u_async.h"
#include <QThreadPool>
#include <QtEndian>
#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>

namespace Mp3NetworkAudio {

struct Source::State {
    std::mutex lock;
    std::condition_variable cancelSignal;
    uint64_t first;
    std::deque<QByteArray> blocks;
    bool cancelled = false, fault = false;
};

static QByteArray encodeBlock(ma_decoder& decoder, opus_codec_encoder_t* encoder, uint64_t frames) {
    QByteArray block;
    block.reserve(1500);
    for (unsigned i = 0; i < OpusPerBlock; ++i) {
        std::array<int16_t, OpusFrames * 2> pcm{};
        const auto count = std::min<uint64_t>(OpusFrames, frames);
        if (count) {
            ma_uint64 got = 0;
            const auto result = ma_decoder_read_pcm_frames(&decoder, pcm.data(), count, &got);
            if (result != MA_SUCCESS && result != MA_AT_END) {
                DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "MP3 network: decode failed result=%d frames=%llu", result, (unsigned long long)count); return {};
            }
        }
        frames -= count;
        std::array<uint8_t, MaxOpus> packet;
        const int length = opus_codec_encode(encoder, pcm.data(), OpusFrames, packet.data(), packet.size());
        if (length <= 0) return {};
        const auto wire = qToBigEndian(uint16_t(length));
        block.append(reinterpret_cast<const char*>(&wire), 2);
        block.append(reinterpret_cast<const char*>(packet.data()), length);
    }
    return block;
}

Source::Source(QThreadPool& pool, QString path, uint64_t origin, uint64_t end, uint64_t firstBlock) : m_state(std::make_shared<State>()) {
    m_state->first = firstBlock;
    pool.start([state = m_state, path = std::move(path), origin, end, firstBlock] {
        const auto error = [&] { std::lock_guard lock(state->lock); state->fault = true; };
        { std::lock_guard lock(state->lock); if (state->cancelled) return; }
        ma_decoder decoder{};
        const auto config = ma_decoder_config_init(ma_format_s16, 2, Rate);
        const auto result = ma_decoder_init_file_w(path.toStdWString().c_str(), &config, &decoder);
        if (result != MA_SUCCESS) {
            DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "MP3 network: producer open failed path=%s result=%d", qPrintable(path), result); error(); return;
        }
        const auto closeDecoder = std::unique_ptr<ma_decoder, decltype(&ma_decoder_uninit)>(&decoder, ma_decoder_uninit);
        const uint64_t start = origin + firstBlock * BlockFrames;
        if (ma_decoder_seek_to_pcm_frame(&decoder, start) != MA_SUCCESS) {
            DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "MP3 network: producer seek failed frame=%llu", (unsigned long long)start); error(); return;
        }
        const auto encoder = std::unique_ptr<opus_codec_encoder_t, decltype(&opus_codec_encoder_destroy)>(
            opus_codec_encoder_create(Rate, 2), opus_codec_encoder_destroy);
        if (!encoder || opus_codec_encoder_application_set(encoder.get(), OPUS_CODEC_APP_AUDIO) < 0 ||
            opus_codec_encoder_bitrate_set(encoder.get(), 96000) < 0) { error(); return; }
        int delay = 0;
        if (opus_codec_encoder_delay(encoder.get(), &delay) < 0 || delay != PreSkip) {
            DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "MP3 network: unexpected Opus lookahead=%d", delay); error(); return;
        }
        const uint64_t started = get_time_us();
        DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "MP3 network: producer started frame=%llu end=%llu", (unsigned long long)start, (unsigned long long)end);
        for (auto index = firstBlock; origin + index * BlockFrames < end + unsigned(delay); ++index) {
            const uint64_t contentUs = (index - firstBlock) * 100000;
            const uint64_t due = started + (contentUs < 20000000 ? contentUs / 4 : contentUs - 15000000);
            {
                std::unique_lock lock(state->lock);
                const auto now = get_time_us();
                if (now < due) state->cancelSignal.wait_for(lock, std::chrono::microseconds(due - now), [&] { return state->cancelled; });
                if (state->cancelled) return;
            }
            const uint64_t frame = origin + index * BlockFrames;
            auto bytes = encodeBlock(decoder, encoder.get(), frame < end ? std::min(end - frame, BlockFrames) : 0);
            if (bytes.isEmpty()) { error(); return; }
            std::lock_guard lock(state->lock);
            if (state->cancelled) return;
            state->blocks.push_back(std::move(bytes));
            if (state->blocks.size() > MaxBlocks) { state->blocks.pop_front(); ++state->first; }
        }
    });
}

Source::~Source() {
    std::lock_guard lock(m_state->lock);
    m_state->cancelled = true;
    m_state->cancelSignal.notify_one();
}

QByteArray Source::block(uint64_t index) const {
    std::lock_guard lock(m_state->lock);
    return index >= m_state->first && index - m_state->first < m_state->blocks.size() ? m_state->blocks[index - m_state->first] : QByteArray{};
}

uint64_t Source::firstBlock() const { std::lock_guard lock(m_state->lock); return m_state->first; }
bool Source::failed() const { std::lock_guard lock(m_state->lock); return m_state->fault; }

}
