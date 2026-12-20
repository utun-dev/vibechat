/* Пульт одного окна. Создать до первого playFile, передавать проверенные ядром запросы через reply.
 * Все вызовы в GUI. Открытие файла меняет сессию, Qt удаляет обработчик вместе с окном. */
#pragma once
#include <QElapsedTimer>
#include <QHash>
#include <QJsonObject>
#include <QTimer>

class VideoPlayerWindow;
class VideoControls;
class VideoPlayerEngine;

class VideoRemoteController final : public QObject {
    Q_OBJECT
public:
    explicit VideoRemoteController(VideoPlayerWindow* window);
    // group и peer — бинарные ключи из заголовка ядра. Пустой ответ означает отсутствие подходящего плеера.
    QByteArray reply(const QByteArray& group, const QByteArray& peer, const QByteArray& payload);
signals:
    // Сообщить активному пульту о смене движения или закрытии окна по каналу ответов.
    void remoteEvent(const QByteArray& group, const QByteArray& peer, const QByteArray& payload);
private:
    QHash<QByteArray, QElapsedTimer> viewers; // Последний запрос состояния каждого открытого пульта.
    qint64 stamp = 0; // Порядок событий и ответов в пределах окна, независимо от seq запросов.
    void announce(const QString& event); // Пустой peer означает все связанные устройства группы.
    void notifyViewers(const QJsonObject& event); // Рассылка события текущей сессии открытым пультам.
    void writeMotion(QJsonObject& out); // Записать темп, направление перехода и фазу на момент отправки.
    VideoPlayerWindow* player; // Окно-владелец получает отметки активности пульта.
    VideoControls* panel;
    VideoPlayerEngine* engine;
    QByteArray channel; // Источник сообщения, без привязки к открытой вкладке.
    bool opening = false; // При смене ролика старая сессия нужна только для closed до открытия новой.
    QString session; // Случайный ID открытия файла.
    QHash<QByteArray, qint64> received; // Последняя команда устройства за сессию.
    QTimer timeout; // Снять захват даже при пропаже клиента.
    QByteArray owner; // Устройство, захватившее шкалу.
    QString gesture; // seek или jog.
    qint64 grab = 0; // Номер команды начала жеста.
    double jogAnchor = 0; // Положение ленты на ПК при begin. Все смещения пульта отсчитываются от него, мс.
    bool resume = false; // Воспроизведение до начала перемотки.
    void release(); // Возвращает управление движку.
    bool command(const QByteArray& peer, const QJsonObject& request, qint64 seq);
    void snapshot(QJsonObject& out, const QJsonObject& request);
};
