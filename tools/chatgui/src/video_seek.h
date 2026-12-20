/* Индекс одного открытого видео и быстрые кадры для шкалы. Вызовы request/cancel — GUI-поток.
 * После подключения сигналов вызвать start(LowPriority). Поток читает файл последовательно. Пока нужная отметка за пределами
 * индекса, чтение не делает фоновых пауз. В очереди остаётся только последняя цель.
 * Деструктор отменяет поиск и дожидается освобождения собственных ресурсов FFmpeg. */
#pragma once

#include <QImage>
#include <QThread>
#include <QMutex>
#include <QVector>
#include <QWaitCondition>

#include "video_frame_marks.h"

class VideoSeek final : public QThread {
    Q_OBJECT
public:
    VideoSeek(QString path, int pixels, QObject* parent = nullptr); // pixels — ширина активной части шкалы, не менее 3.
    std::shared_ptr<VideoFrameMarks> frameMarks() const { return m_marks; } // Передать декодеру того же файла.
    void setScaleWidth(int pixels); // При сужении дополнительно проредить индекс, сохранив оба конца.
    ~VideoSeek() override;
    void request(qint64 ms, bool exact = false); // Ближайший ключ в любую сторону. exact — кадр под неподвижной мышью.
    void cancel(); // Снять цель и вернуться к фоновому чтению.
    void reserve(qint64 ms, qint64 forecast, int seconds); // Запас меток у позиции и прогноза джога. Ноль секунд отменяет.
    quint64 requestFrames(qint64 ms); // Заказать метки около ms независимо от превью. Отрицательная цель отменяет запрос.
signals:
    void sourceRate(double fps); // Средняя частота исходного потока или номинальная, если средняя неизвестна.
    void ready(qint64 targetMs, qint64 frameMs, const QImage& image, bool exact); // Кадр последнего запроса, время в мс.
    void keyMapReady(const QByteArray& map); // 2048 интервалов файла, бит наличия ключа до прореживания.
    void indexed(qint64 lastMs, int keys); // Конец сканирования или изменение ширины уже готового индекса.
    void framesReady(quint64 serial, const VideoFrameWindow& window); // Ответ на requestFrames, пустое окно при ошибке.
protected:
    void run() override;
private:
    struct Request {
        qint64 ms = -1; // Отрицательное значение отменяет ускорение.
        bool exact = false;
        quint64 serial = 0; // Позволяет прервать уточнение позиции.
    };
    const std::shared_ptr<VideoFrameMarks> m_marks = std::make_shared<VideoFrameMarks>(); // Общие метки только этого файла.
    QString m_path;
    int m_pixels; // Ограничение количества хранимых ключей, под m_mutex.
    QMutex m_mutex;
    QWaitCondition m_wake;
    Request m_target; // Под m_mutex, будит поток и во время паузы между порциями чтения.
    struct Reserve {
        qint64 ms = 0, forecast = 0; // Округлены до целой секунды, чтобы не будить поток на каждом кадре.
        int seconds = 0; // Запас за видимыми краями в обе стороны.
        quint64 serial = 0;
    } m_reserve;
    Request m_frames; // Отдельная цель шкалы SloMo. Приоритет у превью под указателем.
};
