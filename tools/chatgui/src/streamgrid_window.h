/* Окно всех активных трансляций одного канала. Собственный catalogue owner не зависит от выбранного чата.
 * Плитка сохраняет player/decoder/часы при перекладке; новая эпоха заменяет только соответствующий player.
 * Своя плитка получает setLocalPreview до кодирования, без reader/audio. В сетке клик открывает управление своей
 * публикацией либо разворачивает чужую плитку. В режиме «Говорящий» крупный план следует за VAD,
 * клик или номер с Android-пульта закрепляет трансляцию, повторный выбор возвращает автоматический режим.
 * Исчезновение из каталога сохраняет открытый viewer в ожидании; FIN/терминальное закрытие разрешают удалить плитку.
 * Все методы — GUI-поток; диспетчер передаёт снимки через onSources, publisher — кадры через setLocalPreview.
 * Закрытие терминально: останавливает таймер/плитки и снимает свой watch. WA_DeleteOnClose задаёт владелец окна. */
#pragma once
#include <QWidget>
#include <QTimer>
#include <QElapsedTimer>
#include <QPointer>
#include <QVariant>
#include <QHash>
#include <QJsonObject>
#include <functional>
#include "stream_speaker_choice.h"
#include <vector>
#include <cstdint>

class StreamPlayerWindow;
class QGridLayout;
class QLabel;
class QPushButton;
class QCloseEvent;
class QSplitter;
class QScrollBar;
class QPropertyAnimation;
class QToolButton;
class StreamSpeakerCaption;

class StreamGridWindow : public QWidget {
    Q_OBJECT
public:
    void stopForPhone(); // Остановить watch/плитки без ожидания GUI; окно сохраняет владельцев до release.
    bool released() const; // Все decoder workers остановлены после stopForPhone.
    void retire(); // Скрыть и удалить после выхода всех renderer workers.

    // group — ненулевая CHAT-группа, parent — владелец, showSelf — сохранённый показ своей плитки.
    explicit StreamGridWindow(const QString& group, QWidget* parent = nullptr, bool showSelf = false);

    // Восстановить режим и ширину колонки в тысячных долях окна, GUI-поток.
    void setSpeakerLayout(bool enabled, int widthPermille);
    // Снимок для существующего пульта. pin=0 снимает закрепление; для записи нужны текущие view и revision.
    QJsonObject remoteSpeakers(const QJsonObject& request);
    // Владелец возвращает VAD локального publisher для эпохи этой группы.
    std::function<stream_speech_activity(uint64_t epoch, uint64_t now)> localSpeech;

    // Идемпотентно остановить viewers/watch; уничтожение плиток завершает их workers.
    ~StreamGridWindow() override;

    // Неизменная группа этого окна.
    QString group() const { return m_group; }

    // Заимствованный CHAT_EVT_STREAM_SOURCES: ошибка/другая группа игнорируются; valid=false сохраняет все плитки.
    // Новая эпоха или смена self пересоздаёт соответствующую плитку; новое имя обновляет подписи без сброса playback.
    void onSources(const uint8_t* data, int length);

    // Последний QImage локального publisher в QVariant; пустой кадр сбрасывает preview, другая группа игнорируется.
    void setLocalPreview(const QString& group, const QVariant& frame);

    // Число плиток общего вида, включая remote в ожидании/дочитывании FIN, без отключённой своей плитки.
    int tileCount() const;

    // Число столбцов ceil(sqrt(tileCount)); 0 для пустого окна, не меняется при разворачивании одной плитки.
    int gridSide() const { return m_side; }

    // ID развёрнутой чужой плитки; 0 означает общий вид.
    QByteArray focusedSource() const { return m_focused; }
signals:
    void speakerLayoutChanged(bool enabled, int widthPermille);
    void publishRequested(const QString& group); // Открыть управление своей публикацией, сохранив это окно.
    void showSelfChanged(bool enabled); // Пользователь изменил показ своей плитки, владелец сохраняет выбор в профиль.
protected:
    // stop до штатного закрытия QWidget; повторное show не возобновляет просмотр.
    void closeEvent(QCloseEvent* event) override;
    void changeEvent(QEvent* event) override;

    // Отложенная активация по короткому клику; drag/колесо остаются у видео для pan/zoom.
    bool eventFilter(QObject* watched, QEvent* event) override;
private:
    struct Tile {
        QByteArray source;
        uint64_t epoch; // Узел источника и эпоха публикации из каталога.
        QString name; // Имя заголовка/повторно открываемого player.
        bool self = false, previewPresented = false; // Прямой локальный preview; последний переданный ему кадр был валиден.
        QWidget* widget = nullptr; // Владеет player либо прямым preview, удаляется целиком.
        QWidget* video = nullptr; // Поверхность изображения; сюда направлены клики.
        StreamPlayerWindow* player = nullptr; // Только remote: владелец decoder, аудиочасов и viewer.
        QLabel* title = nullptr; // Подпись self-preview; подпись remote принадлежит StreamPlayerWindow.
        QLabel* status = nullptr; // Статус прямого preview; у remote им владеет player.
        bool listed = true; // Есть в каталоге; отсутствие не закрывает рабочий/ожидающий viewer.
        qint64 retryAt = 0; // Дедлайн повтора decoder по m_clock в мс; 0 — не назначен.
        unsigned failures = 0; // Backoff decoder: 500мс, 1/2/4/8с, далее максимум 10с.
        int number = 0; // Стабильный номер источника в этом окне.
        uint64_t lastSpeechUs = 0; // Последняя речь этой эпохи, в том числе во время перезапуска аудиовыхода.
        QPushButton* slot = nullptr; // Место крупного источника в колонке.
        StreamSpeakerCaption* caption = nullptr;
        StreamSpeakerCaption* slotNumber = nullptr;
        QPropertyAnimation* move = nullptr; // Анимация geometry, владелец — widget.
    };
    QString m_group;
    uint64_t m_owner; // Группа и независимый process-local owner каталога.
    std::vector<Tile> m_tiles; // Каждый widget принадлежит окну; удаляется целиком при смене идентичности/stop.
    std::vector<QPointer<StreamPlayerWindow>> m_retiredPlayers; // Сняты с layout, HWND живёт до конца GPU worker.
    // Элементы интерфейса принадлежат QObject-дереву этого окна.
    QGridLayout* m_grid = nullptr;
    QSplitter* m_split = nullptr;
    QWidget *m_rail = nullptr, *m_activeControls = nullptr;
    QLabel *m_stage = nullptr, *m_selection = nullptr, *m_activeNumber = nullptr;
    QPushButton* m_manage = nullptr;
    QToolButton* m_playbackSettings = nullptr; // Общие настройки всех readers в нижней строке.
    QScrollBar* m_scroll = nullptr;
    class QTabBar* m_mode = nullptr;
    QHash<QByteArray, int> m_numbers; // Номер сохраняется при повторном появлении источника.
    int m_widthPermille = 200, m_pinned = 0, m_automatic = 0, m_displayed = 0;
    uint64_t m_revision = 1, m_previousPoll = 0;
    bool m_speaker = false, m_placing = false;
    QWidget* m_controls = nullptr; // Верхняя строка сетки, скрывается при разворачивании одной трансляции.
    QPushButton* m_fullscreen = nullptr; // Переключает полноэкранный режим всей сетки.
    QPushButton* m_close = nullptr; // Закрывает окно сетки вместе с её viewers.
    QLabel* m_status = nullptr;
    QVariant m_preview; // Только последний кадр издателя; сеть/декодер для self не открываются.
    QTimer m_timer; // 250мс: повтор watch, backoff decoder и завершение исчезнувших источников.
    QElapsedTimer m_clock; // Общие монотонные часы дедлайнов плиток.
    int m_side = 0; // Число столбцов в общем виде.
    bool m_showSelf = false, m_catalogueReady = false; // Готовность нужна, чтобы toggle не заменял статус соединения.
    bool m_watching = false, m_closed = false, m_retiring = false; // Watch принят bridge; окно терминально остановлено.
    QByteArray m_focused; // Source развёрнутой чужой плитки; 0 — сетка.
    Qt::WindowStates m_gridWindowState; // Состояние окна до разворачивания remote-плитки.
    QMargins m_windowedMargins;
    QPointer<QObject> m_pressed; // Поверхность нажатия; удаление плитки безопасно обнуляет указатель.
    QPoint m_pressPosition; // Глобальная позиция нажатия для отличия клика от drag.
    bool m_dragged = false; // Пройден QApplication::startDragDistance.
    void createTile(Tile& tile); // Создать self-preview либо embedded player, установить фильтры кликов.
    void removeTile(Tile& tile);
    void setupSpeakerLayout();
    void updateSpeaker(bool animate = true); // Пересчитать VAD и применить приоритет ручного выбора.
    void placeSpeakers(bool animate); // Переложить видео по геометрии splitter, сохранив native surface.
    void setPinned(int number, const char* reason);
    void discardSpeaker(Tile& tile); // Отцепить панель, снять анимацию и выбор удаляемого плеера.
    void resizeSpeakerArea();
    bool asynchronousOutput() const;
    void updatePreview(Tile& tile); // Передать m_preview поверхности self и обновить её статус.
    void updateStatus(); // Посчитать перечисленные и включённые источники по актуальному каталогу.
    void updateControlIcons(); // Перерисовать крестик и значок fullscreen в текущей теме.
    void activateTile(const QByteArray& source); // Self запрашивает управление; remote разворачивается/возвращается в сетку.
    void restoreGrid(); // Восстановить состояние окна и раскладку, сохранив playback всех плиток.
    void arrange(); // Переложить/скрыть widgets, сохранив их decoder, reader и часы.
    void syncFullscreenVideo(); // Увеличение для всех плиток в развёрнутом окне, оверлей только для выбранной плитки.
    void tick(); // Повторить watch/decoder либо удалить отсутствующую в каталоге терминально завершённую плитку.
    void stop(); // Терминально остановить таймер/watch и уничтожить плитки; повтор безопасен.
};
