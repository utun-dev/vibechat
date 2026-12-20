#include "receiver.h"
#include "../src/stream_video_decoder.h"
#include "../src/video_frame_image.h"
#include <QTransform>
#include <QScopeGuard>
#include <algorithm>
#include <map>

namespace Pose {
static AVFrame layout(const Frame& frame) {
    AVFrame view{};
    view.width = frame.size.width();
    view.height = frame.size.height();
    view.linesize[0] = view.linesize[1] = view.width;
    view.format = AV_PIX_FMT_NV12;
    view.colorspace = AVCOL_SPC_SMPTE170M; // Та же матрица BT.601, что у cv::COLOR_YUV2BGR_NV12 в обработчике.
    view.color_range = AVCOL_RANGE_MPEG;
    view.data[0] = reinterpret_cast<uint8_t*>(const_cast<char*>(frame.pixels.constData()));
    view.data[1] = view.data[0] + view.width * view.height;
    return view;
}

bool pack(Frame& frame, const QImage& image) {
    QSize size = image.size();
    if (std::max(size.width(), size.height()) > MaxSide) size.scale(MaxSide, MaxSide, Qt::KeepAspectRatio);
    frame.size = {size.width() & ~1, size.height() & ~1};
    if (frame.size.isEmpty()) { DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "pose empty camera image"); return false; }
    auto rgb = fitLiveRgb32(image, frame.size, true);
    frame.pixels.resize(frame.size.width() * frame.size.height() * 3 / 2);
    frame.pixels.detach();
    auto view = layout(frame);
    if (liveRgbTo420(rgb, view) == view.height) return true;
    DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "pose NV12 conversion failed size=%dx%d", view.width, view.height);
    return false;
}

QImage preview(const Frame& frame, LiveVideoRgbConverter& convert) {
    if (frame.pixels.isEmpty()) return {};
    auto view = layout(frame);
    auto image = video_frame_image(view.width, view.height, true);
    if (!image.isNull() && convert.convert(view, image, 0) >= 0) return image;
    DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "pose preview conversion failed");
    return {};
}

Receiver::Receiver(QString group, QByteArray source, quint64 epoch)
    : group(std::move(group)), source(std::move(source)), epoch(epoch) { start(); }

Receiver::~Receiver() {
    requestInterruption();
    wake.release();
    wait();
}

std::deque<Frame> Receiver::drain() {
    std::lock_guard guard(lock);
    return std::exchange(pending, {});
}

static qint64 pathDelay(uint64_t id) {
    stream_viewer_telemetry sample{};
    if (!gui_stream_telemetry(id, sample)) return -1;
    qint64 path = -1;
    if (sample.chain.count) {
        path = 0;
        for (unsigned i = 0; i < sample.chain.count; ++i) {
            const auto& hop = sample.chain.rows[i];
            if (!hop.rtt_min_us || (hop.flags & (STREAM_TELEMETRY_STALE | STREAM_TELEMETRY_DOWN))) { path = -1; break; }
            path += hop.rtt_min_us / 2;
        }
    }
    if (sample.live_lag_valid) path = std::max(path, qint64(std::min<uint64_t>(60000, sample.live_lag_ms) * 1000));
    return path;
}

void Receiver::run() {
    const auto id = gui_stream_next_id();
    auto notify = [](void* arg) { static_cast<QSemaphore*>(arg)->release(); };
    if (source.size() != 32 || !gui_stream_open(id, group, reinterpret_cast<const uint8_t*>(source.constData()), epoch, notify, &wake, false)) {
        DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "pose viewer open failed id=%llu", (unsigned long long)id);
        return;
    }
    auto* packet = av_packet_alloc();
    auto* decoded = av_frame_alloc();
    auto cleanup = qScopeGuard([&] {
        gui_stream_stop(id);
        av_packet_free(&packet);
        av_frame_free(&decoded);
        DEBUG_INFO(DEBUG_CATEGORY_STREAM, "pose viewer closed id=%llu", (unsigned long long)id);
    });
    if (!packet || !decoded) { DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "pose decoder allocation failed"); return; }
    StreamDecodeDevice device;
    StreamVideoDecoder full;
    LiveVideoRgbConverter converter;
    std::array<StreamStripeDecoder, STREAM_MEDIA_STRIPES_MAX> stripes;
    SourceClock clock;
    uint32_t revision = 0;
    unsigned next = 0;
    uint64_t frameId = 0;
    QImage assembled;
    qint64 path = -1, nextMeasure = 0;
    std::map<int64_t, Frame> timestamps;
    auto reset = [&] {
        for (auto& stripe : stripes) stripe.reset();
        full.reset(); converter.reset(); timestamps.clear();
        next = 0; assembled = {}; revision = 0;
    };
    auto publish = [&](Frame frame, const QImage& image, unsigned rotation) {
        if (frame.time < 0 || !pack(frame, rotation ? image.transformed(QTransform().rotate(rotation)) : image)) return;
        std::lock_guard guard(lock);
        if (pending.size() >= 4) {
            DEBUG_TRACE(DEBUG_CATEGORY_STREAM, "pose dropping late preview id=%llu", (unsigned long long)id);
            pending.pop_front();
        }
        pending.push_back(std::move(frame));
    };
    auto decode = [&](const StreamRecord& r) -> int {
        const auto& f = r.format;
        if (f.revision != revision) { reset(); revision = f.revision; }
        if (qint64(r.readyMono) >= nextMeasure) {
            path = pathDelay(id);
            nextMeasure = qint64(r.readyMono) + STREAM_LATENCY_PERIOD_US;
        }
        auto stamp = [&] { return clock.stamp(r.pts, r.timing, r.readyMono, r.readyUnix, path); };
        if (f.stripes) {
            if (r.flags & STREAM_MEDIA_ABORT_PREVIOUS) next = 0;
            if (r.stripe != next || next >= stripes.size() || (next && r.frameId != frameId)) return AVERROR_INVALIDDATA;
            if (!next) {
                assembled = video_frame_image(f.width, f.height, true);
                frameId = r.frameId;
            }
            if (assembled.isNull()) return AVERROR(ENOMEM);
            const int top = next ? f.stripe_y[next - 1] : 0;
            const int bottom = next + 1 == f.stripes ? f.height : f.stripe_y[next];
            const int rc = stripes[next].decode(&device, id, r, packet, decoded, assembled, top, bottom-top, nullptr);
            if (rc < 0) return rc;
            if (++next == f.stripes) { publish(stamp(), assembled, f.rotation); next = 0; }
            return 0;
        }
        const auto* bytes = reinterpret_cast<const uint8_t*>(r.data.constData());
        const uint8_t* config = nullptr;
        size_t length = r.data.size(), configSize = 0;
        if ((r.flags & STREAM_MEDIA_KEY) && stream_media_key_parse(bytes, length, &config, &configSize, &bytes, &length) != STREAM_OK)
            return AVERROR_INVALIDDATA;
        if (!full) {
            if (!(r.flags & STREAM_MEDIA_KEY)) return 0;
            int rc = full.open(&device, id, f, config, configSize, -1, int64_t(f.width+128) * (f.height+128));
            if (rc < 0) return rc;
        }
        int rc = av_new_packet(packet, int(length));
        if (rc < 0) return rc;
        std::memcpy(packet->data, bytes, length);
        packet->pts = packet->dts = r.pts;
        rc = full.send(packet);
        av_packet_unref(packet);
        if (rc < 0) return rc;
        timestamps[r.pts] = stamp();
        if (timestamps.size() > 32) return AVERROR_INVALIDDATA;
        while ((rc = full.receive(decoded)) == 0) {
            auto release = qScopeGuard([&] { av_frame_unref(decoded); });
            auto it = timestamps.find(decoded->best_effort_timestamp);
            if (it == timestamps.end() || decoded->width != f.width || decoded->height != f.height
                || (decoded->flags & AV_FRAME_FLAG_CORRUPT)) return AVERROR_INVALIDDATA;
            auto image = video_frame_image(f.width, f.height, true);
            if (image.isNull()) return AVERROR(ENOMEM);
            if ((rc = full.download(decoded)) < 0 || (rc = converter.convert(*decoded, image, 0)) < 0) return rc;
            publish(it->second, image, f.rotation);
            timestamps.erase(it);
        }
        return rc == AVERROR(EAGAIN) ? 0 : rc;
    };
    DEBUG_INFO(DEBUG_CATEGORY_STREAM, "pose video viewer started id=%llu", (unsigned long long)id);
    std::deque<StreamRecord> batch;
    while (!isInterruptionRequested()) {
        if (!gui_stream_pull_batch(id, batch, -1, 16, -1, true)) { wake.tryAcquire(1, 100); continue; }
        while (!batch.empty() && !isInterruptionRequested()) {
            auto r = std::move(batch.front()); batch.pop_front();
            if (r.kind == StreamRecordKind::Closed || r.kind == StreamRecordKind::End || r.kind == StreamRecordKind::VideoEnd) {
                DEBUG_WARN(DEBUG_CATEGORY_STREAM, "pose video ended id=%llu reason=%d", (unsigned long long)id, r.reason);
                return;
            }
            if (r.kind == StreamRecordKind::Gap || r.kind == StreamRecordKind::VideoReset) {
                DEBUG_WARN(DEBUG_CATEGORY_STREAM, "pose viewer gap id=%llu reason=%d", (unsigned long long)id, r.reason);
                reset(); clock = {}; continue;
            }
            if (r.kind != StreamRecordKind::Video) continue;
            const int rc = decode(r);
            if (rc >= 0) continue;
            DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "pose decoder resync id=%llu pts=%llu error=%d", (unsigned long long)id, (unsigned long long)r.pts, rc);
            full.fallBack("pose video", rc);
            reset(); batch.clear();
            if (!gui_stream_resync(id)) { DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "pose resync failed"); return; }
        }
    }
}
}
