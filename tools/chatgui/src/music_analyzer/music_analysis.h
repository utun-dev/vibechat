/* Измерения одного непрерывного отрезка, без Qt-виджетов. Feed получает 5 мс стерео 48 кГц.
 * Время в секундах относительно первого кадра. Объекты не разделяются между потоками. */
#pragma once
#include "music_models.h"
#include <cstdint>
#include <deque>

namespace Music {
constexpr int Chunk = 240, Steps = 4;
using DrumProbabilities = std::array<float, 3>; // Независимые оценки 0…1 для бочки, снейра и хэтов.
struct DrumEvent {
    int64_t start = -1; // Индекс окна начала атаки, −1 при отсутствии события.
    int64_t atUs = 0; // Время начала по часам устройства, неизменно при уточнении.
    float probability = 0, strength = 0; // Уверенность в ударе и его сила по мощности сверх фона, обе 0…1.
    bool final = false; // Завершена оценка хвоста.
};
struct DrumFrame {
    int64_t index = 0, atUs = 0; // Номер окна 5 мс в сегменте и время его начала в мкс.
    DrumProbabilities probability{}; // Непрерывная оценка для каждой партии, включая промежутки между ударами.
    std::array<DrumEvent, 3> events{}; // Оценки текущих ударов, от первого окна до завершения хвоста.
};
struct Features {
    DrumProbabilities probabilities{}; // Максимумы за 20 мс.
    float arousal = 0; // Оценка DEAM 1…9 на момент этого блока, 0 до первого окна.
    Levels bands{}; // Мощности четырёх частотных полос, без названий инструментов.
    float power = 0, attack = 0, bassAttack = 0; // Уровень смеси и две относительные меры атаки 0…1.
};
class Percussion {
public:
    // 240 стереокадров 48 кГц, atUs — время первого кадра. Возвращает оценки на каждом шаге.
    DrumFrame feed(const float* stereo, int64_t atUs = 0);
    Features take(); // Забрать измерения за последние 20 мс, сохраняя фильтры и огибающие.
private:
    struct Biquad {
        double z1 = 0, z2 = 0;
        double apply(double x, double gain, double sign, double a1, double a2);
    };
    Biquad bandpass[2][7]{}; // Независимое состояние для каждого канала.
    Levels background{}; // Фон узких полос за последние ~80 мс.
    struct Voice {
        DrumEvent event;
        float baseline = 0, peak = 0, energy = 0; // Фон на старте, пик и сумма превышений за время удара.
        float attack = 0, tail = 0; // Лучшая оценка атаки и сумма оценок хвоста.
    };
    std::array<Voice, 3> voices{};
    DrumProbabilities previous{}; // Затухание вероятности между атаками, независимо от выделения событий.
    int64_t step = 0;
    DrumFrame classify(Levels levels, float firstHigh, int64_t atUs);
    void integrate(DrumFrame& frame, int row, float onset, float shape, float power, float baseline);
    float filter[2][3]{};
    Levels average{};
    Features sum{};
    int cooldown = 0;
};

struct Grid {
    double zero = 0, period = 0, last = 0; // Нулевая доля, период, последнее подтверждение, секунды.
    int bar = -1; // Остаток номера первой доли по модулю 4, −1 пока неизвестна.
};
class Tracker {
public:
    void add(Beat beat); // Обновить период и фазу, сохраняя счёт при пропусках.
    Grid grid() const { return state; }
private:
    Grid state;
    std::deque<Beat> recent;
    struct Point { int tick; double time; };
    std::deque<Point> matched;
    std::array<int,4> votes{};
};

enum class Phase { Quiet, Playing, Break, Dip, Return, Fading };
struct Motion {
    float drive = 0; // Оценка энергетики 0…100.
    float arousal = 0; // Независимая оценка DEAM 1…9, ноль означает отсутствие данных.
    Phase phase = Phase::Quiet;
    bool changed = false;
};
class Dynamics {
public:
    // Один шаг в 20 мс. Пустая ссылка на мощности — предварительная оценка по атакам.
    Motion update(const Features& mix, const Levels* stems, double period);
private:
    float power = 0, drums = 0, pulse = 0, density = 0, bass = 0, reference = 0, pace = 0;
    float recentPower = 0;
    int weak = 0, recovery = 0, strong = 0, quiet = 0, fading = 0;
    Motion current;
};

// Непрерывная подача 20 мс стерео 48 кГц, выход с задержкой одного фильтра.
// За один шаг получаются 882 стереокадра и 441 кадр моно для трекера.
class Resampler {
public:
    Resampler();
    void push(const float* stereo, float* left, float* right, float* mono);
private:
    static constexpr int Taps = 32;
    std::array<std::array<float, Taps>, 147> kernel{};
    std::array<float, (960 + Taps) * 2> pcm{};
};
}

namespace Music {
struct Column {
    Levels power{}; // Мощности четырёх инструментов либо полос при работе без модели.
    Motion motion{};
};
struct Result {
    int64_t index = 0; // Номер первого столбца 20 мс в текущем отрезке.
    uint64_t session = 0;
    Grid grid{};
    std::array<Column, 7> columns{};
    bool stems = false, beatNet = false, loading = false;
    float processingMs = 0;
};
class Processor {
public:
    explicit Processor(Models& models);
    // Получает ровно 960 стереокадров и их измерения. Возвращает true при наличии семи новых столбцов.
    // catchUp пропускает устаревший пакет разделения, сохраняя временное окно, пульс и накопленную оценку.
    bool feed(const float* stereo, Features features, Result& result, bool catchUp = false);
private:
    Models& models;
    Resampler resampler;
    Tracker tracker;
    Dynamics dynamics;
    std::array<float, 26460 * 2> window{};
    std::array<Features, 8> pending{};
    int count = 0;
    int64_t index = 0;
};
}
