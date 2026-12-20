/* Тестовый USB Direct worker. Передаёт настоящие USB IPC-пакеты и придерживает хвост первого кадра. */
#pragma once
#include "../src/video_capture_buffer.h"
#if defined(Q_OS_LINUX) || defined(Q_OS_WIN)
#include "../src/usb_publish_link.h"
#endif
#include "../src/video_capture_protocol.h"
#include "../src/video_capture_source.h"
#include "../../../src/call/call_video_playout.h"
#include <QCoreApplication>
#include <QFile>
#include <QTimer>
#include <algorithm>
#include <atomic>
#include <cstring>

namespace StreamUsbCaptureFixture {
inline int run(const QString& endpoint, quint64 interruptFrame = 0, int frameRate = 30,
               VideoCaptureProtocol::UsbDropCause dropCause = VideoCaptureProtocol::UsbDropCause::UsbError, QSize size = {160, 96}) {
    using namespace VideoCaptureProtocol;
    QLocalSocket socket;
    Reader reader;
    VideoCaptureBuffer buffer;
    QTimer cadence, tail;
    std::array<quint64, UsbSlots> occupied{};
    std::array<quint16, 3> cuts{};
    const QByteArray id("uvc-usb:test-camera");
    const QString firstFrameGate = qEnvironmentVariable("UTUN_TEST_USB_FIRST_FRAME_GATE");
    quint64 generation = 0, number = 0, interrupted = 0;
    quint8 slot = 0, stripes = 1;
    qint32 w = 0, h = 0;
    qint64 pts = 0;
    bool first = true;
    auto devices = [&] {
        socket.write(packet(Devices, 0, [&](QDataStream& out) {
            out << true << QStringLiteral("Fixture USB Direct") << id << quint32(1) << quint8(VideoCaptureKind::Camera)
                << QSize() << qint32(size.width()) << qint32(size.height()) << qint32(frameRate);
        }));
        socket.write(packet(Devices, 0, [](QDataStream& out) { out << false; }));
    };
    auto sendStripe = [&](unsigned index) {
        const unsigned top = index ? cuts[index - 1] : 0, bottom = index + 1 == stripes ? h : cuts[index];
        const size_t stride = size_t(w) * 4;
        std::memset(buffer.data() + (size_t(slot) * h + top) * stride, 17 * index + number % 127, (bottom - top) * stride);
        std::atomic_thread_fence(std::memory_order_release);
        socket.write(packet(UsbStripe, generation, [&](QDataStream& out) { out << number << slot << pts << quint8(index) << stripes; }));
    };
    cadence.setTimerType(Qt::PreciseTimer); tail.setTimerType(Qt::PreciseTimer); tail.setSingleShot(true);
    QObject::connect(&tail, &QTimer::timeout, &socket, [&] {
        if (number == interrupted) socket.write(packet(UsbDrop, generation, [&](QDataStream& out) { out << number << slot << quint8(dropCause); }));
        else for (unsigned index = 1; index < stripes; ++index) sendStripe(index);
    });
    QObject::connect(&cadence, &QTimer::timeout, &socket, [&] {
        if (tail.isActive()) return;
        if (first && !firstFrameGate.isEmpty() && QFile::exists(firstFrameGate)) return;
        const auto free = std::find(occupied.begin(), occupied.end(), 0);
        if (free == occupied.end()) return;
        slot = quint8(free - occupied.begin()); *free = ++number; pts = call_video_playout_now_us();
        sendStripe(0);
        if (stripes > 1) {
            if (number == interruptFrame) interrupted = number;
            tail.start(first ? 150 : number == interrupted ? 100 : 5);
        }
        first = false;
    });
    QObject::connect(&socket, &QLocalSocket::connected, &socket, devices);
    QObject::connect(&socket, &QLocalSocket::disconnected, qApp, &QCoreApplication::quit);
    QObject::connect(&socket, &QLocalSocket::readyRead, &socket, [&] {
        if (!reader.read(socket, [&](quint8 type, quint64 revision, QDataStream& in) {
            if (type == Buffer) {
                QString name; quint32 bytes; in >> name >> bytes;
                return buffer.attach(name, bytes);
            }
            if (type == Refresh) { devices(); return true; }
            if (type == Quit) { QCoreApplication::quit(); return true; }
            if (type == UsbAck) {
                quint64 ack; quint8 index; in >> ack >> index;
                if (revision != generation) return true;
                if (index >= occupied.size() || occupied[index] != ack) return false;
                occupied[index] = 0; return true;
            }
            if (type != Configure) return false;
            bool enabled, cursor; QByteArray device; qint32 fps; quint8 kind, count;
            in >> enabled >> device >> w >> h >> fps >> kind >> cursor >> count;
            for (auto& cut : cuts) in >> cut;
            bool usbFpsPriority; qint32 outputFps;
            in >> usbFpsPriority >> outputFps;
            if (!in.atEnd()) {
                QString name; in >> name;
#if defined(Q_OS_LINUX) || defined(Q_OS_WIN)
                UsbPublishLink media;
                if (!media.attach(name)) return false;
                media.setState(UsbPublishLink::Fallback);
#endif
            }
            cadence.stop(); tail.stop(); generation = revision; occupied = {}; first = true;
            if (enabled) {
                if (device != id || fps != frameRate || !validStripes(device, w, h, count, cuts)) return false;
                if (outputFps < 1 || outputFps > fps) return false;
                stripes = std::max(quint8(1), count); cadence.start((1000 + outputFps - 1) / outputFps);
            }
            socket.write(packet(Stage, revision, [&](QDataStream& out) { out << (enabled ? QStringLiteral("running") : QStringLiteral("idle")); }));
            return true;
        })) QCoreApplication::exit(2);
    });
    socket.connectToServer(endpoint);
    return QCoreApplication::exec();
}
}
