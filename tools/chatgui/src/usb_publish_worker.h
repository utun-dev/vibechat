/* Обработчик видео внутри процесса Direct USB. USB callbacks передают сжатые данные в три слота приёма, ожидания и обработки.
 * На Windows декодер JPEG пишет в одну поверхность, пока видеопоток забирает результаты AMF в порядке публикации.
 * В Low Latency на AMF допускаются два начатых кадра, ещё не начатый JPEG можно заменить при перегрузке.
 * Объект останавливают после Capture. preview вызывается из отдельного потока и может пропускать кадры. */
#pragma once
#include "usb_camera.h"
#include "usb_publish_link.h"
#include <QImage>

class UsbPublishWorker {
public:
    // Получатель резервирует свободный preview-слот и вызывает paint только при наличии места.
    // Ширина и высота RGB32 равны размерам захвата, делённым на divisor (1 или 2).
    using Paint = std::function<bool(QImage&)>;
    using Preview = std::function<void(UsbCamera::Frame, int divisor, const Paint& paint)>;
    // Запускает GPU и preview, stripes=0 для целого кадра, cuts — координаты границ полос.
    UsbPublishWorker(std::shared_ptr<UsbPublishLink> channel, unsigned stripes, std::array<int, 3> cuts, Preview preview);
    ~UsbPublishWorker();
    // Передаёт владение JPEG готовых строк [top, top+height) потоку GPU. Свежий полный кадр заменяет только ожидающий.
    void part(UsbCamera::Frame frame, int top, int height, std::vector<uint8_t> jpeg);
    // Отменяет незавершённый кадр при сбое UVC или переполнении входной очереди.
    void cancel(UsbCamera::Frame frame, UsbCamera::FrameResult reason);
    void rawRequired(); // Несовместимый restart-интервал, следующий кадр идёт через штатный RGB-выход.
private:
    struct Impl;
    std::unique_ptr<Impl> m;
};
