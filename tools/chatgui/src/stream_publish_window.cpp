#include "stream_publish_window.h"
#include "frameless_window_chrome.h"
#include "stream_window_style.h"
#include "stream_rtla_window.h"
#include "stream_stats_window.h"
#include <QPointer>
#include "camera_controls_dialog.h"
#include "camera_latency_panel.h"
#include "video_capture_protocol.h"
#include "capture_controls.h"
#include "sound_manager.h"
#include "debug_config.h"
#include <QVBoxLayout>
#include <QCoreApplication>
#include <QHBoxLayout>
#include <QFormLayout>
#include <QCheckBox>
#include <QSpinBox>
#include <QDoubleSpinBox>
#include <QComboBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QLabel>
#include <QLocale>
#include <QImage>
#include <QMessageBox>
#include <QPushButton>
#include <QMenuBar>
#include <QMenu>
#include <QActionGroup>
#include <QWidgetAction>
#include <QToolButton>
#include <QPainter>
#include <QSignalBlocker>
#include <QJsonDocument>
#include <QScopedValueRollback>
#include <QCloseEvent>
#include <QShowEvent>
#include <QHideEvent>
#include <QShortcut>
#include <QStyle>
#include <QTimer>
#include <QElapsedTimer>
#include <QTextBrowser>
#include <algorithm>
#include <cmath>
#include <deque>
#ifdef HAVE_STREAM_CAPTURE
#include <QVideoWidget>
#include <QVideoSink>
#include <QVideoFrame>
#endif

namespace {
constexpr int MaximumManualBitrate = 12000000;
using AudioInput = StreamAudioInput;
QString text(const char* value) { return QCoreApplication::translate("ChatGui", value); }
QString bytes(uint64_t value) { return QString::number(value / 1024.0, 'f', 1) + " KiB"; }
QString rsParityPercent(unsigned parity8) {
    return text("%1%").arg(QLocale().toString(12.5 * parity8, 'f', parity8 % 2));
}

QList<StreamVideoMode> sourceModes(const StreamVideoSource& source) {
    return source.kind == StreamVideoSource::Camera ? stream_video_publish_modes(source.modes) : stream_video_screen_modes(source.size);
}

using namespace CaptureControls;


// Полное имя остаётся у QLabel, при нехватке места сокращается только видимая строка.
class PreviewSourceLabel final : public QLabel {
public:
    using QLabel::QLabel;
    QSize minimumSizeHint() const override { return {0, QLabel::minimumSizeHint().height()}; }
protected:
    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        const auto area = contentsRect();
        const auto visible = fontMetrics().elidedText(text(), Qt::ElideRight, area.width());
        style()->drawItemText(&painter, area, alignment() | Qt::TextSingleLine, palette(), isEnabled(), visible, foregroundRole());
    }
};

class StreamWarningIcon final : public QWidget {
public:
    explicit StreamWarningIcon(QWidget* parent) : QWidget(parent) {
        setObjectName(QStringLiteral("streamVideoWarningIcon")); setFixedSize(20, 20);
        auto policy = sizePolicy(); policy.setRetainSizeWhenHidden(true); setSizePolicy(policy);
    }
protected:
    void paintEvent(QPaintEvent*) override {
        QPainter painter(this); painter.setRenderHint(QPainter::Antialiasing);
        const QColor red(231, 66, 75);
        painter.setPen(QPen(red, 1.7, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
        painter.drawPolygon(QPolygonF{{10, 2}, {18, 17}, {2, 17}});
        painter.drawLine(QPointF(10, 7.5), QPointF(10, 11.5)); painter.drawPoint(QPointF(10, 14));
    }
};
}

class StreamVideoWarning final : public QWidget {
public:
    explicit StreamVideoWarning(QWidget* parent) : QWidget(parent) {
        setObjectName(QStringLiteral("streamVideoWarning"));
        auto* row = new QHBoxLayout(this); row->setContentsMargins(0, 0, 0, 0);
        m_icon = new StreamWarningIcon(this);
        m_message = new PreviewSourceLabel(this); m_message->setAlignment(Qt::AlignLeft | Qt::AlignVCenter);
        m_message->setTextFormat(Qt::PlainText);
        row->addWidget(m_icon, 0, Qt::AlignVCenter); row->addWidget(m_message, 1);
        m_blink = new QTimer(this); m_blink->setObjectName(QStringLiteral("streamVideoWarningBlink")); m_blink->setInterval(500);
        connect(m_blink, &QTimer::timeout, this, [this] { m_icon->setVisible(m_icon->isHidden()); });
        hide();
    }
    void setMessage(const QString& message, const QString& details = {}) {
        const auto tip = details.isEmpty() ? QString() : QStringLiteral("<qt>%1</qt>").arg(details.toHtmlEscaped().replace('\n', "<br>"));
        setToolTip(tip); m_icon->setToolTip(tip); m_message->setToolTip(tip); setAccessibleDescription(details);
        if (m_message->text() == message) return;
        m_message->setText(message); setAccessibleName(message); setVisible(!message.isEmpty());
    }
protected:
    void showEvent(QShowEvent* event) override { QWidget::showEvent(event); m_icon->show(); m_blink->start(); }
    void hideEvent(QHideEvent* event) override { m_blink->stop(); QWidget::hideEvent(event); }
private:
    StreamWarningIcon* m_icon;
    QLabel* m_message;
    QTimer* m_blink;
};

namespace {
class StreamAecBandIndicator : public QWidget {
    class Graph : public QWidget {
    public:
        explicit Graph(QWidget* parent) : QWidget(parent) {
            setObjectName(QStringLiteral("streamAecBandGraph")); setFixedSize(84, 32); m_clock.start();
        }
        void setReading(const std::optional<StreamAecBandReading>& reading) {
            if (!reading) { m_points.clear(); update(); return; }
            if (!m_points.empty() && (m_points.back().generation != reading->generation || m_points.back().live != reading->live ||
                                      reading->endUs < m_points.back().endUs)) m_points.clear();
            if (m_points.empty() || m_points.back().endUs != reading->endUs) {
                m_points.push_back(*reading); m_lastAt = m_clock.elapsed();
                while (m_points.size() > 201 || m_points.back().endUs - m_points.front().endUs > 2000000) m_points.pop_front();
            } else m_points.back() = *reading;
            update();
        }
        void clearNoiseLine() {
            for (auto& point : m_points) point.aboveNoiseDb10.reset();
            update();
        }
        static QColor color(unsigned series) { return series ? QColor(50, 173, 129) : QColor(231, 154, 57); }
    private:
        std::deque<StreamAecBandReading> m_points;
        QElapsedTimer m_clock;
        qint64 m_lastAt = 0;
        void paintEvent(QPaintEvent*) override {
            QPainter p(this);
            auto track = palette().color(QPalette::WindowText); track.setAlpha(30);
            p.fillRect(rect(), track);
            const auto center = (height() - 1) / 2.0;
            p.setPen(palette().color(QPalette::Mid));
            p.drawLine(QPointF(8, center), QPointF(width() - 1, center));
            auto font = p.font(); font.setPixelSize(8); p.setFont(font);
            p.drawText(QRectF(0, center - 5, 8, 10), Qt::AlignCenter, QStringLiteral("0"));
            if (m_points.empty()) return;
            p.setRenderHint(QPainter::Antialiasing);
            const auto end = m_points.back().endUs + (m_clock.elapsed() - m_lastAt) * 1000;
            for (unsigned series = 0; series < 2; ++series) {
                p.setPen(color(series));
                QPointF previous;
                int64_t previousAt = 0;
                for (const auto& item : m_points) {
                    const auto value = series ? std::optional<int>(item.deltaDb10) : item.aboveNoiseDb10;
                    if (!value) { previousAt = 0; continue; }
                    const QPointF point(8 + (width() - 9) * (1.0 - (end - item.endUs) / 2000000.0),
                                        center * (1 - std::clamp(*value / 400.0, -1.0, 1.0)));
                    if (previousAt && item.endUs - previousAt <= 60000) p.drawLine(previous, point);
                    else p.drawPoint(point);
                    previous = point; previousAt = item.endUs;
                }
            }
        }
    };
public:
    explicit StreamAecBandIndicator(StreamPublishEngine& engine, QWidget* parent) : QWidget(parent), m_engine(engine) {
        setObjectName(QStringLiteral("streamAecBandIndicator"));
        setToolTip(text("Microphone RMS in 300–1500 Hz. Input above quiet uses 500 ms. Graph: ±40 dB."));
        auto* row = new QHBoxLayout(this); row->setContentsMargins(0, 0, 0, 0); row->setSpacing(4);
        m_graph = new Graph(this); row->addWidget(m_graph);
        auto* numbers = new QVBoxLayout; numbers->setSpacing(0); row->addLayout(numbers);
        for (unsigned i = 0; i < m_values.size(); ++i) {
            auto* field = m_values[i] = new QLabel(this);
            field->setObjectName(i ? QStringLiteral("streamAecBandDelta") : QStringLiteral("streamAecBandAboveNoise"));
            auto colors = field->palette(); colors.setColor(QPalette::WindowText, Graph::color(i)); field->setPalette(colors);
            field->setMinimumWidth(field->fontMetrics().horizontalAdvance(QStringLiteral("+90.0") + text(" dB")));
            numbers->addWidget(field);
        }
        m_refresh.setInterval(20); m_refresh.setTimerType(Qt::PreciseTimer);
        connect(&m_refresh, &QTimer::timeout, this, [this] { refresh(); });
        setReading(std::nullopt);
    }

    void resetNoiseFloor() {
        m_engine.resetAecNoiseFloor(); m_graph->clearNoiseLine(); refresh();
    }

protected:
    void showEvent(QShowEvent* event) override { QWidget::showEvent(event); refresh(); m_refresh.start(); }
    void hideEvent(QHideEvent* event) override { m_refresh.stop(); setReading(std::nullopt); QWidget::hideEvent(event); }
private:
    void refresh() { setReading(m_engine.aecBandReading()); }
    void setReading(const std::optional<StreamAecBandReading>& reading) {
        m_graph->setReading(reading);
        for (unsigned i = 0; i < m_values.size(); ++i) {
            const auto db = !reading ? std::nullopt : i ? std::optional<int>(reading->deltaDb10) : reading->aboveNoiseDb10;
            auto value = db ? QLocale().toString(*db / 10.0, 'f', 1) + text(" dB") : QStringLiteral("—");
            if (db && *db > 0) value.prepend(QLatin1Char('+'));
            if (m_values[i]->text() != value) m_values[i]->setText(value);
        }
    }
    StreamPublishEngine& m_engine;
    QTimer m_refresh;
    Graph* m_graph;
    std::array<QLabel*, 2> m_values{};
};

/* Компактное состояние By levels рядом со статусами трансляции. */
class StreamLevelsIndicator : public QWidget {
    class GateDot : public QWidget {
    public:
        explicit GateDot(QWidget* parent) : QWidget(parent) {
            setObjectName(QStringLiteral("streamMicLevelsState")); setFixedSize(12, 12);
        }
        void setState(StreamVadState state, const QString& description) {
            if (toolTip() != description) { setToolTip(description); setAccessibleName(description); }
            const auto color = state == StreamVadState::Speech ? QColor(53, 180, 111) :
                state == StreamVadState::Holding || state == StreamVadState::Fading ? QColor(223, 164, 52) : QColor(128, 128, 128);
            if (color != m_color) { m_color = color; update(); }
        }
    private:
        QColor m_color{128, 128, 128};
        void paintEvent(QPaintEvent*) override {
            QPainter p(this); p.setRenderHint(QPainter::Antialiasing);
            p.setPen(Qt::NoPen); p.setBrush(m_color);
            p.drawEllipse(QRectF(rect()).adjusted(1, 1, -1, -1));
        }
    };
public:
    explicit StreamLevelsIndicator(QWidget* parent) : QWidget(parent) {
        setObjectName(QStringLiteral("streamMicLevelsIndicator"));
        auto* row = new QHBoxLayout(this); row->setContentsMargins(0, 0, 0, 0); row->setSpacing(6);
        m_dot = new GateDot(this); row->addWidget(m_dot, 0, Qt::AlignVCenter);
        row->addWidget(new QLabel(text("By levels"), this));
    }

    void refresh(StreamVadState state) {
        const char* description = "No microphone signal";
        switch (state) {
        case StreamVadState::Off: description = "VAD off"; break;
        case StreamVadState::Speech: description = "Microphone open"; break;
        case StreamVadState::Holding: description = "Waiting to attenuate"; break;
        case StreamVadState::Fading: description = "Microphone fading"; break;
        case StreamVadState::Reduced: description = "Microphone attenuated"; break;
        case StreamVadState::Muted: description = "Microphone muted"; break;
        case StreamVadState::Unavailable: break;
        }
        m_dot->setState(state, text(description));
    }

private:
    GateDot* m_dot;
};

/* Отдельная строка для шкалы и подробностей Silero. */
class StreamVadIndicator : public QWidget {
    class Scale : public QWidget {
    public:
        explicit Scale(QWidget* parent) : QWidget(parent) { setFixedHeight(10); setMinimumWidth(55); }
        void setReading(int percent, int start, int hold) {
            if (m_percent == percent && m_start == start && m_hold == hold) return;
            m_percent = percent; m_start = start; m_hold = hold; update();
        }
    private:
        int m_percent = -1, m_start = 60, m_hold = 50;
        void paintEvent(QPaintEvent*) override {
            QPainter p(this);
            auto track = palette().color(QPalette::WindowText); track.setAlpha(44);
            p.fillRect(rect().adjusted(0, 3, 0, -3), track);
            if (m_percent >= 0) p.fillRect(0, 3, qRound(width() * m_percent / 100.0), height() - 6, palette().highlight());
            const auto ink = palette().color(QPalette::WindowText);
            p.setPen(QPen(ink, 1, Qt::DashLine));
            const int hold = qRound((width() - 1) * m_hold / 100.0);
            p.drawLine(hold, 0, hold, height() - 1);
            p.setPen(ink);
            const int start = qRound((width() - 1) * m_start / 100.0);
            p.drawLine(start, 0, start, height() - 1);
        }
    };
public:
    explicit StreamVadIndicator(QWidget* parent) : QWidget(parent) {
        setObjectName(QStringLiteral("streamMicVadRecognition"));
        auto* row = new QHBoxLayout(this); row->setContentsMargins(0, 0, 0, 0); row->setSpacing(8);
        row->addWidget(new QLabel(QStringLiteral("Silero VAD"), this));
        m_value = new QLabel(this); m_value->setObjectName(QStringLiteral("streamMicVadProbability"));
        m_value->setMinimumWidth(m_value->fontMetrics().horizontalAdvance(QStringLiteral("100%")));
        m_scale = new Scale(this);
        row->addWidget(m_value); row->addWidget(m_scale, 1);
        m_thresholds = new QLabel(this); m_thresholds->setObjectName(QStringLiteral("streamMicVadThresholds")); row->addWidget(m_thresholds);
        m_decision = new QLabel(this); m_decision->setObjectName(QStringLiteral("streamMicVadDecision")); row->addWidget(m_decision);
        m_state = new QLabel(this); m_state->setObjectName(QStringLiteral("streamMicVadState")); row->addWidget(m_state);
        m_thresholds->setMinimumWidth(m_thresholds->fontMetrics().horizontalAdvance(text("Start %1% · Hold %2%").arg(99).arg(99)));
        m_thresholds->setToolTip(text("Solid mark: speech start threshold. Dashed mark: speech hold threshold."));
        for (const char* label : {"Detection: —", "Detection: Speech", "Detection: No speech"})
            m_decision->setMinimumWidth(std::max(m_decision->minimumWidth(), m_decision->fontMetrics().horizontalAdvance(text(label))));
        for (const char* label : states)
            m_state->setMinimumWidth(std::max(m_state->minimumWidth(), m_state->fontMetrics().horizontalAdvance(text(label))));
    }

    void refresh(const StreamPublishEngine& engine) {
        const auto reading = engine.micVadReading();
        const auto settings = engine.micVadSettings();
        const auto state = engine.micVadState();
        const auto number = reading ? QStringLiteral("%1%").arg(reading->percent) : QStringLiteral("—");
        m_value->setText(number);
        m_scale->setReading(reading ? reading->percent : -1, settings.startPercent, settings.holdPercent);
        m_thresholds->setText(text("Start %1% · Hold %2%").arg(settings.startPercent).arg(settings.holdPercent));
        m_decision->setText(!reading ? text("Detection: —") : reading->speech ? text("Detection: Speech") : text("Detection: No speech"));
        m_state->setText(text(states[unsigned(state)]));
        m_state->setForegroundRole(state == StreamVadState::Speech ? QPalette::WindowText : QPalette::PlaceholderText);
    }

private:
    static constexpr const char* states[]{"VAD off", "No microphone signal", "VAD: Speech", "VAD: Holding", "VAD: Fading", "VAD: Attenuated", "Microphone muted"};
    Scale* m_scale;
    QLabel *m_value, *m_thresholds, *m_decision, *m_state;
};

/* Две стереодорожки peak dBFS, от −60 внизу до 0 вверху. Рост сразу, спад плавный. */
class StreamAudioLevelIndicator : public QWidget {
public:
    StreamAudioLevelIndicator(StreamPublishEngine& engine, StreamVadIndicator& vad, StreamLevelsIndicator& levels, QWidget* parent)
        : QWidget(parent), m_engine(engine), m_vad(vad), m_levels(levels) {
        setObjectName(QStringLiteral("streamAudioLevel")); setFixedSize(84, 32);
        setAccessibleName(text("Stereo audio level")); setToolTip(text("Stereo peak level (−60 to 0 dBFS)"));
        m_refresh.setInterval(50);
        connect(&m_refresh, &QTimer::timeout, this, [this] {
            const auto peak = m_engine.takeAudioPeaks();
            for (unsigned ch = 0; ch < peak.size(); ++ch) {
                const double db = peak[ch] ? std::max(Floor, 20 * std::log10(peak[ch] / 32768.0)) : Floor;
                m_db[ch] = std::max(db, m_db[ch] - 3.0);
            }
            refreshVad();
            update();
        });
    }
protected:
    void showEvent(QShowEvent* event) override {
        QWidget::showEvent(event); m_db.fill(Floor); m_engine.takeAudioPeaks(); refreshVad(); m_refresh.start();
    }
    void hideEvent(QHideEvent* event) override { m_refresh.stop(); QWidget::hideEvent(event); }
    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        auto font = painter.font(); font.setPixelSize(10); painter.setFont(font);
        const int labelWidth = 16, barWidth = width() - labelWidth - 2;
        const auto level = [&](double db) { return qRound(barWidth * std::clamp((db - Floor) / -Floor, 0.0, 1.0)); };
        auto background = palette().windowText().color(); background.setAlpha(44);
        for (unsigned ch = 0; ch < m_db.size(); ++ch) {
            const int top = int(ch) * height() / 2, y = top + height() / 4 - 2, peak = level(m_db[ch]);
            painter.setPen(palette().color(QPalette::PlaceholderText));
            painter.drawText(QRect(0, top, labelWidth, height() / 2), Qt::AlignVCenter | Qt::AlignLeft, ch ? QStringLiteral("R") : QStringLiteral("L"));
            painter.fillRect(labelWidth, y, barWidth, 4, background);
            const int green = std::min(peak, level(-12)), amber = std::min(peak, level(-3));
            painter.fillRect(labelWidth, y, green, 4, QColor(53, 180, 111));
            painter.fillRect(labelWidth + green, y, amber - green, 4, QColor(223, 164, 52));
            painter.fillRect(labelWidth + amber, y, peak - amber, 4, QColor(226, 82, 77));
        }
    }
private:
    void refreshVad() {
        if (m_levels.isVisible()) m_levels.refresh(m_engine.micVadState());
        if (m_vad.isVisible()) m_vad.refresh(m_engine);
    }

    static constexpr double Floor = -60.0;
    StreamPublishEngine& m_engine;
    StreamVadIndicator& m_vad;
    StreamLevelsIndicator& m_levels;
    QTimer m_refresh;
    std::array<double, 2> m_db{Floor, Floor};
};
}

/* Секундомер в телеметрии ведущего, скрытый при отсутствии свежего замера. */
class StreamEncodingLatencyIndicator final : public QWidget {
public:
    explicit StreamEncodingLatencyIndicator(QWidget* parent) : QWidget(parent) {
        setObjectName(QStringLiteral("streamCameraAssembly"));
        setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Preferred);
        setMinimumHeight(18);
        auto* row = new QHBoxLayout(this); row->setContentsMargins(21, 0, 0, 0);
        m_value = new QLabel(this); m_value->setObjectName(QStringLiteral("streamCameraAssemblyValue"));
        m_value->setTextFormat(Qt::PlainText); row->addWidget(m_value);
        setToolTip(text("Time from the camera frame start until all encoded strips are ready, excluding network transmission."));
        hide();
    }

    void setLatency(int64_t us) {
        if (us >= 0) {
            const auto value = text("%1 ms").arg(locale().toString(us / 1000.0, 'f', 1));
            if (m_value->text() != value) {
                m_value->setText(value); setAccessibleName(text("Encoding latency: %1").arg(value));
            }
        }
        setVisible(us >= 0);
    }

protected:
    void paintEvent(QPaintEvent*) override {
        QPainter painter(this); painter.setRenderHint(QPainter::Antialiasing);
        painter.setPen(QPen(palette().windowText(), 1.4, Qt::SolidLine, Qt::RoundCap));
        const QPointF center(8, height() / 2.0 + 1);
        painter.drawEllipse(center, 5.5, 5.5);
        painter.drawLine(center + QPointF(0, -5.5), center + QPointF(0, -8));
        painter.drawLine(center + QPointF(-2, -8), center + QPointF(2, -8));
        painter.drawLine(center, center + QPointF(2.5, -2.5));
    }

private:
    QLabel* m_value;
};

/* Миниатюрный значок и число в строке телеметрии; расшифровка доступна по наведению. */
class StreamMiniCounter final : public QLabel {
public:
    enum class Icon { Usb, Dropped, Retransmit };

    StreamMiniCounter(Icon icon, const char* name, const QString& description, QWidget* parent) : QLabel(parent), m_icon(icon) {
        setObjectName(QString::fromLatin1(name)); setToolTip(description);
        setTextFormat(Qt::PlainText); setContentsMargins(17, 0, 0, 0); setMinimumHeight(16);
        setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Preferred);
        StreamWindowStyle::heading(this, font());
    }

    void setCount(const QString& value) {
        if (text() == value) return;
        setText(value); setAccessibleName(QStringLiteral("%1: %2").arg(toolTip(), value));
    }

protected:
    void paintEvent(QPaintEvent* event) override {
        QLabel::paintEvent(event);
        QPainter painter(this); painter.setRenderHint(QPainter::Antialiasing);
        painter.setPen(QPen(palette().windowText(), 1.3, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
        painter.translate(0, contentsRect().center().y() + 0.5);
        switch (m_icon) {
        case Icon::Usb:
            painter.drawLine(QPointF(7, 5), QPointF(7, -5));
            painter.drawPolyline(QPolygonF{{5, -3}, {7, -5}, {9, -3}});
            painter.drawPolyline(QPolygonF{{7, 2}, {3, -1}, {3, -3}});
            painter.drawEllipse(QPointF(3, -4), 1, 1);
            painter.drawPolyline(QPolygonF{{7, 3}, {11, 0}, {11, -1}});
            painter.drawRect(QRectF(10, -3, 2, 2));
            painter.drawEllipse(QPointF(7, 5.5), 1, 1);
            break;
        case Icon::Dropped:
            painter.drawRoundedRect(QRectF(1, -5.5, 12, 11), 1, 1);
            painter.drawLine(QPointF(7, -3), QPointF(7, 2.5));
            painter.drawPolyline(QPolygonF{{4.5, 0}, {7, 2.5}, {9.5, 0}});
            break;
        case Icon::Retransmit:
            painter.drawArc(QRectF(1.5, -5.5, 11, 11), 0, 285 * 16);
            painter.drawPolyline(QPolygonF{{9.5, -2.5}, {12.5, 0}, {14, -3.5}});
            break;
        }
    }

private:
    const Icon m_icon;
};

/* Логарифмическая шкала непереданного времени 0..30 с; одна линия объединяет субпотоки получателя. */
class StreamBufferIndicator : public QWidget {
public:
    explicit StreamBufferIndicator(QWidget* parent) : QWidget(parent) {
        setObjectName(QStringLiteral("streamBufferIndicator"));
        setMinimumWidth(220); setMaximumWidth(306); setFixedHeight(48);
        auto* layout = new QHBoxLayout(this); layout->setContentsMargins(0, 4, 4, 23); layout->addStretch();
        m_value = new QLabel(this); m_value->setObjectName(QStringLiteral("streamBufferValue"));
        m_value->setFixedWidth(64); m_value->setAlignment(Qt::AlignCenter); layout->addWidget(m_value);
        setPositions({});
        DEBUG_DEBUG(DEBUG_CATEGORY_STREAM, "desktop send buffer scale logarithmic max_s=30 detail_ms=50 live=right");
    }
    QSize sizeHint() const override { return {306, 48}; }
    void setPositions(const stream_buffer_positions& positions) {
        m_positions = positions;
        QString description = text("Send buffer: %1 receivers. Logarithmic scale: 30 s on the left, live on the right.")
            .arg(positions.total);
        uint64_t maximum = 0; bool unknown = false;
        for (unsigned i = 0; i < positions.count; i++) {
            const auto& peer = positions.peers[i];
            if (peer.worst_us == UINT64_MAX) unknown = true;
            else maximum = std::max(maximum, peer.worst_us);
            QString duration = peer.worst_us == UINT64_MAX ? text("unknown")
                : text("%1–%2 s").arg(peer.best_us / 1000000.0, 0, 'f', 3).arg(peer.worst_us / 1000000.0, 0, 'f', 3);
            description += QStringLiteral("\n%1: %2 (%3)").arg(QString::fromLatin1(QByteArray(reinterpret_cast<const char*>(peer.peer.ed), 32).toHex())).arg(duration).arg(peer.subflows);
        }
        double seconds = maximum / 1000000.0;
        m_value->setText(!positions.count ? QStringLiteral("—") : unknown ? QStringLiteral("?")
            : text("%1 s").arg(locale().toString(seconds, 'f', seconds >= 10 ? 0 : 1)));
        m_value->setToolTip(text("Largest send buffer among receivers"));
        setToolTip(description); setAccessibleName(description); update();
    }
protected:
    void paintEvent(QPaintEvent*) override {
        QPainter painter(this); painter.setRenderHint(QPainter::Antialiasing);
        painter.setPen(Qt::NoPen); painter.setBrush(palette().base());
        painter.drawRoundedRect(rect(), 5, 5);
        QRectF area = QRectF(rect()).adjusted(16, 4, -76, -23);
        QFont scaleFont = painter.font(); scaleFont.setPixelSize(9); painter.setFont(scaleFont);
        painter.setPen(palette().windowText().color());
        for (double seconds : {30.0, 10.0, 3.0, 1.0, 0.3, 0.1, 0.0}) {
            double x = area.left() + area.width() * fraction(seconds * 1000000);
            painter.drawLine(QPointF(x, area.bottom() + 2), QPointF(x, area.bottom() + 6));
            QString label = QString::number(seconds) + (seconds == 30 ? QStringLiteral("s") : QString());
            double labelWidth = painter.fontMetrics().horizontalAdvance(label) + 2;
            double left = std::clamp(x - labelWidth / 2, 1.0, width() - labelWidth - 1);
            painter.drawText(QRectF(left, area.bottom() + 7, labelWidth, 13), Qt::AlignCenter, label);
        }
        if (!m_positions.count) {
            QColor color = palette().windowText().color(); color.setAlphaF(0.3);
            painter.setPen(QPen(color, 2)); painter.drawLine(QPointF(area.left(), area.center().y()), QPointF(area.right(), area.center().y()));
            return;
        }
        const QColor colors[] = {QColor(225, 91, 85, 160), QColor(225, 173, 54, 160), QColor(64, 184, 120, 160)};
        double pitch = area.height() / m_positions.count, thickness = std::min(4.0, pitch * 0.65);
        for (unsigned i = 0; i < m_positions.count; i++) {
            double y = area.top() + pitch * (i + 0.5);
            const double boundaries[] = {30, 3, 0.3, 0};
            for (unsigned zone = 0; zone < 3; zone++) {
                double left = area.left() + area.width() * fraction(boundaries[zone] * 1000000);
                double right = area.left() + area.width() * fraction(boundaries[zone + 1] * 1000000);
                painter.fillRect(QRectF(left, y - thickness / 2, right - left, thickness), colors[zone]);
            }
            if (m_positions.peers[i].worst_us == UINT64_MAX) {
                painter.setPen(palette().windowText().color());
                painter.drawText(area, Qt::AlignCenter, QStringLiteral("?")); continue;
            }
            double worst = area.left() + area.width() * fraction(m_positions.peers[i].worst_us);
            double best = area.left() + area.width() * fraction(m_positions.peers[i].best_us);
            painter.setPen(QPen(palette().windowText(), thickness)); painter.drawLine(QPointF(worst, y), QPointF(best, y));
            painter.setPen(QPen(palette().windowText(), 1));
            painter.drawLine(QPointF(worst, y - thickness), QPointF(worst, y + thickness));
            painter.drawLine(QPointF(best, y - thickness), QPointF(best, y + thickness));
        }
    }
private:
    QLabel* m_value;
    stream_buffer_positions m_positions{};
    double fraction(double duration_us) const {
        return 1 - std::log1p(std::clamp(duration_us, 0.0, 30000000.0) / 50000.0) / std::log1p(600.0);
    }
};

StreamPublishWindow::StreamPublishWindow(StreamPublishEngine* engine, const QString& group, QWidget* parent, const QString& saved,
    bool muteForRadio)
    : QWidget(parent, Qt::Window | Qt::FramelessWindowHint), m_engine(engine), m_group(group) {
    // Пусть процесс захвата загружает Qt, пока GUI готовит меню. Сенсор включается только в видимом окне.
    m_engine->refreshSources();
    if (!saved.isEmpty()) {
        QJsonParseError error; auto document = QJsonDocument::fromJson(saved.toUtf8(), &error);
        if (error.error != QJsonParseError::NoError || !document.isObject())
            DEBUG_WARN(DEBUG_CATEGORY_STREAM, "desktop capture settings invalid: %s", qPrintable(error.errorString()));
        else m_settings = document.object();
    }
    m_preferredMuted = m_settings.value("muted").toBool();
    m_audioMuted = m_preferredMuted || (muteForRadio && !engine->active());
    setObjectName(QStringLiteral("streamPublishWindow"));
    setWindowTitle(text("Broadcast stream")); resize(900, 620); setMinimumSize(780, 360);
    auto* escape = new QShortcut(QKeySequence(Qt::Key_Escape), this); escape->setContext(Qt::WidgetWithChildrenShortcut);
    connect(escape, &QShortcut::activated, this, [this] {
        if (m_cameraPreview && m_cameraPreview->testing()) m_cameraPreview->stop(); else close();
    });
    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(14, 8, 14, 14); layout->setSpacing(10);
    auto* header = new QHBoxLayout; header->setSpacing(8);
    auto* title = new QLabel(text("Preview"), this); title->setObjectName(QStringLiteral("streamPreviewTitle"));
    StreamWindowStyle::heading(title, title->font()); header->addWidget(title, 0, Qt::AlignVCenter);
    m_previewSource = new PreviewSourceLabel(this); m_previewSource->setObjectName(QStringLiteral("streamPreviewSource"));
    m_previewSource->setTextFormat(Qt::PlainText);
    m_previewSource->setForegroundRole(QPalette::PlaceholderText);
    header->addWidget(m_previewSource, 0, Qt::AlignVCenter);
    header->addStretch(1); header->addSpacing(48); // Место для перетаскивания даже при длинном имени камеры.
    m_liveBadge = new QLabel(this); m_liveBadge->setObjectName(QStringLiteral("streamPreviewLive"));
    m_liveBadge->setTextFormat(Qt::RichText); header->addWidget(m_liveBadge, 0, Qt::AlignVCenter);
    m_close = new QToolButton(this); m_close->setObjectName(QStringLiteral("streamPreviewClose"));
    m_close->setFixedSize(24, 24); m_close->setAutoRaise(true); m_close->setIcon(controlIcon(palette(), "close"));
    m_close->setToolTip(text("Close")); m_close->setAccessibleName(m_close->toolTip());
    connect(m_close, &QToolButton::clicked, this, &QWidget::close); header->addWidget(m_close, 0, Qt::AlignVCenter);
    layout->addLayout(header);
    auto* controls = new QHBoxLayout; controls->setSpacing(4);
    m_menuBar = new QMenuBar(this); m_menuBar->setNativeMenuBar(false); m_menuBar->setMouseTracking(true);
    auto* menuStyle = new MenuStyle; menuStyle->setParent(this); m_menuBar->setStyle(menuStyle);
    m_menuBar->setObjectName(QStringLiteral("streamControls"));
    auto makeMenu = [this](const char* heading, const char* name) {
        auto* menu = m_menuBar->addMenu(QString()); menu->setObjectName(QString::fromLatin1(name));
        menu->menuAction()->setToolTip(text(heading)); menu->setAccessibleName(text(heading));
        // Обновление может удалить QAction, поэтому дожидаемся обработки triggered при закрытии меню.
        connect(menu, &QMenu::aboutToHide, this, [this] { if (m_sourcesRefreshPending) refreshSources(); }, Qt::QueuedConnection);
        new QActionGroup(menu); menu->addSection(text(heading)); return menu;
    };
    m_source = makeMenu("Video source", "streamVideoSource");
    m_codec = makeMenu("Video codec", "streamVideoCodec");
    m_bitrate = makeMenu("Video bitrate", "streamVideoBitrate");
    m_latency = makeMenu("Stream latency", "streamPublishLatency");
    addOption(m_latency, text("Normal"), 0);
    addOption(m_latency, text("Low latency · whole frame"), 1);
    addOption(m_latency, text("Low latency · 4 stripes"), 4);
    connect(m_latency, &QMenu::triggered, this, [this] {
        if (!m_updating && !m_engine->active()) { synchronize(); saveSettings(); }
    });
    m_resolution = makeMenu("Video resolution", "streamVideoResolution");
    m_fps = makeMenu("Frame rate", "streamVideoFps");
    m_rotation = makeMenu("Rotation", "streamVideoRotation");
    m_maxQp = makeMenu("Maximum QP", "streamMaxQp");
    m_microphone = makeMenu("Audio source", "streamAudioSource");
    auto* settingsMenu = makeMenu("Settings", "streamExtraSettings");
    settingsMenu->menuAction()->setIcon(controlIcon(palette(), "settings"));
    auto* rsMenu = settingsMenu->addMenu(text("ETCP RS"));
    m_rsK = rsMenu->addMenu(text("Maximum DATA per batch")); m_rsK->setObjectName(QStringLiteral("streamRsMaxK"));
    m_rsParity = rsMenu->addMenu(text("Maximum redundancy")); m_rsParity->setObjectName(QStringLiteral("streamRsParity8"));
    rsMenu->setToolTipsVisible(true);
    m_rsParity->menuAction()->setToolTip(text("Parity packets as a percentage of DATA packets."));
    for (auto* menu : {m_rsK, m_rsParity}) new QActionGroup(menu);
    for (int k : {32, 64, 128}) addOption(m_rsK, QString::number(k), k);
    for (int r : {2, 3, 4, 5}) addOption(m_rsParity, rsParityPercent(r), r);
    select(m_rsK, ETCP_RS_DEFAULT_STREAM_K); select(m_rsParity, ETCP_RS_DEFAULT_STREAM_PARITY8);
    auto changeRs = [this] {
        if (m_updating) return;
        const etcp_rs_limits limits{uint8_t(value(m_rsK).toInt()), uint8_t(value(m_rsParity).toInt())};
        if (m_engine->active() && !m_engine->setRsLimits(limits)) {
            const auto previous = m_engine->config().rsLimits;
            select(m_rsK, int(previous.max_k)); select(m_rsParity, int(previous.parity8));
            updateMenuButtons(); return;
        }
        updateMenuButtons(); saveSettings();
    };
    connect(m_rsK, &QMenu::triggered, this, changeRs);
    connect(m_rsParity, &QMenu::triggered, this, changeRs);
#if defined(HAVE_STREAM_CAPTURE) && (defined(Q_OS_WIN) || defined(Q_OS_LINUX))
    settingsMenu->setToolTipsVisible(true);
    m_cameraSettings = settingsMenu->addAction(text("Camera settings"));
    m_cameraSettings->setObjectName(QStringLiteral("streamCameraSettings"));
    connect(m_cameraSettings, &QAction::triggered, this, [this] {
        const auto source = selection().source;
        if (!m_engine->cameraControlsAvailable(source.id)) { updateCameraSettings(); return; }
        if (!m_cameraControls || !m_cameraControls->isVisible()) m_cameraControls = new CameraControlsDialog(*m_engine, source.id, source.name, this);
        m_cameraControls->show(); m_cameraControls->raise(); m_cameraControls->activateWindow();
    });
    connect(engine, &StreamPublishEngine::cameraControlsAvailabilityChanged, this, &StreamPublishWindow::updateCameraSettings);
#endif
    controls->addWidget(m_menuBar);
    m_sound = new QToolButton(this); m_sound->setCheckable(true); m_sound->setIconSize(QSize(40, 36)); m_sound->setFixedSize(48, 48);
    m_sound->setObjectName(QStringLiteral("streamSound")); m_sound->setAutoRaise(true); controls->addWidget(m_sound);
    m_rtlaButton = new QToolButton(this); m_rtlaButton->setObjectName(QStringLiteral("streamRtlaSettings"));
    m_rtlaButton->setIconSize(QSize(40, 36)); m_rtlaButton->setFixedSize(48, 48); m_rtlaButton->setAutoRaise(true);
    controls->addWidget(m_rtlaButton);
    connect(m_rtlaButton, &QToolButton::clicked, this, [this] {
        if (!m_rtlaWindow) {
            m_rtlaWindow = new StreamRtlaWindow(m_engine->rtlaInput(), this);
            connect(m_rtlaWindow, &StreamRtlaWindow::settingsChanged, this, &StreamPublishWindow::saveSettings);
            connect(m_rtlaWindow, &StreamRtlaWindow::powerChanged, this, [this](bool enabled) {
                m_engine->setRtlaEnabled(enabled); synchronize(); saveSettings();
            });
            connect(m_rtlaWindow, &StreamRtlaWindow::muteWithMicChanged, this, [this](bool enabled) {
                m_engine->setRtlaMuteWithMic(enabled); synchronize(); saveSettings();
            });
        }
        const auto audio = m_engine->config();
        m_rtlaWindow->setControls(audio.rtlaEnabled, audio.rtlaMuteWithMic, !m_engine->active() || m_engine->running());
        m_rtlaWindow->show(); m_rtlaWindow->raise(); m_rtlaWindow->activateWindow();
    });
    auto* statisticsButton = new QPushButton(this);
    statisticsButton->setIcon(controlIcon(palette(), "statistics"));
    statisticsButton->setIconSize(QSize(40, 36)); statisticsButton->setFixedSize(48, 48); statisticsButton->setFlat(true);
    statisticsButton->setToolTip(QStringLiteral("Статистика трансляции")); statisticsButton->setAccessibleName(statisticsButton->toolTip());
    statisticsButton->setObjectName("streamStatistics"); statisticsButton->setEnabled(false); controls->addWidget(statisticsButton);
    auto statisticsWindow = std::make_shared<QPointer<StreamStatsWindow>>();
    auto statisticsEpoch = std::make_shared<uint64_t>(engine->epoch());
    statisticsButton->setEnabled(*statisticsEpoch != 0);
    connect(engine, &StreamPublishEngine::telemetryChanged, this, [statisticsEpoch,statisticsButton](const stream_publisher_status& status) {
        *statisticsEpoch = status.epoch; statisticsButton->setEnabled(status.epoch != 0);
    });
    connect(statisticsButton, &QPushButton::clicked, this, [this,statisticsWindow,statisticsEpoch] {
        if (!*statisticsWindow || (*statisticsWindow)->property("epoch").toULongLong() != *statisticsEpoch) {
            if (*statisticsWindow) delete statisticsWindow->data();
            *statisticsWindow = new StreamStatsWindow(!m_engine->group().isEmpty() ? m_engine->group() : m_group, *statisticsEpoch, this);
            (*statisticsWindow)->setProperty("epoch", QVariant::fromValue<qulonglong>(*statisticsEpoch));
        }
        DEBUG_DEBUG(DEBUG_CATEGORY_STREAM, "desktop stream statistics opened group=%s epoch=%llx",
            qPrintable(!m_engine->group().isEmpty() ? m_engine->group() : m_group), (unsigned long long)*statisticsEpoch);
        (*statisticsWindow)->show(); (*statisticsWindow)->raise(); (*statisticsWindow)->activateWindow();
    });
    m_start = new QPushButton(text("Start stream"), this); m_start->setMinimumHeight(40);
    m_start->setObjectName(QStringLiteral("streamStart"));
    controls->addStretch(); controls->addWidget(m_start); layout->addLayout(controls);
    auto* videoFrame = new StreamWindowStyle::Card(this, QPalette::Window);
    videoFrame->setObjectName(QStringLiteral("streamPreviewFrame"));
    auto* videoLayout = new QVBoxLayout(videoFrame);
    const int inset = StreamWindowStyle::Inset;
    videoLayout->setContentsMargins(inset, inset, inset, inset); layout->addWidget(videoFrame, 1);
#ifdef HAVE_STREAM_CAPTURE
    m_cameraPreview = new CameraLatencyPanel(videoFrame);
    auto* previewFps = new QLabel(this);
    previewFps->setObjectName(QStringLiteral("streamPreviewFps"));
    previewFps->setMinimumWidth(previewFps->fontMetrics().horizontalAdvance(QStringLiteral("000.0 FPS")));
    header->insertWidget(header->indexOf(m_previewSource) + 1, previewFps, 0, Qt::AlignVCenter);
    connect(m_cameraPreview, &CameraLatencyPanel::previewRateChanged, previewFps, [previewFps](double fps) {
        previewFps->setText(fps < 0 ? QString() : QStringLiteral("%1 FPS").arg(fps, 0, 'f', 1));
    });
    m_cameraPreview->receive(engine->previewFrame().value<QImage>());
    videoLayout->addWidget(m_cameraPreview);
    auto* mirror = new QCheckBox(text("Mirror"), this); mirror->setObjectName(QStringLiteral("streamPreviewMirror"));
    mirror->setToolTip(text("Mirror video in this window only"));
    header->insertWidget(header->indexOf(m_close), mirror, 0, Qt::AlignVCenter);
    connect(mirror, &QCheckBox::toggled, m_cameraPreview, &CameraLatencyPanel::setPreviewMirrored);
    m_cameraTest = new QToolButton(this);
    m_cameraTest->setObjectName("streamCameraLatencyTest"); m_cameraTest->setCheckable(true); m_cameraTest->setAutoRaise(true);
    m_cameraTest->setIcon(controlIcon(palette(), "camera-test")); m_cameraTest->setIconSize(QSize(40, 36)); m_cameraTest->setFixedSize(48, 48);
    m_cameraTest->setToolTip(text("Camera latency test")); m_cameraTest->setAccessibleName(m_cameraTest->toolTip());
    controls->insertWidget(controls->indexOf(statisticsButton), m_cameraTest);
    connect(m_cameraTest, &QToolButton::clicked, this, [this] {
        if (m_cameraPreview->testing()) m_cameraPreview->stop();
        else if (m_cameraTest->isEnabled() && !m_engine->active()) m_cameraPreview->start(selection().video.fps);
        updateCameraTestButton();
    });
    connect(m_cameraPreview, &CameraLatencyPanel::availabilityChanged, this, &StreamPublishWindow::updateCameraTestButton);
    connect(engine, &StreamPublishEngine::previewVideoChanged, this, [this](const QVariant& frame, qint64 pts, quint64 generation) {
        m_cameraPreview->receive(frame.value<QImage>(), pts, generation);
    });
#else
    videoLayout->addWidget(new QLabel(text("Video capture requires Qt Multimedia and FFmpeg"), videoFrame));
#endif
    auto* settings = new QWidget(settingsMenu); auto* form = new QFormLayout(settings);
    form->setRowWrapPolicy(QFormLayout::WrapLongRows);
    auto* settingsAction = new QWidgetAction(settingsMenu); settingsAction->setDefaultWidget(settings); settingsMenu->addAction(settingsAction);
    addOption(m_bitrate, text("Automatic"), 0);
    for (int bitrate : {250000, 500000, 1000000, 2000000, 4000000, 8000000, MaximumManualBitrate})
        addOption(m_bitrate, QStringLiteral("%1 Mbit/s").arg(bitrate / 1000000.0, 0, 'f', 2), bitrate);
    DEBUG_DEBUG(DEBUG_CATEGORY_STREAM, "desktop manual stream bitrate selection maximum_bps=%d", MaximumManualBitrate);
    for (int angle : {0, 90, 270}) {
        auto* action = addOption(m_rotation, QStringLiteral("%1°").arg(angle), angle);
        action->setIcon(controlIcon(palette(), "rotation", action->text(), {}, angle));
    }
    m_cursor = new QCheckBox(text("Show mouse cursor"), settings); m_cursor->setChecked(true);
    m_cursor->setObjectName(QStringLiteral("streamShowCursor")); form->addRow(m_cursor);
    m_usbFpsPriority = new QCheckBox(text("Prioritize frame rate"), settings);
    m_usbFpsPriority->setObjectName(QStringLiteral("streamUsbFpsPriority"));
    m_usbFpsPriority->setToolTip(text("Temporarily limits exposure to the output frame period. Some cameras lock manual mode and may produce a darker image."));
    form->addRow(m_usbFpsPriority);
    m_usbJpegDecoder = new QComboBox(settings);
    m_usbJpegDecoder->setObjectName(QStringLiteral("streamUsbJpegDecoder"));
    m_usbJpegDecoder->addItem(text("Hardware (GPU)"), true);
    m_usbJpegDecoder->addItem(text("Software (CPU)"), false);
    m_usbJpegDecoder->setToolTip(text("During streaming, unavailable GPU decoding falls back to CPU. The video encoder is selected separately."));
    m_usbJpegLabel = new QLabel(text("JPEG decoding"), settings);
    m_usbJpegLabel->setBuddy(m_usbJpegDecoder);
    form->addRow(m_usbJpegLabel, m_usbJpegDecoder);
    m_noAudio = addOption(m_microphone, text("No audio"), QVariant());
    addOption(m_microphone, text("Default microphone"), QString()); select(m_microphone, QString());
    refreshMicrophones();
    connect(m_microphone, &QMenu::aboutToShow, this, &StreamPublishWindow::refreshMicrophones);
    connect(SoundManager::instance(), &SoundManager::devicesChanged, this, [this] { refreshMicrophones(); synchronize(); });
    auto* audioPath = new QPushButton(text("Sound and microphone"),settings);
    audioPath->setObjectName("streamAudioSettings"); form->addRow(audioPath);
    connect(audioPath, &QPushButton::clicked, this, &StreamPublishWindow::audioSettingsRequested);
    m_inputChannels = new QLabel(settings); form->addRow(text("Audio input"), m_inputChannels);
    m_micVad = new QComboBox(settings);
    m_micVad->setObjectName(QStringLiteral("streamMicVad"));
    m_micVad->addItems({text("Off"), QStringLiteral("Silero VAD"), text("By levels")});
    form->addRow(text("Microphone activation"), m_micVad);
    m_micVadDb = new QSpinBox(settings); m_micVadDb->setObjectName(QStringLiteral("streamMicVadDb"));
    m_micVadDb->setRange(0, StreamMicVad::MaxDb); m_micVadDb->setSuffix(text(" dB"));
    form->addRow(text("Attenuation outside speech"), m_micVadDb);
    using Vad = StreamMicVadSettings;
    auto addLevelsTime = [&](const char* name, const QString& label, int maxMs) {
        auto* field = new QComboBox(settings); field->setObjectName(QLatin1String(name));
        for (int ms = Vad::LevelsTimeStepMs; ms <= maxMs; ms += Vad::LevelsTimeStepMs) field->addItem(text("%1 ms").arg(ms), ms);
        form->addRow(label, field); return field;
    };
    m_micLevelsOpen = addLevelsTime("streamMicLevelsOpen", text("Microphone opening time"), Vad::MaxLevelsOpenMs);
    m_micLevelsPartialClose = addLevelsTime("streamMicLevelsPartialClose", text("Closing time after partial opening"), Vad::MaxLevelsPartialCloseMs);
    m_micLevelsReleaseHold = new QDoubleSpinBox(settings); m_micLevelsReleaseHold->setObjectName(QStringLiteral("streamMicLevelsReleaseHold"));
    m_micLevelsReleaseHold->setDecimals(1); m_micLevelsReleaseHold->setRange(0, Vad::MaxLevelsReleaseHoldDs / 10.0);
    m_micLevelsReleaseHold->setSingleStep(0.1); m_micLevelsReleaseHold->setSuffix(text(" s")); m_micLevelsReleaseHold->setKeyboardTracking(false);
    m_micLevelsReleaseHold->setToolTip(text("Applies only if the microphone fully opened during speech."));
    form->addRow(text("Attenuation delay after speech"), m_micLevelsReleaseHold);
    m_micVadStart = new QSpinBox(settings); m_micVadStart->setObjectName(QStringLiteral("streamMicVadStart"));
    m_micVadHold = new QSpinBox(settings); m_micVadHold->setObjectName(QStringLiteral("streamMicVadHold"));
    for (auto* threshold : {m_micVadStart, m_micVadHold}) { threshold->setRange(1, 99); threshold->setSuffix(QStringLiteral(" %")); }
    form->addRow(text("VAD speech start threshold"), m_micVadStart);
    form->addRow(text("VAD speech hold threshold"), m_micVadHold);
    if (!m_engine->active()) {
        const Vad defaults;
        const int mode = m_settings.value("mic_gate_mode").toInt(m_settings.value("mic_vad").toBool() ? 1 : 0);
        m_engine->setMicVadSettings({StreamGateMode(std::clamp(mode, 0, 2)), m_settings.value("mic_vad_db").toInt(defaults.attenuationDb),
                                     m_settings.value("mic_vad_start").toInt(defaults.startPercent), m_settings.value("mic_vad_hold").toInt(defaults.holdPercent),
                                     m_settings.value("mic_levels_release_hold_ds").toInt(defaults.levelsReleaseHoldDs),
                                     m_settings.value("mic_levels_open_ms").toInt(defaults.levelsOpenMs),
                                     m_settings.value("mic_levels_partial_close_ms").toInt(defaults.levelsPartialCloseMs)});
    }
    const auto vad = m_engine->micVadSettings();
    m_micVad->setCurrentIndex(int(vad.mode)); m_micVadDb->setValue(vad.attenuationDb);
    m_micVadStart->setValue(vad.startPercent); m_micVadHold->setMaximum(vad.startPercent); m_micVadHold->setValue(vad.holdPercent);
    m_micLevelsOpen->setCurrentIndex(m_micLevelsOpen->findData(vad.levelsOpenMs));
    m_micLevelsPartialClose->setCurrentIndex(m_micLevelsPartialClose->findData(vad.levelsPartialCloseMs));
    m_micLevelsReleaseHold->setValue(vad.levelsReleaseHoldDs / 10.0);
    auto applyMicVad = [this] {
        const QSignalBlocker blockHold(m_micVadHold);
        m_micVadHold->setMaximum(m_micVadStart->value());
        const auto mode = StreamGateMode(m_micVad->currentIndex());
        m_engine->setMicVadSettings({mode, m_micVadDb->value(), m_micVadStart->value(), m_micVadHold->value(),
                                     qRound(m_micLevelsReleaseHold->value() * 10), m_micLevelsOpen->currentData().toInt(),
                                     m_micLevelsPartialClose->currentData().toInt()});
        updateMicVadControls();
        saveSettings();
    };
    connect(m_micVad, qOverload<int>(&QComboBox::currentIndexChanged), this, applyMicVad);
    for (auto* field : {m_micVadDb, m_micVadStart, m_micVadHold}) connect(field, qOverload<int>(&QSpinBox::valueChanged), this, applyMicVad);
    connect(m_micLevelsOpen, qOverload<int>(&QComboBox::currentIndexChanged), this, applyMicVad);
    connect(m_micLevelsPartialClose, qOverload<int>(&QComboBox::currentIndexChanged), this, applyMicVad);
    connect(m_micLevelsReleaseHold, qOverload<double>(&QDoubleSpinBox::valueChanged), this, applyMicVad);
    for (int qp : {0, 18, 23, 28, 35, 40}) addOption(m_maxQp, qp ? QString::number(qp) : text("Automatic"), qp);
    select(m_maxQp, 28);
    m_maxQp->setToolTip(text("Lower QP preserves more detail and may require a higher bitrate. Applies to H.264 and H.265."));
    m_adaptiveQp = new QCheckBox(text("Adapt QP to the target bitrate"), settings);
    m_adaptiveQp->setObjectName(QStringLiteral("streamAdaptiveQp"));
    m_adaptiveQp->setToolTip(text(
        "Gradually raise the QP ceiling above the selected value when bitrate is too high, then return it. Requires live QP adjustment."));
    form->addRow(m_adaptiveQp);
    connect(m_sound, &QToolButton::toggled, this, [this](bool enabled) {
        m_audioMuted = m_preferredMuted = !enabled;
        DEBUG_INFO(DEBUG_CATEGORY_STREAM, "desktop stream audio enabled=%d active=%d", enabled, m_engine->active());
        if (m_engine->active()) m_engine->setMuted(!enabled);
        else { updateMenuButtons(); saveSettings(); }
    });
    auto* signalCard = new StreamWindowStyle::Card(this); signalCard->setObjectName(QStringLiteral("streamPublishSignal"));
    auto* signalLayout = new QVBoxLayout(signalCard); signalLayout->setContentsMargins(10, 7, 10, 7);
    auto* signalRow = new QHBoxLayout; signalLayout->addLayout(signalRow);
    auto* signalText = new QVBoxLayout; signalText->setSpacing(2);
    m_stats = new QLabel(signalCard); m_stats->setObjectName(QStringLiteral("streamPublishStats"));
    m_stats->setTextFormat(Qt::PlainText); StreamWindowStyle::heading(m_stats, m_stats->font());
    auto* metricsRow = new QHBoxLayout; metricsRow->setSpacing(8);
    using CounterIcon = StreamMiniCounter::Icon;
    m_usbLoss = new StreamMiniCounter(CounterIcon::Usb, "streamUsbLoss", text("Frames lost in USB capture"), signalCard);
    m_otherLoss = new StreamMiniCounter(CounterIcon::Dropped, "streamOtherLoss", text("Other dropped frames"), signalCard);
    m_retransmits = new StreamMiniCounter(CounterIcon::Retransmit, "streamRetransmits", text("ETCP retransmissions"), signalCard);
    metricsRow->addWidget(m_stats, 0, Qt::AlignVCenter);
    for (auto* counter : {m_usbLoss, m_otherLoss, m_retransmits}) metricsRow->addWidget(counter, 0, Qt::AlignVCenter);
    metricsRow->addStretch();
    m_status = new PreviewSourceLabel(signalCard); m_status->setObjectName(QStringLiteral("streamPublishState"));
    m_status->hide(); m_status->setTextFormat(Qt::PlainText);
    m_status->setAlignment(Qt::AlignLeft | Qt::AlignVCenter);
    m_status->setForegroundRole(QPalette::PlaceholderText);
    auto* stateRow = new QHBoxLayout; stateRow->setObjectName(QStringLiteral("streamPublishStatusRow")); stateRow->setSpacing(8);
    auto* levels = new StreamLevelsIndicator(signalCard); m_micVadLevels = levels;
    stateRow->addWidget(levels, 0, Qt::AlignLeft | Qt::AlignVCenter);
    m_cameraAssembly = new StreamEncodingLatencyIndicator(signalCard);
    stateRow->addWidget(m_cameraAssembly, 0, Qt::AlignVCenter);
    stateRow->addWidget(m_status);
    m_videoWarning = new StreamVideoWarning(signalCard); stateRow->addWidget(m_videoWarning, 1);
    m_obsHelp = new QToolButton(signalCard); m_obsHelp->setObjectName(QStringLiteral("streamObsHelp"));
    m_obsHelp->setToolButtonStyle(Qt::ToolButtonTextOnly); m_obsHelp->setText(QStringLiteral("?"));
    m_obsHelp->setAccessibleName(text("OBS troubleshooting guide")); stateRow->addWidget(m_obsHelp, 0, Qt::AlignVCenter);
    stateRow->addStretch();
    signalText->addLayout(metricsRow); signalText->addLayout(stateRow); signalRow->addLayout(signalText, 1);
    auto* recognition = new StreamVadIndicator(signalCard); m_micVadRecognition = recognition;
    auto* band = new StreamAecBandIndicator(*engine, signalCard); m_aecBandIndicator = band;
    m_resetQuiet = settingsMenu->addAction(style()->standardIcon(QStyle::SP_BrowserReload), text("Reset quiet level"));
    m_resetQuiet->setObjectName(QStringLiteral("streamAecNoiseReset"));
    m_resetQuiet->setToolTip(text("Measure the quiet level again from now."));
    connect(m_resetQuiet, &QAction::triggered, band, &StreamAecBandIndicator::resetNoiseFloor);
    signalRow->addWidget(new StreamAudioLevelIndicator(*engine, *recognition, *levels, signalCard), 0, Qt::AlignVCenter);
    signalRow->addWidget(band, 0, Qt::AlignVCenter);
    m_buffer = new StreamBufferIndicator(signalCard); signalRow->addWidget(m_buffer);
    signalLayout->addWidget(recognition);
    layout->addWidget(signalCard);
    connect(m_obsHelp, &QToolButton::clicked, this, &StreamPublishWindow::showObsGuide);
    auto* obsRefresh = new QTimer(this); obsRefresh->setInterval(200);
    connect(obsRefresh, &QTimer::timeout, this, &StreamPublishWindow::updateObsDiagnostics); obsRefresh->start();
    connect(m_start, &QPushButton::clicked, this, [this] {
        if (m_cameraPreview) m_cameraPreview->stop();
        if (!m_engine->active()) m_streamError.clear();
        if (m_engine->active()) m_engine->stop();
        else {
            const auto config = selection();
            if (config.audioInput == AudioInput::Microphone) emit microphoneStarting();
            m_engine->start(m_group, config);
        }
        synchronize();
    });
    connect(m_source, &QMenu::triggered, this, [this](QAction* action) {
        if (!action->isCheckable()) return;
        if (m_updating) return;
        const QSignalBlocker block(m_usbFpsPriority);
        m_usbFpsPriority->setChecked(false);
        auto previous = selection();
        refreshModes(previous, previous.source.kind == StreamVideoSource::Screen); apply();
        if (!m_engine->active()) synchronize();
    });
    connect(m_resolution, &QMenu::triggered, this, [this] {
        refreshFps(value(m_fps).toInt()); apply();
    });
    for (auto* menu : {m_fps, m_codec, m_bitrate, m_maxQp, m_rotation})
        connect(menu, &QMenu::triggered, this, &StreamPublishWindow::apply);
    connect(m_microphone, &QMenu::triggered, this, [this](QAction* action) {
        if (m_updating || !action->isCheckable() || selection().source.kind == StreamVideoSource::Obs || m_engine->switchingSource()) return;
        const auto input = selectedAudioInput();
        if (input == AudioInput::Microphone) {
            auto* sound = SoundManager::instance();
            const QString id = action->data().toString();
            if (id != sound->captureDevice()) {
                sound->setDevices(sound->playbackDevice(), id);
                emit microphoneChanged(id);
            }
        }
        if (m_engine->running()) m_engine->setAudioInput(input);
        synchronize(); saveSettings();
    });
    for (auto* menu : {m_codec, m_maxQp}) connect(menu, &QMenu::triggered, this, [this] { if (!m_updating) synchronize(); });
    connect(m_cursor, &QCheckBox::toggled, this, &StreamPublishWindow::apply);
    connect(m_usbFpsPriority, &QCheckBox::toggled, this, &StreamPublishWindow::apply);
    connect(m_usbJpegDecoder, &QComboBox::currentIndexChanged, this, &StreamPublishWindow::apply);
    connect(m_adaptiveQp, &QCheckBox::toggled, this, &StreamPublishWindow::apply);
    connect(engine, &StreamPublishEngine::codecsChanged, this, [this] { synchronize(); });
    connect(engine, &StreamPublishEngine::sourcesChanged, this, &StreamPublishWindow::refreshSources);
    connect(engine, &StreamPublishEngine::sourceCatalogStopped, this, [this] {
        if (isVisible()) m_engine->refreshSources();
    }, Qt::QueuedConnection);
    connect(engine, &StreamPublishEngine::configurationChanged, this, [this] {
        if (!m_engine->active() && !selected(m_source) && !m_sources.isEmpty()) refreshSources();
        else synchronize();
        saveSettings();
    });
    connect(engine, &StreamPublishEngine::stateChanged, this, [this](const QString& value) {
        const auto status = value == text("Live") ? QString() : value.simplified();
        m_status->setText(status); m_status->setToolTip(status); m_status->setVisible(!status.isEmpty());
        synchronize();
    });
    connect(engine, &StreamPublishEngine::errorOccurred, this, [this](const QString& value) {
        m_streamError = value; updateSignalWarning();
    });
    connect(engine, &StreamPublishEngine::softwareEncodingRequested, this,
        [this](uint64_t generation, const QString& codec, const QString& details) {
            auto* question = new QMessageBox(QMessageBox::Warning, text("Hardware encoder check failed"),
                text("Could not start hardware encoding for %1 in the selected video mode.\n\n"
                     "Use CPU encoding instead? This may cause high CPU usage and slow down the computer.").arg(codec),
                QMessageBox::Yes | QMessageBox::No, this);
            question->setObjectName(QStringLiteral("streamCpuConfirmation"));
            question->setTextFormat(Qt::PlainText);
            // Первым проверяется NVENC даже на ПК с AMD. Показываем причину для каждого кандидата, полный лог оставляем в деталях.
            QStringList reasons;
            for (const auto& attempt : details.split("\n\n", Qt::SkipEmptyParts)) {
                const auto reason = attempt.simplified();
                reasons.append(reason.size() > 200 ? reason.left(199) + QChar(0x2026) : reason);
            }
            question->setInformativeText(reasons.join('\n'));
            question->setDefaultButton(QMessageBox::No); question->setEscapeButton(QMessageBox::No);
            question->setDetailedText(details); question->setAttribute(Qt::WA_DeleteOnClose);
            auto* engine = m_engine;
            connect(question, &QMessageBox::finished, engine, [engine, generation](int result) {
                engine->answerSoftwareEncoding(generation, result == QMessageBox::Yes);
            });
            connect(question, &QObject::destroyed, engine,
                [engine, generation] { engine->answerSoftwareEncoding(generation, false); }, Qt::QueuedConnection);
            connect(engine, &StreamPublishEngine::stateChanged, question, [engine, generation, question] {
                if (engine->softwareEncodingRequest() != generation) question->reject();
            });
            question->open();
        });
    connect(engine, &StreamPublishEngine::audioChannelsChanged, this, [this](int channels) { m_inputChannels->setText(channels == 2 ? text("Stereo") : text("Mono")); });
    connect(engine, &StreamPublishEngine::telemetryChanged, this, [this](const stream_publisher_status& stats) {
        m_buffer->setPositions(stats.buffer);
        m_sourceOverloaded = stats.source_overloaded;
        updateSignalWarning(); updateSignalCounters(stats);
    });
    refreshSources(); restoreSettings(); synchronize();
    new FramelessWindowChrome(*this, {signalCard});
    DEBUG_DEBUG(DEBUG_CATEGORY_STREAM, "desktop publisher control row rendered_icon=40x36 button=48x48 spacing=4 minimum_width=%d", minimumWidth());
}

void StreamPublishWindow::closeEvent(QCloseEvent* event) {
    QWidget::closeEvent(event);
    if (event->isAccepted()) {
        DEBUG_INFO(DEBUG_CATEGORY_STREAM, "desktop publisher controls closed group=%s active=%d",
            qPrintable(m_group), m_engine->active());
        emit closed();
    }
}

StreamPublishWindow::~StreamPublishWindow() { m_engine->setMicPreview(false); m_engine->setRtlaPreview(false); m_engine->setPreview(false); }

void StreamPublishWindow::showEvent(QShowEvent* event) {
    QWidget::showEvent(event);
    updatePreview();
    if (m_shown) m_engine->refreshSources();
    m_shown = true;
    m_engine->setRtlaPreview(true);
}

void StreamPublishWindow::hideEvent(QHideEvent* event) {
    QWidget::hideEvent(event); m_engine->setMicPreview(false); m_engine->setPreview(false); m_engine->setRtlaPreview(false);
    updateCameraSettings();
    if (m_rtlaWindow) m_rtlaWindow->hide();
    if (m_obsGuide) m_obsGuide->hide();
}

void StreamPublishWindow::updateObsDiagnostics() {
    if (m_obsHelp->isHidden()) return;
    const auto stats = m_engine->obsTelemetry();
    const auto age = [](int64_t us) { return us < 0 ? QStringLiteral("—") : QString::number(us / 1000) + ' ' + text("ms"); };
    m_obsHelp->setToolTip(text("OBS troubleshooting guide") + "\n\n"
        + text("OBS sync queue: %1 frames · %2 MiB\nOldest frame waiting: %3 / %4\nInput age: audio %5 · video %6\nDropped: timeout %7 · audio gap %8 · memory %9")
        .arg(qulonglong(stats.frames)).arg(stats.bytes / 1048576.0, 0, 'f', 1).arg(age(stats.waitUs), age(StreamObsTelemetry::MaxWaitUs),
            age(stats.audioAgeUs), age(stats.videoAgeUs))
        .arg(qulonglong(stats.timeoutDrops)).arg(qulonglong(stats.gapDrops)).arg(qulonglong(stats.memoryDrops)));
}

void StreamPublishWindow::updateSignalWarning() {
    if (!m_streamError.isEmpty()) m_videoWarning->setMessage(text("Stream error"), m_streamError);
    else if (m_engine->running() && m_sourceOverloaded) m_videoWarning->setMessage(text("CPU overloaded"),
        text("CPU overloaded: publication is losing frames. Use Auto bitrate or lower video quality."));
    else if (m_engine->videoRateWarning()) m_videoWarning->setMessage(text("Frames dropping"),
        text("Video is not keeping up with the selected frame rate. Try lowering the frame rate or video quality."));
    else m_videoWarning->setMessage({});
}

void StreamPublishWindow::updateSignalCounters(const stream_publisher_status& stats) {
    m_cameraAssembly->setLatency(m_engine->cameraAssemblyUs());
    const int qp = m_engine->videoMaxQp();
    const auto drops = m_engine->active() ? m_engine->videoDropCounts() : StreamVideoDropCounts{};
    m_stats->setText(QStringLiteral("%1 Mbit/s %2fps QP%3 %4KB")
        .arg(m_engine->videoBitrate() / 1000000.0, 0, 'f', 1).arg(m_engine->videoEncoderInputFps(), 0, 'f', 1)
        .arg(qp >= 0 ? QString::number(qp) : QStringLiteral("—")).arg(qulonglong(stats.total_bytes / 1000)));
    m_usbLoss->setCount(QString::number(qulonglong(drops.usbErrors)));
    m_otherLoss->setCount(QString::number(qulonglong(drops.otherDrops)));
    m_retransmits->setCount(QStringLiteral("%1").arg(qulonglong(stats.retransmits % 1000), 3, 10, QLatin1Char('0')));
    DEBUG_TRACE(DEBUG_CATEGORY_STREAM, "desktop stream counters usb_loss=%llu other_loss=%llu retransmits=%llu",
        qulonglong(drops.usbErrors), qulonglong(drops.otherDrops), qulonglong(stats.retransmits));
    m_stats->setToolTip(text("Video: %1 · Audio: %2 · RS: %3\nETCP queue: %4 · Inflight: %5")
        .arg(bytes(stats.video_bytes), bytes(stats.audio_bytes), bytes(stats.stream_bytes), bytes(stats.transport_bytes), bytes(stats.inflight_bytes)));
}

void StreamPublishWindow::showObsGuide() {
    if (!m_obsGuide) {
        m_obsGuide = new QDialog(this); m_obsGuide->setObjectName(QStringLiteral("streamObsGuide"));
        m_obsGuide->setWindowTitle(text("OBS troubleshooting guide")); m_obsGuide->resize(580, 420);
        auto* layout = new QVBoxLayout(m_obsGuide);
        auto* guide = new QTextBrowser(m_obsGuide);
        const auto section = [](const char* title, const char* body) {
            return QStringLiteral("<h3>%1</h3><p>%2</p>").arg(text(title).toHtmlEscaped(), text(body).toHtmlEscaped());
        };
        guide->setHtml(section("OBS is not connected", "Check that the VibeChat bridge is loaded in OBS and both apps run as the same user. The virtual camera is not needed.") +
            section("OBS has no audio", "Check the OBS mixer, track selection and mute. The bridge sends track 1 by default. Check the L/R meters in VibeChat before starting.") +
            section("Delay and dropped frames", "Input age is time from the OBS timestamp to arrival in VibeChat. It is not the internal OBS buffer or viewer latency. Video waits for matching audio for up to one second. A growing queue or timeout drops mean audio is arriving late. Memory drops indicate a full local queue.") +
            section("If picture and sound still disagree", "Check OBS rendering and audio buffering in the OBS log. Try lower resolution or FPS. Test with a visible clap and adjust the source sync offset in OBS if needed. For diagnosis, look for [vibechat-obs] in the OBS log and enable stream=debug in VibeChat."));
        auto* actions = new QDialogButtonBox(QDialogButtonBox::Close, m_obsGuide);
        connect(actions, &QDialogButtonBox::rejected, m_obsGuide, &QDialog::close);
        layout->addWidget(guide); layout->addWidget(actions);
    }
    m_obsGuide->show(); m_obsGuide->raise(); m_obsGuide->activateWindow();
}

void StreamPublishWindow::updateCameraTestButton() {
    if (!m_cameraTest) return;
    const bool camera = selected(m_source) && selection().source.kind == StreamVideoSource::Camera;
    const bool offered = camera && !m_engine->active();
    if (!offered && m_cameraPreview->testing()) m_cameraPreview->stop();
    m_cameraTest->setVisible(offered);
    m_cameraTest->setEnabled(offered && isVisible() && m_cameraPreview->cameraReady());
    m_cameraTest->setChecked(m_cameraPreview->testing());
}

void StreamPublishWindow::updateCameraSettings() {
    if (!m_cameraSettings) return;
    const auto source = selection().source;
    const bool camera = selected(m_source) && source.kind == StreamVideoSource::Camera;
    const bool available = isVisible() && camera && m_engine->cameraControlsAvailable(source.id);
    m_cameraSettings->setVisible(camera); m_cameraSettings->setEnabled(available);
    m_cameraSettings->setToolTip(text(available ? "Camera settings" : "Camera settings are available once the camera is ready."));
    if (m_cameraControls && (!available || source.id != m_cameraControls->device())) {
        m_cameraControls->close(); m_cameraControls.clear();
    }
}

void StreamPublishWindow::updatePreview() {
    const bool enabled = isVisible() && selected(m_source) && selected(m_resolution) && selected(m_fps);
    const auto config = selection();
    m_engine->setPreview(enabled, enabled ? config : StreamPublishConfig{});
    m_engine->setMicPreview(isVisible() && config.audioInput == AudioInput::Microphone, config.stripes != 0);
    updateCameraTestButton();
    updateCameraSettings();
}

/* В БД храним пользовательский выбор, а не runtime handles источника и рассчитанный auto-битрейт. */
void StreamPublishWindow::restoreSettings() {
    if (m_settings.isEmpty() || m_engine->active()) return;
    m_updating = true;
    auto restore = [](QMenu* menu, const QVariant& data, const char* field) {
        if (!select(menu, data))
            DEBUG_WARN(DEBUG_CATEGORY_STREAM, "desktop capture setting unavailable field=%s value=%s", field, qPrintable(data.toString()));
    };
    int bitrate = m_settings.value("bitrate").toInt();
    if (bitrate > MaximumManualBitrate) {
        DEBUG_WARN(DEBUG_CATEGORY_STREAM, "desktop saved stream bitrate adjusted old_bps=%d maximum_bps=%d", bitrate, MaximumManualBitrate);
        bitrate = MaximumManualBitrate;
    }
    if (bitrate > 0 && !option(m_bitrate, bitrate))
        addOption(m_bitrate, QStringLiteral("%1 Mbit/s").arg(bitrate / 1000000.0, 0, 'f', 2), bitrate);
    restore(m_bitrate, bitrate, "bitrate");
    int maxQp = m_settings.value("max_qp").toInt(28);
    if (maxQp < 0 || maxQp > 51) DEBUG_WARN(DEBUG_CATEGORY_STREAM, "desktop saved QP ceiling invalid value=%d", maxQp);
    restore(m_maxQp, maxQp, "max_qp"); m_adaptiveQp->setChecked(m_settings.value("adaptive_qp").toBool());
    restore(m_rotation, m_settings.value("rotation").toInt(), "rotation");
    const int stripes = m_settings.value("stripes").toInt();
    if (stripes == 2 || stripes == 3) {
        DEBUG_WARN(DEBUG_CATEGORY_STREAM, "desktop saved latency adjusted stripes=%d, using low latency with whole frames", stripes);
        m_settings["stripes"] = 1;
    }
    restore(m_latency, m_settings.value("stripes").toInt(), "stripes");
    restore(m_rsK, m_settings.value("etcp_rs_max_k").toInt(ETCP_RS_DEFAULT_STREAM_K), "etcp_rs_max_k");
    restore(m_rsParity, m_settings.value("etcp_rs_parity8").toInt(ETCP_RS_DEFAULT_STREAM_PARITY8), "etcp_rs_parity8");
    m_cursor->setChecked(m_settings.value("show_cursor").toBool(true));
    m_usbJpegDecoder->setCurrentIndex(m_usbJpegDecoder->findData(m_settings.value("usb_hardware_jpeg").toBool(true)));
    const auto input = m_settings.value("audio_source").toString();
    selectAudioInput(input == "rtla" || input == "none" || !m_settings.value("audio").toBool(true) ? AudioInput::None : AudioInput::Microphone);
    auto rtla = StreamRtlaInput::defaults();
    const auto rtlaSettings = m_settings.value("rtla").toObject();
    if (streamRtlaRestore(rtlaSettings, rtla)) m_engine->rtlaInput().setConfig(rtla);
    m_engine->setRtlaEnabled(rtlaSettings.value("enabled").toBool(input == "rtla"));
    m_engine->setRtlaMuteWithMic(rtlaSettings.value("mute_with_mic").toBool(true));
    m_updating = false;
    DEBUG_INFO(DEBUG_CATEGORY_STREAM, "desktop capture settings restored: %s", QJsonDocument(m_settings).toJson(QJsonDocument::Compact).constData());
}

void StreamPublishWindow::updateMicVadControls() {
    const bool localMic = m_micVad->isEnabled();
    const auto mode = StreamGateMode(m_micVad->currentIndex());
    const bool levels = localMic && mode == StreamGateMode::Levels;
    m_micVadDb->setEnabled(localMic && mode != StreamGateMode::Off);
    for (auto* field : {m_micVadStart, m_micVadHold}) field->setEnabled(localMic && mode == StreamGateMode::Silero);
    m_micLevelsOpen->setEnabled(levels);
    m_micLevelsPartialClose->setEnabled(levels);
    m_micLevelsReleaseHold->setEnabled(levels);
    m_micVadLevels->setVisible(levels);
    m_micVadRecognition->setVisible(localMic && !levels);
}

void StreamPublishWindow::saveSettings() {
    if (m_updating) return;
    auto config = selection(); auto saved = m_settings;
    if (selected(m_source)) {
        saved["source_kind"] = config.source.kind;
        saved["source_id"] = QString::fromLatin1(config.source.id.toBase64());
    }
    saved.remove("source_name");
    if (selected(m_resolution) && selected(m_fps)) {
        saved["width"] = config.video.width; saved["height"] = config.video.height; saved["fps"] = config.requestedFps();
        saved["native_size"] = config.nativeSize;
    }
    if (selected(m_codec)) saved[m_stripedCodecMenu ? "striped_codec" : "codec"] = value(m_codec).toInt();
    saved["stripes"] = static_cast<int>(config.stripes);
    saved["etcp_rs_max_k"] = int(config.rsLimits.max_k); saved["etcp_rs_parity8"] = int(config.rsLimits.parity8);
    saved["bitrate"] = value(m_bitrate).toInt(); saved["rotation"] = config.video.rotation;
    saved["audio_source"] = selectedAudioInput() == AudioInput::Microphone ? "microphone" : "none";
    saved.remove("mic_vad"); saved["mic_gate_mode"] = m_micVad->currentIndex(); saved["mic_vad_db"] = m_micVadDb->value();
    saved["mic_vad_start"] = m_micVadStart->value(); saved["mic_vad_hold"] = m_micVadHold->value();
    saved["mic_levels_open_ms"] = m_micLevelsOpen->currentData().toInt();
    saved["mic_levels_partial_close_ms"] = m_micLevelsPartialClose->currentData().toInt();
    saved["mic_levels_release_hold_ds"] = qRound(m_micLevelsReleaseHold->value() * 10);
    auto rtla = streamRtlaSave(m_engine->rtlaInput().config());
    rtla["enabled"] = config.rtlaEnabled; rtla["mute_with_mic"] = config.rtlaMuteWithMic; saved["rtla"] = rtla;
    saved.remove("audio"); saved.remove("microphone");
    saved["muted"] = m_preferredMuted;
    saved["show_cursor"] = config.showCursor;
    saved.remove("usb_fps_priority"); // Ограничение выдержки включается явно на время работы с этой камерой.
    saved["usb_hardware_jpeg"] = config.usbHardwareJpeg;
    saved["max_qp"] = value(m_maxQp).toInt(); saved["adaptive_qp"] = m_adaptiveQp->isChecked();
    if (saved == m_settings) return;
    m_settings = saved;
    auto json = QJsonDocument(saved).toJson(QJsonDocument::Compact);
    DEBUG_INFO(DEBUG_CATEGORY_STREAM, "desktop capture settings selected: %s", json.constData());
    emit settingsChanged(QString::fromUtf8(json));
}

void StreamPublishWindow::refreshSources() {
    for (const auto* action : m_menuBar->actions()) {
        if (action->menu() && action->menu()->isVisible()) {
            if (!m_sourcesRefreshPending) DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "desktop capture source refresh deferred while a menu is open");
            m_sourcesRefreshPending = true;
            return;
        }
    }
    if (m_sourcesRefreshPending) DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "desktop capture source refresh resumed after menu closed");
    m_sourcesRefreshPending = false;
    QScopedValueRollback<bool> updating(m_updating, true);
    const bool active = m_engine->active();
    auto config = active ? m_engine->config() : selection();
    const int savedKind = m_settings.value("source_kind").toInt();
    const auto savedId = QByteArray::fromBase64(m_settings.value("source_id").toString().toLatin1());
    m_sources = m_engine->sources();
#ifdef HAVE_STREAM_OBS
    m_sources.append({StreamVideoSource::Obs, QStringLiteral("OBS"), QByteArray("obs"), QSize(1920, 1080), {}});
#endif
    clearOptions(m_source, "Video source");
    int selected = -1, saved = -1, firstAvailable = -1;
    for (int i = 0; i < m_sources.size(); i++) {
        auto& source = m_sources[i];
        const bool current = source.sameSource(config.source);
        if (current && active && !config.source.size.isEmpty()) source.size = config.source.size;
        const bool available = !source.id.isEmpty() && !sourceModes(source).isEmpty();
        if (current && (active || available)) selected = i;
        if (available && source.kind == savedKind && source.id == savedId) saved = i;
        const bool obs = source.kind == StreamVideoSource::Obs;
        if (available && firstAvailable < 0 && !obs) firstAvailable = i;
        QString kind = source.kind == StreamVideoSource::Camera ? text("Camera") : text("Screen");
        QString label = obs ? source.name : kind + ": " + source.name;
        if (obs && !m_engine->obsAvailable()) label = text("OBS (plugin not connected)");
        if (source.kind == StreamVideoSource::Screen && !source.size.isEmpty())
            label += QStringLiteral(" (%1 × %2)").arg(source.size.width()).arg(source.size.height());
        addOption(m_source, label, i, false)->setEnabled(available);
    }
    const bool fallback = !active && selected < 0 && saved < 0;
    if (!active && selected < 0) {
        m_usbFpsPriority->setChecked(false);
        selected = saved >= 0 ? saved : firstAvailable;
        if (saved >= 0) {
            config.video.width = m_settings.value("width").toInt(1280); config.video.height = m_settings.value("height").toInt(720);
            config.cameraFps = 0; config.video.fps = m_settings.value("fps").toInt(30); config.nativeSize = m_settings.value("native_size").toBool();
        } else if (!savedId.isEmpty() && !m_sources.isEmpty()) {
            DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "desktop saved capture source unavailable kind=%d id=%s", savedKind, savedId.constData());
        }
        if (selected >= 0) DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "desktop capture selected source=%s id=%s restored=%d",
            qUtf8Printable(m_sources[selected].name), m_sources[selected].id.constData(), saved >= 0);
        else if (!m_sources.isEmpty())
            DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "desktop capture catalog has no selectable modes sources=%lld", (long long)m_sources.size());
    }
    if (selected >= 0) select(m_source, selected);
    refreshModes(config, fallback && selected >= 0 && m_sources[selected].kind == StreamVideoSource::Screen);
    const auto updated = selection();
    synchronize(!updated.source.sameSource(config.source) || updated.video.width != config.video.width
        || updated.video.height != config.video.height || updated.requestedFps() != config.requestedFps()
        || updated.inputFps() != config.inputFps());
}

void StreamPublishWindow::refreshFps(int previous) {
    const auto size = value(m_resolution).toSize();
    populateFrameRates(m_fps, m_modes, size, previous);
    const auto& source = m_sources[value(m_source).toInt()];
    if (source.kind != StreamVideoSource::Camera) return;
    for (auto* action : m_fps->actions()) {
        if (!action->isCheckable() || !action->isEnabled()) continue;
        const int fps = action->data().toInt();
        const int input = stream_video_camera_input(source.modes, size, fps);
        if (input > fps) action->setText(text("%1 fps (from %2 fps)").arg(fps).arg(input));
    }
}

/* Перестраиваем весь список под блокировкой, чтобы в engine не ушёл промежуточный режим другого источника. */
void StreamPublishWindow::refreshModes(const StreamPublishConfig& previous, bool maximum) {
    QScopedValueRollback<bool> updating(m_updating, true);
    clearOptions(m_resolution, "Video resolution"); clearOptions(m_fps, "Frame rate"); m_modes.clear();
    int sourceIndex = selected(m_source) ? value(m_source).toInt() : -1;
    if (sourceIndex < 0 || sourceIndex >= m_sources.size()) return;
    const auto& source = m_sources[sourceIndex];
    m_modes = sourceModes(source);
    for (const auto& mode : m_modes) {
        if (option(m_resolution, mode.size)) continue;
        QString label = mode.size.isEmpty() ? text("Original resolution")
            : QStringLiteral("%1 × %2").arg(mode.size.width()).arg(mode.size.height());
        addOption(m_resolution, label, mode.size);
    }
    maximum |= source.kind == StreamVideoSource::Screen && previous.nativeSize;
    StreamVideoMode wanted{QSize(previous.video.width, previous.video.height), previous.requestedFps()};
    int selected = stream_video_select_mode(m_modes, wanted, maximum);
    if (selected < 0) {
        DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "desktop source has no selectable modes source=%s", qPrintable(source.name));
        m_resolution->menuAction()->setToolTip(text("No supported video modes")); return;
    }
    const auto& mode = m_modes[selected];
    select(m_resolution, mode.size); refreshFps(mode.fps);
    if (!maximum && wanted != mode) DEBUG_WARN(DEBUG_CATEGORY_VIDEO,
        "desktop video mode adjusted source=%s requested=%dx%d/%d selected=%dx%d/%d",
        qPrintable(source.name), wanted.size.width(), wanted.size.height(), wanted.fps, mode.size.width(), mode.size.height(), mode.fps);
    DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "desktop video modes source=%s count=%lld selected=%dx%d/%d native=%d",
        qPrintable(source.name), (long long)m_modes.size(), mode.size.width(), mode.size.height(), mode.fps,
        source.kind == StreamVideoSource::Screen && mode.size == m_modes.front().size);
}

void StreamPublishWindow::refreshMicrophones() {
    QScopedValueRollback<bool> updating(m_updating, true);
    auto source = m_engine->active() ? m_engine->selectedAudioInput() : selectedAudioInput();
    if (source == AudioInput::Obs) source = selectedAudioInput(); // Сохраняем локальный выбор при обновлении устройств в эфире OBS.
    const QString input = SoundManager::instance()->captureDevice();
    clearOptions(m_microphone, "Audio source");
    m_noAudio = addOption(m_microphone, text(m_engine->config().rtlaEnabled ? "No microphone" : "No audio"), QVariant());
    m_noAudio->setEnabled(!m_engine->active() || m_engine->running());
    addOption(m_microphone, text("Default microphone"), QString());
    for (const auto& device : SoundManager::enumerateCaptureDevices()) addOption(m_microphone, device.name, device.id);
    if (!option(m_microphone, input)) addOption(m_microphone, text("Selected microphone unavailable"), input);
    selectAudioInput(source);
}

StreamAudioInput StreamPublishWindow::selectedAudioInput() const {
    const auto* action = selected(m_microphone);
    return action == m_noAudio ? AudioInput::None : AudioInput::Microphone;
}

void StreamPublishWindow::selectAudioInput(AudioInput input) {
    if (input == AudioInput::Obs) return; // Не теряем выбор микрофона, пока кнопку подписывает OBS.
    if (input == AudioInput::None) m_noAudio->setChecked(true);
    else select(m_microphone, SoundManager::instance()->captureDevice());
}

void StreamPublishWindow::updateCodecOptions(bool striped, int activeCodec) {
    const auto available = striped ? StreamPublishEngine::stripedCodecs() : m_engine->codecs();
    const bool rebuild = m_stripedCodecMenu != striped || m_codecOptions != available;
    if (rebuild) {
        m_stripedCodecMenu = striped; m_codecOptions = available;
        clearOptions(m_codec, "Video codec");
        for (int codec : available)
            addOption(m_codec, LiveVideoEncoder::codecName(codec), codec);
    }
    if (!rebuild && !activeCodec) return;
    const int wanted = activeCodec ? activeCodec : striped ? m_settings.value("striped_codec").toInt(STREAM_MEDIA_H264)
                                                           : m_settings.value("codec").toInt();
    if (!select(m_codec, wanted) && wanted)
        DEBUG_WARN(DEBUG_CATEGORY_STREAM, "desktop saved/active codec unavailable codec=%d striped=%d selected=%d",
            wanted, striped, value(m_codec).toInt());
}
StreamPublishConfig StreamPublishWindow::selection() const {
    StreamPublishConfig config;
    config.rsLimits = {uint8_t(value(m_rsK).toInt()), uint8_t(value(m_rsParity).toInt())};
    int sourceIndex = selected(m_source) ? value(m_source).toInt() : -1;
    if (sourceIndex >= 0 && sourceIndex < m_sources.size()) config.source = m_sources[sourceIndex];
    QSize size = value(m_resolution).toSize();
    if (!size.isEmpty()) { config.video.width = size.width(); config.video.height = size.height(); }
    if (selected(m_fps)) config.setInputFps(value(m_fps).toInt());
    config.nativeSize = config.source.kind == StreamVideoSource::Screen && !m_modes.isEmpty() && size == m_modes.front().size;
    config.stripes = value(m_latency).toUInt();
    config.video.codec = value(m_codec).toInt(); config.video.rotation = value(m_rotation).toInt();
    config.video.bitrate = value(m_bitrate).toInt();
    config.automaticBitrate = !config.video.bitrate;
    if (config.automaticBitrate) config.video.bitrate = std::clamp(config.video.width * config.video.height * config.video.fps / 11, 250000, 16000000);
    if (config.stripes) config.video.bitrate = std::max<int>(config.video.bitrate, config.stripes * 64000);
    if (!config.stripes && (config.video.codec == 1 || config.video.codec == 2)) {
        config.video.maxQp = value(m_maxQp).toInt() ? value(m_maxQp).toInt() : -1;
        config.adaptiveQp = config.video.maxQp >= 0 && m_adaptiveQp->isChecked();
    }
    config.showCursor = m_cursor->isChecked();
    config.usbFpsPriority = m_usbFpsPriority->isChecked();
    config.usbHardwareJpeg = m_usbJpegDecoder->currentData().toBool();
    config.audioInput = config.source.kind == StreamVideoSource::Obs ? AudioInput::Obs : selectedAudioInput();
    const auto audio = m_engine->config();
    config.rtlaEnabled = audio.rtlaEnabled; config.rtlaMuteWithMic = audio.rtlaMuteWithMic;
    config.startMuted = m_audioMuted; return config;
}
void StreamPublishWindow::apply() {
    if (m_updating || !selected(m_resolution) || !selected(m_fps)) return;
    if (!m_engine->active()) m_streamError.clear();
    if (m_engine->active() && !m_engine->reconfigure(selection())) { synchronize(); return; }
    if (!m_engine->active()) synchronize(); else updateMenuButtons();
    saveSettings();
}
void StreamPublishWindow::synchronize(bool preview) {
    QScopedValueRollback<bool> updating(m_updating, true); bool active = m_engine->active();
    const bool switching = m_engine->switchingSource();
    if (!active) { m_buffer->setPositions({}); m_sourceOverloaded = false; updateSignalCounters({}); }
    updateSignalWarning();
    m_start->setText(active ? text("Stop stream") : text("Start stream"));
    for (auto* menu : {m_source, m_resolution, m_fps, m_codec, m_bitrate, m_rotation})
        menu->menuAction()->setEnabled(!switching && (!active || m_engine->running()));
    for (auto* menu : {m_rsK, m_rsParity}) menu->setEnabled(!active || (m_engine->running() && !switching));
    m_noAudio->setEnabled(!active || m_engine->running());
    if (active) m_audioMuted = m_engine->muted();
    bool audio = active ? m_engine->config().hasAudio() : selection().hasAudio();
    m_sound->setEnabled(audio && (!active || m_engine->running()));
    { QSignalBlocker blocked(m_sound); m_sound->setChecked(audio && !m_audioMuted); }
    int activeCodec = 0;
    if (active) {
        auto config = m_engine->config();
        activeCodec = config.video.codec;
        for (int i = 0; i < m_sources.size(); i++) if (m_sources[i].sameSource(config.source)) {
                select(m_source, i); if (!config.source.size.isEmpty()) m_sources[i].size = config.source.size;
            }
        refreshModes(config);
        select(m_latency, static_cast<int>(config.stripes));
        select(m_rsK, int(config.rsLimits.max_k)); select(m_rsParity, int(config.rsLimits.parity8));
        int bitrate = config.automaticBitrate ? 0 : config.video.bitrate;
        if (!option(m_bitrate, bitrate)) addOption(m_bitrate, QStringLiteral("%1 Mbit/s").arg(bitrate / 1000000.0, 0, 'f', 2), bitrate);
        select(m_bitrate, bitrate);
        if (!config.stripes && (config.video.codec == 1 || config.video.codec == 2)) {
            int qp = config.video.maxQp < 0 ? 0 : config.video.maxQp;
            if (!select(m_maxQp, qp)) DEBUG_WARN(DEBUG_CATEGORY_STREAM, "desktop active QP ceiling unavailable value=%d", qp);
            m_adaptiveQp->setChecked(config.adaptiveQp);
        }
        select(m_rotation, config.video.rotation);
        selectAudioInput(m_engine->selectedAudioInput());
        m_cursor->setChecked(config.showCursor);
        m_usbFpsPriority->setChecked(config.usbFpsPriority);
        m_usbJpegDecoder->setCurrentIndex(m_usbJpegDecoder->findData(config.usbHardwareJpeg));
    }
    auto config = selection();
    const bool obs = config.source.kind == StreamVideoSource::Obs, obsAvailable = m_engine->obsAvailable();
    m_obsHelp->setVisible(obs);
    if (!obs && m_obsGuide) m_obsGuide->hide();
    if (obs) updateObsDiagnostics();
    if (!active && obs && config.stripes) {
        DEBUG_INFO(DEBUG_CATEGORY_STREAM, "desktop OBS selected normal latency previous_stripes=%u", config.stripes);
        select(m_latency, 0);
    }
    updateCodecOptions(value(m_latency).toUInt() != 0, activeCodec); config = selection();
    const bool obsBlocked = active && config.stripes;
    for (int i = 0; i < m_sources.size(); ++i) if (m_sources[i].kind == StreamVideoSource::Obs) {
        if (auto* action = option(m_source, i)) {
            action->setEnabled(!obsBlocked);
            action->setToolTip(obsBlocked ? text("OBS is available only in normal latency mode.") : QString());
        }
    }
    m_start->setEnabled((active && m_engine->running()) || (!active && StreamPublishEngine::supported()
        && selected(m_source) && selected(m_resolution) && selected(m_fps) && selected(m_codec) && (!obs || obsAvailable)));
    m_start->setToolTip(!active && obs && !obsAvailable ? text("The OBS plugin is not connected.") : QString());
    m_latency->menuAction()->setEnabled(!active && !obs);
    m_codec->menuAction()->setEnabled(!m_codecOptions.isEmpty() && !switching && (!active || (!config.stripes && m_engine->running())));
    m_microphone->menuAction()->setEnabled(!obs && !switching && (!active || m_engine->running()));
    const bool localMic = config.audioInput == AudioInput::Microphone;
    m_micVad->setEnabled(localMic);
    updateMicVadControls();
    m_aecBandIndicator->setVisible(localMic);
    m_resetQuiet->setEnabled(localMic);
    m_cursor->setVisible(StreamPublishEngine::cursorSupported(selection().source));
    const bool directUsb = VideoCaptureProtocol::directUsb(config.source.id);
    m_usbFpsPriority->setVisible(directUsb);
    m_usbFpsPriority->setEnabled(!switching && (!active || m_engine->running()));
#ifdef HAVE_USB_GPU_VIDEO
    m_usbJpegLabel->setVisible(directUsb);
    m_usbJpegDecoder->setVisible(directUsb);
    m_usbJpegDecoder->setEnabled(m_usbFpsPriority->isEnabled());
#else
    m_usbJpegLabel->hide();
    m_usbJpegDecoder->hide();
#endif
    bool qpSupported = !selection().stripes && (value(m_codec).toInt() == 1 || value(m_codec).toInt() == 2);
    m_maxQp->menuAction()->setEnabled(qpSupported && !switching && (!active || m_engine->running()));
    m_adaptiveQp->setEnabled(m_maxQp->menuAction()->isEnabled() && value(m_maxQp).toInt() > 0);
    bool portal = selection().source.id == "portal";
    m_cursor->setEnabled(!switching && (!active || (m_engine->running() && !portal)));
    m_cursor->setToolTip(portal ? text("Change cursor visibility before starting screen sharing") : QString());
    const auto rtla = m_engine->config();
    m_noAudio->setText(text(rtla.rtlaEnabled ? "No microphone" : "No audio"));
    if (m_rtlaWindow) m_rtlaWindow->setControls(rtla.rtlaEnabled, rtla.rtlaMuteWithMic, !active || m_engine->running());
    if (obs) m_inputChannels->setText(text("Stereo"));
    else if (selectedAudioInput() == AudioInput::None) m_inputChannels->setText(rtla.rtlaEnabled ? text("Stereo") : QString());
    updateMenuButtons();
    if (preview) updatePreview(); else updateCameraSettings();
}

void StreamPublishWindow::updateMenuButtons() {
    auto update = [this](QMenu* menu, const char* heading, const QString& shape, const QString& label = {}, const QString& detail = {}, int rotation = 0) {
        auto colors = palette();
        if (shape == "microphone-muted") colors.setColor(QPalette::WindowText, QColor(220, 60, 60));
        menu->menuAction()->setIcon(controlIcon(colors, shape, label, detail, rotation));
        QString description = text(heading);
        if (auto* action = selected(menu)) description += QStringLiteral(": ") + action->text();
        menu->menuAction()->setToolTip(description); menu->setAccessibleName(description);
    };
    auto config = selection();
    updatePreviewHeader(config.source);
    m_rsK->setTitle(text("Maximum DATA per batch · %1").arg(config.rsLimits.max_k));
    m_rsParity->setTitle(text("Maximum redundancy · %1").arg(rsParityPercent(config.rsLimits.parity8)));
    update(m_source, "Video source", config.source.kind == StreamVideoSource::Camera ? "camera" : "screen", config.source.name);
    update(m_latency, "Stream latency", "gauge", config.stripes ? text("Low") : text("Normal"),
        config.stripes == 4 ? QStringLiteral("×4") : QString());
    update(m_codec, "Video codec", "chip", (config.stripes || selected(m_codec)) ? LiveVideoEncoder::codecName(config.video.codec).remove('.') : "—");
    QString bitrate = config.video.bitrate >= 1000000 ? QString::number(config.video.bitrate / 1000000.0, 'g', 2) + 'M'
        : QString::number(config.video.bitrate / 1000) + 'k';
    update(m_bitrate, "Video bitrate", "gauge", bitrate, config.automaticBitrate ? "A" : QString());
    QSize size = value(m_resolution).toSize();
    update(m_resolution, "Video resolution", "screen", size.isEmpty() ? "Auto" : QString::number(std::min(size.width(), size.height())) + 'p');
    update(m_fps, "Frame rate", "fps", selected(m_fps) ? QString::number(config.requestedFps()) : "—", "FPS");
    update(m_rotation, "Rotation", "rotation", QStringLiteral("%1°").arg(config.video.rotation), {}, config.video.rotation);
    update(m_maxQp, "Maximum QP", "qp", value(m_maxQp).toInt() ? value(m_maxQp).toString() : "Auto", "QP");
    const bool obs = config.audioInput == AudioInput::Obs;
    const auto* local = selected(m_microphone);
    update(m_microphone, "Audio source", config.hasLocalAudio() ? "microphone" : "microphone-muted",
        obs ? QStringLiteral("OBS") : local ? local->text() : text("Default microphone"));
    if (obs) {
        const auto description = text("Audio source") + QStringLiteral(": OBS");
        m_microphone->menuAction()->setToolTip(description); m_microphone->setAccessibleName(description);
    }
    m_rtlaButton->setIcon(controlIcon(palette(), config.rtlaEnabled ? "rtla-on" : "rtla-off", QStringLiteral("RTLA")));
    m_rtlaButton->setToolTip(text(config.rtlaEnabled ? "RTLA settings · enabled" : "RTLA settings · disabled"));
    m_rtlaButton->setAccessibleName(m_rtlaButton->toolTip());
    m_sound->setIcon(controlIcon(palette(), m_sound->isChecked() ? "microphone" : "microphone-muted", QStringLiteral("Mute")));
    m_sound->setToolTip(config.rtlaEnabled && !config.rtlaMuteWithMic
        ? text(obs ? "Mute OBS only" : "Mute microphone only") : QStringLiteral("Mute"));
    m_sound->setAccessibleName(m_sound->toolTip());
    m_menuBar->setFixedWidth(m_menuBar->sizeHint().width());
    setMinimumWidth(layout()->minimumSize().width());
}

void StreamPublishWindow::updatePreviewHeader(const StreamVideoSource& source) {
    const auto singleLine = source.name.simplified();
    const QString name = singleLine.isEmpty() ? text("Video source") : singleLine;
    if (m_previewSource->text() != name) { m_previewSource->setText(name); m_previewSource->setToolTip(name); }
    const bool live = m_engine->running();
    const auto ink = palette().color(QPalette::PlaceholderText);
    const auto dot = live ? QColor(53, 180, 111) : ink;
    m_liveBadge->setText(QStringLiteral("<span style='color:%1'>●</span>&nbsp; <span style='color:%2'>%3</span>")
        .arg(dot.name(), ink.name(), text(live ? "Live" : "Not live").toHtmlEscaped()));
}

void StreamPublishWindow::changeEvent(QEvent* event) {
    QWidget::changeEvent(event);
    if (event->type() != QEvent::PaletteChange || !m_stats) return;
    if (auto* menu = findChild<QMenu*>(QStringLiteral("streamExtraSettings"))) menu->menuAction()->setIcon(controlIcon(palette(), "settings"));
    if (auto* stats = findChild<QPushButton*>(QStringLiteral("streamStatistics"))) stats->setIcon(controlIcon(palette(), "statistics"));
    if (m_cameraTest) m_cameraTest->setIcon(controlIcon(palette(), "camera-test"));
    m_close->setIcon(controlIcon(palette(), "close"));
    updateMenuButtons();
}
