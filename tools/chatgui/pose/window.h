/* Отдельное окно Motion Estimation, создаётся только по запросу. Список каналов читается
 * при открытии. MainWindow передаёт onSources, сохраняет settingsChanged и уничтожает окно до publisher. */
#pragma once
#include <QWidget>
#include <memory>

struct ChannelRow;
class StreamPublishEngine;

class MotionWindow final : public QWidget {
    Q_OBJECT
    struct State;
    std::unique_ptr<State> state; // Сессии камер, синхронизация, один процесс моделей и интерфейс.
public:
    // Каналы и настройки читаются один раз. Publisher принадлежит MainWindow. Закрытие освобождает захват и подписки.
    MotionWindow(const QList<ChannelRow>& channels, const QString& saved, StreamPublishEngine* publisher, QWidget* parent);
    ~MotionWindow() override;
    void onSources(const uint8_t* data, int length); // Снимок CHAT_EVT_STREAM_SOURCES, заимствован до возврата.
signals:
    void settingsChanged(const QString& settings); // JSON для ui_state, без кадров и идентификаторов людей.
};
