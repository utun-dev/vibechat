#include "pcm_catchup.h"
#include "stream_catchup.h"

#include <algorithm>
#include <cmath>
#include <cstring>

extern "C" {
#include "../../lib/debug_config.h"
}

PcmCatchup::PcmCatchup(unsigned count) : channels(count >= 1 && count <= 2 ? count : 0) {
    if (!channels) { DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "PCM catchup invalid channels=%u", count); return; }
    dsp.setSampleRate(48000); dsp.setChannels(channels);
    dsp.setSetting(SETTING_USE_QUICKSEEK, 1); dsp.setSetting(SETTING_SEQUENCE_MS, 20);
    dsp.setSetting(SETTING_SEEKWINDOW_MS, 10); dsp.setSetting(SETTING_OVERLAP_MS, 4); dsp.setSetting(SETTING_USE_AA_FILTER, 0);
    dspAvailable = dsp.setSourceCallback([](void* self, const soundtouch::SourceSpan& s) { static_cast<PcmCatchup*>(self)->source(s); }, this);
    if (!dspAvailable) DEBUG_WARN(DEBUG_CATEGORY_STREAM, "PCM catchup SoundTouch mapping unavailable, using resampling");
}

void PcmCatchup::reset() {
    endStretch(); written = cursor = stageFrom = 0; stageCount = stageRead = 0;
    stageGain = totalGain = fraction = extra = 0; minimumGain = 1; primeTried = false;
}

unsigned PcmCatchup::writable() const { return channels ? capacity - context - available() : 0; }

bool PcmCatchup::push(const int16_t* pcm, unsigned frames) {
    if (!pcm || frames > writable()) {
        DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "PCM catchup input overflow frames=%u writable=%u", frames, writable()); return false;
    }
    const unsigned at = written % capacity, first = std::min(frames, capacity - at);
    std::memcpy(raw + at * channels, pcm, first * channels * sizeof(*pcm));
    if (first < frames) std::memcpy(raw, pcm + first * channels, (frames - first) * channels * sizeof(*pcm));
    written += frames; primeTried = false; return true;
}

void PcmCatchup::copy(uint64_t from, int16_t* dst, unsigned frames) const {
    const unsigned at = from % capacity, first = std::min(frames, capacity - at);
    std::memcpy(dst, raw + at * channels, first * channels * sizeof(*dst));
    if (first < frames) std::memcpy(dst + first * channels, raw, (frames - first) * channels * sizeof(*dst));
}

void PcmCatchup::source(const soundtouch::SourceSpan& span) {
    using soundtouch::SourceKind;
    if (span.kind == SourceKind::Reset) return;
    if (span.kind == SourceKind::Invalid) { sourceInvalid = true; return; }
    const uint64_t start = dspBase + span.input0;
    if (firstSpan) {
        if (span.kind != SourceKind::Copy || start > cursor || start + span.count <= cursor) { sourceInvalid = true; return; }
        trim = (unsigned)(cursor - start); firstSpan = false;
    }
    lastCopy = span.kind == SourceKind::Copy;
    if (lastCopy) copyEnd = start + span.count;
}

void PcmCatchup::endStretch() {
    if (active) { dsp.clear(); active = false; }
}

unsigned PcmCatchup::needed() const {
    if (!active) return latency > context ? latency - context : 1;
    return (unsigned)(fed - cursor) + latency - std::min(latency, dsp.numUnprocessedSamples());
}

unsigned PcmCatchup::lookahead(int tempo) {
    if (!dspAvailable || tempo <= 1000 || cursor < context) return 0;
    if (dspTempo != tempo) {
        dspTempo = tempo; dsp.setTempo(tempo / 1000.0);
        latency = (unsigned)std::max(1, dsp.getSetting(SETTING_INITIAL_LATENCY));
    }
    return needed();
}

bool PcmCatchup::stretch(unsigned gain) {
    if (!active) {
        dspBase = cursor - context; fed = dspBase;
        firstSpan = true; lastCopy = sourceInvalid = false; trim = 0; active = true;
    }
    while (!dsp.numSamples() && fed < written && !sourceInvalid) {
        const unsigned missing = latency - std::min(latency, dsp.numUnprocessedSamples());
        const unsigned n = (unsigned)std::min<uint64_t>(std::max(1u, missing), written - fed);
        for (unsigned i = 0; i < n * channels; ++i) samples[i] = raw[(fed * channels + i) % (channels * capacity)] / 32768.0f;
        dsp.putSamples(samples, n); fed += n;
        if (trim && dsp.receiveSamples(trim) != trim) sourceInvalid = true;
        trim = 0;
    }
    const unsigned n = dsp.numSamples();
    if (!n && !sourceInvalid) return false;
    if (sourceInvalid || !lastCopy || copyEnd <= cursor || copyEnd > fed || n > stageCapacity) {
        DEBUG_WARN(DEBUG_CATEGORY_STREAM, "PCM catchup invalid SoundTouch map cursor=%llu end=%llu output_frames=%u",
                   (unsigned long long)cursor, (unsigned long long)copyEnd, n);
        dspAvailable = false; return false;
    }
    if (copyEnd - cursor > (uint64_t)n + gain) {
        minimumGain = (unsigned)(copyEnd - cursor) - n; return false;
    }
    dsp.receiveSamples(samples, n);
    for (unsigned i = 0; i < channels * n; ++i)
        stage[i] = (int16_t)std::lrint(std::clamp(samples[i] * 32768.0f, -32768.0f, 32767.0f));
    minimumGain = 1; stageFrom = cursor; stageCount = n; stageRead = 0; cursor = copyEnd;
    stageGain = std::max<double>(0, double(cursor - stageFrom) - n); totalGain += stageGain;
    return true;
}

PcmCatchup::Block PcmCatchup::pull(int16_t* pcm, unsigned limit, unsigned gain, int tempo, bool mayPrime, int fallback, unsigned rampFrames) {
    if (!pcm || !limit || !channels) {
        DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "PCM catchup invalid output capacity=%u channels=%u", limit, channels); return {};
    }
    if (!pending()) {
        if (!gain) tempo = 1000;
        const unsigned window = gain >= minimumGain ? lookahead(tempo) : 0;
        if (window && available() < window && mayPrime && !primeTried) {
            primeTried = true;
            return {0, window - available(), 0, 0, Mode::Copy, "dsp_lookahead"};
        }
        if (window && available() >= window && stretch(gain)) {
            fraction = extra = 0;
        } else {
            endStretch();
            const unsigned rawFrames = available();
            if (!rawFrames) return {};
            const double target = gain ? (std::clamp(fallback, 1000, 1020) - 1000) / 1000. : 0.;
            const unsigned nominal = std::min(limit, rawFrames);
            // При исчерпании бюджета выключаемся сразу, не занимая у цели.
            const double delta = rampFrames ? nominal * target / rampFrames : .02;
            const double start = std::min(extra, target);
            const double end = gain ? std::min(target, start + delta) : 0.;
            const double rate = rampFrames ? (start + end) / 2. : end;
            const double demand = gain ? fraction + nominal * rate : 0.;
            const unsigned cut = std::min({gain, (unsigned)(demand + 1e-8), rawFrames - 1,
                                           (unsigned)((fraction + rawFrames * rate) / (1 + rate) + 1e-8)});
            const unsigned n = std::min(limit, rawFrames - cut), consumed = n + cut;
            if (!cut) copy(cursor, pcm, n);
            else for (unsigned i = 0; i < n; ++i) {
                const unsigned offset = i * consumed, frac = offset % n;
                const uint64_t pos = cursor + offset / n;
                const unsigned first = (pos % capacity) * channels, next = (std::min(pos + 1, written - 1) % capacity) * channels;
                for (unsigned ch = 0; ch < channels; ++ch)
                    pcm[i * channels + ch] = (int16_t)((raw[first + ch] * (int)(n - frac) + raw[next + ch] * (int)frac) / (int)n);
            }
            const auto first = cursor; cursor += consumed; totalGain += cut;
            fraction = gain > cut ? std::clamp(fraction + n * rate - cut, 0., 1.) : 0.;
            extra = gain > cut ? end : 0.;
            return {n, 0, double(first), double(cursor), target > 0 ? Mode::Resample : Mode::Copy,
                    tempo <= 1000 ? "no_new_gain" : !dspAvailable ? "dsp_unavailable" :
                    !window || available() + consumed >= window ? "dsp_block" : "dsp_lookahead"};
        }
    }
    const unsigned n = std::min(limit, pending());
    const double interval = (double)(cursor - stageFrom), first = stageFrom + interval * stageRead / stageCount;
    std::memcpy(pcm, stage + stageRead * channels, n * channels * sizeof(*pcm));
    stageRead += n;
    return {n, 0, first, stageFrom + interval * stageRead / stageCount, Mode::Stretch, "excess"};
}
