#include "video_pcm_decoder.h"
#include "../../lib/debug_config.h"

#include <QElapsedTimer>
#include <QScopeGuard>
#include <stdexcept>
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libswresample/swresample.h>
}

namespace {
void requireAudio(int rc, const char* operation) {
    if (rc >= 0) return;
    char message[AV_ERROR_MAX_STRING_SIZE]{};
    av_strerror(rc, message, sizeof(message));
    throw std::runtime_error(std::string(operation) + ": " + message);
}
}

void decodeVideoPcm(std::stop_token stop, const QString& path, const std::function<void(std::shared_ptr<VideoPcm>)>& ready) try {
    AVFormatContext* format = avformat_alloc_context();
    AVCodecContext* decoder = nullptr;
    AVPacket* packet = av_packet_alloc();
    AVFrame* frame = av_frame_alloc();
    SwrContext* swr = nullptr;
    const auto release = qScopeGuard([&] {
        swr_free(&swr);
        av_frame_free(&frame);
        av_packet_free(&packet);
        avcodec_free_context(&decoder);
        avformat_close_input(&format);
    });
    if (!format || !packet || !frame) throw std::bad_alloc();
    format->interrupt_callback = {[](void* p) { return int(static_cast<std::stop_token*>(p)->stop_requested()); }, &stop};
    requireAudio(avformat_open_input(&format, path.toUtf8().constData(), nullptr, nullptr), "open");
    requireAudio(avformat_find_stream_info(format, nullptr), "stream info");
    int index = 0;
    while (index < int(format->nb_streams) && format->streams[index]->codecpar->codec_type != AVMEDIA_TYPE_AUDIO) ++index;
    if (index == int(format->nb_streams)) throw std::runtime_error("missing audio stream");
    const auto* stream = format->streams[index];
    const auto* codec = avcodec_find_decoder(stream->codecpar->codec_id);
    if (!codec) throw std::runtime_error("missing audio decoder");
    decoder = avcodec_alloc_context3(codec);
    if (!decoder) throw std::bad_alloc();
    requireAudio(avcodec_parameters_to_context(decoder, stream->codecpar), "parameters");
    decoder->pkt_timebase = stream->time_base;
    requireAudio(avcodec_open2(decoder, codec, nullptr), "decoder");
    const int rate = decoder->sample_rate, channels = decoder->ch_layout.nb_channels;
    if (rate < 8000 || rate > 192000 || channels < 1 || channels > 2) throw std::runtime_error("unsupported audio format");
    requireAudio(swr_alloc_set_opts2(&swr, &decoder->ch_layout, AV_SAMPLE_FMT_S16, rate, &decoder->ch_layout,
                                    decoder->sample_fmt, rate, 0, nullptr), "converter");
    const AVRational samples{1, rate};
    auto estimate = stream->duration > 0 ? av_rescale_q(stream->duration, stream->time_base, samples)
                                        : av_rescale_q(format->duration, AVRational{1, AV_TIME_BASE}, samples);
    if (stream->duration > 0 && stream->start_time > 0) estimate += av_rescale_q(stream->start_time, stream->time_base, samples);
    auto pcm = std::make_shared<VideoPcm>(rate, channels, estimate);
    std::stop_callback cancel(stop, [&] { pcm->wake.release(); });
    std::vector<int16_t> converted;
    // У MKV метки нередко округлены до мс. Запоминаем по одному пакету в каждом перекрытии.
    // offset отсчитывается от начала окна, поэтому поправка start не требует сдвига данных.
    struct Stamp { int64_t pts = AV_NOPTS_VALUE, offset = 0; };
    struct Edges { Stamp left, right; } edges[2];
    const auto tick = av_rescale_q_rnd(1, stream->time_base, samples, AV_ROUND_UP);
    bool started = false;
    DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "Video PCM decoder: codec=%s rate=%d channels=%d whole=%d capacity=%d",
               codec->name, rate, channels, pcm->whole, pcm->capacity);
    pcm->wake.acquire();
    while (!stop.stop_requested()) {
        const int slot = pcm->filling.load() - VideoPcm::Queued;
        auto& window = pcm->windows[slot];
        // Пока окно в очереди, микшер его не выбирает. После сброса count публикуем только новый префикс.
        window.count.store(0);
        pcm->filling.store(slot);
        const auto& previous = pcm->windows[1 - slot];
        auto& marks = edges[slot];
        marks = {};
        window.start = window.target.load();
        const auto anchor = window.start > previous.start ? edges[1 - slot].right : edges[1 - slot].left;
        const auto sample = previous.start + anchor.offset;
        bool align = tick > 1 && window.start > 0 && anchor.pts != AV_NOPTS_VALUE &&
                     sample >= window.start && sample < window.start + pcm->capacity;
        QElapsedTimer timer;
        timer.start();
        if (started) {
            // Захватываем полсекунды до границы, чтобы декодер восстановил перекрытие AAC.
            const auto preroll = std::max<int64_t>(0, window.start - rate / 2);
            requireAudio(av_seek_frame(format, index, av_rescale_q(preroll, samples, stream->time_base), AVSEEK_FLAG_BACKWARD), "seek");
            avcodec_flush_buffers(decoder);
            swr_close(swr);
        }
        requireAudio(swr_init(swr), "converter init");
        bool draining = false, first = true;
        int64_t cursor = 0;
        int count = 0;
        while (count < pcm->capacity && !stop.stop_requested() && pcm->filling.load() == slot) {
            const int rc = avcodec_receive_frame(decoder, frame);
            if (rc == AVERROR_EOF) break;
            if (rc == AVERROR(EAGAIN)) {
                if (draining) throw std::runtime_error("decoder requested data after EOF");
                const int read = av_read_frame(format, packet);
                if (read == AVERROR_EOF) {
                    draining = true;
                    requireAudio(avcodec_send_packet(decoder, nullptr), "drain");
                } else {
                    requireAudio(read, "read");
                    if (packet->stream_index == index) requireAudio(avcodec_send_packet(decoder, packet), "decode");
                    av_packet_unref(packet);
                }
                continue;
            }
            requireAudio(rc, "receive");
            const auto pts = frame->best_effort_timestamp;
            if (first) {
                first = false;
                if (pts != AV_NOPTS_VALUE) cursor = av_rescale_q(pts, stream->time_base, samples);
                else if (window.start) throw std::runtime_error("missing PTS after seek");
                if (cursor > window.start && window.start) throw std::runtime_error("seek skipped requested PCM");
                // Начальный сдвиг дорожки воспроизводится как тишина.
                count = int(std::clamp<int64_t>(cursor - window.start, 0, pcm->capacity));
                std::fill_n(window.pcm.data(), size_t(count) * channels, 0);
            }
            if (align && pts == anchor.pts) {
                const auto delta = sample - cursor;
                if (std::abs(delta) <= tick && window.start + delta >= 0) {
                    window.start += delta;
                    cursor += delta;
                    DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "Video PCM: matched pts=%lld correction=%lld frames", (long long)pts, (long long)delta);
                } else DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "Video PCM: inconsistent timestamps offset=%lld frames", (long long)delta);
                align = false;
            }
            if (tick > 1 && !pcm->whole && pts != AV_NOPTS_VALUE && cursor >= window.start + rate) {
                const Stamp stamp{pts, cursor - window.start};
                if (marks.left.pts == AV_NOPTS_VALUE) marks.left = stamp;
                if (stamp.offset <= pcm->capacity - rate) marks.right = stamp;
            }
            converted.resize(size_t(frame->nb_samples) * channels);
            auto* out = reinterpret_cast<uint8_t*>(converted.data());
            const int n = swr_convert(swr, &out, frame->nb_samples, (const uint8_t**)frame->extended_data, frame->nb_samples);
            requireAudio(n, "convert");
            const int skip = int(std::clamp<int64_t>(window.start - cursor, 0, n));
            const int take = std::min(n - skip, pcm->capacity - count);
            std::copy_n(converted.data() + skip * channels, take * channels, window.pcm.data() + count * channels);
            cursor += n;
            count += take;
            if (!align) window.count.store(count, std::memory_order_release);
            if (!started && count >= rate / 3) {
                started = true;
                DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "Video PCM: first block ready frames=%d decodeMs=%lld", count, (long long)timer.elapsed());
                ready(pcm);
            }
        }
        if (stop.stop_requested()) return;
        if (pcm->filling.load() != slot) {
            DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "Video PCM: cancelled start=%lld frames=%d/%d decodeMs=%lld next=%lld",
                        (long long)window.start, count, pcm->capacity, (long long)timer.elapsed(),
                        (long long)pcm->windows[pcm->filling.load() - VideoPcm::Queued].target.load());
            continue;
        }
        if (!started && !count) throw std::runtime_error("empty audio track");
        if (align) {
            DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "Video PCM: overlap PTS %lld not found, keeping seek timestamp", (long long)anchor.pts);
            window.count.store(count, std::memory_order_release);
        }
        const bool ended = count < pcm->capacity || pcm->whole;
        if (pcm->whole && count == pcm->capacity)
            DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "Video PCM: duration exceeded estimate, buffer full at %d frames", count);
        if (ended) pcm->frames.store(count ? window.start + count : std::max<int64_t>(0, cursor));
        DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "Video PCM: window start=%lld frames=%d eof=%d decodeMs=%lld",
                    (long long)window.start, count, ended, (long long)timer.elapsed());
        int active = slot;
        const bool idle = pcm->filling.compare_exchange_strong(active, -1);
        if (!started) { started = true; ready(pcm); }
        if (pcm->whole) return;
        if (idle) pcm->wake.acquire();
    }
} catch (const std::exception& e) {
    if (!stop.stop_requested()) {
        DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "Video PCM: decoder failed (%s), using video clock", e.what());
        ready({});
    }
}
