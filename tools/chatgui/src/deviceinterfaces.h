/* Сетевые интерфейсы собственного участника. Передавать локальный снимок ядра через setSnapshot в GUI-потоке.
 * Представление группирует сокеты по системному индексу. Адреса и порты остаются доступны при любой ширине. */
#pragma once

#include <QElapsedTimer>
#include <QHostAddress>
#include <QScrollArea>
#include <QVector>

struct MemberSockSnap {
    int sockId = 0; // ID сокета ядра.
    uint16_t port = 0; // Порт привязки, host order.
    int linksUp = 0, linksDown = 0; // Число физических линков.
    QString ifname; // Запасное имя ядра, после сопоставления — полное системное имя.
    quint32 index = 0; // Системный ifIndex, ноль при привязке без индекса.
    QHostAddress address; // Собственный IP интерфейса, без трансляции.
    int protocol = 0; // Биты TOPO_PROTO_*.
    bool operator==(const MemberSockSnap&) const = default;
};

class DeviceInterfaces final : public QScrollArea {
    Q_OBJECT
public:
    explicit DeviceInterfaces(QWidget* parent);
    // Принимает снимок, уточняет имена в sockets, сохраняет раскрытые строки при обновлении.
    void setSnapshot(QVector<MemberSockSnap>& sockets, const QString& order);
    // Сокращает стандартные имена Windows с сохранением номера. Произвольные имена не меняет.
    static QString shortWindowsName(const QString& name);

private:
    QVector<MemberSockSnap> m_raw, m_resolved; // Кеш привязки для повторяющихся снимков.
    QString m_order; // Проверенная политика подключений к этому устройству.
    QElapsedTimer m_age; // Периодическое обновление имён даже без изменения сокетов.
};
