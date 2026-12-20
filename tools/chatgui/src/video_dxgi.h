/* Вывод Windows-плеера. Один аппаратный D3D11 device на окно. Декодер работает
 * в worker, swap chain и получение растрового снимка — только в GUI-потоке. */
#pragma once
#include "video_picture.h"
#include <QRectF>

struct AVCodecContext;
struct AVFrame;
class QRegion;
class QWidget;
class VideoDevice;

// Присоединить аппаратный декодер при поддержке формата. Без устройства остаётся software.
void videoEnableDecode(AVCodecContext* decoder, const std::shared_ptr<VideoDevice>& device);
// Сохранить NV12 независимо от поверхности декодера. bytes получает оценку с учётом выравнивания.
std::shared_ptr<VideoNv12> videoStage(const AVFrame* frame, size_t& bytes);
// Прочитать кадр в RGB32 для Qt. При ошибке возвращает пустое изображение.
QImage videoSnapshot(const VideoNv12& frame);
// Записать RGB24 прямо в слот RIFE длиной size.width()*size.height()*3 байт. При несовпадении размеров или ошибке вернёт false.
bool videoCopyRgb24(const VideoNv12& frame, QSize size, uchar* slot);

// Геометрия прозрачного слоя в координатах окна. Постер и видео занимают одну область.
struct VideoTransition {
    QRectF bounds; // Скруглённая рамка поверх рабочего стола.
    QImage poster; // Исходная карточка без поворота.
    qreal radius, edge, opacity, blend; // Радиус в пикселях Qt, яркость границы, непрозрачность и доля видео.
};

class VideoDxgi {
public:
    // Возвращает nullptr при отключённом DXGI или отсутствии аппаратного устройства.
    static std::unique_ptr<VideoDxgi> create();
    ~VideoDxgi();
    std::shared_ptr<VideoDevice> device() const; // Владелец устройства для worker.
    // Отобразить кадр с кнопками в окне. При отказе вызывающий возвращается к QWidget.
    bool present(QWidget* window, const VideoPicture& picture, QRectF target, int rotation,
                 const QImage& overlay, const QRegion& dirty, qint64 panelNs, const VideoTransition* transition = nullptr);
    // Подготовить прозрачную поверхность DWM для временного окна. При отказе остаётся Qt raster.
    bool attachLayer(QWidget* window);
    void releaseLayer(); // После перекрытия кадром основного окна или закрытия.
private:
    VideoDxgi();
    struct Impl;
    std::unique_ptr<Impl> m; // Ресурсы GUI, текстуры и очередь показа.
};
