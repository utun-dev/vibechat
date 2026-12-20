/* Desktop MP3 по CHAT-группе. GUI-поток управляет арендой, синхронизацией часов и окном слушателя.
 * Обработчик gui_bridge передаёт owned payload только на время receive; источники/декодер скрыты в Impl. */
#pragma once

#include "../../cgathui_common/mp3/mp3_spectrum_tap.h"
#include <QObject>
#include <QJsonObject>
#include <functional>
#include <memory>

class QWidget;
class Mp3PlayerWindow;

class Mp3GroupPlayer final : public QObject {
    Q_OBJECT
public:
    explicit Mp3GroupPlayer(QWidget* parent, int duckDb, int duckHoldMs);
    ~Mp3GroupPlayer() override;
    void watchGroup(const QString& group); // Выбранный чат для кнопки подключения; не закрывает слушателя другой группы.
    void host(const QString& group); // Включить сервер группы. Пустая группа останавливает поток и объявления.
    void setRemoteWindow(Mp3PlayerWindow* window); // Заимствованное окно, куда разрешённые пульты направляют команды.
    // GUI: запрос пульта к раскладке CHAT-группы включённого host. Пустой ответ скрывает номерные кнопки.
    std::function<QJsonObject(const QString& group, const QJsonObject& request)> speakerRequest;
    int listenerCount(const QString& group) const; // Только живые аренды группы этого сервера.
    void openClient(const QString& group); // Один сервер открывается сразу, несколько — предложить выбор.

    void playback(const QString& group, const QString& path, const QString& title, qint64 frame, qint64 total, int rate, bool playing,
                  qint64 scheduledUs = 0);

    void alignHost(const QString& group, qint64 frame, int rate, qint64 presentationUs = 0); // Подправить anchor по выданному PCM.
    void receive(const uint8_t* bytes, int size); // CHAT_EVT_MP3_PLAYER.
    QString trackTitle(bool listener) const; // GUI, заголовок текущего трека ведущего или выбранного источника Opus.
    void observeMusic(Mp3SpectrumTap::Observer observer); // PCM слушателя. {} дожидается отключения.
signals:
    void analyzerRequested();
    void sourcesChanged(bool available);
    void listenerDuckChanged(int depthDb, int holdMs); // Локальные настройки, только от окна клиента.
private:
    struct Impl;
    std::unique_ptr<Impl> m;
};
