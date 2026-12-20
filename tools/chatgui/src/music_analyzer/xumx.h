/* Преобразование sliCQ модели xumx-sliCQ v2 Realtime, фиксированный Bark 262 / 32,9 Гц.
 * run принимает два последовательных канала по 26460 кадров, возвращает мощности 440…580 мс.
 * Все буферы и ONNX-сессия принадлежат одному рабочему потоку. */
#pragma once
#include "music_models.h"

namespace Music {
class Xumx {
public:
    explicit Xumx(const QString& file); // Выбрасывает исключение при ошибке загрузки модели.
    ~Xumx();
    Stems run(const float* stereo);
private:
    struct Impl;
    std::unique_ptr<Impl> data;
};
}
