/* Настройки RTLA TX для Qt-приложений. Владелец управляет TxSender и передаёт панели его снимок. */
#pragma once

#include "discovery.h"
#include "tx_sender.h"

#include <QGroupBox>

class QComboBox;
class QLineEdit;
class QLabel;

namespace rtla {

class TxPanel : public QGroupBox {
public:
    explicit TxPanel(const QString& sourceName = {}, QWidget* parent = nullptr, uint16_t discoveryListenPort = discoveryPort);
    // Проверяет один пункт назначения и необязательное имя. Не открывает аудиосокет.
    bool readConfig(TxConfig& config, QString& error) const;
    QString destination() const;
    void setDestination(const QString& address);
    QString firstDiscovered() const; // Первый допустимый адрес из снимка discovery, без смены настроек.
    void setRunning(bool running); // Блокирует правку настроек, пока владелец отправляет PCM.
    void showStatus(const TxStatus& status);

private:
    void refreshListeners();
    QLineEdit* m_destination;
    QLineEdit* m_name;
    QComboBox* m_found;
    QLabel* m_status;
    Discovery m_discovery;
    QString m_discoveryStartError;
};

} // namespace rtla
