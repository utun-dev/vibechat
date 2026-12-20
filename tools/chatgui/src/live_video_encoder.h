/* FFmpeg live encoder для звонков/трансляций: один worker последовательно вызывает все методы экземпляра.
 * open синхронно пробует реальный KEY и принудительный KEY (если backend умеет), затем открывает чистый контекст.
 * Профили звонка дополнительно проверяются по bitstream/декодированию, включая уровень и отсутствие B-кадров.
 * encode добавляет весь готовый выход в список. Асинхронный AMF для полос H.264/HEVC отдельно опрашивается
 * без подачи кадра. Для него, звонков и полосных кодеров QSV сверяет порядок входных PTS и возвращает capture PTS.
 * KEY data: config_length:4BE + decoder configuration + access unit; остальные — access unit (без заголовка uAV2-блока).
 * close/деструктор отбрасывают задержанный выход. Чтобы получить его, сначала вызвать encode с пустым image и finish=true.
 * Для AMF в звонках H.264, асинхронных полосах и при вводе поверхностей дожидается конца вывода, включая пробы. */
#pragma once
#include <QByteArray>
#include <QImage>
#include <QString>
#include <QStringList>
#include <QList>
#include <memory>
#include <cstdint>

/* Automatic — обычная трансляция; два явных профиля включают строгий bitstream-контракт звонка. */
struct AVBufferRef;
struct AVFrame;

enum class LiveVideoProfile { Automatic, H264ConstrainedBaseline, H265Main };
struct LiveVideoConfig {
    int width = 1280, height = 720,       /* Чётные размеры кодированного кадра, каждая сторона 16..4096. */
        fps = 30,                        /* Номинальная частота 1..60; encode сам не ограничивает подачу кадров. */
        bitrate = 2500000,               /* Целевой битрейт 64000..16000000 бит/с. */
        codec = 1,                       /* STREAM_MEDIA_H264/H265/VP9/AV1/H266, значения 1..5. */
        rotation = 0;                    /* Метаданные проверки профиля звонка; пиксели здесь не поворачиваются. */
    LiveVideoProfile profile = LiveVideoProfile::Automatic; /* Совместим с codec; явные профили только для H.264/H.265. */
    int level = 0, references = 0, vbvBits = 0; /* AVC/HEVC level_idc, число refs, VBV в битах; для звонка: level>0, refs=1, VBV>0.
                                               * В Automatic: level определяет encoder, refs=0 — его выбор, VBV=0 — bitrate/4. */
    int maxQp = -1;                       /* Потолок QP 0..51 либо -1 (выбор encoder); только H.264/H.265 Automatic. */
    QString backend;                      /* Пусто — перебор доступных; иначе точное имя FFmpeg encoder с учётом Backend. */
    bool manualKeyframes = false;         /* Полосы H.264/H.265/VP9/AV1: KEY только на запрошенном входном PTS. */
    bool fastPixelPreparation = false;    /* Для трансляций: libyuv для RGB32/NV12-масштабирования и RGB32 → NV12/I420. */
    /* Сравнивает все поля, включая выбранный backend. */
    bool operator==(const LiveVideoConfig&) const = default;
};
struct LiveEncodedFrame {
    QByteArray data;                      /* Владеет KEY payload или обычным access unit, максимум STREAM_MEDIA_MAX_FRAME. */
    uint64_t pts = 0;                     /* Исходный capture PTS в микросекундах, <=INT64_MAX. */
    bool key = false;                     /* Фактический KEY по выходному пакету encoder, не копия запроса key. */
};
struct LiveNv12Frame {
    QByteArray pixels; // Плотные плоскости Y + UV, по width байт на строку, SDR BT.709 limited.
    QSize size;
    bool isNull() const { return pixels.isEmpty(); }
};
class LiveVideoEncoder {
public:
    /* Ограничивает список имён encoder: Automatic — GPU/CPU, HardwareOnly — только GPU, SoftwareOnly — только CPU. */
    enum class Backend { Automatic, HardwareOnly, SoftwareOnly };
    static constexpr unsigned AsyncStripeFrames = 3; /* Предел незавершённых кадров на аппаратный полосный энкодер. */
    LiveVideoEncoder();
    ~LiveVideoEncoder();

    /* Сначала close прежнего контекста, затем валидация config и пробы encoder. true — готовый чистый контекст.
     * false — смотреть error; продолжать encode после неудачного open нельзя. Без FFmpeg всегда false. */
    // inputFrames — необязательный инициализированный FFmpeg hw_frames_ctx с NV12 на выбранном устройстве.
    bool open(const LiveVideoConfig& config, Backend backend = Backend::Automatic, AVBufferRef* inputFrames = nullptr);

    /* 64000..16000000 бит/с; true — обновлено для следующего кадра (только libx264 Automatic).
     * false — неверный битрейт либо требуется замена контекста; прежний контекст сохраняется. */
    bool setBitrate(int bitrate);

    /* Динамический QP доступен для H.264/H.265 Automatic: QSV либо AMF с опцией utun_qp_max. */
    bool canSetMaxQp() const;

    /* Запрашивает потолок 0..51 на следующей подаче кадра; false — ошибка/нет поддержки, причина записывается в error. */
    bool setMaxQp(int qp);

    /* Освобождает контекст, отбрасывает оставшиеся пакеты и очищает имя/ошибку/PTS. Повтор безопасен. */
    void close();

    /* Масштабирует image с сохранением пропорций/чёрными полями под config, подаёт capture pts<=INT64_MAX и забирает выход.
     * key — запрос KEY; backend без принудительных KEY (AMF) после первого кадра использует периодический GOP.
     * Пустое image только забирает выход; finish=true требует пустое image и завершает подачу потока (после него close/open).
     * output дополняется, не очищается; true допускает пустой выход. При false вход/часть выхода уже могли быть приняты. */
    bool encode(const QImage& image, uint64_t pts, bool key, QList<LiveEncodedFrame>& output, bool finish = false);

    // Подать NV12-поверхность согласованного пула без копии пикселей. Выход и семантика PTS как у encode.
    bool encodeSurface(const AVFrame& frame, uint64_t pts, bool key, QList<LiveEncodedFrame>& output);

    // Вариант для OBS. Вписывает NV12 с сохранением пропорций.
    bool encodeNv12(const LiveNv12Frame& frame, uint64_t pts, bool key, QList<LiveEncodedFrame>& output);
    static QImage previewNv12(const LiveNv12Frame& frame); // Только малое RGB-превью для открытого окна, не путь кодирования.

    /* Число входов, ожидающих выхода при отображении PTS (звонки, асинхронные полосы AMF и полосы QSV). */
    unsigned pendingFrames() const;

    /* Для открытого полосного энкодера нужно отдельно забирать выход, пока есть pendingFrames(). */
    bool asyncStripeOutput() const;

    /* Последняя ошибка; при отказе open — причины всех попыток с именами encoder и сообщениями FFmpeg.
     * Успешный encode/setMaxQp не обязан очищать её. */
    QString error() const;

    /* Имя FFmpeg encoder текущей/последней пробы; после close пусто, само по себе не означает успешный open. */
    QString name() const;

    /* ID кодеков с зарегистрированным encoder указанного Backend; без открытия/проверки GPU, без FFmpeg — пусто. */
    static QList<int> available(Backend backend = Backend::Automatic);

    /* Имена зарегистрированных FFmpeg encoder для codec и backend в порядке проб; без проверки устройства. */
    static QStringList registeredEncoders(int codec, Backend backend);

    /* Проверяет регистрацию точного FFmpeg encoder без открытия; без FFmpeg возвращает false. */
    static bool hasEncoder(const char* name);

    /* Имя протокольного codec 1..5; неизвестный ID возвращает пустую строку. */
    static QString codecName(int codec);
private:
    bool encodeInput(const QImage& image, const LiveNv12Frame* nv12, const AVFrame* surface, uint64_t pts, bool key, QList<LiveEncodedFrame>& output, bool finish);
    struct Impl;
    std::unique_ptr<Impl> m;              /* Единственный владелец codec, кадров, конвертера и таблицы ожидаемых PTS. */
};
