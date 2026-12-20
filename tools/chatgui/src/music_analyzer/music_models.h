/* Локальные модели анализатора. Создавать, сбрасывать и использовать только в рабочем потоке.
 * Вход xumx — последние 600 мс стерео 44,1 кГц, по каналам. Выход — мощности за 7 окон по 20 мс.
 * В отсутствие весов окно по-прежнему может считать ритм и динамику на исходной смеси. */
#pragma once
#include <array>
#include <memory>
#include <vector>
#include <QString>

namespace Music {
using Levels = std::array<float, 4>; // В линейной шкале мощности, ударные, бас, вокал, остальное.
using Stems = std::array<Levels, 7>;
struct Beat { double seconds; bool down; }; // От начала непрерывного отрезка, down — начало такта.
class Models {
public:
    explicit Models(const QString& directory, bool background = false); // music_models рядом с исполняемым файлом.
    ~Models();
    bool hasBeat() const;
    bool hasStems() const;
    // 20 мс стерео 48 кГц. Последнее возбуждение 1…9, 0 при отсутствии модели или прогреве.
    float arousal(const float* stereo, bool catchUp);
    bool loading() const; // Фоновая подготовка разделителя, пульс уже доступен.
    void reset(); // Новый трек, разрыв или перемотка.
    std::vector<Beat> beats(const float* mono); // Ровно 441 кадр при 22050 Гц.
    bool separate(const float* stereo, Stems& output); // false после ошибки, выход тогда не использовать.
private:
    struct Impl;
    std::unique_ptr<Impl> data;
};
}
