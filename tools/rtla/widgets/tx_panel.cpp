#include "tx_panel.h"
#include "engine.h"

#include <QAbstractItemView>
#include <QComboBox>
#include <QFormLayout>
#include <QLabel>
#include <QLineEdit>
#include <QSignalBlocker>
#include <QTimer>

#include <exception>

namespace rtla {

TxPanel::TxPanel(const QString& sourceName, QWidget* parent, uint16_t discoveryListenPort)
    : QGroupBox(tr("RTLA · отправка"), parent), m_discovery(discoveryListenPort) {
    auto* layout = new QFormLayout(this);
    m_destination = new QLineEdit(this);
    m_destination->setPlaceholderText(QStringLiteral("127.0.0.1:5551"));
    m_name = new QLineEdit(this);
    m_name->setText(sourceName);
    m_found = new QComboBox(this);
    m_status = new QLabel(this);
    m_status->setWordWrap(true);
    m_status->setTextFormat(Qt::PlainText);
    layout->addRow(tr("IPv4:порт"), m_destination);
    layout->addRow(tr("Имя источника"), m_name);
    layout->addRow(tr("Найденные приёмники"), m_found);
    layout->addRow(m_status);
    connect(m_found, qOverload<int>(&QComboBox::activated), this, [this](int index) {
        if (index > 0) m_destination->setText(m_found->itemData(index).toString());
    });
    try { m_discovery.start(); }
    catch (const std::exception& error) {
        m_discoveryStartError = QString::fromUtf8(error.what());
        log("WARN", "TX panel discovery start failed: %s", error.what());
    }
    auto* timer = new QTimer(this);
    connect(timer, &QTimer::timeout, this, &TxPanel::refreshListeners);
    refreshListeners();
    timer->start(500);
    showStatus({});
}

bool TxPanel::readConfig(TxConfig& config, QString& error) const {
    TxConfig candidate;
    const auto endpoint = m_destination->text().trimmed().toLatin1();
    const auto name = m_name->text().toUtf8();
    if (!parseEndpoint({endpoint.constData(), size_t(endpoint.size())}, candidate.to[0])
        || !candidate.to[0].port || candidate.to[0].ip == Endpoint{}.ip || candidate.to[0].ip[0] >= 224) {
        error = tr("Введите unicast IPv4 и UDP-порт приёмника.");
    } else if (!parseName({name.constData(), size_t(name.size())}, candidate.name)) {
        error = tr("Имя источника должно быть одной строкой до 32 байт UTF-8.");
    } else {
        config = candidate;
        error.clear();
        return true;
    }
    log("WARN", "TX panel settings rejected: %s", qUtf8Printable(error));
    return false;
}

QString TxPanel::destination() const { return m_destination->text().trimmed(); }
void TxPanel::setDestination(const QString& address) { m_destination->setText(address); }

QString TxPanel::firstDiscovered() const {
    for (const auto& peer : m_discovery.snapshot().listeners)
        if (peer.endpoint.port && peer.endpoint.ip != Endpoint{}.ip && peer.endpoint.ip[0] < 224)
            return QString::fromStdString(endpointText(peer.endpoint));
    return {};
}

void TxPanel::setRunning(bool running) {
    m_destination->setEnabled(!running);
    m_name->setEnabled(!running);
    m_found->setEnabled(!running);
}

void TxPanel::showStatus(const TxStatus& status) {
    switch (status.state) {
    case TxState::off: m_status->setText(tr("Отправка выключена")); break;
    case TxState::starting: m_status->setText(tr("Открывается UDP-сокет")); break;
    case TxState::failed: m_status->setText(tr("Ошибка RTLA · %1").arg(QString::fromStdString(status.detail))); break;
    case TxState::ready:
        m_status->setText(tr("UDP открыт · %1 кадров/пакет · отправлено %2 · ошибок %3 · потеряно кадров %4")
                          .arg(status.packetFrames).arg(status.datagrams).arg(status.sendErrors).arg(status.droppedFrames));
        break;
    }
}

void TxPanel::refreshListeners() {
    if (m_found->view()->isVisible()) return;
    const auto discovered = m_discovery.snapshot();
    const QSignalBlocker blocker(m_found);
    m_found->clear();
    m_found->addItem(tr("Выбрать адрес…"));
    if (!m_discoveryStartError.isEmpty()) m_found->setItemText(0, tr("Обнаружение недоступно · %1").arg(m_discoveryStartError));
    else if (discovered.error) m_found->setItemText(0, tr("Обнаружение недоступно · ошибка %1").arg(discovered.error));
    for (const auto& peer : discovered.listeners) {
        if (!peer.endpoint.port) continue;
        const auto address = QString::fromStdString(endpointText(peer.endpoint));
        const auto name = nameText(peer.name);
        m_found->addItem(name.empty() ? address : QString::fromUtf8(name.data(), int(name.size())) + QStringLiteral(" · ") + address, address);
    }
}

} // namespace rtla
