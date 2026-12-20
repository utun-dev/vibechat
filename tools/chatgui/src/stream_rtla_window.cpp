#include "stream_rtla_window.h"
#include "counter_flash.h"
#include "debug_config.h"
#include "delay_scale.h"
#include <QCheckBox>
#include <QCoreApplication>
#include <QFontDatabase>
#include <QFrame>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QMouseEvent>
#include <QPainter>
#include <QPushButton>
#include <QScrollBar>
#include <QSignalBlocker>
#include <QTimer>
#include <QVBoxLayout>

namespace {
const QColor Panel(22, 31, 43), Field(32, 44, 59), Ink(226, 236, 245), Dim(168, 186, 204), Grid(52, 69, 88);
const QColor Route(106, 132, 157), Cyan(121, 215, 234), Green(139, 226, 173), Gold(255, 195, 115), Red(255, 142, 152);
const QColor Yellow(254, 221, 110);
constexpr int RailY = 44, RowsTop = 90, RowHeight = 46, VisibleRows = 4;
constexpr int GraphLeft = 178, GraphRightInset = 222;

QString text(const char* value) { return QCoreApplication::translate("ChatGui", value); }
QString name(const rtla::Name& bytes) {
    const auto value = rtla::nameText(bytes); return QString::fromUtf8(value.data(), int(value.size()));
}
QString ms(double value) { return QString::number(value, 'f', 1); }

QString sourceState(const rtla::SourceStats& s) { return text(s.underrunning ? "Starved" : s.playing ? "Playing" : "Buffering"); }
QString depthText(const rtla::SourceStats& s) { return text("%1–%2 ms · %3 ms average").arg(ms(s.minimumMs), ms(s.maximumMs), ms(s.averageMs)); }

void stroke(QPainter& painter, QPointF a, QPointF b, const QColor& color, qreal weight = 1) {
    painter.setPen(QPen(color, weight)); painter.drawLine(a, b);
}

void triangle(QPainter& painter, qreal x, qreal y, qreal height, const QColor& color) {
    painter.setPen(Qt::NoPen); painter.setBrush(color);
    QPolygonF points; points << QPointF(x - 6, y + height) << QPointF(x + 6, y + height) << QPointF(x, y);
    painter.drawPolygon(points);
}

QPointF mousePoint(const QMouseEvent& event) {
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
    return event.position();
#else
    return event.localPos();
#endif
}
}

/* Одна шкала между курсорами и всеми строками. Снимки RTLA не перебивают draft перетаскивания. */
class StreamRtlaMonitor final : public QWidget {
public:
    using Commit = std::function<void(unsigned, unsigned)>;
    StreamRtlaMonitor(Commit commit, QWidget* parent) : QWidget(parent), m_commit(std::move(commit)), m_scroll(new QScrollBar(Qt::Vertical, this)) {
        setObjectName(QStringLiteral("streamRtlaSources"));
        setFocusPolicy(Qt::StrongFocus); setMouseTracking(true); setFixedHeight(RowsTop + VisibleRows * RowHeight + 8);
        m_scroll->setObjectName(QStringLiteral("streamRtlaScroll")); m_scroll->setPageStep(VisibleRows); m_scroll->hide();
        connect(m_scroll, &QScrollBar::valueChanged, this, [this] { updateRows(); });
        for (auto*& label : m_names) {
            label = new QLabel(this); label->setObjectName(QStringLiteral("streamRtlaSourceName")); label->setTextFormat(Qt::PlainText);
            QFont f = font(); f.setPixelSize(12); f.setBold(true); label->setFont(f); label->hide();
        }
    }

    void setState(const rtla::AudioStatus& status, const rtla::Config& config) {
        m_sources = status.sources; m_count = 0;
        const auto now = rtla::CounterFlash::Clock::now();
        for (unsigned i = 0; i < m_sources.size(); ++i) {
            const auto& s = m_sources[i];
            if (!s.peer.port) { m_flash[i] = {}; continue; }
            m_order[m_count++] = i;
            m_flash[i].update(s.session, status.counterReset, {s.underruns, s.recovered, s.lost}, now);
        }
        m_saved = {config.minMs, config.maxMs};
        if (m_drag < 0) m_delay = m_saved;
        setAccessibleName(text("Buffer depth (ms)"));
        setAccessibleDescription(text("Minimum reserve: %1 ms · Maximum delay: %2 ms").arg(m_delay[0]).arg(m_delay[1])
            + QStringLiteral(". ") + text("Use Left/Right for minimum reserve, Shift+Left/Right for maximum delay."));
        m_scroll->setRange(0, std::max(0, m_count - VisibleRows));
        m_scroll->setVisible(m_scroll->maximum() > 0);
        updateRows();
    }

    bool hasSources() const { return m_count != 0; }

protected:
    void paintEvent(QPaintEvent*) override {
        QPainter p(this); p.setRenderHint(QPainter::Antialiasing);
        p.setPen(Grid); p.setBrush(Panel); p.drawRoundedRect(QRectF(rect()).adjusted(.5, .5, -.5, -.5), 7, 7);
        QFont small = font(); small.setPixelSize(11);
        QFont mono = QFontDatabase::systemFont(QFontDatabase::FixedFont); mono.setPixelSize(11);
        const auto label = [&](const QRectF& rect, const QString& value, const QColor& color = Dim, int align = Qt::AlignVCenter,
                               bool numeric = false) {
            p.setFont(numeric ? mono : small); p.setPen(color);
            p.drawText(rect, align, p.fontMetrics().elidedText(value, Qt::ElideRight, int(rect.width())));
        };
        const auto low = position(m_delay[0]), high = position(m_delay[1]);
        const auto right = graphRight(), graphWidth = right - GraphLeft;
        const int counters = width() - 207;
        constexpr int edges[]{0, 40, 94, 145, 181};
        const auto cell = [&](int column, int y, int h) { return QRectF(counters + edges[column], y, edges[column + 1] - edges[column], h); };
        label({GraphLeft, 5, graphWidth, 19}, text("Buffer depth (ms)"), Ink, Qt::AlignCenter);
        triangle(p, 18, 30, -7, Cyan); label({31, 16, 135, 20}, text("Minimum reserve"), Ink);
        triangle(p, 18, 45, 7, Ink); label({31, 39, 135, 20}, text("Maximum delay"), Ink);
        stroke(p, {GraphLeft, RailY}, {right, RailY}, Grid, 2);
        stroke(p, {low, RailY}, {high, RailY}, hasFocus() ? Cyan.lighter(116) : Cyan, 2);
        if (high - low < 34) {
            label({(low + high) / 2 - 34, 22, 68, 12}, QStringLiteral("%1–%2").arg(m_delay[0]).arg(m_delay[1]), Ink, Qt::AlignCenter, true);
        } else {
            label({low - 21, 22, 42, 12}, QString::number(m_delay[0]), Cyan, Qt::AlignCenter, true);
            label({high - 21, 22, 42, 12}, QString::number(m_delay[1]), Ink, Qt::AlignCenter, true);
        }
        triangle(p, low, RailY - 2, -8, Cyan);
        triangle(p, high, RailY + 1, 8, Ink);
        for (const auto value : rtla::delayTicksMs) {
            const auto x = position(value);
            stroke(p, {x, RailY + 10}, {x, RailY + 14}, Route);
            label({x - 14, RailY + 16, 28, 13}, QString::number(value), Dim, Qt::AlignCenter, true);
        }
        label({13, RowsTop - 18, 80, 16}, text("Source"));
        label({101, RowsTop - 18, 59, 16}, QStringLiteral("dBFS"), Dim, Qt::AlignRight | Qt::AlignVCenter);
        label(cell(0, RowsTop - 19, 17), text("Jit ms"), Dim, Qt::AlignCenter);
        label(cell(1, RowsTop - 19, 17), text("Underrun"), Dim, Qt::AlignCenter);
        label(cell(2, RowsTop - 19, 17), text("Recov."), Dim, Qt::AlignCenter);
        label(cell(3, RowsTop - 19, 17), text("Lost"), Dim, Qt::AlignCenter);

        const int rows = std::min(VisibleRows, m_count - m_scroll->value()), trunk = width() - 18;
        const auto now = rtla::CounterFlash::Clock::now();
        if (rows) stroke(p, {qreal(trunk), RowsTop}, {qreal(trunk), RowsTop + (rows - .5) * RowHeight}, Cyan);
        for (int i = 0; i < VisibleRows; ++i) {
            const qreal y = RowsTop + i * RowHeight;
            stroke(p, {12, y}, {qreal(trunk - 5), y}, Grid);
            if (i >= rows) continue;
            const auto index = m_order[m_scroll->value() + i]; const auto& s = m_sources[index];
            const QColor tone = s.underrunning ? Gold : Cyan;
            const auto from = position(s.minimumMs), to = position(s.maximumMs), average = position(s.averageMs);
            stroke(p, {GraphLeft, y + 15}, {right, y + 15}, Grid);
            stroke(p, {low, y + 10}, {low, y + 20}, Grid);
            stroke(p, {high, y + 10}, {high, y + 20}, Grid);
            auto span = tone; span.setAlpha(140);
            stroke(p, {from, y + 15}, {std::max(from + 1., to), y + 15}, span, 4);
            p.setPen(Qt::NoPen); p.setBrush(tone); p.drawEllipse(QPointF(average, y + 15), 3.5, 3.5);
            label({GraphLeft, y + 24, graphWidth, 16}, depthText(s));
            label({13, y + 24, 97, 16}, sourceState(s), s.underrunning ? Gold : Dim);
            drawMeter(p, y + 29, s.peakDbfs);
            const uint32_t values[]{s.underruns, s.recovered, s.lost};
            label(cell(0, int(y), RowHeight), QString::number(s.jitterMs, 'f', 2), Ink, Qt::AlignCenter, true);
            for (int j = 0; j < 3; ++j) {
                const auto color = m_flash[index].lit(j, now) ? (j == 1 ? Yellow : Red) : Ink;
                label(cell(j + 1, int(y), RowHeight), QStringLiteral("%1").arg(values[j] % 1000, 3, 10, QLatin1Char('0')), color, Qt::AlignCenter, true);
            }
            const auto mid = y + RowHeight / 2.;
            stroke(p, {qreal(trunk - 12), mid}, {qreal(trunk), mid}, Route);
            stroke(p, {qreal(trunk - 4), mid - 3}, {qreal(trunk), mid}, Route);
            stroke(p, {qreal(trunk - 4), mid + 3}, {qreal(trunk), mid}, Route);
        }
        if (!rows) {
            p.fillRect(QRectF(13, RowsTop + 1, width() - 35, VisibleRows * RowHeight - 2), Panel);
            label({16, RowsTop + 21, qreal(width() - 32), 30}, text("No incoming sources"), Dim, Qt::AlignCenter);
        }
    }

    void resizeEvent(QResizeEvent*) override {
        m_scroll->setGeometry(width() - 11, RowsTop, 7, VisibleRows * RowHeight - 4);
        for (int i = 0; i < VisibleRows; ++i) m_names[i]->setGeometry(13, RowsTop + i * RowHeight + 3, GraphLeft - 20, 20);
    }

    void mousePressEvent(QMouseEvent* event) override {
        const auto at = mousePoint(*event);
        if (event->button() != Qt::LeftButton || !onRail(at)) { QWidget::mousePressEvent(event); return; }
        const auto dl = std::abs(at.x() - position(m_delay[0])), dh = std::abs(at.x() - position(m_delay[1]));
        m_drag = std::abs(dl - dh) < 4 ? int(at.y() >= RailY) : int(dl > dh);
        setFocus(Qt::MouseFocusReason); dragTo(at.x()); event->accept();
    }

    void mouseMoveEvent(QMouseEvent* event) override {
        const auto at = mousePoint(*event);
        setCursor(m_drag >= 0 || onRail(at) ? Qt::SizeHorCursor : Qt::ArrowCursor);
        if (m_drag >= 0) dragTo(at.x());
    }

    void mouseReleaseEvent(QMouseEvent* event) override {
        if (event->button() != Qt::LeftButton || m_drag < 0) { QWidget::mouseReleaseEvent(event); return; }
        dragTo(mousePoint(*event).x()); m_drag = -1;
        m_commit(m_delay[0], m_delay[1]); event->accept();
    }

    void wheelEvent(QWheelEvent* event) override {
        if (!m_scroll->maximum() || event->angleDelta().y() == 0) { QWidget::wheelEvent(event); return; }
        m_scroll->setValue(m_scroll->value() + (event->angleDelta().y() < 0 ? 1 : -1)); event->accept();
    }

    void keyPressEvent(QKeyEvent* event) override {
        const int key = event->key();
        if (key == Qt::Key_Escape && m_drag >= 0) { m_drag = -1; m_delay = m_saved; update(); }
        else if (key == Qt::Key_PageUp || key == Qt::Key_PageDown)
            m_scroll->setValue(m_scroll->value() + (key == Qt::Key_PageUp ? -VisibleRows : VisibleRows));
        else if (key == Qt::Key_Left || key == Qt::Key_Right) {
            const int step = key == Qt::Key_Left ? -1 : 1;
            if (event->modifiers() & Qt::ShiftModifier) m_delay[1] = unsigned(std::clamp(int(m_delay[1]) + step, int(m_delay[0]), int(rtla::maxDelayMs)));
            else m_delay[0] = unsigned(std::clamp(int(m_delay[0]) + step, 1, int(m_delay[1])));
            if (m_drag < 0) m_commit(m_delay[0], m_delay[1]); else update();
        } else { QWidget::keyPressEvent(event); return; }
        event->accept();
    }

    void hideEvent(QHideEvent* event) override {
        m_drag = -1; m_delay = m_saved; QWidget::hideEvent(event);
    }

private:
    Commit m_commit;
    QScrollBar* m_scroll;
    std::array<QLabel*, VisibleRows> m_names{};
    std::array<rtla::SourceStats, rtla::maxSources> m_sources{};
    std::array<unsigned, rtla::maxSources> m_order{};
    std::array<rtla::CounterFlash, rtla::maxSources> m_flash{};
    std::array<unsigned, 2> m_saved{10, 100}, m_delay = m_saved;
    int m_count = 0, m_drag = -1; // -1 — нет захвата, 0/1 — min/max.

    qreal graphRight() const { return width() - GraphRightInset; }
    qreal position(double delay) const { return GraphLeft + (graphRight() - GraphLeft) * rtla::delayPosition(delay); }
    bool onRail(QPointF at) const { return std::abs(at.y() - RailY) <= 14 && at.x() >= GraphLeft - 8 && at.x() <= graphRight() + 8; }
    void dragTo(qreal x) {
        const auto value = rtla::delayAtPosition((x - GraphLeft) / (graphRight() - GraphLeft));
        m_delay[m_drag] = m_drag == 0 ? std::min(value, m_delay[1]) : std::max(m_delay[0], value); update();
    }

    void updateRows() {
        for (int i = 0; i < VisibleRows; ++i) {
            auto* label = m_names[i];
            const int row = m_scroll->value() + i;
            label->setVisible(row < m_count);
            if (row >= m_count) continue;
            const auto& s = m_sources[m_order[row]];
            const QString sourceName = name(s.name), address = QString::fromStdString(rtla::endpointText(s.peer));
            const auto title = sourceName.isEmpty() ? address : sourceName;
            label->setText(label->fontMetrics().elidedText(title, Qt::ElideRight, GraphLeft - 20));
            const auto detail = (sourceName.isEmpty() ? address : sourceName + QStringLiteral(" (") + address + ')') + '\n' +
                sourceState(s) + QStringLiteral(" · ") + text("%1 dBFS").arg(ms(s.peakDbfs)) + '\n' + depthText(s) + '\n' +
                text("Jit ms") + ' ' + QString::number(s.jitterMs, 'f', 2) + '\n' +
                QStringLiteral("%1 %2 · %3 %4 · %5 %6").arg(text("Underrun")).arg(s.underruns).arg(text("Recovered"))
                    .arg(s.recovered).arg(text("Lost")).arg(s.lost);
            label->setToolTip(QStringLiteral("<qt>") + detail.toHtmlEscaped().replace('\n', QStringLiteral("<br>")) + QStringLiteral("</qt>"));
            label->setAccessibleName(title); label->setAccessibleDescription(detail);
        }
        update();
    }

    static void drawMeter(QPainter& p, qreal y, double peak) {
        constexpr qreal left = 111, right = 161, h = 6;
        const auto at = [](double db) { return left + (right - left) * std::clamp(1. - db / rtla::meterFloorDbfs, 0., 1.); };
        const auto level = at(peak), hot = at(-12.);
        p.fillRect(QRectF(left, y, right - left, h), Grid);
        p.fillRect(QRectF(left, y, std::min(level, hot) - left, h), Green);
        if (level > hot) p.fillRect(QRectF(hot, y, level - hot, h), Gold);
        for (int db : {-48, -36, -24, -12, -6}) stroke(p, {at(db), y}, {at(db), y + h}, Panel);
        if (peak >= 0) p.fillRect(QRectF(right - 3, y, 3, h), Red);
    }
};

QJsonObject streamRtlaSave(const rtla::Config& config) {
    return {{"listen", QString::fromStdString(rtla::endpointText(config.listen))}, {"name", name(config.name)},
        {"min_ms", config.minMs}, {"max_ms", config.maxMs}};
}

bool streamRtlaRestore(const QJsonObject& value, rtla::Config& config) {
    auto restored = StreamRtlaInput::defaults();
    if (!value.isEmpty()) {
        const auto endpoint = value.value("listen"), label = value.value("name");
        const auto minimum = value.value("min_ms").toInt(), maximum = value.value("max_ms").toInt();
        if (!endpoint.isString() || !label.isString() || minimum < 1 || maximum < minimum || maximum > int(rtla::maxDelayMs)
            || !rtla::parseEndpoint(endpoint.toString().toStdString(), restored.listen)
            || !rtla::parseName(label.toString().toStdString(), restored.name)) {
            DEBUG_WARN(DEBUG_CATEGORY_STREAM, "RTLA saved receiver settings invalid; using defaults"); return false;
        }
        restored.minMs = uint16_t(minimum); restored.maxMs = uint16_t(maximum);
    }
    config = restored; return true;
}

StreamRtlaWindow::StreamRtlaWindow(StreamRtlaInput& receiver, QWidget* parent) : QDialog(parent), m_receiver(receiver) {
    setObjectName(QStringLiteral("streamRtlaWindow")); setWindowTitle(text("RTLA settings")); setMinimumWidth(624);
    setStyleSheet(QStringLiteral(R"QSS(
        QDialog#streamRtlaWindow { background: #161f2b; color: #e2ecf5; }
        QLabel { color: #e2ecf5; background: transparent; }
        QLabel#rtlaMuted { color: #a8bacc; }
        QLabel#rtlaMode { color: #79d7ea; padding: 3px 8px; border: 1px solid #344558; border-radius: 4px; background: #202c3b; }
        QFrame#rtlaListenCard { border: 1px solid #344558; border-radius: 7px; background: #182332; }
        QLineEdit { color: #e2ecf5; padding: 4px 8px; background: #202c3b; border: 1px solid #405369; border-radius: 4px;
                    selection-color: #161f2b; selection-background-color: #79d7ea; }
        QLineEdit:focus { border-color: #79d7ea; }
        QLabel#streamRtlaError { color: #ff8e98; }
        QPushButton { color: #e2ecf5; padding: 4px 10px; background: #202c3b; border: 1px solid #405369; border-radius: 4px; }
        QPushButton:hover, QPushButton:focus { color: #79d7ea; border-color: #79d7ea; }
        QPushButton:pressed { background: #344558; }
        QPushButton#streamRtlaPower:checked { color: #8be2ad; background: #223b37; border-color: #5aae89; }
        QCheckBox { color: #e2ecf5; }
        QCheckBox:disabled { color: #7a8b9b; }
        QScrollBar:vertical { width: 7px; background: #202c3b; border-radius: 3px; margin: 0; }
        QScrollBar::handle:vertical { min-height: 16px; border-radius: 3px; background: #6a849d; }
        QScrollBar::handle:vertical:hover { background: #79d7ea; }
        QScrollBar::add-line:vertical, QScrollBar::sub-line:vertical { height: 0; }
        QScrollBar::add-page:vertical, QScrollBar::sub-page:vertical { background: transparent; }
    )QSS"));
    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(15, 11, 15, 12); layout->setSpacing(9);
    auto* header = new QHBoxLayout;
    auto* logo = new QLabel(QStringLiteral("RTLA"), this);
    QFont logoFont = logo->font(); logoFont.setPixelSize(24); logoFont.setBold(true); logo->setFont(logoFont);
    auto* subtitle = new QLabel(QStringLiteral("Realtime LAN Audio"), this); subtitle->setObjectName(QStringLiteral("rtlaMuted"));
    auto* mode = new QLabel(QStringLiteral("UDP / IPv4"), this); mode->setObjectName(QStringLiteral("rtlaMode"));
    m_power = new QPushButton(text("Enable RTLA"), this); m_power->setObjectName(QStringLiteral("streamRtlaPower"));
    m_power->setCheckable(true); m_power->setAutoDefault(false);
    connect(m_power, &QPushButton::toggled, this, &StreamRtlaWindow::powerChanged);
    header->addWidget(logo); header->addSpacing(2); header->addWidget(subtitle); header->addStretch(); header->addWidget(mode); header->addWidget(m_power);
    layout->addLayout(header);

    auto* card = new QFrame(this); card->setObjectName(QStringLiteral("rtlaListenCard"));
    auto* listen = new QVBoxLayout(card); listen->setContentsMargins(12, 8, 12, 8); listen->setSpacing(5);
    auto* fields = new QHBoxLayout;
    auto* identity = new QVBoxLayout; identity->setSpacing(4);
    auto* endpoint = new QVBoxLayout; endpoint->setSpacing(4);
    m_name = new QLineEdit(this); m_name->setObjectName(QStringLiteral("streamRtlaName"));
    auto* nameLabel = new QLabel(text("Listener name"), card); nameLabel->setBuddy(m_name);
    identity->addWidget(nameLabel); identity->addWidget(m_name); fields->addLayout(identity, 2);
    auto* address = new QHBoxLayout;
    m_ip = new QLineEdit(this); m_ip->setObjectName(QStringLiteral("streamRtlaIp")); m_ip->setPlaceholderText(QStringLiteral("IPv4"));
    m_port = new QLineEdit(this); m_port->setObjectName(QStringLiteral("streamRtlaPort")); m_port->setPlaceholderText(text("Port"));
    m_port->setAccessibleName(text("Port")); m_port->setFixedWidth(78);
    auto mono = QFontDatabase::systemFont(QFontDatabase::FixedFont); mono.setPixelSize(12);
    m_ip->setFont(mono); m_port->setFont(mono);
    auto* addressLabel = new QLabel(text("Listen address"), card); addressLabel->setBuddy(m_ip);
    address->addWidget(m_ip, 1); address->addWidget(m_port);
    endpoint->addWidget(addressLabel); endpoint->addLayout(address); fields->addLayout(endpoint, 3); listen->addLayout(fields);
    m_muteWithMic = new QCheckBox(text("Mute also affects RTLA"), card);
    m_muteWithMic->setObjectName(QStringLiteral("streamRtlaMuteWithMic"));
    m_muteWithMic->setToolTip(text("When unchecked, Mute only silences the microphone."));
    connect(m_muteWithMic, &QCheckBox::toggled, this, &StreamRtlaWindow::muteWithMicChanged);
    listen->addWidget(m_muteWithMic);
    m_status = new QLabel(this); m_status->setObjectName(QStringLiteral("streamRtlaStatus")); m_status->setWordWrap(true);
    m_error = new QLabel(this); m_error->setObjectName(QStringLiteral("streamRtlaError")); m_error->setWordWrap(true);
    listen->addWidget(m_status); listen->addWidget(m_error); m_error->hide(); layout->addWidget(card);

    auto* sourceHeader = new QHBoxLayout;
    auto* incoming = new QLabel(text("Incoming sources"), this);
    QFont heading = incoming->font(); heading.setPixelSize(14); heading.setBold(true); incoming->setFont(heading);
    auto* clear = new QPushButton(text("Clear counters"), this); clear->setObjectName(QStringLiteral("streamRtlaClear")); clear->setAutoDefault(false);
    sourceHeader->addWidget(incoming); sourceHeader->addStretch(); sourceHeader->addWidget(clear); layout->addLayout(sourceHeader);
    m_monitor = new StreamRtlaMonitor([this](unsigned minimum, unsigned maximum) { applyDelays(minimum, maximum); }, this);
    layout->addWidget(m_monitor); layout->addStretch();
    showSettings(m_receiver.config());
    for (auto* field : {m_ip, m_port, m_name}) connect(field, &QLineEdit::editingFinished, this, &StreamRtlaWindow::apply);
    connect(clear, &QPushButton::clicked, this, [this] { m_receiver.clearCounters(); });
    auto* timer = new QTimer(this); timer->setInterval(100); timer->start();
    connect(timer, &QTimer::timeout, this, [this] { if (isVisible()) refresh(); }); refresh();
    resize(652, sizeHint().height());
}

void StreamRtlaWindow::setControls(bool enabled, bool muteWithMic, bool canChange) {
    const QSignalBlocker powerBlocked(m_power), muteBlocked(m_muteWithMic);
    m_power->setEnabled(canChange); m_power->setChecked(enabled);
    m_power->setText(text(enabled ? "RTLA enabled" : "Enable RTLA"));
    m_muteWithMic->setEnabled(canChange); m_muteWithMic->setChecked(muteWithMic);
    refresh();
}

void StreamRtlaWindow::showSettings(const rtla::Config& config) {
    m_ip->setText(config.listen.port ? QString::fromStdString(rtla::ipText(config.listen)) : QString());
    m_port->setText(config.listen.port ? QString::number(config.listen.port) : QString());
    m_name->setText(name(config.name));
}

void StreamRtlaWindow::apply() {
    const auto previous = m_receiver.config();
    auto config = previous;
    const QString ip = m_ip->text().trimmed(), port = m_port->text().trimmed();
    QString endpoint;
    if (ip.contains(':')) endpoint = ip;
    else if (port.contains(':')) endpoint = port;
    else if (!ip.isEmpty() || !port.isEmpty()) endpoint = ip + ':' + port;
    QString error;
    if (!rtla::parseEndpoint(endpoint.toStdString(), config.listen)) error = text("Enter a valid IPv4 address and UDP port.");
    else if (!rtla::parseName(m_name->text().toStdString(), config.name)) error = text("Enter a single-line name of up to 32 UTF-8 bytes.");
    else if (config.listen != previous.listen || config.name != previous.name) {
        error = QString::fromStdString(m_receiver.setConfig(config));
        if (error.isEmpty()) emit settingsChanged();
    }
    m_error->setText(error); m_error->setVisible(!error.isEmpty());
    if (error.isEmpty()) { showSettings(config); refresh(); }
    else DEBUG_WARN(DEBUG_CATEGORY_STREAM, "RTLA receiver input rejected: %s", qUtf8Printable(error));
}

void StreamRtlaWindow::applyDelays(unsigned minimum, unsigned maximum) {
    auto config = m_receiver.config();
    if (config.minMs == minimum && config.maxMs == maximum) { refresh(); return; }
    config.minMs = uint16_t(minimum); config.maxMs = uint16_t(maximum);
    const auto error = m_receiver.setConfig(config);
    if (error.empty()) {
        DEBUG_INFO(DEBUG_CATEGORY_STREAM, "RTLA receiver reserve updated min_ms=%u max_ms=%u", minimum, maximum);
        emit settingsChanged();
    } else {
        m_error->setText(QString::fromStdString(error)); m_error->show();
    }
    refresh();
}

void StreamRtlaWindow::refresh() {
    const auto status = m_receiver.status();
    const auto settings = m_receiver.config();
    m_monitor->setState(status.audio, settings);
    const auto endpoint = QString::fromStdString(rtla::endpointText(settings.listen));
    QString summary;
    QColor color = Dim;
    if (status.startFailed) { summary = text("Could not start the RTLA receiver."); color = Red; }
    else switch (status.audio.listenState) {
    case rtla::ListenState::off: summary = text("RTLA listener is off"); break;
    case rtla::ListenState::pending: summary = text("Opening %1…").arg(endpoint); color = Gold; break;
    case rtla::ListenState::failed:
        summary = text("Could not listen on %1 (OS error %2)").arg(endpoint).arg(status.audio.listenError); color = Red; break;
    case rtla::ListenState::open:
        summary = (m_monitor->hasSources() ? text("Listening on %1") : text("Listening on %1 · Waiting for UDP audio")).arg(endpoint);
        color = Green; break;
    }
    if (status.discoveryError) { summary += '\n' + text("RTLA discovery unavailable (OS error %1)").arg(status.discoveryError); color = Gold; }
    if (status.audio.maxBelowBlock) { summary += '\n' + text("Maximum delay is shorter than one audio block."); color = Gold; }
    const auto style = QStringLiteral("color: %1;").arg(color.name());
    if (m_status->styleSheet() != style) m_status->setStyleSheet(style);
    m_status->setText(QStringLiteral("●  ") + summary);
}
