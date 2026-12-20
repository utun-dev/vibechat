#include "mic_processor.h"

#include <algorithm>
#include <cmath>
#include <numbers>

#include "debug_config.h"
#include "hihat_fft.h"

namespace voice_dsp {

static_assert(AecBandMeter::WindowFrames == MumbleFrame && AecBandMeter::BlockUs == MumbleFrame * 1000000 / Rate);

struct MicProcessor::Channel {
    struct Pcm { MumbleMicFrame raw; std::array<int16_t, MumbleFrame> linear, clean; };
    std::array<Pcm, delayBlocks + 1> history{};
    MumbleEcho echo{2};
    std::unique_ptr<HihatFilter> hihat;
    MumbleMicFrame previousMic{};
    std::array<int16_t, MumbleFrame * 2> previousRef{};
    std::array<int16_t, MumbleFrame> previousLinear{};
    std::array<double, 6> previousLevels{}; // Метрики предыдущего hop, соответствующего следующему выходу FFT.
};

/* FFT измеряет только референс. Один причинный ФНЧ и масштаб его остатка образуют полку. */
struct MicProcessor::Shelf {
    static constexpr unsigned cutoff = 4000, windowSize = MumbleFrame;
    static constexpr unsigned historySize = Rate * 120 / 1000 + windowSize, rampFrames = Rate * 5 / 1000;
    static constexpr float pi = std::numbers::pi_v<float>;
    struct LowPass { float last = 0, low = 0; };
    std::array<LowPass, 2> filter{};
    float gain = 1, startGain = 1, targetGain = 1;
    unsigned ramp = rampFrames;
    bool primed = false, active = false;
    const float b = [] { const auto k = std::tan(pi * cutoff / Rate); return k / (1 + k); }();
    std::array<std::unique_ptr<HihatAlignment>, 2> trackers;
    HihatAlignmentStatus alignment{};
    HihatFftPlan fft;
    std::array<std::array<float, 2>, historySize> history{};
    std::array<float, windowSize> window{}, samples{};
    std::array<kiss_fft_cpx, windowSize / 2 + 1> spectrum{};
    uint64_t written = 0, continuous = 0;
    float norm = 0, floor = -60, cut = 0;
    unsigned hold = 0;

    explicit Shelf(unsigned channels) {
        fft.init(windowSize, false);
        for (unsigned ch = 0; ch < channels; ++ch) trackers[ch] = std::make_unique<HihatAlignment>(cutoff);
        float sum = 0;
        for (unsigned i = 0; i < windowSize; ++i) {
            const auto phase = 2 * pi * i / windowSize;
            window[i] = .42f - .5f * std::cos(phase) + .08f * std::cos(2 * phase);
            sum += window[i] * window[i];
        }
        norm = 1 / (windowSize * sum);
    }

    bool valid() const {
        return fft.cfg && std::all_of(trackers.begin(), trackers.end(), [](const auto& track) { return !track || track->valid(); });
    }

    void resetDetection() {
        written = continuous = 0; floor = -60; cut = 0; hold = 0; alignment = {};
        for (auto& track : trackers) if (track) track->reset();
        active = false;
    }

    void resetFilter() { filter = {}; primed = false; gain = startGain = targetGain = 1; ramp = rampFrames; }

    void detect(const std::array<std::unique_ptr<Channel>, 2>& channels, size_t index, Input& input) {
        if (!(input.flags & Spikes)) { if (active) resetDetection(); return; }
        active = true;
        HihatAlignmentStatus best{};
        for (unsigned ch = 0; ch < trackers.size() && trackers[ch]; ++ch) {
            auto& track = *trackers[ch];
            track.push(channels[ch]->history[index].raw.pcm.data(), input.reference.data(), MumbleFrame);
            const auto status = track.status();
            if ((status.locked && !best.locked) || (status.locked == best.locked && status.correlation > best.correlation)) best = status;
        }
        if (best.locked != alignment.locked || std::abs(best.lagSamples - alignment.lagSamples) > 24) { cut = 0; hold = 0; }
        input.alignment = alignment = best;
        for (unsigned i = 0; i < MumbleFrame; ++i) {
            auto& frame = history[written++ % historySize];
            for (unsigned ch = 0; ch < 2; ++ch) frame[ch] = input.reference[2 * i + ch] / 32768.f;
        }
        continuous = input.paired ? std::min<uint64_t>(historySize, continuous + MumbleFrame) : 0;
        const auto lag = unsigned(std::clamp(std::lround(best.lagSamples), 0L, long(historySize - windowSize)));
        if (!best.locked || continuous < lag + windowSize) { cut = 0; hold = 0; return; }

        const auto first = written - lag - windowSize;
        double energy = 0;
        for (unsigned ch = 0; ch < 2; ++ch) {
            for (unsigned i = 0; i < windowSize; ++i) samples[i] = window[i] * history[(first + i) % historySize][ch];
            kiss_fftr(fft.cfg, samples.data(), spectrum.data());
            for (unsigned k = cutoff * windowSize / Rate; k < spectrum.size(); ++k)
                energy += (k == windowSize / 2 ? .5 : 1.) * (spectrum[k].r * spectrum[k].r + spectrum[k].i * spectrum[k].i);
        }
        // Односторонняя энергия с множителем 2, усреднённая по двум каналам.
        const auto level = float(10 * std::log10(std::max(energy * norm, 1e-10)));
        const auto wanted = level >= -55 ? std::clamp(.75f * (level - floor - 6), 0.f, 25.f) : 0.f;
        floor = std::lerp(floor, std::max(-60.f, level), 1 - std::exp(-10.f / (level > floor ? 500.f : 200.f)));
        if (wanted > 0 && wanted >= cut) { cut = wanted; hold = 2; }
        else if (hold) --hold;
        else cut = wanted + std::exp(-10.f / 60) * (cut - wanted);
        if (cut < .01f) cut = 0;
        input.shelfRefDb = level; input.shelfFloorDb = floor; input.shelfCutDb = cut;
    }

    void apply(const std::array<std::unique_ptr<Channel>, 2>& channels, size_t index, bool noise, float db, int16_t* out, unsigned count) {
        const float target = std::pow(10.f, -db / 20);
        if (target != targetGain) { startGain = gain; targetGain = target; ramp = 0; }
        for (unsigned i = 0; i < MumbleFrame; ++i) {
            if (ramp < rampFrames) gain = std::lerp(startGain, targetGain, float(++ramp) / rampFrames);
            for (unsigned ch = 0; ch < count; ++ch) {
                const auto& pcm = channels[ch]->history[index];
                const auto sample = (noise ? pcm.clean : pcm.linear)[i];
                auto& f = filter[ch];
                if (!primed) f.last = f.low = sample;
                f.low = b * (sample + f.last) + (1 - 2 * b) * f.low; f.last = sample;
                const auto shaped = sample + (gain - 1) * (sample - f.low);
                out[i * count + ch] = gain == 1 ? sample : int16_t(std::clamp(std::lround(shaped), -32768L, 32767L));
            }
            primed = true;
        }
    }
};

MicProcessor::MicProcessor(unsigned channels, Mode mode) : m_channels(channels), m_mode(mode) {
    if (channels < 1 || channels > m_state.size()) {
        DEBUG_ERROR(DEBUG_CATEGORY_AEC, "mic-dsp: invalid channels=%u", channels); return;
    }
    for (unsigned i = 0; i < channels; ++i) {
        m_state[i] = std::make_unique<Channel>();
        if (mode == Mode::Fixed) m_state[i]->hihat = std::make_unique<HihatFilter>(microphonePreset());
    }
    if (mode == Mode::Adaptive) m_shelf = std::make_unique<Shelf>(channels);
}

MicProcessor::~MicProcessor() = default;

bool MicProcessor::valid() const {
    if (m_channels < 1 || m_channels > m_state.size()) return false;
    for (unsigned i = 0; i < m_channels; ++i)
        if (!m_state[i] || !m_state[i]->echo.valid() || (m_state[i]->hihat && !m_state[i]->hihat->valid())) return false;
    return !m_shelf || m_shelf->valid();
}

bool MicProcessor::reset(bool retainEcho) {
    retainEcho = retainEcho && m_mode == Mode::Adaptive;
    m_inputCount = m_nextOutput = 0;
    m_seen = 0;
    if (!retainEcho) { m_missingRef = 0; m_hadReference = m_refActive = m_waitingForPair = false; }
    resetBandMeter(); m_bandEnabled = false;
    if (!valid()) return false;
    bool ok = true;
    for (unsigned i = 0; i < m_channels; ++i) {
        auto& state = *m_state[i];
        if (retainEcho) state.echo.clearHistory();
        else if (!state.echo.reset()) ok = false;
        if (state.hihat) state.hihat->reset();
        state.previousRef = {}; state.previousMic = {}; state.previousLinear = {}; state.previousLevels = {};
    }
    if (m_shelf) { m_shelf->resetDetection(); m_shelf->resetFilter(); }
    return ok;
}

void MicProcessor::resetBandMeter() { m_bandMeter.reset(); m_bandPending.reset(); }

void MicProcessor::invalidateReference(bool retainEcho) {
    m_missingRef = 0; m_hadReference = false;
    m_waitingForPair = retainEcho && m_refActive && m_mode == Mode::Adaptive;
    m_refActive = m_waitingForPair;
    if (m_shelf) m_shelf->resetDetection();
    for (auto& input : m_input) {
        input.paired = false; input.reference.fill(0);
        input.alignment = {}; input.shelfRefDb.reset(); input.shelfFloorDb = -60; input.shelfCutDb = 0;
    }
    for (unsigned i = 0; i < m_channels; ++i) {
        auto& state = *m_state[i];
        if (m_waitingForPair) state.echo.clearHistory();
        else state.echo.resetEcho();
        if (state.hihat) state.hihat->loseReference();
        state.previousRef = {};
    }
}

void MicProcessor::updateReference(bool available, bool endOfShortGap) {
    // Единичные дырки AudioTrack не обнуляют окно корреляции или адаптацию MDF.
    if (available) { m_refActive = true; m_missingRef = 0; m_waitingForPair = false; }
    else if (m_refActive && !m_waitingForPair && ++m_missingRef > referenceHoldBlocks + unsigned(endOfShortGap)) {
        DEBUG_INFO(DEBUG_CATEGORY_AEC, "mic-dsp: reset reference filter reason=missing_pairs blocks=%u", m_missingRef);
        invalidateReference();
    }
}

bool MicProcessor::push(const int16_t* pcm, const int16_t* reference, unsigned flags, int16_t* out, MicMetrics* metrics,
                        std::optional<AecBandEnergy>* band) {
    static constexpr std::array<int16_t, MumbleFrame * 2> silence{};
    if (m_mode != Mode::Fixed || !valid() || !pcm || !out) {
        DEBUG_ERROR(DEBUG_CATEGORY_AEC, "mic-dsp: push without initialized processor or PCM"); return false;
    }
    if (metrics) *metrics = {};
    const int16_t* ref = reference ? reference : silence.data();
    updateReference(reference != nullptr);
    const bool ready = m_seen >= delayBlocks;
    if (m_bandEnabled != bool(band)) { resetBandMeter(); m_bandEnabled = bool(band); }
    if (band) *band = ready ? m_bandPending : std::nullopt;
    m_bandPending.reset();
    const bool measure = band && m_seen;
    bool bandValid = measure;
    std::array<int32_t, MumbleFrame> before, after;
    if (measure) { before.fill(0); after.fill(0); }
    for (unsigned channel = 0; channel < m_channels; ++channel) {
        auto& state = *m_state[channel];
        MumbleMicFrame mic;
        for (unsigned i = 0; i < MumbleFrame; ++i) mic.pcm[i] = pcm[i * m_channels + channel];
        std::array<int16_t, MumbleFrame> linear{}, clean{};
        if (!state.echo.process(mic, ref, linear.data(), clean.data(), m_refActive && (flags & Echo), flags & Noise)) {
            DEBUG_ERROR(DEBUG_CATEGORY_AEC, "mic-dsp: Speex failed ch=%u, using dry PCM", channel);
            linear = mic.pcm; clean = state.previousLinear;
            bandValid = false;
        }
        // При выключенном постфильтре отдаём точный linear с той же задержкой, без округления FFT Speex.
        if (!(flags & Noise)) clean = state.previousLinear;
        if (measure) for (unsigned i = 0; i < MumbleFrame; ++i) {
            before[i] += state.previousMic.pcm[i]; after[i] += clean[i];
        }
        if (m_seen) {
            const auto& wet = state.hihat->process(state.previousMic.pcm.data(), clean.data(), state.previousRef.data(),
                                                  reference && m_hadReference && (flags & Spikes), false, ref);
            for (unsigned i = 0; i < MumbleFrame; ++i) {
                out[i * m_channels + channel] = int16_t(std::clamp(std::lround(wet[i] * 32768.f), -32768L, 32767L));
                if (metrics) metrics->energy[3] += double(wet[i]) * wet[i];
            }
            if (metrics) {
                for (unsigned j = 0; j < metrics->energy.size(); ++j) metrics->energy[j] += state.previousLevels[j];
                state.previousLevels = {};
                for (unsigned i = 0; i < MumbleFrame; ++i) {
                    const double x[] = {state.previousMic.pcm[i] / 32768., state.previousLinear[i] / 32768., clean[i] / 32768.,
                                        0, state.previousRef[2 * i] / 32768., state.previousRef[2 * i + 1] / 32768.};
                    for (unsigned j = 0; j < state.previousLevels.size(); ++j) state.previousLevels[j] += x[j] * x[j];
                }
                const auto t = state.hihat->alignment();
                if (channel == 0 || t.correlation > metrics->alignment.correlation) metrics->alignment = t;
                const auto cut = state.hihat->cutDb();
                for (unsigned i = 0; i < HihatBands; ++i) metrics->cutDb[i] = std::max(metrics->cutDb[i], cut[i]);
            }
        }
        state.previousMic = mic; state.previousLinear = linear;
        std::copy_n(ref, state.previousRef.size(), state.previousRef.begin());
    }
    if (bandValid) {
        const double scale = 1.0 / (32768.0 * m_channels);
        for (unsigned i = 0; i < MumbleFrame; ++i) {
            if (const auto energy = m_bandMeter.push(before[i] * scale, after[i] * scale)) m_bandPending = energy;
        }
    } else if (measure) m_bandMeter.reset();
    m_hadReference = reference != nullptr;
    if (!ready) ++m_seen;
    return ready;
}

std::optional<unsigned> MicProcessor::pushAdaptive(const int16_t* pcm, const int16_t* ref, unsigned flags, int16_t* out,
                                                    MicMetrics* metrics, std::optional<AecBandEnergy>* band, bool endOfShortGap) {
    if (!m_shelf || !valid() || !pcm || !out) {
        DEBUG_ERROR(DEBUG_CATEGORY_AEC, "mic-dsp: adaptive push without initialized processor or PCM"); return std::nullopt;
    }
    const auto index = [&](uint64_t block) { return block % m_input.size(); };
    const auto seq = m_inputCount++;
    auto& input = m_input[index(seq)];
    input = {};
    input.flags = flags; input.paired = ref != nullptr;
    if (ref) std::copy_n(ref, input.reference.size(), input.reference.begin());
    updateReference(input.paired, endOfShortGap);
    if (m_bandEnabled != bool(band)) { resetBandMeter(); m_bandEnabled = bool(band); }
    if (band) band->reset();

    for (unsigned ch = 0; ch < m_channels; ++ch) {
        auto& state = *m_state[ch];
        auto& current = state.history[index(seq)];
        for (unsigned i = 0; i < MumbleFrame; ++i) current.raw.pcm[i] = pcm[i * m_channels + ch];
        std::array<int16_t, MumbleFrame> delayed{};
        // Speex возвращает предыдущий блок. clock ведём и во время обхода, но сухой PCM его не ждёт.
        const bool noise = (flags | (seq ? m_input[index(seq - 1)].flags : 0)) & Noise;
        // Не обучаем MDF на фиктивных нулях. При возобновлении опоры у старого хвоста нет продолжения.
        if (m_missingRef == 1) state.echo.clearHistory();
        if (!state.echo.process(current.raw, ref, current.linear.data(), delayed.data(),
                                m_refActive && (flags & Echo), noise)) {
            DEBUG_ERROR(DEBUG_CATEGORY_AEC, "mic-dsp: Speex failed ch=%u, using dry PCM", ch);
            current.linear = current.raw.pcm;
            if (seq) delayed = state.history[index(seq - 1)].linear;
        }
        if (seq) state.history[index(seq - 1)].clean = delayed;
    }
    m_shelf->detect(m_state, index(seq), input);

    // Флаги принадлежат исходному блоку. При сокращении задержки из готовых блоков выбираем новейший.
    std::optional<unsigned> back;
    for (unsigned age = 0; age <= adaptiveDelay(Noise) && age <= seq && seq - age >= m_nextOutput; ++age) {
        if (age >= adaptiveDelay(m_input[index(seq - age)].flags)) { back = age; break; }
    }
    if (!back) return std::nullopt;
    const auto target = seq - *back;
    if (target != m_nextOutput) {
        if (band) resetBandMeter();
        m_shelf->resetFilter();
    }
    m_nextOutput = target + 1;
    const auto& meta = m_input[index(target)];
    const bool noise = meta.flags & Noise;
    m_shelf->apply(m_state, index(target), noise, meta.shelfCutDb, out, m_channels);
    std::array<int32_t, MumbleFrame> before{}, after{};
    if (metrics) {
        *metrics = {};
        metrics->alignment = meta.alignment;
        metrics->shelfRefDb = meta.shelfRefDb; metrics->shelfFloorDb = meta.shelfFloorDb; metrics->shelfCutDb = meta.shelfCutDb;
    }
    if (band || metrics) for (unsigned ch = 0; ch < m_channels; ++ch) {
        auto& state = *m_state[ch];
        const auto& current = state.history[index(target)];
        const auto& pre = noise ? current.clean : current.linear;
        for (unsigned i = 0; i < MumbleFrame; ++i) {
            if (band) { before[i] += current.raw.pcm[i]; after[i] += pre[i]; }
            if (metrics) {
                const double x[] = {current.raw.pcm[i] / 32768., current.linear[i] / 32768., pre[i] / 32768.,
                                    out[i * m_channels + ch] / 32768., meta.reference[2 * i] / 32768., meta.reference[2 * i + 1] / 32768.};
                for (unsigned j = 0; j < metrics->energy.size(); ++j) metrics->energy[j] += x[j] * x[j];
            }
        }
    }
    if (band) {
        const double scale = 1.0 / (32768.0 * m_channels);
        for (unsigned i = 0; i < MumbleFrame; ++i)
            if (auto energy = m_bandMeter.push(before[i] * scale, after[i] * scale)) *band = energy;
    }
    return back;
}

} // namespace voice_dsp
