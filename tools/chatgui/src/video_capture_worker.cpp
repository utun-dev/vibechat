#include "video_capture_source.h"
#include "video_capture_protocol.h"
#include "video_capture_buffer.h"
#include "call_video_capture_clock.h"
#include "call_video_cadence.h"
#include "call_camera_rate.h"
#include "../../../src/call/call_video_playout.h"
#include "debug_config.h"
#include <QGuiApplication>
#include <QTimer>
#include <QScopeGuard>
#include <QTransform>
#include <mutex>
#include <climits>
#include <algorithm>
#include <atomic>
#include <cstring>
#include <utility>
#ifdef Q_OS_WIN
#include <qt_windows.h>
#endif
#ifdef HAVE_STREAM_CAPTURE
#include "camera_controls_native.h"
#include <QCamera>
#include <QMediaDevices>
#include <QMediaCaptureSession>
#include <QVideoSink>
#include <QVariant>
#include <QScreenCapture>
#include <QScreen>
#include <QPixmap>
#include <QJsonArray>
#include <QJsonDocument>
#ifdef HAVE_USB_CAMERA
#include "usb_camera.h"
#include <future>
#ifdef HAVE_USB_GPU_VIDEO
#include "usb_publish_worker.h"
#endif
#endif
#ifdef UTUN_STREAM_PORTAL
#include "stream_portal_capture.h"
#endif
#if defined(UTUN_STREAM_X11_CURSOR) || defined(UTUN_STREAM_WIN_CURSOR)
#include "stream_screen_cursor.h"
#endif

using namespace VideoCaptureProtocol;
using CaptureUsage = VideoCapture::Usage;

QString VideoCaptureSource::setCameraControl(const CameraControl&, qint32) { return QStringLiteral("Camera controls are unavailable."); }

/* Все Qt/native объекты создаются и закрываются в главном потоке дочернего процесса. */
class QtVideoCaptureSource : public VideoCaptureSource {
    std::unique_ptr<QCamera> camera;
    std::unique_ptr<NativeCameraControls> controls;
    std::unique_ptr<QScreenCapture> screen;
    std::unique_ptr<QMediaCaptureSession> session;
    std::unique_ptr<QVideoSink> sink;
    std::unique_ptr<QMediaDevices> devicesMonitor; // Qt Multimedia нужен при опросе каталога, прямой USB запускается отдельно.
    QTimer grabTimer;
    QPointer<QScreen> selectedScreen;
    CallCameraRate rate;
    const bool streamCapture;
#ifdef UTUN_STREAM_PORTAL
    std::unique_ptr<StreamPortalCapture> portal;
#endif
#if defined(UTUN_STREAM_X11_CURSOR) || defined(UTUN_STREAM_WIN_CURSOR)
    std::unique_ptr<StreamScreenCursor> cursor;
#endif
    static QByteArray screenId(QScreen* selected) {
        int duplicate = 0;
        for (auto* item : QGuiApplication::screens()) {
            if (item == selected) break;
            if (item->name() == selected->name() && item->manufacturer() == selected->manufacturer()
                && item->model() == selected->model() && item->serialNumber() == selected->serialNumber()) ++duplicate;
        }
        return QJsonDocument(QJsonArray{selected->name(), selected->manufacturer(), selected->model(),
            selected->serialNumber(), duplicate}).toJson(QJsonDocument::Compact);
    }
    void fail(const QString& message) {
        DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "capture backend: %s", qUtf8Printable(message)); emit error(message);
    }
public:
    explicit QtVideoCaptureSource(bool publication) : streamCapture(publication) {
        auto watchScreen = [this](QScreen* item) {
            connect(item, &QScreen::geometryChanged, this, &VideoCaptureSource::devicesChanged);
            connect(item, &QScreen::physicalDotsPerInchChanged, this, &VideoCaptureSource::devicesChanged);
        };
        for (auto* item : QGuiApplication::screens()) watchScreen(item);
        connect(qGuiApp, &QGuiApplication::screenAdded, this, [this, watchScreen](QScreen* item) { watchScreen(item); emit devicesChanged(); });
        connect(qGuiApp, &QGuiApplication::screenRemoved, this, [this](QScreen* removed) {
            if (selectedScreen == removed) fail(QStringLiteral("Selected screen was disconnected"));
            emit devicesChanged();
        });
    }
    ~QtVideoCaptureSource() override { stop(); }
    VideoCaptureDevices devices(bool desktop) override {
        if (!devicesMonitor) {
            devicesMonitor = std::make_unique<QMediaDevices>();
            connect(devicesMonitor.get(), &QMediaDevices::videoInputsChanged, this, &VideoCaptureSource::devicesChanged);
        }
        VideoCaptureDevices result;
        for (const auto& device : QMediaDevices::videoInputs()) {
            VideoCaptureDevice entry{device.description(), device.id(), {}};
            for (const auto& format : device.videoFormats()) {
                const QSize size = format.resolution();
                if (desktop ? validStreamSize(size.width(), size.height()) : validSize(size.width(), size.height()))
                    stream_video_add_camera_modes(entry.modes, size, format.minFrameRate(), format.maxFrameRate(),
                        streamCapture ? VideoCaptureRate::High : VideoCaptureRate::Standard);
            }
            DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "capture camera enumerated device=%s modes=%lld desktop=%d high_fps=%d",
                device.id().constData(), (long long)entry.modes.size(), desktop, streamCapture);
            result.append(entry);
        }
        if (!desktop) return result;
        if (qEnvironmentVariableIsSet("WAYLAND_DISPLAY") || qEnvironmentVariable("XDG_SESSION_TYPE") == "wayland") {
            result.append({QStringLiteral("Screen (system selection)"), "portal", {}, VideoCaptureKind::Screen, {}});
        } else {
            for (auto* item : QGuiApplication::screens())
                result.append({item->name(), screenId(item), {}, VideoCaptureKind::Screen, item->size() * item->devicePixelRatio()});
        }
        return result;
    }
    bool start(const VideoCaptureConfig& config) override {
        emit stage(QStringLiteral("session.create"));
        session = std::make_unique<QMediaCaptureSession>(); sink = std::make_unique<QVideoSink>();
        session->setVideoSink(sink.get());
        connect(sink.get(), &QVideoSink::videoFrameChanged, this, &VideoCaptureSource::frame, Qt::DirectConnection);
        if (config.kind == VideoCaptureKind::Camera) {
            QCameraDevice selected;
            for (const auto& item : QMediaDevices::videoInputs()) if (item.id() == config.device) selected = item;
            if (selected.isNull()) { fail(QStringLiteral("Camera is unavailable")); return false; }
            camera = std::make_unique<QCamera>(selected);
            QCameraFormat best;
            for (const auto& format : selected.videoFormats()) {
                if (!stream_video_camera_supports(format.resolution(), format.minFrameRate(), format.maxFrameRate(),
                    {QSize(config.width, config.height), config.fps}, streamCapture ? VideoCaptureRate::High : VideoCaptureRate::Standard)) continue;
                if (best.isNull() || format.maxFrameRate() < best.maxFrameRate()) best = format;
            }
            if (best.isNull()) { fail(QStringLiteral("Selected camera mode is unavailable")); return false; }
#ifdef Q_OS_WIN
            if (config.fps > VideoCaptureRate::Standard) camera->setProperty("_vibechatRequestedCameraFps", config.fps);
#endif
            camera->setCameraFormat(best); session->setCamera(camera.get());
            if (streamCapture) controls = std::make_unique<NativeCameraControls>(*camera);
            connect(camera.get(), &QCamera::activeChanged, this, [this, id = config.device, fps = config.fps](bool active) {
                if (!active) { rate.restore(); fail(QStringLiteral("Camera capture stopped unexpectedly")); return; }
#ifdef Q_OS_WIN
                if (fps > VideoCaptureRate::Standard) {
                    const double negotiated = camera->property("_vibechatNegotiatedCameraFps").toDouble();
                    if (negotiated + 0.5 < fps) {
                        fail(QStringLiteral("Camera did not open the requested high frame rate (%1 FPS, negotiated %2)").arg(fps).arg(negotiated));
                        return;
                    }
                }
#else
                Q_UNUSED(fps);
#endif
                rate.activate(id);
            });
            connect(camera.get(), &QCamera::errorOccurred, this, [this](QCamera::Error, const QString& message) { fail(message); });
            DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "camera format id=%s size=%dx%d pixel_format=%d requested_fps=%d hardware_range=%.2f..%.2f",
                config.device.constData(), config.width, config.height, int(best.pixelFormat()), config.fps, best.minFrameRate(), best.maxFrameRate());
            emit stage(QStringLiteral("camera.start")); camera->start();
        } else {
#ifdef UTUN_STREAM_PORTAL
            if (config.device == "portal") {
                portal = std::make_unique<StreamPortalCapture>();
                connect(portal.get(), &StreamPortalCapture::frameReady, sink.get(), &QVideoSink::setVideoFrame);
                connect(portal.get(), &StreamPortalCapture::errorOccurred, this, &VideoCaptureSource::error);
                emit stage(QStringLiteral("portal.start")); portal->start(config.cursor); return true;
            }
#endif
            for (auto* item : QGuiApplication::screens()) if (screenId(item) == config.device) selectedScreen = item;
            if (!selectedScreen) { fail(QStringLiteral("Selected screen is unavailable")); return false; }
#if defined(UTUN_STREAM_X11_CURSOR) || defined(UTUN_STREAM_WIN_CURSOR)
            if (config.cursor) cursor = std::make_unique<StreamScreenCursor>(selectedScreen);
#endif
            if (QGuiApplication::platformName() == "xcb") {
                grabTimer.setTimerType(Qt::PreciseTimer);
                connect(&grabTimer, &QTimer::timeout, this, [this] {
                    QImage image = selectedScreen ? selectedScreen->grabWindow(0).toImage() : QImage();
                    if (image.isNull()) { grabTimer.stop(); fail(QStringLiteral("Screen capture failed")); return; }
#if QT_VERSION >= QT_VERSION_CHECK(6, 8, 0)
                    QVideoFrame raw(image);
#else
                    image = image.convertToFormat(QImage::Format_RGBA8888);
                    QVideoFrame raw(QVideoFrameFormat(image.size(), QVideoFrameFormat::Format_RGBA8888));
                    if (!raw.map(QVideoFrame::WriteOnly)) { fail(QStringLiteral("Screen frame mapping failed")); return; }
                    for (int row = 0; row < image.height(); ++row)
                        std::memcpy(raw.bits(0) + row * raw.bytesPerLine(0), image.constScanLine(row), size_t(image.width()) * 4);
                    raw.unmap();
#endif
                    raw.setStartTime(call_video_playout_now_us()); emit frame(raw);
                });
                emit stage(QStringLiteral("screen.start")); grabTimer.start(std::max(1, 1000 / config.fps));
            } else {
                screen = std::make_unique<QScreenCapture>(); screen->setScreen(selectedScreen); session->setScreenCapture(screen.get());
                connect(screen.get(), &QScreenCapture::errorOccurred, this,
                    [this](QScreenCapture::Error, const QString& message) { fail(message); });
                connect(screen.get(), &QScreenCapture::activeChanged, this,
                    [this](bool active) { if (!active) fail(QStringLiteral("Screen capture stopped unexpectedly")); });
                emit stage(QStringLiteral("screen.start")); screen->start();
            }
        }
        DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "capture started kind=%u source=%s size=%dx%d fps=%d cursor=%d",
            unsigned(config.kind), config.device.constData(), config.width, config.height, config.fps, config.cursor);
        return true;
    }
    bool prepareImage(QImage& image) override {
#if defined(UTUN_STREAM_X11_CURSOR) || defined(UTUN_STREAM_WIN_CURSOR)
        if (cursor) {
            emit stage(QStringLiteral("cursor.draw"));
            if (!cursor->draw(image)) { fail(QStringLiteral("Mouse cursor capture failed")); return false; }
        }
#else
        Q_UNUSED(image);
#endif
        return true;
    }
    CameraControlResult cameraControls() override {
        return controls && camera->isActive() ? controls->read() : CameraControlResult{{}, QStringLiteral("Camera controls are unavailable.")};
    }
    QString setCameraControl(const CameraControl& control, qint32 value) override {
        return controls && camera->isActive() ? controls->write(control, value) : VideoCaptureSource::setCameraControl(control, value);
    }
    void stop() override {
        controls.reset();
        if (!session && !sink && !camera && !screen) return;
        grabTimer.stop(); disconnect(&grabTimer, nullptr, this, nullptr);
        if (sink) disconnect(sink.get(), nullptr, this, nullptr);
#ifdef UTUN_STREAM_PORTAL
        if (portal) { emit stage(QStringLiteral("portal.destroy")); portal.reset(); }
#endif
        if (camera) { disconnect(camera.get(), nullptr, this, nullptr); emit stage(QStringLiteral("camera.stop")); camera->stop(); }
        if (screen) { disconnect(screen.get(), nullptr, this, nullptr); emit stage(QStringLiteral("screen.stop")); screen->stop(); }
        if (camera) { emit stage(QStringLiteral("camera-rate.restore")); rate.restore(); }
        if (session) { emit stage(QStringLiteral("session.destroy")); session.reset(); }
        if (camera) { emit stage(QStringLiteral("camera.destroy")); camera.reset(); }
        if (screen) { emit stage(QStringLiteral("screen.destroy")); screen.reset(); }
        if (sink) { emit stage(QStringLiteral("sink.destroy")); sink.reset(); }
#if defined(UTUN_STREAM_X11_CURSOR) || defined(UTUN_STREAM_WIN_CURSOR)
        cursor.reset();
#endif
        selectedScreen = nullptr;
    }
};

class VideoCaptureWorker : public QObject {
    struct Pending {
        std::mutex lock;
        QVideoFrame raw;
        qint64 arrival = 0;
        unsigned received = 0, replaced = 0; // Счётчики до ограничения частоты и RGB-конвертации.
        bool posted = false;
    };
    QLocalSocket socket;
    QTimer heartbeat;
    VideoCaptureBuffer buffer;
    uchar* pixels = nullptr;
    Reader reader;
    std::unique_ptr<VideoCaptureSource> source;
    std::shared_ptr<Pending> pending;
    QMetaObject::Connection captureConnection, errorConnection;
    CallVideoCaptureClock clock;
    CallVideoCadence cadence;
    quint64 generation = 0, inFlight = 0;
    bool sending = false;
    const bool desktop, publication;
    VideoCaptureConfig config;
    CameraControls cameraSnapshot;
    int width = 640, height = 480, fps = 30;
    qint64 lastPts = -1, reportAt = 0, convertMax = 0;
    unsigned frames = 0, paced = 0, mjpegDrops = 0;
#ifdef HAVE_USB_CAMERA
    struct UsbState {
        std::mutex lock;
        std::array<quint64, UsbSlots> occupied{};
        quint64 rawFrame = 0;
        unsigned writing = 0; // Индекс пишущего слота, только в потоке декодирования.
        unsigned frames = 0, usbErrors = 0, otherDrops = 0, paced = 0, reportFrames = 0, reportPaced = 0;
        quint64 reportInput = 0;
        qint64 reportAt = 0;
    };
    bool allowUsb = false;
    std::unique_ptr<UsbCamera::Input> usbCapture;
    quint64 usbSession = 0; // Физическое открытие камеры переживает смену generation получателя.
    std::shared_ptr<UsbState> usbState;

#ifdef HAVE_USB_GPU_VIDEO
    std::shared_ptr<UsbPublishLink> media;
    std::unique_ptr<UsbPublishWorker> gpu;
    unsigned mediaFrames = 0;
#endif
    void usbStart(const VideoCaptureConfig& selected) {
        const quint64 revision = generation;
        const auto state = usbState = std::make_shared<UsbState>();
        const unsigned count = selected.stripes ? selected.stripes : 1;
        const std::array<int,3> cuts{selected.stripeY[0], selected.stripeY[1], selected.stripeY[2]};
        const size_t frameBytes = size_t(selected.width) * selected.height * 4;
        auto publish = [this, state, revision](QByteArray data) {
            QMetaObject::invokeMethod(this, [this, state, revision, data = std::move(data)] {
                if (usbState == state && generation == revision) send(data);
            }, Qt::QueuedConnection);
        };
        UsbCamera::Output output;
        output.outputFps = selected.outputFps;
#ifdef HAVE_USB_GPU_VIDEO
        if (!selected.mediaLink.isEmpty()) {
            media = std::make_shared<UsbPublishLink>();
            if (!media->attach(selected.mediaLink)) {
                media.reset();
                send(packet(UsbMediaError, revision, [](QDataStream& out){out << QStringLiteral("Cannot attach USB video publisher");})); return;
            }
            mediaFrames = 0;
            auto preview = [this, state, revision, publish, frameBytes, w = selected.width, h = selected.height]
                (UsbCamera::Frame frame, int divisor, const UsbPublishWorker::Paint& paint) {
                unsigned slot = 0;
                {
                    std::lock_guard guard(state->lock);
                    while (slot < UsbSlots && state->occupied[slot]) ++slot;
                    if (slot == UsbSlots) return;
                    state->occupied[slot] = frame.number;
                }
                QImage image(pixels + slot * frameBytes, w/divisor, h/divisor, (w/divisor)*4, QImage::Format_RGB32);
                if (!paint(image)) {
                    std::lock_guard guard(state->lock); state->occupied[slot] = 0; return;
                }
                std::atomic_thread_fence(std::memory_order_release);
                publish(packet(UsbPreview, revision, [&](QDataStream& out) {
                    out << quint64(frame.number) << quint8(slot) << qint64(frame.pts) << quint8(divisor);
                }));
            };
            try { gpu = std::make_unique<UsbPublishWorker>(media, selected.stripes, cuts, std::move(preview)); }
            catch (const std::system_error& error) {
                DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "USB GPU worker thread unavailable: %s", error.what()); media->setState(UsbPublishLink::Fallback);
            }
            if (gpu) {
                output.jpeg = [this](UsbCamera::Frame f,int y,int h,std::vector<uint8_t> data){ gpu->part(f,y,h,std::move(data)); };
                output.useJpeg = [this]{ return media->state() != UsbPublishLink::Fallback; };
            }
        }
#endif
        output.acquire = [this, state, publish, revision, frameBytes](UsbCamera::Frame frame) -> uint8_t* {
#ifdef HAVE_USB_GPU_VIDEO
            if (gpu && media->state() != UsbPublishLink::Fallback) gpu->rawRequired();
#endif
            std::lock_guard<std::mutex> guard(state->lock);
            for (unsigned slot = 0; slot < UsbSlots; ++slot) {
                if (state->occupied[slot]) continue;
                state->occupied[slot] = frame.number; state->rawFrame = frame.number; state->writing = slot;
                DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "USB first frame=%llu pts=%lld slot=%u",
                    (unsigned long long)frame.number, (long long)frame.pts, slot);
                return pixels + slot * frameBytes;
            }
            if (state->otherDrops++ % 30 == 0) DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "USB capture slots busy, other_drops=%u", state->otherDrops);
            publish(packet(DroppedFrame, revision));
            return nullptr;
        };
        output.paced = [state](UsbCamera::Frame) { ++state->paced; };
        output.ready = [publish, state, count, revision](UsbCamera::Frame frame, unsigned strip) {
            std::atomic_thread_fence(std::memory_order_release);
            DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "USB strip ready frame=%llu pts=%lld stripe=%u/%u elapsed_us=%lld",
                (unsigned long long)frame.number, (long long)frame.pts, strip + 1, count, (long long)(call_video_playout_now_us() - frame.pts));
            publish(packet(UsbStripe, revision, [&](QDataStream& out) {
                out << quint64(frame.number) << quint8(state->writing) << qint64(frame.pts) << quint8(strip) << quint8(count);
            }));
        };
        output.finish = [this, publish, state, revision, fps = selected.fps, target = selected.outputFps]
                        (UsbCamera::Frame frame, UsbCamera::FrameResult result) {
            if (result == UsbCamera::FrameResult::Cancelled) return;
            if (result == UsbCamera::FrameResult::Complete) {
                if (++state->frames == 1) {
                    DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "USB first complete frame generation=%llu frame=%llu arrival_to_complete_us=%lld",
                        (unsigned long long)revision, (unsigned long long)frame.number, (long long)(call_video_playout_now_us() - frame.pts));
                    publish(packet(Stage, revision, [](QDataStream& out) { out << QStringLiteral("running"); }));
                }
                DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "USB frame complete frame=%llu pts=%lld elapsed_us=%lld",
                    (unsigned long long)frame.number, (long long)frame.pts, (long long)(call_video_playout_now_us() - frame.pts));
                const qint64 interval = frame.pts - state->reportAt;
                if (!state->reportAt || interval >= 1000000) {
                    if (state->reportFrames == 1) DEBUG_INFO(DEBUG_CATEGORY_VIDEO,
                        "USB first second requested_fps=%d input_fps=%.1f target_fps=%d output_fps=%.1f paced=%u",
                        fps, (frame.number - state->reportInput) * 1000000.0 / interval, target,
                        (state->frames - 1) * 1000000.0 / interval, state->paced - state->reportPaced);
                    if (state->reportAt) DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO,
                        "USB camera requested_fps=%d input_fps=%.1f output_fps=%.1f limit_fps=%d complete=%u usb_errors=%u other_drops=%u paced=%u",
                        fps, (frame.number - state->reportInput) * 1000000.0 / interval,
                        (state->frames - state->reportFrames) * 1000000.0 / interval, target,
                        state->frames, state->usbErrors, state->otherDrops, state->paced - state->reportPaced);
                    state->reportAt = frame.pts; state->reportInput = frame.number; state->reportFrames = state->frames;
                    state->reportPaced = state->paced;
                }
            } else {
#ifdef HAVE_USB_GPU_VIDEO
                if (gpu && frame.number != state->rawFrame) { gpu->cancel(frame, result); return; }
#endif
                const bool usbError = result == UsbCamera::FrameResult::UsbError;
                if (usbError) ++state->usbErrors;
                else ++state->otherDrops;
                const auto cause = usbError ? UsbDropCause::UsbError : UsbDropCause::DecodeOverrun;
                publish(packet(UsbDrop, revision, [&](QDataStream& out) {
                    out << quint64(frame.number) << quint8(state->writing) << quint8(cause);
                }));
            }
        };
        if (usbCapture) {
            usbCapture->redirect(count, cuts, std::move(output));
            DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "USB camera retained session=%llu generation=%llu stripes=%u media=%d",
                (unsigned long long)usbSession, (unsigned long long)revision, unsigned(selected.stripes), !selected.mediaLink.isEmpty());
            stage(QStringLiteral("usb.first_frame"));
            return;
        }
        usbSession = revision;
        stage(QStringLiteral("usb.open"));
        usbCapture = source->usbInput();
        if (!usbCapture) usbCapture = std::make_unique<UsbCamera::Capture>([this, id = selected.device]
            (uint8_t address, UsbCamera::ExposureBackup saved) {
            if (socket.state() != QLocalSocket::ConnectedState) return;
            QByteArray data;
            if (saved.mode) {
                QDataStream out(&data, QIODevice::WriteOnly);
                out << id << address << saved.mode << saved.time << saved.fixed;
            }
            send(packet(UsbExposure, generation, [&](QDataStream& out) { out << data; }));
        }, selected.usbFpsPriority);
        const auto error = usbCapture->start(selected.device.toStdString(), {selected.width, selected.height, selected.fps}, count,
            cuts, std::move(output), [this, revision](std::string what) {
                QMetaObject::invokeMethod(this, [this, revision, error = QString::fromStdString(what)] {
                    if (usbCapture && usbSession == revision)
                        send(packet(Error, generation, [&](QDataStream& out) { out << error; }));
                }, Qt::QueuedConnection);
            });
        if (error.empty()) stage(QStringLiteral("usb.first_frame"));
        else {
            usbCapture.reset(); usbState.reset();
            send(packet(Error, revision, [&](QDataStream& out) { out << QString::fromStdString(error); }));
        }
    }
#endif

    void send(const QByteArray& data) {
        if (socket.write(data) != data.size()) {
            DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "capture worker IPC write failed: %s", qPrintable(socket.errorString()));
            QCoreApplication::exit(2);
        }
        socket.flush(); // Стадия должна уйти до потенциально блокирующего вызова драйвера.
    }
    void stage(const QString& name) { send(packet(Stage, generation, [&](QDataStream& out) { out << name; })); }
    void enumerate() {
        if (socket.state() != QLocalSocket::ConnectedState) return;
        bool active = bool(pending);
#ifdef HAVE_USB_CAMERA
        active = active || bool(usbState);
#endif
        if (!active) stage(QStringLiteral("enumerate"));
        const auto started = call_video_playout_now_us();
        int64_t usbUs = 0;
#ifdef HAVE_USB_CAMERA
        // Qt остаётся в потоке приложения. У libusb собственный context и копия ID открытой камеры.
        const auto scanUsb = [openId = usbCapture ? config.device.toStdString() : std::string{}, &usbUs] {
            const auto begin = call_video_playout_now_us();
            auto result = UsbCamera::devices(openId);
            usbUs = call_video_playout_now_us() - begin;
            return result;
        };
        std::future<std::vector<UsbCamera::Device>> usb;
        if (desktop && allowUsb) {
            try { usb = std::async(std::launch::async, scanUsb); }
            catch (const std::system_error& error) {
                DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "USB enumeration thread unavailable, scanning after Qt: %s", error.what());
            }
        }
#endif
        const auto systemStart = call_video_playout_now_us();
        auto devices = source->devices(desktop);
        const auto systemUs = call_video_playout_now_us() - systemStart;
#ifdef HAVE_USB_CAMERA
        if (desktop && allowUsb) {
            for (const auto& camera : usb.valid() ? usb.get() : scanUsb()) {
                VideoCaptureDevice entry{QString::fromStdString(camera.name), QByteArray::fromStdString(camera.id), {}};
                for (const auto& mode : camera.modes)
                    if (publication || mode.fps <= VideoCaptureRate::Standard) entry.modes.append({QSize(mode.width, mode.height), mode.fps});
                if (!entry.modes.isEmpty()) devices.append(entry);
            }
        }
#endif
        if (devices.size() > MaxDevices) DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "capture catalog device limit count=%lld limit=%d",
            (long long)devices.size(), MaxDevices);
        for (qsizetype i = 0; i < std::min<qsizetype>(devices.size(), MaxDevices); ++i) {
            const auto& device = devices[i];
            const auto modes = std::min<qsizetype>(device.modes.size(), MaxDeviceModes);
            if (device.modes.size() > modes) DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "capture catalog mode limit source=%s count=%lld limit=%lld",
                device.id.constData(), (long long)device.modes.size(), (long long)modes);
            const auto bytes = packet(Devices, 0, [&](QDataStream& out) {
                out << true << device.name << device.id << quint32(modes) << quint8(device.kind) << device.size;
                for (qsizetype j = 0; j < modes; ++j) {
                    const auto& mode = device.modes[j];
                    out << qint32(mode.size.width()) << qint32(mode.size.height()) << qint32(mode.fps);
                }
            });
            if (bytes.size() > MaxPacket + 4) DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "capture catalog entry exceeds IPC budget bytes=%lld",
                (long long)bytes.size());
            else send(bytes);
        }
        send(packet(Devices, 0, [](QDataStream& out) { out << false; }));
        DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "capture catalog ready active=%d devices=%lld system_us=%lld usb_us=%lld total_us=%lld",
            active, (long long)devices.size(), (long long)systemUs, (long long)usbUs, (long long)(call_video_playout_now_us() - started));
        if (!active) stage(QStringLiteral("idle")); // Опрос во время запуска не подтверждает получение первого USB-кадра.
    }
    void stop() {
        stage(QStringLiteral("stop"));
        cameraSnapshot.clear();
#ifdef HAVE_USB_CAMERA
        if (usbCapture) {
            stage(QStringLiteral("usb.close"));
            usbState.reset(); usbCapture.reset();
        }
#ifdef HAVE_USB_GPU_VIDEO
        gpu.reset(); media.reset();
#endif
#endif
        disconnect(captureConnection); disconnect(errorConnection); source->stop();
        stage(QStringLiteral("frame.release")); pending.reset();
        DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "capture stopped generation=%llu", (unsigned long long)generation);
        stage(QStringLiteral("idle"));
    }
    void cameraControlRequest(quint64 revision, quint64 request, quint32 id, qint32 value) {
        bool ready = bool(pending);
#ifdef HAVE_USB_CAMERA
        ready |= bool(usbCapture);
#endif
        if (revision != generation || !config.enabled || config.kind != VideoCaptureKind::Camera || !ready) {
            DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "camera controls dropped request=%llu generation=%llu current=%llu device=%s",
                (unsigned long long)request, (unsigned long long)revision, (unsigned long long)generation, config.device.constData());
            return;
        }
        stage(id ? QStringLiteral("camera.controls.write") : QStringLiteral("camera.controls.read"));
        QString error;
        const auto control = std::find_if(cameraSnapshot.cbegin(), cameraSnapshot.cend(), [id](const CameraControl& item) { return item.id == id; });
        if (id && (control == cameraSnapshot.cend() || !control->accepts(value))) error = QStringLiteral("This camera value is not available.");
        CameraControlResult result;
#ifdef HAVE_USB_CAMERA
        if (usbCapture) result = usbCapture->controls(error.isEmpty() ? id : 0, value);
        else
#endif
        {
            if (id && error.isEmpty()) error = source->setCameraControl(*control, value);
            result = source->cameraControls();
        }
        if (result.controls.size() > MaxCameraControls) {
            result.controls.resize(MaxCameraControls);
            if (result.error.isEmpty()) result.error = QStringLiteral("Too many camera controls.");
        }
        cameraSnapshot = std::move(result.controls);
        if (error.isEmpty()) error = result.error;
        if (!error.isEmpty()) DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "camera controls failed device=%s generation=%llu id=0x%x requested=%d error=%s",
            config.device.constData(), (unsigned long long)generation, id, value, qUtf8Printable(error));
        else if (id) {
            const auto actual = std::find_if(cameraSnapshot.cbegin(), cameraSnapshot.cend(), [id](const CameraControl& item) { return item.id == id; });
            const auto readback = actual != cameraSnapshot.cend() ? QString::number(actual->value) : QStringLiteral("unavailable");
            DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "camera control applied device=%s generation=%llu id=0x%x requested=%d actual=%s",
                config.device.constData(), (unsigned long long)generation, id, value, qUtf8Printable(readback));
        } else DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "camera controls read device=%s generation=%llu count=%lld",
            config.device.constData(), (unsigned long long)generation, (long long)cameraSnapshot.size());

        constexpr qsizetype Batch = 3; // До 3 x 64 названий вариантов, включая 128 символов UTF-16 каждое, укладываются в MaxPacket.
        for (qsizetype start = 0; ; start += Batch) {
            const auto end = std::min(start + Batch, cameraSnapshot.size());
            const bool more = end < cameraSnapshot.size();
            send(packet(CameraControlReply, revision, [&](QDataStream& out) {
                out << request << more << (more ? QString() : error.left(MaxControlError)) << quint16(end - start);
                for (auto i = start; i < end; ++i) writeCameraControl(out, cameraSnapshot[i]);
            }));
            if (!more) break;
        }
        stage(QStringLiteral("running"));
    }
    void convert(std::shared_ptr<Pending> slot, quint64 revision) {
        if (slot != pending || revision != generation || sending) return;
        QVideoFrame raw; QImage image; qint64 arrival;
        auto release = qScopeGuard([this] { stage(QStringLiteral("frame.release")); });
        { std::lock_guard<std::mutex> guard(slot->lock);
          raw.swap(slot->raw); arrival = slot->arrival; slot->posted = false; }
        if (!raw.isValid()) return;
        const qint64 started = call_video_playout_now_us(), sourcePts = raw.startTime();
        if (clock.source >= 0 && sourcePts < clock.source)
            DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "camera clock reset source=%lld previous=%lld", (long long)sourcePts, (long long)clock.source);
        const qint64 pts = clock.map(sourcePts, arrival);
        if (pts <= lastPts || started - pts > VideoCaptureMaxFrameAgeUs) {
            DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "camera skips old frame age_us=%lld pts=%lld last=%lld",
                (long long)(started - pts), (long long)pts, (long long)lastPts);
            if (publication) send(packet(DroppedFrame, revision));
            return;
        }
        // Ограничиваем поток до дорогой конвертации и IPC; preview и TX получают выбранную частоту.
        if (!cadence.accept(pts)) { ++paced; return; }
        stage(QStringLiteral("convert"));
        image = raw.toImage();
        if (image.isNull()) {
            if (config.kind == VideoCaptureKind::Camera && raw.pixelFormat() == QVideoFrameFormat::Format_Jpeg) {
                if (!mjpegDrops++) DEBUG_WARN(DEBUG_CATEGORY_VIDEO,
                    "capture camera MJPEG frame conversion failed, dropping frame device=%s generation=%llu format=jpeg size=%dx%d",
                    config.device.constData(), (unsigned long long)revision, raw.width(), raw.height());
                if (publication) send(packet(DroppedFrame, revision));
                return; // Watchdog ждёт пригодный Frame, а не активность процесса.
            }
            DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "video frame conversion failed kind=%u raw=%dx%d",
                unsigned(config.kind), raw.width(), raw.height());
            send(packet(Error, generation, [](QDataStream& out) { out << QStringLiteral("Video frame conversion failed"); })); return;
        }
        if (!source->prepareImage(image)) return;
        if (config.kind == VideoCaptureKind::Camera && image.size() != QSize(width, height)) {
            DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "camera geometry changed requested=%dx%d actual=%dx%d", width, height, image.width(), image.height());
            send(packet(Error, generation, [](QDataStream& out) { out << QStringLiteral("Camera changed the selected resolution"); })); return;
        }
        if (desktop) {
#if QT_VERSION >= QT_VERSION_CHECK(6, 7, 0)
        if (raw.rotation() != QtVideo::Rotation::None) image = image.transformed(QTransform().rotate(static_cast<int>(raw.rotation())));
        if (raw.mirrored()) image = image.transformed(QTransform().scale(-1, 1));
#else
        if (raw.rotationAngle()) image = image.transformed(QTransform().rotate(raw.rotationAngle()));
#endif
        }
        if (config.kind == VideoCaptureKind::Screen) {
            const QSize size = stream_video_screen_size(image.size());
            if (size.isEmpty()) { send(packet(Error, generation, [](QDataStream& out) { out << QStringLiteral("Invalid screen size"); })); return; }
            if (image.size() != size) image = image.scaled(size, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
        }
        const int outputWidth = image.width(), outputHeight = image.height();
        if (!(desktop ? validStreamSize(outputWidth, outputHeight) : validSize(outputWidth, outputHeight))) {
            send(packet(Error, generation, [](QDataStream& out) { out << QStringLiteral("Invalid converted frame size"); })); return;
        }
        image = image.convertToFormat(QImage::Format_RGB32);
        const qint64 converted = call_video_playout_now_us();
        if (converted - pts <= VideoCaptureMaxFrameAgeUs) {
            if (mjpegDrops) {
                DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "capture camera MJPEG recovered device=%s generation=%llu dropped=%u",
                    config.device.constData(), (unsigned long long)revision, mjpegDrops);
                mjpegDrops = 0;
            }
            for (int row = 0; row < outputHeight; ++row)
                std::memcpy(pixels + size_t(row) * outputWidth * 4, image.constScanLine(row), size_t(outputWidth) * 4);
            std::atomic_thread_fence(std::memory_order_release);
            auto bytes = packet(Frame, generation, [&](QDataStream& out) {
                out << pts << qint64(clock.correction) << qint32(outputWidth) << qint32(outputHeight);
            });
            sending = true; inFlight = generation; lastPts = pts; send(bytes); ++frames;
        } else {
            DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "camera conversion exceeded frame age budget age_us=%lld", (long long)(converted - pts));
            if (publication) send(packet(DroppedFrame, revision));
        }
        stage(QStringLiteral("frame.release")); image = {}; raw = {}; release.dismiss(); stage(QStringLiteral("running"));
        convertMax = std::max(convertMax, call_video_playout_now_us() - started);
        if (started - reportAt >= 1000000) {
            unsigned received, replaced;
            {
                std::lock_guard<std::mutex> guard(slot->lock);
                received = std::exchange(slot->received, 0); replaced = std::exchange(slot->replaced, 0);
            }
            const double elapsed = (started - reportAt) / 1000000.0;
            DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "capture flow requested_fps=%d input_fps=%.1f output_fps=%.1f limit_fps=%d replaced=%u paced=%u "
                "convert_max_us=%lld age_us=%lld clock_correction_us=%lld",
                fps, received / elapsed, frames / elapsed, config.outputFps, replaced, paced,
                (long long)convertMax, (long long)(converted - pts), (long long)clock.correction);
            reportAt = started; convertMax = 0; frames = paced = 0;
        }
    }
    bool receive(quint8 type, quint64 revision, QDataStream& in) {
        if (type == Buffer) {
            QString name; quint32 capacity = 0; in >> name >> capacity;
            if (pixels) return false;
            if (capacity != (desktop ? MaxFrameBytes : FrameBytes) || !buffer.attach(name, capacity)) {
                DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "camera frame mapping failed: %s", qPrintable(buffer.errorString())); return false;
            }
            pixels = buffer.data();
        } else if (type == Refresh) enumerate();
        else if (type == Quit) { generation = revision; stop(); stage(QStringLiteral("process.exit")); QCoreApplication::quit(); }
        else if (type == CameraControlRequest) {
            quint64 request = 0; quint32 control = 0; qint32 value = 0;
            in >> request >> control >> value;
            if (!publication || !request || (!control && value) || in.status() != QDataStream::Ok || !in.atEnd()) return false;
            cameraControlRequest(revision, request, control, value);
        }
        else if (type == Ack) {
            if (sending && revision == inFlight) { sending = false; if (pending) convert(pending, generation); }
        } else if (type == UsbAck) {
            quint64 frame; quint8 slot; in >> frame >> slot;
            if (in.status() != QDataStream::Ok || !frame || slot >= UsbSlots) return false;
#ifdef HAVE_USB_CAMERA
            if (usbState && generation == revision) {
                std::lock_guard<std::mutex> guard(usbState->lock);
                if (usbState->occupied[slot] != frame) return false;
                usbState->occupied[slot] = 0;
            }
#endif
        } else if (type == Configure) {
            bool enabled = false, cursor = false; QByteArray device; qint32 w = 0, h = 0, rate = 0; quint8 kind = 0, stripes = 0;
            std::array<quint16, 3> boundaries{};
            in >> enabled >> device >> w >> h >> rate >> kind >> cursor >> stripes;
            for (auto& y : boundaries) in >> y;
            bool priority = false;
            qint32 target = 0;
            in >> priority >> target;
            QString mediaName;
            if (!in.atEnd()) in >> mediaName;
            if (!mediaName.isEmpty() && (!publication || !directUsb(device) || mediaName.size() > 1024)) return false;
            const bool camera = kind == quint8(VideoCaptureKind::Camera);
            const int limit = publication && camera ? VideoCaptureRate::High : VideoCaptureRate::Standard;
            if (in.status() != QDataStream::Ok || !(desktop ? validStreamSize(w, h) : validSize(w, h))
                || rate < 1 || rate > limit || target < 1 || target > VideoCaptureRate::output(rate)
                || (target != rate && (!publication || !camera))
                || !pixels || kind > quint8(VideoCaptureKind::Screen) || !validStripes(device, w, h, stripes, boundaries)
                || (directUsb(device) && (!desktop || !camera)) || (!desktop && !camera)) return false;
            generation = revision;
            const VideoCaptureConfig next{enabled, device, w, h, rate, VideoCaptureKind(kind), cursor, stripes, boundaries, mediaName, priority, target};
#ifdef HAVE_USB_CAMERA
            if (usbCapture && config.sameCameraMode(next)) {
                // Отсоединяем декодер до освобождения GPU. Слоты превью можно переиспользовать только после join.
                stage(QStringLiteral("usb.redirect"));
                usbCapture->redirect(1, {}, {});
#ifdef HAVE_USB_GPU_VIDEO
                gpu.reset(); media.reset();
#endif
                config = next;
                usbStart(config);
                return true;
            }
#endif
            stop(); width = w; height = h; fps = rate;
            config = next;
            clock = {}; cadence = CallVideoCadence(target); lastPts = -1;
            reportAt = call_video_playout_now_us(); convertMax = 0; frames = paced = mjpegDrops = 0;
            if (!enabled) { stage(QStringLiteral("idle")); return true; }
            stage(QStringLiteral("start"));
            if (directUsb(device)) {
#ifdef HAVE_USB_CAMERA
                if (allowUsb) { usbStart(config); return true; }
#endif
                send(packet(Error, revision, [](QDataStream& out) { out << QStringLiteral("Direct USB camera capture is unavailable"); }));
                return true;
            }
            pending = std::make_shared<Pending>();
            errorConnection = connect(source.get(), &VideoCaptureSource::error, this, [this, revision](const QString& error) {
                if (revision != generation) return;
                DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "camera backend: %s", qUtf8Printable(error));
                send(packet(Error, revision, [&](QDataStream& out) { out << error; }));
            }, Qt::QueuedConnection);
            captureConnection = connect(source.get(), &VideoCaptureSource::frame, this,
                [this, slot = pending, revision](const QVideoFrame& frame) {
                    if (!frame.isValid()) return;
                    const qint64 arrival = call_video_playout_now_us();
                    QVideoFrame previous; bool post;
                    { std::lock_guard<std::mutex> guard(slot->lock);
                      previous.swap(slot->raw); slot->raw = frame; slot->arrival = arrival;
                      ++slot->received; slot->replaced += previous.isValid();
                      post = !slot->posted; slot->posted = true; }
                    if (post) QMetaObject::invokeMethod(this, [this, slot, revision] { convert(slot, revision); }, Qt::QueuedConnection);
                }, Qt::DirectConnection);
            if (source->start(config)) stage(QStringLiteral("running"));
        } else return false;
        return true;
    }
public:
    explicit VideoCaptureWorker(std::unique_ptr<VideoCaptureSource> backend, CaptureUsage usage, bool usb)
        : source(std::move(backend)), desktop(usage != CaptureUsage::Call), publication(usage == CaptureUsage::Stream) {
#ifdef HAVE_USB_CAMERA
        allowUsb = usb;
#else
        Q_UNUSED(usb);
#endif
        connect(source.get(), &VideoCaptureSource::stage, this, &VideoCaptureWorker::stage);
        heartbeat.setInterval(1000);
        connect(&heartbeat, &QTimer::timeout, this, [this] {
            if (socket.state() != QLocalSocket::ConnectedState) return;
#ifdef HAVE_USB_GPU_VIDEO
            if (media) {
                const auto frames = media->counts().encoded;
                if (frames != mediaFrames) { mediaFrames = frames; send(packet(UsbProgress, generation)); }
            }
#endif
            send(packet(Heartbeat, generation));
        });
        heartbeat.start();
        connect(source.get(), &VideoCaptureSource::devicesChanged, this, &VideoCaptureWorker::enumerate);
        connect(&socket, &QLocalSocket::readyRead, this, [this] {
            if (!reader.read(socket, [this](quint8 type, quint64 revision, QDataStream& in) { return receive(type, revision, in); })) {
                DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "capture worker invalid command"); QCoreApplication::exit(2);
            }
        });
        connect(&socket, &QLocalSocket::disconnected, qApp, &QCoreApplication::quit);
        connect(&socket, &QLocalSocket::errorOccurred, this, [this](QLocalSocket::LocalSocketError) {
            DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "capture worker IPC: %s", qPrintable(socket.errorString())); QCoreApplication::exit(2);
        });
    }
    ~VideoCaptureWorker() override {
#ifdef HAVE_USB_CAMERA
        usbState.reset(); usbCapture.reset();
#endif
        disconnect(captureConnection); source->stop();
        stage(QStringLiteral("source.destroy")); source.reset();
        stage(QStringLiteral("frame.release")); pending.reset();
        stage(QStringLiteral("thread-resources.release"));
    }
    void connectTo(const QString& endpoint) { socket.connectToServer(endpoint); }
};

int video_capture_worker_run(const QString& endpoint, std::unique_ptr<VideoCaptureSource> source, CaptureUsage usage, bool usb) {
    VideoCaptureWorker worker(std::move(source), usage, usb); worker.connectTo(endpoint); return QCoreApplication::exec();
}
#endif

int video_capture_worker_main(int argc, char** argv) {
#ifdef HAVE_STREAM_CAPTURE
    QGuiApplication app(argc, argv); debug_config_init(); debug_set_level(DEBUG_LEVEL_INFO);
    debug_set_category_level(DEBUG_CATEGORY_VIDEO, qEnvironmentVariableIsSet("UTUN_CAPTURE_TRACE") ? DEBUG_LEVEL_TRACE : DEBUG_LEVEL_DEBUG);
#ifdef Q_OS_WIN
    const UINT codePage = GetACP();
    DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "capture worker Windows code_page=%u Qt=%s camera_errors=Unicode", codePage, qVersion());
#endif
    const QByteArray purpose = argc == 4 ? QByteArray(argv[3]) : QByteArray{};
#ifdef HAVE_USB_CAMERA
    if (purpose == "restore-exposure") {
        QByteArray id;
        quint8 address = 0;
        UsbCamera::ExposureBackup saved;
        QDataStream in(QByteArray::fromHex(argv[2]));
        in >> id >> address >> saved.mode >> saved.time >> saved.fixed;
        if (in.status() != QDataStream::Ok || !in.atEnd() || !directUsb(id) || !saved.mode) {
            DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "USB invalid exposure backup"); return 2;
        }
        DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "USB exposure recovery id=%s address=%u mode=%d", id.constData(), address, saved.mode);
        return UsbCamera::Capture::recover(id.toStdString(), address, saved) ? 0 : 1;
    }
#endif
    if (purpose != "stream" && purpose != "call" && purpose != "recording") {
        DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "capture worker endpoint/usage missing"); return 2;
    }
    const auto usage = purpose == "stream" ? CaptureUsage::Stream : purpose == "recording" ? CaptureUsage::Recording : CaptureUsage::Call;
    return video_capture_worker_run(QString::fromLocal8Bit(argv[2]), std::make_unique<QtVideoCaptureSource>(usage == CaptureUsage::Stream), usage, true);
#else
    Q_UNUSED(argc); Q_UNUSED(argv); return 2;
#endif
}
