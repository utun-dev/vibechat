#include "stream_preview_widget.h"
#include "debug_config.h"
#include <QEvent>
#include <QGuiApplication>
#include <QPointer>
#include <QWindow>

#ifdef HAVE_STREAM_GPU_OUTPUT
#include "stream_gpu_output.h"
#include <QElapsedTimer>
#include <atomic>
#include <condition_variable>
#include <limits>
#include <mutex>
#include <thread>

namespace {
uint64_t nextPreviewId() {
    // Удалённые viewers используют собственную последовательность с младшими ID.
    static std::atomic<uint64_t> next{uint64_t{1} << 63};
    return ++next;
}

bool nativePreviewSupported() {
#ifdef _WIN32
    return QGuiApplication::platformName() == QStringLiteral("windows");
#else
    return Q_BYTE_ORDER == Q_LITTLE_ENDIAN && QGuiApplication::platformName() == QStringLiteral("xcb");
#endif
}
}
#endif

struct StreamPreviewWidget::Output {
    QImage latest; // Последний shared-кадр в GUI, в том числе в скрытом состоянии.
    qint64 qtFrame = 0; // cacheKey последнего кадра, отправленного в Qt.
    bool loggedQt = false;
    QPointer<QWindow> topWindow;
    QMetaObject::Connection visibility;

#ifdef HAVE_STREAM_GPU_OUTPUT
    const uint64_t id = nextPreviewId();
    const char* qtReason = "platform";
    bool useGpu = nativePreviewSupported(); // Маршрут вывода меняет только GUI.
    bool starting = false; // Создание нативного QWidget может синхронно доставить события.
    std::thread worker;
    std::atomic<quint64> presentedFrames{0}; // Только успешные Present новых изображений, без повторов при resize и зеркале.
    std::mutex lock;
    std::condition_variable active;
    std::unique_ptr<StreamGpuWake> wake;
    bool stopping = false;

    struct Mailbox {
        StreamGpuViewport view;
        QImage image; // Один shared-снимок, без очереди.
        uint64_t sequence = 0; // Номер последнего опубликованного кадра.
        uint64_t epoch = 0; // Новая поверхность после hide, clear или смены native window.
        uint64_t beforeFirst = 0; // Последний номер до начала текущей серии.
    } latestGpu;

    void publish(const StreamGpuViewport& view, const QImage& image) {
        {
            std::lock_guard guard(lock);
            if (latestGpu.view == view && latestGpu.image.cacheKey() == image.cacheKey()) return;
            if (view.window != latestGpu.view.window || view.visible != latestGpu.view.visible ||
                (image.isNull() && !latestGpu.image.isNull())) {
                ++latestGpu.epoch; latestGpu.beforeFirst = latestGpu.sequence;
            }
            if (!image.isNull() && latestGpu.image.cacheKey() != image.cacheKey()) ++latestGpu.sequence;
            latestGpu.view = view; latestGpu.image = image;
        }
        active.notify_one(); wake->signal();
    }

    // nullptr — поверхность скрыта, очищена или удалена. Иначе причина перехода на Qt.
    const char* renderSurface(uint64_t epoch, uint64_t presented) {
        uint64_t submitted = 0, coalesced = 0;
        const auto run = [&]() -> const char* {
            QElapsedTimer startup;
            startup.start();
            StreamGpuOutput gpu(id);
            StreamGpuViewport lastView;
            uint64_t uploaded = 0;
            for (;;) {
                Mailbox frame;
                {
                    std::lock_guard guard(lock);
                    if (stopping || latestGpu.epoch != epoch) return nullptr;
                    frame = latestGpu;
                }
                const auto surface = gpu.configure(frame.view);
                if (surface == StreamGpuOutput::Surface::Error) return "surface";
                if (surface == StreamGpuOutput::Surface::Pending) {
                    if (!gpu.wait(*wake, 10000, false)) return "surface wait";
                    continue;
                }
                if (startup.isValid()) {
                    DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "stream preview surface ready id=%llu backend=%s setup_us=%lld waiting_for_frame=%d",
                        (unsigned long long)id, StreamGpuOutput::name(), (long long)(startup.nsecsElapsed() / 1000), frame.image.isNull());
                    startup.invalidate();
                    // Создание устройства могло занять несколько кадров. Берём самый свежий.
                    continue;
                }
                const bool newFrame = frame.sequence != presented;
                if (frame.image.isNull() || (!newFrame && frame.view == lastView && !gpu.needsRedraw())) {
                    if (!gpu.wait(*wake, -1, false)) return "idle wait";
                    continue;
                }
                if (!gpu.ready()) {
                    if (!gpu.wait(*wake, 250000, true) || !gpu.healthy()) return "GPU readiness";
                    continue;
                }
                if (newFrame && frame.sequence != uploaded) {
                    const QImage bgra = frame.image.format() == QImage::Format_RGB32 || frame.image.format() == QImage::Format_ARGB32
                        ? frame.image : frame.image.convertToFormat(QImage::Format_RGB32);
                    if (bgra.isNull() || bgra.bytesPerLine() > std::numeric_limits<int>::max()) return "BGRA conversion";
                    if (!gpu.upload(bgra.constBits(), bgra.width(), bgra.height(), int(bgra.bytesPerLine()), 0)) return "upload";
                    uploaded = frame.sequence;
                }
                {
                    std::lock_guard guard(lock);
                    if (stopping || latestGpu.epoch != epoch) return nullptr;
                }
                const auto result = gpu.present(frame.view, newFrame);
                if (result == StreamGpuOutput::Result::Error) return "present";
                if (result == StreamGpuOutput::Result::Busy) {
                    if (!gpu.wait(*wake, 8000, false)) return "present wait";
                    continue;
                }
                lastView = frame.view;
                if (newFrame) {
                    presentedFrames.fetch_add(1, std::memory_order_relaxed);
                    const auto skipped = frame.sequence - presented - 1;
                    coalesced += skipped; presented = frame.sequence;
                    if (++submitted == 1) {
                        DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "stream preview first present id=%llu backend=%s frame=%dx%d viewport=%dx%d skipped=%llu",
                            (unsigned long long)id, StreamGpuOutput::name(), frame.image.width(), frame.image.height(),
                            frame.view.width, frame.view.height, (unsigned long long)skipped);
                    } else if (skipped) {
                        DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "stream preview coalesced id=%llu skipped=%llu",
                            (unsigned long long)id, (unsigned long long)skipped);
                    }
                }
            }
        };
        const char* failure = run();
        DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "stream preview surface closed id=%llu epoch=%llu submitted=%llu coalesced=%llu reason=%s",
            (unsigned long long)id, (unsigned long long)epoch, (unsigned long long)submitted, (unsigned long long)coalesced,
            failure ? failure : "hidden, cleared or retargeted");
        return failure;
    }

    void run(StreamPreviewWidget* widget) {
        for (;;) {
            std::unique_lock guard(lock);
            active.wait(guard, [this] { return stopping || latestGpu.view.visible; });
            if (stopping) return;
            const auto epoch = latestGpu.epoch, beforeFirst = latestGpu.beforeFirst;
            guard.unlock();
            if (const char* failure = renderSurface(epoch, beforeFirst)) {
                guard.lock();
                if (stopping) return;
                if (latestGpu.epoch != epoch) continue;
                guard.unlock();
                DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "stream preview fallback id=%llu backend=%s reason=%s",
                    (unsigned long long)id, StreamGpuOutput::name(), failure);
                QMetaObject::invokeMethod(widget, [this, widget, failure] {
                    { std::lock_guard guard(lock); latestGpu = {}; }
                    qtReason = failure; useGpu = false; widget->syncOutput();
                }, Qt::QueuedConnection);
                return;
            }
        }
    }
#endif
};

StreamPreviewWidget::StreamPreviewWidget(QWidget* parent, Start start)
    : VideoRenderWidget(parent), m_start(start), m_output(std::make_unique<Output>()) {
    connect(this, &VideoRenderWidget::viewChanged, this, &StreamPreviewWidget::syncOutput);
}

StreamPreviewWidget::~StreamPreviewWidget() {
#ifdef HAVE_STREAM_GPU_OUTPUT
    auto& out = *m_output;
    if (out.worker.joinable()) {
        { std::lock_guard guard(out.lock); out.stopping = true; }
        out.active.notify_one(); out.wake->signal();
        out.worker.join();
    }
#endif
}

quint64 StreamPreviewWidget::presentedFrames() const {
    auto frames = paintedPreviews();
#ifdef HAVE_STREAM_GPU_OUTPUT
    frames += m_output->presentedFrames.load(std::memory_order_relaxed);
#endif
    return frames;
}

void StreamPreviewWidget::submitFrame(const QImage& image) {
    m_output->latest = image;
    if (image.isNull() && m_output->qtFrame) { m_output->qtFrame = 0; clearFrame(); }
    syncOutput();
}

void StreamPreviewWidget::syncOutput() {
    auto& out = *m_output;
#ifdef HAVE_STREAM_GPU_OUTPUT
    if (out.starting) return;
#endif
    const bool visible = isVisible() && !window()->isMinimized();
    if (visible && out.topWindow != window()->windowHandle()) {
        QObject::disconnect(out.visibility);
        out.topWindow = window()->windowHandle();
        if (out.topWindow) {
            out.visibility = connect(out.topWindow, &QWindow::visibilityChanged, this, [this] { syncOutput(); }, Qt::QueuedConnection);
        }
    }
#ifdef HAVE_STREAM_GPU_OUTPUT
    if (out.useGpu) {
        const auto size = physicalViewportSize();
        const bool display = visible && !size.isEmpty() && (m_start == Start::OnShow || !out.latest.isNull());
        if (display && !out.worker.joinable()) {
            out.starting = true;
            setAttribute(Qt::WA_DontCreateNativeAncestors);
            setAttribute(Qt::WA_NativeWindow);
            if (!winId()) out.qtReason = "no native window";
            else {
                out.wake = std::make_unique<StreamGpuWake>();
                if (!out.wake->valid()) out.qtReason = "GPU wait unavailable";
                else {
                    try {
                        out.worker = std::thread([this] { m_output->run(this); });
                        DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "stream preview route id=%llu widget=%s backend=%s",
                            (unsigned long long)out.id, qPrintable(objectName()), StreamGpuOutput::name());
                    } catch (const std::system_error& error) {
                        out.qtReason = "renderer thread";
                        DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "stream preview thread failed id=%llu error=%s", (unsigned long long)out.id, error.what());
                    }
                }
            }
            if (!out.worker.joinable()) {
                out.useGpu = false;
                DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "stream preview could not start native output id=%llu reason=%s",
                    (unsigned long long)out.id, out.qtReason);
            }
            out.starting = false;
        }
        if (out.useGpu) {
            if (out.worker.joinable()) {
                const StreamGpuViewport view{uintptr_t(internalWinId()), size.width(), size.height(), display && bool(internalWinId()),
                    0, 0, 0, true, mirrored()};
                out.publish(view, view.visible ? out.latest : QImage{});
            }
            return;
        }
    }
#endif
    if (!visible || out.latest.isNull() || out.qtFrame == out.latest.cacheKey()) return;
    if (!out.loggedQt) {
        DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "stream preview route widget=%s backend=qt reason=%s",
            qPrintable(objectName()),
#ifdef HAVE_STREAM_GPU_OUTPUT
            out.qtReason
#else
            "not built"
#endif
        );
        out.loggedQt = true;
    }
    out.qtFrame = out.latest.cacheKey();
    setPreviewFrame(out.latest);
}

bool StreamPreviewWidget::event(QEvent* event) {
    const bool handled = VideoRenderWidget::event(event);
    if (!m_output) return handled;
    switch (event->type()) {
    case QEvent::Show:
#ifdef HAVE_STREAM_GPU_OUTPUT
        if (m_output->useGpu) {
            // Сначала Qt должен закончить show и создать/map нативную поверхность.
            QMetaObject::invokeMethod(this, [this] { syncOutput(); }, Qt::QueuedConnection); break;
        }
#endif
        [[fallthrough]];
    case QEvent::Hide: case QEvent::Resize:
        syncOutput(); break;
    case QEvent::ParentChange: case QEvent::WinIdChange: case QEvent::ScreenChangeInternal:
#if QT_VERSION >= QT_VERSION_CHECK(6, 6, 0)
    case QEvent::DevicePixelRatioChange:
#endif
        QMetaObject::invokeMethod(this, [this] { syncOutput(); }, Qt::QueuedConnection); break;
    default: break;
    }
    return handled;
}
