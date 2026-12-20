#include "music_stream.h"
#include "debug_config.h"
#include <QElapsedTimer>

namespace Music {
Stream::Stream(QString directory) : worker([this, directory](std::stop_token stop) {
    try {
        run(stop, directory);
    } catch (const std::exception& e) {
        fault = true;
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "Music analyzer: worker failed: %s", e.what());
    }
}) {}
Stream::~Stream() {
    worker.request_stop();
    wake = true; wake.notify_one();
}

void Stream::reset() {
    ++session;
    firstUs = nextUs = 0;
    block.session = session; block.index = 0; filled = rejected = 0;
    detector = {};
}
void Stream::clear() {
    audio.reset(); lost = 0;
    reset();
}

Mp3SpectrumTap::Observer Stream::observer() {
    return {this, [](void* ctx, const float* p, unsigned n, int64_t us, uint64_t gen, bool missing) noexcept {
        static_cast<Stream*>(ctx)->copy(missing ? nullptr : p, nullptr, n, 2, us, gen, false);
    }};
}

void Stream::microphone(const int16_t* pcm, unsigned frames, int channels, int64_t timeUs, uint64_t id, bool gap) noexcept {
    copy(nullptr, pcm, frames, channels, timeUs, id, gap);
}

void Stream::copy(const float* stereo, const int16_t* mic, unsigned frames, int channels, int64_t us, uint64_t epoch, bool gap) noexcept {
    if ((!stereo && !mic) || (channels != 1 && channels != 2)) { lost += frames; return; }
    Input b;
    b.epoch = epoch; b.gap = gap;
    for (unsigned i = 0; i < frames; i += b.frames) {
        b.at = us + int64_t(i) * 1000000 / 48000;
        b.frames = std::min(frames - i, 960u);
        if (stereo) std::copy_n(stereo + 2*i, b.frames * 2, b.data.begin());
        else for (unsigned j = 0; j < b.frames; ++j) {
            b.data[j*2] = mic[(i+j)*channels] / 32768.f;
            b.data[j*2+1] = mic[(i+j)*channels + channels-1] / 32768.f;
        }
        if (!audio.push(b)) { lost += frames - i; break; }
        b.gap = false;
    }
}

void Stream::drain(const std::function<void()>& newSegment, const std::function<void(const DrumFrame&)>& drums,
                   const std::function<void(const Result&)>& result) {
    Input b;
    if (unsigned missing = lost.exchange(0)) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "Music analyzer: input discontinuity, lost_frames=%u queued=%zu", missing, audio.size());
        for (auto n = audio.size(); n && audio.pop(b); --n) {}
        reset(); newSegment();
    }
    for (auto n = audio.readable(); n && audio.pop(b); --n) {
        if (!firstUs || b.epoch != route || b.gap || std::abs(b.at - nextUs) > 90000) {
            if (firstUs) DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "Music analyzer: new segment, delta_us=%lld gap=%d", (long long)(b.at - nextUs), b.gap);
            reset(); newSegment();
            firstUs = b.at; route = b.epoch;
        }
        // Обновляем привязку к часам устройства, чтобы расхождение частот не копилось за длинный трек.
        firstUs = b.at - block.index * 20000 - filled * 1000000LL / 48000;
        nextUs = b.at + b.frames * 1000000LL / 48000;
        for (unsigned i = 0; i < b.frames;) {
            const unsigned take = std::min(b.frames - i, Chunk - filled % Chunk);
            std::copy_n(b.data.begin() + 2*i, take * 2, block.data.begin() + 2*filled);
            i += take; filled += take;
            if (filled % Chunk) continue;
            const auto at = b.at + (int64_t(i) - Chunk) * 1000000 / 48000;
            drums(detector.feed(block.data.data() + (filled - Chunk) * 2, at));
            if (filled != 960) continue;
            block.features = detector.take();
            if (loaded && !fault) {
                if (!work.push(block)) {
                    if (rejected++ % 250 == 0)
                        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "Music analyzer: model queue full at column=%lld rejected=%u", (long long)block.index, rejected);
                } else if (rejected) {
                    DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "Music analyzer: model queue recovered after %u lost columns, resyncing", rejected);
                    rejected = 0;
                }
            }
            if (!wake.exchange(true)) wake.notify_one();
            ++block.index; filled = 0;
        }
    }
    Result r;
    while (output.pop(r)) if (r.session == session) result(r);
}

void Stream::run(std::stop_token stop, const QString& directory) {
    Models models(directory, true);
    std::unique_ptr<Processor> processor;
    Block b;
    Result r;
    int64_t origin = 0, expected = 0, nextResult = 0, nextReport = 0;
    int64_t skipped = 0;
    loaded = true;
    while (!stop.stop_requested()) {
        if (!work.pop(b)) {
            wake.wait(false);
            wake = false;
            continue;
        }
        if (!processor || b.session != r.session || expected != b.index) {
            processor = std::make_unique<Processor>(models);
            r.session = b.session; origin = nextResult = nextReport = b.index;
            skipped = 0;
            DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "Music analyzer: new PCM segment id=%llu first=%lld", (unsigned long long)b.session, (long long)origin);
        }
        expected = b.index + 1;
        QElapsedTimer timer;
        timer.start();
        // Если следующий пакет уже целиком в очереди, прогоняем ритм без дорогого разделения.
        if (!processor->feed(b.data.data(), b.features, r, work.size() >= r.columns.size())) continue;
        r.processingMs = timer.nsecsElapsed() / 1e6f;
        r.index += origin;
        r.grid.zero += origin * .02;
        r.grid.last += origin * .02;
        if (!output.push(r)) DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "Music analyzer: display queue full");
        if (r.index > nextResult) {
            if (!skipped) DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "Music analyzer: slow separation, skipping stale levels at column=%lld, pulse kept",
                                     (long long)nextResult);
            skipped += r.index - nextResult;
        }
        nextResult = r.index + r.columns.size();
        if (r.index >= nextReport) {
            if (skipped) DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "Music analyzer: skipped %lld ms of levels due to backlog", (long long)skipped * 20);
            skipped = 0;
            nextReport = r.index + 252;
            DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "Music analyzer: column=%lld bpm=%.2f drive=%.0f arousal=%.2f phase=%d model_ms=%.1f pending=%zu",
                        (long long)r.index, r.grid.period ? 60 / r.grid.period : 0, r.columns.back().motion.drive,
                        r.columns.back().motion.arousal, int(r.columns.back().motion.phase), r.processingMs, work.size());
        }
    }
}
}
