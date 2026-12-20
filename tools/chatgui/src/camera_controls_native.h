/* Доступ к настройкам активной QCamera в потоке процесса захвата. Не управляет кадрами или режимом камеры.
 * Создать для текущей камеры перед запуском и уничтожить до закрытия камеры; аппаратный опрос только по запросу. */
#pragma once
#include "camera_controls.h"
#include <memory>

class QCamera;

class NativeCameraControls {
public:
    explicit NativeCameraControls(const QCamera& camera);
    ~NativeCameraControls();
    CameraControlResult read(); // Снимок значений и доступности. Пустой список без ошибки означает отсутствие настроек.
    QString write(const CameraControl& control, qint32 value); // Пустая строка при успехе; caller перечитывает реальный результат.
private:
    struct Impl;
    std::unique_ptr<Impl> m;
};
