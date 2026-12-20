/* Синхронизация до запуска детектора. Все времена в монотонных мкс зрителя.
 * push() принимает готовые кадры, take() извлекает самый новый согласованный набор.
 * Один владелец (GUI), четыре постоянных номера, пропуски не меняют нумерацию. */
#pragma once
#include <QByteArray>
#include <QSize>
#include <array>
#include <deque>
#include "../../../src/stream/stream_latency.h"

namespace Pose {
constexpr int Views = 4;
constexpr int MaxSide = 960;
constexpr int MaxDelayMs = 2000;
struct Frame {
    qint64 time = -1; // Время съёмки, до ручной поправки.
    QSize size; // Чётные размеры.
    QByteArray pixels; // Плотный NV12.
    bool estimated = false; // Нет полной метки источника или общих UTC.
    qint64 delivery = -1; // Время от упаковки до индексации, -1 при отсутствии измерений.
};
using Bundle = std::array<Frame, Views>;

class SourceClock {
    qint64 origin = 0, last = -1, anchor = -1;
    bool exact = false;
public:
    // Связывает PTS отправителя с монотонными часами через пары UTC. Без UTC путь оценивается по RTT.
    // Возвращает кадр без пикселей. time < 0 при повторе или некорректной метке.
    Frame stamp(qint64 pts, const stream_latency_wire& wire, qint64 ready, qint64 utc, qint64 pathUs);
};

struct Input {
    std::deque<Frame> history; // Кольцевой буфер на период ожидания и ручную задержку.
    qint64 newest = -1, period = 33333, used = -1, lag = 0;
    int delayMs = 0; // Дополнительное удержание именно этого ракурса.
    bool excluded = false;
    int recovery = 0; // Число новых кадров в пределах допуска после исключения.
    unsigned dropped = 0;
};

struct Sync {
    std::array<Input, Views> inputs;
    int spreadMs = 300; // Допустимое отставание от наиболее свежего источника.
    qint64 position = -1; // Уже обработанная временная позиция.
    void push(int index, Frame frame); // Добавляет кадр, учитывает возврат камеры.
    void update(); // Пересчитывает состав после приёма пачки или изменения настройки.
    bool take(qint64 now, Bundle& out); // false пока нет нового набора. Один кадр участвует только один раз.
};
}
