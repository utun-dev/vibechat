/* Всплывающие сетевые данные выбранного участника. Родитель — область переписки.
 * Вызывать setContent при обновлении снимка, toggle для открытия или закрытия, hide при смене цели. */
#pragma once

#include <QFrame>
#include "memberroutewidget.h"

class QTabWidget;
class QListWidget;
class QScrollArea;

class QLabel;
class QTextEdit;

class MemberNetworkPanel final : public QFrame {
    Q_OBJECT
public:
    explicit MemberNetworkPanel(QWidget* host);
    // Обновить схему и все локальные линки, html содержит экранированные адреса и подробности.
    void setContent(const MemberRoute& route, const QVector<RouteLink>& links, const QString& html);
    void toggle(bool routePage); // Открыть вкладку маршрута или адресов, повторное нажатие закрывает её.

signals:
    void closed(); // Сбросить состояние кнопки в панели участников.

protected:
    bool eventFilter(QObject* object, QEvent* event) override;
    void hideEvent(QHideEvent* event) override;
    void changeEvent(QEvent* event) override;

private:
    MemberRoute m_route; // Копия для отложенного раскрытия узлов.
    QVector<RouteLink> m_links; // Линки соседа из того же снимка.
    void updatePath(); // Сформировать полную цепочку при показе вкладки.
    void buildLegend(); // Создать содержимое прокрутки один раз при сборке панели.
    void updateLegendIcons(); // Перерисовать символы без удаления виджетов при смене темы.
    void positionPanel(); // Вписать панель в доступное место, не изменяя размер чата.
    QLabel *m_title, *m_avatar; // Краткая шапка над прокручиваемым содержимым.
    QTabWidget* m_tabs; // Адреса, полный маршрут и расшифровка значков.
    QListWidget* m_path; // Полный список узлов.
    QScrollArea* m_nat; // Прокручиваемые пояснения вариантов подключения.
    QVector<QPair<QLabel*, int>> m_natIcons; // Дочерние значки легенды и их типы CHAT_NAT_*.
    QTextEdit* m_text; // Только чтение, выделение и копирование.
    QString m_html; // Не сбрасывать выделение при повторном снимке.
};
