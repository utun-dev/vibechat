/* Отдельный видеокурсор без звука и без таймера вывода плеера.
 * Receiver живёт до завершения worker. Вызывать drain() из GUI, удаление закрывает только свой viewer. */
#pragma once
#include "sync.h"
#include "../src/live_video_pixels.h"
#include <QThread>
#include <QSemaphore>
#include <mutex>

namespace Pose {
// Подготовить уменьшенный плотный NV12. false при ошибке преобразования.
bool pack(Frame& frame, const QImage& image);
// Восстановить предварительный просмотр кадра, переиспользуя конвертер этого ракурса.
QImage preview(const Frame& frame, LiveVideoRgbConverter& convert);

class Receiver final : public QThread {
    const QString group;
    const QByteArray source;
    const quint64 epoch;
    QSemaphore wake;
    std::mutex lock;
    std::deque<Frame> pending;
    void run() override;
public:
    Receiver(QString group, QByteArray source, quint64 epoch);
    ~Receiver() override;
    std::deque<Frame> drain(); // Забрать готовые кадры, не блокируя декодирование.
};
}
