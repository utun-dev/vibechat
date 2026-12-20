#include <QCoreApplication>
#include "videoplayer_window.h"
#include "videoplayer_engine.h"
#include "camera_latency_tag.h"
#include "video_zoom_geometry.h"
#include "../../lib/debug_config.h"

#include "video_controls.h"
#include "video_preview.h"
#include "video_surface.h"
#include <QEasingCurve>
#include <QToolTip>
#include <QtWidgets/qdrawutil.h>
#include <QApplication>
#include <QFileDialog>
#include <QMessageBox>
#include <QSaveFile>
#include <QScreen>
#ifdef Q_OS_LINUX
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#endif
#ifdef Q_OS_WIN
#include <QRasterWindow>
#include "video_dxgi.h"
#endif
#include <QThreadPool>
#include <QPainter>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QWheelEvent>
#include <QCloseEvent>
#include <QResizeEvent>
#include <QWindow>
#include <algorithm>
#include <cmath>
#include <utility>

/* ─── VideoRenderWidget ─── */

VideoRenderWidget::VideoRenderWidget(QWidget* parent, bool zoomEnabled) : QWidget(parent), m_zoomEnabled(zoomEnabled) {
    setMouseTracking(true);
    setAttribute(Qt::WA_OpaquePaintEvent);
}

void VideoRenderWidget::setFrame(const QImage& img, bool notifyPaint, unsigned rotation) {
    applyFrame(img, notifyPaint, 0, rotation);
}

void VideoRenderWidget::setMirrored(bool mirrored) {
    if (m_mirrored == mirrored) return;
    m_mirrored = mirrored;
    DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "video view mirrored=%d widget=%p", mirrored, static_cast<void*>(this));
    update(); emit viewChanged();
}

QSize VideoRenderWidget::frameSize() const {
    if (!m_externalSize.isEmpty()) return m_externalSize;
    return m_rotation == 90 || m_rotation == 270 ? m_frame.size().transposed() : m_frame.size();
}

void VideoRenderWidget::setExternalFrameSize(QSize oriented) {
    const auto previous = frameSize();
    m_externalSize = oriented; m_frame = {}; m_notifyPaint = false; m_rotation = 0;
    if (previous != oriented) {
        resetZoom(); constrainView("external frame");
        emit viewChanged();
    }
}

void VideoRenderWidget::applyFrame(const QImage& img, bool notifyPaint, quint16 diagnosticId, unsigned rotation) {
    const auto previous = frameSize();
    m_diagnosticId = diagnosticId;
    m_frame = img; m_externalSize = {}; m_rotation = rotation;
    m_notifyPaint = notifyPaint;
    if (m_zoomEnabled && previous != frameSize()) {
        resetZoom(); constrainView("frame");
        DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "VideoView %p frame=%dx%d reset to fit scale=%.4f DPR=%.3f",
                    static_cast<void*>(this), img.width(), img.height(), frameScale(), devicePixelRatioF());
    }
    update();
}

bool VideoRenderWidget::requestFrameUpdate() {
    QWindow* target = isVisible() ? window()->windowHandle() : nullptr;
    if (target != m_frameWindow) {
        if (m_frameWindow) m_frameWindow->removeEventFilter(this);
        m_frameWindow = target; m_frameRequested = false;
        if (target) target->installEventFilter(this);
    }
    if (!target || !target->isExposed()) { m_frameRequested = false; return false; }
    if (!m_frameRequested) { m_frameRequested = true; target->requestUpdate(); }
    return true;
}

bool VideoRenderWidget::eventFilter(QObject* watched, QEvent* event) {
    if (watched == m_frameWindow && event->type() == QEvent::UpdateRequest && m_frameRequested) {
        m_frameRequested = false;
        if (!m_preview.isNull()) applyFrame(std::exchange(m_preview, QImage{}), false, std::exchange(m_pendingDiagnosticId, 0));
        emit frameUpdate();
    }
    return QWidget::eventFilter(watched, event);
}

void VideoRenderWidget::setPreviewFrame(const QImage& img, quint16 diagnosticId) {
    if (img.isNull()) { clearFrame(); return; }
    static const bool synchronized = [] {
        const QString platform = QGuiApplication::platformName();
        // В Windows QWidget получает DXGI update request с Qt 6.10.
#if defined(Q_OS_WIN) && QT_VERSION >= QT_VERSION_CHECK(6, 10, 0)
        if (platform == QStringLiteral("windows")) return true;
#endif
        return platform.startsWith(QStringLiteral("wayland")) || platform == QStringLiteral("cocoa");
    }();
    if (isVisible()) {
        if (!m_previewReport.isValid()) m_previewReport.start();
        const qint64 elapsed = m_previewReport.elapsed();
        if (elapsed >= 1000) {
            DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "desktop preview input_fps=%.1f paint_fps=%.1f window=%s frame_sync=%d interval_ms=%lld",
                m_previewReceived * 1000.0 / elapsed, m_previewPainted * 1000.0 / elapsed,
                qPrintable(window()->objectName()), synchronized && m_frameWindow && m_frameWindow->isExposed(), (long long)elapsed);
            m_previewReport.restart(); m_previewReceived = m_previewPainted = 0;
        }
        ++m_previewReceived;
    }
    m_preview = img; m_pendingDiagnosticId = diagnosticId;
    if (!synchronized || !requestFrameUpdate())
        applyFrame(std::exchange(m_preview, QImage{}), false, std::exchange(m_pendingDiagnosticId, 0));
}

QRect VideoRenderWidget::cameraLatencyTagRect() const { return CameraLatency::tagRect(size()); }

void VideoRenderWidget::setCameraLatencyTagVisible(bool visible) {
    if (m_cameraLatencyTagVisible == visible) return;
    m_cameraLatencyTagVisible = visible;
    update(cameraLatencyTagRect());
}

void VideoRenderWidget::clearFrame() {
    resetZoom(); setViewCursor(Qt::ArrowCursor);
    m_frame = {}; m_externalSize = {}; m_rotation = 0; m_preview = {};
    m_previewReport.invalidate(); m_previewReceived = m_previewPainted = 0; m_previewPaintedKey = 0;
    m_pendingDiagnosticId = m_diagnosticId = m_paintedDiagnosticId = 0;
    update();
}

void VideoRenderWidget::setIdleCursorHidden(bool hidden) {
    if (m_idleCursorHidden == hidden) return;
    m_idleCursorHidden = hidden;
    if (hidden) setCursor(Qt::BlankCursor);
    else setViewCursor(m_viewCursor);
}

void VideoRenderWidget::setViewCursor(Qt::CursorShape shape) {
    m_viewCursor = shape;
    if (m_idleCursorHidden) return;
    if (shape == Qt::ArrowCursor) unsetCursor();
    else setCursor(shape);
}

void VideoRenderWidget::resetZoom() {
    finishDrag(); m_scale = m_windowedScale = 0; m_offset = m_windowedOffset = {}; m_keepRestoredZoom = false;
}

void VideoRenderWidget::setUpscaleToFit(bool enabled) {
    if (!m_zoomEnabled || m_upscaleToFit == enabled) return;
    finishDrag();
    if (enabled) {
        m_windowedScale = m_scale; m_windowedOffset = m_offset; m_scale = 0; m_offset = {};
    } else {
        m_scale = m_windowedScale; m_offset = m_windowedOffset;
    }
    m_upscaleToFit = enabled; m_keepRestoredZoom = !enabled;
    constrainView(enabled ? "upscale to fit" : "restore windowed view");
    const auto frame = frameSize(), area = physicalViewportSize();
    DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "VideoView %p upscale_to_fit=%d viewport=%dx%d frame=%dx%d physical_scale=%.4f",
                static_cast<void*>(this), enabled, area.width(), area.height(), frame.width(), frame.height(), frameScale() * devicePixelRatioF());
    if (m_externalSize.isEmpty()) update();
    emit viewChanged();
}

QSize VideoRenderWidget::physicalViewportSize() const {
    const qreal dpr = devicePixelRatioF();
    return {qRound(width() * dpr), qRound(height() * dpr)};
}

qreal VideoRenderWidget::frameScale() const {
    const auto frame = frameSize(), area = physicalViewportSize();
    return video_zoom::limits(area.width(), area.height(), frame.width(), frame.height(), m_upscaleToFit).scale(m_scale) / devicePixelRatioF();
}

QPointF VideoRenderWidget::pan() const {
    const auto frame = frameSize(), area = physicalViewportSize();
    const double scale = frameScale() * devicePixelRatioF();
    if (scale <= 0) return {};
    return {video_zoom::axis(area.width(), frame.width(), scale, m_offset.x()).pan,
        video_zoom::axis(area.height(), frame.height(), scale, m_offset.y()).pan};
}

/* Как в Android VideoZoomState: сдвиг ограничен половиной выступающей части каждой оси. */
void VideoRenderWidget::constrainView(const char* reason) {
    const qreal scale = frameScale() * devicePixelRatioF();
    if (scale <= 0) { finishDrag(); setViewCursor(Qt::ArrowCursor); return; }
    const auto frame = frameSize(), area = physicalViewportSize();
    const auto x = video_zoom::axis(area.width(), frame.width(), scale, m_offset.x());
    const auto y = video_zoom::axis(area.height(), frame.height(), scale, m_offset.y());
    if (!m_keepRestoredZoom) {
        if (m_scale > 0) m_scale = scale;
        m_offset = {x.pan, y.pan};
    }
    if (x.limit > 0 || y.limit > 0) setViewCursor(m_panning ? Qt::ClosedHandCursor : Qt::OpenHandCursor);
    else { finishDrag(); setViewCursor(Qt::ArrowCursor); }
    DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "VideoView %p %s viewport=%dx%d frame=%dx%d DPR=%.3f scale=%.4f offset=(%.2f,%.2f) limit=(%.2f,%.2f)",
                static_cast<void*>(this), reason, area.width(), area.height(), frame.width(), frame.height(), devicePixelRatioF(), scale,
                x.pan, y.pan, x.limit, y.limit);
}

void VideoRenderWidget::finishDrag() {
    if (!m_panning) return;
    m_panning = false; setViewCursor(Qt::OpenHandCursor);
    DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "VideoView %p drag end offset=(%.2f,%.2f)",
                static_cast<void*>(this), m_offset.x(), m_offset.y());
}

/* Захват мыши принадлежит QWidget; отмена жеста нужна и при потере окна/захвата. */
bool VideoRenderWidget::event(QEvent* event) {
    bool handled = QWidget::event(event);
    if (event->type() == QEvent::Hide || event->type() == QEvent::ParentChange) {
        if (m_frameWindow) m_frameWindow->removeEventFilter(this);
        m_frameWindow.clear(); m_frameRequested = false;
        if (!m_preview.isNull()) applyFrame(std::exchange(m_preview, QImage{}), false, std::exchange(m_pendingDiagnosticId, 0));
        m_previewReport.invalidate(); m_previewReceived = m_previewPainted = 0;
    }
    if (!m_zoomEnabled) return handled;
    if (event->type() == QEvent::UngrabMouse || event->type() == QEvent::WindowDeactivate || event->type() == QEvent::Hide)
        finishDrag();
    if (event->type() == QEvent::ScreenChangeInternal
#if QT_VERSION >= QT_VERSION_CHECK(6, 6, 0)
        || event->type() == QEvent::DevicePixelRatioChange
#endif
    ) {
        constrainView("screen"); update();
        DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "VideoView %p screen changed DPR=%.3f scale=%.4f",
                    static_cast<void*>(this), devicePixelRatioF(), frameScale());
    }
    return handled;
}

void VideoRenderWidget::resizeEvent(QResizeEvent* event) {
    QWidget::resizeEvent(event);
    if (!m_zoomEnabled) return;
    constrainView("resize");
    DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "VideoView %p resize=%dx%d scale=%.4f offset=(%.2f,%.2f)",
                static_cast<void*>(this), width(), height(), frameScale(), m_offset.x(), m_offset.y());
}

/* Сохраняем пиксель под курсором; clamp может сдвинуть якорь только возле границ кадра. */
void VideoRenderWidget::wheelEvent(QWheelEvent* event) {
    if (!m_zoomEnabled) { QWidget::wheelEvent(event); return; }
    const auto frame = frameSize(), area = physicalViewportSize();
    const auto range = video_zoom::limits(area.width(), area.height(), frame.width(), frame.height(), m_upscaleToFit);
    const qreal previous = range.scale(m_scale);
    if (previous <= 0) { event->accept(); return; }
    const int angle = event->angleDelta().y(), delta = angle ? angle : event->pixelDelta().y();
    if (!delta) { event->ignore(); return; }
#if QT_VERSION >= QT_VERSION_CHECK(5, 14, 0)
    QPointF position = event->position();
#else
    QPointF position = event->posF();
#endif
    qreal steps = std::clamp(delta / qreal(120), qreal(-100), qreal(100));
    const qreal requested = previous * std::pow(1.15, steps);
    const qreal next = video_zoom::wheelScale(range, previous, requested, angle != 0);
    if (next == previous) { event->accept(); return; }
    const qreal dpr = devicePixelRatioF();
    const QPointF relative = position * dpr - QPointF(area.width() / 2.0, area.height() / 2.0);
    m_offset = pan() + relative * (1 / next - 1 / previous);
    m_keepRestoredZoom = false;
    m_scale = video_zoom::sameScale(next, range.minimum) ? 0 : next;
    constrainView("zoom"); if (m_externalSize.isEmpty()) update(); emit viewChanged(); event->accept();
    DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "VideoView %p zoom delta=%d physical=%.4f->%.4f requested=%.4f match=%s anchor=(%.1f,%.1f) offset=(%.2f,%.2f)",
                static_cast<void*>(this), delta, previous, next, requested, video_zoom::sameScale(next, range.widthMatch) ? "width"
                    : video_zoom::sameScale(next, range.heightMatch) ? "height" : "-", position.x(), position.y(),
                m_offset.x(), m_offset.y());
}

void VideoRenderWidget::mousePressEvent(QMouseEvent* event) {
    const qreal scale = frameScale() * devicePixelRatioF();
    const auto frame = frameSize(), area = physicalViewportSize();
    const bool canPan = scale > 0 && (video_zoom::axis(area.width(), frame.width(), scale, 0).limit > 0 ||
        video_zoom::axis(area.height(), frame.height(), scale, 0).limit > 0);
    if (!m_zoomEnabled || event->button() != Qt::LeftButton || !canPan) {
        QWidget::mousePressEvent(event); return;
    }
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
    m_lastMouse = event->position();
#else
    m_lastMouse = event->localPos();
#endif
    m_offset = pan(); m_scale = scale; m_keepRestoredZoom = false;
    m_panning = true; setViewCursor(Qt::ClosedHandCursor); event->accept();
    DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "VideoView %p drag begin scale=%.4f offset=(%.2f,%.2f)",
                static_cast<void*>(this), frameScale(), m_offset.x(), m_offset.y());
}

void VideoRenderWidget::mouseMoveEvent(QMouseEvent* event) {
    if (!m_panning) { QWidget::mouseMoveEvent(event); return; }
    if (!(event->buttons() & Qt::LeftButton)) { finishDrag(); event->accept(); return; }
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
    QPointF position = event->position();
#else
    QPointF position = event->localPos();
#endif
    m_offset += (position - m_lastMouse) / frameScale(); m_lastMouse = position;
    constrainView("drag"); if (m_externalSize.isEmpty()) update(); emit viewChanged(); event->accept();
}

void VideoRenderWidget::mouseReleaseEvent(QMouseEvent* event) {
    if (!m_zoomEnabled || event->button() != Qt::LeftButton || !m_panning) { QWidget::mouseReleaseEvent(event); return; }
    finishDrag(); event->accept();
}

void VideoRenderWidget::paintEvent(QPaintEvent*) {
    QPainter p(this);
    p.fillRect(rect(), Qt::black);
    if (m_frame.isNull()) return;
    if (m_previewReport.isValid() && m_previewPaintedKey != m_frame.cacheKey()) {
        m_previewPaintedKey = m_frame.cacheKey(); ++m_previewPainted; ++m_paintedPreviews;
    }

    if (m_zoomEnabled) {
        const qreal scale = frameScale(), dpr = devicePixelRatioF(), physical = scale * dpr;
        const auto frame = frameSize(), area = physicalViewportSize();
        const auto x = video_zoom::axis(area.width(), frame.width(), physical, m_offset.x());
        const auto y = video_zoom::axis(area.height(), frame.height(), physical, m_offset.y());
        const QSizeF scaled(x.size / dpr, y.size / dpr);
        const QPointF origin(x.origin / dpr, y.origin / dpr);
        p.setRenderHint(QPainter::SmoothPixmapTransform, !video_zoom::sameScale(physical, 1));
        if (m_mirrored) { p.translate(2 * origin.x() + scaled.width(), 0); p.scale(-1, 1); }
        if (m_rotation) {
            p.translate(origin + QPointF(scaled.width() / 2, scaled.height() / 2)); p.rotate(m_rotation); p.scale(scale, scale);
            p.drawImage(QPointF(-m_frame.width() / 2.0, -m_frame.height() / 2.0), m_frame);
        } else p.drawImage(QRectF(origin, scaled), m_frame, QRectF(m_frame.rect()));
        if (std::exchange(m_notifyPaint, false)) { p.end(); emit framePainted(); }
        return;
    }
    QSize sz = m_frame.size();
    sz.scale(size(), Qt::KeepAspectRatio);
    const QRect dst((width() - sz.width()) / 2, (height() - sz.height()) / 2, sz.width(), sz.height());
    if (m_mirrored) { p.save(); p.translate(2 * dst.x() + dst.width(), 0); p.scale(-1, 1); }
    p.drawImage(dst, m_frame);
    if (m_mirrored) p.restore(); // Диагностическая метка не является частью картинки.
    const auto id = m_diagnosticId;
    const QRect tag = cameraLatencyTagRect();
    if (id && m_cameraLatencyTagVisible && rect().contains(tag)) {
        for (int i = 0; i < CameraLatency::TagCells; ++i) {
            const QRect cell(tag.x() + i * CameraLatency::TagCellWidth, tag.y(), CameraLatency::TagCellWidth, tag.height());
            p.fillRect(cell, CameraLatency::tagBit(id, i) ? Qt::white : Qt::black);
        }
    }
    const bool notify = std::exchange(m_notifyPaint, false);
    const bool tagged = id && m_paintedDiagnosticId != id;
    if (tagged) m_paintedDiagnosticId = id;
    if (tagged || notify) p.end();
    if (tagged) emit taggedPreviewPainted(id);
    if (notify) emit framePainted();
}

/* ─── VideoPlayerWindow ─── */

static QPoint mouseGlobalPos(const QMouseEvent* e) {
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
    return e->globalPosition().toPoint();
#else
    return e->globalPos();
#endif
}

// Тень рисуем один раз. При движении растягиваются только прямые участки между углами.
static QPixmap videoShadow() {
    QPixmap shadow(256, 256);
    shadow.fill(Qt::transparent);
    QPainter p(&shadow);
    p.setRenderHint(QPainter::Antialiasing);
    p.setPen(Qt::NoPen);
    p.setBrush(QColor(0, 5, 16, 9));
    const QRectF frame(64, 48, 128, 128);
    for (int i = 0; i < 24; ++i) {
        const auto spread = i * i / 10.;
        p.drawRoundedRect(frame.adjusted(-spread, -spread, spread, spread).translated(0, 3 + i), 19 + spread, 19 + spread);
    }
    return shadow;
}

#ifdef Q_OS_WIN
// DWM меняет прозрачность одноцветного дочернего окна без копирования всего чата на каждом кадре.
class ChatDimmer final : public QRasterWindow {
public:
    explicit ChatDimmer(QWindow* host) : QRasterWindow(host) {
        setFlags(Qt::FramelessWindowHint | Qt::WindowDoesNotAcceptFocus | Qt::WindowTransparentForInput);
    }
    void paintEvent(QPaintEvent*) override {
        QPainter p(this);
        p.fillRect(QRect(QPoint(), size()), QColor(4, 9, 19));
    }
};
#endif

// Подложка перекрывает только чат. При движении используем прозрачность DWM или снимок чата.
// В покое под тенью плеера снова видно живое окно.
class VideoShade final : public QWidget {
public:
    explicit VideoShade(QWidget* host) : QWidget(host), m_shadow(videoShadow()) {
        setObjectName("videoShade");
        setGeometry(host->rect());
        host->installEventFilter(this);
    }

#ifdef Q_OS_WIN
    ~VideoShade() override { delete m_dimmer.data(); }
#endif
    qreal maxPaintMs = 0;
    void capture(const VideoOrigin& source, QRect anchor) {
        maxPaintMs = 0;
#ifdef Q_OS_WIN
        auto* host = parentWidget()->windowHandle();
        if (m_dimmer) return;
        if (host && QApplication::platformName() == "windows" && anchor.isValid() && source && source->viewport) {
            m_viewport = source->viewport;
            m_card = anchor.translated(-m_viewport->mapToGlobal(QPoint()));
            m_dimmer = new ChatDimmer(host);
            m_dimmer->setGeometry(parentWidget()->rect());
            m_dimmer->setOpacity(m_dim);
            m_dimmer->show();
            hide();
            DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "VideoWindow: native dimmer %dx%d", host->width(), host->height());
            return;
        }
#endif
        if (!m_background.isNull() || !parentWidget()->isVisible()) return;
        hide();
        m_background = parentWidget()->grab();
        if (m_background.isNull()) {
            DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "VideoWindow: no chat snapshot, painting live background");
            return;
        }
        const auto offset = parentWidget()->mapToGlobal(QPoint());
        m_card = anchor.translated(-offset);
        if (source && source->viewport && m_card.isValid()) {
            const QRect viewport(source->viewport->mapToGlobal(QPoint()) - offset, source->viewport->size());
            const auto visible = m_card.intersected(viewport).intersected(rect());
            // Рамка и подпись появляются последовательно. Готовим их до первого тика, включая растеризацию шрифтов.
            if (!visible.isEmpty()) {
                const auto scale = m_background.devicePixelRatio();
                const auto pixels = QRectF(visible.topLeft() * scale, visible.size() * scale).toAlignedRect();
                m_mountAt = pixels.topLeft() / scale;
                auto mount = [&](QPixmap& target, QPoint offset, qreal progress) {
                    QPainter p(&target);
                    p.translate(-offset);
                    p.setRenderHint(QPainter::Antialiasing);
                    p.setClipRect(visible);
                    QPainterPath clip;
                    clip.addRoundedRect(m_card, 11, 11);
                    p.setClipPath(clip, Qt::IntersectClip);
                    VideoPreview::mount(p, m_card, source->viewport->palette(), progress);
                };
                m_border = m_background.copy(pixels);
                m_caption = m_background.copy(pixels);
                mount(m_background, {}, 0);
                mount(m_border, m_mountAt, .27);
                mount(m_caption, m_mountAt, 1);
            }
        }
        setAttribute(Qt::WA_OpaquePaintEvent);
        DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "VideoWindow: chat snapshot %dx%d card=%d", m_background.width(), m_background.height(), m_card.isValid());
    }

    void release() {
#ifdef Q_OS_WIN
        if (m_dimmer) {
            delete m_dimmer.data();
            setVisible(m_dim > 0);
        }
#endif
        if (m_background.isNull()) return;
        m_background = {};
        m_border = m_caption = {};
        setAttribute(Qt::WA_OpaquePaintEvent, false);
        update();
    }

    void apply(qreal dim, QRect frame, qreal progress) {
        frame.translate(-mapToGlobal(QPoint()));
        if (m_dim == dim && m_frame == frame && m_progress == progress && isHidden() == (dim <= 0)) return;
        m_dim = dim; m_frame = frame; m_progress = progress;
#ifdef Q_OS_WIN
        if (m_dimmer) {
            m_dimmer->setOpacity(dim);
            if (m_viewport) m_viewport->update(m_card);
            return;
        }
#endif
        setVisible(dim > 0);
        if (isVisible()) update();
    }
protected:
    bool eventFilter(QObject* obj, QEvent* e) override {
        if (obj == parentWidget() && e->type() == QEvent::Resize) {
            release();
            setGeometry(parentWidget()->rect());
        }
        return false;
    }
    void paintEvent(QPaintEvent*) override {
        QElapsedTimer timer;
        timer.start();
        QPainter p(this);
        qint64 background = 0;
        if (!m_background.isNull()) {
            p.drawPixmap(0, 0, m_background);
            background = timer.nsecsElapsed();
            if (!m_border.isNull()) {
                p.setOpacity(VideoPreview::smooth(0, .27, m_progress));
                p.drawPixmap(m_mountAt, m_border);
                p.setOpacity(VideoPreview::smooth(.3, .84, m_progress));
                p.drawPixmap(m_mountAt, m_caption);
                p.setOpacity(1);
            }
        }
        const auto card = timer.nsecsElapsed();
        p.fillRect(rect(), QColor(4, 9, 19, qRound(255 * m_dim)));
        const auto dim = timer.nsecsElapsed();
        p.setOpacity(m_dim);
        p.setClipRegion(QRegion(rect()).subtracted(m_frame.adjusted(20, 20, -20, -20)));
        qDrawBorderPixmap(&p, m_frame.adjusted(-64, -48, 64, 80), QMargins(88, 72, 88, 104), m_shadow);
        const auto end = timer.nsecsElapsed();
        if (end > 16000000 && end / 1e6 > maxPaintMs)
            DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "VideoWindow: slow shade %dx%d ms: background=%.2f card=%.2f dim=%.2f shadow=%.2f",
                        width(), height(), background / 1e6, (card - background) / 1e6, (dim - card) / 1e6, (end - dim) / 1e6);
        maxPaintMs = qMax(maxPaintMs, end / 1e6);
    }
private:
#ifdef Q_OS_WIN
    QPointer<ChatDimmer> m_dimmer; // Дочернее окно чата. При уничтожении native host указатель обнулится.
    QPointer<QWidget> m_viewport; // В чате при движении меняется только исходная карточка.
#endif
    QPixmap m_background, m_shadow, m_border, m_caption;
    QPoint m_mountAt;
    QRect m_frame, m_card;
    qreal m_dim = 0, m_progress = 0;
};

// KWin может выставить старый буфер уже в новых координатах окна. Когда карточка выходит за его
// границы, проецируем переход на неподвижный слой без рамки, фокуса и собственного эффекта появления.
class VideoPlayerWindow::MotionLayer final : public QWidget {
public:
    MotionLayer(VideoPlayerWindow* player, const QRect& bounds)
        : QWidget(player, Qt::Tool | Qt::FramelessWindowHint | Qt::BypassWindowManagerHint |
                          Qt::WindowDoesNotAcceptFocus | Qt::WindowTransparentForInput), m_player(player) {
        setObjectName("videoMotionLayer");
        setAttribute(Qt::WA_TranslucentBackground);
        setAttribute(Qt::WA_ShowWithoutActivating);
        setGeometry(bounds);
#ifdef Q_OS_WIN
        if (player->m_dxgi && !qEnvironmentVariableIsSet("VIBECHAT_VIDEO_RASTER_LAYER")) {
            // winId() до создания окна заставляет Qt создать HWND и для соседней панели. Он перекрывает DXGI.
            create();
            composition = player->m_dxgi->attachLayer(this);
            DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "VideoWindow: native layer=%d panel=%d hwnd=%d",
                        testAttribute(Qt::WA_NativeWindow), player->m_controls->testAttribute(Qt::WA_NativeWindow),
                        bool(player->m_controls->internalWinId()));
        }
#endif
        // Резервный OpenGL на Windows не поддерживает прозрачность этого окна.
        if (player->m_gpu && !player->m_opaqueWindow) {
            gpu = createVideoSurface(this, [this](QPainter& p) { m_player->drawSurface(p, geometry().topLeft()); }, [this] {
                if (m_player->m_layer == this) m_player->framePresented();
            });
            if (gpu) gpu->setGeometry(rect());
        }
    }

    QWidget* gpu = nullptr;
    bool composition = false;

protected:
    void paintEvent(QPaintEvent*) override {
        if (gpu || m_player->m_layer != this) return;
#ifdef Q_OS_WIN
        if (composition) {
            if (present()) {
                if (m_player->m_held) m_player->framePresented();
                return;
            }
            DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "VideoWindow: DirectComposition failed, returning to raster");
            composition = false;
            if (m_player->m_dxgi) m_player->m_dxgi->releaseLayer();
            m_player->m_controls->setSurface(nullptr);
            update();
        }
#endif
        QPainter p(this);
        m_player->drawFrame(p, geometry().topLeft());
        if (m_player->m_layer == this && m_player->m_held) m_player->framePresented();
    }
private:
    VideoPlayerWindow* const m_player;
#ifdef Q_OS_WIN
    QImage m_panel; // Неизменный размер слоя. Загружаем только переместившиеся элементы панели.
    QRegion m_previous;

    bool present() {
        auto& w = *m_player;
        if (!w.m_dxgi) return false;
        const auto start = w.m_clock.nsecsElapsed();
        const auto scale = devicePixelRatioF();
        const auto box = w.m_pose.bounds.translated(-geometry().topLeft());
        const auto target = w.pictureRect(box);
        const auto picture = w.m_engine->picture();
        const auto poster = w.blendSource();
        const auto blend = picture.isNull() ? 0. : w.m_blend * VideoPreview::smooth(.10, .93, w.m_pose.open);
        const VideoTransition transition{box, poster, w.m_pose.radius, w.m_pose.edge, w.m_pose.opacity, blend};
        if (m_panel.size() != size() * scale || m_panel.devicePixelRatio() != scale) {
            m_panel = QImage(size() * scale, QImage::Format_ARGB32_Premultiplied);
            if (m_panel.isNull()) {
                DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "VideoWindow: transition panel allocation failed %dx%d", width(), height());
                return false;
            }
            m_panel.setDevicePixelRatio(scale);
            m_previous = {};
        }
        const auto badges = box.intersected(target);
        auto* panel = w.m_controls;
        QRegion active;
        if (w.m_alpha > 0) active = panel->panelRegion().translated(panel->pos());
        if (w.m_source && w.m_pose.open < .66) {
            active += QRect(badges.center().toPoint() - QPoint(36, 36), QSize(72, 72));
            active += QRect(badges.bottomRight().toPoint() - QPoint(148, 40), QSize(148, 40));
        }
        active &= rect();
        const auto dirty = m_previous + active;
        m_previous = active;
        if (!dirty.isEmpty()) {
            QPainter p(&m_panel);
            p.setClipRegion(dirty);
            p.setCompositionMode(QPainter::CompositionMode_Source);
            p.fillRect(dirty.boundingRect(), Qt::transparent);
            p.setCompositionMode(QPainter::CompositionMode_SourceOver);
            if (w.m_source && w.m_from.opacity == 1 && w.m_to.opacity == 1) {
                p.setRenderHint(QPainter::Antialiasing);
                p.setOpacity(w.m_source->badgeOpacity);
                VideoPreview::badges(p, badges, w.m_source->duration, w.m_pose.open, w.m_mode != Chat || w.m_to.bounds.contains(QCursor::pos()));
            }
            if (w.m_alpha > 0) {
                p.translate(panel->pos());
                panel->drawPanel(p, panel->rect());
            }
        }
        QRegion pixels;
        for (const auto& r : dirty) pixels += QRectF(r.topLeft() * scale, r.size() * scale).toAlignedRect().intersected(m_panel.rect());
        const bool ok = w.m_dxgi->present(this, picture, target, w.m_engine->videoRotation(), m_panel, pixels,
                                          w.m_clock.nsecsElapsed() - start, &transition);
        w.m_timing.draw = qMax(w.m_timing.draw, (w.m_clock.nsecsElapsed() - start) / 1e6);
        return ok;
    }
#endif
};

VideoPlayerWindow::MotionLayer* VideoPlayerWindow::detachLayer() {
    if (!m_layer) return nullptr;
#ifdef Q_OS_WIN
    if (m_dxgi && m_layer->composition && m_held != m_layer) m_dxgi->releaseLayer();
#endif
    m_controls->setParent(this);
    m_controls->setSurface(directOutput() ? this : m_gpu);
    m_awaitSwap = false;
    return std::exchange(m_layer, nullptr);
}

// Перенос панели инвалидирует родителя. Оставляем его последний буфер у композитора, пока
// другая поверхность не нарисует тот же кадр. Момент show()/repaint() этого не гарантирует.
void VideoPlayerWindow::holdFrame(QWidget* previous) {
    m_held = previous;
    m_presentedAt = -1;
    previous->setUpdatesEnabled(false);
    DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "VideoWindow: holding last %s frame", previous == this ? "player" : "layer");
}

void VideoPlayerWindow::framePresented() {
    if (m_held) {
        if (m_presentedAt < 0) {
            m_presentedAt = m_clock.nsecsElapsed() / 1e6;
            if (m_mode == Chat) m_motionStart = m_presentedAt;
            DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "VideoWindow: first %s frame presented, waiting for refresh", m_layer ? "layer" : "player");
            requestFrame();
        }
    } else if (std::exchange(m_awaitSwap, false)) syncFrame();
}

void VideoPlayerWindow::coverPlayer() {
    // Обнуление opacity переводит GL-окно Windows в layered и после возврата может оставить чёрный кадр.
    // Непустая маска за пределами окна скрывает пиксели до восстановления формы в idleGeometry().
    if (m_gpu || directOutput()) setMask(QRegion(-1, -1, 1, 1));
    else setWindowOpacity(0);
    DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "VideoWindow: covered player via %s", (m_gpu || directOutput()) ? "mask" : "opacity");
}

void VideoPlayerWindow::releaseFrame() {
    auto* previous = std::exchange(m_held, nullptr);
    if (!previous) return;
    DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "VideoWindow: releasing %s frame overlap=%.1fms", previous == this ? "player" : "layer",
                m_presentedAt < 0 ? 0. : m_clock.nsecsElapsed() / 1e6 - m_presentedAt);
    if (previous == this) {
        if (m_opaqueWindow && m_layer) coverPlayer();
        setUpdatesEnabled(true);
        if (m_gpu) m_gpu->update();
    } else {
        previous->hide();
#ifdef Q_OS_WIN
        if (m_dxgi) m_dxgi->releaseLayer();
#endif
        previous->deleteLater();
    }
}

VideoPlayerWindow::VideoPlayerWindow(QWidget* parent) : QWidget(parent, Qt::Window | Qt::FramelessWindowHint) {
    setWindowTitle(QCoreApplication::translate("ChatGui", "Video"));
    m_opaqueWindow = QApplication::platformName() == "windows";
#ifdef Q_OS_LINUX
    if (QApplication::platformName() == "xcb" || QApplication::platformName().startsWith("wayland")) {
        auto query = QDBusMessage::createMethodCall("org.kde.KWin", "/Effects", "org.kde.kwin.Effects", "isEffectLoaded");
        query.setAutoStartService(false);
        query << QStringLiteral("fullscreen");
        auto* watcher = new QDBusPendingCallWatcher(QDBusConnection::sessionBus().asyncCall(query, 1000), this);
        connect(watcher, &QDBusPendingCallWatcher::finished, this, [this, watcher] {
            QDBusPendingReply<bool> reply = *watcher;
            watcher->deleteLater();
            if (reply.isError() && reply.error().type() != QDBusError::ServiceUnknown) {
                DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "VideoWindow: KWin fullscreen query failed: %s", qPrintable(reply.error().message()));
            }
            m_kwinFullscreen = !reply.isError() && reply.value();
            DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "VideoWindow: fullscreen animation owner=%s", m_kwinFullscreen ? "KWin" : "player");
        });
    }
#endif
    if (!m_opaqueWindow) setAttribute(Qt::WA_TranslucentBackground);
    setFocusPolicy(Qt::StrongFocus);
    setMinimumSize(320, 180);
    setMouseTracking(true);
    m_clock.start();
    m_engine = new VideoPlayerEngine(this);
    m_engine->setCacheLimitMb(0);
    connect(m_engine, &VideoPlayerEngine::motionEnabledChanged, this, &VideoPlayerWindow::motionEnabledChanged);
    connect(m_engine, &VideoPlayerEngine::compressorChanged, this, &VideoPlayerWindow::compressorChanged);
    connect(m_engine, &VideoPlayerEngine::cacheLimitChanged, this, &VideoPlayerWindow::cacheLimitChanged);
#ifdef Q_OS_WIN
    m_dxgi = VideoDxgi::create();
    if (m_dxgi) m_engine->setVideoDevice(m_dxgi->device());
#endif
    if (!directOutput()) m_gpu = createVideoSurface(this, [this](QPainter& p) {
        if (!m_layer) drawSurface(p, geometry().topLeft());
    }, [this] {
        if (!m_layer) framePresented();
    });
    m_controls = new VideoControls(m_engine, this);
    m_controls->hide();
    if (directOutput()) m_controls->setSurface(this);
    if (m_gpu) {
        if (m_opaqueWindow) m_gpu->setAttribute(Qt::WA_OpaquePaintEvent);
        m_gpu->raise();
        m_controls->setSurface(m_gpu);
    }
    connect(m_controls, &VideoControls::reservedHeightChanged, this, [this] {
        m_underlayKey = 0;
        if (m_transition) return;
        updateFrame();
        showControls();
    });
    connect(m_controls, &VideoControls::panelChanged, this, &VideoPlayerWindow::updateFrame);
    connect(m_controls, &VideoControls::scrubFrameChanged, this, &VideoPlayerWindow::updateFrame);
    connect(m_controls, &VideoControls::activity, this, &VideoPlayerWindow::showControls);
    connect(m_controls, &VideoControls::closeRequested, this, &VideoPlayerWindow::requestClose);
    connect(m_controls, &VideoControls::miniRequested, this, &VideoPlayerWindow::toggleMini);
    connect(m_controls, &VideoControls::fullscreenRequested, this, &VideoPlayerWindow::toggleFullscreen);
    connect(m_controls, &VideoControls::saveRequested, this, &VideoPlayerWindow::saveVideo);
    connect(m_engine, &VideoPlayerEngine::opened, this, &VideoPlayerWindow::onEngineOpened);
    connect(m_engine, &VideoPlayerEngine::bookmarkFrameChanging, this, [this] {
        if (m_transition || !isVisible()) return;
        const int angle = m_engine->videoRotation();
        m_bookmarkFrame = m_engine->currentFrame();
        if (angle) m_bookmarkFrame = m_bookmarkFrame.transformed(QTransform().rotate(angle));
        if (m_bookmarkFrame.isNull()) {
            DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "VideoWindow: no previous frame for bookmark blend");
            return;
        }
        m_blend = 0;
        m_blendStart = m_clock.nsecsElapsed() / 1e6;
        DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "VideoWindow: bookmark blend started duration=%dms rotation=%d", BookmarkBlendMs, angle);
        requestFrame();
    });
    connect(m_engine, &VideoPlayerEngine::framePresented, this, [this] {
        if (m_source && !m_firstFrame) {
            m_firstFrame = true;
            m_blend = 0;
            m_blendStart = m_clock.nsecsElapsed() / 1e6;
            requestFrame();
        }
        if (!m_transition && m_blend == 1) {
            // Если доставка застряла на предыдущем swap, даём Qt вывести этот кадр до следующего запроса джога.
            if (m_gpu && m_engine->jogHeld() && m_engine->jogGuiWaitNs() > 0) {
                const auto hz = screen()->refreshRate();
                const auto period = 1000. / (hz > 0 ? hz : 60.);
                if (m_engine->jogGuiWaitNs() * 1e-6 > period * .5) {
                    m_nextFrame = m_clock.nsecsElapsed() / 1e6 + period;
                    DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "Video jog: resync after %.3fms GUI wait", m_engine->jogGuiWaitNs() * 1e-6);
                }
            }
            updateFrame();
        }
    });
    connect(m_engine, &VideoPlayerEngine::speedChanged, this, &VideoPlayerWindow::requestFrame);
    connect(m_engine, &VideoPlayerEngine::stateChanged, this, [this](int state) {
        if (state == VideoPlayerEngine::Playing || state == VideoPlayerEngine::Paused) showControls();
        if (state == VideoPlayerEngine::Playing) requestFrame();
    });
    connect(m_engine, &VideoPlayerEngine::error, this, [this](const QString& text) {
        DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "VideoWindow: %s", qPrintable(text));
        showControls();
    });
    connect(m_engine, &VideoPlayerEngine::finished, this, [this] {
        const bool remote = remoteActive();
        if (remote) DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "VideoWindow: keeping last frame for remote, last poll %lldms ago",
                               (long long)m_remotePoll.elapsed());
        if (remote || m_engine->motion() == VideoPlayerEngine::Slow) showControls();
        else requestClose();
    });
    m_hideTimer.setSingleShot(true);
    connect(&m_hideTimer, &QTimer::timeout, this, [this] {
        if (m_engine->state() != VideoPlayerEngine::Playing || m_engine->speed() == 0) return;
        if (m_controls->pinned() || m_gesture != Idle) { m_hideTimer.start(); return; }
        fadeControls(false);
    });
    m_click.setSingleShot(true);
    connect(&m_click, &QTimer::timeout, this, [this] { m_controls->togglePlay(true); });
    resize(640, 360);
}

VideoPlayerWindow::~VideoPlayerWindow() {
    DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "VideoWindow: destroying state=%d visible=%d", int(m_engine->state()), isVisible());
    if (windowHandle()) windowHandle()->removeEventFilter(this);
    restorePoster();
    disconnect(m_engine, nullptr, this, nullptr);
    m_engine->close();
}

void VideoPlayerWindow::restorePoster() {
    if (!m_source || !m_source->active) return;
    m_source->active = false;
    m_source->progress = 0;
    delete m_shade.data();
    if (m_source->viewport) {
        if (m_mode == Chat && isVisible()) m_source->viewport->window()->repaint();
        else m_source->viewport->update();
    }
}

void VideoPlayerWindow::setMotionEnabled(bool enabled) {
    m_engine->setMotionEnabled(enabled);
}

void VideoPlayerWindow::setCompressorDb(int db) {
    m_engine->setCompressorDb(db);
}

void VideoPlayerWindow::setCacheLimitMb(int mb) {
    m_engine->setCacheLimitMb(mb);
}

void VideoPlayerWindow::playFile(const QString& path, const VideoOrigin& origin) {
    if (origin && m_source == origin && m_engine->filePath() == path) {
        DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "VideoWindow: return from frame position=%lldms", (long long)m_engine->positionMs());
        if (mini()) transition(Windowed, 300);
        raise(); activateWindow(); showControls();
        return;
    }
    releaseFrame();
    const bool replacing = isVisible();
    const auto target = playbackFullScreen() ? Full : mini() ? Mini : Windowed;
    if (m_transition) {
        delete detachLayer();
        if (target != Full) {
            if (isFullScreen() || (target == Mini && isMaximized())) showNormal();
            if (!isMaximized()) setGeometry(target == Mini ? miniGeometry() : m_normal);
        }
        m_transition = false;
    }
    restorePoster();
    // Для окна с собственным раскрытием KWin не должен дополнительно масштабировать весь буфер.
    if (QApplication::platformName() == "xcb") setAttribute(Qt::WA_X11NetWmWindowTypeUtility, !replacing && origin);
    prepareVideoWindow(this);
    windowHandle()->installEventFilter(this);
    m_engine->setFrameSync(windowHandle()->isExposed());
    if (!origin || !m_source || origin->group.isEmpty() || origin->group != m_source->group) m_remotePoll.invalidate();
    m_source = origin;
    if (m_source) { m_source->active = true; m_source->progress = 0; }
    if (m_source && m_source->viewport) {
        auto* host = m_source->viewport->window();
        m_shade = new VideoShade(host);
        windowHandle()->setTransientParent(host->windowHandle());
    }
    auto marks = m_controls->reset(path, origin);
    m_click.stop();
    m_bookmarkFrame = {};
    m_awaitSwap = false; m_fadeDuration = 0; m_blend = 1; m_nextFrame = 0;
    m_firstFrame = false;
    if (target == Windowed || !m_normal.isValid()) m_normal = normalGeometry().isValid() ? normalGeometry() : geometry();
    if (!replacing && m_source) {
        m_mode = Chat;
        m_alpha = 0; m_slide = 0;
        transition(target, 262);
    } else {
        m_mode = m_panel = target;
        if (m_opaqueWindow && !m_gpu && !directOutput()) setWindowOpacity(1);
        show();
        idleGeometry(); showControls();
    }
    raise(); activateWindow(); setFocus();
    DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "VideoWindow: opening %s source=%d mode=%d", qPrintable(path), bool(origin), int(target));
    m_engine->open(path, std::move(marks));
}

void VideoPlayerWindow::onEngineOpened(int width, int height, qint64 durationMs, bool hasAudio) {
    const auto poster = m_source ? m_source->poster.size() : QSize(0, 0);
    DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "VideoWindow: %dx%d rotation=%d poster=%dx%d duration=%lldms audio=%d fullscreen=%d",
               width, height, m_engine->videoRotation(), poster.width(), poster.height(), (long long)durationMs, hasAudio, isFullScreen());
    emit fileOpened(m_engine->filePath());
}

bool VideoPlayerWindow::playbackFullScreen() const {
    return m_transition || m_mode == Chat ? playbackMode() == Full : isFullScreen();
}

QRect VideoPlayerWindow::playbackGeometry() const {
    if (m_normal.isValid() && (m_transition || m_mode == Mini || m_mode == Chat || isFullScreen())) return m_normal;
    return normalGeometry();
}

QRect VideoPlayerWindow::miniGeometry() const {
    const auto area = screen()->availableGeometry();
    if (area.contains(m_small)) return m_small;
    const int w = qMin(area.width(), qBound(320, qRound(area.width() * .27), 440));
    const int h = qMin(area.height(), qRound(w * 9. / 16));
    return QRect(area.x() + qMax(0, area.width() - w - 26), area.y() + qMax(0, area.height() - h - 26), w, h);
}

void VideoPlayerWindow::restoreMini(const QRect& bounds) {
    m_normal = geometry();
    m_mode = Mini;
    m_small = bounds;
    setGeometry(miniGeometry());
    DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "VideoWindow: restored mini rect=%d,%d %dx%d normal=%dx%d",
                x(), y(), width(), height(), m_normal.width(), m_normal.height());
}

QRect VideoPlayerWindow::anchor() const {
    if (!m_source || !m_source->bounds) return {};
    const auto bounds = m_source->bounds();
    if (!bounds.isValid() || !screen() || !screen()->geometry().contains(bounds.center())) return {};
    return bounds;
}

VideoPlayerWindow::Pose VideoPlayerWindow::pose(Mode mode, QRect bounds) const {
    switch (mode) {
    case Chat: {
        const auto picture = m_source ? VideoPreview::posterRect(bounds, m_source->poster).size() : QSizeF();
        return {bounds, 11, 0, 0, 0, 1, picture};
    }
    case Mini: return {bounds, 15, 1, 0, 1};
    case Full: return {bounds, 0, 1, 1, 0};
    case Windowed: return {bounds, bounds.width() < 580 ? 12. : 19., 1, .62, 1};
    }
    Q_UNREACHABLE();
}

QSizeF VideoPlayerWindow::pictureSize(const Pose& pose) const {
    if (!pose.picture.isEmpty()) return pose.picture;
    const auto area = pose.bounds.size();
    QSizeF size(m_engine->videoWidth(), m_engine->videoHeight());
    if (!size.isEmpty()) size = VideoPreview::displaySize(size, m_engine->videoRotation());
    else if (m_source) size = m_source->poster.size();
    return size.isEmpty() ? area : size.scaled(area, Qt::KeepAspectRatio);
}

QRectF VideoPlayerWindow::pictureRect(QRectF box) const {
    auto size = pictureSize(m_pose);
    if (const auto reserved = m_controls->reservedHeight()) {
        // У карточки в чате нет панели. Сводим отступ к нулю синхронно с переходом.
        const auto inset = qMin(qreal(reserved), qMax(0., box.height() - 1));
        const auto fitted = size.scaled(box.width(), box.height() - inset, Qt::KeepAspectRatio);
        size += (fitted - size) * m_pose.open;
        box.adjust(0, 0, 0, -inset * m_pose.open);
    }
    QRectF picture(QPointF(), size);
    picture.moveCenter(box.center());
    return picture;
}

void VideoPlayerWindow::transition(Mode next, int duration) {
    m_timing = {};
    m_timing.start = m_clock.nsecsElapsed() / 1e6;
    releaseFrame();
    const auto old = m_mode;
    QToolTip::hideText();
    const auto available = screen()->availableGeometry();
    m_awaitSwap = false; m_fadeDuration = 0;
    m_hideTimer.stop(); m_click.stop();
    cancelGesture("transition"); unsetCursor();
    if (!m_transition && old == Windowed && !isMaximized() && !isFullScreen()) m_normal = geometry();
    if (next == Chat) m_beforeClose = old;
    const auto origin = (old == Chat || next == Chat) ? anchor() : QRect();
    m_from = old == Chat ? pose(Chat, origin) : m_pose;
    const auto destination = next == Chat ? origin : next == Full ? screen()->geometry() : next == Mini ? miniGeometry()
        : old == Chat && isMaximized() ? available : m_normal;
    m_to = pose(next, destination);
    const bool nativeFullscreen = m_kwinFullscreen && old != Chat && next != Chat && (old == Full || next == Full);
    if (!nativeFullscreen && m_shade && (m_from.dim || m_to.dim)) m_shade->capture(m_source, origin);
    // Если исходная строка за экраном или пользователь сменил канал, гасим плеер на месте.
    if (!m_from.bounds.isValid()) { m_from.bounds = m_to.bounds; m_from.opacity = 0; }
    if (!m_to.bounds.isValid()) { m_to.bounds = m_from.bounds; m_to.opacity = 0; }
    m_underlayKey = 0;
    m_transition = true; m_mode = next;
    m_switching = old != Chat && next != Chat;
    m_oldPanel = m_panel;
    if (old == Chat) m_panel = next;
    m_startAlpha = m_alpha; m_startSlide = m_slide;
    // KWin масштабирует уже готовый буфер. На выходе запускаем восстановление сразу,
    // чтобы оконный менеджер не повторил переход после последнего кадра плеера.
    if (nativeFullscreen) {
        duration = 0;
        if (old == Full) showNormal();
    }
    const auto previous = geometry();
    const auto path = m_from.bounds.united(m_to.bounds).toAlignedRect();
    const bool projectInPlace = !m_switching && QApplication::platformName() == "xcb";
    // Панель и видео движутся на одной поверхности. На Windows только временный слой
    // использует альфа-канал, в остальное время Qt может копировать пиксели обычного окна.
    const bool outside = projectInPlace && !isFullScreen() && !isMaximized() && next != Full && !previous.contains(path);
    if (!m_layer && (m_opaqueWindow || outside)) {
        m_layer = new MotionLayer(this, path);
        if (old != Chat) holdFrame(this);
        else if (m_opaqueWindow) coverPlayer();
        m_controls->setParent(m_layer);
        m_controls->setSurface(m_layer->composition ? m_layer : m_layer->gpu);
    }
    if (m_opaqueWindow) {
        // Пока движется слой, основное окно остаётся на месте до показа последнего кадра.
        if (m_layer->geometry() != path) m_layer->setGeometry(path);
    } else if (!nativeFullscreen && next == Full) {
        // На X11 оконный менеджер запоминает геометрию перед showFullScreen() для последующего возврата.
        if (!isVisible() || QApplication::platformName() != "xcb") setGeometry(destination);
    } else if (!nativeFullscreen && !projectInPlace && !isFullScreen() && !isMaximized()) setGeometry(path);
    advance(nativeFullscreen ? 1 : 0);
    if (next == Full && !m_opaqueWindow) showFullScreen();
    else if (!isVisible()) show();
    if (m_layer && !m_layer->isVisible()) {
        m_layer->show();
        m_layer->repaint();
    }
    if (old != Chat && geometry() != previous) repaint();
    DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "VideoWindow: projection=%s window=%d,%d %dx%d path=%d,%d %dx%d card=%d,%d %dx%d",
        m_layer ? "layer" : "player", x(), y(), width(), height(), path.x(), path.y(), path.width(), path.height(),
        origin.x(), origin.y(), origin.width(), origin.height());
    DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "VideoWindow: transition %d -> %d duration=%dms anchor=%d target=%d,%d %dx%d",
        int(old), int(next), duration, origin.isValid(), destination.x(), destination.y(), destination.width(), destination.height());
    m_motionDuration = duration;
    m_motionFrames = 0;
    // Подготовка первой GL-поверхности и компиляция шейдеров могут занять несколько развёрток.
    m_motionStart = old == Chat || m_held || (next == Full && !m_opaqueWindow) ? -1 : m_clock.nsecsElapsed() / 1e6;
    m_nextFrame = 0;
    requestFrame();
}

void VideoPlayerWindow::requestFrame() {
    auto* handle = windowHandle();
    if (m_requested || m_awaitSwap || !isVisible() || !handle || !handle->isExposed()) return;
    if (m_held || m_transition || m_fadeDuration || m_blend < 1 || m_engine->needsTick()) {
        m_requested = true;
        handle->requestUpdate();
    }
}

bool VideoPlayerWindow::eventFilter(QObject* watched, QEvent* e) {
    if (watched == windowHandle()) {
        if (e->type() == QEvent::Expose || e->type() == QEvent::Hide) {
            m_awaitSwap = false;
            m_requested = false;
            m_nextFrame = 0;
            const bool exposed = e->type() == QEvent::Expose && windowHandle()->isExposed();
            m_engine->setFrameSync(exposed);
            if (exposed) requestFrame();
            else if (m_transition && m_mode == Chat) {
                // У скрытого окна обмена буферов уже не будет.
                QMetaObject::invokeMethod(this, [this] {
                    if (m_transition && m_mode == Chat && (!isVisible() || !windowHandle()->isExposed())) close();
                }, Qt::QueuedConnection);
            }
        } else if (e->type() == QEvent::UpdateRequest && std::exchange(m_requested, false)) {
            // На EOF и в конце возврата close() уничтожает native handle. Дождёмся выхода из QPlatformWindow.
            QMetaObject::invokeMethod(this, &VideoPlayerWindow::syncFrame, Qt::QueuedConnection);
            return true;
        }
    }
    return QWidget::eventFilter(watched, e);
}

QImage VideoPlayerWindow::blendSource() const {
    if (!m_bookmarkFrame.isNull()) return m_bookmarkFrame;
    return m_source ? m_source->poster : QImage();
}

void VideoPlayerWindow::syncFrame() {
    if (m_awaitSwap || !isVisible() || !windowHandle() || !windowHandle()->isExposed()) return;
    auto& gpu = m_layer ? m_layer->gpu : m_gpu;
    if (gpu && !videoSurfaceReady(gpu)) {
        DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "VideoWindow: OpenGL surface unavailable after expose, switching to raster");
        m_controls->setSurface(nullptr);
        gpu->hide();
        gpu->deleteLater();
        gpu = nullptr;
        updateFrame();
    }
    if (m_held && m_presentedAt < 0) return;
    const qreal now = m_clock.nsecsElapsed() / 1e6;
    // X11 меняет размер асинхронно. Не начинаем раскрытие в буфере мини-плеера.
    if (m_transition && m_mode == Full && !m_opaqueWindow && !m_motionFrames && size() != m_to.bounds.size().toSize()) {
        if (now - m_timing.start < 100.) { requestFrame(); return; }
        DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "VideoWindow: fullscreen resize delayed, starting at %dx%d", width(), height());
    }
    // Плагины без системного VSync могут отдавать несколько UpdateRequest за одну развёртку.
    // Сохраняем фазу экрана. При опоздании не пытаемся дорисовать пропущенные положения.
    const auto hz = screen()->refreshRate();
    const qreal period = 1000. / (hz > 0 ? hz : 60.);
    // Оба окна должны перекрыться хотя бы на одну развёртку, даже если UpdateRequest уже стоял в очереди.
    if ((m_held && now < m_presentedAt + period) || now < m_nextFrame - .25 * period) {
        requestFrame();
        return;
    }
    if (now > m_nextFrame + period) m_nextFrame = now;
    m_nextFrame += period;
    releaseFrame();

    if (m_engine->needsTick()) {
        m_engine->presentTick(period);
        if (!isVisible()) return;
    }
    const bool blending = m_blend < 1;
    if (blending) {
        const double elapsed = now - m_blendStart;
        m_blend = qBound(0., elapsed / (m_bookmarkFrame.isNull() ? 125. : BookmarkBlendMs), 1.);
        if (m_blend == 1 && !m_bookmarkFrame.isNull()) {
            m_bookmarkFrame = {};
            DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "VideoWindow: bookmark blend completed in %.1fms", elapsed);
        }
    }
    if (m_transition && m_mode == Chat && !m_source) {
        DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "VideoWindow: transparent frame presented, hiding window");
        close();
        return;
    }
    if (m_transition && m_mode == Chat && !m_source->active) {
        // Один кадр обе поверхности показывали один и тот же постер. Теперь можно очистить верхнюю.
        m_source.reset();
        m_pose.opacity = 0;
        updateFrame();
        DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "VideoWindow: poster presented, clearing player before hide");
    } else if (m_transition) {
        if (m_motionStart < 0) m_motionStart = now;
        const auto t = m_motionDuration ? qBound(0., (now - m_motionStart) / m_motionDuration, 1.) : 1.;
        const auto step = m_clock.nsecsElapsed() / 1e6;
        const auto gap = m_motionFrames ? now - m_timing.last : 0.;
        if (!m_motionFrames) m_timing.first = now;
        m_timing.last = now;
        m_timing.gap = qMax(m_timing.gap, gap);
        m_timing.tick = qMax(m_timing.tick, step - now);
        if (gap > 1.5 * period) ++m_timing.late;
        ++m_motionFrames;
        advance(t);
        const auto layout = m_clock.nsecsElapsed() / 1e6 - step;
        m_timing.layout = qMax(m_timing.layout, layout);
        DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "VideoWindow: sync mode=%d frame=%d t=%.4f gap=%.2fms tick=%.2fms layout=%.2fms",
                    int(m_mode), m_motionFrames, t, gap, step - now, layout);
        if (t >= 1) {
            DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "VideoWindow: sync mode=%d frames=%d elapsed=%.1fms display=%.2fHz surface=%s "
                       "first=%.1fms late=%d max_ms: gap=%.2f tick=%.2f layout=%.2f draw=%.2f shade=%.2f",
                       int(m_mode), m_motionFrames, now - m_motionStart, hz,
                       gpu ? "OpenGL" : m_layer && m_layer->composition ? "DirectComposition" : "raster",
                       m_timing.first - m_timing.start, m_timing.late, m_timing.gap, m_timing.tick, m_timing.layout,
                       m_timing.draw, m_shade ? m_shade->maxPaintMs : 0.);
            settle();
            if (!isVisible()) return;
        }
    } else if (m_fadeDuration) {
        const auto t = qBound(0., (now - m_fadeStart) / m_fadeDuration, 1.);
        m_alpha = m_fadeFrom + (m_fadeTo - m_fadeFrom) * QEasingCurve(QEasingCurve::InOutQuad).valueForProgress(t);
        if (t >= 1) { m_fadeDuration = 0; m_alpha = m_fadeTo; }
        m_slide = m_panel == Full ? 1.08 * (1 - m_alpha) : 0;
        if (!m_alpha && m_panel == Full) setCursor(Qt::BlankCursor);
        project();
    } else if (blending) updateFrame();

    // При движении GL уже поставил кадр на вывод. Следующий шаг запустит frameSwapped.
    m_awaitSwap = !m_held && (m_layer ? m_layer->gpu : m_gpu) && (m_transition || m_fadeDuration || m_blend < 1);
    requestFrame();
}

void VideoPlayerWindow::updateFrame() {
    if (auto* gpu = m_layer ? m_layer->gpu : m_gpu) gpu->update();
    else if (m_layer && m_layer->composition) m_layer->update(0, 0, 1, 1);
    else if (m_layer) m_layer->update();
    // DXGI заполняет окно целиком. Qt объединяет Paint по минимальной области внутри маски скругления.
    else if (directOutput()) update(width() / 2, height() / 2, 1, 1);
    else if (m_mode == Full && !m_transition && m_blend == 1 && m_engine->jogHeld()) {
        // При джоге размер картинки не меняется. Боковые поля уже заполнены.
        update(pictureRect(rect()).toAlignedRect());
    } else update();
}

void VideoPlayerWindow::advance(qreal t) {
    using VideoPreview::smooth;
    // Нулевая скорость на обоих концах, в том числе при большом расстоянии от постера до окна.
    const auto ease = 1 - std::pow(1 - t, 3) * (1 + 3 * t);
    auto mix = [ease](qreal a, qreal b) { return a + (b - a) * ease; };
    const auto& a = m_from.bounds;
    const auto& b = m_to.bounds;
    m_pose.bounds = QRectF(mix(a.x(), b.x()), mix(a.y(), b.y()), mix(a.width(), b.width()), mix(a.height(), b.height()));
    // Интерполируем размеры полного кадра между конечными точками. Окно лишь обрезает его края.
    m_pose.picture = m_switching ? QSizeF() : pictureSize(m_from) * (1 - ease) + pictureSize(m_to) * ease;
    m_pose.open = mix(m_from.open, m_to.open);
    m_pose.radius = mix(m_from.radius, m_to.radius);
    m_pose.dim = mix(m_from.dim, m_to.dim);
    m_pose.edge = mix(m_from.edge, m_to.edge);
    m_pose.opacity = mix(m_from.opacity, m_to.opacity);
    if (m_switching) {
        const auto leave = smooth(0, .36, t), enter = smooth(.37, 1, t);
        m_alpha = m_startAlpha * (1 - leave) + enter;
        m_panel = t < .36 ? m_oldPanel : m_mode;
        m_slide = t < .36 ? m_startSlide * (1 - leave) + (m_oldPanel == Full ? 1.08 * leave : 0)
                          : m_panel == Full ? 1.08 * (1 - enter) : 0;
    } else if (m_mode == Chat) {
        const auto leave = smooth(0, .53, t);
        m_alpha = m_startAlpha * (1 - leave);
        m_slide = m_startSlide + (m_panel == Full ? 1.08 - m_startSlide : 0) * leave;
    } else {
        m_alpha = m_startAlpha + (1 - m_startAlpha) * smooth(.50, 1, t);
        m_slide = m_panel == Full ? (1 - m_alpha) * 1.08 : 0;
    }
    project();
}

void VideoPlayerWindow::settle() {
    if (m_mode == Chat) {
        // Чат и плеер могут попасть в разные кадры композитора. Оставляем постер поверх сообщения до следующей развёртки.
        restorePoster();
        DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "VideoWindow: source restored, holding final poster");
        return;
    }
    const auto start = m_clock.nsecsElapsed();
    const auto previous = geometry();
    if (m_source) m_source->badgeOpacity = 1;
    if (m_opaqueWindow && m_mode == Full && !isFullScreen()) showFullScreen();
    if (m_mode != Full) {
        if (isFullScreen() || (isMaximized() && m_mode == Mini)) showNormal();
        if (!isMaximized()) setGeometry(m_to.bounds.toRect());
    }
    m_transition = false;
    m_panel = m_mode;
    // После показа снова обычное окно, в том числе для панели задач и Alt+Tab.
    if (testAttribute(Qt::WA_X11NetWmWindowTypeUtility)) setAttribute(Qt::WA_X11NetWmWindowTypeUtility, false);
    if (m_layer) {
        holdFrame(m_layer);
        detachLayer();
    }
    idleGeometry();
    const auto ready = m_clock.nsecsElapsed();
    if (m_held || geometry() != previous) repaint();
    const auto painted = m_clock.nsecsElapsed();
    if (m_opaqueWindow && !m_gpu && !directOutput()) setWindowOpacity(1);
    if (m_shade) m_shade->release();
    showControls();
    DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "VideoWindow: settled mode=%d rect=%d,%d %dx%d ms geometry=%.2f repaint=%.2f release=%.2f",
                int(m_mode), x(), y(), width(), height(), (ready - start) / 1e6, (painted - ready) / 1e6, (m_clock.nsecsElapsed() - painted) / 1e6);
}

void VideoPlayerWindow::project() {
    const bool opaque = !m_gpu && !m_transition && (m_mode == Full || m_opaqueWindow);
    if (testAttribute(Qt::WA_OpaquePaintEvent) != opaque) setAttribute(Qt::WA_OpaquePaintEvent, opaque);
    const auto box = m_pose.bounds.toRect();
    if (m_source && m_source->progress != m_pose.open) {
        m_source->progress = m_pose.open;
        if (!m_transition && m_source->viewport) m_source->viewport->update();
    }
    const auto start = m_clock.nsecsElapsed();
    if (m_shade) m_shade->apply(m_pose.dim, box, m_pose.open);
    const auto dimmed = m_clock.nsecsElapsed();
    const QPoint base = m_controls->parentWidget()->geometry().topLeft();
    m_controls->setGeometry(box.translated(-base));
    const auto moved = m_clock.nsecsElapsed();
    const bool layer = m_transition && (m_layer ? m_layer->composition || m_layer->gpu : m_gpu != nullptr);
    m_controls->project(m_panel == Mini, m_panel == Full, m_alpha, m_slide, m_pose.radius, !m_transition && m_alpha > .75, layer);
    updateFrame();
    const auto end = m_clock.nsecsElapsed();
    if (m_transition && end - start > 4000000)
        DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "VideoWindow: slow projection frame=%d ms dimmer=%.2f geometry=%.2f controls=%.2f",
                    m_motionFrames, (dimmed - start) / 1e6, (moved - dimmed) / 1e6, (end - moved) / 1e6);
}

void VideoPlayerWindow::idleGeometry() {
    if (m_transition || !isVisible()) return;
    if (isFullScreen()) m_mode = Full;
    else if (m_mode == Full) m_mode = Windowed;
    if (m_mode == Windowed && !isMaximized()) m_normal = geometry();
    if (m_mode == Mini) m_small = geometry();
    m_panel = m_mode;
    const auto previousRadius = m_pose.radius;
    m_pose = pose(m_mode, geometry());
    if (previousRadius != m_pose.radius) m_underlayKey = 0;
    if (m_opaqueWindow) {
        if (!m_pose.radius) clearMask();
        else {
            QPainterPath outline;
            outline.addRoundedRect(QRectF(rect()), m_pose.radius, m_pose.radius);
            setMask(QRegion(outline.toFillPolygon().toPolygon()));
        }
        DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "VideoWindow: opaque player mode=%d size=%dx%d radius=%.1f", int(m_mode), width(), height(), m_pose.radius);
    }
    m_controls->setIndexWidth(width(), m_mode == Mini, m_mode == Full);
    project();
}

bool VideoPlayerWindow::paintUnderlay(QPainter& painter) {
    // Qt обрезает копирование по области обновления. Храним только готовый фон, без кнопок и шкалы.
    // При быстром джоге каждый кадр новый, промежуточный буфер только увеличит трафик памяти.
    if (!m_opaqueWindow || m_transition || m_blend != 1 || m_engine->jogHeld() || !m_controls->isVisible()
        || !m_controls->scrubFrame().isNull()) return false;
    if (m_engine->state() == VideoPlayerEngine::Playing && qAbs(m_engine->speed()) > 1) return false;
    const auto key = m_engine->currentFrame().cacheKey();
    if (!key) return false;
    const auto dpr = devicePixelRatioF();
    const auto pixels = size() * dpr;
    if (qint64(pixels.width()) * pixels.height() > 4096 * 2160) return false;
    if (m_underlay.size() != pixels || m_underlay.devicePixelRatio() != dpr) {
        m_underlay = QImage(pixels, QImage::Format_RGB32);
        if (m_underlay.isNull()) {
            DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "VideoWindow: cannot allocate background %dx%d", pixels.width(), pixels.height());
            return false;
        }
        m_underlay.setDevicePixelRatio(dpr);
        m_underlayKey = 0;
        DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "VideoWindow: background %dx%d %.1f MiB", pixels.width(), pixels.height(), m_underlay.sizeInBytes() / 1048576.);
    }
    if (m_underlayKey != key) {
        QPainter background(&m_underlay);
        if (m_pose.radius) background.fillRect(rect(), QColor("#020409"));
        drawFrame(background, geometry().topLeft());
        m_underlayKey = key;
        ++m_saved;
        DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "VideoWindow: saved clean background key=%lld", (long long)key);
    } else {
        ++m_restored;
        DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "VideoWindow: restored clean background key=%lld", (long long)key);
    }
    painter.setCompositionMode(QPainter::CompositionMode_Source);
    painter.drawImage(0, 0, m_underlay);
    return true;
}

bool VideoPlayerWindow::directOutput() const {
#ifdef Q_OS_WIN
    return bool(m_dxgi);
#else
    return false;
#endif
}

#ifdef Q_OS_WIN
bool VideoPlayerWindow::presentDirect() {
    auto picture = m_engine->picture();
    auto rotation = m_engine->videoRotation();
    auto target = pictureRect(rect());
    const auto scrub = m_controls->scrubFrame();
    if (!scrub.isNull()) picture = {scrub, {}};
    const bool blending = (m_source || !m_bookmarkFrame.isNull()) && (picture.isNull() || m_blend < 1);
    const VideoTransition poster{rect(), blending ? blendSource() : QImage(), 0, 0, 1, picture.isNull() ? 0. : m_blend};
    QElapsedTimer timer;
    timer.start();
    QRegion dirty;
    const auto panel = m_controls->isVisible() ? m_controls->overlay(dirty) : QImage();
    if (m_controls->isVisible() && panel.isNull()) return false;
    return m_dxgi->present(this, picture, target, rotation, panel, dirty, timer.nsecsElapsed(), blending ? &poster : nullptr);
}
#endif

void VideoPlayerWindow::paintEvent(QPaintEvent*) {
    if (m_gpu) return;
#ifdef Q_OS_WIN
    if (m_dxgi) {
        if (m_layer || m_pose.opacity <= 0) return;
        if (presentDirect()) {
            if (m_held) framePresented();
            return;
        }
        DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "VideoWindow: DXGI failed, switching to raster");
        m_dxgi.reset();
        m_engine->setVideoDevice({});
        m_controls->setSurface(nullptr);
    }
#endif
    QPainter p(this);
    if (m_layer || m_pose.opacity <= 0) {
        p.setCompositionMode(QPainter::CompositionMode_Source);
        p.fillRect(rect(), Qt::transparent);
    } else {
        if (!paintUnderlay(p)) drawFrame(p, geometry().topLeft());
        if (m_held) framePresented();
    }
}

void VideoPlayerWindow::drawSurface(QPainter& p, QPoint origin) {
    p.save();
    drawFrame(p, origin);
    p.restore();
    // OpenGL QPainter берёт неизменный QImage из кеша текстур. Панель смешивается в том же FBO.
    if (m_alpha > 0) {
        p.translate(m_controls->pos());
        m_controls->drawPanel(p, m_controls->rect());
    }
}

void VideoPlayerWindow::drawFrame(QPainter& p, QPoint origin) {
    if (m_pose.opacity <= 0) return;
    const auto start = m_transition ? m_clock.nsecsElapsed() : 0;
    const QRectF box = m_pose.bounds.translated(-origin);
    if (!box.isValid()) return;
    const bool fastJog = !m_gpu && !m_transition && m_engine->jogHeld() && qAbs(m_engine->speed()) > 1;
    p.setRenderHint(QPainter::Antialiasing, !fastJog || m_pose.radius > 0);
    p.setRenderHint(QPainter::SmoothPixmapTransform, !fastJog);
    p.setOpacity(m_pose.opacity);
    if (!m_transition && m_mode == Full && !m_gpu && m_blend == 1) p.setCompositionMode(QPainter::CompositionMode_Source);
    if (m_pose.radius || m_transition) {
        QPainterPath clip; clip.addRoundedRect(box, m_pose.radius, m_pose.radius);
        p.setClipPath(clip);
    }
    const auto scrub = m_controls->scrubFrame();
    const auto frame = scrub.isNull() ? m_engine->currentFrame() : scrub;
    const auto poster = blendSource();
    const auto blend = frame.isNull() ? 0. : m_blend * VideoPreview::smooth(.10, .93, m_pose.open);
    const auto picture = pictureRect(box);
    const QColor black("#020409");
    if (!m_transition && m_mode == Full && blend == 1 && !m_engine->videoRotation()) {
        // Не закрашиваем миллионы пикселей, которые тут же перекроет непрозрачный кадр.
        const auto bars = QRegion(box.toRect()).subtracted(picture.toRect().adjusted(1, 1, -1, -1));
        for (const auto& bar : bars) p.fillRect(bar, black);
    } else p.fillRect(box, black);
    if (m_transition) {
        DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "VideoWindow: open=%.4f box=%.1fx%.1f picture=%.1f,%.1f %.1fx%.1f blend=%.3f",
                    m_pose.open, box.width(), box.height(), picture.x(), picture.y(), picture.width(), picture.height(), blend);
    }
    // Постер и видео имеют одинаковую проекцию. Чёрные поля остаются непрозрачными при смешивании.
    if (!poster.isNull() && blend < 1) p.drawImage(picture, poster);
    if (!frame.isNull() && (poster.isNull() || blend > 0)) {
        if (!poster.isNull()) p.setOpacity(m_pose.opacity * blend);
        VideoPreview::frame(p, picture, frame, m_engine->videoRotation());
        p.setOpacity(m_pose.opacity);
    }
    if (m_source && m_from.opacity == 1 && m_to.opacity == 1) {
        const bool hovered = m_mode != Chat || m_to.bounds.contains(QCursor::pos());
        p.setOpacity(m_source->badgeOpacity);
        VideoPreview::badges(p, box.intersected(picture), m_source->duration, m_pose.open, hovered);
        p.setOpacity(m_pose.opacity);
    }
    if (m_pose.edge > 0) {
        p.setPen(QPen(QColor(255, 255, 255, qRound(34 * m_pose.edge)), 1));
        p.drawRoundedRect(box.adjusted(.5, .5, -.5, -.5), m_pose.radius, m_pose.radius);
    }
    if (m_transition) m_timing.draw = qMax(m_timing.draw, (m_clock.nsecsElapsed() - start) / 1e6);
}

bool VideoPlayerWindow::remoteActive() const {
    return m_remotePoll.isValid() && m_remotePoll.elapsed() < 2000;
}

void VideoPlayerWindow::requestClose() {
    emit closing();
    emit m_controls->localInput();
    if (m_mode == Chat) return;
    if (!m_source || !isVisible() || isMinimized() || !windowHandle()->isExposed()) { close(); return; }
    if (m_engine->state() == VideoPlayerEngine::Playing) m_engine->pause();
    transition(Chat, qRound(231 * qMax(.35, m_pose.open)));
}

void VideoPlayerWindow::closeEvent(QCloseEvent* event) {
    DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "VideoWindow: background rendered=%u restored=%u", m_saved, m_restored);
    m_saved = m_restored = 0;
    m_underlay = {}; m_underlayKey = 0;
    m_awaitSwap = false; m_fadeDuration = 0;
    m_hideTimer.stop(); m_click.stop();
    m_requested = false;
    m_transition = false;
    releaseFrame();
    if (auto* layer = detachLayer()) { layer->hide(); layer->deleteLater(); }
    m_bookmarkFrame = {};
    m_controls->stopPreview();
    m_engine->close();
    restorePoster();
    m_source.reset();
    DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "VideoWindow: closed; playback stopped and source restored");
    emit closed();
    QWidget::closeEvent(event);
}

void VideoPlayerWindow::resizeEvent(QResizeEvent* event) {
    m_underlayKey = 0;
    QWidget::resizeEvent(event);
    if (m_gpu) m_gpu->setGeometry(rect());
    idleGeometry();
}

void VideoPlayerWindow::moveEvent(QMoveEvent* event) {
    QWidget::moveEvent(event);
    idleGeometry();
}

void VideoPlayerWindow::toggleFullscreen() {
    if (m_transition) return;
    if (m_source) {
        transition(isFullScreen() ? Windowed : Full, isFullScreen() ? 375 : 425);
        return;
    }
    if (isFullScreen()) {
        const auto bounds = normalGeometry();
        showNormal();
        if (bounds.isValid()) setGeometry(bounds);
    } else showFullScreen();
    idleGeometry();
    showControls();
}

void VideoPlayerWindow::toggleMini() {
    if (!m_transition) transition(mini() ? Windowed : Mini, 335);
}

void VideoPlayerWindow::fadeControls(bool show) {
    const auto target = show ? 1. : 0.;
    if (m_fadeDuration && m_fadeTo == target) return;
    m_fadeDuration = 0;
    if (target == m_alpha) return;
    m_fadeFrom = m_alpha; m_fadeTo = target;
    m_fadeDuration = isFullScreen() ? (show ? 265 : 225) : show ? 185 : 210;
    m_fadeStart = m_clock.nsecsElapsed() / 1e6;
    requestFrame();
}

void VideoPlayerWindow::showControls() {
    if (m_transition || !isVisible()) return;
    if (cursor().shape() == Qt::BlankCursor) unsetCursor();
    fadeControls(true);
    if (m_controls->reservedHeight()) m_hideTimer.stop();
    else m_hideTimer.start(isFullScreen() ? 2500 : mini() ? 1550 : 2350);
}

void VideoPlayerWindow::keyPressEvent(QKeyEvent* e) {
    emit m_controls->localInput();
    const auto key = e->key();
    if (key == Qt::Key_Escape) {
        DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "VideoWindow: Esc close fullscreen=%d transition=%d", isFullScreen(), m_transition);
        requestClose();
        return;
    }
    if (m_transition) return;
    showControls();
    if (key == Qt::Key_Return && e->modifiers().testFlag(Qt::AltModifier)) { toggleFullscreen(); return; }
    if (!e->modifiers() && !e->isAutoRepeat() && m_controls->bookmarkKey(key)) return;
    switch (key) {
    case Qt::Key_Space: m_controls->togglePlay(true); break;
    case Qt::Key_M: m_controls->mute(); break;
    case Qt::Key_P: toggleMini(); break;
    case Qt::Key_F: toggleFullscreen(); break;
    case Qt::Key_Left:
    case Qt::Key_Right: {
        const int direction = key == Qt::Key_Left ? -1 : 1;
        if (e->modifiers().testFlag(Qt::ShiftModifier)) m_engine->stepFrame(direction);
        else m_controls->jumpMs(direction * qMin<qint64>(5000, m_engine->durationMs() / 4));
        break;
    }
    case Qt::Key_Up: m_controls->adjustVolume(5); break;
    case Qt::Key_Down: m_controls->adjustVolume(-5); break;
    default: QWidget::keyPressEvent(e);
    }
}

void VideoPlayerWindow::cancelGesture(const char* reason) {
    if (m_gesture == Idle) return;
    DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "VideoWindow: cancelled %s gesture=%d reason=%s",
                m_gesture == DragWindow ? "drag" : "resize", int(m_gesture), reason);
    m_gesture = Idle;
    unsetCursor();
}

bool VideoPlayerWindow::event(QEvent* e) {
    if (e->type() == QEvent::UngrabMouse) cancelGesture("mouse ungrabbed");
    else if (e->type() == QEvent::WindowDeactivate) cancelGesture("deactivated");
    else if (e->type() == QEvent::Hide) cancelGesture("hidden");
    return QWidget::event(e);
}

void VideoPlayerWindow::mousePressEvent(QMouseEvent* e) {
    emit m_controls->localInput();
    if (e->button() != Qt::LeftButton || m_transition) return;
    cancelGesture("new press");
    setFocus(); showControls();
    m_gesture = isFullScreen() ? DragWindow : hitTest(e->pos());
    m_moved = false;
    m_startGlobal = mouseGlobalPos(e);
    m_startGeometry = geometry();
    DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "VideoWindow: begin %s mode=%d fullscreen=%d at=%d,%d",
                m_gesture == DragWindow ? "drag" : "resize", int(m_mode), isFullScreen(), e->pos().x(), e->pos().y());
}

void VideoPlayerWindow::mouseMoveEvent(QMouseEvent* e) {
    if (m_transition) return;
    showControls();
    if (!e->buttons().testFlag(Qt::LeftButton)) cancelGesture("button no longer held");
    if (m_gesture == Idle) {
        if (!isFullScreen()) updateResizeCursor(e->pos());
    } else if (m_gesture == DragWindow) {
        const auto delta = mouseGlobalPos(e) - m_startGlobal;
        m_moved |= delta.manhattanLength() >= QApplication::startDragDistance();
        if (m_moved && !isFullScreen()) move(m_startGeometry.topLeft() + delta);
    } else applyResize(mouseGlobalPos(e));
}

void VideoPlayerWindow::mouseReleaseEvent(QMouseEvent* e) {
    if (e->button() != Qt::LeftButton || m_gesture == Idle) return;
    if (m_gesture == DragWindow && !m_moved && !m_transition) m_click.start(220);
    DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "VideoWindow: end gesture=%d rect=%d,%d %dx%d", int(m_gesture), x(), y(), width(), height());
    m_gesture = Idle;
}

void VideoPlayerWindow::mouseDoubleClickEvent(QMouseEvent* e) {
    if (e->button() != Qt::LeftButton) return;
    m_click.stop(); cancelGesture("double click");
    if (mini()) toggleMini();
    else toggleFullscreen();
}

void VideoPlayerWindow::saveVideo() {
    const auto path = m_engine->filePath();
    const auto name = QFileInfo(m_source && !m_source->name.isEmpty() ? m_source->name : path).fileName();
    QPointer<VideoPlayerWindow> self(this);
    const auto target = QFileDialog::getSaveFileName(this, QCoreApplication::translate("ChatGui", "Save file"), name);
    if (!self || target.isEmpty() || QFileInfo(target) == QFileInfo(path)) return;
    QThreadPool::globalInstance()->start([path, target, self] {
        QFile input(path);
        QSaveFile output(target);
        bool ok = input.open(QIODevice::ReadOnly) && output.open(QIODevice::WriteOnly);
        QByteArray buffer(256 * 1024, Qt::Uninitialized);
        while (ok) {
            const auto count = input.read(buffer.data(), buffer.size());
            if (!count) break;
            ok = count > 0 && output.write(buffer.constData(), count) == count;
        }
        if (ok && output.commit()) {
            DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "VideoWindow: saved file=%s", qPrintable(target));
            return;
        }
        const auto error = input.error() != QFileDevice::NoError ? input.errorString() : output.errorString();
        DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "VideoWindow: save failed path=%s error=%s", qPrintable(target), qPrintable(error));
        if (!QMetaObject::invokeMethod(qApp, [self, error] {
            QMessageBox::warning(self, QCoreApplication::translate("ChatGui", "Save file"), error);
        }, Qt::QueuedConnection)) DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "VideoWindow: cannot report save error to GUI");
    });
}


VideoPlayerWindow::Gesture VideoPlayerWindow::hitTest(const QPoint& pos) const {
    const int M = 6;
    int w = width(), h = height();
    bool l = pos.x() <= M;
    bool r = pos.x() >= w - M - 1;
    bool t = pos.y() <= M;
    bool b = pos.y() >= h - M - 1;
    if (t && l) return ResizeTopLeft;
    if (t && r) return ResizeTopRight;
    if (b && l) return ResizeBottomLeft;
    if (b && r) return ResizeBottomRight;
    if (l) return ResizeLeft;
    if (r) return ResizeRight;
    if (t) return ResizeTop;
    if (b) return ResizeBottom;
    return DragWindow;
}

void VideoPlayerWindow::updateResizeCursor(const QPoint& pos) {
    switch (hitTest(pos)) {
        case ResizeTopLeft: case ResizeBottomRight: setCursor(Qt::SizeFDiagCursor); break;
        case ResizeTopRight: case ResizeBottomLeft: setCursor(Qt::SizeBDiagCursor); break;
        case ResizeLeft: case ResizeRight:          setCursor(Qt::SizeHorCursor);   break;
        case ResizeTop: case ResizeBottom:          setCursor(Qt::SizeVerCursor);   break;
        default:                                    unsetCursor();                  break;
    }
}

void VideoPlayerWindow::applyResize(const QPoint& globalPos) {
    QRect g = m_startGeometry;
    double aspect = (g.height() > 0) ? (double)g.width() / g.height() : 1.0;
    int minW = qMax(minimumWidth(), int(std::ceil(minimumHeight() * aspect)));
    int minH = qMax(minimumHeight(), qRound(minW / aspect));
    int dx = globalPos.x() - m_startGlobal.x();
    int dy = globalPos.y() - m_startGlobal.y();

    int newW = g.width(), newH = g.height();
    bool widthDriven = true;
    switch (m_gesture) {
        case ResizeRight: case ResizeTopRight: case ResizeBottomRight: newW = g.width() + dx; break;
        case ResizeLeft: case ResizeTopLeft: case ResizeBottomLeft:    newW = g.width() - dx; break;
        case ResizeBottom: newH = g.height() + dy; widthDriven = false; break;
        case ResizeTop:    newH = g.height() - dy; widthDriven = false; break;
        default: return;
    }
    if (widthDriven) newH = qRound(newW / aspect);
    else             newW = qRound(newH * aspect);

    if (newW < minW) { newW = minW; newH = minH; }
    if (newH < minH) { newH = minH; newW = minW; }

    int cx = g.center().x(), cy = g.center().y();
    int left = g.left(), top = g.top();
    switch (m_gesture) {
        case ResizeRight:       left = g.left();              top = cy - newH / 2; break;
        case ResizeLeft:        left = g.right() - newW + 1;  top = cy - newH / 2; break;
        case ResizeBottom:      left = cx - newW / 2;         top = g.top();       break;
        case ResizeTop:         left = cx - newW / 2;         top = g.bottom() - newH + 1; break;
        case ResizeTopLeft:     left = g.right() - newW + 1;  top = g.bottom() - newH + 1; break;
        case ResizeTopRight:    left = g.left();              top = g.bottom() - newH + 1; break;
        case ResizeBottomLeft:  left = g.right() - newW + 1;  top = g.top();       break;
        case ResizeBottomRight: left = g.left();              top = g.top();       break;
        default: return;
    }
    setGeometry(left, top, newW, newH);
}
