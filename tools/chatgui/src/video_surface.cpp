#include "video_surface.h"
#include <QApplication>
#include <QPainter>
#include <QElapsedTimer>
#include <QWidget>
#include "../../lib/debug_config.h"

#if defined(QT_OPENGLWIDGETS_LIB) || (QT_VERSION < QT_VERSION_CHECK(6, 0, 0) && !defined(QT_NO_OPENGL))
#define CHATGUI_VIDEO_OPENGL
#include <QOffscreenSurface>
#include <QOpenGLFunctions>
#include <QOpenGLWidget>
#include <utility>
#endif

#ifdef Q_OS_WIN
#include <windows.h>
#include <dwmapi.h>
#elif defined(Q_OS_LINUX) && QT_VERSION >= QT_VERSION_CHECK(6, 2, 0) && defined(QT_FEATURE_xcb) && QT_FEATURE_xcb == 1
#include <QtGui/qguiapplication_platform.h>
#include <X11/Xlib.h>
#define CHATGUI_VIDEO_X11
#endif

void prepareVideoWindow(QWidget* window) {
    const auto id = window->winId();
#ifdef Q_OS_WIN
    // Иначе DWM может повторно свернуть сохранённую копию уже закрытого кадра.
    const BOOL disable = TRUE;
    const auto hr = DwmSetWindowAttribute(reinterpret_cast<HWND>(id), DWMWA_TRANSITIONS_FORCEDISABLED, &disable, sizeof(disable));
    if (FAILED(hr)) DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "VideoWindow: cannot disable DWM transitions hr=0x%08lx", (unsigned long)hr);
    else DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "VideoWindow: DWM transitions disabled");
#elif defined(CHATGUI_VIDEO_X11)
    // При одновременной смене позиции и размера X11 сохраняет старый кадр в экранных координатах.
    // Без StaticGravity он скачет в левый верхний угол новой поверхности до первого обмена буферов.
    if (QApplication::platformName() != "xcb") return;
    auto* x11 = qGuiApp->nativeInterface<QNativeInterface::QX11Application>();
    auto* display = x11 ? x11->display() : nullptr;
    if (!display) {
        DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "VideoWindow: no X11 display for static bit gravity");
        return;
    }
    XSetWindowAttributes attributes{};
    attributes.bit_gravity = StaticGravity;
    if (!XChangeWindowAttributes(display, id, CWBitGravity, &attributes))
        DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "VideoWindow: cannot set X11 bit gravity");
    else DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "VideoWindow: X11 static bit gravity enabled");
#else
    Q_UNUSED(id)
#endif
}

#ifdef CHATGUI_VIDEO_OPENGL
namespace {
bool useOpenGL() {
    const auto platform = QApplication::platformName();
    const auto choice = qgetenv("VIBECHAT_VIDEO_GPU");
    if (choice == "0" || platform == "offscreen" || platform == "minimal") return false;

    // Проверяем до создания первого native handle. На удалённом рабочем столе GL нередко работает через CPU.
    QOpenGLContext probe;
    if (!probe.create()) {
        DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "VideoWindow: no OpenGL context, using raster");
        return false;
    }
    QOffscreenSurface surface;
    surface.setFormat(probe.format());
    surface.create();
    if (!surface.isValid() || !probe.makeCurrent(&surface)) {
        DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "VideoWindow: cannot activate OpenGL probe, using raster");
        return false;
    }
    const QByteArray renderer(reinterpret_cast<const char*>(probe.functions()->glGetString(GL_RENDERER)));
    probe.doneCurrent();
    const auto id = renderer.toLower();
    const bool software = id.contains("llvmpipe") || id.contains("softpipe") || id.contains("swiftshader")
        || id.contains("software") || id.contains("basic render") || id.contains("gdi generic");
    const bool enabled = !id.isEmpty() && (!software || choice == "1");
    DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "VideoWindow: renderer=%s software=%d OpenGL=%d", renderer.constData(), software, enabled);
    return enabled;
}

class VideoSurface final : public QOpenGLWidget {
public:
    VideoSurface(QWidget* parent, std::function<void(QPainter&)> draw) : QOpenGLWidget(parent), m_draw(std::move(draw)) {
        setObjectName("videoGL");
        setAttribute(Qt::WA_TransparentForMouseEvents);
        auto fmt = format();
        fmt.setAlphaBufferSize(8);
        fmt.setStencilBufferSize(8);
        fmt.setSwapInterval(1);
        setFormat(fmt);
        connect(this, &QOpenGLWidget::aboutToCompose, this, [this] {
            if (m_timer.isValid()) m_compose = m_timer.nsecsElapsed();
        });
        connect(this, &QOpenGLWidget::frameSwapped, this, [this] {
            if (!m_timer.isValid()) return;
            const auto elapsed = m_timer.nsecsElapsed();
            m_timer.invalidate();
            if (elapsed < 12000000 || elapsed <= m_peak) return;
            m_peak = elapsed;
            DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "Video GL: slow frame %dx%d ms paint=%.2f before_compose=%.2f compose_swap=%.2f",
                        width(), height(), m_paint / 1e6, (m_compose - m_paint) / 1e6, (elapsed - m_compose) / 1e6);
        });
    }
private:
    QElapsedTimer m_timer;
    qint64 m_paint = 0, m_compose = 0, m_peak = 0;
    void paintGL() override {
        m_timer.start();
        auto* gl = context()->functions();
        gl->glClearColor(0, 0, 0, 0);
        gl->glClear(GL_COLOR_BUFFER_BIT);
        QPainter painter(this);
        m_draw(painter);
        painter.end();
        m_compose = m_paint = m_timer.nsecsElapsed();
    }
    std::function<void(QPainter&)> m_draw;
};
} // namespace
#endif

QWidget* createVideoSurface(QWidget* parent, std::function<void(QPainter&)> draw, std::function<void()> swapped) {
#ifdef CHATGUI_VIDEO_OPENGL
    static const bool enabled = useOpenGL();
    if (enabled) {
        auto* surface = new VideoSurface(parent, std::move(draw));
        QObject::connect(surface, &QOpenGLWidget::frameSwapped, parent, std::move(swapped), Qt::QueuedConnection);
        return surface;
    }
#else
    Q_UNUSED(parent)
    Q_UNUSED(draw)
    Q_UNUSED(swapped)
#endif
    return nullptr;
}

bool videoSurfaceReady(QWidget* surface) {
#ifdef CHATGUI_VIDEO_OPENGL
    return static_cast<QOpenGLWidget*>(surface)->isValid();
#else
    Q_UNUSED(surface)
    return false;
#endif
}
