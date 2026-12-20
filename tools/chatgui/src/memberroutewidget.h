/* Схема пути от участника до нас. Qt-поток передаёт копию снимка через setRoute().
 * Метрики относятся только к соседу справа. Нажатие на схему раскрывает подробности в чате. */
#pragma once

#include <QAbstractButton>
#include <QIcon>
#include <QVector>

struct RouteNode {
    QString name; // Имя из списка или сокращённый ключ.
    QIcon avatar; // Превью из модели, пустое для неизвестного узла.
    int nat = 255; // enum chat_member_nat.
};

struct RouteLink {
    quint64 id = 0; // Уникален в пределах текущего соединения.
    QString protocol, socket; // Фактический драйвер и имя сокета.
    int rtt = 0, jitter = 65535, loss = 65535; // 0,1 мс и сотые доли процента. Нет RTT — 0.
    bool up = false; // Подключён и доступен в обе стороны.

    QStringList values() const; // RTT, джиттер и потери для схемы и сравнения.
    static int choose(const QVector<RouteLink>& links, quint64 previous); // Индекс лучшего UP-линка либо -1.
};

struct MemberRoute {
    RouteNode peer, self; // Концы пути.
    QVector<RouteNode> via; // Только посредники, слева направо.
    QString status; // Нет маршрута, свой узел или ожидание ответа. Пусто при наличии пути.
    int rtt = 65535; // Сглаженный RTT всего пути в 0,1 мс.
    RouteLink link; // Лучший линк до ближайшего соседа.
};

class MemberRouteWidget final : public QAbstractButton {
    Q_OBJECT
public:
    explicit MemberRouteWidget(QWidget* parent);
    void setRoute(const MemberRoute& route); // Заменить снимок без обращения к ядру.
    static QVector<int> slotsFor(int count, int capacity); // Индексы видимых посредников, -1 означает пропуск.
    static QPixmap natSymbol(int type, const QPalette& palette, qreal dpr); // Стрелки для легенды в масштабе экрана.
    static QString natDescription(int type); // Что требуется для подключения.
    static QString natText(int type); // Краткое обозначение типа адреса.

protected:
    void paintEvent(QPaintEvent*) override;
    bool event(QEvent* event) override;

private:
    MemberRoute m_route; // Снимок для полной перерисовки.
    QVector<QPair<QRectF, QString>> m_tips; // Полные имена и подписи в координатах виджета.
    int m_lastCapacity = -1; // Диагностика смены компоновки.
};
