/* IPC GUI <-> video capture worker: QLocalSocket передаёт QDataStream Qt_5_15, пиксели лежат в VideoCaptureBuffer.
 * Пакет: quint32 длины тела, quint8 Type, quint64 поколения конфигурации, затем поля конкретного типа.
 * Worker пишет один RGB32-кадр и посылает Frame; до Ack его пиксели не меняются, в том числе при Configure.
 * Получатель копирует/отбрасывает кадр и подтверждает его поколение; shared mutex между процессами нет. */
#pragma once
#include <QDataStream>
#include <QLocalSocket>
#include <QByteArray>
#include <QSet>
#include <array>
#include <functional>
#include "camera_controls.h"

namespace VideoCaptureProtocol {
/* GUI -> worker: Configure(bool,QByteArray device,qint32 w/h/fps,quint8 kind,bool cursor,quint8 stripes,quint16 y[3],
 * bool usbFpsPriority,qint32 outputFps[,QString mediaLink]), Quit(), Ack(),
 * Buffer(QString name,quint32 capacity), Refresh(). Worker -> GUI:
 * Devices(bool hasDevice[,name,id,count_modes,quint8 kind,QSize,modes(w,h,fps)]), Frame(qint64 pts/correction,qint32 w/h),
 * Stage/Error(QString), Heartbeat(), DroppedFrame() без удерживаемого слота. Пустой Devices завершает снимок каталога.
 * Direct USB передаёт сжатое видео через mediaLink. UsbProgress() подтверждает захват независимо от видимости окна.
 * UsbExposure(QByteArray) сохраняет резерв временных настроек до SET_CUR. Пустой резерв означает возврат настроек.
 * UsbPreview(quint64 frame,quint8 slot,qint64 pts,quint8 divisor) публикует RGB32 в начале полноразмерного слота.
 * Ширина и высота делятся на divisor (1 или 2), строки без отступов. Получатель освобождает слот через UsbAck.
 * Usage выбирается аргументом запуска.
 * Buffer/Devices используют поколение 0; остальные — поколение конфигурации/подтверждаемого кадра. */
enum Type : quint8 { Configure = 1, Quit, Ack, Devices, Frame, Stage, Error, Buffer, Heartbeat, Refresh, UsbStripe, UsbDrop, UsbAck,
    CameraControlRequest, CameraControlReply, DroppedFrame, UsbProgress, UsbPreview, UsbMediaError, UsbExposure };
enum class UsbDropCause : quint8 { UsbError, DecodeOverrun };
constexpr quint32 FrameBytes = 1920 * 1080 * 4; /* Буфер Call; Stream согласует буфер до MaxFrameBytes. */
constexpr quint32 MaxFrameBytes = 4096u * 4096u * 4u; /* Проверяемый верхний предел RGB32. */
constexpr quint32 MaxPacket = 65536;           /* Максимум тела IPC-пакета, без префикса длины. */
constexpr unsigned UsbSlots = 2;               /* Каждый слот содержит плотно упакованный RGB32 всего кадра. */
constexpr int MaxDevices = 128, MaxDeviceModes = 4096; // Один пакет Devices на устройство, включая все его режимы.
constexpr int MaxCameraControls = 128, MaxCameraOptions = 64, MaxControlString = 128, MaxControlError = 512;

/* CameraControlRequest(quint64 request, quint32 id, qint32 value); id=0 только читает.
 * CameraControlReply(quint64 request, bool more, QString error, quint16 count, controls...).
 * Разбивает snapshot по целым контролам, чтобы не увеличивать MaxPacket для остальных сообщений. */
inline void writeCameraControl(QDataStream& out, const CameraControl& control) {
    out << control.id << control.label.left(MaxControlString) << quint8(control.kind) << quint8(control.unit)
        << control.value << control.minimum << control.maximum << control.step << control.writable << quint8(control.choices.size());
    for (const auto& option : control.choices) out << option.value << option.label.left(MaxControlString);
}

inline bool readCameraControl(QDataStream& in, CameraControl& control) {
    quint8 kind = 0, unit = 0, count = 0;
    in >> control.id >> control.label >> kind >> unit >> control.value >> control.minimum >> control.maximum
        >> control.step >> control.writable >> count;
    if (in.status() != QDataStream::Ok || !control.id || control.label.isEmpty() || control.label.size() > MaxControlString
        || kind > quint8(CameraControlKind::Choice) || unit > quint8(CameraControlUnit::ExposureLog2Seconds)
        || control.step <= 0 || control.minimum > control.maximum || count > MaxCameraOptions
        || (kind == quint8(CameraControlKind::Choice) ? !count : count != 0)) return false;
    control.kind = CameraControlKind(kind); control.unit = CameraControlUnit(unit);
    QSet<qint32> values;
    for (quint8 i = 0; i < count; ++i) {
        CameraControlOption option;
        in >> option.value >> option.label;
        if (in.status() != QDataStream::Ok || option.label.size() > MaxControlString || values.contains(option.value)) return false;
        values.insert(option.value); control.choices.append(std::move(option));
    }
    return true;
}

inline bool directUsb(const QByteArray& id) { return id.startsWith("uvc-usb:"); }

/* В USB-пакетах (quint64 frame, quint8 slot) всегда предшествуют данным.
 * UsbStripe продолжает (qint64 pts, quint8 index, quint8 count), UsbDrop содержит quint8 UsbDropCause, UsbAck — только frame/slot.
 * Worker пишет один раз в строки кадра. UsbAck возвращает весь слот после получения последней полосы или UsbDrop. */
inline bool validStripes(const QByteArray& id, int width, int height, unsigned count, const std::array<quint16, 3>& y) {
    if (count && (!directUsb(id) || count > 4)) return false;
    if (directUsb(id) && quint64(width) * height * 4 * UsbSlots > MaxFrameBytes) return false;
    unsigned previous = 0;
    for (unsigned i = 0; i < y.size(); ++i) {
        if (i + 1 < count) {
            if (y[i] % 2 || y[i] < previous + 16 || y[i] + 16 > height) return false;
            previous = y[i];
        } else if (y[i]) return false;
    }
    return true;
}

/* Чётные размеры от 16: длинная сторона <=1920, короткая <=1080; учитывает обе ориентации и YUV420. */
inline bool validSize(int width, int height) {
    return width >= 16 && height >= 16 && width <= 1920 && height <= 1920
        && (width <= 1080 || height <= 1080) && !(width % 2) && !(height % 2);
}

/* Полный диапазон трансляции; произведение безопасно вычисляется после этой проверки. */
inline bool validStreamSize(int width, int height) {
    return width >= 16 && height >= 16 && width <= 4096 && height <= 4096 && !(width % 2) && !(height % 2);
}

/* Сериализует пакет, синхронно вызывая write для его дополнительных полей; размер/содержимое полей не проверяет.
 * Вызывающий должен уложить тело в MaxPacket и обеспечить схему Type; пиксели сюда не включаются. */
inline QByteArray packet(Type type, quint64 generation, const std::function<void(QDataStream&)>& write = {}) {
    QByteArray result;
    QDataStream out(&result, QIODevice::WriteOnly); out.setVersion(QDataStream::Qt_5_15);
    out << quint32(0) << quint8(type) << generation;
    if (write) write(out);
    out.device()->seek(0); out << quint32(result.size() - 4);
    return result;
}

/* Один Reader на соединение, вызовы сериализуются в его потоке. После ошибки соединение закрыть,
 * для нового соединения создать/присвоить пустой Reader; автоматического восстановления framing нет. */
class Reader {
    QByteArray pending;  /* Неполный префикс длины либо неполное тело текущего пакета. */
    quint32 length = 0;  /* 0 — читается четырёхбайтовый префикс; иначе ожидаемая длина тела (9..MaxPacket). */
public:
    /* Читает доступные данные, сохраняя неполный пакет до следующего вызова. consume вызывается синхронно
     * после Type/generation и должен прочесть все остальные поля и вернуть true; stream заимствуется на вызов.
     * true — полные пакеты приняты либо нужны ещё байты; false — длина, consume, статус stream или лишние поля неверны. */
    bool read(QLocalSocket& socket, const std::function<bool(quint8, quint64, QDataStream&)>& consume) {
        while (socket.bytesAvailable()) {
            const qsizetype wanted = length ? length : 4;
            pending += socket.read(wanted - pending.size());
            if (pending.size() != wanted) return true;
            QDataStream in(pending); in.setVersion(QDataStream::Qt_5_15);
            if (!length) {
                in >> length; pending.clear();
                if (length < 9 || length > MaxPacket) return false;
            } else {
                quint8 type; quint64 generation; in >> type >> generation;
                bool valid = consume(type, generation, in) && in.status() == QDataStream::Ok && in.atEnd();
                pending.clear(); length = 0;
                if (!valid) return false;
            }
        }
        return true;
    }
};
}
