#include "hihat_filter.h"

#include <algorithm>
#include <cmath>
#include <numbers>

#include "hihat_fft.h"
#include "debug_config.h"

namespace voice_dsp {
namespace {

constexpr unsigned MaxFft = 960, MaxHop = MaxFft / 2, RefHistory = 8192;
constexpr double FloorPower = 1e-10;
using Time = std::array<float, MaxFft>;
using Freq = std::array<kiss_fft_cpx, MaxHop + 1>;
using Bands = std::array<float, HihatBands>;

float db(double power) { return float(10 * std::log10(std::max(power, FloorPower))); }
float smooth(float x) { return .5f - .5f * std::cos(std::numbers::pi_v<float> * std::clamp(x, 0.f, 1.f)); }

struct BandStats {
    double ref = 0, dry = 0, out = 0, activeDry = 0, activeOut = 0;
    float peakDb = 0;
    unsigned hits = 0, active = 0;
};

} // namespace

bool HihatConfig::valid() const {
    return (fft == 480 || fft == 960) && startHz >= 1000 && startHz <= 16000
        && delayMs >= 0 && delayMs <= 120 && maxDb >= 0 && maxDb <= 30 && marginMs >= 0 && marginMs <= 10;
}

struct HihatFilter::Impl {
    HihatConfig cfg;
    unsigned n = 0, hop = 0;
    HihatFftPlan forward, inverse;
    std::unique_ptr<HihatAlignment> align;
    HihatAlignmentStatus timing;
    Time window{}, previousDry{}, previousRaw{}, overlap{};
    Time scratch{}, correction{};
    Freq spec{}, other{};
    float norm = 0, bandWidth = 0, hopMs = 0, release = 0;
    Bands background{}, attenuation{}, holdMs{};
    std::array<std::array<float, 2>, RefHistory> history{};
    uint64_t refSamples = 0, step = 0;
    std::array<Mono, 2> plotRef{};
    Mono plotDry{}, output{};
    std::array<Bands, 2> plotGains{}, plotCandidate{};
    std::array<Time, 4> plotWindow{};
    std::array<BandStats, HihatBands> stats{};
    unsigned observed = 0;

    explicit Impl(const HihatConfig& c) : cfg(c) {
        if (!cfg.valid()) return;
        n = unsigned(cfg.fft); hop = n / 2;
        if (cfg.autoDelay) align = std::make_unique<HihatAlignment>(cfg.startHz);
        hopMs = float(hop) * 1000 / Rate;
        release = std::exp(-hopMs / 60);
        bandWidth = (Rate / 2.f - cfg.startHz) / HihatBands;
        forward.init(cfg.fft, false); inverse.init(cfg.fft, true);
        float sum = 0;
        for (unsigned i = 0; i < n; ++i) {
            const float phase = 2 * std::numbers::pi_v<float> * i / n;
            window[i] = .42f - .5f * std::cos(phase) + .08f * std::cos(2 * phase);
            sum += window[i] * window[i];
        }
        norm = 1 / (n * sum);
        reset();
    }

    void reset() {
        if (align) {
            if (timing.locked) DEBUG_INFO(DEBUG_CATEGORY_AEC, "hihat-align: reset after PCM discontinuity");
            align->reset(); timing = align->status();
        } else timing = {float(cfg.delayMs * Rate / 1000), 0, false, true};
        previousDry = previousRaw = overlap = {};
        plotWindow = {};
        refSamples = 0;
        attenuation = holdMs = {};
        background.fill(-60);
        // Два шага разрыва на графике даже если новый PCM пришёл немедленно.
        if (step) step += 2;
    }

    unsigned band(unsigned k) const {
        return std::min(HihatBands - 1, unsigned(std::max(0.f, (float(k) * Rate / n - cfg.startHz) / bandWidth)));
    }

    float gainDb(unsigned k, const Bands& gains) const {
        const float hz = float(k) * Rate / n;
        if (hz <= cfg.startHz) return 0;
        const unsigned b = band(k);
        const float pos = hz - (cfg.startHz + b * bandWidth);
        constexpr float Ramp = 200;
        if (!b && pos < Ramp) return gains[0] * smooth(pos / Ramp);
        if (b && pos < Ramp / 2)
            return std::lerp(gains[b - 1], gains[b], smooth(.5f + pos / Ramp));
        if (b + 1 < HihatBands && pos > bandWidth - Ramp / 2)
            return std::lerp(gains[b], gains[b + 1], smooth(.5f + (pos - bandWidth) / Ramp));
        return gains[b];
    }

    void transform(const Time& input, Freq& dst) {
        for (unsigned i = 0; i < n; ++i) scratch[i] = input[i] * window[i];
        kiss_fftr(forward.cfg, scratch.data(), dst.data());
    }

    float binPower(const Freq& f, unsigned k) const {
        return norm * (k && k < hop ? 2 : 1) * (f[k].r * f[k].r + f[k].i * f[k].i);
    }

    Bands analyze(const Time& left, const Time* right = nullptr, std::array<uint8_t, SpectrumBins>* bins = nullptr) {
        transform(left, spec);
        if (right) transform(*right, other);
        Bands energy{};
        for (unsigned k = 0; k <= hop; ++k) {
            float p = binPower(spec, k);
            if (right) p = .5f * (p + binPower(other, k));
            if (bins) {
                const auto bin = k * (SpectrumBins - 1) / hop;
                const auto value = uint8_t(std::clamp(std::lround((db(p) + 100) * 2.55f), 0L, 255L));
                (*bins)[bin] = std::max((*bins)[bin], value);
            }
            if (k * Rate >= unsigned(cfg.startHz) * n) energy[band(k)] += p;
        }
        return energy;
    }

    std::array<float, 2> refAt(int64_t index, const int16_t* nextReference) const {
        if (index < 0) return {};
        const auto at = uint64_t(index);
        if (at >= refSamples) {
            const auto future = at - refSamples;
            if (!nextReference || future >= MumbleFrame) return {};
            return {nextReference[2 * future] / 32768.f, nextReference[2 * future + 1] / 32768.f};
        }
        if (refSamples - at > RefHistory) return {};
        return history[at % RefHistory];
    }

    Bands analyzeRef(int64_t begin, const int16_t* nextReference, bool plot, unsigned offset) {
        Time l{}, r{};
        for (unsigned i = 0; i < n; ++i) {
            const auto v = refAt(begin + i, nextReference);
            l[i] = v[0]; r[i] = v[1];
            if (plot && i < hop) {
                plotRef[0][offset + i] = v[0]; plotRef[1][offset + i] = v[1];
                plotDry[offset + i] = previousDry[i];
            }
        }
        return analyze(l, &r);
    }

    void processHop(const int16_t* raw, const int16_t* clean, const int16_t* nextReference, bool enabled, bool bypass, unsigned offset) {
        const auto first = int64_t(refSamples) - MumbleFrame + offset;
        // Ближайший семпл (не больше 10,4 мкс ошибки квантования). Интерполяция
        // стерео PCM для детектора нежелательна: она ослабляет энергию около Найквиста.
        const float estimated = timing.locked || timing.lagSamples > 0 ? timing.lagSamples : float(cfg.delayMs * Rate / 1000);
        const auto delay = int64_t(std::lround(estimated));
        const auto begin = first - hop - delay;
        const int64_t margin = int64_t(cfg.marginMs) * Rate / 1000;
        const auto energy = analyzeRef(begin, nextReference, true, offset);
        auto expanded = energy;
        const bool refValid = timing.locked && begin >= 0;
        if (refValid && margin) {
            // Расширяем огибающую каждой полосы, не сдвигая референс на графике и не задерживая PCM.
            const auto edge = int64_t(refSamples) + (nextReference ? MumbleFrame : 0);
            const auto before = analyzeRef(std::max<int64_t>(0, begin - margin), nextReference, false, 0);
            const auto after = analyzeRef(std::min(begin + margin, edge - n), nextReference, false, 0);
            for (unsigned b = 0; b < HihatBands; ++b) expanded[b] = std::max({energy[b], before[b], after[b]});
        }
        Bands applied{};
        for (unsigned b = 0; b < HihatBands; ++b) {
            const float level = db(expanded[b]), baseLevel = db(energy[b]);
            const float over = level - background[b] - 6;
            const float target = refValid && level >= -55 ? std::clamp(.75f * over, 0.f, float(cfg.maxDb)) : 0;
            if (refValid) {
                const auto alpha = 1 - std::exp(-hopMs / (baseLevel > background[b] ? 500.f : 200.f));
                background[b] = std::lerp(background[b], std::max(-60.f, baseLevel), alpha);
            }
            if (target > 0) ++stats[b].hits;
            if (target >= attenuation[b]) { attenuation[b] = target; holdMs[b] = 20; }
            else if (holdMs[b] > 0) holdMs[b] -= hopMs;
            else attenuation[b] = target + release * (attenuation[b] - target);
            if (enabled && !bypass) applied[b] = attenuation[b];
        }
        plotGains[offset / hop] = applied;
        plotCandidate[offset / hop] = attenuation;
        for (unsigned i = 0; i < hop; ++i) previousDry[hop + i] = clean[offset + i] / 32768.f;
        if (std::any_of(applied.begin(), applied.end(), [](float v) { return v > .01f; })) {
            transform(previousDry, spec);
            for (unsigned k = 0; k <= hop; ++k) {
                // Синтезируем только разность wet–dry. При gain=1 dry проходит точно, без ошибок FFT.
                const float f = std::pow(10.f, -gainDb(k, applied) / 20) - 1;
                spec[k].r *= f; spec[k].i *= f;
            }
            kiss_fftri(inverse.cfg, spec.data(), correction.data());
        } else std::fill_n(correction.begin(), n, 0.f);

        for (unsigned i = 0; i < hop; ++i) {
            const float a = window[i], b = window[hop + i];
            const float diff = (overlap[i] + correction[i] * a / n) / (a * a + b * b);
            overlap[i] = correction[hop + i] * b / n;
            output[offset + i] = bypass ? previousRaw[i] : std::clamp(previousDry[i] + diff, -1.f, 32767 / 32768.f);
            previousRaw[i] = raw[offset + i] / 32768.f;
            previousDry[i] = previousDry[hop + i];
        }
    }

    SpectrumColumn observe(const Mono& sent, unsigned half) {
        SpectrumColumn col;
        col.step = step++; col.hop = hop; col.attenuation = plotGains[half]; col.alignment = timing;
        const std::array<const Mono*, 4> signal = {&plotRef[0], &plotRef[1], &plotDry, &sent};
        for (unsigned s = 0; s < signal.size(); ++s) {
            auto& w = plotWindow[s];
            std::copy_n(w.data() + hop, hop, w.data());
            std::copy_n(signal[s]->data() + hop * half, hop, w.data() + hop);
        }
        const auto ref = analyze(plotWindow[0], &plotWindow[1], &col.level[0]);
        const auto dry = analyze(plotWindow[2], nullptr, &col.level[1]);
        const auto out = analyze(plotWindow[3], nullptr, &col.level[2]);
        for (unsigned b = 0; b < HihatBands; ++b) {
            auto& s = stats[b];
            s.ref += ref[b]; s.dry += dry[b]; s.out += out[b];
            s.peakDb = std::max(s.peakDb, col.attenuation[b]);
            if (plotCandidate[half][b] >= 1) { s.activeDry += dry[b]; s.activeOut += out[b]; ++s.active; }
        }
        ++observed;
        return col;
    }
};

HihatFilter::HihatFilter(const HihatConfig& cfg) : m(std::make_unique<Impl>(cfg)) {}
HihatFilter::~HihatFilter() = default;
bool HihatFilter::valid() const { return m->forward.cfg && m->inverse.cfg && (!m->align || m->align->valid()); }
std::array<float, HihatBands> HihatFilter::cutDb() const { return m->plotGains[0]; }
HihatAlignmentStatus HihatFilter::alignment() const { return m->timing; }
unsigned HihatFilter::latencyFrames() const { return m->hop; }
void HihatFilter::reset() { m->reset(); }
void HihatFilter::loseReference() {
    if (m->align) { m->align->reset(); m->timing = m->align->status(); }
    m->refSamples = 0; m->background.fill(-60.f);
    m->attenuation = {}; m->holdMs = {};
}

const HihatFilter::Mono& HihatFilter::process(const int16_t* raw, const int16_t* clean, const int16_t* reference, bool enabled, bool bypass,
                                             const int16_t* nextReference) {
    if (m->align) {
        const auto old = m->timing;
        m->align->push(raw, reference, MumbleFrame);
        m->timing = m->align->status();
        // Не переносим управляющий пик на другой участок при потере или смене синхронизации.
        if (old.locked != m->timing.locked || std::abs(old.lagSamples - m->timing.lagSamples) > 24)
            m->attenuation = m->holdMs = {};
    }
    for (unsigned i = 0; i < MumbleFrame; ++i)
        m->history[m->refSamples++ % RefHistory] = {reference[2 * i] / 32768.f, reference[2 * i + 1] / 32768.f};
    for (unsigned i = 0; i < MumbleFrame; i += m->hop) m->processHop(raw, clean, nextReference, enabled, bypass, i);
    return m->output;
}

SpectrumColumn HihatFilter::spectrum(const Mono& sent, unsigned half) { return m->observe(sent, half); }

void HihatFilter::skipSpectra() {
    m->step += MumbleFrame / m->hop;
    m->plotWindow = {};
}

void HihatFilter::report(uint64_t plotDrops, uint64_t txMissed, double txAgeMs) {
    const auto t = m->timing;
    DEBUG_DEBUG(DEBUG_CATEGORY_AEC, "hihat: fft=%d align=%s delay_ms=%.3f delay_samples=%.2f corr=%.3f margin_ms=%d observed=%u "
                "plot_drops=%llu tx_missed=%llu tx_age_ms=%.2f", m->cfg.fft,
                !t.automatic ? "manual" : t.locked ? "locked" : "searching", t.lagSamples * 1000 / Rate, t.lagSamples,
                t.correlation, m->cfg.marginMs, m->observed, (unsigned long long)plotDrops, (unsigned long long)txMissed, txAgeMs);
    if (m->observed) for (unsigned b = 0; b < HihatBands; ++b) {
        const auto& s = m->stats[b];
        DEBUG_DEBUG(DEBUG_CATEGORY_AEC, "hihat: band=%u hz=%.0f..%.0f ref_dbfs=%.1f pre_dbfs=%.1f tx_dbfs=%.1f hits=%u "
                    "active=%u peak_cut_db=%.1f active_delta_db=%.1f",
                    b + 1, m->cfg.startHz + b * m->bandWidth, m->cfg.startHz + (b + 1) * m->bandWidth,
                    db(s.ref / m->observed), db(s.dry / m->observed), db(s.out / m->observed), s.hits, s.active, s.peakDb,
                    s.active ? db(s.activeDry / s.active) - db(s.activeOut / s.active) : 0);
    }
    m->observed = 0; m->stats = {};
}

} // namespace voice_dsp
