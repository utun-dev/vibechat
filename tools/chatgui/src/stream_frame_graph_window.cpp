#include "stream_frame_graph_window.h"
#include "call_video_wake.h"
#include "../transport/stream_bridge.h"
#include "../../../src/stream/stream_frame_meter.h"
#include "../../../src/stream/stream_latency.h"
#include <QApplication>
#include <QCloseEvent>
#include <QComboBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QLocale>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QScrollArea>
#include <QTimer>
#include <QToolButton>
#include <QVBoxLayout>
#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <limits>
#include <mutex>
#include <thread>
#include <vector>

using namespace StreamFrameGraph;

uint64_t Schedule::advance(uint64_t now) {
    const auto previous = index;
    index = std::max(index + 1, (now - base) * hz / 1000000 + 1);
    if (deadline() <= now) ++index;
    return index - previous - 1;
}

void LocalMarks::add(LocalStage stage, int64_t pts, uint64_t generation, FrameTag frame, int64_t lateUs, int64_t gpuWaitUs) {
    if (pts < 0 || !enabled.load(std::memory_order_relaxed)) return;
    auto& q = m_queues[stage];
    const unsigned tail = q.tail.load(std::memory_order_relaxed);
    if (tail - q.head.load(std::memory_order_acquire) == Capacity) { q.lost.fetch_add(1, std::memory_order_relaxed); return; }
    q.marks[tail % Capacity] = {stream_latency_now(), uint64_t(pts), generation, frame, lateUs, gpuWaitUs};
    q.tail.store(tail + 1, std::memory_order_release);
}

size_t LocalMarks::read(LocalStage stage, uint64_t until, Mark* out, size_t capacity, uint64_t& lost) {
    auto& q = m_queues[stage];
    unsigned head = q.head.load(std::memory_order_relaxed);
    const auto tail = q.tail.load(std::memory_order_acquire);
    size_t count = 0;
    while (count < capacity && head != tail && q.marks[head % Capacity].at <= until) out[count++] = q.marks[head++ % Capacity];
    q.head.store(head, std::memory_order_release);
    lost += q.lost.exchange(0, std::memory_order_relaxed);
    return count;
}

namespace {
QString graphText(const char* s) { return QCoreApplication::translate("ChatGui", s); }

constexpr uint64_t HistoryUs = 30000000;
enum Series { SourcePts, Indexed, DecodedRgb, QtPaint, DxgiPresent, EglPresent, SeriesCount };
enum Panel { RxPanel, RxLossPanel, AssemblyPanel, VideoReservesPanel, RgbReadyPanel, OutputPanel, AudioReservesPanel,
    SourcePtsPanel, SamplePanel, PanelCount };
enum MarkerKind { Discontinuity, PlaybackMode, LostMarks };
struct Point { uint64_t at; int64_t us; }; // us<0 — разомкнуть линию.
struct FramePoint { uint64_t at, pts; FrameTag frame; int64_t lateUs = -1, gpuWaitUs = -1; };
struct SkipPoint { uint64_t at; };
struct Marker { uint64_t at; MarkerKind kind; };
struct Sample {
    uint64_t at = 0, previous = 0;
    int64_t rx = -1, age = -1;
    unsigned hz = 120;
    bool estimated = false;
    StreamFrameGraphBuffers buffers;
};

template<class T, size_t Capacity> struct Ring {
    std::array<T, Capacity> data{};
    size_t tail = 0, count = 0;
    void push(T value) {
        data[tail] = value; tail = (tail + 1) % Capacity; count = std::min(count + 1, Capacity);
    }
    void copy(std::vector<T>& out, uint64_t after) const {
        out.clear();
        // Одна точка до начала окна нужна для первого отрезка и входящего интервала.
        for (size_t i = 0; i < count; ++i) {
            const size_t index = (tail + Capacity - count + i) % Capacity;
            if (i + 1 < count && data[(index + 1) % Capacity].at < after) continue;
            out.push_back(data[index]);
        }
    }
};

struct History {
    std::mutex lock;
    Ring<Sample, 4096> samples;
    Ring<stream_frame_loss, 512> losses;
    std::array<Ring<Point, 4096>, SeriesCount> cadence;
    Ring<FramePoint, 4096> assembled;
    std::array<Ring<FramePoint, 4096>, SeriesCount - QtPaint> output;
    std::array<Ring<SkipPoint, 4096>, LocalCount - DecoderSkipped> skipped;
    Ring<Marker, 512> markers;
};

struct View {
    std::vector<Sample> samples;
    std::vector<stream_frame_loss> losses;
    std::array<std::vector<Point>, SeriesCount> cadence;
    std::vector<FramePoint> assembled;
    std::array<std::vector<FramePoint>, SeriesCount - QtPaint> output;
    std::array<std::vector<SkipPoint>, LocalCount - DecoderSkipped> skipped;
    std::vector<Marker> markers;
    View() {
        samples.reserve(4096);
        losses.reserve(512);
        for (auto& series : cadence) series.reserve(4096);
        assembled.reserve(4096);
        for (auto& frames : output) frames.reserve(4096);
        for (auto& series : skipped) series.reserve(4096);
        markers.reserve(512);
    }
    void copy(History& history) {
        std::unique_lock lock(history.lock, std::try_to_lock);
        if (!lock.owns_lock()) return;
        const auto& samplesRing = history.samples;
        if (!samplesRing.count) return;
        const auto at = samplesRing.data[(samplesRing.tail + samplesRing.data.size() - 1) % samplesRing.data.size()].at;
        const auto after = at - std::min(at, HistoryUs);
        history.samples.copy(samples, after);
        history.losses.copy(losses, after);
        for (unsigned i = 0; i < SeriesCount; ++i) history.cadence[i].copy(cadence[i], after);
        history.assembled.copy(assembled, after);
        for (unsigned i = 0; i < output.size(); ++i) history.output[i].copy(output[i], after);
        for (unsigned i = 0; i < skipped.size(); ++i) history.skipped[i].copy(skipped[i], after);
        history.markers.copy(markers, after);
    }
};

const std::array<QColor, 5> Colors{QColor(75, 141, 229), QColor(37, 163, 126), QColor(216, 131, 41), QColor(192, 87, 190), QColor(225, 85, 79)};
const QColor VideoTargetColor(122, 129, 141);
const QColor DecodeBacklogColor(210, 105, 47), PaintBacklogColor(19, 151, 139);
const QColor SkippedFrameColor(208, 38, 64);
const QColor RepairedColor("#2ca36b"), UnrepairedColor("#dc5258");
const std::array<QColor, 3> FrameColors{QColor(105, 160, 185), QColor(224, 180, 34), QColor(222, 117, 41)};
const char* frameLabels[] = {"No KEY", "Full KEY", "Partial KEY"};
const char* cadenceLabels[] = {"Source PTS", "Complete frame", "Decoded RGB", "Qt paint", "DXGI submit", "EGL swap", "Time since output"};
const char* outputLabels[] = {"Painted %1 · %2", "Submitted to DXGI %1 · %2", "Swapped in EGL %1 · %2"};

QString number(double n, int digits = 1) { return QLocale().toString(n, 'f', digits); }
QString milliseconds(int64_t us) { return us < 0 ? QStringLiteral("—") : graphText("%1 ms").arg(number(us / 1000.0, 2)); }

class Canvas final : public QWidget {
    static constexpr int MinHeight = 570, AxisHeight = 21, AdvancedRow = 82;
    int m_seconds = 10;
    qreal m_hover = -1;
    std::array<QRectF, PanelCount> m_plots;
    uint64_t m_start = 0, m_end = 0;
    QScrollArea* const m_scroll;
    QToolButton* const m_advanced;
    QPlainTextEdit* const m_values;
    int mainHeight() const { return std::max(MinHeight, m_scroll->viewport()->height()); }
    void updateHeight() {
        const int extra = m_advanced->isChecked() ? 2 * AdvancedRow + AxisHeight : 0;
        setMinimumHeight(mainHeight() + extra);
        m_advanced->move(57, mainHeight() - m_advanced->height());
        update();
    }
    void inspect() {
        if (m_hover < 0 || data.samples.empty() || !m_end || m_plots[RxPanel].isEmpty()) return;
        const auto& r = m_plots[RxPanel];
        const uint64_t at = m_start + uint64_t(std::clamp(double((m_hover - r.left()) / r.width()), 0.0, 1.0) * (m_end - m_start));
        auto found = std::lower_bound(data.samples.begin(), data.samples.end(), at, [](const Sample& s, uint64_t t) { return s.at < t; });
        if (found == data.samples.end()) --found;
        const auto& s = *found;
        QString rx = s.rx < 0 ? QStringLiteral("—") : graphText("%1 B in %2").arg(QLocale().toString(qlonglong(s.rx)), milliseconds(s.at - s.previous));
        if (s.rx >= 0 && found != data.samples.begin() && (found - 1)->rx >= 0 && (found - 1)->at == s.previous)
            rx += QStringLiteral(" · ") + graphText("2 samples: %1 B in %2")
                .arg(QLocale().toString(qlonglong(s.rx + (found - 1)->rx)), milliseconds(s.at - (found - 1)->previous));
        const int64_t step = s.previous ? int64_t(s.at - s.previous) : -1;
        const int64_t error = step < 0 ? 0 : step - int64_t(std::llround(1000000.0 / s.hz));
        const auto deviation = step < 0 ? QStringLiteral("—") : (error > 0 ? QStringLiteral("+") : QString()) + number(error / 1000.0, 2);
        QString values = graphText("RX %1 · Sample %2 · Deviation %3 ms").arg(rx, milliseconds(step), deviation);
        const auto loss = std::lower_bound(data.losses.begin(), data.losses.end(), at,
            [](const stream_frame_loss& row, uint64_t t) { return row.at < t; });
        if (loss != data.losses.end() && loss->measured && loss->previous < at) {
            values += QStringLiteral("\n") + graphText("RX losses · RS recovered %1 · Not recovered %2 · %3 · Connections %4/%5")
                .arg(QLocale().toString(qulonglong(loss->repaired)), QLocale().toString(qulonglong(loss->unrepaired)),
                     milliseconds(loss->at - loss->previous), QLocale().toString(loss->measured), QLocale().toString(loss->connections));
        } else values += QStringLiteral("\n") + graphText("RX losses · No measurement");
        const char* reserves = s.buffers.output == StreamVideoOutput::EglSwap ? "Clock reserve %1 · Target %2 · Before decode %3 · Until EGL swap %4"
            : s.buffers.output == StreamVideoOutput::DxgiSubmit ? "Clock reserve %1 · Target %2 · Before decode %3 · Until DXGI submit %4"
            : "Clock reserve %1 · Target %2 · Before decode %3 · Until paint %4";
        values += QStringLiteral("\n") + graphText(reserves)
            .arg(milliseconds(s.buffers.videoUs), milliseconds(s.buffers.videoTargetUs),
                 milliseconds(s.buffers.decodeBacklogUs), milliseconds(s.buffers.paintBacklogUs));
        values += QStringLiteral("\n") + graphText("RGB ready %1 · PCM %2 · Device %3")
            .arg(s.buffers.readyFrames < 0 ? QStringLiteral("—") : QString::number(s.buffers.readyFrames),
                 milliseconds(s.buffers.pcmUs), milliseconds(s.buffers.deviceUs));
        QStringList rhythm;
        for (unsigned i = 0; i < SeriesCount; ++i) {
            const auto& points = data.cadence[i];
            if (i > QtPaint && points.empty() &&
                !((i == DxgiPresent && s.buffers.output == StreamVideoOutput::DxgiSubmit) ||
                  (i == EglPresent && s.buffers.output == StreamVideoOutput::EglSwap))) continue;
            const auto p = std::upper_bound(points.begin(), points.end(), s.at, [](uint64_t t, const Point& point) { return t < point.at; });
            const auto us = p != points.begin() && s.at - (p - 1)->at <= uint64_t(2000000 / s.hz) ? (p - 1)->us : -1;
            rhythm << QStringLiteral("%1 %2").arg(graphText(cadenceLabels[i]), milliseconds(us));
        }
        rhythm << QStringLiteral("%1 %2").arg(graphText(cadenceLabels[SeriesCount]), milliseconds(s.age));
        values += QStringLiteral("\n") + rhythm.join(QStringLiteral(" · "));
        QStringList frames;
        const auto appendFrame = [&](const std::vector<FramePoint>& points, const char* label) {
            const auto upper = std::upper_bound(points.begin(), points.end(), s.at,
                [](uint64_t t, const FramePoint& point) { return t < point.at; });
            if (upper == points.begin() || (upper - 1)->at <= s.previous) return;
            const auto& f = *(upper - 1);
            const QString id = f.frame.id ? QStringLiteral("#%1").arg(f.frame.id) : milliseconds(f.pts);
            frames << graphText(label).arg(id, graphText(frameLabels[f.frame.kind]));
            if (f.lateUs >= 0) frames << graphText("Deadline late %1 · GPU wait %2").arg(milliseconds(f.lateUs), milliseconds(f.gpuWaitUs));
        };
        appendFrame(data.assembled, "Assembled %1 · %2");
        for (unsigned i = 0; i < data.output.size(); ++i) appendFrame(data.output[i], outputLabels[i]);
        if (!frames.isEmpty()) values += QStringLiteral("\n") + frames.join(QStringLiteral("   |   "));
        if (m_values->toPlainText() != values) m_values->setPlainText(values);
    }
public:
    View data;
    explicit Canvas(QPlainTextEdit* values, QScrollArea* scroll) : QWidget(scroll), m_scroll(scroll),
        m_advanced(new QToolButton(this)), m_values(values) {
        setMinimumWidth(625); setMouseTracking(true); setObjectName(QStringLiteral("streamFrameGraphsCanvas"));
        m_advanced->setText(graphText("Additional graphs"));
        m_advanced->setObjectName(QStringLiteral("streamFrameGraphsAdvanced"));
        m_advanced->setCheckable(true); m_advanced->setArrowType(Qt::RightArrow);
        m_advanced->setToolButtonStyle(Qt::ToolButtonTextBesideIcon); m_advanced->adjustSize();
        connect(m_advanced, &QToolButton::toggled, this, [this](bool open) {
            m_advanced->setArrowType(open ? Qt::DownArrow : Qt::RightArrow);
            updateHeight();
        });
        m_scroll->viewport()->installEventFilter(this);
        updateHeight();
    }
    void range(int seconds) { m_seconds = seconds; update(); }
    void refresh(History& history) { data.copy(history); update(); }
protected:
    bool eventFilter(QObject* object, QEvent* e) override {
        if (object == m_scroll->viewport() && e->type() == QEvent::Resize) updateHeight();
        return QWidget::eventFilter(object, e);
    }
    void mouseMoveEvent(QMouseEvent* e) override { m_hover = e->pos().x(); inspect(); update(); }
    void leaveEvent(QEvent*) override { m_hover = -1; update(); } // Отсчёт остаётся доступен для прокрутки и копирования.
    void paintEvent(QPaintEvent*) override {
        QPainter p(this); p.fillRect(rect(), palette().base());
        p.setPen(palette().text().color());
        if (data.samples.empty()) { p.drawText(rect(), Qt::AlignCenter, graphText("Waiting for receiver samples…")); return; }
        m_end = data.samples.back().at;
        m_start = m_end - std::min(m_end, uint64_t(m_seconds) * 1000000);
        const qreal rgbRowHeight = std::max(10, p.fontMetrics().tightBoundingRect(QStringLiteral("012")).height() + 2);
        const qreal rgbHeight = 3 * rgbRowHeight;
        constexpr qreal TitleHeight = 19, LossHeight = 34, AssemblyMarksHeight = 10, OutputMarksHeight = 20;
        const qreal height = (mainHeight() - m_advanced->height() - AxisHeight - LossHeight - rgbHeight - 2 * TitleHeight
            - AssemblyMarksHeight - OutputMarksHeight) / 5;
        QColor grid = palette().text().color(); grid.setAlpha(45);
        QColor subtle = palette().text().color(); subtle.setAlpha(160);
        const auto first = std::lower_bound(data.samples.begin(), data.samples.end(), m_start, [](const Sample& s, uint64_t at) { return s.at < at; });
        const auto from = first == data.samples.begin() ? first : first - 1;
        const qreal left = 57, width = this->width() - left - 40;
        m_plots.fill(QRectF());
        qreal top = 0;
        const auto place = [&](Panel panel, qreal block) {
            m_plots[panel] = QRectF(left, top + 17, width, block - TitleHeight); top += block;
        };
        const auto strip = [&](qreal h) {
            const QRectF r(left, top, width, h); top += h; return r;
        };
        place(RxPanel, height); place(RxLossPanel, LossHeight + TitleHeight); place(AssemblyPanel, height);
        const auto assemblyMarks = strip(AssemblyMarksHeight);
        place(VideoReservesPanel, height); place(RgbReadyPanel, rgbHeight + TitleHeight); place(OutputPanel, height);
        const auto outputMarks = strip(OutputMarksHeight);
        place(AudioReservesPanel, height);
        const auto axis = top;
        if (m_advanced->isChecked()) { top = mainHeight(); place(SourcePtsPanel, AdvancedRow); place(SamplePanel, AdvancedRow); }
        auto x = [&](uint64_t at) { return left + width * (double(at) - double(m_start)) / (m_end - m_start); };
        const auto framePanel = [&](Panel panel, const QString& title, const QColor& titleColor) {
            const auto& r = m_plots[panel];
            p.setPen(titleColor.isValid() ? titleColor : palette().text().color()); p.drawText(QPointF(left, r.top() - 3), title);
            p.setPen(grid); p.drawRect(r);
            for (int i = 1; i < 10; ++i) p.drawLine(QPointF(left + width * i / 10, r.top()), QPointF(left + width * i / 10, r.bottom()));
            return r;
        };
        const auto appendTitle = [&](Panel panel, const QString& prefix, const QString& title, const QColor& color) {
            p.setPen(color);
            p.drawText(QPointF(left + p.fontMetrics().horizontalAdvance(prefix), m_plots[panel].top() - 3), title);
        };
        const auto drawPanel = [&](Panel panel, const QString& title, const QString& unit, double maximum, double knee = 0,
                                   const QColor& titleColor = QColor()) {
            const auto r = framePanel(panel, title, titleColor);
            p.setPen(subtle);
            p.drawText(QRectF(0, r.top() - 3, left - 5, 16), Qt::AlignRight, number(maximum, panel != RxLossPanel && maximum < 10 ? 1 : 0));
            p.drawText(QRectF(0, r.center().y() - 8, left - 5, 16), Qt::AlignRight, unit);
            p.drawText(QRectF(0, r.bottom() - 11, left - 5, 16), Qt::AlignRight, QStringLiteral("0"));
            // При длинном фризе его пик остаётся видимым, не прижимая обычный ритм к нулю.
            return [r, maximum, knee](double value) -> qreal {
                const double fraction = knee > 0 && maximum > knee
                    ? (value <= knee ? 0.72 * value / knee : 0.72 + 0.28 * (value - knee) / (maximum - knee))
                    : value / maximum;
                return r.bottom() - r.height() * std::clamp(fraction, 0.0, 1.0);
            };
        };
        auto line = [&](const QRectF& r, auto begin, auto end, auto value, auto y, QColor color, bool stairs = false) {
            p.save(); p.setClipRect(r.adjusted(0, -1, 0, 1)); p.setPen(QPen(color, 1.5));
            QPointF previous; bool have = false;
            for (auto it = begin; it != end; ++it) {
                const auto n = value(*it);
                if (n < 0) { have = false; continue; }
                QPointF point(x(it->at), y(n));
                if (!have) p.drawPoint(point);
                else if (stairs) {
                    const QPointF corner(point.x(), previous.y());
                    p.drawLine(previous, corner); p.drawLine(corner, point);
                } else p.drawLine(previous, point);
                previous = point; have = true;
            }
            p.restore();
        };
        auto drawFrameMarks = [&](const QRectF& r, const std::vector<FramePoint>& points) {
            p.save(); p.setClipRect(r);
            const auto firstMark = std::lower_bound(points.begin(), points.end(), m_start,
                [](const FramePoint& point, uint64_t at) { return point.at < at; });
            // При совпадении экранных координат полный KEY остаётся сверху.
            for (const auto kind : {STREAM_FRAME_DELTA, STREAM_FRAME_STRIPE_KEY, STREAM_FRAME_KEY}) {
                p.setPen(QPen(FrameColors[kind], kind == STREAM_FRAME_DELTA ? 1 : 2));
                for (auto it = firstMark; it != points.end() && it->at <= m_end; ++it) {
                    if (it->frame.kind != kind) continue;
                    const auto xx = x(it->at), yy = r.bottom() - 1;
                    p.drawLine(QPointF(xx, yy), QPointF(xx, yy - (kind == STREAM_FRAME_DELTA ? 5 : 8)));
                }
            }
            p.restore();
        };
        int64_t videoReserve = 25000, audioReserve = 25000, rx = 1024, age = 34000, sample = 16000;
        for (auto it = from; it != data.samples.end(); ++it) {
            videoReserve = std::max({videoReserve, it->buffers.videoUs, it->buffers.videoTargetUs, it->buffers.decodeBacklogUs, it->buffers.paintBacklogUs});
            audioReserve = std::max({audioReserve, it->buffers.pcmUs, it->buffers.deviceUs});
            rx = std::max(rx, it->rx); age = std::max(age, it->age);
            if (it->previous) sample = std::max(sample, int64_t(it->at - it->previous));
        }
        const auto yReserve = drawPanel(VideoReservesPanel, graphText("Video buffers"), graphText("ms"), videoReserve / 1000.0);
        const auto& videoPlot = m_plots[VideoReservesPanel];
        line(videoPlot, from, data.samples.end(), [](const Sample& s) { return s.buffers.videoTargetUs / 1000.0; }, yReserve, VideoTargetColor, true);
        line(videoPlot, from, data.samples.end(), [](const Sample& s) { return s.buffers.videoUs / 1000.0; }, yReserve, Colors[0], true);
        line(videoPlot, from, data.samples.end(), [](const Sample& s) { return s.buffers.paintBacklogUs / 1000.0; }, yReserve, PaintBacklogColor, true);
        line(videoPlot, from, data.samples.end(), [](const Sample& s) { return s.buffers.decodeBacklogUs / 1000.0; }, yReserve, DecodeBacklogColor, true);
        const auto rgbPlot = framePanel(RgbReadyPanel, graphText("RGB ready"), Colors[3]);
        const auto yRgb = [&](int frames) { return rgbPlot.bottom() - (frames + 0.5) * rgbRowHeight; };
        for (int frames = 0; frames <= 2; ++frames) {
            const qreal y = yRgb(frames);
            p.setPen(grid); p.drawLine(QPointF(rgbPlot.left(), y), QPointF(rgbPlot.right(), y));
            p.setPen(subtle);
            p.drawText(QRectF(0, y - 8, left - 5, 16), Qt::AlignRight | Qt::AlignVCenter, QString::number(frames));
        }
        p.save(); p.setClipRect(rgbPlot); p.setPen(QPen(Colors[3], 2));
        for (auto it = first; it != data.samples.end(); ++it) {
            const int frames = it->buffers.readyFrames;
            if (frames >= 0 && frames <= 2) p.drawPoint(QPointF(x(it->at), yRgb(frames)));
        }
        p.restore();
        const auto yAudio = drawPanel(AudioReservesPanel, graphText("Audio buffers"), graphText("ms"), audioReserve / 1000.0);
        line(m_plots[AudioReservesPanel], from, data.samples.end(), [](const Sample& s) { return s.buffers.pcmUs / 1000.0; }, yAudio, Colors[1], true);
        line(m_plots[AudioReservesPanel], from, data.samples.end(), [](const Sample& s) { return s.buffers.deviceUs / 1000.0; }, yAudio, Colors[2], true);
        const auto yRx = drawPanel(RxPanel, graphText("Stream DATA received per sample"), graphText("KiB"), rx / 1024.0);
        p.save(); p.setClipRect(m_plots[RxPanel]);
        for (auto it = from; it != data.samples.end(); ++it) if (it->rx > 0) {
            const auto y = yRx(it->rx / 1024.0);
            p.fillRect(QRectF(x(it->previous), y, std::max(qreal(1), x(it->at) - x(it->previous) - qreal(0.5)), m_plots[RxPanel].bottom() - y), Colors[0]);
        }
        p.restore();

        const auto firstLoss = std::upper_bound(data.losses.begin(), data.losses.end(), m_start,
            [](uint64_t at, const stream_frame_loss& row) { return at < row.at; });
        double maxLoss = 1;
        bool haveLoss = false;
        for (auto it = firstLoss; it != data.losses.end() && it->at <= m_end; ++it) {
            if (!it->measured) continue;
            haveLoss = true; maxLoss = std::max(maxLoss, double(it->repaired) + double(it->unrepaired));
        }
        const auto lossTitle = graphText("RX packet losses");
        const auto repairedTitle = QStringLiteral("  ·  ") + graphText("RS recovered");
        const auto yLoss = drawPanel(RxLossPanel, lossTitle, graphText("pkts"), maxLoss);
        appendTitle(RxLossPanel, lossTitle, repairedTitle, RepairedColor);
        appendTitle(RxLossPanel, lossTitle + repairedTitle, QStringLiteral("  ·  ") + graphText("Not recovered"), UnrepairedColor);
        const auto& lossPlot = m_plots[RxLossPanel];
        if (!haveLoss) { p.setPen(subtle); p.drawText(lossPlot, Qt::AlignCenter, graphText("No samples")); }
        p.save(); p.setClipRect(lossPlot);
        for (auto it = firstLoss; it != data.losses.end() && it->at <= m_end; ++it) {
            if (!it->measured || !it->previous || (!it->repaired && !it->unrepaired)) continue;
            const auto barLeft = x(it->previous), barWidth = std::max(qreal(1), x(it->at) - barLeft - qreal(0.5));
            const auto mid = yLoss(double(it->repaired)), peak = yLoss(double(it->repaired) + double(it->unrepaired));
            if (it->repaired) p.fillRect(QRectF(barLeft, mid, barWidth, lossPlot.bottom() - mid), RepairedColor);
            if (it->unrepaired) p.fillRect(QRectF(barLeft, peak, barWidth, mid - peak), UnrepairedColor);
        }
        p.restore();

        const auto cadenceStart = [&](Series series) {
            const auto& points = data.cadence[series];
            auto it = std::lower_bound(points.begin(), points.end(), m_start, [](const Point& point, uint64_t at) { return point.at < at; });
            return it == points.begin() ? it : it - 1;
        };
        const auto cadenceMax = [&](Series firstSeries, Series lastSeries, int64_t minimum) {
            for (unsigned i = firstSeries; i <= lastSeries; ++i)
                for (auto it = cadenceStart(Series(i)); it != data.cadence[i].end(); ++it) minimum = std::max(minimum, it->us);
            return minimum;
        };
        const auto drawCadence = [&](Panel panel, Series series, auto y, const QColor& color) {
            line(m_plots[panel], cadenceStart(series), data.cadence[series].end(),
                [](const Point& point) { return point.us / 1000.0; }, y, color);
        };
        const auto unit = [](int64_t maximum) { return graphText(maximum > 80000 ? "ms*" : "ms"); };
        const auto assemblyTitle = graphText("Frame assembly interval");
        const auto assemblyMax = cadenceMax(Indexed, DecodedRgb, 34000);
        const auto yAssembly = drawPanel(AssemblyPanel, assemblyTitle, unit(assemblyMax), assemblyMax / 1000.0, 80, Colors[1]);
        appendTitle(AssemblyPanel, assemblyTitle, QStringLiteral("  ·  ") + graphText("Decoded frame interval"), Colors[2]);
        drawCadence(AssemblyPanel, Indexed, yAssembly, Colors[1]); drawCadence(AssemblyPanel, DecodedRgb, yAssembly, Colors[2]);
        drawFrameMarks(assemblyMarks, data.assembled);

        const auto outputTitle = graphText("Video output interval");
        const auto outputMax = cadenceMax(QtPaint, EglPresent, age);
        const auto yOutput = drawPanel(OutputPanel, outputTitle, unit(outputMax), outputMax / 1000.0, 80, Colors[3]);
        appendTitle(OutputPanel, outputTitle, QStringLiteral("  ·  ") + graphText("Time since output"), Colors[4]);
        for (auto series : {QtPaint, DxgiPresent, EglPresent}) drawCadence(OutputPanel, series, yOutput, Colors[3]);
        line(m_plots[OutputPanel], from, data.samples.end(), [](const Sample& s) { return s.age / 1000.0; }, yOutput, Colors[4]);
        for (const auto& frames : data.output) drawFrameMarks(outputMarks, frames);
        p.save(); p.setClipRect(outputMarks); p.setPen(QPen(SkippedFrameColor, 2));
        for (const auto& points : data.skipped) {
            const auto begin = std::lower_bound(points.begin(), points.end(), m_start, [](const SkipPoint& point, uint64_t t) { return point.at < t; });
            for (auto it = begin; it != points.end() && it->at <= m_end; ++it) {
                const auto xx = x(it->at);
                p.drawLine(QPointF(xx, outputMarks.bottom() - 13), QPointF(xx, outputMarks.bottom() - 19));
            }
        }
        p.restore();

        if (m_advanced->isChecked()) {
            const auto maximum = cadenceMax(SourcePts, SourcePts, 34000);
            const auto yPts = drawPanel(SourcePtsPanel, graphText("Source PTS interval"), unit(maximum), maximum / 1000.0, 80, Colors[0]);
            drawCadence(SourcePtsPanel, SourcePts, yPts, Colors[0]);
            const auto ySample = drawPanel(SamplePanel, graphText("Time since previous sample"), graphText(sample > 40000 ? "ms*" : "ms"),
                sample / 1000.0, 40);
            line(m_plots[SamplePanel], from, data.samples.end(), [](const Sample& s) { return s.previous ? (s.at - s.previous) / 1000.0 : -1.0; },
                ySample, Colors[0]);
            p.save(); p.setClipRect(m_plots[SamplePanel]); p.setPen(QPen(subtle, 1, Qt::DashLine));
            QPainterPath target;
            for (auto it = from; it != data.samples.end(); ++it) if (it->previous) {
                const qreal y = ySample(1000.0 / it->hz);
                const QPointF begin(x(it->previous), y);
                if (target.isEmpty()) target.moveTo(begin);
                else if (target.currentPosition() != begin) target.lineTo(begin);
                target.lineTo(x(it->at), y);
            }
            p.drawPath(target);
            p.restore();
        }
        const auto paintVertical = [&](qreal xx) {
            for (const auto& r : m_plots) if (!r.isEmpty()) p.drawLine(QPointF(xx, r.top()), QPointF(xx, r.bottom()));
        };
        for (const auto& m : data.markers) {
            if (m.at < m_start || m.at > m_end) continue;
            const auto color = m.kind == Discontinuity ? Colors[4] : m.kind == PlaybackMode ? Colors[3] : Colors[2];
            p.setPen(QPen(color, 1, Qt::DotLine));
            paintVertical(x(m.at));
        }
        const auto drawAxis = [&](qreal yy) {
            p.setPen(subtle);
            for (int i = 0; i <= 5; ++i) {
                const qreal pos = left + width * i / 5;
                const double seconds = -m_seconds * (5 - i) / 5.0;
                p.drawText(QRectF(pos - 41, yy, 82, 16), Qt::AlignHCenter, graphText("%1 s").arg(number(seconds, 1)));
            }
        };
        drawAxis(axis);
        if (m_advanced->isChecked()) drawAxis(top);
        if (m_hover >= left && m_hover <= left + width) {
            p.setPen(QPen(palette().text().color(), 1, Qt::DashLine));
            paintVertical(m_hover);
        }
        inspect();
    }
};

QString legend(const char* label, const QColor& color) {
    return QStringLiteral("<span style='color:%1'>●</span> %2").arg(color.name(), graphText(label).toHtmlEscaped());
}
}

struct StreamFrameGraphWindow::Impl {
    const uint64_t id;
    LocalMarks& local;
    const std::function<StreamFrameGraphBuffers()> readBuffers;
    History history;
    std::atomic<stream_frame_meter*> meter{nullptr};
    std::atomic<bool> running{false};
    CallVideoWake wake;
    std::mutex sleepLock;
    std::condition_variable sleep;
    std::thread worker;
    QTimer repaint;
    Canvas* canvas = nullptr;
    QLabel* status = nullptr;
    QPushButton* freeze = nullptr;
    bool requested = false, bound = false;
    uint64_t started = 0;
    bool pendingWarned = false;

    Impl(uint64_t id_, LocalMarks& local_, std::function<StreamFrameGraphBuffers()> buffers)
        : id(id_), local(local_), readBuffers(std::move(buffers)) {}

    ~Impl() { stop(); }

    void update() {
        if (!requested) requested = gui_stream_frame_meter_enable(id, true);
        if (requested && !bound) {
            if (auto* shared = gui_stream_frame_meter(id)) { meter.store(shared, std::memory_order_release); bound = true; }
        }
        if (!bound && !pendingWarned && stream_latency_now() - started >= 2000000) {
            pendingWarned = true;
            DEBUG_WARN(DEBUG_CATEGORY_STREAM, "frame graphs waiting for receiver meter id=%llu requested=%d", (unsigned long long)id, requested);
        }
        if (freeze->isChecked()) return;
        canvas->refresh(history);
        if (canvas->data.samples.empty()) return;
        const auto& s = canvas->data.samples.back();
        status->setText(graphText("Target %1 samples/s · %2 ms per sample").arg(s.hz).arg(number(1000.0 / s.hz, 2))
            + (s.estimated ? QString() : QStringLiteral(" · ") + graphText("Provisional rate"))
            + (bound ? QString() : QStringLiteral(" · ") + graphText("Waiting for stream RX")));
    }

    void start() {
        started = stream_latency_now(); running = true; local.enabled = true;
        try { worker = std::thread([this] { run(); }); }
        catch (const std::system_error& error) {
            running = false; local.enabled = false;
            status->setText(graphText("Could not start receiver sampling"));
            DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "frame graphs start failed id=%llu error=%s", (unsigned long long)id, error.what());
            return;
        }
        DEBUG_INFO(DEBUG_CATEGORY_STREAM, "frame graphs opened id=%llu samples_hz=120 provisional=1", (unsigned long long)id);
        update(); repaint.start(100);
    }

    void stop() {
        repaint.stop();
        if (!running.exchange(false)) return;
        local.enabled = false;
        wake.notify();
        { std::lock_guard lock(sleepLock); sleep.notify_one(); }
        if (worker.joinable()) worker.join();
        stream_frame_meter_release(meter.exchange(nullptr));
        if (requested) gui_stream_frame_meter_enable(id, false);
        DEBUG_INFO(DEBUG_CATEGORY_STREAM, "frame graphs closed id=%llu", (unsigned long long)id);
    }

    void run() {
        Schedule schedule{started};
        uint64_t previous = 0, previousRx = 0, cursor = 0, lossCursor = 0, lastPaint = 0, lastPaintGeneration = 0, lastGeneration = 0;
        uint64_t reportAt = started, reportCount = 0, missed = 0, maxStep = 0, lost = 0, busy = 0, skippedFrames = 0;
        uint64_t lossSamples = 0, repaired = 0, unrepaired = 0, lostLossSamples = 0;
        std::array<uint64_t, 3> paintedKinds{};
        struct Frame { uint64_t at = 0, pts = 0, id = 0; uint32_t generation = 0; } last, rateBase;
        std::array<Mark, DecoderSkipped> localLast{};
        int lastMode = -1;
        bool rxKnown = false, estimated = false, fallback = !wake.valid();
        while (running.load(std::memory_order_acquire)) {
            const auto ticket = wake.ticket();
            const auto before = stream_latency_now();
            const auto due = schedule.deadline();
            if (before < due) {
                if (fallback) {
                    std::unique_lock lock(sleepLock);
                    sleep.wait_for(lock, std::chrono::microseconds(due - before), [this] { return !running.load(); });
                } else {
                    wake.wait(due, ticket);
                    if (const unsigned error = wake.takeError()) {
                        fallback = true;
                        DEBUG_WARN(DEBUG_CATEGORY_STREAM, "frame graphs timer fallback id=%llu os_error=%u", (unsigned long long)id, error);
                    }
                }
            }
            if (!running.load()) break;
            const uint64_t at = stream_latency_now();
            if (at < due) continue;
            missed += schedule.advance(at);
            Sample sample; sample.at = at; sample.previous = previous; sample.hz = schedule.hz; sample.estimated = estimated;
            auto* shared = meter.load(std::memory_order_acquire);
            if (shared) {
                const uint64_t rx = stream_frame_meter_bytes(shared);
                if (rxKnown) sample.rx = int64_t(rx - previousRx);
                else {
                    cursor = stream_frame_meter_tail(shared); lossCursor = stream_frame_meter_loss_tail(shared);
                }
                previousRx = rx; rxKnown = true;
            }
            sample.buffers = readBuffers();
            if (!sample.buffers.generation) ++busy;
            const bool generationChanged = lastGeneration && sample.buffers.generation && lastGeneration != sample.buffers.generation;
            if (sample.buffers.generation) lastGeneration = sample.buffers.generation;
            const bool modeChanged = lastMode >= 0 && sample.buffers.mode >= 0 && lastMode != sample.buffers.mode;
            if (sample.buffers.mode >= 0) lastMode = sample.buffers.mode;

            stream_frame_mark indexed[128]; stream_frame_loss losses[32]; Mark stages[LocalCount][128];
            uint64_t droppedCore = 0, droppedLoss = 0, droppedLocal[LocalCount]{};
            const size_t coreCount = shared ? stream_frame_meter_read(shared, &cursor, at, indexed, 128, &droppedCore) : 0;
            const size_t lossCount = shared ? stream_frame_meter_loss_read(shared, &lossCursor, at, losses, 32, &droppedLoss) : 0;
            size_t stageCount[LocalCount];
            for (unsigned i = 0; i < LocalCount; ++i) stageCount[i] = local.read(LocalStage(i), at, stages[i], 128, droppedLocal[i]);
            unsigned newHz = schedule.hz;
            double rateChanged = 0;
            {
                std::lock_guard lock(history.lock);
                if (droppedLoss) { history.markers.push({at, LostMarks}); lostLossSamples += droppedLoss; }
                for (size_t i = 0; i < lossCount; ++i) {
                    const auto& row = losses[i];
                    if (row.previous < started) continue;
                    history.losses.push(row);
                    if (!row.measured) continue;
                    ++lossSamples; repaired += row.repaired; unrepaired += row.unrepaired;
                }
                if (droppedCore) {
                    history.markers.push({at, LostMarks}); lost += droppedCore; last = {}; rateBase = {};
                    const auto boundary = coreCount ? indexed[0].at : at;
                    history.cadence[SourcePts].push({boundary, -1}); history.cadence[Indexed].push({boundary, -1});
                }
                for (size_t i = 0; i < coreCount; ++i) {
                    const auto& f = indexed[i];
                    if (!f.id || (last.id && f.generation != last.generation)) {
                        history.markers.push({f.at, Discontinuity}); last = {}; rateBase = {};
                        history.cadence[SourcePts].push({f.at, -1}); history.cadence[Indexed].push({f.at, -1});
                    }
                    if (!f.id) continue;
                    history.assembled.push({f.at, f.pts, {f.id, f.kind}});
                    if (last.id && f.pts > last.pts && f.at >= last.at) {
                        history.cadence[SourcePts].push({f.at, int64_t(f.pts - last.pts)});
                        history.cadence[Indexed].push({f.at, int64_t(f.at - last.at)});
                    }
                    last = {f.at, f.pts, f.id, f.generation};
                    if (!rateBase.id || f.id <= rateBase.id || f.pts <= rateBase.pts) rateBase = last;
                    if (f.id - rateBase.id >= 32) {
                        const double fps = (f.id - rateBase.id) * 1000000.0 / (f.pts - rateBase.pts);
                        newHz = 2 * unsigned(std::lround(std::clamp(fps, 1.0, 60.0)));
                        if (!estimated || newHz != schedule.hz) rateChanged = fps;
                        estimated = true; rateBase = last;
                    }
                }
                if (generationChanged) history.markers.push({at, Discontinuity});
                if (modeChanged) history.markers.push({at, PlaybackMode});
                for (unsigned i = 0; i < LocalCount; ++i) {
                    if (droppedLocal[i]) { history.markers.push({at, LostMarks}); lost += droppedLocal[i]; }
                    if (i >= DecoderSkipped) {
                        for (size_t j = 0; j < stageCount[i]; ++j) {
                            const auto& mark = stages[i][j];
                            if (mark.at >= started) { history.skipped[i - DecoderSkipped].push({mark.at}); ++skippedFrames; }
                        }
                        continue;
                    }
                    const auto series = i == Decoded ? DecodedRgb : i == Painted ? QtPaint : i == DxgiSubmitted ? DxgiPresent : EglPresent;
                    auto& prev = localLast[i];
                    if (droppedLocal[i]) {
                        prev = {};
                        history.cadence[series].push({stageCount[i] ? stages[i][0].at : at, -1});
                        if (i != Decoded) lastPaint = 0;
                    }
                    for (size_t j = 0; j < stageCount[i]; ++j) {
                        const auto& mark = stages[i][j];
                        if (mark.at < started) continue;
                        if (prev.at && prev.generation == mark.generation && mark.at >= prev.at && mark.pts > prev.pts)
                            history.cadence[series].push({mark.at, int64_t(mark.at - prev.at)});
                        else if (prev.at) history.cadence[series].push({mark.at, -1});
                        prev = mark;
                        if (i != Decoded) {
                            if (mark.at >= lastPaint) { lastPaint = mark.at; lastPaintGeneration = mark.generation; }
                            history.output[series - QtPaint].push({mark.at, mark.pts, mark.frame, mark.lateUs, mark.gpuWaitUs});
                            ++paintedKinds[mark.frame.kind];
                        }
                    }
                }
                if (lastPaint && at >= lastPaint && (!lastGeneration || lastPaintGeneration == lastGeneration))
                    sample.age = int64_t(at - lastPaint);
                history.samples.push(sample);
            }
            if (rateChanged > 0) DEBUG_INFO(DEBUG_CATEGORY_STREAM, "frame graphs rate id=%llu source_fps=%.2f samples_hz=%u",
                (unsigned long long)id, rateChanged, newHz);
            if (newHz != schedule.hz) schedule = Schedule{at, 1, newHz};
            if (previous) maxStep = std::max(maxStep, at - previous);
            previous = at; ++reportCount;
            if (at - reportAt >= 5000000) {
                DEBUG_DEBUG(DEBUG_CATEGORY_STREAM,
                    "frame graphs samples id=%llu count=%llu hz=%u max_interval_us=%llu missed=%llu buffer_unavailable=%llu rx=%d "
                    "output_no/full/partial=%llu/%llu/%llu skipped_frames=%llu rx_loss_samples=%llu repaired=%llu unrepaired=%llu",
                    (unsigned long long)id, (unsigned long long)reportCount, schedule.hz, (unsigned long long)maxStep,
                    (unsigned long long)missed, (unsigned long long)busy, rxKnown, (unsigned long long)paintedKinds[STREAM_FRAME_DELTA],
                    (unsigned long long)paintedKinds[STREAM_FRAME_KEY], (unsigned long long)paintedKinds[STREAM_FRAME_STRIPE_KEY],
                    (unsigned long long)skippedFrames, (unsigned long long)lossSamples, (unsigned long long)repaired, (unsigned long long)unrepaired);
                if (lost || lostLossSamples || maxStep >= 100000) DEBUG_WARN(DEBUG_CATEGORY_STREAM,
                    "frame graphs sampling gaps id=%llu dropped_marks=%llu dropped_loss_samples=%llu max_interval_us=%llu missed=%llu",
                    (unsigned long long)id, (unsigned long long)lost, (unsigned long long)lostLossSamples,
                    (unsigned long long)maxStep, (unsigned long long)missed);
                reportAt = at; reportCount = maxStep = missed = busy = lost = skippedFrames = 0; paintedKinds.fill(0);
                lossSamples = repaired = unrepaired = lostLossSamples = 0;
            }
        }
    }
};

StreamFrameGraphWindow::StreamFrameGraphWindow(QWidget* parent, uint64_t id, const QString& source, LocalMarks& marks,
                                               std::function<StreamFrameGraphBuffers()> buffers)
    : QWidget(parent, Qt::Window), m(std::make_unique<Impl>(id, marks, std::move(buffers))) {
    setAttribute(Qt::WA_DeleteOnClose);
    setObjectName(QStringLiteral("streamFrameGraphs"));
    setWindowTitle(graphText("Receiver graphs — %1").arg(source));
    setMinimumWidth(660); resize(920, 830);
    auto* layout = new QVBoxLayout(this);
    auto* tools = new QHBoxLayout;
    auto* range = new QComboBox(this);
    range->setObjectName(QStringLiteral("streamFrameGraphsRange"));
    range->setAccessibleName(graphText("Graph time range"));
    for (int seconds : {2, 10, 30}) range->addItem(graphText("%1 s").arg(seconds), seconds);
    range->setCurrentIndex(1);
    m->freeze = new QPushButton(graphText("Pause graph"), this); m->freeze->setCheckable(true);
    m->freeze->setObjectName(QStringLiteral("streamFrameGraphsPause"));
    m->status = new QLabel(graphText("Waiting for receiver samples…"), this);
    m->status->setObjectName(QStringLiteral("streamFrameGraphsStatus"));
    tools->addWidget(m->status, 1); tools->addWidget(range); tools->addWidget(m->freeze);
    layout->addLayout(tools);
    auto* values = new QPlainTextEdit(this); values->setObjectName(QStringLiteral("streamFrameGraphValues"));
    values->setAccessibleName(graphText("Sample at cursor"));
    values->setPlaceholderText(graphText("Move the pointer over the graphs to inspect a sample."));
    values->setReadOnly(true); values->setFrameShape(QFrame::NoFrame);
    values->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
    values->setWordWrapMode(QTextOption::WrapAtWordBoundaryOrAnywhere);
    // Переносы и дополнительные строки меняют только внутреннюю прокрутку, а не размеры графиков.
    const int valuesHeight = 5 * values->fontMetrics().lineSpacing() + int(std::ceil(2 * values->document()->documentMargin()));
    values->setFixedHeight(valuesHeight);
    DEBUG_DEBUG(DEBUG_CATEGORY_STREAM, "frame graphs sample inspector id=%llu fixed_height=%d", (unsigned long long)id, valuesHeight);
    auto* scroll = new QScrollArea(this); scroll->setFrameShape(QFrame::NoFrame);
    scroll->setWidgetResizable(true); scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m->canvas = new Canvas(values, scroll); scroll->setWidget(m->canvas); layout->addWidget(scroll, 1);
    QStringList names{legend("PCM", Colors[1]), legend("Audio device", Colors[2])};
    QStringList frames;
    for (unsigned i = 0; i < FrameColors.size(); ++i) frames << legend(frameLabels[i], FrameColors[i]);
    frames << legend("Skipped frame (upper mark)", SkippedFrameColor);
    QStringList video{legend("Clock reserve", Colors[0]), legend("Video target", VideoTargetColor),
        legend("Before decode", DecodeBacklogColor), legend("Until video output", PaintBacklogColor)};
    auto* key = new QLabel(video.join(QStringLiteral(" &nbsp; ")) + QStringLiteral("<br>") +
        names.join(QStringLiteral(" &nbsp; ")) + QStringLiteral(" &nbsp; | &nbsp; ") + frames.join(QStringLiteral(" &nbsp; "))
        + QStringLiteral("<br>") + graphText("Dotted markers — gap (red), mode change (purple), lost measurements (orange). * Upper scale compressed."), this);
    key->setTextFormat(Qt::RichText); key->setWordWrap(true);
    layout->addWidget(key); layout->addWidget(values);
    connect(range, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this, range] { m->canvas->range(range->currentData().toInt()); });
    connect(m->freeze, &QPushButton::toggled, this, [this](bool paused) {
        m->freeze->setText(graphText(paused ? "Resume graph" : "Pause graph"));
        if (!paused) m->update();
    });
    connect(&m->repaint, &QTimer::timeout, this, [this] { m->update(); });
    m->start();
}

StreamFrameGraphWindow::~StreamFrameGraphWindow() = default;
void StreamFrameGraphWindow::finish() {
    m->stop();
    if (!m->freeze->isChecked()) m->canvas->refresh(m->history);
    m->status->setText(graphText("Receiver sampling ended"));
    m->freeze->setEnabled(false);
}
void StreamFrameGraphWindow::closeEvent(QCloseEvent* event) { m->stop(); QWidget::closeEvent(event); }
