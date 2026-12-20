#include "video_seek.h"
#include "video_frame_image.h"
#include "debug_config.h"

#include <QCache>
#include <QElapsedTimer>
#include <algorithm>
#include <utility>
#include <map>
#include <vector>

#ifdef HAVE_FFMPEG
extern "C" {
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libswscale/swscale.h>
}
#endif

double VideoFrameWindow::position(double ms) const {
    if (marks.isEmpty() || ms <= marks.front().ms) return 0.;
    const auto next = std::upper_bound(marks.cbegin(), marks.cend(), ms, [](double t, Mark m) { return t < m.ms; });
    if (next == marks.cend()) return marks.size() - 1;
    const auto prev = std::prev(next);
    return (prev - marks.cbegin()) + (ms - prev->ms) / (next->ms - prev->ms);
}

double VideoFrameWindow::shifted(double ms, double frames) const {
    const int lastIndex = int(marks.size()) - 1;
    if (lastIndex < 1) return ms + frames * 40.;
    const double mean = double(marks.back().ms - marks.front().ms) / lastIndex;
    if (ms < marks.front().ms || ms > marks.back().ms) return ms + frames * mean;
    const double target = position(ms) + frames;
    if (target <= 0.) return marks.front().ms + target * mean;
    if (target >= lastIndex) return marks.back().ms + (target - lastIndex) * mean;
    const int i = int(target);
    return marks[i].ms + (target - i) * (marks[i + 1].ms - marks[i].ms);
}

bool VideoFrameWindow::covers(double ms, int margin) const {
    return !marks.isEmpty() && (first || (marks.size() > margin && ms >= marks[margin].ms)) &&
           (last || (marks.size() > margin && ms <= marks[marks.size() - 1 - margin].ms));
}

VideoSeek::VideoSeek(QString path, int pixels, QObject* parent)
    : QThread(parent), m_path(std::move(path)), m_pixels(qMax(3, pixels)) {
    qRegisterMetaType<VideoFrameWindow>();
    setObjectName("videoSeekIndex");
}

void VideoSeek::setScaleWidth(int pixels) {
    QMutexLocker lock(&m_mutex);
    pixels = qMax(3, pixels);
    if (pixels == m_pixels) return;
    m_pixels = pixels;
    m_wake.wakeOne();
}

VideoSeek::~VideoSeek() {
    requestInterruption();
    cancel();
    wait();
}

void VideoSeek::request(qint64 ms, bool exact) {
    QMutexLocker lock(&m_mutex);
    m_target = {ms, exact, m_target.serial + 1};
    m_wake.wakeOne();
}

void VideoSeek::cancel() { request(-1); }

void VideoSeek::reserve(qint64 ms, qint64 forecast, int seconds) {
    QMutexLocker lock(&m_mutex);
    ms = ms / 1000 * 1000;
    forecast = forecast / 1000 * 1000;
    if (m_reserve.ms == ms && m_reserve.forecast == forecast && m_reserve.seconds == seconds) return;
    m_reserve = {ms, forecast, seconds, m_reserve.serial + 1};
    m_wake.wakeOne();
}

quint64 VideoSeek::requestFrames(qint64 ms) {
    if (ms >= 0) m_marks->moveTo(ms);
    QMutexLocker lock(&m_mutex);
    m_frames = {ms, false, m_frames.serial + 1};
    m_wake.wakeOne();
    return m_frames.serial;
}

#ifdef HAVE_FFMPEG
namespace {
// PTS хранится без округления в единицах видеопотока. Байтовое смещение пакета не всегда
// является допустимым местом входа в контейнер, поэтому при вытеснении пакета ищем через демультиплексор.
struct Key {
    qint64 pts;
    qint64 offset;
};

struct Packet {
    AVPacket* data;
    explicit Packet(const AVPacket* packet) : data(av_packet_clone(packet)) {}
    ~Packet() { av_packet_free(&data); }
};

// Пакеты приходят в порядке декодирования. DTS задаёт границу, до которой уже известны PTS всех B-кадров.
// В кольцо передаём только упорядоченные метки. При отсутствии надёжных времён остаётся точный декодер.
struct PacketMarks {
    std::map<qint64, bool> pending; // PTS в мс и ключевой признак, обычно 0–3 записи.
    qint64 previous = VideoFrameMarks::None;
    bool first = true, valid = true;
    bool sequential = false; // Только основной проход знает абсолютную позицию после дальнего seek.

    void flush(VideoFrameMarks& cache, qint64 through) {
        while (!pending.empty() && pending.begin()->first <= through) {
            const auto [stamp, key] = *pending.begin();
            pending.erase(pending.begin());
            if (stamp <= previous) { valid = false; break; }
            if (sequential || cache.nearby(stamp))
                cache.add(stamp, key, previous, first, sequential ? VideoFrameMarks::Scan : VideoFrameMarks::Packet);
            first = false;
            previous = stamp;
        }
    }

    void push(VideoFrameMarks& cache, AVPacket* packet, AVRational base) {
        if (!valid) return;
        if (packet->pts == AV_NOPTS_VALUE || (packet->flags & (AV_PKT_FLAG_CORRUPT | AV_PKT_FLAG_DISCARD))) {
            valid = false;
            return;
        }
        const auto ms = [base](int64_t pts) { return av_rescale_q(pts, base, AVRational{1, 1000}); };
        const auto stamp = ms(packet->pts);
        if (!pending.emplace(stamp, bool(packet->flags & AV_PKT_FLAG_KEY)).second) valid = false;
        if (packet->dts != AV_NOPTS_VALUE) flush(cache, ms(packet->dts));
        if (pending.size() > 32) valid = false;
        if (!valid) DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "Video ruler: unreliable packet order near %lldms", (long long)stamp);
    }

    void finish(VideoFrameMarks& cache) {
        if (!valid) return;
        flush(cache, std::numeric_limits<qint64>::max());
        if (valid) cache.finish(previous);
    }
};

// Последовательный scan никогда не перематывается. Для точного поиска по требованию открываем второй reader.
struct Reader {
    VideoFrameMarks& cache;
    double sourceFps = 0; // Для панели, независимо от скорости и интерполяции.
    PacketMarks scanned; // Непрерывный проход основного индексатора, не зависит от разрежения ключей.
    qint64 marginMs = VideoFrameMarks::Margin * 40; // Начальная оценка при 25 fps, для VFR уточняется по PTS.
    explicit Reader(VideoFrameMarks& marks) : cache(marks) {}
    AVFormatContext *scan = nullptr, *lookup = nullptr;
    AVPacket* packet = av_packet_alloc();
    AVFrame *frame = av_frame_alloc(), *selected = av_frame_alloc();
    AVCodecContext* decoder = nullptr;
    int stream = -1;
    AVRational base = {0, 1};
    QByteArray keyMap = QByteArray(256, 0);
    std::vector<Key> keys;
    int pixels = 0;
    qint64 spanMs = 0;
    bool sparse = false;
    VideoFrameWindow window;
    bool appendable = false; // lookup и decoder стоят сразу за последней меткой окна.

    QCache<qint64, Packet> packets{16 * 1024}; // КиБ сжатых ключевых пакетов.
    QCache<qint64, QImage> images{24 * 1024}; // КиБ уже показанных ключей.
    ~Reader() {
        av_frame_free(&frame); av_frame_free(&selected); av_packet_free(&packet);
        avcodec_free_context(&decoder);
        avformat_close_input(&lookup); avformat_close_input(&scan);
    }

    bool open(const QByteArray& file) {
        if (!packet || !frame || !selected || avformat_open_input(&scan, file.constData(), nullptr, nullptr) < 0 ||
            avformat_find_stream_info(scan, nullptr) < 0) return false;
        for (unsigned i = 0; i < scan->nb_streams; ++i) {
            if (scan->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) { stream = int(i); break; }
        }
        if (stream < 0) return false;
        auto* video = scan->streams[stream];
        base = video->time_base;
        const auto fps = av_guess_frame_rate(scan, video, nullptr);
        const auto avg = video->avg_frame_rate;
        const auto rate = avg.num > 0 && avg.den > 0 ? avg : fps;
        if (rate.num > 0 && rate.den > 0) sourceFps = av_q2d(rate);
        if (fps.num > 0 && fps.den > 0) {
            cache.setFrameRate(av_q2d(fps));
            marginMs = std::clamp<qint64>(av_rescale_q(VideoFrameMarks::Margin, av_inv_q(fps), {1, 1000}), 1, 150000);
        }
        // Для форматов, где один пакет может содержать несколько изображений, нужен порядок из декодера.
        const auto id = video->codecpar->codec_id;
        scanned.sequential = true;
        scanned.valid = (id == AV_CODEC_ID_H264 || id == AV_CODEC_ID_HEVC || id == AV_CODEC_ID_MPEG4 || id == AV_CODEC_ID_MJPEG)
                        && (strstr(scan->iformat->name, "mov") || strstr(scan->iformat->name, "matroska"));
        if (scan->duration != AV_NOPTS_VALUE) spanMs = scan->duration / 1000;
        else if (video->duration != AV_NOPTS_VALUE) spanMs = ms(video->duration);
        auto* codec = avcodec_find_decoder(video->codecpar->codec_id);
        if (!codec) return false;
        decoder = avcodec_alloc_context3(codec);
        if (!decoder || avcodec_parameters_to_context(decoder, video->codecpar) < 0) return false;
        decoder->thread_count = 1;
        return avcodec_open2(decoder, codec, nullptr) >= 0;
    }

    qint64 ms(qint64 pts) const { return av_rescale_q(pts, base, AVRational{1, 1000}); }

    // Крайние два ключа остаются всегда. Внутренние группируем по времени, выбирая ближайший
    // к центру каждого участка. При последовательном чтении меняется только последняя пара.
    void thin(size_t first = 1) {
        if (keys.size() <= size_t(pixels) && !sparse) return;
        const qint64 last = ms(keys.back().pts);
        if (!sparse || last > spanMs) {
            if (last > spanMs) spanMs = qMax(qint64(1000), last * 2);
            sparse = true;
            first = 1;
            DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "Video index: sparse mode duration=%lldms pixels=%d", (long long)spanMs, pixels);
        }
        auto position = [this](const Key& k) {
            return qBound(0., double(ms(k.pts)) / qMax(qint64(1), spanMs), 1.) * (pixels - 2);
        };
        for (size_t i = first; i + 2 < keys.size();) {
            const auto a = position(keys[i]), b = position(keys[i + 1]);
            const int bucket = qMin(pixels - 3, int(a));
            if (bucket != qMin(pixels - 3, int(b))) { ++i; continue; }
            // При равном расстоянии оставляем более ранний ключ, как и при поиске.
            const auto drop = i + (a + b < 2 * bucket + 1 ? 0 : 1);
            packets.remove(keys[drop].pts);
            images.remove(keys[drop].pts);
            keys.erase(keys.begin() + drop);
        }
    }

    int readPacket() {
        const int result = av_read_frame(scan, packet);
        if (result == AVERROR_EOF) scanned.finish(cache);
        if (result < 0) return result;
        if (packet->stream_index == stream) scanned.push(cache, packet, base);
        if (packet->stream_index == stream && (packet->flags & AV_PKT_FLAG_KEY) && packet->pts != AV_NOPTS_VALUE) {
            const Key key{packet->pts, packet->pos};
            if (spanMs > 0) {
                const int bit = int(std::clamp(ms(key.pts) * 2048. / spanMs, 0., 2047.));
                keyMap[bit / 8] = char(quint8(keyMap.at(bit / 8)) | (1u << (bit % 8)));
            }
            const bool tail = keys.empty() || key.pts > keys.back().pts;
            if (tail) keys.push_back(key);
            else {
                const auto where = std::lower_bound(keys.begin(), keys.end(), key.pts, [](Key k, qint64 pts) { return k.pts < pts; });
                if (where == keys.end() || where->pts != key.pts) keys.insert(where, key);
            }
            auto* copy = new Packet(packet);
            if (!copy->data) {
                DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "Video index: packet copy failed offset=%lld", (long long)key.offset);
                delete copy;
            } else packets.insert(key.pts, copy, 1 + packet->size / 1024);
            thin(tail && keys.size() > 3 ? keys.size() - 3 : 1);
        }
        av_packet_unref(packet);
        return 0;
    }

    Key find(qint64 target, bool exact) const {
        auto after = std::lower_bound(keys.begin(), keys.end(), target, [this](Key k, qint64 time) { return ms(k.pts) < time; });
        if (after == keys.end()) return keys.back();
        if (after == keys.begin() || ms(after->pts) == target) return *after;
        const auto before = *std::prev(after);
        if (exact || target - ms(before.pts) <= ms(after->pts) - target) return before;
        return *after;
    }

    QImage convert(const AVFrame* source) const {
        const auto size = QSize(source->width, source->height).scaled(640, 360, Qt::KeepAspectRatio);
        auto image = video_frame_image(size.width(), size.height());
        if (image.isNull()) return {};
        auto* scaler = sws_getContext(source->width, source->height, AVPixelFormat(source->format),
                                      image.width(), image.height(), AV_PIX_FMT_RGB24, SWS_BILINEAR, nullptr, nullptr, nullptr);
        if (!scaler) return {};
        uint8_t* pixels[4] = {image.bits()};
        int strides[4] = {int(image.bytesPerLine())};
        const int rows = sws_scale(scaler, source->data, source->linesize, 0, source->height, pixels, strides);
        sws_freeContext(scaler);
        return rows == image.height() ? image : QImage();
    }

    QImage decodeKey(const AVPacket* data) {
        appendable = false;
        avcodec_flush_buffers(decoder);
        if (avcodec_send_packet(decoder, data) < 0) return {};
        int rc = avcodec_receive_frame(decoder, frame);
        if (rc == AVERROR(EAGAIN) && avcodec_send_packet(decoder, nullptr) >= 0) rc = avcodec_receive_frame(decoder, frame);
        return rc == 0 ? convert(frame) : QImage();
    }

    // Отдельная позиция чтения для превью и ленты. Последовательный scan при этом не перемещается.
    bool seekLookup(const QByteArray& file, qint64 start, bool any = false) {
        appendable = false;
        if (!lookup) {
            if (avformat_open_input(&lookup, file.constData(), nullptr, nullptr) < 0 ||
                avformat_find_stream_info(lookup, nullptr) < 0 || stream >= int(lookup->nb_streams)) {
                avformat_close_input(&lookup); return {};
            }
        }
        if ((!any || av_seek_frame(lookup, stream, start, AVSEEK_FLAG_BACKWARD | AVSEEK_FLAG_ANY) < 0) &&
            av_seek_frame(lookup, stream, start, AVSEEK_FLAG_BACKWARD) < 0) return false;
        avcodec_flush_buffers(decoder);
        return true;
    }

    // Произвольный пакет подходит для чтения меток. Небольшой отступ компенсирует перестановку B-кадров.
    template<class Cancelled>
    bool readRange(const QByteArray& file, qint64 from, qint64 to, Cancelled cancelled) {
        if (!scanned.valid || cache.coversRange(from, to)) return scanned.valid;
        const auto start = std::max<qint64>(0, from - marginMs / 4);
        if (!seekLookup(file, av_rescale_q(start, {1, 1000}, base), true)) {
            DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "Video ruler: packet seek failed at %lldms", (long long)start);
            return false;
        }
        PacketMarks pass;
        pass.first = start == 0;
        while (!cancelled() && pass.valid && pass.previous < to) {
            const auto rc = av_read_frame(lookup, packet);
            if (rc == AVERROR_EOF) { pass.finish(cache); break; }
            if (rc < 0) {
                DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "Video ruler: packet read failed at %lldms rc=%d", (long long)from, rc);
                return false;
            }
            if (packet->stream_index == stream) pass.push(cache, packet, base);
            av_packet_unref(packet);
        }
        DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "Video ruler: packets %lld..%lldms through=%lldms valid=%d",
                    (long long)start, (long long)to, (long long)pass.previous, pass.valid);
        return pass.valid;
    }

    // Декодер сам упорядочивает B-кадры и выдаёт задержанные кадры на EOF.
    template<class Cancelled>
    int nextFrame(Cancelled cancelled) {
        while (!cancelled()) {
            int rc = avcodec_receive_frame(decoder, frame);
            if (rc == 0) {
                if (frame->best_effort_timestamp != AV_NOPTS_VALUE) return 0;
                DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "Video index: skipped frame without PTS");
                continue;
            }
            if (rc != AVERROR(EAGAIN)) return rc;
            rc = av_read_frame(lookup, packet);
            if (rc < 0 && rc != AVERROR_EOF) return rc;
            if (rc == 0 && packet->stream_index != stream) { av_packet_unref(packet); continue; }
            rc = avcodec_send_packet(decoder, rc == AVERROR_EOF ? nullptr : packet);
            av_packet_unref(packet);
            if (rc < 0) return rc;
        }
        return AVERROR_EXIT;
    }

    // Точный кадр после остановки мыши либо ключ, сжатые данные которого были вытеснены.
    template<class Cancelled>
    QImage decodeAt(const QByteArray& file, qint64 start, qint64& time, Cancelled cancelled) {
        if (!seekLookup(file, start)) return {};
        av_frame_unref(selected);
        while (!cancelled()) {
            const int rc = nextFrame(cancelled);
            if (rc == AVERROR_EOF) break;
            if (rc < 0) return {};
            const auto stamp = ms(frame->best_effort_timestamp);
            if (stamp <= time || !selected->data[0]) {
                av_frame_unref(selected);
                av_frame_move_ref(selected, frame);
            }
            if (stamp >= time) break;
        }
        if (cancelled() || !selected->data[0]) return {};
        time = ms(selected->best_effort_timestamp);
        return convert(selected);
    }

    // При прямом ходе продолжаем с хвоста. После разворота/скачка ищем ключ до левого края.
    // Частота нужна только для первой оценки отступа. Расстояния на ленте определяют реальные PTS.
    template<class Cancelled>
    bool readWindow(const QByteArray& file, qint64 target, Cancelled cancelled) {
        constexpr int half = VideoFrameWindow::Capacity / 2;
        auto& marks = window.marks;
        const auto fps = av_guess_frame_rate(scan, scan->streams[stream], nullptr);
        qint64 span = fps.num > 0 && fps.den > 0 ? av_rescale_q(half, av_inv_q(fps), AVRational{1, 1000}) : 40 * half;
        bool extend = appendable && window.covers(target) && window.position(target) >= half;
        appendable = false;
        while (!cancelled()) {
            const auto start = qMax<qint64>(0, target - span);
            if (!extend) {
                window = {};
                window.first = start == 0;
                if (!seekLookup(file, av_rescale_q(start, AVRational{1, 1000}, base))) {
                    DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "Video ruler: seek failed start=%lldms target=%lldms", (long long)start, (long long)target);
                    return false;
                }
            }
            int ahead = int(std::count_if(marks.cbegin(), marks.cend(), [target](auto m) { return m.ms > target; }));
            while (ahead < half || (window.first && marks.size() < VideoFrameWindow::Capacity)) {
                const int rc = nextFrame(cancelled);
                if (rc == AVERROR_EXIT) return false;
                if (rc == AVERROR_EOF) { window.last = true; break; }
                if (rc < 0) {
                    DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "Video ruler: read failed target=%lldms rc=%d", (long long)target, rc);
                    return false;
                }
                const auto t = ms(frame->best_effort_timestamp);
                if (!marks.isEmpty() && t <= marks.back().ms) continue;
                if (marks.size() == VideoFrameWindow::Capacity) { marks.removeFirst(); window.first = false; }
                marks.append({t, bool(frame->flags & AV_FRAME_FLAG_KEY)});
                if (t > target) ++ahead;
            }
            if (window.first || marks.size() - ahead >= half) break;
            // Участок VFR с длинными кадрами — захватываем более ранний GOP.
            span = qMin(target, qMax<qint64>(1, span * 2));
            extend = false;
        }
        if (cancelled()) return false;
        if (marks.isEmpty()) {
            DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "Video ruler: no timestamps near %lldms", (long long)target);
            return false;
        }
        appendable = !window.last;
        DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "Video ruler: target=%lldms range=%lld..%lldms frames=%d first=%d last=%d extended=%d",
                    (long long)target, (long long)marks.front().ms, (long long)marks.back().ms, int(marks.size()), window.first, window.last, extend);
        return true;
    }

};
} // namespace
#endif

void VideoSeek::run() {
#ifdef HAVE_FFMPEG
    const auto file = m_path.toUtf8();
    Reader reader(*m_marks);
    if (!reader.open(file)) {
        DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "Video index: cannot open video stream file=%s", file.constData());
        return;
    }
    if (reader.sourceFps > 0) emit sourceRate(reader.sourceFps);
    else DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "Video index: unknown frame rate, hiding FPS badge file=%s", file.constData());
    DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "Video index: background scan started source_fps=%.4f file=%s", reader.sourceFps, file.constData());
    quint64 answered = 0, framesAnswered = 0, reserved = 0;
    bool complete = false, urgent = false;
    QElapsedTimer batch;
    batch.start();
    while (!isInterruptionRequested()) {
        Request target, frames;
        Reserve reserve;
        int pixels;
        {
            QMutexLocker lock(&m_mutex);
            if (complete && m_reserve.serial == reserved && m_target.serial == answered && m_frames.serial == framesAnswered &&
                reader.pixels == m_pixels && !isInterruptionRequested()) m_wake.wait(&m_mutex);
            if (isInterruptionRequested()) break;
            target = m_target;
            frames = m_frames;
            reserve = m_reserve;
            pixels = m_pixels;
        }
        if (reader.pixels != pixels) {
            reader.pixels = pixels;
            if (reader.keys.size() > size_t(pixels)) reader.thin();
            if (complete) emit indexed(reader.keys.empty() ? -1 : reader.ms(reader.keys.back().pts), int(reader.keys.size()));
        }
        const auto through = reader.keys.empty() ? -1 : reader.ms(reader.keys.back().pts);
        const bool pending = target.serial != answered && target.ms >= 0;
        const bool boost = pending && !complete && through < target.ms;
        if (urgent != boost) {
            urgent = boost;
            setPriority(urgent ? NormalPriority : LowPriority);
            DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "Video index: %s scan through=%lldms target=%lldms keys=%zu",
                        urgent ? "accelerated" : "background", (long long)through, (long long)target.ms, reader.keys.size());
        }
        if (!pending) answered = target.serial;
        if (pending && !urgent) {
            auto cancelled = [&] {
                QMutexLocker lock(&m_mutex);
                return m_target.serial != target.serial || isInterruptionRequested();
            };
            answered = target.serial;
            const auto key = reader.keys.empty() ? Key{0, -1} : reader.find(target.ms, target.exact);
            qint64 time = target.exact ? target.ms : reader.ms(key.pts);
            QImage image;
            if (!target.exact) {
                if (const auto* cached = reader.images.object(key.pts)) image = *cached;
                else if (const auto* packet = reader.packets.object(key.pts)) image = reader.decodeKey(packet->data);
            }
            if (image.isNull()) image = reader.decodeAt(file, key.pts, time, cancelled);
            if (!image.isNull() && !target.exact && !reader.images.contains(key.pts))
                reader.images.insert(key.pts, new QImage(image), int(image.sizeInBytes() / 1024) + 1);
            if (cancelled()) continue;
            if (image.isNull()) {
                DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "Video index: frame unavailable target=%lldms offset=%lld exact=%d",
                           (long long)target.ms, (long long)key.offset, target.exact);
            } else {
                DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "Video index: requested=%lldms shown=%lldms offset=%lld exact=%d",
                            (long long)target.ms, (long long)time, (long long)key.offset, target.exact);
                emit ready(target.ms, time, image, target.exact);
            }
            continue;
        }
        if (!pending && frames.serial != framesAnswered) {
            if (frames.ms >= 0) {
                auto cancelled = [&] {
                    QMutexLocker lock(&m_mutex);
                    return isInterruptionRequested() || m_frames.serial != frames.serial || m_target.serial != target.serial;
                };
                QElapsedTimer timer;
                timer.start();
                VideoFrameWindow result;
                const char* source = "cache";
                if (!m_marks->lookup(frames.ms, result)) {
                    source = "packets";
                    // При VFR первая оценка может оказаться слишком короткой.
                    for (auto span = reader.marginMs * 3 / 2; span <= 300000 && !cancelled(); span *= 2) {
                        if (!reader.readRange(file, std::max<qint64>(0, frames.ms - span), frames.ms + span, cancelled)) break;
                        if (m_marks->lookup(frames.ms, result)) break;
                    }
                }
                if (cancelled()) continue;
                if (result.marks.isEmpty()) {
                    auto yieldToVideo = [&] {
                        while (!cancelled() && !m_marks->waitForVideo()) {}
                        return cancelled();
                    };
                    if (yieldToVideo()) continue;
                    if (!m_marks->lookup(frames.ms, result)) {
                        source = "decoder";
                        if (reader.readWindow(file, frames.ms, yieldToVideo)) {
                            result = reader.window;
                            auto previous = VideoFrameMarks::None;
                            for (const auto& mark : result.marks) {
                                const bool first = result.first && previous == VideoFrameMarks::None;
                                m_marks->add(mark.ms, mark.key, previous, first, VideoFrameMarks::Decoder);
                                previous = mark.ms;
                            }
                            if (result.last) m_marks->finish(previous);
                        }
                    }
                }
                if (cancelled()) continue;
                DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "Video ruler: target=%lldms source=%s frames=%d elapsed=%lldms",
                            (long long)frames.ms, source, int(result.marks.size()), (long long)timer.elapsed());
                emit framesReady(frames.serial, result);
            }
            framesAnswered = frames.serial;
            continue;
        }
        // После последовательного прохода добираем только пробелы. Один блок — секунда, затем проверка очереди.
        if (complete && reserve.serial != reserved) {
            if (reserve.seconds && reader.scanned.valid) {
                auto cancelled = [&] {
                    QMutexLocker lock(&m_mutex);
                    return isInterruptionRequested() || m_reserve.serial != reserve.serial ||
                           m_frames.serial != frames.serial || m_target.serial != target.serial;
                };
                const auto radius = reserve.seconds * 1000 + reader.marginMs;
                const auto left = std::min(reserve.ms, reserve.forecast) - radius;
                const auto right = std::max(reserve.ms, reserve.forecast) + radius;
                const int direction = reserve.forecast < reserve.ms ? -1 : 1;
                for (qint64 offset = 0; offset <= radius + std::abs(reserve.forecast - reserve.ms) && !cancelled(); offset += 1000) {
                    for (int side : {direction, -direction}) {
                        const auto t = reserve.ms + offset * side;
                        if (t < 0 || t < left || t > right || (reader.spanMs && t >= reader.spanMs)) continue;
                        if (m_marks->coversRange(t, t + 1000)) continue;
                        auto yieldToVideo = [&] {
                            while (!cancelled() && !m_marks->waitForVideo()) {}
                            return cancelled();
                        };
                        if (yieldToVideo() || !reader.readRange(file, t, t + 1000, yieldToVideo)) break;
                        QThread::msleep(1);
                    }
                }
            }
            reserved = reserve.serial;
            continue;
        }
        if (complete) continue;
        const int rc = reader.readPacket();
        if (rc < 0) {
            complete = true;
            if (rc != AVERROR_EOF) DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "Video index: read stopped result=%d file=%s", rc, file.constData());
            const auto last = reader.keys.empty() ? -1 : reader.ms(reader.keys.back().pts);
            const auto number = m_marks->frameNumber(reader.scanned.previous);
            DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "Video index: complete keys=%zu lastKey=%lldms packets=%dKiB numbered=%lld complete=%d",
                        reader.keys.size(), (long long)last, int(reader.packets.totalCost()), (long long)number.value,
                        rc == AVERROR_EOF && reader.scanned.valid && number.exact);
            if (reader.spanMs > 0) emit keyMapReady(reader.keyMap);
            emit indexed(last, int(reader.keys.size()));
        } else if (!urgent && batch.elapsed() >= 3) {
            // Отдаём время воспроизведению. Новый запрос будит поток немедленно, включая смену направления.
            QMutexLocker lock(&m_mutex);
            if (m_target.serial == answered && !isInterruptionRequested()) m_wake.wait(&m_mutex, 12);
            batch.restart();
        }
    }
    DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "Video index: stopped keys=%zu images=%dKiB", reader.keys.size(), int(reader.images.totalCost()));
#else
    DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "Video index unavailable without FFmpeg");
#endif
}
