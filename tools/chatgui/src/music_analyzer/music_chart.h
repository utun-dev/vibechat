/* Прокручиваемая карта анализа с общей шкалой времени. Вызывать в GUI-потоке.
 * Быстрые метки приходят отдельно от отложенных результатов разделения. */
#pragma once
#include "music_stream.h"
#include <QWidget>
#include <optional>

namespace Music {
class Chart final : public QWidget {
    Q_OBJECT
public:
    explicit Chart(QWidget* parent = nullptr);
    void clear(); // Новая шкала времени без старых маркеров и ручного якоря.
    void appendDrums(const DrumFrame& frame); // Независимые кривые и уточнение событий по индексу начала атаки.
    const DrumFrame* drumsAt(int64_t index) const; // Окно 5 мс с событиями, начавшимися в нём, или nullptr вне истории.
    void append(const Result& batch);
    void setTime(double now); // Секунды от начала сегмента по часам звукового устройства.
    void setBars(int count); // Число тактов в квадрате.
    void setHistory(double count); // Видимая история в квадратах, от половины до восьми.
    double historySeconds() const; // Длительность видимой истории, без области прогноза.
    void changeTempo(int shift); // +1 удваивает темп, −1 делит пополам, 0 возвращает автоматику.
    void anchor(double at); // Привязка первой доли квадрата к ближайшей доле около at.
    double now() const { return time; }
    double bpm() const;
    QString position() const;
    bool manual() const { return lock.has_value(); }
    QString phaseName(Phase phase) const;
    const Result& last() const { return current; }
    bool ready() const { return end > 0; }
protected:
    void paintEvent(QPaintEvent*) override;
    void mousePressEvent(QMouseEvent*) override;
    void mouseMoveEvent(QMouseEvent*) override;
private:
    struct Entry { int64_t index = -1; Column value; };
    static constexpr int Capacity = 12288;
    std::vector<Entry> values;
    std::vector<DrumFrame> drums; // Кольцо на всю длину истории. События хранятся только в окне начала.
    int64_t drumEnd = 0;
    void paintDrums(QPainter& painter, double history, int track);
    std::array<int64_t, 64> latencies{};
    size_t measured = 0;
    std::array<unsigned, 3> hitCount{};
    int64_t painted = -1;
    void reportLatency();
    Result current{};
    int64_t end = 0;
    int bars = 8, factor = 0;
    double span = .5;
    double time = 0, scale = 1, cursor = 0;
    std::optional<double> lock, phrase;
    int64_t checkedBar = -1; // Последняя оценка смены партий по полным тактам.
    void findPhrase();
    double period() const;
    double origin() const;
    double at(int x) const;
    const Column* column(int64_t index) const;
};
}
