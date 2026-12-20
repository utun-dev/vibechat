/* Источник для тестовых worker-процессов: экран, камера, битые кадры и зависания на границах native lifecycle. */
#pragma once
#include "../src/video_capture_source.h"
#include "../../../src/call/call_video_playout.h"
#include <QTimer>
#include <QThread>
#include <QVideoFrameFormat>
#include <cstring>
#if QT_VERSION >= QT_VERSION_CHECK(6, 8, 0)
#include <QAbstractVideoBuffer>
class BlockedStreamFrame : public QAbstractVideoBuffer {
public:
    MapData map(QVideoFrame::MapMode) override { QThread::sleep(60); return {}; }

    QVideoFrameFormat format() const override { return {QSize(16, 16), QVideoFrameFormat::Format_BGRX8888}; }
};
#endif

class StreamCaptureFixture : public VideoCaptureSource {
    QTimer timer;
    QByteArray mode;
    bool cameraMode() const { return mode == "camera" || mode == "camera-fast" || mode == "camera-mjpeg-drop"; }
    bool started = false;
    unsigned frameNumber = 0;
    qint32 focus = 20;
    bool autofocus = true;
    VideoCaptureConfig selected; // camera-фикстура следует выбранным id/режиму, экранные сценарии сохраняют прежний кадр.
public:
    explicit StreamCaptureFixture(QByteArray testMode) : mode(std::move(testMode)) {
        timer.setSingleShot(!cameraMode());
        timer.setTimerType(Qt::PreciseTimer);
        connect(&timer, &QTimer::timeout, this, [this] {
#if QT_VERSION >= QT_VERSION_CHECK(6, 8, 0)
            if (mode == "convert") {
                QVideoFrame raw(std::make_unique<BlockedStreamFrame>()); raw.setStartTime(call_video_playout_now_us());
                emit frame(raw); return;
            }
#endif
            const bool badMjpeg = mode == "camera-mjpeg-drop" && ++frameNumber >= 8 && frameNumber <= 10;
            if (mode == "bad-frame" || badMjpeg) {
                const QSize size = badMjpeg ? QSize(selected.width, selected.height) : QSize(16, 16);
                QVideoFrame raw(QVideoFrameFormat(size, QVideoFrameFormat::Format_Jpeg));
                if (raw.map(QVideoFrame::WriteOnly)) { std::memset(raw.bits(0), 0, raw.mappedBytes(0)); raw.unmap(); }
                raw.setStartTime(call_video_playout_now_us()); emit frame(raw); return;
            }
            QSize size = cameraMode() ? QSize(selected.width, selected.height) : QSize(640, 360);
            QImage image(size, QImage::Format_RGB32);
            image.fill(focus == 80 ? Qt::green : selected.device == "fixture-blue" ? Qt::blue : Qt::red);
#if QT_VERSION >= QT_VERSION_CHECK(6, 8, 0)
            QVideoFrame raw(image);
#else
            QVideoFrame raw(QVideoFrameFormat(image.size(), QVideoFrameFormat::Format_BGRA8888));
            if (!raw.map(QVideoFrame::WriteOnly)) return;
            for (int row = 0; row < image.height(); ++row)
                std::memcpy(raw.bits(0) + row * raw.bytesPerLine(0), image.constScanLine(row), size_t(image.width()) * 4);
            raw.unmap();
#endif
            raw.setStartTime(call_video_playout_now_us()); emit frame(raw);
        });
    }

    ~StreamCaptureFixture() override { if (started && mode == "destroy") QThread::sleep(60); }

    VideoCaptureDevices devices(bool) override {
        if (mode == "camera-fast") {
            QList<StreamVideoMode> modes;
            for (int fps : {30, 60, 90, 120, 240, 480}) modes.append({QSize(160, 96), fps});
            return {{QStringLiteral("Test fast camera"), "fixture-fast", modes, VideoCaptureKind::Camera, {}}};
        }
        if (mode == "camera-mjpeg-drop")
            return {{QStringLiteral("Test MJPEG camera"), "fixture-mjpeg", {{QSize(320, 180), 15}}, VideoCaptureKind::Camera, {}}};
        if (mode == "camera" || mode == "source-defaults") {
            QList<StreamVideoMode> modes{{QSize(640, 360), 30}, {QSize(320, 180), 15}};
            if (mode == "camera") modes.append({QSize(640, 360), 60});
            VideoCaptureDevices devices{{QStringLiteral("Test red camera"), "fixture-red", modes, VideoCaptureKind::Camera, {}},
                {QStringLiteral("Test blue camera"), "fixture-blue", modes, VideoCaptureKind::Camera, {}},
                {QStringLiteral("Test unavailable camera"), "fixture-error", modes, VideoCaptureKind::Camera, {}},
                {QStringLiteral("Test screen"), "fixture-screen", {}, VideoCaptureKind::Screen, QSize(640, 360)}};
            if (mode == "source-defaults") {
                devices.back().size = QSize(1280, 720);
                devices.prepend({QStringLiteral("Camera without modes"), "fixture-no-modes", {}});
            }
            return devices;
        }
        return {{QStringLiteral("Isolated test screen"), "fixture", {}, VideoCaptureKind::Screen, QSize(640, 360)}};
    }

    bool start(const VideoCaptureConfig& config) override {
        if (config.device == "fixture-error") { emit error(QStringLiteral("Test camera is unavailable")); return false; }
        selected = config; started = true; frameNumber = 0;
        autofocus = true; focus = 20;
        timer.start(cameraMode() ? 1000 / config.fps : 1);
        return true;
    }

    void stop() override {
        timer.stop(); emit stage(QStringLiteral("screen.stop"));
        if (started && mode == "stop") QThread::sleep(60);
    }

    CameraControlResult cameraControls() override {
        if (mode != "camera") return {};
        return {{{1, "Autofocus", CameraControlKind::Toggle, CameraControlUnit::Native, autofocus, 0, 1, 1, true, {}},
            {2, "Focus", CameraControlKind::Integer, CameraControlUnit::Native, focus, 0, 100, 10, !autofocus, {}}}, {}};
    }

    QString setCameraControl(const CameraControl& control, qint32 value) override {
        if (control.id == 1) autofocus = value;
        else if (control.id == 2) focus = value;
        return {};
    }
};
