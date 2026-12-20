/* Захват камеры или дисплея в отдельном процессе. GUI управляет только IPC и собственными CPU-кадрами.
 * Все методы вызываются в GUI при работающем event loop. stop и деструктор не ждут аппаратное закрытие;
 * независимая сессия контролирует выход worker и завершает его при таймауте. main обрабатывает
 * --video-capture-worker до конфига, БД и single-instance. Поколение отсекает старые кадры/ошибки. */
#pragma once
#include <QObject>
#include <QImage>
#include <QList>
#include <array>
#include "camera_controls.h"
#include "stream_video_modes.h"

enum class VideoCaptureKind : quint8 { Camera, Screen };
/* Только значения: QScreen и аппаратные handles остаются в worker. */
struct VideoCaptureDevice {
    QString name; // Отображаемое имя устройства.
    QByteArray id; // Непрозрачный идентификатор Qt backend.
    QList<StreamVideoMode> modes; // Режимы камеры; Call ограничен Full HD, Stream — 4096 по каждой стороне.
    VideoCaptureKind kind = VideoCaptureKind::Camera; // Камера или дисплей.
    QSize size; // Исходные размеры экрана, пусто до выбора portal; камера использует modes.
};
using VideoCaptureDevices = QList<VideoCaptureDevice>;
constexpr qint64 VideoCaptureMaxFrameAgeUs = 250000; // Предел возраста кадра в микросекундах при конвертации и приёме GUI.
enum class VideoCaptureDropCause { Other, UsbError }; // UsbError — повреждение/обрыв MJPEG до выхода из Direct USB декодера.

struct VideoCaptureConfig {
    bool enabled = false; // false останавливает источник, сохраняя процесс для опроса устройств.
    QByteArray device; // Точный id из devicesChanged; автоматическая подмена источника запрещена.
    int width = 640, height = 480, fps = 30; // Камера: запрошенная частота; экран: предел IPC. Выдача всегда до 60 FPS.
    VideoCaptureKind kind = VideoCaptureKind::Camera;
    bool cursor = true; // Курсор screen; portal применяет значение только при открытии сессии.
    quint8 stripes = 0; // Прямой UVC: 0 — обычный кадр, 1..4 — выдача полос, при 1 после EOF.
    std::array<quint16, 3> stripeY{}; // Внутренние границы полос в строках полного кадра.
    QString mediaLink; // Отдельный канал битстрима публикации Direct USB. Пусто для передачи пикселей.
    bool usbFpsPriority = false; // Ограничить выдержку периодом кадра для Direct USB.
    int outputFps = 0; // Выдача до конвертации. 0 — частота захвата с обычным ограничением до 60 FPS.
    // После проверки Direct USB. Разметка полос и канал публикации меняют только обработку JPEG.
    bool sameCameraMode(const VideoCaptureConfig& other) const {
        return enabled && other.enabled && kind == VideoCaptureKind::Camera && other.kind == kind && device == other.device
            && width == other.width && height == other.height && fps == other.fps && outputFps == other.outputFps
            && usbFpsPriority == other.usbFpsPriority;
    }
    bool operator==(const VideoCaptureConfig&) const = default;
};

class VideoCapture : public QObject {
    Q_OBJECT
public:
    enum class Usage { Call, Stream, Recording }; // Только Stream открывает камеры >60 FPS. Recording сохраняет desktop размеры и экран.
    /* Создаёт сессию и откладывает запуск worker до event loop; без configure только опрашивает устройства. */
    explicit VideoCapture(QObject* parent = nullptr, Usage usage = Usage::Call);

    /* Отвязывает GUI-владельца и запрашивает асинхронный Quit; сессия сама дождётся выхода/убьёт зависший worker. */
    ~VideoCapture() override;

    /* Call принимает камеры Full HD, Stream/Recording — камеры и дисплеи до 4096. Stream-камера принимает запрос до 480 FPS.
     * Параметры проверяются и при enabled=false; повтор конфигурации без ошибки ничего не меняет.
     * После failed enabled=true допускает перезапуск; во время stop конфигурация отклоняется с WARN. */
    void configure(const VideoCaptureConfig& config);
    void stop(); // Запросить выход процесса; deadline 1.5 с не продлевается сообщениями worker. Повтор безопасен.
    bool closing() const; // true до подтверждённого выхода процесса после stop; GUI никогда не ждёт его синхронно.
    void refresh(); // Асинхронный опрос источников в worker; без capture-процесса запускает его заново.
    bool cameraControlsAvailable(const QByteArray& device) const; // Stream, точный id и открыт USB либо получен первый кадр Qt.

    // Возвращает id асинхронного запроса или 0 при недоступности. control=0 только читает список.
    quint64 requestCameraControls(const QByteArray& device, quint32 control = 0, qint32 value = 0);
signals:
    void cameraControlsAvailabilityChanged(); // Первый кадр или инвалидировано поколение системной камеры.
    void cameraControlsReceived(quint64 request, const CameraControlResult& result); // Только текущее поколение.

    /* Полный список устройств/режимов после опроса и при изменениях backend, независимо от enabled. */
    void devicesChanged(const VideoCaptureDevices& devices);

    /* Текущий свежий RGB32-кадр в собственной CPU-памяти GUI; image можно сохранить копированием QImage.
     * pts — монотонное время захвата в микросекундах (шкала call_video_playout_now_us), correction — накопленное
     * уменьшение опережения исходных PTS. Ack worker отправлен до сигнала, mapping больше не удерживается. */
    void frameReady(const QImage& image, qint64 pts, qint64 correction);

    // Независимое превью GPU-захвата, подтверждённый слот содержит копию полного кадра.
    void gpuPreview(const QImage& image, qint64 pts);
    // CPU-копия одной полосы прямого UVC. frame и pts общие для всех полос; index начинается с нуля.
    void stripeReady(const QImage& image, quint64 frame, qint64 pts, unsigned index);

    // Потерянный либо просроченный кадр. frame — номер Direct USB, 0 для системного захвата.
    void frameDropped(quint64 frame, VideoCaptureDropCause cause);

    /* Ошибка запуска/IPC/драйвера/параметров или watchdog: процесс останавливается, захват отключается.
     * Watchdog: отсутствие прогресса или кадров камеры около 5 с; неподвижному экрану достаточно heartbeat.
     * stop контролирует фактический выход процесса с deadline 1.5 с, проверка каждые 250 мс. */
    // usbMediaFault позволяет один раз запустить обычный захват после аварии/таймаута процесса аппаратной публикации.
    void failed(const QString& error, bool usbMediaFault);
    void stopped(); // Процесс фактически вышел, включая уничтожение Qt/TLS; перед этим повторный start запрещён.
private:
    struct Session;
    Session* m; // Независимый QObject с QPointer на владельца; после shutdown живёт до завершения worker/event loop.
};

/* Entry point дочернего процесса: argc=4, argv[2] — endpoint, argv[3] — call/stream/recording; создаёт QGuiApplication.
 * Вызывается до обычной инициализации приложения, конфига, БД и single-instance lock.
 * Возвращает код event loop; без HAVE_STREAM_CAPTURE или с неверным argc — 2. */
int video_capture_worker_main(int argc, char** argv);
