/* Снимок для очереди плеера. Оригинал DXGI остаётся в NV12 до вывода.
 * Для прозрачного слоя перехода и захвата RGB вызывается currentFrame() в GUI-потоке. */
#pragma once
#include <QImage>
#include <QMetaType>
#include <memory>

class VideoNv12;
struct VideoPicture {
    QImage rgb; // Готовый программный кадр или ленивый снимок NV12.
    std::shared_ptr<VideoNv12> nv12; // Независимая от пула декодера текстура в системной памяти.
    bool isNull() const { return !nv12 && rgb.isNull(); }
};
Q_DECLARE_METATYPE(VideoPicture)
