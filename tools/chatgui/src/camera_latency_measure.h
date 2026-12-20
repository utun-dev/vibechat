/* Оптический замер экран → камера → отрисовка отклика → экран. Вызывать из GUI-потока.
 * frame получает исходный RGB32 кадр и его монотонный PTS; tick использует те же часы.
 * pattern задаёт состояния двух меток в тестовом поле, report содержит текущий результат. */
#pragma once

#include <QImage>
#include <QRectF>
#include <QSize>
#include <array>
#include <memory>

namespace CameraLatency {
using Time = qint64; // Микросекунды.
constexpr Time MaximumUs = 800000;
constexpr int Transitions = 20;
constexpr int RecheckEvery = 5;

enum class State { Idle, Finding, Calibrating, Measuring, Finished, Retry };
enum class Failure { None, LeftNotFound, RightNotFound, Geometry, Contrast, NoFeedback, NoFrames, Moving };
struct Pattern {
    bool leftLight = false, rightLight = false, driveFeedback = false; // Оригинал и отклик только в тестовом поле.
    bool operator==(const Pattern&) const = default;
};
struct Report {
    State state = State::Idle;
    Failure failure = Failure::None;
    int attempts = 0, accepted = 0, skipped = 0;
    Time latest = -1, median = -1, p95 = -1;
    Time period = 0, lower = 0, upper = 0; // Шаг кадров и интервал последней оптической оценки.
    bool operator==(const Report&) const = default;
};

class Measure {
public:
    explicit Measure(quint32 seed); // Независимое перемешивание фаз, в тестах фиксированный seed.
    ~Measure();
    Measure(const Measure&) = delete;
    Measure& operator=(const Measure&) = delete;
    void start(QSize frameSize, Time cameraPeriod, Time screenPeriod, Time now);
    void stop();
    void tick(Time now);
    void frame(const QImage& image, Time pts, Time now);
    Pattern pattern() const;
    Report report() const;
private:
    struct Impl;
    std::unique_ptr<Impl> d;
};
}
