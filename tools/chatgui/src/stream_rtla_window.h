/* Немодальная панель приёма RTLA. Не владеет приёмником и не управляет его запуском. */
#pragma once

#include "stream_rtla_input.h"
#include <QDialog>
#include <QJsonObject>

class QCheckBox;
class QLabel;
class QLineEdit;
class QPushButton;
class StreamRtlaMonitor;

QJsonObject streamRtlaSave(const rtla::Config& config); // Только настройки приёма, без текущих сессий.
bool streamRtlaRestore(const QJsonObject& value, rtla::Config& config); // Пустой объект — настройки по умолчанию.

class StreamRtlaWindow : public QDialog {
    Q_OBJECT
public:
    explicit StreamRtlaWindow(StreamRtlaInput& receiver, QWidget* parent = nullptr);
    void setControls(bool enabled, bool muteWithMic, bool canChange); // Подтверждённое состояние микшера, без отправки команд.
signals:
    void powerChanged(bool enabled); // Запрос владельцу переключить RTLA.
    void muteWithMicChanged(bool enabled); // Запрос владельцу менять mute RTLA вместе с микрофоном.
    void settingsChanged(); // Receiver принял новую конфигурацию, владелец сохраняет её.
private:
    StreamRtlaInput& m_receiver;
    QLineEdit *m_ip, *m_port, *m_name;
    QLabel *m_status, *m_error;
    QPushButton* m_power;
    QCheckBox* m_muteWithMic;
    StreamRtlaMonitor* m_monitor; // Общая шкала min/max и четыре видимые строки источников.
    void showSettings(const rtla::Config& config);
    void apply();
    void applyDelays(unsigned minimum, unsigned maximum);
    void refresh();
};
