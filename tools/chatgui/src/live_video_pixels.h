/* Подготовка пикселей трансляции: вписывание RGB/NV12 и преобразования между RGB и YUV. */
#pragma once
#include <QImage>
struct AVFrame;
struct SwsContext;
struct LiveNv12Frame;

/* Вписывает изображение пропорционально с чёрными полями. Для RGB32 того же размера возвращает исходные пиксели.
 * fast — использовать libyuv для nearest-масштабирования RGB32, иначе Qt. Пустой результат при ошибке. */
QImage fitLiveRgb32(const QImage& image, QSize size, bool fast);

/* image — исходный Qt-кадр, dst — заранее выделенный доступный для записи буфер.
 * Матрица BT.601 для SMPTE170M и BT470BG, по умолчанию BT.709.
 * Возвращает число строк, 0 для неподдерживаемой пары форматов/размеров или отрицательную ошибку. */
int liveRgbTo420(const QImage& image, AVFrame& dst);

/* Масштабирует проверенный плотный NV12 в прямоугольник target (чётные origin и размер) внутри доступного для записи dst.
 * uvScratch переиспользуется для разделения U/V при выходе I420. Поля вне target не трогает.
 * Возвращает число строк, 0 для неподдерживаемого формата или отрицательную ошибку. */
int scaleLiveNv12(const LiveNv12Frame& input, AVFrame& dst, QRect target, QByteArray& uvScratch);

/* Выдаёт пиксели плеера в предварительно выделенный RGB-буфер. Экземпляр принадлежит одному video worker. */
class LiveVideoRgbConverter {
public:
    static constexpr bool useRgb32 = Q_BYTE_ORDER == Q_LITTLE_ENDIAN; // Порядок BGRA в памяти Qt RGB32 на little endian.
    LiveVideoRgbConverter() = default;
    LiveVideoRgbConverter(const LiveVideoRgbConverter&) = delete;
    LiveVideoRgbConverter& operator=(const LiveVideoRgbConverter&) = delete;
    ~LiveVideoRgbConverter();

    /* frame — кадр в RAM; image — отсоединённый RGB32 (little endian) или RGB888 той же ширины.
     * Пишет только frame.height строк начиная с top. Возвращает 0 либо отрицательную ошибку FFmpeg. */
    int convert(const AVFrame& frame, QImage& image, int top = 0);
    void reset(); // Освобождает состояние формата/цвета при смене потока.

private:
    struct Format {
        int width = 0, height = 0, source = -1, output = -1, matrix = 0, range = 0, transfer = 0;
        bool operator==(const Format&) const = default;
    } format;
    SwsContext* scale = nullptr;
    bool fastLogged = false, fastFailed = false;
};
