/* Снимок настроек камеры. Значения и идентификаторы действуют только для текущего поколения захвата.
 * Камера возвращает собственные целочисленные значения; единица нужна только для их отображения в GUI. */
#pragma once
#include <QList>
#include <QString>

enum class CameraControlKind : quint8 { Integer, Toggle, Choice };
enum class CameraControlUnit : quint8 { Native, Exposure100us, ExposureLog2Seconds };

struct CameraControlOption {
    qint32 value = 0;
    QString label;
};

struct CameraControl {
    quint32 id = 0; // Идентификатор backend. 0 зарезервирован для запроса списка без записи.
    QString label;
    CameraControlKind kind = CameraControlKind::Integer;
    CameraControlUnit unit = CameraControlUnit::Native;
    qint32 value = 0, minimum = 0, maximum = 0, step = 1;
    bool writable = false; // false также для ручного значения, заблокированного автоматикой.
    QList<CameraControlOption> choices;

    /* Проверяет значение записи, в том числе разреженный список опций или шаг диапазона. */
    bool accepts(qint32 requested) const {
        if (!writable) return false;
        if (kind == CameraControlKind::Choice) {
            for (const auto& option : choices) if (option.value == requested) return true;
            return false;
        }
        return step > 0 && requested >= minimum && requested <= maximum && (qint64(requested) - minimum) % step == 0;
    }
};
using CameraControls = QList<CameraControl>;

struct CameraControlResult {
    CameraControls controls;
    QString error; // Непустая строка при недоступности или отказе, список при этом может быть частично доступен.
};
