/* Локальная регрессия эмоциональной интенсивности. Один экземпляр на рабочий поток.
 * push получает исходную смесь. Вход VGGish — 96 кадров по 25 мс с шагом 10 мс.
 * Окно полностью в прошлом. Второй выход DEAM — возбуждение по шкале 1…9. */
#pragma once
#include <memory>
#include <QString>

namespace Music {
class Deam {
public:
    Deam(const QString& vggish, const QString& deam); // Проверенные файлы ONNX, ошибка загрузки даёт исключение.
    ~Deam();
    void reset(); // Забыть историю звука и последнюю оценку после смены трека или позиции.
    // 960 стереокадров 48 кГц. Возвращает последнее значение или 0 до первого полного окна.
    // При catchUp заполняет историю без запуска сети.
    float push(const float* stereo, bool catchUp);
private:
    struct Impl;
    std::unique_ptr<Impl> data;
};
}
