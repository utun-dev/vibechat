/* Аппаратная сессия Direct USB. После open и подготовки пулов только один поток вызывает allocate и write.
 * В AMF это поток JPEG, в VA-API — основной видеопоток. Владелец ждёт их завершения перед освобождением сессии.
 * Пулы декодера и энкодера принадлежат одному адаптеру. Пиксели JPEG остаются на устройстве. */
#pragma once
#include <QByteArray>
#include <QImage>
#include <QSize>
#include <QStringList>
#include <memory>
#include <span>
#include <vector>
extern "C" {
#include <libavutil/frame.h>
}

class UsbGpuVideo {
public:
    UsbGpuVideo();
    ~UsbGpuVideo();
    // Идентификаторы доступных локальных DRM/DXGI-адаптеров в порядке системы.
    static QStringList adapters();
    // adapter — DRM render node либо индекс DXGI. Возвращает ошибку, пустую при успехе.
    QString open(const QByteArray& adapter, QSize size);
    // Получить принадлежащий сессии NV12-пул для выходного размера. nullptr при ошибке.
    AVBufferRef* pool(QSize size);
    // Создаёт выходную поверхность из pool, освобождать av_frame_free после подачи в encoder.
    AVFrame* allocate(QSize size);
    // Декодирует один самостоятельный JPEG и пишет в строки [top,top+height) поверхности NV12 BT.709 limited.
    bool write(const std::vector<uint8_t>& jpeg, int width, int height, AVFrame& target, int top);
#ifdef Q_OS_WIN
    // Только поток JPEG между кадрами. Следующий write заново откроет AMF для своего размера.
    void resetJpegDecoders();
#endif
    QString error() const;
private:
    struct Impl;
    std::unique_ptr<Impl> m;
};

// Один экземпляр на поток предпросмотра. Ссылку на исходную поверхность удерживает вызывающий до возврата paint.
class UsbGpuPreview {
public:
    UsbGpuPreview();
    ~UsbGpuPreview();
    // Собирает RGB32 из полос одного устройства сверху вниз. Половинная ширина включает уменьшение 2×2
    // на GPU до чтения NV12, для этого оба размера полосы должны делиться на 4. Возвращает 0 либо код ошибки.
    int paint(std::span<const AVFrame* const> parts, QImage& image) {
        if (parts.empty() || !parts.front() || image.isNull() || image.format() != QImage::Format_RGB32) return AVERROR(EINVAL);
        const int divisor = parts.front()->width == image.width() ? 1 : 2;
        int rows = 0;
        for (const auto* part : parts) {
            if (!part || !part->hw_frames_ctx || part->width != image.width()*divisor || part->height <= 0
                || part->width%(2*divisor) || part->height%(2*divisor)) return AVERROR(EINVAL);
            rows += part->height/divisor;
        }
        if (rows != image.height()) return AVERROR(EINVAL);
        return readback(parts, image, divisor == 2);
    }
private:
    // Платформенное чтение проверенного набора полос, reduce включает уменьшение до передачи в память CPU.
    int readback(std::span<const AVFrame* const> parts, QImage& image, bool reduce);
    struct Impl;
    std::unique_ptr<Impl> m;
};
