#include "networktrafficwindow.h"
#include "../transport/gui_bridge.h"
#include "../../../src/chat/chat_network_stats.h"
#include "../../../lib/debug_config.h"

#include <QCloseEvent>
#include <QCoreApplication>
#include <QGridLayout>
#include <QHelpEvent>
#include <QHostAddress>
#include <QLabel>
#include <QLocale>
#include <QPainter>
#include <QPainterPath>
#include <QScrollArea>
#include <QSet>
#include <QTimer>
#include <QToolButton>
#include <QToolTip>
#include <QVBoxLayout>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <deque>
#include <utility>
#include <vector>

static QString text(const char* value) { return QCoreApplication::translate("ChatGui", value); }
static constexpr uint64_t HistoryMs = 30000, RateMs = 1000, TickMs = 250, MaxGapMs = 3 * TickMs;
static constexpr int TrafficHeight = 386, BbrTitleHeight = 24, BbrLaneHeight = 20;
static const QColor repairedColor("#2ca36b"), unrepairedColor("#dc5258");
static NetworkTrafficWindow* activeMonitor = nullptr;

/* Одна гистограмма на ядро; сериям отдельных соединений она не принадлежит. */
class TrafficPacketSizeHistogram final : public QWidget {
public:
    explicit TrafficPacketSizeHistogram(QWidget* parent) : QWidget(parent) {
        setObjectName("packetSizeHistogram"); setFixedHeight(180);
        setAccessibleName(text("Packet sizes · All connections"));
    }

    void apply(uint64_t secondEnd, const etcp_packet_sizes& sizes) {
        if (m_available && secondEnd <= m_secondEnd) return;
        m_available = true; m_secondEnd = secondEnd; m_sizes = sizes; m_max = 1;
        uint64_t totals[ETCP_PACKET_DIRECTIONS] = {};
        for (int dir = 0; dir < ETCP_PACKET_DIRECTIONS; ++dir) {
            totals[dir] = sizes.overflow[dir];
            for (uint64_t count : sizes.bins[dir]) { m_max = std::max(m_max, count); totals[dir] += count; }
        }
        DEBUG_DEBUG(DEBUG_CATEGORY_GENERAL, "packet sizes: end_s=%llu tx=%llu rx=%llu overflow_tx=%llu overflow_rx=%llu",
            (unsigned long long)secondEnd, (unsigned long long)totals[ETCP_PACKET_TX], (unsigned long long)totals[ETCP_PACKET_RX],
            (unsigned long long)sizes.overflow[ETCP_PACKET_TX], (unsigned long long)sizes.overflow[ETCP_PACKET_RX]);
        update();
    }

    void clear() { if (m_available) { m_available = false; update(); } }

protected:
    void paintEvent(QPaintEvent*) override {
        QPainter p(this); p.fillRect(rect(), palette().base());
        const auto foreground = palette().text().color();
        p.setPen(foreground);
        p.drawText(QRectF(10, 4, width() - 20, 20), Qt::AlignVCenter, text("Packet sizes · All connections"));
        const auto box = plotRect();
        if (!m_available) { p.drawText(box, Qt::AlignCenter, text("Waiting for packet size samples")); return; }
        QColor subtle = foreground; subtle.setAlphaF(.65);
        QColor grid = foreground; grid.setAlphaF(.22);
        p.setPen(subtle);
        p.drawText(QRectF(10, 24, width() - 20, 18), Qt::AlignVCenter, text("Packets in the last second"));
        const auto drawTick = [&](uint64_t tick) {
            const qreal y = box.bottom() - box.height() * (double(tick) / m_max);
            p.setPen(grid); p.drawLine(QPointF(box.left(), y), QPointF(box.right(), y));
            p.setPen(subtle); p.drawText(QRectF(0, y - 9, box.left() - 5, 18), Qt::AlignRight | Qt::AlignVCenter, number(tick));
        };
        drawTick(0);
        if (m_max > 1) drawTick(m_max / 2);
        drawTick(m_max);
        constexpr int TickStep = 250;
        for (int bytes = 0; bytes <= ETCP_PACKET_SIZE_MAX; bytes += TickStep) {
            const qreal x = box.left() + box.width() * bytes / int(ETCP_PACKET_SIZE_MAX);
            p.setPen(grid); p.drawLine(QPointF(x, box.top()), QPointF(x, box.bottom() + 3));
            p.setPen(subtle);
            const auto label = bytes == ETCP_PACKET_SIZE_MAX ? text("%1 B").arg(number(bytes)) : number(bytes);
            p.drawText(QRectF(x - 29, box.bottom() + 3, 58, 18), Qt::AlignCenter, label);
        }
        const qreal slotWidth = binWidth(box), barWidth = (slotWidth - 1) / int(ETCP_PACKET_DIRECTIONS);
        for (int dir = 0; dir < ETCP_PACKET_DIRECTIONS; ++dir) {
            for (int bin = 0; bin < ETCP_PACKET_SIZE_BINS; ++bin) {
                const auto count = m_sizes.bins[dir][bin];
                if (!count) continue;
                const qreal h = std::max<qreal>(1, box.height() * (double(count) / m_max));
                const qreal x = box.left() + bin * slotWidth + .5 + dir * barWidth;
                p.fillRect(QRectF(x, box.bottom() - h, barWidth, h), Colors[dir]);
            }
            const int x = 10 + 48 * dir;
            p.fillRect(QRect(x, height() - 20, 10, 10), Colors[dir]);
            p.setPen(foreground); p.drawText(QRect(x + 14, height() - 24, 30, 18), Qt::AlignVCenter, DirectionNames[dir]);
        }
        if (m_sizes.overflow[ETCP_PACKET_TX] || m_sizes.overflow[ETCP_PACKET_RX]) {
            p.setPen(subtle); p.drawText(QRect(106, height() - 24, width() - 116, 18), Qt::AlignVCenter,
                text("Over %1 B · TX %2 · RX %3").arg(number(ETCP_PACKET_SIZE_MAX), number(m_sizes.overflow[ETCP_PACKET_TX]),
                                                      number(m_sizes.overflow[ETCP_PACKET_RX])));
        }
    }

    bool event(QEvent* event) override {
        if (event->type() != QEvent::ToolTip) return QWidget::event(event);
        auto* help = static_cast<QHelpEvent*>(event);
        const auto box = plotRect();
        if (!m_available || !box.contains(help->pos())) { QToolTip::hideText(); event->ignore(); return true; }
        const int bin = std::min(int((help->pos().x() - box.left()) / binWidth(box)), ETCP_PACKET_SIZE_BINS - 1);
        const int from = bin * ETCP_PACKET_SIZE_STEP;
        const int to = bin == ETCP_PACKET_SIZE_BINS - 1 ? ETCP_PACKET_SIZE_MAX : from + ETCP_PACKET_SIZE_STEP - 1;
        QToolTip::showText(help->globalPos(), text("%1–%2 B · TX %3 · RX %4").arg(number(from), number(to),
            number(m_sizes.bins[ETCP_PACKET_TX][bin]), number(m_sizes.bins[ETCP_PACKET_RX][bin])), this);
        return true;
    }

private:
    inline static const QColor Colors[ETCP_PACKET_DIRECTIONS] = { QColor("#2f77ce"), QColor("#d99232") };
    inline static const QString DirectionNames[ETCP_PACKET_DIRECTIONS] = { QStringLiteral("TX"), QStringLiteral("RX") };
    static QString number(uint64_t value) { return QLocale().toString(qulonglong(value)); }
    static qreal binWidth(const QRectF& box) { return box.width() / int(ETCP_PACKET_SIZE_BINS); }
    QRectF plotRect() const {
        const int left = std::max(30, fontMetrics().horizontalAdvance(number(m_max)) + 8);
        return QRectF(left, 45, width() - left - 31, height() - 90);
    }
    etcp_packet_sizes m_sizes{};
    uint64_t m_secondEnd = 0, m_max = 1;
    bool m_available = false;
};

struct TrafficSample {
    uint64_t at, tx, rx, inflight;
    uint64_t repaired, unrepaired; // Накопительные счётчики исходов.
    double txRate, rxRate;
    bool gap;
    uint64_t lossFrom = 0, repairedDelta = 0, unrepairedDelta = 0; // 0 в lossFrom — нет базы измерения.
    uint32_t cwnd = 0, inflightHi = UINT32_MAX;
    uint8_t phase = BBR_DIAG_NONE;
};
struct TrafficSeries {
    QColor color;
    unsigned number = 0; // Номер в легенде; поколение используется только как ключ истории.
    QToolButton* button = nullptr; // Владеет панель; checked управляет кривыми и выбором источников потерь.
    std::deque<TrafficSample> samples; // Ограниченная история и накопительные счётчики для секундного среднего.
    std::deque<bbr_diag_event> events; // Фактическое время событий ядра, а не время снимка.
    uint64_t bbrEventSeq = 0;
    bool hasBbr = false;
};

/* Единственный холст панели: одна временная шкала, независимый масштаб каждого ряда. */
class TrafficCanvas : public QWidget {
public:
    explicit TrafficCanvas(QWidget* parent) : QWidget(parent) { setObjectName("trafficCanvas"); setFixedHeight(TrafficHeight); }
    QMap<quint64, TrafficSeries> series;
    uint64_t now = 0;
    void updateBbrHeight();
protected:
    void paintEvent(QPaintEvent*) override;
    bool event(QEvent*) override;
private:
    struct Marker { QPointF point; unsigned link; bbr_diag_event event; };
    std::vector<Marker> m_markers;
    void paintBbr(QPainter& painter);
};

/* Владеет историей одного подключения и кнопками общей легенды; DOWN не удаляет историю. */
class TrafficConnection : public QWidget {
public:
    explicit TrafficConnection(quint64 id, QWidget* parent) : QWidget(parent), m_id(id) {
        setObjectName(QStringLiteral("trafficConnection_%1").arg(id, 0, 16));
        auto* layout = new QVBoxLayout(this); layout->setContentsMargins(8, 8, 8, 8); layout->setSpacing(4);
        m_title = new QLabel(this); m_title->setTextFormat(Qt::PlainText);
        QFont font = m_title->font(); font.setBold(true); m_title->setFont(font); layout->addWidget(m_title);
        m_legend = new QGridLayout; m_legend->setContentsMargins(0, 0, 0, 0); m_legend->setSpacing(4);
        m_legend->setAlignment(Qt::AlignLeft); layout->addLayout(m_legend);
        m_canvas = new TrafficCanvas(this); layout->addWidget(m_canvas);
    }

    void apply(const chat_network_stats_conn& conn, const std::vector<chat_network_stats_link>& links, uint64_t at) {
        if (at <= m_canvas->now) {
            DEBUG_WARN(DEBUG_CATEGORY_GENERAL, "traffic graph: stale snapshot connection=%llx at=%llu previous=%llu",
                (unsigned long long)m_id, (unsigned long long)at, (unsigned long long)m_canvas->now); return;
        }
        QString peer = conn.peer_id ? QStringLiteral("%1").arg(conn.peer_id, 16, 16, QChar('0')) : text("Connecting");
        m_title->setText(QStringLiteral("%1 [%2] · %3").arg(QString::fromUtf8(conn.name), peer, conn.up ? "UP" : "DOWN"));
        QSet<quint64> present{0}; uint64_t inflight = 0;
        bool changed = !m_canvas->series.contains(0);
        addSeries(0, 0, QStringLiteral("CONN"), text("All links. Hide CONN to show the losses of enabled links only."));
        for (const auto& link : links) {
            present.insert(link.id); inflight += link.inflight;
            changed |= !m_canvas->series.contains(link.id);
            QString local = address(link.description.local), remote = address(link.description.remote);
            QString tooltip = QStringLiteral("%1 · %2\n%3 → %4\n%5").arg(QString::fromUtf8(link.description.protocol),
                QString::fromUtf8(link.description.socket_name), local, remote, link.description.status ? "UP" : "DOWN");
            addSeries(link.id, link.description.id, QStringLiteral("LINK%1").arg(link.description.id), tooltip);
            auto& series = m_canvas->series[link.id];
            append(series, at, link.tx_bytes, link.rx_bytes, link.inflight, link.rx_repaired, link.rx_unrepaired);
            appendBbr(series, link, at);
        }
        for (auto it = m_canvas->series.begin(); it != m_canvas->series.end();) {
            if (present.contains(it.key())) { ++it; continue; }
            DEBUG_DEBUG(DEBUG_CATEGORY_GENERAL, "traffic graph link removed: connection=%llx generation=%llu",
                (unsigned long long)m_id, (unsigned long long)it.key());
            delete it->button; it = m_canvas->series.erase(it); changed = true;
        }
        append(m_canvas->series[0], at, conn.tx_bytes, conn.rx_bytes, inflight, conn.rx_repaired, conn.rx_unrepaired);
        m_canvas->now = at;
        if (changed) arrangeLegend();
        m_canvas->updateBbrHeight();
        m_canvas->update();
    }
protected:
    void resizeEvent(QResizeEvent* event) override { QWidget::resizeEvent(event); arrangeLegend(); }
private:
    // Отдельно хранить поколение: local_link_id циклически переиспользуется транспортом.
    quint64 m_id;
    QLabel* m_title;
    QGridLayout* m_legend;
    TrafficCanvas* m_canvas;
    unsigned m_nextColor = 0;

    static QString address(const etcp_link_address& value) {
        if (!value.family) return QStringLiteral("—");
        QHostAddress host;
        if (value.family == 4) {
            quint32 ipv4 = (quint32(value.bytes[0]) << 24) | (quint32(value.bytes[1]) << 16) |
                (quint32(value.bytes[2]) << 8) | value.bytes[3];
            host.setAddress(ipv4);
        } else { Q_IPV6ADDR ipv6; memcpy(ipv6.c, value.bytes, 16); host.setAddress(ipv6); }
        return QStringLiteral("[%1]:%2").arg(host.toString()).arg(value.port);
    }

    void addSeries(quint64 id, unsigned number, const QString& name, const QString& tooltip) {
        auto it = m_canvas->series.find(id);
        if (it == m_canvas->series.end()) {
            TrafficSeries value;
            value.number = number;
            value.color = id ? QColor::fromHsv((35 + m_nextColor++ * 137) % 360, 190, 210) : QColor("#3498db");
            value.button = new QToolButton(this); value.button->setCheckable(true); value.button->setChecked(true);
            value.button->setFixedWidth(90); value.button->setCursor(Qt::PointingHandCursor);
            value.button->setObjectName(QStringLiteral("trafficSeries_%1").arg(id));
            value.button->setStyleSheet(QStringLiteral(
                "QToolButton { border: none; border-radius: 4px; padding: 3px; color: palette(placeholder-text); }"
                "QToolButton:checked { color: %1; } QToolButton:hover { background: palette(midlight); }").arg(value.color.name()));
            connect(value.button, &QToolButton::toggled, m_canvas, [this, id](bool enabled) {
                auto& item = m_canvas->series[id]; QFont font = item.button->font(); font.setStrikeOut(!enabled);
                item.button->setFont(font); m_canvas->updateBbrHeight(); m_canvas->update();
                DEBUG_DEBUG(DEBUG_CATEGORY_GENERAL, "traffic graph series: connection=%llx generation=%llu visible=%d",
                    (unsigned long long)m_id, (unsigned long long)id, enabled);
            });
            it = m_canvas->series.insert(id, value);
            DEBUG_DEBUG(DEBUG_CATEGORY_GENERAL, "traffic graph series added: connection=%llx generation=%llu color=%s",
                (unsigned long long)m_id, (unsigned long long)id, qPrintable(it->color.name()));
        }
        it->button->setText(QStringLiteral("● %1").arg(name)); it->button->setAccessibleName(name); it->button->setToolTip(tooltip);
    }

    void arrangeLegend() {
        int columns = std::max(1, (width() - 12) / 94), index = 0;
        std::vector<TrafficSeries*> ordered;
        for (auto& item : m_canvas->series) { m_legend->removeWidget(item.button); ordered.push_back(&item); }
        std::sort(ordered.begin(), ordered.end(), [](const auto* a, const auto* b) { return a->number < b->number; });
        for (auto* item : ordered) { m_legend->addWidget(item->button, index / columns, index % columns); ++index; }
    }

    // Среднее фиксируется при получении; скрытие серии не меняет её историю и вычисление скорости.
    void append(TrafficSeries& series, uint64_t at, uint64_t tx, uint64_t rx, uint64_t flight, uint64_t repaired, uint64_t unrepaired) {
        auto& history = series.samples;
        if (!history.empty() && at <= history.back().at) {
            DEBUG_WARN(DEBUG_CATEGORY_GENERAL, "traffic graph: non-increasing time connection=%llx now=%llu previous=%llu",
                (unsigned long long)m_id, (unsigned long long)at, (unsigned long long)history.back().at); return;
        }
        bool gap = history.empty() || at - history.back().at > MaxGapMs;
        if (!history.empty() && (tx < history.back().tx || rx < history.back().rx)) {
            DEBUG_WARN(DEBUG_CATEGORY_GENERAL, "traffic graph: counters regressed connection=%llx TX=%llu RX=%llu",
                (unsigned long long)m_id, (unsigned long long)tx, (unsigned long long)rx); gap = true;
        }
        TrafficSample sample{at, tx, rx, flight, repaired, unrepaired, NAN, NAN, gap};
        if (!gap) {
            const TrafficSample* first = nullptr;
            for (auto it = history.rbegin(); it != history.rend(); ++it) {
                if (at - it->at > RateMs) break;
                first = &*it;
                if (it->gap) break;
            }
            if (first) {
                sample.txRate = (tx - first->tx) * 1000.0 / (at - first->at);
                sample.rxRate = (rx - first->rx) * 1000.0 / (at - first->at);
            }
        }
        if (!history.empty() && at - history.back().at <= MaxGapMs) {
            const auto& previous = history.back();
            if (repaired >= previous.repaired && unrepaired >= previous.unrepaired) {
                sample.lossFrom = previous.at;
                sample.repairedDelta = repaired - previous.repaired; sample.unrepairedDelta = unrepaired - previous.unrepaired;
            } else DEBUG_WARN(DEBUG_CATEGORY_GENERAL, "traffic graph: loss counters regressed connection=%llx repaired=%llu unrepaired=%llu",
                (unsigned long long)m_id, (unsigned long long)repaired, (unsigned long long)unrepaired);
        }
        history.push_back(sample);
        while (history.size() > 256 || at - history.front().at > HistoryMs + RateMs) history.pop_front();
    }

    // Забрать новые события из кольца, сохраняя события даже между двумя одинаковыми фазами отсчётов.
    void appendBbr(TrafficSeries& series, const chat_network_stats_link& link, uint64_t at) {
        series.hasBbr = link.bbr_phase != BBR_DIAG_NONE;
        if (!series.hasBbr) return;
        auto& sample = series.samples.back();
        if (link.description.status) {
            sample.phase = link.bbr_phase; sample.cwnd = link.cwnd; sample.inflightHi = link.inflight_hi;
        }
        if (link.bbr_event_seq < series.bbrEventSeq) {
            DEBUG_WARN(DEBUG_CATEGORY_GENERAL, "traffic graph: BBR event counter regressed link=%llu previous=%llu new=%llu",
                (unsigned long long)link.id, (unsigned long long)series.bbrEventSeq, (unsigned long long)link.bbr_event_seq);
            series.events.clear(); series.bbrEventSeq = 0;
        }
        uint64_t fresh = link.bbr_event_seq - series.bbrEventSeq;
        if (fresh > BBR_DIAG_HISTORY && series.bbrEventSeq)
            DEBUG_DEBUG(DEBUG_CATEGORY_GENERAL, "traffic graph: BBR history overrun link=%llu skipped=%llu",
                (unsigned long long)link.id, (unsigned long long)(fresh - BBR_DIAG_HISTORY));
        for (auto i = link.bbr_event_seq - std::min<uint64_t>(fresh, BBR_DIAG_HISTORY); i < link.bbr_event_seq; i++) {
            const auto& event = link.bbr_events[i % BBR_DIAG_HISTORY];
            if (at - event.at_tb / 10 <= HistoryMs) series.events.push_back(event);
        }
        series.bbrEventSeq = link.bbr_event_seq;
        while (!series.events.empty() && (series.events.size() > 256 || at - series.events.front().at_tb / 10 > HistoryMs))
            series.events.pop_front();
    }
};

/* CONN уже включает линки. Если его скрыли, суммируем только выбранные линки в каждом общем такте. */
struct LossBar { uint64_t from = 0; double repaired = 0, unrepaired = 0; };

void TrafficCanvas::updateBbrHeight() {
    int lanes = 0;
    for (const auto& line : series) lanes += line.hasBbr && line.button->isChecked();
    int target = TrafficHeight + (lanes ? BbrTitleHeight + lanes * BbrLaneHeight : 0);
    if (maximumHeight() != target) setFixedHeight(target);
}

static QColor bbrPhaseColor(unsigned phase) {
    switch (phase) {
    case BBR_DIAG_STARTUP: case BBR_DIAG_UP: return QColor("#2ca36b");
    case BBR_DIAG_CRUISE_PROBE: return QColor("#4a9ab8");
    case BBR_DIAG_DOWN: case BBR_DIAG_DRAIN: return QColor("#d18841");
    case BBR_DIAG_RTT: return QColor("#9c69ce");
    case BBR_DIAG_REFILL: return QColor("#4a9ab8");
    default: return QColor("#78848c");
    }
}

static QString bbrReasonText(unsigned reason) {
    switch (reason) {
    case BBR_DIAG_PROBE_LOSS: return text("Loss during probe");
    case BBR_DIAG_FLAT_BW: return text("Delivery rate stopped growing");
    case BBR_DIAG_PREVIOUS_HI: return text("Previous congestion bound reached");
    case BBR_DIAG_RTT_PROBE: return text("RTT measurement");
    case BBR_DIAG_LOSS_BOUNDS: return text("Bounds updated after loss");
    case BBR_DIAG_STARTUP_LOSS: return text("Loss during startup");
    case BBR_DIAG_STARTUP_DELAY: return text("Queue delay during startup");
    case BBR_DIAG_RESET: return text("Model reset");
    case BBR_DIAG_FORWARD_QUEUE: return text("Forward queue detected");
    case BBR_DIAG_FORWARD_LOSS: return text("Forward loss above baseline");
    case BBR_DIAG_FEEDBACK_TIMEOUT: return text("Probe feedback expired");
    case BBR_DIAG_PROBE_ACCEPTED: return text("Probe step confirmed");
    case BBR_DIAG_NO_DATA: return text("No queued data");
    case BBR_DIAG_DRAINED: return text("Forward queue drained");
    default: return QString::fromLatin1(bbr_diag_reason_name(reason));
    }
}

static QString bbrMarkerTooltip(unsigned link, const bbr_diag_event& e) {
    auto bound = [](uint32_t value) { return value == UINT32_MAX ? QStringLiteral("—") : QString::number(value); };
    QString info = QStringLiteral("LINK%1 · %2 → %3 · %4\nTB %5").arg(link)
        .arg(bbr_diag_phase_name(e.from), bbr_diag_phase_name(e.to), bbrReasonText(e.reason)).arg(e.at_tb);
    info += QStringLiteral("\ninflight_hi %1 → %2 B · inflight_lo %3 → %4 B")
        .arg(bound(e.hi_before), bound(e.hi_after), bound(e.lo_before), bound(e.lo_after));
    if (e.reason != BBR_DIAG_RESET) {
        info += text("\ncwnd %1 → %2 B · Inflight %3 B · Window limited %4")
            .arg(e.cwnd_before).arg(e.cwnd_after).arg(e.flight).arg(e.cwnd_limited ? text("Yes") : text("No"));
        info += text("\nRTT %1 ms · Delivery sample %2 B/s\nLoss sample %3 B / threshold %4 B · %5")
            .arg(e.rtt_us / 1000.0, 0, 'f', 1).arg(e.delivery_Bps).arg(e.loss_bytes).arg(e.loss_threshold).arg(bbr_diag_loss_name(e.loss_sources));
    }
    if (e.forward.marks & BBR_FWD_VALID)
        info += text("\nForward delay +%1 ms · Jitter %2 ms · Missing %3 / p95 %4")
            .arg(e.forward.delay_us / 1000.0, 0, 'f', 1).arg(e.forward.jitter_us / 1000.0, 0, 'f', 1)
            .arg(e.forward.missing).arg(e.forward.missing_p95);
    if (e.probe.started_tb) {
        info += text("\nProbe %1 ms · %2 ACK rounds · hi %3 → %4 B\nACK bytes %5 · Window limited %6 · At hi %7\nProbe losses %8 B · %9")
            .arg((e.at_tb - e.probe.started_tb) / 10).arg(e.probe.rounds).arg(bound(e.probe.hi_start), bound(e.hi_after))
            .arg(e.probe.acked_bytes).arg(e.probe.limited_bytes).arg(e.probe.at_hi_bytes)
            .arg(e.probe.lost_bytes).arg(bbr_diag_loss_name(e.probe.loss_sources));
    }
    return info;
}

/* Фаза хранится между отсчётами. Точные отметки ядра разбивают интервал даже при одинаковых отсчётах. */
void TrafficCanvas::paintBbr(QPainter& p) {
    m_markers.clear();
    if (height() <= TrafficHeight) return;
    QColor foreground = palette().text().color(); p.setPen(foreground);
    p.drawText(QRectF(10, TrafficHeight, width() - 20, BbrTitleHeight), Qt::AlignVCenter,
        text("BBR · cwnd dashed · inflight_hi dotted"));
    const double left = 78, right = width() - 16;
    auto px = [&](double at) { return right - (now - at) / HistoryMs * (right - left); };
    int y = TrafficHeight + BbrTitleHeight;
    for (const auto& line : series) {
        if (!line.hasBbr || !line.button->isChecked()) continue;
        p.setPen(line.color);
        p.drawText(QRectF(0, y, left - 7, BbrLaneHeight), Qt::AlignRight | Qt::AlignVCenter, QStringLiteral("LINK%1").arg(line.number));
        const QRectF lane(left, y + 2, right - left, BbrLaneHeight - 4);
        p.save(); p.setClipRect(lane); p.fillRect(lane, palette().alternateBase());

        struct Span { double from, to; uint8_t phase; };
        std::vector<Span> spans;
        auto addSpan = [&](double from, double to, uint8_t phase) {
            if (!phase || to <= from || now - to > HistoryMs) return;
            if (!spans.empty() && spans.back().to == from && spans.back().phase == phase) spans.back().to = to;
            else spans.push_back({from, to, phase});
        };
        auto event = line.events.cbegin();
        for (size_t i = 1; i < line.samples.size(); ++i) {
            const auto& a = line.samples[i - 1]; const auto& b = line.samples[i];
            while (event != line.events.cend() && event->at_tb / 10.0 <= a.at) ++event;
            if (b.gap || !a.phase || !b.phase) continue;
            double from = a.at; uint8_t phase = a.phase;
            for (; event != line.events.cend() && event->at_tb / 10.0 <= b.at; ++event) {
                double at = event->at_tb / 10.0;
                addSpan(from, at, phase); from = at; phase = event->to;
            }
            addSpan(from, b.at, phase);
        }
        for (const auto& span : spans) {
            double x = std::max(left, px(span.from));
            QRectF segment(x, lane.top(), px(span.to) - x, lane.height());
            QColor color = bbrPhaseColor(span.phase); color.setAlphaF(.35); p.fillRect(segment, color);
            QString label = QString::fromLatin1(bbr_diag_phase_name(span.phase));
            if (segment.width() > p.fontMetrics().horizontalAdvance(label) + 4) {
                p.setPen(foreground); p.drawText(segment, Qt::AlignCenter, label);
            }
        }
        for (const auto& e : line.events) {
            double x = px(e.at_tb / 10.0), center = lane.center().y();
            bool loss = e.reason == BBR_DIAG_PROBE_LOSS || e.reason == BBR_DIAG_LOSS_BOUNDS || e.reason == BBR_DIAG_STARTUP_LOSS ||
                e.reason == BBR_DIAG_FORWARD_QUEUE || e.reason == BBR_DIAG_FORWARD_LOSS;
            if (x < left || x > right || (!loss && e.from != BBR_DIAG_UP && e.from != BBR_DIAG_CRUISE_PROBE &&
                e.to != BBR_DIAG_RTT && e.reason != BBR_DIAG_RESET)) continue;
            QColor color = loss ? unrepairedColor : e.to == BBR_DIAG_RTT ? bbrPhaseColor(e.to) : QColor("#d18841");
            QPolygonF diamond; diamond << QPointF(x, center - 6) << QPointF(x + 5, center)
                                       << QPointF(x, center + 6) << QPointF(x - 5, center);
            p.setPen(QPen(palette().base().color(), 1)); p.setBrush(color); p.drawPolygon(diamond);
            m_markers.push_back({QPointF(x, center), line.number, e});
        }
        p.restore();
        y += BbrLaneHeight;
    }
}

bool TrafficCanvas::event(QEvent* event) {
    if (event->type() != QEvent::ToolTip) return QWidget::event(event);
    auto* help = static_cast<QHelpEvent*>(event);
    const Marker* marker = nullptr; double nearest = 8;
    for (const auto& hit : m_markers) {
        double dx = std::abs(help->pos().x() - hit.point.x());
        if (dx < nearest && std::abs(help->pos().y() - hit.point.y()) <= 8) { marker = &hit; nearest = dx; }
    }
    if (marker) { QToolTip::showText(help->globalPos(), bbrMarkerTooltip(marker->link, marker->event), this); return true; }
    QToolTip::hideText(); event->ignore(); return true;
}

void TrafficCanvas::paintEvent(QPaintEvent*) {
    QPainter p(this); p.setRenderHint(QPainter::Antialiasing); p.fillRect(rect(), palette().base());
    QColor foreground = palette().text().color(), muted = foreground; muted.setAlphaF(.65);
    auto total = series.constFind(0);
    bool showTotal = total != series.cend() && total->button->isChecked();
    QMap<quint64, LossBar> lossBars;
    for (auto it = series.cbegin(); it != series.cend(); ++it) {
        if (!it->button->isChecked() || (showTotal && it.key())) continue;
        for (const auto& sample : it->samples) {
            if (!sample.lossFrom || now - sample.at > HistoryMs) continue;
            auto& bar = lossBars[sample.at];
            bar.from = std::max(bar.from, sample.lossFrom);
            bar.repaired += sample.repairedDelta; bar.unrepaired += sample.unrepairedDelta;
        }
    }
    for (int row = 0; row < 3; ++row) {
        double maximum = 1; bool have = false;
        if (row == 2) {
            for (const auto& bar : lossBars) maximum = std::max(maximum, bar.repaired + bar.unrepaired);
            have = !lossBars.isEmpty();
        } else {
            for (const auto& line : series) if (line.button->isChecked()) for (const auto& sample : line.samples) {
                double peak = row == 0 ? double(sample.inflight) : std::max(sample.txRate, sample.rxRate);
                if (now - sample.at > HistoryMs || !std::isfinite(peak)) continue;
                maximum = std::max(maximum, peak); have = true;
                if (row == 0 && sample.phase != BBR_DIAG_NONE) {
                    maximum = std::max(maximum, double(sample.cwnd));
                    if (sample.inflightHi != UINT32_MAX) maximum = std::max(maximum, double(sample.inflightHi));
                }
            }
        }
        double power = std::pow(10.0, std::floor(std::log10(maximum))), rounded = maximum / power;
        double top = (rounded <= 1 ? 1 : rounded <= 2 ? 2 : rounded <= 5 ? 5 : 10) * power;
        double factor = row == 2 ? 1 : top >= 1048576 ? 1048576 : top >= 1024 ? 1024 : 1;
        QString unit = factor == 1048576 ? "MiB" : factor == 1024 ? "KiB" : "B";
        if (row == 1) unit += "/s";
        if (row == 2) unit = text("packets per tick");
        double y = row * 122.0; QRectF box(78, y + 24, width() - 94, 76);
        p.setPen(foreground);
        QString title = row == 0 ? text("Inflight") : row == 1 ? QStringLiteral("TX / RX") : text("RX packet losses");
        title += QStringLiteral(" · ") + unit;
        p.drawText(QRectF(10, y + 2, width() - 20, 20),
            title + (have ? QString() : QStringLiteral(" · ") + text("No samples")));
        auto px = [&](uint64_t at) { return box.right() - double(now - at) / HistoryMs * box.width(); };
        auto py = [&](double v) { return box.bottom() - v / top * box.height(); };
        for (int tick = 0; tick <= 2; ++tick) {
            double v = top * tick / 2, position = py(v); p.setPen(QPen(muted, .4));
            p.drawLine(QPointF(box.left(), position), QPointF(box.right(), position));
            if (row != 2 || std::floor(v) == v) {
                p.setPen(muted); p.drawText(QRectF(0, position - 8, 70, 16), Qt::AlignRight | Qt::AlignVCenter,
                    QString::number(v / factor, 'f', factor == 1 ? 0 : 1));
            }
        }
        for (int second = -30; second <= 0; second += 10) {
            double x = box.right() + second / 30.0 * box.width(); p.setPen(QPen(muted, .4));
            p.drawLine(QPointF(x, box.top()), QPointF(x, box.bottom())); p.setPen(muted);
            p.drawText(QRectF(x - 22, box.bottom() + 2, 44, 18), Qt::AlignCenter, QStringLiteral("%1 s").arg(second));
        }
        if (row == 2) {
            int x = int(box.left());
            for (const auto& key : {std::make_pair(text("RS recovered"), repairedColor), std::make_pair(text("Not recovered"), unrepairedColor)}) {
                p.fillRect(QRectF(x, y + 125, 10, 10), key.second); x += 15;
                int labelWidth = p.fontMetrics().horizontalAdvance(key.first);
                p.setPen(foreground); p.drawText(QRectF(x, y + 120, labelWidth + 1, 20), Qt::AlignVCenter, key.first);
                x += labelWidth + 16;
            }
            p.save(); p.setClipRect(box); p.setRenderHint(QPainter::Antialiasing, false);
            for (auto it = lossBars.cbegin(); it != lossBars.cend(); ++it) {
                double left = px(it->from), right = px(it.key()), barWidth = std::max(1.0, right - left - 1);
                if (it->repaired) p.fillRect(QRectF(right - barWidth, py(it->repaired), barWidth, py(0) - py(it->repaired)), repairedColor);
                if (it->unrepaired) p.fillRect(QRectF(right - barWidth, py(it->repaired + it->unrepaired), barWidth,
                    py(it->repaired) - py(it->repaired + it->unrepaired)), unrepairedColor);
            }
            p.restore();
            continue;
        }
        p.save(); p.setClipRect(box.adjusted(-1, -1, 1, 1));
        for (auto it = series.cbegin(); it != series.cend(); ++it) {
            if (!it->button->isChecked()) continue;
            int curves = row == 1 ? 2 : it->hasBbr ? 3 : 1;
            for (int direction = 0; direction < curves; direction++) {
                QPainterPath path; bool started = false;
                for (const auto& sample : it->samples) {
                    double v = row == 1 ? (direction == 0 ? sample.txRate : sample.rxRate) : direction == 0 ? double(sample.inflight) :
                        !sample.phase ? NAN : direction == 1 ? double(sample.cwnd) : sample.inflightHi == UINT32_MAX ? NAN : double(sample.inflightHi);
                    if (now - sample.at > HistoryMs || !std::isfinite(v)) { started = false; continue; }
                    QPointF point(px(sample.at), py(v));
                    if (!started || sample.gap) path.moveTo(point); else path.lineTo(point);
                    started = true;
                }
                QColor color = row == 1 && direction == 1 ? it->color.lighter(126) : it->color;
                if (row == 0 && direction) color.setAlphaF(.8);
                auto style = direction == 0 ? Qt::SolidLine : direction == 1 ? Qt::DashLine : Qt::DotLine;
                p.setPen(QPen(color, it.key() ? 1.5 : 2.5, style)); p.drawPath(path);
            }
        }
        p.restore();
    }
    paintBbr(p);
}

static void networkSnapshot(const uint8_t* data, int len) { if (activeMonitor) activeMonitor->onSnapshot(data, len); }

NetworkTrafficWindow* NetworkTrafficWindow::showMonitor() {
    auto* window = activeMonitor;
    if (!window) window = new NetworkTrafficWindow;
    if (window->isMinimized()) window->showNormal(); else window->show();
    window->raise(); window->activateWindow();
    return window;
}

NetworkTrafficWindow::NetworkTrafficWindow() : QDialog(nullptr) {
    setObjectName("networkTrafficWindow"); setWindowTitle(text("Network Traffic")); resize(900, 850); setMinimumWidth(460);
    setAttribute(Qt::WA_DeleteOnClose); setAttribute(Qt::WA_QuitOnClose, false);
    setWindowFlags(windowFlags() & ~Qt::WindowContextHelpButtonHint);
    auto* layout = new QVBoxLayout(this);
    m_packetSizes = new TrafficPacketSizeHistogram(this); layout->addWidget(m_packetSizes);
    auto* description = new QLabel(text("Last 30 seconds · TX solid, RX dashed (1 s average) · Loss bars count packets per tick"), this);
    description->setWordWrap(true); layout->addWidget(description);
    auto* scroll = new QScrollArea(this); scroll->setWidgetResizable(true); layout->addWidget(scroll);
    auto* content = new QWidget(scroll); m_rows = new QVBoxLayout(content); m_rows->setAlignment(Qt::AlignTop);
    m_rows->setContentsMargins(0, 0, 0, 0); m_rows->setSpacing(12); scroll->setWidget(content);
    m_empty = new QLabel(text("Waiting for network statistics"), content); m_empty->setWordWrap(true); m_rows->addWidget(m_empty);
    m_timer = new QTimer(this); m_timer->setInterval(TickMs);
    connect(m_timer, &QTimer::timeout, this, &NetworkTrafficWindow::onTimerTick);
    activeMonitor = this; gui_bridge_set_network_stats_cb(networkSnapshot);
    DEBUG_INFO(DEBUG_CATEGORY_GENERAL, "network traffic window created: history_ms=30000 interval_ms=250 rate_ms=1000");
}

NetworkTrafficWindow::~NetworkTrafficWindow() {
    m_timer->stop();
    if (activeMonitor == this) { activeMonitor = nullptr; gui_bridge_set_network_stats_cb(nullptr); }
    DEBUG_DEBUG(DEBUG_CATEGORY_GENERAL, "network traffic window destroyed: connections=%d", int(m_connections.size()));
}
void NetworkTrafficWindow::showEvent(QShowEvent* event) {
    QDialog::showEvent(event); m_timer->start(); onTimerTick();
}
void NetworkTrafficWindow::hideEvent(QHideEvent* event) {
    m_timer->stop(); m_requestId = 0; m_packetSizes->clear(); QDialog::hideEvent(event);
}
void NetworkTrafficWindow::closeEvent(QCloseEvent* event) {
    QDialog::closeEvent(event);
    if (event->isAccepted() && activeMonitor == this) { activeMonitor = nullptr; gui_bridge_set_network_stats_cb(nullptr); }
}
void NetworkTrafficWindow::onTimerTick() {
    int result = gui_bridge_request_network_stats(&m_requestId);
    if (result == 0) {
        if (!m_connections.isEmpty()) DEBUG_DEBUG(DEBUG_CATEGORY_GENERAL, "traffic graphs cleared: core unavailable");
        qDeleteAll(m_connections); m_connections.clear(); m_requestId = 0; m_packetSizes->clear();
        m_empty->setText(text("Network core unavailable")); m_empty->show();
    } else if (result < 0) { m_packetSizes->clear(); m_empty->setText(text("Unable to collect network statistics")); m_empty->show(); }
}

/* Проверяем native POD и границы всех массивов до изменения существующих графиков. */
void NetworkTrafficWindow::onSnapshot(const uint8_t* data, int len) {
    if (!data || len < int(sizeof(chat_network_stats_header))) {
        DEBUG_ERROR(DEBUG_CATEGORY_GENERAL, "traffic graphs: truncated header bytes=%d", len); return;
    }
    chat_network_stats_header header; memcpy(&header, data, sizeof(header));
    if (!isVisible() || header.request_id != m_requestId || !m_requestId) return;
    if (header.failed == 1 && header.count == 0 && len == int(sizeof(header))) {
        DEBUG_WARN(DEBUG_CATEGORY_GENERAL, "traffic graphs: collection failed request=%llu", (unsigned long long)header.request_id);
        m_packetSizes->clear(); m_empty->setText(text("Unable to collect network statistics")); m_empty->show(); return;
    }
    struct Connection { chat_network_stats_conn value; std::vector<chat_network_stats_link> links; };
    std::vector<Connection> connections; QSet<quint64> present;
    const uint8_t* p = data + sizeof(header); size_t remaining = len - sizeof(header);
    auto invalid = [&] { DEBUG_ERROR(DEBUG_CATEGORY_GENERAL, "traffic graphs: invalid snapshot request=%llu count=%u bytes=%d remaining=%zu",
        (unsigned long long)header.request_id, header.count, len, remaining); };
    etcp_packet_sizes packetSizes;
    if (header.failed || !header.at_ms || remaining < sizeof(packetSizes)) { invalid(); return; }
    memcpy(&packetSizes, p, sizeof(packetSizes)); p += sizeof(packetSizes); remaining -= sizeof(packetSizes);
    if (header.count > remaining / sizeof(chat_network_stats_conn)) { invalid(); return; }
    for (uint32_t i = 0; i < header.count; ++i) {
        if (remaining < sizeof(chat_network_stats_conn)) { invalid(); return; }
        Connection conn; memcpy(&conn.value, p, sizeof(conn.value)); p += sizeof(conn.value); remaining -= sizeof(conn.value);
        if (!conn.value.id || present.contains(conn.value.id) || conn.value.up > 1 ||
            !memchr(conn.value.name, 0, sizeof(conn.value.name)) || conn.value.link_count > remaining / sizeof(chat_network_stats_link)) {
            invalid(); return;
        }
        present.insert(conn.value.id); QSet<quint64> links;
        for (uint32_t j = 0; j < conn.value.link_count; ++j) {
            chat_network_stats_link link; memcpy(&link, p, sizeof(link)); p += sizeof(link); remaining -= sizeof(link);
            if (!link.id || links.contains(link.id) || !link.description.id || link.description.status > 1 ||
                link.bbr_phase >= BBR_DIAG_PHASE_COUNT || (!link.bbr_phase && link.bbr_event_seq) ||
                !memchr(link.description.protocol, 0, sizeof(link.description.protocol)) ||
                !memchr(link.description.socket_name, 0, sizeof(link.description.socket_name)) ||
                (link.description.local.family && link.description.local.family != 4 && link.description.local.family != 6) ||
                (link.description.remote.family && link.description.remote.family != 4 && link.description.remote.family != 6)) {
                invalid(); return;
            }
            uint64_t previousTb = 0;
            for (auto k = link.bbr_event_seq - std::min<uint64_t>(link.bbr_event_seq, BBR_DIAG_HISTORY); k < link.bbr_event_seq; k++) {
                const auto& event = link.bbr_events[k % BBR_DIAG_HISTORY];
                if (!event.at_tb || event.at_tb < previousTb || event.at_tb / 10 > header.at_ms || event.probe.started_tb > event.at_tb ||
                    event.from >= BBR_DIAG_PHASE_COUNT || event.to >= BBR_DIAG_PHASE_COUNT || event.reason >= BBR_DIAG_REASON_COUNT) {
                    invalid(); return;
                }
                previousTb = event.at_tb;
            }
            links.insert(link.id); conn.links.push_back(link);
        }
        connections.push_back(std::move(conn));
    }
    if (remaining) { invalid(); return; }
    m_packetSizes->apply(header.at_ms / 1000, packetSizes);
    for (auto it = m_connections.begin(); it != m_connections.end();) {
        if (present.contains(it.key())) { ++it; continue; }
        DEBUG_DEBUG(DEBUG_CATEGORY_GENERAL, "traffic graph connection removed: id=%llx", (unsigned long long)it.key());
        delete it.value(); it = m_connections.erase(it);
    }
    for (const auto& conn : connections) {
        auto* panel = m_connections.value(conn.value.id);
        if (!panel) {
            panel = new TrafficConnection(conn.value.id, this); m_rows->addWidget(panel); m_connections.insert(conn.value.id, panel);
            DEBUG_DEBUG(DEBUG_CATEGORY_GENERAL, "traffic graph connection added: id=%llx peer=%016llx links=%u",
                (unsigned long long)conn.value.id, (unsigned long long)conn.value.peer_id, conn.value.link_count);
        }
        panel->apply(conn.value, conn.links, header.at_ms);
    }
    m_empty->setText(text("No ETCP connections")); m_empty->setVisible(connections.empty());
}
