#include "stream_latency_report.h"
#include "../../../lib/debug_config.h"
#include "../../../src/stream/stream_proto.h"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <string>
#include <system_error>
#include <utility>

namespace {
using Report = StreamLatencyReport;
constexpr uint64_t LatestValidUs = 2000000;
constexpr const char* stageNames[] = {
    "total", "capture", "input_wait", "encode", "pack", "delivery", "decode_wait", "decode", "prepare", "write_wait", "output"
};
constexpr const char* eventNames[] = {
    "underrun", "audio_recovered", "pcm_waiting", "plc", "gap", "stream_recovered", "clock_lost", "device_timing_lost", "closed"
};
static_assert(sizeof(stageNames) / sizeof(*stageNames) == Report::StageCount);
static_assert(sizeof(eventNames) / sizeof(*eventNames) == STREAM_LATENCY_EVENT_COUNT);

const char* reasonName(unsigned kind, int reason) {
    switch (kind) {
    case STREAM_LATENCY_UNDERRUN: return reason == 1 ? "server_underflow" : reason == 2 ? "native_xrun" : "queue_empty";
    case STREAM_LATENCY_AUDIO_RECOVERED: return reason == 1 ? "pcm_arrived_late" : reason == 2 ? "device_wait" : "unknown";
    case STREAM_LATENCY_PCM_WAITING: return reason == 1 ? "pcm_ready_before_empty" : reason == 2 ? "pcm_ready_after_empty" : "unknown";
    case STREAM_LATENCY_PLC: return "missing_packet";
    case STREAM_LATENCY_GAP: return reason == STREAM_EXPIRED ? "buffer_expired" : reason == STREAM_GAP ? "media_gap" : "audio_pts_jump";
    case STREAM_LATENCY_CLOCK_LOST: return reason == 1 ? "source_clock" : reason == 2 ? "viewer_clock" : "clock_delta";
    case STREAM_LATENCY_DEVICE_TIMING_LOST: return "device_snapshot_stale";
    default: return "none";
    }
}

int64_t elapsed(uint64_t from, uint64_t to) {
    return from && to >= from && to - from <= STREAM_LATENCY_LIMIT_US ? (int64_t)(to - from) : -1;
}

std::string pathSummary(const stream_telemetry& chain, stream_address viewer) {
    std::string result;
    for (unsigned i = 0; i < chain.count; ++i) {
        const auto& row = chain.rows[i];
        const auto& next = i + 1 < chain.count ? chain.rows[i + 1].node : viewer;
        const bool current = !(row.flags & (STREAM_TELEMETRY_STALE | STREAM_TELEMETRY_DOWN));
        auto ms = [&](uint32_t us, bool known) { return current && known ? std::to_string((uint64_t(us) + 500) / 1000) : "-"; };
        auto order = current && (row.flags & STREAM_TELEMETRY_ORDER_KNOWN) ? row.flags & STREAM_TELEMETRY_ORDERED ? "1" : "0" : "-";
        auto loss = current && (row.flags & STREAM_TELEMETRY_LOSS) ? std::to_string(row.loss_permille) : "-";
        char edge[22];
        std::snprintf(edge, sizeof(edge), " %08llx>%08llx=", (unsigned long long)stream_read_be(row.node.ed, 4),
                      (unsigned long long)stream_read_be(next.ed, 4));
        result += edge + ms(row.rtt_min_us, row.rtt_min_us) + ".." + ms(row.rtt_max_us, row.rtt_max_us) + "/"
            + ms(row.jitter_us, row.flags & STREAM_TELEMETRY_JITTER) + "/" + order + "/" + loss;
    }
    return result;
}

Report::Snapshot stages(Report::Track track, const stream_latency_sample& s, uint64_t now) {
    const auto& t = s.source;
    Report::Snapshot data{{}, now, s.pts, s.generation};
    auto& d = data.us;
    d[Report::Capture] = t.capture == STREAM_LATENCY_NO_CAPTURE ? -1 : (int64_t)t.capture;
    d[Report::InputWait] = t.wait; d[Report::Encode] = t.process; d[Report::Pack] = t.pack;
    d[Report::Delivery] = elapsed(t.packed_unix, s.ready_unix);
    d[Report::DecodeWait] = elapsed(s.ready_mono, s.decode_begin);
    d[Report::Decode] = elapsed(s.decode_begin, s.decoded);
    d[Report::Prepare] = elapsed(s.decoded, s.prepared);
    d[Report::WriteWait] = elapsed(s.prepared, s.written);
    d[Report::Output] = elapsed(s.written, s.output);
    const int64_t viewer = elapsed(s.ready_mono, s.output);
    d[Report::Total] = -1;
    if (d[Report::Capture] >= 0 && d[Report::Delivery] >= 0 && viewer >= 0 && (track == Report::Video || t.shift != STREAM_LATENCY_NO_SHIFT))
        d[Report::Total] = d[Report::Capture] + t.wait + t.process + t.pack + d[Report::Delivery] + viewer;
    return data;
}

template<size_t Capacity = 128> struct Distribution {
    std::array<int64_t, Capacity> values;
    unsigned size = 0;
    void add(int64_t us) {
        if (us >= 0 && size < values.size()) values[size++] = us;
    }
};

struct Incident {
    uint64_t generation = 0, first = 0, last = 0, duration = 0, frames = 0;
    unsigned count = 0;
    int firstReason = 0, lastReason = 0;
    void add(const stream_latency_event& e) {
        if (!count) { first = e.at; firstReason = e.reason; }
        else frames += e.frames;
        last = e.at; ++count; duration = std::max(duration, e.duration); lastReason = e.reason;
    }
};
void logFrame(uint64_t id, uint64_t epoch, const char* role, const StreamVideoTrace& f) {
    const auto base = f.deadline ? f.deadline : f.ready;
    auto offset = [&](int64_t t) { return t ? std::to_string(t - base) : "?"; };
    DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO,
        "video pipeline id=%llu epoch=%llx %s frame=%llu pts=%lld revision=%u generation=%llu deadline_us=%lld "
        "lead_us=%lld relative_to=%s ready=%s alarm=%s woke=%s selected=%s uploaded=%s present=%s end=%s minimum=%s hold=%s predicted_pts=%lld "
        "image_submission_us=%lld gpu_wait_us=%lld retries=%u present_us=%lld queue=%u reserve_us=%lld target_us=%lld tempo=%d",
        (unsigned long long)id, (unsigned long long)epoch, role, (unsigned long long)f.frame, (long long)f.pts, f.revision,
        (unsigned long long)f.generation, (long long)f.deadline, (long long)f.lead, f.deadline ? "deadline_us" : "ready_us",
        offset(f.ready).c_str(), offset(f.alarm).c_str(), offset(f.woke).c_str(), offset(f.selected).c_str(),
        offset(f.upload).c_str(), offset(f.begin).c_str(), offset(f.end).c_str(), offset(f.minimum).c_str(), offset(f.hold).c_str(),
        (long long)f.predicted, (long long)(f.begin - f.ready), (long long)f.gpuWait, f.retries, (long long)(f.end - f.begin),
        f.queued, (long long)f.reserve, (long long)f.target, f.tempo);
    for (unsigned i = 0; i < f.count; ++i) {
        const auto& s = f.stripes[i];
        const auto& t = s.source;
        const auto delivery = elapsed(t.packed_unix, s.utc);
        auto source = [&](uint32_t us) { return t.present && us != STREAM_LATENCY_NO_CAPTURE ? std::to_string(us) : "?"; };
        DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO,
            "video path id=%llu epoch=%llx %s frame=%llu stripe=%u/%u seq=%llu..%llu "
            "duration_us capture=%s input_wait=%s encode=%s pack=%s delivery_est=%s "
            "relative_us received=%s indexed=%s requested=%s prepared=%s pulled=%s decode_begin=%s decoded=%s done=%s",
            (unsigned long long)id, (unsigned long long)epoch, role, (unsigned long long)f.frame, i + 1, f.count,
            (unsigned long long)s.first, (unsigned long long)s.last, source(t.capture).c_str(), source(t.wait).c_str(),
            source(t.process).c_str(), source(t.pack).c_str(), delivery < 0 ? "?" : std::to_string(delivery).c_str(),
            offset(s.received).c_str(), offset(s.index).c_str(), offset(s.requested).c_str(), offset(s.prepared).c_str(), offset(s.pulled).c_str(),
            offset(s.begin).c_str(), offset(s.decoded).c_str(), offset(s.done).c_str());
    }
}

struct VideoHistory {
    struct Pair { StreamVideoTrace prev, cur; StreamVideoGap gap; };
    StreamVideoTrace previous;
    Pair worst;
    uint64_t since = 0;
    unsigned repeats = 0;
    static int64_t delay(const StreamVideoGap& gap) { return gap.forced() + gap.dispatch; }

    void print(uint64_t id, uint64_t epoch, const Pair& pair, unsigned repeated) {
        const auto& [p, f, g] = pair;
        DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO,
            "video plan gap id=%llu epoch=%llx generation=%llu prev=%llu frame=%llu pts_step_us=%lld ready_step_us=%lld submit_step_us=%lld "
            "forced_us=%lld previous_output_us=%lld min_gap_us=%lld input_us=%lld decode_path_us=%lld unknown_us=%lld "
            "gpu_us=%lld dispatch_us=%lld repeats=%u",
            (unsigned long long)id, (unsigned long long)epoch, (unsigned long long)f.generation, (unsigned long long)p.frame,
            (unsigned long long)f.frame, (long long)(f.pts - p.pts), (long long)(f.ready - p.ready), (long long)(f.end - p.end),
            (long long)g.forced(),
            (long long)g.previous, (long long)g.minimum, (long long)g.index, (long long)g.decode, (long long)g.unknown,
            (long long)g.gpu, (long long)g.dispatch, repeated);
        logFrame(id, epoch, "prev", p);
        logFrame(id, epoch, "curr", f);
    }

    void flush(uint64_t id, uint64_t epoch) {
        if (repeats) print(id, epoch, worst, repeats);
        since = 0; repeats = 0;
    }

    void consume(uint64_t id, uint64_t epoch, const StreamVideoTrace& frame) {
        const auto prev = std::exchange(previous, frame);
        StreamVideoGap gap;
        const bool continuous = gap.measure(prev, frame);
        const bool trace = debug_should_output(DEBUG_LEVEL_TRACE, DEBUG_CATEGORY_VIDEO);
        if (!continuous || (since && uint64_t(frame.end) >= since + 1000000)) flush(id, epoch);
        // Мелкую погрешность пробуждения не считаем вынужденным ожиданием.
        if (continuous && (gap.forced() || gap.dispatch >= 1000)) {
            if (trace || !since) {
                print(id, epoch, {prev, frame, gap}, 0);
                since = frame.end;
            } else if (!repeats++ || delay(gap) > delay(worst.gap)) worst = {prev, frame, gap};
        } else if (trace) logFrame(id, epoch, "curr", frame);
    }
};

}

StreamLatencyReport::~StreamLatencyReport() { stop(); }

void StreamLatencyReport::start(uint64_t id, uint64_t epoch) {
    if (m_id) return;
    m_id = id; m_epoch = epoch; m_running = true;
    try { m_thread = std::thread(&StreamLatencyReport::run, this); }
    catch (const std::system_error& error) {
        m_running = false;
        DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "stream latency logger start failed id=%llu error=%s", (unsigned long long)id, error.what());
    }
}

void StreamLatencyReport::stop() {
    m_running = false; m_wake.notify_one();
    if (m_thread.joinable()) m_thread.join();
}

void StreamLatencyReport::reset(Track track, uint64_t generation) { m_generation[track].store(generation, std::memory_order_release); }

void StreamLatencyReport::sample(Producer producer, const stream_latency_sample& data) {
    auto& c = m_channels[producer];
    if (!c.samples.push(data)) c.droppedSamples.fetch_add(1, std::memory_order_relaxed);
}

void StreamLatencyReport::video(Producer producer, const StreamVideoTrace& frame) {
    if (!debug_should_output(DEBUG_LEVEL_DEBUG, DEBUG_CATEGORY_VIDEO)) return;
    auto& c = m_video[producer == Gpu];
    if (!c.frames.push(frame)) c.lost.fetch_add(1, std::memory_order_relaxed);
}

void StreamLatencyReport::event(Producer producer, const stream_latency_event& data) {
    auto& c = m_channels[producer];
    const Track track = producer == Renderer || producer == Gpu ? Video : Audio;
    if (!c.events.push({data, m_generation[track].load(std::memory_order_relaxed)}))
        c.droppedEvents[data.kind].fetch_add(1, std::memory_order_relaxed);
}

void StreamLatencyReport::path(const stream_telemetry& chain, stream_address viewer) {
    std::lock_guard guard(m_lock);
    m_chain = chain; m_viewer = viewer; m_chainAt = stream_latency_now();
}

StreamLatencyReport::Snapshot StreamLatencyReport::snapshot(Track track, uint64_t now) {
    std::lock_guard guard(m_lock);
    auto data = m_latest[track];
    if (!data.at || now - data.at > LatestValidUs || data.generation != m_generation[track].load(std::memory_order_acquire)) data.us.fill(-1);
    return data;
}

StreamLatencyReport::AudioTrace StreamLatencyReport::audioTrace(uint64_t now) {
    AudioTrace result;
    const auto since = now - std::min(now, AudioTraceUs);
    const auto generation = m_generation[Audio].load(std::memory_order_acquire);
    AudioPoint next{0, 0, -1, false};
    {
        std::lock_guard guard(m_lock);
        for (const auto& point : m_audioPoints) {
            if (point.at >= since && point.at <= now) result.points.push_back(point);
            if (point.generation != generation) continue;
            if (point.at <= now) {
                if (now - point.at <= LatestValidUs && point.at >= result.current.at) result.current = point;
            } else if (point.estimated && point.delayUs >= 0 && point.at - now <= LatestValidUs && (!next.at || point.at < next.at)) next = point;
        }
        for (auto gap : m_audioGaps) if (gap >= since && gap <= now) result.gaps.push_back(gap);
    }
    if (result.current.delayUs < 0 && next.at) result.current = next;
    std::sort(result.points.begin(), result.points.end(), [](const auto& a, const auto& b) { return a.at < b.at; });
    std::sort(result.gaps.begin(), result.gaps.end());
    return result;
}

void StreamLatencyReport::run() {
    std::array<std::array<Distribution<>, StageCount>, TrackCount> window{};
    std::array<Incident, STREAM_LATENCY_EVENT_COUNT> incidents{};
    std::array<bool, TrackCount> clockKnown{};
    std::array<uint64_t, TrackCount> generation{};
    std::array<VideoHistory, 2> history{};
    Distribution<192> localAudio; // Пять секунд с локальными метками, метками источника и ускорением до 1.6×.
    constexpr size_t PointCapacity = 512, GapCapacity = 128; // Хранит 10 с точек даже в режиме догона.
    uint64_t reportAt = stream_latency_now(), nextVideoSample = 0;
    auto flush = [&](unsigned kind) {
        auto& i = incidents[kind];
        if (i.count > 1) DEBUG_WARN(DEBUG_CATEGORY_STREAM,
            "stream latency repeat id=%llu epoch=%llx generation=%llu event=%s repeats=%u first_us=%llu last_us=%llu "
            "max_us=%llu repeat_frames=%llu first_reason=%s(%d) last_reason=%s(%d)",
            (unsigned long long)m_id, (unsigned long long)m_epoch, (unsigned long long)i.generation, eventNames[kind], i.count - 1,
            (unsigned long long)i.first, (unsigned long long)i.last, (unsigned long long)i.duration, (unsigned long long)i.frames,
            reasonName(kind, i.firstReason), i.firstReason, reasonName(kind, i.lastReason), i.lastReason);
        i = {};
    };
    auto handle = [&](const Event& e) {
        const auto& v = e.value;
        auto& i = incidents[v.kind];
        if (i.count && (e.generation != i.generation || (v.at >= i.first && v.at - i.first >= 1000000))) flush(v.kind);
        if (!i.count) {
            i.generation = e.generation;
            const auto level = v.kind == STREAM_LATENCY_AUDIO_RECOVERED || v.kind == STREAM_LATENCY_STREAM_RECOVERED ? DEBUG_LEVEL_INFO : DEBUG_LEVEL_WARN;
            if (debug_should_output(level, DEBUG_CATEGORY_STREAM)) debug_output(level, DEBUG_CATEGORY_STREAM, __func__, __FILE__, __LINE__,
                "stream latency id=%llu epoch=%llx generation=%llu event=%s at_us=%llu duration_us=%llu pcm_ready_us=%llu "
                "written_us=%llu frames=%u reason=%s(%d)",
                (unsigned long long)m_id, (unsigned long long)m_epoch, (unsigned long long)e.generation, eventNames[v.kind],
                (unsigned long long)v.at, (unsigned long long)v.duration, (unsigned long long)v.ready, (unsigned long long)v.written,
                v.frames, reasonName(v.kind, v.reason), v.reason);
        }
        i.add(v);
    };
    for (;;) {
        const bool finishing = !m_running.load();
        const uint64_t now = stream_latency_now();
        for (unsigned track = 0; track < TrackCount; ++track) {
            const auto current = m_generation[track].load(std::memory_order_acquire);
            if (current == generation[track]) continue;
            window[track] = {}; clockKnown[track] = false; generation[track] = current;
            if (track == Audio) localAudio = {};
            else nextVideoSample = 0;
        }
        for (unsigned index = 0; index < history.size(); ++index) {
            auto& channel = m_video[index];
            auto& h = history[index];
            if (auto lost = channel.lost.exchange(0, std::memory_order_relaxed)) DEBUG_WARN(DEBUG_CATEGORY_VIDEO,
                "video pipeline overflow id=%llu lost=%llu", (unsigned long long)m_id, (unsigned long long)lost);
            StreamVideoTrace frame;
            while (channel.frames.pop(frame)) h.consume(m_id, m_epoch, frame);
            if (finishing || (h.since && now >= h.since + 1000000)) h.flush(m_id, m_epoch);
        }
        for (unsigned index = 0; index < m_channels.size(); ++index) {
            auto& channel = m_channels[index];
            Event e{};
            const Track track = index == Renderer || index == Gpu ? Video : Audio;
            while (channel.events.pop(e)) {
                if (index == AudioDevice && e.value.kind == STREAM_LATENCY_UNDERRUN && e.value.at) {
                    std::lock_guard guard(m_lock);
                    if (m_audioGaps.size() == GapCapacity) m_audioGaps.pop_front();
                    m_audioGaps.push_back(e.value.at);
                }
                if (e.generation == generation[track]) handle(e);
            }
            for (unsigned kind = 0; kind < STREAM_LATENCY_EVENT_COUNT; ++kind) {
                if (auto lost = channel.droppedEvents[kind].exchange(0, std::memory_order_relaxed)) DEBUG_WARN(DEBUG_CATEGORY_STREAM,
                    "stream latency detail overflow id=%llu event=%s count=%llu", (unsigned long long)m_id, eventNames[kind], (unsigned long long)lost);
            }
            if (auto lost = channel.droppedSamples.exchange(0, std::memory_order_relaxed)) DEBUG_WARN(DEBUG_CATEGORY_STREAM,
                "stream latency sample overflow id=%llu producer=%u count=%llu", (unsigned long long)m_id, index, (unsigned long long)lost);
            stream_latency_sample sample;
            while (channel.samples.pop(sample)) {
                if (sample.generation != generation[track]) continue;
                if (index == AudioDevice && sample.ready_mono && sample.written) {
                    const auto delay = sample.output >= sample.written ? elapsed(sample.ready_mono, sample.output) : -1;
                    localAudio.add(delay);
                    std::lock_guard guard(m_lock);
                    if (m_audioPoints.size() == PointCapacity) m_audioPoints.pop_front();
                    m_audioPoints.push_back({delay >= 0 ? sample.output : sample.written, sample.generation, delay,
                                             sample.output_estimated != 0});
                }
                if (!sample.source.present) continue;
                auto data = stages(track, sample, now);
                bool known = sample.source.packed_unix && sample.ready_unix && data.us[Delivery] >= 0;
                if (clockKnown[track] && !known) {
                    int reason = !sample.source.packed_unix ? 1 : !sample.ready_unix ? 2 : 3;
                    handle({{STREAM_LATENCY_CLOCK_LOST, now, 0, 0, 0, 0, reason}, generation[track]});
                }
                clockKnown[track] = known;
                // С video=debug метки идут на каждом кадре. Оставляем равномерную выборку для всей пятисекундной сводки.
                if (track == Audio || sample.pts >= nextVideoSample) {
                    for (unsigned stage = 0; stage < StageCount; ++stage) window[track][stage].add(data.us[stage]);
                    if (track == Video) nextVideoSample = sample.pts + STREAM_LATENCY_PERIOD_US;
                }
                std::lock_guard guard(m_lock); m_latest[track] = data;
            }
        }
        for (unsigned kind = 0; kind < incidents.size(); ++kind) {
            if (finishing || (incidents[kind].count && (now - incidents[kind].first >= 1000000)))
                flush(kind);
        }
        if (now - reportAt >= 5000000 || finishing) {
            if (debug_should_output(DEBUG_LEVEL_DEBUG, DEBUG_CATEGORY_STREAM)) {
                char summary[2048]{};
                size_t used = 0;
                if (localAudio.size) {
                    const auto last = localAudio.values[localAudio.size - 1];
                    std::sort(localAudio.values.begin(), localAudio.values.begin() + localAudio.size);
                    used = std::snprintf(summary, sizeof(summary), " a.local=%lld/%lld/%lld/%u",
                        (long long)((last + 500) / 1000), (long long)((localAudio.values[(localAudio.size * 95 + 99) / 100 - 1] + 500) / 1000),
                        (long long)((localAudio.values[localAudio.size - 1] + 500) / 1000), localAudio.size);
                }
                for (unsigned track = 0; track < TrackCount; ++track) {
                    for (unsigned stage = 0; stage < StageCount; ++stage) {
                        auto& dist = window[track][stage];
                        if (!dist.size) continue;
                        const int64_t last = dist.values[dist.size - 1];
                        std::sort(dist.values.begin(), dist.values.begin() + dist.size);
                        int size = std::snprintf(summary + used, sizeof(summary) - used, " %c.%s=%lld/%lld/%lld/%u",
                            track == Audio ? 'a' : 'v', stageNames[stage], (long long)((last + 500) / 1000),
                            (long long)((dist.values[(dist.size * 95 + 99) / 100 - 1] + 500) / 1000),
                            (long long)((dist.values[dist.size - 1] + 500) / 1000), dist.size);
                        if (size > 0) used += std::min<size_t>(size, sizeof(summary) - used - 1);
                    }
                }
                stream_telemetry chain{};
                stream_address viewer{};
                {
                    std::lock_guard guard(m_lock);
                    if (m_chainAt && now >= m_chainAt && now - m_chainAt < STREAM_TELEMETRY_STALE_MS * 1000) {
                        chain = m_chain; viewer = m_viewer;
                        stream_telemetry_age(&chain, chain.received_ms + (now - m_chainAt) / 1000);
                    }
                }
                if (used || chain.count) {
                    auto hops = pathSummary(chain, viewer);
                    DEBUG_DEBUG(DEBUG_CATEGORY_STREAM,
                        "stream latency summary id=%llu epoch=%llx audio_generation=%llu video_generation=%llu ms=last/p95/max/count "
                        "approx=total,delivery,a.capture,a.output%s%s%s",
                        (unsigned long long)m_id, (unsigned long long)m_epoch, (unsigned long long)generation[Audio], (unsigned long long)generation[Video], summary,
                        chain.count ? " hops=rtt_ms_range/jitter_ms/order/loss_permille" : "", hops.c_str());
                }
            }
            reportAt = now; window = {}; localAudio = {};
        }
        if (finishing) break;
        std::unique_lock lock(m_waitLock);
        m_wake.wait_for(lock, std::chrono::milliseconds(50), [this] { return !m_running.load(); });
    }
}
