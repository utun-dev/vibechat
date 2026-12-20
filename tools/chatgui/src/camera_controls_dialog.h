/* Немодальные настройки камеры. Чтение и запись выполняет процесс, уже захвативший устройство.
 * При смене устройства владелец закрывает панель. При смене режима она перечитывает доступные поля. */
#pragma once
#include "camera_controls.h"
#include <QDialog>
#include <functional>

class QLabel;
class QScrollArea;
class StreamPublishEngine;
class VideoCapture;

class CameraControlsDialog : public QDialog {
public:
    // Для камеры публикации запросы проходят через engine. Необязательная строка режима переходит во владение диалога.
    CameraControlsDialog(StreamPublishEngine& engine, const QByteArray& device, const QString& name, QWidget* parent, QWidget* mode = nullptr);
    // Для собственного захвата Motion Estimation смена режима выполняется через переданную панель mode.
    CameraControlsDialog(VideoCapture& camera, const QByteArray& device, const QString& name, QWidget* parent, QWidget* mode);

    const QByteArray& device() const { return m_device; }
private:
    CameraControlsDialog(const QByteArray& device, const QString& name, QWidget* parent, QWidget* mode);
    template<class Source> void bind(Source& source); // Наблюдает готовность и ответы ровно одного захвата.
    std::function<quint64(quint32, qint32)> m_send; // Запрос параметра текущей камеры, ноль при отказе.
    const QByteArray m_device;
    QLabel* m_status;
    QScrollArea* m_scroll;
    quint64 m_request = 0;
    QString m_focusedField; // Сохраняет клавиатурный фокус при перестроении полей после ответа.

    void request(quint32 control = 0, qint32 value = 0);
    void refresh(const CameraControlResult& result);
};
