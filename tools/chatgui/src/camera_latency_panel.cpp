#include "camera_latency_panel.h"
#include "camera_latency_measure.h"
#include "camera_latency_presentation.h"
#include "stream_preview_widget.h"
#include "videoplayer_window.h"
#include "debug_config.h"
#include "../../../src/call/call_video_playout.h"
#include <QHBoxLayout>
#include <QLabel>
#include <QPainter>
#include <QPushButton>
#include <QRandomGenerator>
#include <QScreen>
#include <QStackedLayout>
#include <QTimer>
#include <QWindow>
#include <algorithm>
#include <cmath>

namespace {
using namespace CameraLatency;
Time nowUs() { return call_video_playout_now_us(); }
constexpr QColor Dark(0, 0, 0), Light(255, 255, 255), Surround(108, 108, 108);
class Target : public QWidget {
public:
    using QWidget::QWidget;
    void setLight(bool light) { if (light != m_light) { m_light = light; update(); } }
protected:
    void paintEvent(QPaintEvent*) override {
        QPainter p(this); p.fillRect(rect(), m_light ? Light : Dark);
    }
private:
    bool m_light = false;
};

/* Обе физические метки и служебный счётчик живут слева. Область камеры не является частью стенда. */
class Bench : public QWidget {
public:
    explicit Bench(QWidget* parent) : QWidget(parent) {
        setObjectName("cameraLatencyStimulus"); setAttribute(Qt::WA_OpaquePaintEvent);
        source = new Target(this);
        slot = new QWidget(this); stack = new QStackedLayout(slot); stack->setContentsMargins(0, 0, 0, 0);
        calibration = new Target(slot); feedback = new VideoRenderWidget(slot);
        feedback->setObjectName("cameraLatencyFeedback");
        stack->addWidget(calibration); stack->addWidget(feedback);
        samples[0].fill(Dark); samples[1].fill(Light);
    }

    void pattern(const Pattern& pattern) {
        source->setLight(pattern.leftLight);
        calibration->setLight(pattern.rightLight);
        stack->setCurrentWidget(pattern.driveFeedback ? static_cast<QWidget*>(feedback) : calibration);
    }
    void submit(bool light, quint16 id) { feedback->setPreviewFrame(samples[light], id); }
    VideoRenderWidget* feedback;
protected:
    void resizeEvent(QResizeEvent* event) override {
        QWidget::resizeEvent(event);
        // Оставляем серое поле вокруг каждой метки для замера локального фона.
        const int side = std::max(1, std::min(width() * 36 / 100, height() * 2 / 3));
        const int gap = std::max(12, side / 4);
        const int x = (width() - 2 * side - gap) / 2, y = (height() - side) / 2;
        source->setGeometry(x, y, side, side);
        slot->setGeometry(x + side + gap, y, side, side);
    }
    void paintEvent(QPaintEvent*) override {
        QPainter p(this); p.fillRect(rect(), Surround);
        for (auto* tile : {static_cast<QWidget*>(source), slot}) p.fillRect(tile->geometry().adjusted(-2, -2, 2, 2), Qt::black);
    }
private:
    Target *source, *calibration;
    QWidget* slot;
    QStackedLayout* stack;
    QImage samples[2]{QImage(2, 2, QImage::Format_RGB32), QImage(2, 2, QImage::Format_RGB32)};
};

QString reason(Failure failure) {
    switch (failure) {
    case Failure::LeftNotFound: return CameraLatencyPanel::tr("The camera cannot see the whole reference square. Aim it at the two squares on the left.");
    case Failure::RightNotFound: return CameraLatencyPanel::tr("The camera cannot see the feedback square. Enlarge the window or move the camera closer.");
    case Failure::Geometry: return CameraLatencyPanel::tr("The markers are too small, overlap or are too far apart vertically. Aim the camera straight at the window.");
    case Failure::Contrast: return CameraLatencyPanel::tr("One of the test squares has too little contrast against its frame. Adjust the angle or screen brightness.");
    case Failure::NoFeedback: return CameraLatencyPanel::tr("No reliable optical response within 800 ms. Check that the camera sees both squares on the left.");
    case Failure::NoFrames: return CameraLatencyPanel::tr("The camera stopped delivering frames.");
    case Failure::Moving: return CameraLatencyPanel::tr("The markers moved or lost contrast. Keep the camera and window still.");
    default: return {};
    }
}
}

struct CameraLatencyPanel::Impl {
    explicit Impl(CameraLatencyPanel& panel) : panel(panel), measure(QRandomGenerator::global()->generate()) {}
    CameraLatencyPanel& panel;
    CameraLatency::Measure measure;
    CameraLatencyPresentation display;
    Bench* bench = nullptr;
    StreamPreviewWidget* preview = nullptr;
    QWidget* footer = nullptr;
    QLabel *progress = nullptr, *rates = nullptr;
    QPushButton* retry = nullptr;
    QTimer tick, settle, previewRate;
    Time previewSince = 0;
    quint64 previewShown = 0;
    QMetaObject::Connection screenChanged;
    QImage latest;
    Time latestPts = -1, fpsSince = 0;
    quint64 generation = 0, priorDisplayed = 0, priorCoalesced = 0;
    int captureFrames = 0, paintedFrames = 0, cameraFps = 30;
    quint16 frameId = 0;
    bool enabled = false, measuringOutput = false, autoRetryUsed = false;
    double displayHz = 0;
    Report lastReport;
    Pattern lastPattern;

    double hz() const {
        const auto* handle = panel.window()->windowHandle();
        return handle && handle->screen() ? handle->screen()->refreshRate() : 0;
    }
    void resetFps(Time now) {
        fpsSince = now; captureFrames = paintedFrames = 0; priorDisplayed = priorCoalesced = 0;
    }
    void resetPreviewRate() {
        if (!previewRate.isActive()) return;
        previewRate.stop();
        emit panel.previewRateChanged(-1);
    }
    void stopDisplay() {
        display.stop();
        measuringOutput = false;
        bench->feedback->setCameraLatencyTagVisible(false);
    }
    void queueCalibration() {
        if (!enabled) return;
        stopDisplay(); measure.stop();
        bench->pattern({}); bench->feedback->clearFrame(); lastPattern = {};
        progress->setText(CameraLatencyPanel::tr("Aim the camera at the two squares on the left. Finding the markers…"));
        retry->hide();
        resetFps(nowUs()); settle.start(); displayHz = hz();
    }
    void beginCalibration() {
        if (!enabled || latest.isNull() || latestPts < 0) return;
        const auto refresh = displayHz > 0 ? qRound64(1000000.0 / displayHz) : Time(0);
        measure.start(latest.size(), 1000000 / std::max(1, cameraFps), refresh, nowUs());
        sync();
    }
    void sync() {
        const auto pattern = measure.pattern();
        const auto status = measure.report();
        if (pattern != lastPattern) { bench->pattern(pattern); lastPattern = pattern; }
        if (status.state == State::Measuring && !measuringOutput) {
            measuringOutput = true;
            resetFps(nowUs());
#ifdef Q_OS_WIN
            display.start(*bench->feedback);
            bench->feedback->setCameraLatencyTagVisible(display.read().status != CameraLatencyPresentation::Unavailable);
#endif
        } else if (status.state != State::Measuring && measuringOutput) {
            updateRates(nowUs(), true);
            stopDisplay();
        }
        if (status == lastReport) return;
        lastReport = status;
        switch (status.state) {
        case State::Finding:
            progress->setText(CameraLatencyPanel::tr("Aim the camera at the two squares on the left. Finding the markers…")); break;
        case State::Calibrating:
            progress->setText(CameraLatencyPanel::tr("Checking the brightness and response. Keep the camera still.")); break;
        case State::Measuring:
        case State::Finished: {
            QString summary = CameraLatencyPanel::tr("%1 accepted · %2 missed · %3/%4 transitions · Frame step %5 ms")
                .arg(status.accepted).arg(status.skipped).arg(status.attempts).arg(Transitions).arg(status.period / 1000.0, 0, 'f', 1);
            if (status.latest >= 0)
                summary.prepend(CameraLatencyPanel::tr("Last %1 ms · Median %2 ms · ").arg(qRound(status.latest / 1000.0)).arg(qRound(status.median / 1000.0)));
            if (status.p95 >= 0) summary += CameraLatencyPanel::tr(" · P95 %1 ms").arg(qRound(status.p95 / 1000.0));
            if (status.state == State::Finished && status.skipped) summary += CameraLatencyPanel::tr(" · Incomplete");
            progress->setText(summary);
            progress->setToolTip(status.latest < 0 ? QString() : CameraLatencyPanel::tr("Measured between the two squares on the left. The last transition is between %1 and %2 ms.")
                .arg(status.lower / 1000.0, 0, 'f', 1).arg(status.upper / 1000.0, 0, 'f', 1));
            retry->setVisible(status.state == State::Finished);
            break;
        }
        case State::Retry:
            progress->setText(reason(status.failure)); progress->setToolTip({}); retry->show();
            if (!autoRetryUsed && (status.failure == Failure::Moving || (status.failure == Failure::Contrast && status.accepted))) {
                autoRetryUsed = true;
                DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "camera latency restarting calibration after movement or contrast change");
                QTimer::singleShot(500, &panel, [this] {
                    if (enabled && measure.report().state == State::Retry) queueCalibration();
                });
            }
            break;
        default: break;
        }
    }

    void updateRates(Time now, bool final = false) {
        const auto elapsed = now - fpsSince;
        if (elapsed < (final ? 150000 : 1000000)) return;
        const double seconds = elapsed / 1000000.0;
        const auto snapshot = display.read();
        const auto displayed = snapshot.displayed >= priorDisplayed ? snapshot.displayed - priorDisplayed : 0;
        const auto missed = snapshot.coalesced >= priorCoalesced ? snapshot.coalesced - priorCoalesced : 0;
        const auto raw = CameraLatencyPanel::tr("Screen %1 Hz · Camera %2 FPS")
            .arg(displayHz, 0, 'f', 1).arg(captureFrames / seconds, 0, 'f', 1);
        QString output;
        if (snapshot.status == CameraLatencyPresentation::Ready && snapshot.lastTag)
            output = (missed ? CameraLatencyPanel::tr("Feedback on screen ≥%1 FPS") : CameraLatencyPanel::tr("Feedback on screen %1 FPS"))
                .arg(displayed / seconds, 0, 'f', 1);
        else if (measure.pattern().driveFeedback) output = CameraLatencyPanel::tr("Qt feedback paint %1 FPS").arg(paintedFrames / seconds, 0, 'f', 1);
        rates->setText(output.isEmpty() ? raw : raw + QStringLiteral(" · ") + output);
        if (measuringOutput)
            DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "camera latency rates screen_hz=%.1f camera_fps=%.1f feedback_qt_fps=%.1f presented=%llu coalesced=%llu",
                displayHz, captureFrames / seconds, paintedFrames / seconds, (unsigned long long)displayed, (unsigned long long)missed);
        priorDisplayed = snapshot.displayed; priorCoalesced = snapshot.coalesced;
        fpsSince = now; captureFrames = paintedFrames = 0;
    }
};

CameraLatencyPanel::CameraLatencyPanel(QWidget* parent) : QWidget(parent), d(std::make_unique<Impl>(*this)) {
    auto* layout = new QVBoxLayout(this); layout->setContentsMargins(0, 0, 0, 0);
    auto* images = new QHBoxLayout;
    d->bench = new Bench(this); d->bench->hide(); images->addWidget(d->bench, 1);
    d->preview = new StreamPreviewWidget(this, StreamPreviewWidget::Start::OnShow);
    d->preview->setMinimumHeight(160); d->preview->setObjectName("streamCameraPreview");
    d->previewRate.setInterval(1000);
    connect(&d->previewRate, &QTimer::timeout, this, [this] {
        const auto now = nowUs(), elapsed = now - d->previewSince;
        if (elapsed <= 0) return;
        const auto shown = d->preview->presentedFrames();
        const double fps = (shown - d->previewShown) * 1000000.0 / elapsed;
        d->previewSince = now; d->previewShown = shown;
        DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "local preview output fps=%.1f elapsed_us=%lld", fps, (long long)elapsed);
        emit previewRateChanged(fps);
    });
    images->addWidget(d->preview, 1); layout->addLayout(images, 1);

    d->footer = new QWidget(this); d->footer->hide();
    auto* info = new QHBoxLayout(d->footer); info->setContentsMargins(0, 0, 0, 0);
    auto* messages = new QVBoxLayout;
    d->progress = new QLabel(d->footer); d->progress->setWordWrap(true); d->progress->setObjectName("cameraLatencyResult");
    d->progress->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
    d->progress->setFixedHeight(d->progress->fontMetrics().lineSpacing() * 2 + 4);
    d->rates = new QLabel(d->footer); d->rates->setObjectName("cameraLatencyRates");
    messages->addWidget(d->progress); messages->addWidget(d->rates); info->addLayout(messages, 1);
    d->retry = new QPushButton(tr("Repeat test"), d->footer); d->retry->hide(); info->addWidget(d->retry);
    layout->addWidget(d->footer);
    connect(d->retry, &QPushButton::clicked, this, [this] { d->autoRetryUsed = false; d->queueCalibration(); });
    connect(d->bench->feedback, &VideoRenderWidget::taggedPreviewPainted, this, [this](quint16 id) {
        ++d->paintedFrames; d->display.notePainted(id);
    });
    d->settle.setSingleShot(true); d->settle.setInterval(250);
    connect(&d->settle, &QTimer::timeout, this, [this] { d->beginCalibration(); });
    d->tick.setInterval(10); d->tick.setTimerType(Qt::PreciseTimer);
    connect(&d->tick, &QTimer::timeout, this, [this] {
        const auto now = nowUs();
        if (d->displayHz != d->hz()) { d->queueCalibration(); return; }
        if (!d->settle.isActive()) { d->measure.tick(now); d->sync(); }
        const auto state = d->measure.report().state;
        if (state != State::Finished && state != State::Retry) d->updateRates(now);
    });
    window()->installEventFilter(this); d->bench->installEventFilter(this);
}
CameraLatencyPanel::~CameraLatencyPanel() {
    window()->removeEventFilter(this); d->bench->removeEventFilter(this);
}

bool CameraLatencyPanel::cameraReady() const { return d->latestPts >= 0 && !d->latest.isNull(); }
bool CameraLatencyPanel::testing() const { return d->enabled; }
void CameraLatencyPanel::setPreviewMirrored(bool mirrored) { d->preview->setMirrored(mirrored); }

bool CameraLatencyPanel::start(int selectedFps) {
    if (testing() || !isVisible() || !cameraReady()) return false;
    d->enabled = true; d->autoRetryUsed = false; d->cameraFps = selectedFps; d->bench->show(); d->footer->show();
    d->rates->clear(); d->progress->setToolTip({}); d->lastReport = {};
    if (auto* handle = window()->windowHandle())
        d->screenChanged = connect(handle, &QWindow::screenChanged, this, [this](QScreen*) { d->queueCalibration(); });
    d->queueCalibration(); d->tick.start();
    emit availabilityChanged();
    return true;
}
void CameraLatencyPanel::stop() {
    if (!testing()) return;
    d->enabled = false; QObject::disconnect(d->screenChanged);
    d->tick.stop(); d->settle.stop(); d->stopDisplay(); d->measure.stop();
    d->bench->hide(); d->footer->hide();
    DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "camera latency panel closed");
    emit availabilityChanged();
}

void CameraLatencyPanel::receive(const QImage& image, qint64 pts, quint64 generation) {
    const bool ready = cameraReady();
    const bool changed = d->generation != generation || d->latest.size() != image.size();
    d->latest = image; d->latestPts = image.isNull() ? -1 : pts; d->generation = generation;
    if (testing() && (!cameraReady() || changed)) stop();
    if (cameraReady() != ready) emit availabilityChanged();
    if (changed || image.isNull()) d->resetPreviewRate();
    if (!image.isNull() && isVisible() && !window()->isMinimized() && !d->previewRate.isActive()) {
        d->previewSince = nowUs(); d->previewShown = d->preview->presentedFrames();
        d->previewRate.start();
    }
    d->preview->submitFrame(image); // Обычное видео, без меток и подмен.
    if (!testing() || !cameraReady()) return;
    ++d->captureFrames;
    if (d->settle.isActive()) return;
    d->measure.frame(image, pts, nowUs()); d->sync();
    const auto pattern = d->measure.pattern();
    if (pattern.driveFeedback && d->measure.report().state != State::Finished) {
        if (!++d->frameId) ++d->frameId;
        d->bench->submit(pattern.rightLight, d->frameId);
    }
}

bool CameraLatencyPanel::eventFilter(QObject* object, QEvent* event) {
    if (object == window() && (event->type() == QEvent::Hide || (event->type() == QEvent::WindowStateChange && window()->isMinimized())))
        d->resetPreviewRate();
    if (testing()) {
        if (object == d->bench && event->type() == QEvent::Resize) d->queueCalibration();
        if (object == window()) {
            if (event->type() == QEvent::Hide || (event->type() == QEvent::WindowStateChange && window()->isMinimized())) stop();
            else if (event->type() == QEvent::Move || event->type() == QEvent::ScreenChangeInternal) d->queueCalibration();
        }
    }
    return QWidget::eventFilter(object, event);
}
