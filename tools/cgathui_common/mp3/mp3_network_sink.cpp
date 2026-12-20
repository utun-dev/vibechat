#include "mp3_network_sink.h"
#include "mp3_audio_curve.h"

#include "opus_codec.h"
#include "debug_config.h"
#include "../../../src/stream/stream_playback_audio.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <deque>
#include <mutex>

namespace Mp3NetworkAudio {
namespace {
constexpr uint64_t FadeThird = FadeFrames / 3;
static_assert(Rate == Mp3SpectrumTap::Rate);
static_assert(FadeThird * 3 == FadeFrames);

float fade(float step) { return mp3LogGain(step / FadeFrames); }
}

struct Buffer {
    explicit Buffer(const Timeline& t, uint64_t first) : timeline(t), first(first), next(first), scheduledIntro(t.scheduled && first == 0) {}
    Timeline timeline;
    uint64_t first, next;
    double cursor = 0;
    bool scheduledIntro; // Первый выход запланированного вступления допускает небольшой промах без fade-in.
    using Pcm = std::array<int16_t, BlockFrames * 2>;
    std::deque<Pcm> pcm;
    std::unique_ptr<opus_codec_decoder_t, decltype(&opus_codec_decoder_destroy)> decoder{opus_codec_decoder_create(Rate, 2), opus_codec_decoder_destroy};

    uint64_t firstFrame() const { return timeline.origin + first * BlockFrames; }
    uint64_t lastFrame() const { return timeline.origin + next * BlockFrames; }
    bool hasPcm() const {
        const auto frame = uint64_t(cursor) + timeline.preSkip;
        return cursor < timeline.end && frame >= firstFrame() && frame < lastFrame();
    }
    bool read(double at, float* dst) const {
        dst[0] = dst[1] = 0;
        if (at >= timeline.end) return true;
        const auto whole = uint64_t(at), decoded = whole + timeline.preSkip;
        if (decoded < firstFrame() || decoded >= lastFrame()) return false;
        const auto pos = decoded - firstFrame();
        const auto nextPos = decoded + 1 < lastFrame() ? pos + 1 : pos;
        const float fraction = float(at - whole);
        for (unsigned ch = 0; ch < 2; ++ch) {
            const float a = pcm[pos / BlockFrames][(pos % BlockFrames) * 2 + ch];
            const float b = pcm[nextPos / BlockFrames][(nextPos % BlockFrames) * 2 + ch];
            dst[ch] = (a + (b - a) * fraction) / 32768.f;
        }
        return true;
    }

    bool mixFrame(float* dst, float gain, double step) {
        if (cursor < timeline.end) {
            float pcm[2];
            const bool valid = read(cursor, pcm);
            if (valid) for (unsigned ch = 0; ch < 2; ++ch) dst[ch] += pcm[ch] * gain;
            cursor += step;
            return valid;
        }
        return true;
    }
    void trim(uint64_t until) {
        while (!pcm.empty() && until >= firstFrame() + BlockFrames) { pcm.pop_front(); ++first; }
    }
};

struct Sink::State {
    explicit State(uint64_t history) : historyFrames(history) {}
    const uint64_t historyFrames;
    mutable std::mutex lock;
    std::unique_ptr<Buffer> playing, pending, fading;
    uint64_t ramp = FadeFrames;
    Mp3VolumeSlew volume{Rate, mp3VolumeGain(70)};
    Mp3VadDuck duck;
    int duckDb = DefaultDuckDb, duckHoldMs = DefaultDuckHoldMs, duckTarget = 0;
    float tailGain = 1.f;
    bool overlap = false; // Три фазы только при замене одного звучащего буфера другим.
    bool fadeIn = true; // При старте с начала новый поток сразу играет с полным усилением.
    double step = 1.0; // Фактическая поправка между часами, та же для звука и просмотра вперёд.
    Mp3SpectrumTap spectrum;
    Activation activation{};

    // У каждой огибающей кроссфейда по две трети перехода.
    float inGain(uint64_t at) const { return fadeIn ? fade(overlap ? 1.5f * (float(at) - FadeThird) : float(at)) : 1.f; }
    float outGain(uint64_t at) const { return tailGain * fade(FadeFrames - (overlap ? 1.5f * float(at) : float(at))); }
    uint64_t tailEnd() const { return overlap ? 2 * FadeThird : FadeFrames; }
    void limitFullIntroOverlap(float* pcm, bool hasTail) const {
        // Полное вступление и затухающий хвост могут вместе выйти за диапазон PCM.
        if (!fadeIn && playing && hasTail) for (unsigned ch = 0; ch < 2; ++ch) pcm[ch] = std::clamp(pcm[ch], -1.f, 1.f);
    }

    void takeAudibleTail() {
        const float current = playing && playing->hasPcm() ? inGain(ramp) : 0.f;
        const float previous = fading && fading->hasPcm() ? outGain(ramp) : 0.f;
        // Если новый переход прерван в первой трети, дальше затихает прежний слышимый буфер, а не ещё тихий новый.
        if (current > 0.f && current >= previous) { fading = std::move(playing); tailGain = current; }
        else if (previous > 0.f) tailGain = previous;
        else fading.reset();
        playing.reset();
    }
};

Sink::Sink(uint64_t historyFrames) : m_state(std::make_unique<State>(historyFrames)) {}
Sink::~Sink() = default;

void Sink::setVadDuck(int depthDb, int holdMs) {
    if (depthDb < 0 || depthDb > MaxDuckDb || holdMs < 0 || holdMs > MaxDuckHoldMs) {
        DEBUG_WARN(DEBUG_CATEGORY_VAD, "MP3 listener: invalid VAD duck depth_db=%d hold_ms=%d", depthDb, holdMs); return;
    }
    std::lock_guard lock(m_state->lock);
    m_state->duckDb = depthDb; m_state->duckHoldMs = holdMs;
    DEBUG_TRACE(DEBUG_CATEGORY_VAD, "MP3 listener: VAD duck settings depth_db=%d hold_ms=%d", depthDb, holdMs);
}

void Sink::begin(const Timeline& t, uint64_t first) {
    std::lock_guard lock(m_state->lock);
    m_state->pending = std::make_unique<Buffer>(t, first);
    if (!m_state->pending->decoder) DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "MP3 network: cannot create Opus decoder");
}

void Sink::align(uint64_t generation, int64_t anchor) {
    std::lock_guard lock(m_state->lock);
    for (auto* b : {m_state->pending.get(), m_state->playing.get()}) if (b && b->timeline.generation == generation) b->timeline.localAnchor = anchor;
}

bool Sink::push(uint64_t generation, uint64_t index, Bytes bytes) {
    std::lock_guard lock(m_state->lock);
    auto* b = m_state->pending ? m_state->pending.get() : m_state->playing.get();
    if (!b || b->timeline.generation != generation || b->next != index || !b->decoder) return false;
    std::array<unsigned, OpusPerBlock> sizes{};
    unsigned offset = 0;
    for (auto& size : sizes) {
        if (offset + 2 > bytes.size()) return false;
        size = (unsigned(bytes[offset]) << 8) | bytes[offset + 1]; offset += 2;
        if (!size || size > MaxOpus || offset + size > bytes.size()) return false;
        offset += size;
    }
    if (offset != bytes.size()) return false;
    Buffer::Pcm pcm;
    offset = 0;
    for (unsigned i = 0; i < OpusPerBlock; ++i) {
        offset += 2;
        if (opus_codec_decode(b->decoder.get(), bytes.data() + offset, sizes[i],
                              pcm.data() + i * OpusFrames * 2, OpusFrames) != int(OpusFrames)) return false;
        offset += sizes[i];
    }
    b->pcm.push_back(std::move(pcm)); ++b->next;
    if (b->pcm.size() > MaxBlocks) { b->pcm.pop_front(); ++b->first; }
    return true;
}

uint64_t Sink::nextBlock() const {
    std::lock_guard lock(m_state->lock);
    auto* b = m_state->pending ? m_state->pending.get() : m_state->playing.get();
    return b ? b->next : 0;
}

void Sink::stop() {
    auto& s = *m_state;
    std::lock_guard lock(s.lock);
    s.pending.reset();
    if (s.playing) {
        s.takeAudibleTail(); s.overlap = false; s.ramp = 0;
        s.spectrum.envelopeChanged();
    }
}

void Sink::reprime() {
    auto& s = *m_state;
    std::lock_guard lock(s.lock);
    if (s.pending) s.playing.reset();
    else s.pending = std::move(s.playing);
    s.fading.reset(); s.overlap = false; s.ramp = FadeFrames;
    s.spectrum.reset();
}

void Sink::setVolume(float volume) {
    bool audible;
    {
        std::lock_guard lock(m_state->lock);
        auto& s = *m_state;
        if (!s.volume.setTarget(volume)) return;
        audible = s.playing || s.fading;
        if (!audible) s.volume.settle();
    }
    DEBUG_TRACE(DEBUG_CATEGORY_MEDIA, "MP3 network: listener volume gain=%.3f slew=%u ms full scale", volume, audible ? Mp3VolumeSlew::FullScaleMs : 0);
}
bool Sink::idle() const { std::lock_guard lock(m_state->lock); return !m_state->playing && !m_state->fading && !m_state->pending; }
void Sink::observeMusic(Mp3SpectrumTap::Observer observer) {
    std::lock_guard lock(m_state->lock);
    m_state->spectrum.observe(observer);
}

Mp3SpectrumTap& Sink::spectrum() { return m_state->spectrum; }
uint64_t Sink::playingGeneration() const {
    std::lock_guard lock(m_state->lock);
    return m_state->playing ? m_state->playing->timeline.generation : 0;
}

bool Sink::ready(uint64_t generation) const {
    std::lock_guard lock(m_state->lock);
    return !m_state->pending && m_state->playing && m_state->playing->timeline.generation == generation;
}

Sink::Activation Sink::activation() const {
    std::lock_guard lock(m_state->lock);
    return !m_state->pending && m_state->playing ? m_state->activation : Activation{};
}

Mp3SpectrumTap::Status Sink::readSpectrum(int64_t now, Mp3SpectrumTap::Window& window) {
    auto& s = *m_state;
    std::unique_lock lock(s.lock, std::try_to_lock);
    if (!lock.owns_lock()) return Mp3SpectrumTap::Status::Waiting;
    return s.spectrum.read(now, window, [&](float* out, unsigned count) {
        auto* playing = s.playing.get();
        auto* fading = s.fading.get();
        if (!playing && !fading) { std::fill_n(out, 2 * count, 0.0f); return true; }
        double pos = playing ? playing->cursor : 0;
        for (unsigned i = 0; i < count; ++i) {
            float pcm[2]{}, tail[2]{};
            const auto ramp = std::min(FadeFrames, s.ramp + i);
            if (playing && !playing->read(pos, pcm)) return false;
        const bool hasTail = fading && ramp < s.tailEnd();
        if (hasTail) fading->read(fading->cursor + i, tail);
            const float left = playing ? s.inGain(ramp) : 0;
            const float right = fading ? s.outGain(ramp) : 0;
            for (unsigned ch = 0; ch < 2; ++ch) out[2 * i + ch] = left * pcm[ch] + right * tail[ch];
        s.limitFullIntroOverlap(out + 2 * i, hasTail);
            pos += s.step;
        }
        return true;
    });
}

void Sink::mix(float* out, unsigned frames, int64_t now, int64_t firstUs, uint64_t outputGeneration, StereoPeaks* peaks,
               int64_t presentationUs) {
    auto& s = *m_state;
    std::lock_guard lock(s.lock);
    if (!presentationUs) presentationUs = now;
    const int duckTarget = s.duckDb && stream_playback_audio_vad_duck(stream_latency_now(), s.duckHoldMs) ? s.duckDb : 0;
    if (s.duckTarget != duckTarget) {
        if (bool(s.duckTarget) != bool(duckTarget))
            DEBUG_DEBUG(DEBUG_CATEGORY_VAD, "MP3 listener: VAD duck target_db=%d hold_ms=%d", duckTarget, s.duckHoldMs);
        s.duckTarget = duckTarget; s.duck.target(duckTarget);
    }
    if (peaks) *peaks = {};
    const auto frameUs = [](unsigned count) { return int64_t(count) * 1000000 / int64_t(Rate); };
    const auto timeAt = [&](const Buffer& buffer, unsigned offset) {
        return (buffer.timeline.scheduled ? presentationUs : now) + frameUs(offset);
    };
    const auto switchAt = [&](unsigned offset) {
        auto& next = *s.pending;
        const auto time = timeAt(next, offset);
        if (time < next.timeline.localAnchor) return;
        const auto elapsed = uint64_t(time - next.timeline.localAnchor);
        const auto target = next.timeline.origin + elapsed / 1000000 * Rate + elapsed % 1000000 * Rate / 1000000;
        // Запас нужен после текущей порции, но не за концом трека. Спектр и огибающие звук не задерживают.
        const auto needed = std::min(next.timeline.end, target + frames - offset + ReserveFrames);
        if (target >= next.timeline.end || target + next.timeline.preSkip < next.firstFrame() ||
            next.lastFrame() < needed + next.timeline.preSkip) return;

        next.cursor = target;
        // При небольшом опоздании callback запланированный старт всё ещё попадает в первый блок вывода.
        const bool fromStart = target == 0 || (next.scheduledIntro && target < frames);
        next.scheduledIntro = false;
        s.takeAudibleTail();
        s.overlap = bool(s.fading); s.fadeIn = !fromStart; s.playing = std::move(s.pending); s.ramp = 0;
        s.activation = {next.timeline.generation, target, elapsed, unsigned(ReserveFrames * 1000 / Rate), s.fadeIn};
        s.spectrum.reset();
    };

    const auto mixSpan = [&](unsigned first, unsigned count) {
        if (!count) return;
        s.step = 1.0;
        if (s.playing) {
            const auto& p = *s.playing;
            const double target = p.timeline.origin + double(timeAt(p, first) - p.timeline.localAnchor) * Rate / 1000000.0;
            // Плавно сводим частоты устройств без пропусков целых блоков.
            s.step += std::clamp((target - p.cursor) / double(Rate), -0.005, 0.005);
        }
        const bool capture = s.spectrum.wantsPcm() && (s.playing || s.fading);
        if (capture) s.spectrum.beginBlock(firstUs + frameUs(first), outputGeneration);
        std::array<float, OpusFrames * 2> pcm;
        bool missing = false;
        for (unsigned i = 0; i < count; ++i) {
            const unsigned offset = i % OpusFrames;
            float stereo[2]{};
            const float volume = s.volume.nextGain() * s.duck.nextGain();
            if (s.playing && !s.playing->mixFrame(stereo, s.inGain(s.ramp), s.step)) missing = true;
            const bool hasTail = s.fading && s.ramp < s.tailEnd();
            if (hasTail) s.fading->mixFrame(stereo, s.outGain(s.ramp), 1.0);
            s.limitFullIntroOverlap(stereo, hasTail);
            if (s.ramp < FadeFrames) ++s.ramp;
            for (unsigned ch = 0; ch < 2; ++ch) out[2 * (first + i) + ch] += stereo[ch] * volume;
            if (peaks) {
                peaks->left = std::max(peaks->left, std::abs(stereo[0]));
                peaks->right = std::max(peaks->right, std::abs(stereo[1]));
            }
            if (capture) {
                std::copy_n(stereo, 2, pcm.data() + offset * 2);
                if (offset + 1 == OpusFrames || i + 1 == count) {
                    s.spectrum.append(pcm.data(), offset + 1, missing);
                    missing = false;
                }
            }
        }
    };

    unsigned first = 0;
    if (s.pending) {
        const auto delta = s.pending->timeline.localAnchor - timeAt(*s.pending, 0);
        // Для запланированного старта начало может оказаться посередине блока выхода.
        if (s.pending->timeline.scheduled && delta > 0) {
            first = delta >= frameUs(frames) ? frames : unsigned((uint64_t(delta) * Rate + 999999) / 1000000);
            mixSpan(0, first);
        }
        if (first < frames) switchAt(first);
    }
    mixSpan(first, frames - first);
    if (s.fading && s.ramp >= s.tailEnd()) s.fading.reset();
    if (s.playing && uint64_t(s.playing->cursor) > s.historyFrames) s.playing->trim(uint64_t(s.playing->cursor) - s.historyFrames);
}
}
