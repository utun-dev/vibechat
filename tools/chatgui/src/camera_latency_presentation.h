/* Счётчик отрисованных рабочим столом номеров кадров. Не читает пиксели вне метки.
 * На Windows start запускает наблюдатель выбранного монитора без ожидания в GUI;
 * на других платформах read возвращает Unavailable. */
#pragma once
#include <QtGlobal>
#include <memory>

class QWidget;

class CameraLatencyPresentation {
public:
    enum Status { Unavailable, Starting, Ready };
    struct Snapshot {
        Status status = Unavailable;
        quint64 displayed = 0, coalesced = 0;
        qint64 lastTag = 0; // Монотонная метка последнего считанного номера, 0 пока не найден.
    };
    CameraLatencyPresentation() = default;
    ~CameraLatencyPresentation();
    CameraLatencyPresentation(const CameraLatencyPresentation&) = delete;
    CameraLatencyPresentation& operator=(const CameraLatencyPresentation&) = delete;
    void start(const QWidget& preview); // GUI; геометрия preview должна оставаться неизменной до stop.
    void notePainted(quint16 id); // GUI сообщает последний номер, действительно нарисованный в метке.
    void stop(); // Не ждёт драйвер, фоновый поток освобождает свои ресурсы независимо.
    Snapshot read() const;
private:
    struct Watch;
    std::shared_ptr<Watch> m_watch;
};
