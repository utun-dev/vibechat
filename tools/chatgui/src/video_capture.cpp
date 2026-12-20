#include "video_capture.h"
#include "video_capture_protocol.h"
#include "video_capture_buffer.h"
#include "../../../src/call/call_video_playout.h"
#include "debug_config.h"
#include <QCoreApplication>
#include <QLocalServer>
#include <QPointer>
#include <QProcess>
#include <QProcessEnvironment>
#include <QTimer>
#include <QUuid>
#include <atomic>
#include <cstring>
#include <utility>

using namespace VideoCaptureProtocol;

struct VideoCapture::Session : QObject {
    QPointer<VideoCapture> owner;
    QLocalServer server;
    QProcess process;
    QLocalSocket* socket = nullptr;
    QTimer watchdog;
    VideoCaptureBuffer buffer;
    uchar* pixels = nullptr;
    Reader reader;
    Usage usage;
    VideoCaptureDevices catalog; // Публикуется целиком только при получении конца снимка.
    VideoCaptureKind kind = VideoCaptureKind::Camera;
    bool cursor = true, stopping = false, forced = false;
    quint64 generation = 0;
    bool cameraControlsReady = false;
    quint64 cameraRequestSequence = 0, cameraRequest = 0;
    CameraControlResult cameraReply;
    bool enabled = false, retiring = false, failureReported = false, restartRequested = false, exiting = false;
    QByteArray device;
    int width = 640, height = 480, fps = 30, outputFps = 30;
    QString mediaLink;
    bool usbFpsPriority = false;
    QByteArray exposureBackup; // Живёт до подтверждённого возврата настроек, в том числе при смене generation.
    bool recoveringExposure = false; // После аварии тот же QProcess один раз запускает только возврат настроек.
    quint8 stripes = 0;
    std::array<quint16, 3> stripeY{};
    QImage usbPreview;
    quint64 usbFrame = 0, lastDroppedUsbFrame = 0;
    quint8 usbSlot = 0;
    qint64 usbPts = 0;
    unsigned nextStrip = 0;
    QString phase = QStringLiteral("launch");
    qint64 progressAt = 0, frameAt = 0, stopAt = 0, stopStarted = 0, stageAt = 0, workerPid = 0;

    explicit Session(VideoCapture* target, Usage use) : owner(target), usage(use) {
        server.setSocketOptions(QLocalServer::UserAccessOption);
        connect(&server, &QLocalServer::newConnection, this, [this] {
            auto* connection = server.nextPendingConnection();
            if (socket) { connection->abort(); connection->deleteLater(); return; }
            socket = connection; socket->setParent(this); socket->setReadBufferSize(MaxPacket + 4);
            server.close(); progressAt = call_video_playout_now_us();
            connect(socket, &QLocalSocket::readyRead, this, [this] {
                if (!reader.read(*socket, [this](quint8 type, quint64 revision, QDataStream& in) { return receive(type, revision, in); }))
                    fail(QStringLiteral("Invalid capture worker response"));
            });
            if (stopping || retiring) send(packet(Quit, generation));
            else {
                send(packet(Buffer, 0, [this](QDataStream& out) {
                    out << buffer.name() << capacity();
                }));
                // Для выбранной USB-камеры запускаем сенсор до инициализации Qt Multimedia.
                const bool usbFirst = enabled && directUsb(device);
                if (!usbFirst) send(packet(Refresh, generation));
                sendConfiguration();
                if (usbFirst) send(packet(Refresh, generation));
            }
        });
        process.setProcessChannelMode(QProcess::MergedChannels);
        connect(&process, &QProcess::started, this, [this] {
            if (recoveringExposure) {
                DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "USB exposure recovery started pid=%lld capture_pid=%lld",
                    (long long)process.processId(), (long long)workerPid);
                return;
            }
            workerPid = process.processId();
            DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "capture process started pid=%lld generation=%llu", (long long)workerPid,
                (unsigned long long)generation);
        });
        connect(&process, &QProcess::readyReadStandardOutput, this, [this] {
            const auto log = process.readAllStandardOutput().trimmed();
            for (const auto& line : log.split('\n')) {
                if (line.isEmpty()) continue;
                if (line.contains("[ERROR]")) DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "capture worker: %s", line.constData());
                else if (line.contains("[WARN]")) DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "capture worker: %s", line.constData());
                else if (line.contains("[DEBUG]")) DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "capture worker: %s", line.constData());
                else if (line.contains("[TRACE]")) DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "capture worker: %s", line.constData());
                else DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "capture worker: %s", line.constData());
            }
        });
        connect(&process, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
            if (error != QProcess::FailedToStart && !(error == QProcess::Crashed && (stopping || failureReported)))
                DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "capture process error pid=%lld generation=%llu code=%d reason=%s",
                    (long long)workerPid, (unsigned long long)generation, int(error), qUtf8Printable(process.errorString()));
            if (error == QProcess::FailedToStart) {
                if (recoveringExposure) {
                    DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "USB exposure recovery failed to start: %s", qPrintable(process.errorString()));
                    finishProcess(); return;
                }
                fail(QStringLiteral("Cannot start capture worker: %1").arg(process.errorString()));
                if (stopping) { stopping = false; stopAt = 0; if (owner) emit owner->stopped(); }
                if (retiring) deleteLater();
            }
        });
        connect(&process, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), this, [this](int code, QProcess::ExitStatus status) {
            if (recoveringExposure) {
                const auto elapsed = (long long)((call_video_playout_now_us() - stopStarted) / 1000);
                if (code || status != QProcess::NormalExit)
                    DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "USB exposure recovery failed exit=%d status=%d elapsed_ms=%lld", code, int(status), elapsed);
                else DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "USB exposure recovery completed elapsed_ms=%lld", elapsed);
                finishProcess(); return;
            }
            DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "capture process exited pid=%lld generation=%llu code=%d status=%d expected=%d forced=%d "
                "last_stage=%s stop_ms=%lld", (long long)workerPid, (unsigned long long)generation, code, int(status),
                stopping, forced, qPrintable(phase), stopStarted ? (long long)((call_video_playout_now_us() - stopStarted) / 1000) : 0);
            if (socket) { socket->disconnect(this); socket->deleteLater(); socket = nullptr; }
            server.close(); watchdog.stop();
            if (!exposureBackup.isEmpty() && (!exiting || forced || code || status != QProcess::NormalExit)) {
                // До повторного открытия камеры. У зависшего драйвера тот же ограниченный срок закрытия.
                DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "USB capture exited without exposure restore, starting control-only worker");
                recoveringExposure = true;
                stageAt = stopStarted = call_video_playout_now_us(); stopAt = stopStarted + 2000000;
                watchdog.start();
                process.start(QCoreApplication::applicationFilePath(), {QStringLiteral("--video-capture-worker"),
                    QString::fromLatin1(std::exchange(exposureBackup, {}).toHex()), QStringLiteral("restore-exposure")});
                return;
            }
            finishProcess();
        });
        watchdog.setInterval(250);
        connect(&watchdog, &QTimer::timeout, this, [this] {
            const qint64 now = call_video_playout_now_us();
            if (stopAt && now >= stopAt) {
                DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "capture stop timeout pid=%lld generation=%llu elapsed_ms=%lld "
                    "last_stage=%s stage_age_ms=%lld; killing worker", (long long)process.processId(),
                    (unsigned long long)generation, (long long)((now - stopStarted) / 1000), recoveringExposure ? "usb.restore" : qPrintable(phase),
                    (long long)((now - stageAt) / 1000));
                stopAt = 0;
                forced = true;
                if (!stopping && !retiring && !failureReported && !recoveringExposure) fail(QStringLiteral("Capture did not stop"));
                else process.kill();
            } else if (!stopping && !retiring && !failureReported && !recoveringExposure) {
                const bool frameTimeout = enabled && kind == VideoCaptureKind::Camera && now - frameAt >= 5000000;
                if (frameTimeout || (phase != "idle" && now - progressAt >= 5000000)) {
                    DEBUG_ERROR(DEBUG_CATEGORY_VIDEO,
                        "capture stalled generation=%llu kind=%u device=%s phase=%s operation_age_us=%lld frame_age_us=%lld",
                        (unsigned long long)generation, unsigned(kind), device.constData(), qPrintable(phase),
                        (long long)(now - progressAt), (long long)(now - frameAt));
                    fail(kind == VideoCaptureKind::Camera ? QStringLiteral("Camera stopped responding")
                        : QStringLiteral("Video capture stopped responding"), true);
                }
            }
        });
        // При выходе приложения не вызываем деструктор живого QProcess: он синхронно ждёт child.
        connect(qApp, &QCoreApplication::aboutToQuit, this, [this] {
            exiting = true; enabled = false; failureReported = true; restartRequested = false;
            // Последний event loop уже завершается. Даём Direct USB вернуть камере исходный режим экспозиции.
            if (!recoveringExposure && usbFpsPriority && directUsb(device) && socket && process.state() == QProcess::Running) {
                stop();
                if (!process.waitForFinished(2000))
                    DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "USB capture exit timeout pid=%lld stage=%s", (long long)workerPid, qPrintable(phase));
            }
            if (!recoveringExposure && process.state() != QProcess::NotRunning) {
                forced = true; process.kill();
                if (!exposureBackup.isEmpty()) process.waitForFinished(500);
            }
            if (recoveringExposure && !process.waitForFinished(2000)) {
                DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "USB exposure recovery timed out during exit");
                process.kill();
            }
            buffer.close(); pixels = nullptr;
        });
        QTimer::singleShot(0, this, [this] { if (!retiring && !generation && !failureReported) launch(); });
    }
    void finishProcess() {
        recoveringExposure = false; exposureBackup.clear(); watchdog.stop();
        const bool expected = stopping; stopping = false; stopAt = 0;
        if (owner && expected) emit owner->stopped();
        if (retiring) deleteLater();
        else if (restartRequested) {
            DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "capture restart after worker exit generation=%llu enabled=%d previous_frame_age_ms=%lld",
                (unsigned long long)generation, enabled, (long long)((call_video_playout_now_us() - frameAt) / 1000));
            restartRequested = false; launch();
        }
        else if (!expected && !failureReported) fail(QStringLiteral("Capture worker stopped unexpectedly"), true);
    }
    quint32 capacity() const { return usage == Usage::Call ? FrameBytes : MaxFrameBytes; }
    int rateLimit(VideoCaptureKind type) const {
        return usage == Usage::Stream && type == VideoCaptureKind::Camera ? VideoCaptureRate::High : VideoCaptureRate::Standard;
    }
    void launch() {
        if (exiting || process.state() != QProcess::NotRunning) return;
        server.close();
        reader = {}; catalog.clear(); failureReported = false; phase = QStringLiteral("launch");
        // Задержка при закрытии старого процесса не входит в ожидание первого кадра нового.
        progressAt = frameAt = stageAt = call_video_playout_now_us();
        if (!pixels) {
            if (!buffer.create(capacity())) {
                fail(QStringLiteral("Cannot allocate camera frame buffer: %1").arg(buffer.errorString())); return;
            }
            pixels = buffer.data();
        }
        const QString name = QStringLiteral("vibechat-camera-") + QUuid::createUuid().toString(QUuid::Id128);
        if (!server.listen(name)) { fail(QStringLiteral("Cannot create camera IPC: %1").arg(server.errorString())); return; }
        stopping = forced = false; stopAt = stopStarted = 0;
        const char* purpose = usage == Usage::Stream ? "stream" : usage == Usage::Recording ? "recording" : "call";
        DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "capture process starting generation=%llu usage=%s buffer_bytes=%u",
            (unsigned long long)generation, purpose, capacity());
        auto environment = QProcessEnvironment::systemEnvironment();
        if (debug_should_output(DEBUG_LEVEL_TRACE, DEBUG_CATEGORY_VIDEO)) environment.insert(QStringLiteral("UTUN_CAPTURE_TRACE"), QStringLiteral("1"));
        process.setProcessEnvironment(environment);
        process.start(QCoreApplication::applicationFilePath(), {QStringLiteral("--video-capture-worker"), server.fullServerName(),
            QString::fromLatin1(purpose)});
        watchdog.start();
    }
    void send(const QByteArray& data) {
        if (!socket || socket->state() != QLocalSocket::ConnectedState) return;
        if (socket->write(data) != data.size()) fail(QStringLiteral("Cannot write camera IPC"));
        socket->flush();
    }
    void sendConfiguration() {
        send(packet(Configure, generation, [this](QDataStream& out) {
            out << enabled << device << qint32(width) << qint32(height) << qint32(fps) << quint8(kind) << cursor << stripes;
            for (auto y : stripeY) out << y;
            out << usbFpsPriority << qint32(outputFps);
            if (!mediaLink.isEmpty()) out << mediaLink;
        }));
    }
    void invalidateCameraControls() {
        cameraRequest = 0; cameraReply = {};
        if (std::exchange(cameraControlsReady, false) && owner) emit owner->cameraControlsAvailabilityChanged();
    }
    bool canControlCamera(const QByteArray& id) const {
        return cameraControlsReady && enabled && device == id && socket && socket->state() == QLocalSocket::ConnectedState;
    }
    quint64 requestCameraControls(const QByteArray& id, quint32 control, qint32 value) {
        if (!canControlCamera(id)) {
            DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "camera controls request refused id=%s generation=%llu", id.constData(), (unsigned long long)generation);
            return 0;
        }
        const quint64 request = ++cameraRequestSequence;
        cameraRequest = request; cameraReply = {};
        send(packet(CameraControlRequest, generation, [&](QDataStream& out) { out << request << control << value; }));
        return cameraRequest == request ? request : 0;
    }
    void configure(const VideoCaptureConfig& config) {
        if (exiting) return;
        const auto& [active, id, w, h, rate, nextKind, showCursor, stripCount, boundaries, media, priority, requested] = config;
        const int target = requested ? requested : VideoCaptureRate::output(rate);
        if (stopping) { DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "capture configure refused while process is closing"); return; }
        if (!(usage == Usage::Call ? validSize(w, h) : validStreamSize(w, h)) || rate < 1 || rate > rateLimit(nextKind)
            || target < 1 || target > VideoCaptureRate::output(rate)
            || (target != rate && (usage != Usage::Stream || nextKind != VideoCaptureKind::Camera))
            || quint8(nextKind) > quint8(VideoCaptureKind::Screen) || !validStripes(id, w, h, stripCount, boundaries)
            || (directUsb(id) && (usage == Usage::Call || nextKind != VideoCaptureKind::Camera))
            || (usage == Usage::Call && nextKind != VideoCaptureKind::Camera)) {
            fail(QStringLiteral("Invalid capture source/size/frame rate")); return;
        }
        if (enabled == active && device == id && width == w && height == h && fps == rate && outputFps == target
            && kind == nextKind && cursor == showCursor && stripes == stripCount && stripeY == boundaries
            && mediaLink == media && usbFpsPriority == priority && !failureReported) return;
        usbFpsPriority = priority;
        kind = nextKind; cursor = showCursor;
        enabled = active; device = id; width = w; height = h; fps = rate; outputFps = target; ++generation;
        invalidateCameraControls();
        stripes = stripCount; stripeY = boundaries; mediaLink = media;
        usbPreview = {}; usbFrame = lastDroppedUsbFrame = 0; nextStrip = 0;
        progressAt = call_video_playout_now_us();
        frameAt = progressAt;
        if (recoveringExposure || (failureReported && process.state() != QProcess::NotRunning)) {
            restartRequested = active;
            DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "capture configuring after worker exit enabled=%d generation=%llu", active,
                (unsigned long long)generation);
            return;
        }
        stopStarted = active ? 0 : progressAt; stopAt = active ? 0 : progressAt + 1500000;
        DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "capture request generation=%llu enabled=%d size=%dx%d capture_fps=%d output_fps=%d device=%s",
            (unsigned long long)generation, active, w, h, rate, target, id.constData());
        if (process.state() == QProcess::NotRunning) { restartRequested = false; launch(); }
        if (socket) sendConfiguration();
    }
    void stop() {
        if (stopping) return;
        if (process.state() == QProcess::NotRunning) { enabled = false; ++generation; invalidateCameraControls(); return; }
        stopping = true; enabled = false; ++generation;
        invalidateCameraControls();
        stopStarted = call_video_playout_now_us(); stopAt = stopStarted + 1500000;
        DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "capture stop requested pid=%lld generation=%llu last_stage=%s deadline_ms=1500",
            (long long)process.processId(), (unsigned long long)generation, qPrintable(phase));
        watchdog.start(); send(packet(Quit, generation));
    }
    void shutdown() {
        owner = nullptr; retiring = true;
        if (process.state() == QProcess::NotRunning) { deleteLater(); return; }
        stop();
    }
    void fail(const QString& error, bool workerFault = false) {
        if (failureReported) return;
        failureReported = true; enabled = false; restartRequested = false; stopAt = 0;
        invalidateCameraControls();
        DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "capture failure pid=%lld generation=%llu last_worker_stage=%s reason=%s",
            (long long)workerPid, (unsigned long long)generation, qUtf8Printable(phase), qUtf8Printable(error));
        if (!forced && directUsb(device) && socket && socket->state() == QLocalSocket::ConnectedState && !stopping) {
            // Даже после ошибки публикации рабочий поток может штатно вернуть экспозицию.
            stopStarted = call_video_playout_now_us(); stopAt = stopStarted + 1500000;
            send(packet(Quit, generation));
        } else {
            forced = process.state() != QProcess::NotRunning;
            process.kill();
        }
        if (owner) emit owner->failed(error, workerFault && !mediaLink.isEmpty());
    }
    bool receive(quint8 type, quint64 revision, QDataStream& in) {
        if (type == UsbExposure) {
            QByteArray saved; in >> saved;
            if (usage == Usage::Call || saved.size() > 256 || in.status() != QDataStream::Ok || !in.atEnd()) return false;
            exposureBackup = saved;
            DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "USB exposure backup pending=%d generation=%llu", !saved.isEmpty(),
                (unsigned long long)revision);
        } else if (type == Devices) {
            bool hasDevice = false; in >> hasDevice;
            if (revision) return false;
            if (hasDevice) {
                VideoCaptureDevice device; quint32 modes = 0; quint8 kind = 0;
                in >> device.name >> device.id >> modes >> kind >> device.size;
                if (in.status() != QDataStream::Ok || modes > MaxDeviceModes || catalog.size() >= MaxDevices
                    || kind > quint8(VideoCaptureKind::Screen)) return false;
                device.kind = VideoCaptureKind(kind);
                for (quint32 j = 0; j < modes; ++j) {
                    qint32 w = 0, h = 0, rate = 0; in >> w >> h >> rate;
                    if (!(usage == Usage::Call ? validSize(w, h) : validStreamSize(w, h)) || rate < 1 || rate > rateLimit(device.kind)) return false;
                    device.modes.append({QSize(w, h), rate});
                }
                catalog.append(std::move(device));
            } else if (in.status() == QDataStream::Ok && in.atEnd()) {
                auto result = std::exchange(catalog, {});
                if (!stopping && !retiring && !failureReported && owner) emit owner->devicesChanged(result);
            }
        } else if (type == Stage) {
            QString next; in >> next;
            const qint64 now = call_video_playout_now_us();
            if (next != phase) stageAt = now;
            phase = next; progressAt = now;
            if (stopping) DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "capture closing pid=%lld generation=%llu stage=%s elapsed_ms=%lld",
                (long long)process.processId(), (unsigned long long)generation, qPrintable(phase), (long long)((now - stopStarted) / 1000));
            if (!stopping && !failureReported && revision == generation && next == "idle") stopAt = 0;
            if (owner && revision == generation && enabled && !failureReported && !cameraControlsReady
                && usage == Usage::Stream && directUsb(device) && next == "running") {
                cameraControlsReady = true; emit owner->cameraControlsAvailabilityChanged();
            }
        } else if (type == Heartbeat) {
            progressAt = call_video_playout_now_us();
        } else if (type == Error || type == UsbMediaError) {
            QString error; in >> error;
            if (revision == generation) fail(error, type == UsbMediaError);
        } else if (type == CameraControlReply) {
            quint64 request = 0; bool more = false; QString error; quint16 count = 0;
            in >> request >> more >> error >> count;
            if (usage != Usage::Stream || !request || count > MaxCameraControls || error.size() > MaxControlError || (more && !count)) return false;
            CameraControls controls;
            for (quint16 i = 0; i < count; ++i) {
                CameraControl control;
                if (!readCameraControl(in, control)) return false;
                controls.append(std::move(control));
            }
            if (in.status() != QDataStream::Ok || !in.atEnd()) return false;
            if (request != cameraRequest || revision != generation || !owner || !canControlCamera(device)) return true;
            if (cameraReply.controls.size() + count > MaxCameraControls) return false;
            cameraReply.controls.append(controls);
            if (!error.isEmpty()) cameraReply.error = error;
            if (!more) {
                auto result = std::exchange(cameraReply, {}); cameraRequest = 0;
                emit owner->cameraControlsReceived(request, result);
            }
        } else if (type == UsbStripe || type == UsbDrop) {
            if (!pixels || usage == Usage::Call) return false;
            quint64 frame = 0; quint8 slot = 0, index = 0, count = 0, cause = 0;
            qint64 pts = -1;
            in >> frame >> slot;
            if (type == UsbStripe) in >> pts >> index >> count;
            else in >> cause;
            if (in.status() != QDataStream::Ok || !in.atEnd() || !frame || slot >= UsbSlots || cause > quint8(UsbDropCause::DecodeOverrun)
                || (type == UsbStripe && (pts < 0 || !count || count > 4 || index >= count))) return false;
            const bool terminal = type == UsbDrop || index + 1 == count;
            auto ack = [&] {
                if (terminal) send(packet(UsbAck, revision, [&](QDataStream& out) { out << frame << slot; }));
            };
            if (!owner || !enabled || revision != generation || failureReported) { ack(); return true; }
            if (!directUsb(device)) return false;
            const auto reportDrop = [this, frame](VideoCaptureDropCause cause) {
                if (frame <= lastDroppedUsbFrame) return;
                lastDroppedUsbFrame = frame;
                if (owner) emit owner->frameDropped(frame, cause);
            };
            if (type == UsbDrop) {
                if (usbFrame == frame) { usbPreview = {}; usbFrame = 0; nextStrip = 0; }
                ack();
                reportDrop(cause == quint8(UsbDropCause::UsbError) ? VideoCaptureDropCause::UsbError : VideoCaptureDropCause::Other);
                return true;
            }
            if (count != (stripes ? stripes : 1)) return false;
            const qint64 now = call_video_playout_now_us();
            if (!index) {
                usbFrame = frame; usbSlot = slot; usbPts = pts; nextStrip = 0; usbPreview = {};
                if (count > 1 && pts <= now && now - pts <= VideoCaptureMaxFrameAgeUs) {
                    usbPreview = QImage(width, height, QImage::Format_RGB32);
                    if (usbPreview.isNull()) return false;
                }
            }
            if (usbFrame != frame || usbSlot != slot || usbPts != pts || nextStrip != index) return false;
            ++nextStrip;
            if (pts <= now && now - pts <= VideoCaptureMaxFrameAgeUs && (count == 1 || !usbPreview.isNull())) {
                const int top = index ? stripeY[index - 1] : 0;
                const int bottom = terminal ? height : stripeY[index];
                const auto* rows = pixels + (size_t(slot) * height + top) * width * 4;
                QImage image(width, bottom - top, QImage::Format_RGB32);
                if (image.isNull()) return false;
                std::atomic_thread_fence(std::memory_order_acquire);
                std::memcpy(image.bits(), rows, size_t(width) * (bottom - top) * 4);
                if (count > 1) std::memcpy(usbPreview.scanLine(top), image.constBits(), size_t(width) * (bottom - top) * 4);
                progressAt = frameAt = now;
                ack();
                if (stripes && owner) emit owner->stripeReady(image, frame, pts, index);
                if (terminal) {
                    auto preview = count > 1 ? std::move(usbPreview) : std::move(image);
                    usbFrame = 0; nextStrip = 0;
                    if (owner) emit owner->frameReady(preview, pts, 0);
                }
            } else {
                if (frame > lastDroppedUsbFrame) {
                    DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "USB IPC frame stale frame=%llu age_us=%lld",
                        (unsigned long long)frame, (long long)(now - pts));
                    usbPreview = {};
                    reportDrop(VideoCaptureDropCause::Other);
                }
                ack();
                if (terminal) { usbFrame = 0; nextStrip = 0; }
            }
        } else if (type == UsbPreview) {
            quint64 frame; quint8 slot, divisor; qint64 pts;
            in >> frame >> slot >> pts >> divisor;
            if (in.status() != QDataStream::Ok || !in.atEnd() || !frame || slot >= UsbSlots || pts < 0 || !pixels
                || (divisor != 1 && divisor != 2)) return false;
            const auto now = call_video_playout_now_us();
            QImage image;
            if (owner && revision == generation && enabled && !mediaLink.isEmpty() && pts <= now && now-pts <= VideoCaptureMaxFrameAgeUs) {
                if (width%divisor || height%divisor) return false;
                std::atomic_thread_fence(std::memory_order_acquire);
                const int w = width/divisor, h = height/divisor;
                image = QImage(pixels + size_t(slot)*height*width*4, w, h, w*4, QImage::Format_RGB32).copy();
                progressAt = frameAt = now;
            }
            send(packet(UsbAck, revision, [&](QDataStream& out){out << frame << slot;}));
            if (!image.isNull() && owner && revision == generation) emit owner->gpuPreview(image,pts);
        } else if (type == UsbProgress) {
            if (revision == generation && enabled && !mediaLink.isEmpty()) progressAt = frameAt = call_video_playout_now_us();
        } else if (type == DroppedFrame) {
            if (owner && enabled && revision == generation && !failureReported) emit owner->frameDropped(0, VideoCaptureDropCause::Other);
        } else if (type == Frame) {
            qint64 pts = -1, correction = 0; qint32 w = 0, h = 0; in >> pts >> correction >> w >> h;
            if (in.status() != QDataStream::Ok || pts < 0 || correction < 0
                || !(usage == Usage::Call ? validSize(w, h) : validStreamSize(w, h)) || !pixels) return false;
            const qint64 now = call_video_playout_now_us();
            const bool current = owner && enabled && revision == generation && !failureReported;
            if (current && pts <= now && now - pts <= VideoCaptureMaxFrameAgeUs) {
                QImage image(w, h, QImage::Format_RGB32);
                if (image.isNull()) return false;
                std::atomic_thread_fence(std::memory_order_acquire);
                std::memcpy(image.bits(), pixels, size_t(w) * h * 4);
                progressAt = frameAt = now;
                send(packet(Ack, revision));
                if (owner && enabled && revision == generation) {
                    if (!cameraControlsReady && usage == Usage::Stream && kind == VideoCaptureKind::Camera && !directUsb(device)) {
                        cameraControlsReady = true; emit owner->cameraControlsAvailabilityChanged();
                    }
                    if (owner && enabled && revision == generation) emit owner->frameReady(image, pts, correction);
                }
                return true;
            } else if (current) {
                DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "camera dropped stale frame age_us=%lld", (long long)(now - pts));
                if (owner) emit owner->frameDropped(0, VideoCaptureDropCause::Other);
            }
            send(packet(Ack, revision));
        } else return false;
        return true;
    }
};

VideoCapture::VideoCapture(QObject* parent, Usage usage) : QObject(parent), m(new Session(this, usage)) {}
VideoCapture::~VideoCapture() { m->shutdown(); }
void VideoCapture::configure(const VideoCaptureConfig& config) { m->configure(config); }
void VideoCapture::stop() { m->stop(); }
bool VideoCapture::closing() const { return m->stopping; }
bool VideoCapture::cameraControlsAvailable(const QByteArray& device) const { return m->canControlCamera(device); }
quint64 VideoCapture::requestCameraControls(const QByteArray& device, quint32 control, qint32 value) {
    return m->requestCameraControls(device, control, value);
}
void VideoCapture::refresh() {
    if (m->exiting || m->retiring) return;
    if (m->stopping || (m->failureReported && m->process.state() != QProcess::NotRunning)) {
        m->restartRequested = true;
        return;
    }
    if (m->process.state() == QProcess::NotRunning) m->launch();
    else m->send(packet(Refresh, m->generation));
}
