#include "mp3_spectrum.h"
// ABI встроенной сборки SpeexDSP/KissFFT.
#ifndef FLOATING_POINT
#define FLOATING_POINT
#endif
#include "../../../lib/speexdsp/kiss_fftr.h"
#include "debug_config.h"
#include <QElapsedTimer>
#include <QHelpEvent>
#include <QPainter>
#include <QTimer>
#include <QToolTip>
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <numbers>
#include <vector>

namespace {
constexpr float MinDb = -72.0f, MaxDb = -9.0f;
constexpr double HighLowHz = 3000, HighHighHz = 15000;
constexpr int Left = 7, BarPitch = 4, Gap = 5, ZoneWidth = Mp3Spectrum::BarsPerZone * BarPitch, ZonePitch = ZoneWidth + Gap;
constexpr int Segments = 12, SegmentPitch = 4, Baseline = 55;
constexpr int UiIntervalMs = 16;
constexpr double MeterAttackMs = 6, MeterReleaseMs = 10;
constexpr float BassRisePerInterval = 3.5f, BassFallPerInterval = 4.5f; // Сегменты за UiIntervalMs.
constexpr float MeterFloor = 0.02f;
// Сила компенсации непрерывно растёт, когда сосед слабее пика примерно на 2–4 дБ.
constexpr float AdjacentBlendStart = .65f, AdjacentBlendFull = .40f;

float displayLevel(float db) { return std::clamp((db - MinDb) / (MaxDb - MinDb), 0.f, 1.f); }
float envelopeWeight(double dt, double length) { return float(-std::expm1(-dt / length)); }
float cutoff(float level, float target, float floor) { return target == 0 && level < floor ? 0.f : level; }

float limitBassChange(float previous, float next, double elapsedMs) {
    const float scale = float(elapsedMs / (UiIntervalMs * Segments));
    return std::clamp(next, previous - BassFallPerInterval * scale, previous + BassRisePerInterval * scale);
}

QColor partialSegment(const QColor& dark, const QColor& lit, float fraction) {
    return QColor(qRound(std::lerp(float(dark.red()), float(lit.red()), fraction)),
                  qRound(std::lerp(float(dark.green()), float(lit.green()), fraction)),
                  qRound(std::lerp(float(dark.blue()), float(lit.blue()), fraction)));
}

struct Bin {
    unsigned index;
    float weight; // Доля бина для нот или доля всей полосы для верхнего диапазона.
};

struct Zone {
    using Powers = std::array<float, Mp3Spectrum::BarsPerZone>;
    using Neighbors = std::array<std::array<float, 2>, Mp3Spectrum::BarsPerZone>;
    struct Result {
        uint64_t center = UINT64_MAX;
        Powers levels{}, notes{}; // Уровни до и после вычитания утечки в соседние ноты.
    };
    std::vector<std::max_align_t> allocation;
    kiss_fftr_cfg fft = nullptr;
    std::vector<float> window, input, power;
    std::vector<kiss_fft_cpx> output;
    std::array<std::vector<Bin>, Mp3Spectrum::BarsPerZone> bins;
    Neighbors leakage{}; // Доля мощности ноты, попадающая в её левую и правую соседние полосы.
    Result previous, next; // Два соседних центра на сетке hop текущего поколения.
    float norm = 0.0f;
    bool compensate = false;

    void init(int zone) {
        const int n = Mp3Spectrum::FftSize[zone];
        size_t bytes = 0;
        kiss_fftr_alloc(n, 0, nullptr, &bytes);
        allocation.resize((bytes + sizeof(std::max_align_t) - 1) / sizeof(std::max_align_t));
        fft = bytes ? kiss_fftr_alloc(n, 0, allocation.data(), &bytes) : nullptr;
        if (!fft) {
            DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "MP3 spectrum: FFT plan failed zone=%d size=%d", zone, n);
            return;
        }
        window.resize(n); input.resize(n); output.resize(n / 2 + 1); power.resize(output.size());
        double energy = 0;
        for (int i = 0; i < n; ++i) {
            window[i] = float(0.5 - 0.5 * std::cos(2 * std::numbers::pi * i / (n - 1)));
            energy += double(window[i]) * window[i];
        }
        // Удвоение для одностороннего спектра сокращается с усреднением двух каналов.
        norm = float(1 / (n * energy));
        const double binWidth = double(Mp3SpectrumTap::Rate) / n;
        for (int bar = 0; bar < Mp3Spectrum::BarsPerZone; ++bar) {
            const auto [low, high] = Mp3Spectrum::frequencyRange(zone, bar);
            // В верхней зоне усредняем мощность по ширине полосы, для нот сохраняем прежнее суммирование.
            const double width = zone == Mp3Spectrum::HighZone ? high - low : binWidth;
            for (int i = std::max(1, int(low / binWidth)); i < std::min(int(output.size()) - 1, int(high / binWidth) + 2); ++i) {
                const double overlap = std::min(high, (i + 0.5) * binWidth) - std::max(low, (i - 0.5) * binWidth);
                if (overlap > 0) bins[bar].push_back({unsigned(i), float(overlap / width)});
            }
        }
        compensate = zone < Mp3Spectrum::HighZone;
        if (compensate) calibrate(zone);
    }

    float integrate(const std::vector<float>& spectrum, int bar) const {
        float sum = 0;
        for (const auto& bin : bins[bar]) sum += spectrum[bin.index] * bin.weight;
        return sum * norm;
    }

    void transform(bool sum) {
        kiss_fftr(fft, input.data(), output.data());
        for (unsigned i = 0; i < output.size(); ++i) {
            const auto bin = output[i];
            const float p = bin.r * bin.r + bin.i * bin.i;
            power[i] = sum ? power[i] + p : p;
        }
    }

    void calibrate(int zone) {
        float maxAdjacent = 0;
        for (int note = 0; note < Mp3Spectrum::BarsPerZone; ++note) {
            const double hz = Mp3Spectrum::noteFrequency(Mp3Spectrum::FirstNote[zone] + note);
            const double step = 2 * std::numbers::pi * hz / Mp3SpectrumTap::Rate;
            // Усредняем отклики синуса и косинуса, чтобы поправка не зависела от фазы ноты.
            for (int q = 0; q < 2; ++q) {
                for (unsigned i = 0; i < input.size(); ++i) input[i] = float(std::sin(i * step + q * std::numbers::pi / 2)) * window[i];
                transform(q != 0);
            }
            const float center = integrate(power, note);
            if (!(center > 0)) {
                DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "MP3 spectrum: no center power for neighbor calibration zone=%d note=%d", zone, note);
                continue;
            }
            for (int side = 0; side < 2; ++side) {
                const int neighbor = note + (side ? 1 : -1);
                if (neighbor >= 0 && neighbor < Mp3Spectrum::BarsPerZone) {
                    leakage[note][side] = integrate(power, neighbor) / center;
                    maxAdjacent = std::max(maxAdjacent, leakage[note][side]);
                }
            }
        }
        DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "MP3 spectrum: Hann neighbor compensation zone=%d nearest_max_db=%.1f",
                    zone, 10 * std::log10(std::max(1e-12f, maxAdjacent)));
    }

    Powers adjacentLeakage(const Powers& raw) const {
        Powers removed{};
        for (int note = 0; note < Mp3Spectrum::BarsPerZone; ++note) {
            const float peak = raw[note];
            if (!(peak > 0)) continue;
            const int left = note - 1, right = note + 1;
            const float nearby = std::max(left >= 0 ? raw[left] : 0.f, right < Mp3Spectrum::BarsPerZone ? raw[right] : 0.f);
            const float amount = std::clamp((AdjacentBlendStart - nearby / peak) / (AdjacentBlendStart - AdjacentBlendFull), 0.f, 1.f);
            // Не складываем поправки двух пиков для одной полосы, чтобы не вычитать находящуюся между ними ноту целиком.
            if (left >= 0) removed[left] = std::max(removed[left], peak * leakage[note][0] * amount);
            if (right < Mp3Spectrum::BarsPerZone) removed[right] = std::max(removed[right], peak * leakage[note][1] * amount);
        }
        return removed;
    }

    void analyze(const float* pcm, uint64_t center, Result& result) {
        if (result.center == center) return;
        result.center = center;
        if (!fft) { result.levels.fill(0); result.notes.fill(0); return; }
        for (unsigned ch = 0; ch < 2; ++ch) {
            for (unsigned i = 0; i < input.size(); ++i) {
                const float v = pcm[2 * i + ch];
                input[i] = std::isfinite(v) ? v * window[i] : 0.f;
            }
            transform(ch != 0);
        }
        Powers raw;
        for (int bar = 0; bar < Mp3Spectrum::BarsPerZone; ++bar) raw[bar] = integrate(power, bar);
        const auto removed = compensate ? adjacentLeakage(raw) : Powers{};
        for (int bar = 0; bar < Mp3Spectrum::BarsPerZone; ++bar) {
            result.levels[bar] = displayLevel(10 * std::log10(std::max(1e-12f, raw[bar])));
            result.notes[bar] = displayLevel(10 * std::log10(std::max(1e-12f, raw[bar] - removed[bar])));
        }
    }
};

struct DisplayMeter {
    static constexpr int ToneBars = Mp3Spectrum::HighZone * Mp3Spectrum::BarsPerZone;
    std::array<float, ToneBars> levels{};
    uint64_t frame = 0;
    uint32_t epoch = 0;
    bool valid = false;

    void apply(const Mp3SpectrumTap::Window& window, Mp3Spectrum::Levels& out) {
        if (valid && window.epoch == epoch && window.frame <= frame) {
            std::copy(levels.begin(), levels.end(), out.begin());
            return;
        }

        constexpr auto Radius = Mp3SpectrumTap::Radius;
        const bool restart = !valid || window.epoch != epoch || window.frame - frame > Radius;
        const double elapsed = restart ? UiIntervalMs : double(window.frame - frame) * 1000 / Mp3SpectrumTap::Rate;
        if (restart) levels.fill(0);
        const float attack = envelopeWeight(elapsed, MeterAttackMs), release = envelopeWeight(elapsed, MeterReleaseMs);
        for (int i = 0; i < ToneBars; ++i) {
            const float target = out[i], previous = levels[i];
            const float next = cutoff(std::lerp(previous, target, target > previous ? attack : release), target, MeterFloor);
            levels[i] = i < Mp3Spectrum::BarsPerZone ? limitBassChange(previous, next, elapsed) : next;
            out[i] = levels[i];
        }
        frame = window.frame; epoch = window.epoch; valid = true;
    }

    void fade(Mp3Spectrum::Levels& out, double elapsed) {
        const auto toned = float(std::exp(-elapsed / MeterReleaseMs)), high = float(std::exp(-elapsed / 135));
        for (int i = 0; i < int(out.size()); ++i) {
            const float next = cutoff(out[i] * (i < ToneBars ? toned : high), 0.f, i < ToneBars ? MeterFloor : 0.005f);
            out[i] = i < Mp3Spectrum::BarsPerZone ? limitBassChange(out[i], next, elapsed) : next;
        }
        valid = false;
    }
};

QString noteLabel(int midi) {
    static const char* const names[] = {"C", "C♯", "D", "D♯", "E", "F", "F♯", "G", "G♯", "A", "A♯", "B"};
    return QString::fromUtf8(names[midi % 12]) + QString::number(midi / 12 - 1);
}
}

struct Mp3Spectrum::State {
    std::array<Zone, Zones> zones;
    DisplayMeter meter;
    uint32_t epoch = 0, revision = 0;
};

Mp3Spectrum::Mp3Spectrum() : m(std::make_unique<State>()) {
    for (int i = 0; i < Zones; ++i) m->zones[i].init(i);
    DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "MP3 spectrum: initialized rate=%u fft=%u/%u/%u high_hz=%.0f..%.0f bars=%d", Mp3SpectrumTap::Rate,
                FftSize[0], FftSize[1], FftSize[2], HighLowHz, HighHighHz, BarsPerZone);
    DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "MP3 spectrum: bass/mid display attack_ms=%.0f release_ms=%.0f band_gate=off",
                MeterAttackMs, MeterReleaseMs);
    DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "MP3 spectrum: bass display slew rise=%.1f fall=%.1f segments per %d ms",
                BassRisePerInterval, BassFallPerInterval, UiIntervalMs);
}
Mp3Spectrum::~Mp3Spectrum() = default;

double Mp3Spectrum::noteFrequency(int midi) { return 440.0 * std::exp2((midi - 69) / 12.0); }

Mp3Spectrum::FrequencyRange Mp3Spectrum::frequencyRange(int zone, int bar) {
    if (zone == HighZone) {
        const auto edge = [](int i) { return HighLowHz * std::pow(HighHighHz / HighLowHz, double(i) / BarsPerZone); };
        return {edge(bar), edge(bar + 1)};
    }
    const double center = noteFrequency(FirstNote[zone] + bar), halfTone = std::exp2(1.0 / 24);
    return {center / halfTone, center * halfTone};
}

void Mp3Spectrum::analyze(const Mp3SpectrumTap::Window& window, Levels& levels) {
    analyzeWindow(window, levels, false);
}

void Mp3Spectrum::analyzeWindow(const Mp3SpectrumTap::Window& window, Levels& levels, bool compensate) {
    const bool reset = m->epoch != window.epoch || m->revision != window.revision;
    m->epoch = window.epoch; m->revision = window.revision;
    for (int b = 0; b < Zones; ++b) {
        auto& z = m->zones[b];
        const unsigned hop = Mp3SpectrumTap::Hops[b], phase = window.frame % hop;
        const auto first = window.frame - phase, second = first + hop;
        const unsigned offset = Mp3SpectrumTap::Radius - FftSize[b] / 2 - phase;
        if (reset) z.previous.center = z.next.center = UINT64_MAX;
        if (z.next.center == first) std::swap(z.previous, z.next);
        z.analyze(window.pcm.data() + 2 * offset, first, z.previous);
        z.analyze(window.pcm.data() + 2 * (offset + hop), second, z.next);
        const float fraction = float(phase) / hop;
        const auto& left = compensate ? z.previous.notes : z.previous.levels;
        const auto& right = compensate ? z.next.notes : z.next.levels;
        for (int bar = 0; bar < BarsPerZone; ++bar) {
            levels[b * BarsPerZone + bar] = std::lerp(left[bar], right[bar], fraction);
        }
    }
}

void Mp3Spectrum::display(const Mp3SpectrumTap::Window& window, Levels& levels) {
    analyzeWindow(window, levels, true);
    m->meter.apply(window, levels);
}

void Mp3Spectrum::fadeDisplay(Levels& levels, double elapsedMs) { m->meter.fade(levels, elapsedMs); }

struct Mp3SpectrumWidget::State {
    State(Mp3SpectrumTap& source, ReadWindow read) : tap(source), read(std::move(read)) {}
    Mp3SpectrumTap& tap;
    ReadWindow read;
    Mp3SpectrumTap::Window window;
    std::unique_ptr<Mp3Spectrum> spectrum; // Планируется при первом показе.
    Mp3Spectrum::Levels levels{};
    QTimer timer;
    QElapsedTimer clock;
    qint64 waitingMs = 0;
    uint32_t epoch = 0;
};

Mp3SpectrumWidget::Mp3SpectrumWidget(Mp3SpectrumTap& tap, ReadWindow read, QWidget* parent)
    : QWidget(parent), m(std::make_unique<State>(tap, std::move(read))) {
    setObjectName(QStringLiteral("mp3Spectrum"));
    setAccessibleName(tr("Playback spectrum"));
    setFocusPolicy(Qt::NoFocus);
    setFixedSize(168, 72);
    m->timer.setTimerType(Qt::PreciseTimer);
    m->timer.setInterval(UiIntervalMs);
    connect(&m->timer, &QTimer::timeout, this, &Mp3SpectrumWidget::refresh);
}

Mp3SpectrumWidget::~Mp3SpectrumWidget() { m->tap.setEnabled(false); }

void Mp3SpectrumWidget::showEvent(QShowEvent* event) {
    QWidget::showEvent(event);
    if (!m->spectrum) m->spectrum = std::make_unique<Mp3Spectrum>();
    m->tap.setEnabled(true);
    m->waitingMs = 0;
    m->clock.start();
    m->timer.start();
}

void Mp3SpectrumWidget::hideEvent(QHideEvent* event) {
    m->timer.stop();
    m->tap.setEnabled(false);
    m->levels.fill(0);
    QWidget::hideEvent(event);
}

void Mp3SpectrumWidget::refresh() {
    const auto dt = m->clock.restart();
    const auto status = m->read(Mp3SpectrumTap::nowUs(), m->window);
    if (status == Mp3SpectrumTap::Status::Waiting) {
        if (m->waitingMs < 150 && (m->waitingMs += dt) >= 150) {
            DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "MP3 spectrum: waiting for output-aligned PCM window");
        }
        return;
    }
    m->waitingMs = 0;
    auto levels = m->levels;
    if (status == Mp3SpectrumTap::Status::Ready) {
        if (m->epoch != m->window.epoch) {
            m->epoch = m->window.epoch;
            DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "MP3 spectrum: aligned to output epoch=%u frame=%llu",
                        m->epoch, (unsigned long long)m->window.frame);
        }
        m->spectrum->display(m->window, levels);
    } else m->spectrum->fadeDisplay(levels, dt);
    if (m->levels != levels) { m->levels = levels; update(); }
}

void Mp3SpectrumWidget::paintEvent(QPaintEvent*) {
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);
    p.setBrush(QColor("#101923"));
    p.setPen(QColor("#3a526a"));
    p.drawRoundedRect(QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5), 6, 6);
    p.setRenderHint(QPainter::Antialiasing, false);
    const QString labels[] = {tr("Bass"), tr("Mid"), tr("High")};
    auto labelFont = font(); labelFont.setPixelSize(10); p.setFont(labelFont);
    const QColor dark("#202c3b"), cyan("#79d7ea"), gold("#ffc373");
    for (int group = 0; group < Mp3Spectrum::Zones; ++group) {
        const int x = Left + group * ZonePitch;
        for (int bar = 0; bar < Mp3Spectrum::BarsPerZone; ++bar) {
            const float level = m->levels[group * Mp3Spectrum::BarsPerZone + bar] * Segments;
            const int lit = int(std::ceil(level));
            for (int step = 0; step < Segments; ++step) {
                const QColor& bright = step < 9 ? cyan : gold;
                const QColor color = step >= lit ? dark : group == 0 && step == lit - 1 ? partialSegment(dark, bright, level - step) : bright;
                p.fillRect(x + bar * BarPitch, Baseline - (step + 1) * SegmentPitch, 3, 3, color);
            }
        }
        p.setPen(QColor("#a8bacc"));
        p.drawText(QRect(x, Baseline + 1, ZoneWidth, 14), Qt::AlignCenter, labels[group]);
    }
}

bool Mp3SpectrumWidget::event(QEvent* event) {
    if (event->type() != QEvent::ToolTip) return QWidget::event(event);
    const auto* help = static_cast<QHelpEvent*>(event);
    const int x = help->pos().x() - Left;
    if (x >= 0 && x / ZonePitch < Mp3Spectrum::Zones && x % ZonePitch < ZoneWidth && help->pos().y() < Baseline) {
        const int zone = x / ZonePitch, bar = x % ZonePitch / BarPitch;
        if (zone == Mp3Spectrum::HighZone) {
            const auto [low, high] = Mp3Spectrum::frequencyRange(zone, bar);
            QToolTip::showText(help->globalPos(), tr("%1–%2 Hz").arg(qRound(low)).arg(qRound(high)), this);
        } else {
            const int note = Mp3Spectrum::FirstNote[zone] + bar;
            QToolTip::showText(help->globalPos(), tr("%1 · %2 Hz").arg(noteLabel(note)).arg(Mp3Spectrum::noteFrequency(note), 0, 'f', 1), this);
        }
    } else QToolTip::hideText();
    return true;
}
