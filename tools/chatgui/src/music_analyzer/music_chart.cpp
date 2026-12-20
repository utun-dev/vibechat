#include "music_chart.h"
#include "debug_config.h"
#include <QPainter>
#include <QPainterPath>
#include <QMouseEvent>
#include <QToolTip>
#include <cmath>

namespace Music {
namespace {
constexpr int Left = 120, Top = 38;
constexpr int HitRows = std::tuple_size_v<DrumProbabilities>, DriveRow = HitRows + 4, Rows = DriveRow + 2;
constexpr QRgb Instrument[] = {0xffffb568, 0xffff8da8, 0xff70d8ff};
QColor heat(float power) {
    constexpr QRgb colors[] = {0xff121e30, 0xff283e67, 0xff086e8c, 0xff2eaba2, 0xffbace76, 0xffffc34f, 0xfffff5b5};
    float x = std::clamp((10.f * std::log10(power + 1e-12f) + 72) / 10.5f, 0.f, 6.f);
    int i = std::min(int(x), 5);
    auto channel = [&](int a, int b) { return int(a + (b - a) * (x-i)); };
    return QColor(channel(qRed(colors[i]), qRed(colors[i+1])), channel(qGreen(colors[i]), qGreen(colors[i+1])),
                  channel(qBlue(colors[i]), qBlue(colors[i+1])));
}
int mod(int value, int base) { return (value % base + base) % base; }
}

Chart::Chart(QWidget* parent) : QWidget(parent), values(Capacity), drums(Capacity * Steps) {
    setMinimumSize(640, 330);
    setMouseTracking(true);
    setAttribute(Qt::WA_OpaquePaintEvent);
    setAccessibleName(tr("Instrument levels and rhythmic activity"));
}
void Chart::reportLatency() {
    if (!measured) return;
    std::sort(latencies.begin(), latencies.begin() + measured);
    DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "Music analyzer: attack to Qt paint n=%zu median=%.1f ms p95=%.1f ms max=%.1f ms kick=%u snare=%u hats=%u",
                measured, latencies[measured / 2] / 1000., latencies[(measured * 95 - 1) / 100] / 1000., latencies[measured - 1] / 1000.,
                hitCount[0], hitCount[1], hitCount[2]);
    hitCount = {};
    measured = 0;
}
void Chart::clear() {
    reportLatency();
    painted = -1;
    for (auto& v : values) v.index = -1;
    drumEnd = 0;
    end = 0; time = 0; current = {}; factor = 0;
    lock.reset(); phrase.reset(); checkedBar = -1;
    update();
}
const DrumFrame* Chart::drumsAt(int64_t index) const {
    if (index < 0 || index >= drumEnd || drumEnd - index > int64_t(drums.size())) return nullptr;
    return &drums[index % drums.size()];
}

void Chart::appendDrums(const DrumFrame& frame) {
    auto& point = drums[frame.index % drums.size()];
    point = frame;
    point.events = {};
    drumEnd = frame.index + 1;
    for (int row = 0; row < HitRows; ++row) {
        const auto& hit = frame.events[row];
        if (hit.start >= 0) drums[hit.start % drums.size()].events[row] = hit;
    }
}

double Chart::period() const { return std::ldexp(current.grid.period, -factor); }
double Chart::bpm() const { return period() > 0 ? 60 / period() : 0; }
double Chart::origin() const {
    if (lock) return *lock;
    const auto& g = current.grid;
    double base = g.zero + std::max(g.bar, 0) * g.period;
    if (period() && phrase) {
        double step = (g.bar >= 0 ? 4 : 1) * period();
        base += std::round((*phrase - base) / step) * step;
    }
    return base;
}
void Chart::append(const Result& batch) {
    if (!current.grid.period && batch.grid.period)
        DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "Music analyzer: pulse acquired bpm=%.2f", 60 / batch.grid.period);
    if (current.stems != batch.stems && end) {
        for (auto& v : values) v.index = -1;
        phrase.reset();
    }
    current = batch;
    update(); // Дорисовать последний пакет, даже если на паузе курсор уже неподвижен.
    end = batch.index + batch.columns.size();
    for (int j = 0; j < int(batch.columns.size()); ++j) {
        const auto index = batch.index + j;
        const auto& col = batch.columns[j];
        values[index % Capacity] = {index, col};
        if (!col.motion.changed) continue;
        DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "Music analyzer: section=%s time=%.2f drive=%.0f", qPrintable(phaseName(col.motion.phase)),
                   index * .02, col.motion.drive);
        // Учитываем время подтверждения спада или возврата. Ручная привязка имеет приоритет.
        if (period() && col.motion.phase == Phase::Return) phrase = index * .02 - .25;
        if (period() && col.motion.phase == Phase::Break && !phrase) phrase = index * .02 - .55;
    }
    findPhrase();
}

void Chart::findPhrase() {
    const auto& g = current.grid;
    if (lock || phrase || !period() || g.bar < 0) return;
    const double bar = 4 * period(), zero = g.zero + g.bar * g.period;
    const auto n = int64_t(std::floor((end * .02 - zero) / bar));
    if (n == checkedBar) return;
    checkedBar = n;

    // Сравниваем уровни до и после каждого начала такта. В зачёт идёт меньшая из двух
    // перемен на расстоянии квадрата, чтобы разовое вступление не задавало фазу.
    auto boundary = [&](int64_t k) { return int64_t(std::lround(50 * (zero + k * bar))); };
    std::array<double, 16> changes{};
    Levels previous{};
    double best = 0, second = 0;
    int offset = 0;
    for (int j = 0; j <= 2 * bars; ++j) {
        const auto begin = boundary(n - 1 - j), finish = boundary(n - j);
        if (begin < 0 || finish > end) return;
        Levels levels{};
        for (auto i = begin; i < finish; ++i) {
            const auto* c = column(i);
            if (!c) return;
            for (int ch = 0; ch < 4; ++ch) levels[ch] += c->power[ch];
        }
        for (auto& v : levels) v = 10 * std::log10(v / (finish - begin) + 1e-6f);
        if (j) {
            double change = 0;
            for (int ch = 0; ch < 4; ++ch) change += std::min(12.f, std::abs(previous[ch] - levels[ch]));
            if (j <= bars) changes[j-1] = change;
            else {
                const double score = std::min(change, changes[j-bars-1]);
                if (score > best) { second = best; best = score; offset = j - bars; }
                else second = std::max(second, score);
            }
        }
        previous = levels;
    }
    if (best >= 8 && best > 1.4 * second) {
        phrase = zero + (n - offset) * bar;
        DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "Music analyzer: repeated transition anchor=%.3f bars=%d score=%.1f next=%.1f",
                    *phrase, bars, best, second);
    }
}
void Chart::setBars(int count) {
    bars = std::clamp(count, 1, 16);
    checkedBar = -1;
    update();
}
void Chart::setHistory(double count) { span = std::clamp(count, .5, 8.); update(); }
double Chart::historySeconds() const { return std::min(235., 4 * (period() ? period() : .45) * bars * span); }
void Chart::changeTempo(int shift) {
    if (!shift) { factor = 0; lock.reset(); }
    else if (period()) factor = std::clamp(factor + shift, -1, 1);
    update();
}
void Chart::anchor(double t) {
    if (!period()) return;
    lock = origin() + std::round((t - origin()) / period()) * period();
    DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "Music analyzer: manual phrase anchor=%.3f bars=%d", *lock, bars);
    update();
}
QString Chart::position() const {
    if (!period()) return tr("Finding pulse…");
    const int tick = int(std::floor((time - origin()) / period()));
    const auto tag = lock ? tr("Manual") : time - current.grid.last > 2.5 * period() ? tr("Predicting") :
                     !phrase ? tr("Estimated") : tr("Auto");
    return tr("Bar %1/%2   Beat %3   ·   %4").arg(1 + mod(tick, 4*bars)/4).arg(bars).arg(1 + mod(tick, 4)).arg(tag);
}
QString Chart::phaseName(Phase phase) const {
    switch (phase) {
    case Phase::Playing: return tr("Playing");
    case Phase::Break: return tr("Break");
    case Phase::Dip: return tr("Breakdown");
    case Phase::Return: return tr("Beat returns");
    case Phase::Quiet: return tr("Quiet");
    case Phase::Fading: return tr("Fading");
    }
    return {};
}
void Chart::setTime(double now) {
    if (time == std::max(0., now)) return;
    time = std::max(0., now);
    update();
}
double Chart::at(int x) const { return time + (x - cursor) / scale; }
const Column* Chart::column(int64_t i) const {
    if (i < 0 || i >= end || values[i % Capacity].index != i) return nullptr;
    return &values[i % Capacity].value;
}

void Chart::paintDrums(QPainter& p, double history, int track) {
    const auto first = std::max<int64_t>(0, int64_t((time - history) * 200));
    const auto last = std::min(drumEnd - 1, int64_t(time * 200));
    if (first > last) return;
    const auto xAt = [&](int64_t index) { return cursor + (index * .005 - time) * scale; };
    const auto yAt = [&](int row, float value) { return Top + (row + 1) * track - 4 - (track - 7) * value; };
    QPainterPath paths[HitRows];
    DrumProbabilities peak{};
    for (int64_t i = first; i <= last; ++i) {
        const auto& point = drums[i % drums.size()];
        bool hit = false;
        for (int row = 0; row < HitRows; ++row) {
            peak[row] = std::max(peak[row], point.probability[row]);
            if (point.events[row].start >= 0 && i > painted) {
                ++hitCount[row];
                hit = true;
            }
        }
        if (hit && point.atUs) {
            latencies[measured++] = Mp3SpectrumTap::nowUs() - point.atUs;
            if (measured == latencies.size()) reportLatency();
        }
        // Сжатие по максимуму внутри пикселя сохраняет короткие пики на длинной истории.
        if (i < last && int(xAt(i)) == int(xAt(i+1))) continue;
        for (int row = 0; row < HitRows; ++row) {
            auto& line = paths[row];
            if (!line.elementCount()) line.moveTo(xAt(first), yAt(row, peak[row]));
            line.lineTo(xAt(i), yAt(row, peak[row]));
        }
        peak = {};
    }
    painted = std::max(painted, last);
    p.save();
    p.setRenderHint(QPainter::Antialiasing);
    for (int row = 0; row < HitRows; ++row) {
        auto& line = paths[row];
        QColor color(Instrument[row]);
        p.setPen(QPen(color, 1.5));
        p.drawPath(line);
        line.lineTo(xAt(last), yAt(row, 0));
        line.lineTo(xAt(first), yAt(row, 0));
        color.setAlpha(70);
        p.fillPath(line, color);
    }
    // Вертикальная координата точки — сила, горизонтальная — исходный фронт атаки.
    p.setPen(QPen(QColor("#101923"), 1));
    for (int64_t i = first; i <= last; ++i) {
        const auto& point = drums[i % drums.size()];
        for (int row = 0; row < HitRows; ++row) {
            const auto& event = point.events[row];
            if (event.start < 0) continue;
            QColor color("#ffffff");
            color.setAlphaF(.25f + .75f * event.probability);
            p.setBrush(color);
            p.drawEllipse(QPointF(xAt(i), yAt(row, event.strength)), 2.8, 2.8);
        }
    }
    p.restore();
}

void Chart::paintEvent(QPaintEvent*) {
    QPainter p(this);
    const QColor text("#d4e4ee"), hint("#93aabd"), mint("#67e1cb"), orange("#ffb568");
    p.fillRect(rect(), QColor("#101923"));
    const QColor violet("#c2a4ff");
    const int track = (height() - Top - 36) / Rows;
    const int bottom = Top + track * Rows;
    const double beat = period() ? period() : .45;
    const double history = historySeconds();
    const double future = std::clamp(4 * beat / std::max(history, 4 * beat * bars), .06, .23);
    scale = (width() - Left - 12) / (history * (1 + future));
    cursor = Left + scale * history;
    const auto xAt = [&](double t) { return cursor + (t - time) * scale; };
    QFont label = font();
    label.setPixelSize(13); p.setFont(label);
    QStringList names = current.stems ? QStringList{tr("Drums"),tr("Bass"),tr("Vocals"),tr("Other")} :
                                       QStringList{tr("Low"),tr("Low mids"),tr("High mids"),tr("High")};
    names = QStringList{tr("Kick"), tr("Snare"), tr("Hi-hat")} + names;
    const auto* live = drumsAt(std::min(drumEnd - 1, int64_t(time * 200)));
    for (int row = 0; row <= DriveRow; ++row) {
        int y = Top + row * track;
        p.setPen(row < HitRows ? QColor(Instrument[row]) : row == DriveRow ? mint : text);
        p.drawText(QRect(12, y, Left - 16, track - 2), Qt::AlignVCenter, row == DriveRow ? tr("Drive") : names[row]);
        if (row < HitRows && live) {
            const QString value = QString::number(qRound(live->probability[row] * 100)) + QLatin1Char('%');
            p.drawText(QRect(12, y, Left - 22, track - 2), Qt::AlignVCenter | Qt::AlignRight, value);
        }
        p.fillRect(Left, y, width() - Left - 12, (row == DriveRow ? 2 : 1) * track - 2, QColor("#172535"));
    }
    const int base = Top + DriveRow * track;
    p.setPen(hint);
    const float arousal = current.columns.back().motion.arousal;
    if (arousal > 0) {
        p.setPen(violet);
        p.drawText(12, bottom - track / 2 + 4, QStringLiteral("DEAM %1/9").arg(arousal, 0, 'f', 1));
        p.setPen(hint);
    } else p.drawText(12, bottom - track / 2 + 4, QStringLiteral("0 – 100"));
    p.drawText(12, 24, QStringLiteral("−72 … −9 dBFS"));
    p.drawText(QRect(int(cursor)-52, 4, 104, 30), Qt::AlignCenter, tr("Now"));
    for (int i = 0; i < 80; ++i) p.fillRect(13+i, 29, 1, 4, heat(std::pow(10.f, (-72.f + 63.f*i/79) / 10)));
    p.setPen(QColor("#324558"));
    p.drawLine(Left, base + track, int(cursor), base + track);
    p.save();
    p.setClipRect(Left, 0, width() - Left - 12, bottom);
    const int64_t first = std::max<int64_t>(0, int64_t(std::floor((time - history) * 50)));
    QPainterPath line, neural;
    bool connected = false, neuralConnected = false;
    std::vector<std::pair<int,Phase>> marks;
    for (int64_t i = first; i < end && i * .02 <= time; ++i) {
        const auto* c = column(i);
        if (!c) { connected = neuralConnected = false; continue; }
        const int x = int(xAt(i * .02)), next = int(xAt((i+1) * .02));
        if (next != x) for (int row = 0; row < 4; ++row)
            p.fillRect(x, Top + track * (row + HitRows), next - x, track - 2, heat(c->power[row]));
        const auto phase = c->motion.phase;
        if (phase == Phase::Dip || phase == Phase::Break)
            p.fillRect(x, base, next-x, track*2 - 2, QColor("#30293b"));
        const double y = bottom - 5 - (2 * track - 10) * c->motion.drive / 100;
        if (!connected) line.moveTo(x, y); else line.lineTo(x, y);
        connected = true;
        if (c->motion.arousal > 0) {
            const double level = bottom - 5 - (2 * track - 10) * (c->motion.arousal - 1) / 8;
            if (neuralConnected) neural.lineTo(x, level); else neural.moveTo(x, level);
        }
        neuralConnected = c->motion.arousal > 0;
        if (c->motion.changed && phase != Phase::Quiet && phase != Phase::Playing) marks.emplace_back(x, phase);
    }
    p.setRenderHint(QPainter::Antialiasing);
    p.setPen(QPen(violet, 1.5)); p.drawPath(neural);
    p.setPen(QPen(mint, 2)); p.drawPath(line);
    p.setRenderHint(QPainter::Antialiasing, false);
    if (period()) {
        double zero = origin();
        int n = int(std::ceil((time - history - zero) / beat));
        for (; zero + n * beat <= at(width()); ++n) {
            double t = zero + n * beat;
            bool square = !(n % (bars * 4)), bar = !(n % 4);
            if (!square && scale * beat * (bar ? 4 : 1) < 6) continue;
            const int x = int(xAt(t));
            p.setPen(QPen(square ? orange : QColor(230,245,255,bar ? 150 : 58), square ? 2 : 1, t > time ? Qt::DashLine : Qt::SolidLine));
            p.drawLine(x, Top, x, bottom - 2);
            if (bar && t <= time && ((scale * beat >= 7 && x < cursor - 48) || (square && x < cursor - 52))) {
                p.setPen(square ? orange : hint);
                p.drawText(x+4, 24, QString::number(1 + mod(n, 4*bars)/4));
            }
        }
    }
    paintDrums(p, history, track);
    int limit = int(cursor);
    for (auto it = marks.rbegin(); it != marks.rend(); ++it) {
        const auto [x, phase] = *it;
        const QString name = phaseName(phase);
        const int length = p.fontMetrics().horizontalAdvance(name) + 10;
        p.setPen(phase == Phase::Return ? mint : orange);
        p.drawLine(x, base, x, bottom-2);
        if (x + length < limit) {
            p.fillRect(x+1, base, length, 21, QColor("#101923"));
            p.drawText(x+5, base+16, name);
            limit = x;
        }
    }
    p.setPen(mint); p.drawLine(int(cursor), Top-4, int(cursor), bottom);
    p.restore();
    p.setPen(hint);
    p.drawText(12, bottom+22, tr("● Strength"));
    for (int i = 0; i < 5; ++i) p.drawText(int(Left + (cursor - Left) * i/5.), bottom+22,
                                           tr("−%1 s").arg(history * (5-i) / 5, 0, 'f', 1));
    p.setPen(mint); p.drawText(int(cursor)-4, bottom+22, QStringLiteral("0"));
}
void Chart::mousePressEvent(QMouseEvent* e) {
    if (e->button() == Qt::LeftButton && e->pos().x() >= Left && e->pos().x() <= cursor && at(e->pos().x()) >= 0)
        anchor(at(e->pos().x()));
}
void Chart::mouseMoveEvent(QMouseEvent* e) {
    const auto t = at(e->pos().x());
    if (t < 0 || t > time || e->pos().x() < Left || e->pos().y() < Top) { QToolTip::hideText(); return; }
    const int lane = (e->pos().y() - Top) / ((height() - Top - 36) / Rows);
    if (lane < HitRows) {
        const auto index = int64_t(t * 200);
        const auto* frame = drumsAt(index);
        if (!frame) { QToolTip::hideText(); return; }
        QString info = tr("%1 s   ·   Probability %2%").arg(index * .005, 0, 'f', 3).arg(frame->probability[lane] * 100, 0, 'f', 1);
        // Ищем ближайшую отметку в пределах нескольких пикселей от указателя.
        const int radius = std::min(80, int(std::ceil(5 * 200 / scale)));
        const DrumEvent* found = nullptr;
        for (int i = 0; i <= radius && !found; ++i) {
            for (auto k : {index-i, index+i}) {
                const auto* point = drumsAt(k);
                if (point && k * .005 <= time && point->events[lane].start >= 0) {
                    found = &point->events[lane];
                    break;
                }
            }
        }
        if (found) {
            info += QLatin1Char('\n') + tr("Hit at %1 s   ·   Probability %2%   ·   Strength %3%")
                .arg(found->start * .005, 0, 'f', 3).arg(qRound(found->probability * 100)).arg(qRound(found->strength * 100));
            if (!found->final) info += QStringLiteral(" …");
        }
        QToolTip::showText(mapToGlobal(e->pos()), info, this);
        return;
    }
    const auto* c = column(int64_t(t * 50));
    if (!c || lane >= Rows) { QToolTip::hideText(); return; }
    QString info = tr("%1 s   ·   Drive %2/100   ·   %3").arg(t, 0, 'f', 2).arg(qRound(c->motion.drive)).arg(phaseName(c->motion.phase));
    if (c->motion.arousal > 0) info += QStringLiteral("   ·   DEAM %1/9").arg(c->motion.arousal, 0, 'f', 2);
    const int row = lane - HitRows;
    if (row >= 0 && row < 4) info += QStringLiteral("   %1 dBFS").arg(10*std::log10(c->power[row]+1e-12f), 0, 'f', 1);
    QToolTip::showText(mapToGlobal(e->pos()), info, this);
}
}
