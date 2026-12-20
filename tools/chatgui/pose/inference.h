/* Синхронный анализ одного набора в отдельном процессе. Вход — до четырёх BGR-кадров.
 * Результат в пикселях каждого кадра, порядок COCO с одной точкой головы вместо пяти.
 * Состояние двух треков сохраняется между вызовами. Для новых источников передать reset. */
#pragma once
#include "sync.h"
#include <opencv2/core.hpp>
#include <QJsonObject>
#include <memory>

namespace Pose {
using Images = std::array<cv::Mat, Views>;
struct Joint {
    cv::Point2d uv; // Пиксели до проекции.
    double confidence = 0; // 0 если измерения нет.
};
struct Person {
    std::array<Joint, 13> body{};
    double height = 0, score = 0; // Высота рамки в пикселях и вероятность детектора.
    cv::Point2d center;
    cv::Scalar color; // Средний BGR в районе корпуса.
};
using Pair = std::array<Person, 2>;
using Observations = std::array<Pair, Views>;

class Inference {
    struct Models;
    std::unique_ptr<Models> models;
public:
    explicit Inference(int device); // Индекс Vulkan, -1 для CPU. Каталог моделей — текущий.
    ~Inference();
    Observations detect(const Images& frames, double seconds, bool reset); // Монотонная позиция набора в секундах.
    std::array<double, 13> depth(const cv::Mat& image, const Person& person); // Метры относительно таза, положительное от камеры.
};

// Сформировать 2D и 3D из наблюдений. rig — готовые камеры в порядке слотов, без них 3D строится по выбранному виду.
QJsonObject estimate(Inference& engine, const Images& frames, const QJsonObject& request);
}
