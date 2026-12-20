#ifdef STREAM_CATCHUP_TEST
#include "../tests/stream_catchup_probe.h"
#endif
#include "stream_mixed_audio.h"
#include "../../../lib/debug_config.h"
#include <chrono>
#include <thread>

void StreamMixedAudio::retire() {
    m_control.put({});
    const auto pass = m_pass.load();
    while ((pass & 1) && m_pass.load() == pass) std::this_thread::sleep_for(std::chrono::microseconds(50));
}

bool StreamMixedAudio::read(Status& status) {
    if (!m_status.update()) return false;
    status = m_status.get();
    return true;
}

StreamMixedAudio::Render StreamMixedAudio::render(float* out, unsigned frames, const StreamMixTiming& d, uint64_t route, int64_t now, float volume) {
    // Порядок seq_cst между отзывом control, выбором слота и номером прохода защищает время жизни sound.
    m_pass.fetch_add(1);
    m_control.update();
    const auto& c = m_control.get();
    const bool newDevice = m_rt.route != route || m_rt.device.generation != d.generation;
    const bool restart = newDevice || m_rt.session != c.session;
    if (restart) {
        m_gap.reset(true);
        if (newDevice) m_edge = {};
        m_rt = {};
        m_history = {};
        m_rt.session = c.session;
        m_rt.refill = c.initialRefill;
        m_waitFresh = false;
        m_frameStart = m_expired = 0; m_callbackAt = m_localGapAt = 0; m_localGaps = 0;
        m_targetMs = c.targetMs;
    }
    const auto callbackGap = m_callbackAt ? now - m_callbackAt : 0;
    m_callbackAt = now;
    m_rt.device = d; m_rt.route = route;
    m_rt.lead = std::max<int64_t>(0, d.firstUs - now);
    if (c.targetMs > m_targetMs) m_rt.refill = true;
    m_targetMs = c.targetMs;
    Render result{};
    int16_t pcm[960 * 2];
    if (frames > 960) {
        DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "mixed audio invalid render frames=%u", frames);
        m_rt.resync = true;
    }
    if (c.sound && c.play && c.device == d.generation && c.route == route && !m_rt.resync)
        result = renderPcm(c, pcm, frames, now, callbackGap);
    else m_gap.reset();
    const unsigned count = result.media + result.lead + result.tail;
    if (restart) m_edge.media = !count; // Начать новый переход с последней фактической амплитуды.
    if (count) {
        for (unsigned i = 0; i < frames; ++i) {
            m_volume += std::clamp(volume - m_volume, -1.0f / 480, 1.0f / 480);
            m_edge.add(out + 2 * i, pcm + 2 * i, i < count, 1, m_volume / 32768.0f);
        }
    } else m_edge.add(out, nullptr, 0, frames, 0.0f);
    m_status.put(m_rt);
    m_pass.fetch_add(1);
    return result;
}

int StreamMixedAudio::buffered(stream_playback_audio* audio, int16_t* pcm, unsigned frames, bool expect,
                               stream_playback_audio_render& result) {
    if (!stream_playback_audio_written(audio)) m_gap.reset(true);
    if (stream_playback_audio_render_mixer(audio, pcm, frames, expect, &result) < 0) return -1;
    if (result.underrun) result.tail = frames - result.media;
    m_gap.render(pcm, result.media, result.media + result.tail, frames);
    if (!expect) m_gap.reset();
    return 0;
}

StreamMixedAudio::Render StreamMixedAudio::renderPcm(const Control& c, int16_t* pcm, unsigned frames, int64_t now, int64_t callbackGap) {
    auto* a = c.sound;
    const auto& d = m_rt.device;
    Render result{};
    const auto written = stream_playback_audio_written(a);
    const auto lead = std::max(m_rt.lead, d.queueUs);
    const auto target = std::max(int64_t(c.targetMs) * 1000, lead + int64_t(c.floor) * 1000 / 48);
    const auto demand = stream_mix_reserve::pcmFrames(c.targetMs, c.floor, 0);
    const bool hadMedia = stream_playback_audio_last_media_frame(a) != 0;
    if (d.missedFrames && m_rt.dacAt && hadMedia) {
        m_waitFresh = false;
        if (!c.ended) result.missedBefore = d.missedFrames;
        m_expired += d.missedFrames;
        m_edge.resumeFromSilence(d.quantum);
        m_gap.reset();
    }
    const bool recovering = m_expired != 0;
    unsigned skipped = 0;
    if (recovering) {
        skipped = stream_playback_audio_skip_expired(a, m_expired);
        m_expired -= skipped; m_rt.dropped += skipped;
    }
    const unsigned before = stream_playback_audio_buffered(a);
    const auto next = m_rt.dacAt + int64_t(written - m_frameStart) * 1000 / 48;
    const auto clockGap = d.firstUs - next;
    // В WaveRT аппаратный разрыв уже учтён диспетчером после общего микса.
    const bool late = d.output != StreamMixOutput::WaveRt && m_rt.dacAt && d.queueUs >= 0 &&
        clockGap > std::max<int64_t>(4000, 2 * int64_t(d.quantum) * 1000 / 48);
    const unsigned missed = late ? unsigned(std::min<int64_t>(4800, clockGap * 48 / 1000)) : 0;
    if (missed && hadMedia && !c.ended) result.missedBefore = missed;
    m_rt.missed += result.missedBefore; // Логирование по снимку вне RT, вместе с поколением и фактическим списанием.
    if (m_rt.dacAt) {
        const auto estimated = int64_t(m_frameStart) + (now - m_rt.dacAt) * 48 / 1000;
        m_rt.played = std::clamp<uint64_t>(std::max<int64_t>(0, estimated), m_rt.played, written);
    }
    m_rt.pts = stream_playback_audio_position(a, m_rt.played);
    if (missed >= 3840 && c.edge - m_rt.pts > target) {
        m_rt.resync = true;
        return result;
    }
    const bool valid = m_rt.dacAt && callbackGap > 0 && callbackGap <= std::max<int64_t>(10000, 3 * int64_t(d.quantum) * 1000 / 48)
        && !stream_playback_audio_buffering(a);
    if (missed) {
        stream_playback_audio_live_discontinuity(a, missed);
        m_gap.reset();
        m_edge.resumeFromSilence(d.quantum);
    }
    // Квант нужен сейчас, остальная часть рабочего минимума — до следующей подачи.
    const unsigned protectedFrames = std::max(frames, c.floor) - frames;
    const auto history = m_history.observe(now, stream_playback_audio_written_pts(a), int64_t(before) - frames, protectedFrames);
    m_rt.historyFrames = history.gain;
    if (m_rt.refill && stream_mix_reserve::canResume(before, demand, c.edge - m_rt.pts, target, c.ended)) m_rt.refill = false;
    m_rt.dropped += stream_playback_audio_live_control(a, m_rt.refill ? -1 : c.edge, m_rt.played, target,
                                                       valid && !recovering && !missed && !c.finished && !m_rt.refill, m_rt.historyFrames, c.holdUs);
    m_frameStart = written; m_rt.dacAt = d.firstUs;
    if (recovering) m_rt.refill = false;
    if (m_rt.refill || m_expired) {
        // Когда списали весь опоздавший пакет, провал продолжается. После XRUN хвост уже недействителен.
        result.underrun = m_expired && m_gap.active() && !c.ended;
        if (result.underrun) {
            if (stream_playback_audio_commit_local(a, frames, 0) < 0) { m_rt.resync = true; return {}; }
        } else stream_playback_audio_silence(a, frames);
    } else if (stream_playback_audio_render_mixer(a, pcm, frames, !c.ended, &result) < 0) {
        m_rt.resync = true;
        return {};
    }
    const bool shortage = result.underrun && (hadMedia || result.media);
    result.underrun = shortage && (result.media || !m_gap.active());
    result.gapAfterMedia = shortage;
    if (shortage) {
        result.tail = frames - result.media;
        m_rt.gap.missing += result.tail;
    }
    m_gap.render(pcm, result.media, result.media + result.tail, d.quantum);
    if (c.ended || m_rt.refill) m_gap.reset();
    m_rt.gap.fill = m_gap.stats();
#ifdef STREAM_CATCHUP_TEST
    if (catchup_test::enabled.load(std::memory_order_relaxed)) {
        const auto stats = stream_playback_audio_live_stats(a);
        const auto& fill = m_rt.gap.fill;
        catchup_test::audio.put({now, m_rt.pts, c.edge, c.fed, target + c.holdUs, lead, callbackGap, m_rt.dropped,
            fill.mirror, fill.stretch, fill.silence, stats.stretch_frames, stats.slow_frames, stats.gain_frames,
            stats.late, frames, before, c.floor, m_rt.historyFrames, result.media, result.tail, stats.window_frames,
            stats.requested_milli, m_rt.refill});
    }
#endif
    // У работающего ALSA время дорожки продолжает идти и без PCM. На старте и при
    // намеренном пополнении запаса пропусков нет. При длинной паузе перепривязываем часы.
    const bool runningAlsa = d.output == StreamMixOutput::Alsa && (hadMedia || result.media) && !c.ended && !c.finished;
    if (result.media || m_rt.refill || c.ended) m_waitFresh = false;
    if (runningAlsa && !m_rt.refill && result.media < frames) {
        m_expired += frames - result.media;
        if (m_expired >= 3840) m_rt.resync = true;
        else if ((skipped || m_waitFresh) && !result.media) {
            // Догнали самую свежую порцию. Если теперь наращивать долг в такт источнику,
            // можно навсегда остаться в тишине. Дальше пропускаем только избыток по PTS.
            stream_playback_audio_live_discontinuity(a, unsigned(m_expired));
            m_expired = 0;
            m_waitFresh = true;
        }
    } else if (recovering && !c.ended) m_expired += frames - result.media;
    // Короткое опустошение не ждёт полного запаса: следующий квант забирает всё уже доступное.
    if (result.underrun) {
        auto& g = m_rt.gap;
        ++g.count;
        g.at = now; g.callbackUs = callbackGap; g.edge = c.edge; g.pts = m_rt.pts; g.targetUs = target;
        g.minimumFrames = history.minimum; g.protectedFrames = protectedFrames;
        g.request = frames; g.media = result.media; g.before = before; g.after = stream_playback_audio_buffered(a); g.demand = demand;
        if (c.fed >= 0 && c.edge - c.fed >= 2 * int64_t(d.quantum) * 1000 / 48) noteLocalGap(d, now);
    }
    if (m_rt.safety && now - m_localGapAt >= 5000000) {
        m_rt.safety -= std::min(m_rt.safety, d.quantum); m_localGapAt = now;
    }
    if (c.ended && stream_playback_audio_empty(a)) m_rt.end = stream_playback_audio_last_media_frame(a);
    return result;
}

void StreamMixedAudio::noteLocalGap(const StreamMixTiming& d, int64_t now) {
    if (now - m_localGapAt > 1000000) m_localGaps = 0;
    m_localGapAt = now;
    if (++m_localGaps < 2) return;
    const bool hardware = d.output == StreamMixOutput::WaveRt || d.output == StreamMixOutput::Alsa;
    const unsigned limit = hardware ? 480 - std::min(480u, stream_mix_reserve::hardwareFloor(d.output, d.quantum)) : d.quantum;
    m_rt.safety = std::min(limit, m_rt.safety + d.quantum); m_localGaps = 0;
}
