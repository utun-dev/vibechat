/* Немодальный MP3-плеер desktop. Один экземпляр владеет видимым плейлистом и управляет музыкой SoundManager.
 * Закрытие только скрывает окно. Выключение или смена группы сохраняет позицию и останавливает трек. */
#pragma once

#include "mp3_playlist.h"
#include <QSet>
#include <QThreadPool>
#include <QTimer>
#include <QWidget>
#include <functional>

class QLabel;
class QSlider;
class QToolButton;
class QJsonObject;
class Mp3DuckControls;
class Mp3PlaylistView;

struct Mp3HostDuckSettings {
    int depthDb, holdMs; // 0 отключает эффект. Удержание хранится в миллисекундах.
    // Восстановить отдельную настройку или глубину из старых настроек трансляции. migrated(true) означает, что пару нужно записать.
    static Mp3HostDuckSettings restore(const QString& saved, const QString& capture, bool* migrated = nullptr);
    QString serialize() const; // Компактный JSON для одной записи ui_state.
};

class Mp3PlayerWindow final : public QWidget {
    Q_OBJECT
public:
    explicit Mp3PlayerWindow(QWidget* parent = nullptr);
    Mp3PlayerWindow(QWidget* parent, Mp3HostDuckSettings duck);
    ~Mp3PlayerWindow() override; // Остановить музыку и дождаться отменённого импорта до shutdown микшера.
    void showGroup(const QString& base, const QString& group, const QString& name); // db_path, ID и подпись чат-группы.
    void importFiles(const QStringList& paths); // Загрузить выбранные файлы или каталоги в текущую группу; одна операция за раз.
    QJsonObject remoteState(int first) const; // Снимок пульта: одна страница, без имён файлов кеша и путей.
    QByteArray remoteStatePacket(int first, const QString& session) const; // Снимок с заголовком JSON, в пределах MTU пульта.
    bool remoteCommand(const QJsonObject& command); // Команда уже авторизована транспортом. false — неверные аргументы/состояние.
    void setListenerCount(int count); // Число живых слушателей для бейджа сервера.
    void setListenerCheck(std::function<bool(const QString&)> check); // Проверка живых клиентов при готовности старта.

signals:
    void analyzerRequested();
    void hostDuckChanged(int depthDb, int holdMs); // Итоговые локальные настройки. В сетевой пульт не передаются.

    // Завершённый жест перемотки. При отпускании отдаёт последнюю цель, либо текущий курсор, если блок уже переключён.
    // frame — исходные PCM-кадры трека, rate — их частота в Гц. Движение мыши сигнала не создаёт.
    void seekCommitted(const QString& group, const QString& track, qint64 frame, int rate);

    // Только подтверждённая позиция после seek; path пустой для остановки. rate/frame/total относятся к исходному PCM.
    // scheduledUs — согласованный старт с нулевого кадра в сетевой шкале, иначе 0.
    void networkPlayback(const QString& group, const QString& path, const QString& title, qint64 frame, qint64 total, int rate, bool playing,
                         qint64 scheduledUs);

    void networkClock(const QString& group, qint64 frame, int rate, qint64 presentationUs); // Какому времени выхода соответствует кадр.
    void networkPower(const QString& group); // Группа включённого сервера или пустая строка при выключении.

protected:
    bool eventFilter(QObject* watched, QEvent* event) override;

private:
    void rebuildList(const QString& fallback = {});
    void updateControls();
    void showPosition(qint64 frame, qint64 total, int rate, bool moveSlider);
    void showIdleTrack(); // Показать сохранённый трек и позицию без запуска декодера.
    void setPowered(bool powered);
    void rememberPosition(qint64 frame); // Сохранить позицию активного трека в исходных PCM-фреймах.
    void rememberCurrentPosition();
    void saveResume(Mp3Resume resume); // Обновить закладку и сохранить состояние плеера.
    void saveState(); // Записать режим и закладку текущей группы, запомнить отказ записи.
    void stopTrack();
    enum class PlayMode { Normal, KeepStatus, PlayButton }; // Обычный выбор, перебор после ошибки, запуск кнопкой Play.
    bool playTrack(int row, PlayMode mode = PlayMode::Normal);
    void setPlaybackMode(Mp3PlaybackMode mode);
    void updateModeButton(); // Обновить иконку и подпись из сохранённого состояния.
    void playFrom(int row, bool wrap = false); // Последовательный поиск, максимум один обход списка.
    void playShuffled(int row); // Следующий несыгранный трек, либо начало нового случайного круга.
    void nextTrack(); // Ручное переключение не учитывает повтор одного трека.
    void trackEnded(int row); // Применить режим к фактическому концу воспроизведения.
    void finishPlaylist(); // Исчерпаны кандидаты на запуск.
    void togglePause(); // Кнопка плеера: запуск или смена состояния паузы.
    bool setPlaybackPaused(bool paused, bool fadeByButton); // Не переключает повторно и возвращает false при отказе аудио.
    void tick();
    void publishPlayback();
    void seekFromSlider(int value);
    void finishScrub(const char* source); // Зафиксировать последнюю цель. Указатель — только для лога.
    bool scrubbing() const; // Локальное удержание или продлеваемый жест с пульта.
    void seek(qint64 frame);
    void seekRelative(int seconds);
    void deleteSelected();

    // Собирает треки одним блоком перед исходной строкой. true при сохранении или неизменном порядке.
    bool moveSelected(const QStringList& ids, int before);
    void shiftSelected(int direction); // Сдвинуть выделенные блоки на одну строку вверх (-1) или вниз (+1).
    bool saveOrder(Mp3Tracks reordered); // Опубликовать новый порядок только после сохранения списка.
    int trackRow(const QString& id) const; // Индекс по стабильному ID, -1 при отсутствии трека.

    int activeRow() const { return trackRow(m_active); }

    void importFinished(const Mp3PlaylistStore& target, const std::shared_ptr<Mp3PlaylistStore::ImportBatch>& batch);
    void reportPlaybackError(const QString& track, const char* operation);

    std::optional<Mp3PlaylistStore> m_store; // Открытая группа. Отдельная копия target живёт в worker импорта.
    QString m_group; // ID для заголовка журнала и проверки смены группы.
    Mp3Tracks m_tracks; // Последний сохранённый порядок текущей группы.
    Mp3PlayerState m_state; // Режим и закладка текущей группы.
    QSet<QString> m_shufflePlayed; // Стабильные ID сыгранных треков текущего случайного круга.
    QString m_active, m_scrubTrack; // ID звучащего/приостановленного трека и владельца текущего drag позиции.
    bool m_powered = false, m_paused = false, m_writable = false, m_importing = false;
    bool m_saveAfterPause = false; // Дописать окончательную позицию после fade-out или перемотки на паузе.
    bool m_stateDirty = false; // Последняя запись состояния ещё не прошла.
    bool m_publishSeek = false; // Отправить seek только после замены локального блока и конца жеста.
    quint64 m_playlistRevision = 0; // Меняется при перестроении; страницы пульта относятся только к одному снимку.
    std::atomic_bool m_cancelImport{false}; // Только остановка окна, не переключение группы.
    QThreadPool m_importPool; // Один пакет копирования; не использует GUI и SoundManager.
    QTimer m_playbackTimer; // Проверка позиции и конца трека, в том числе когда окно скрыто.
    std::function<bool(const QString&)> m_hasListeners;
    QTimer m_remoteScrubTimer; // Завершить жест, если не пришло отпускание или продление с телефона.
    int m_remoteScrubValue = -1; // Последняя цель: продление жеста не перематывает повторно.
    Mp3PlaylistView* m_list = nullptr;
    Mp3DuckControls* m_duckControls = nullptr;
    QLabel *m_trackLabel = nullptr, *m_time = nullptr, *m_status = nullptr;
    QLabel* m_listenerCount = nullptr;
    QSlider *m_position = nullptr, *m_volume = nullptr;
    QToolButton *m_mode = nullptr, *m_play = nullptr, *m_next = nullptr, *m_add = nullptr, *m_addFolder = nullptr, *m_delete = nullptr;
    QToolButton* m_power = nullptr;
};
