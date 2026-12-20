/* Панели файлового плеера поверх видео. Плеер задаёт геометрию, фазу перехода и режим.
 * Дочерние кнопки и шкалы обрабатывают ввод, общая отрисовка сохраняет прозрачность при анимации.
 * GUI-поток, engine принадлежит окну. Индекс и кадры шкалы готовит VideoSeek. */
#pragma once

#include <QWidget>
#include <QElapsedTimer>
#include <QTimer>
#include <QVariantAnimation>
#include "video_source.h"
#include "video_seek.h"

class VideoPlayerEngine;
class QMenu;
class VideoControls final : public QWidget {
    Q_OBJECT
public:
    VideoControls(VideoPlayerEngine* engine, QWidget* parent);
    // Сбросить превью и подпись. Передать возвращённый кеш меток в open() движка для этого же файла.
    std::shared_ptr<VideoFrameMarks> reset(const QString& path, const VideoOrigin& source);
    void setSurface(QWidget* surface); // Рисовать панель поверх видео на GPU. nullptr возвращает обычную отрисовку QWidget.
    void drawPanel(QPainter& painter, const QRect& dirty); // Общий рисунок в координатах панели, dirty ограничивает область обновления.
    QRegion panelRegion() const; // Области с графикой панели в логических координатах.
    const QImage& overlay(QRegion& pixels); // Вернуть прозрачный слой DXGI и изменённые области в физических пикселях.
    void setIndexWidth(int width, bool mini, bool full); // Только конечный размер окна без промежуточных фаз.
    void stopPreview(); // Остановить индексатор при закрытии файла.
    QImage scrubFrame() const { return m_scrubFrame; } // Кадр перетаскивания до выдачи точного оригинала движком.
    VideoFrameMarks::Number currentFrameNumber() const; // Номер видимого оригинала или ключа при перемотке, 0 до первого кадра.
    void project(bool mini, bool full, qreal alpha, qreal slide, qreal radius, bool interactive, bool layer = false); // layer — панель рисует слой GPU.
    int reservedHeight() const { return m_reservedHeight; } // Высота панели под видео в пикселях Qt. Ноль — поверх кадра.
    bool pinned() const; // Не убирать элементы управления во время взаимодействия.
    // waiting удерживает кадр и статус. card — превью цели, percent=-1 скрывает прогресс, failed показывает повтор и пропуск.
    void navigationStatus(const QString& text, bool waiting, VideoOrigin card = {}, int percent = -1, bool failed = false);
    void togglePlay(bool feedback); // При клике по кадру или с клавиатуры показать символ действия.
    bool hasVideoHistory() const { return m_chatVideo; } // У текущего файла есть исходное сообщение.
    bool adjacentVideo(bool next); // Запросить соседний ролик в истории. false, если привязки к сообщению нет.
    void jumpMs(qint64 offsetMs); // Сдвинуть позицию на заданное число мс в пределах ролика.
    void setBookmarks(QVector<qint64> times); // Метки текущего файла в мс. Сортируем и исключаем повторные позиции.
    const QVector<qint64>& bookmarks() const { return m_bookmarks; } // Метки без промежуточного положения при drag.
    bool bookmarkKey(int key); // Enter — перейти с разгоном, Delete — удалить после выбора на основной шкале.
    VideoPlayerEngine* engine() const { return m_engine; } // Доступ из GUI-потока пульта.
    const QByteArray& keyMap() const { return m_keys; } // Битовая карта всего файла либо пусто до окончания прохода.
    // Метки около цели пульта в мс. При промахе заказать фоновое чтение и вернуть пустое окно.
    VideoFrameWindow remoteFrames(qint64 target);
    bool localDrag() const; // Приоритет локального перетаскивания над пультом.
    int volumePercent() const; // Положение регулятора 0..100 до преобразования в усиление.
    void setVolumePercent(int value); // Применить через общий регулятор, ограничив значение диапазоном 0..100.
    void setPlaybackMode(bool slow, bool smooth, float speed = 1); // Обновляет также расположение шкал.
    qint64 selectedBookmark() const { return m_selected; } // -1 без выделения.
    int bookmarkRevision() const { return m_revision; } // Версия списка без временной позиции drag.
    bool changeBookmark(qint64 from, qint64 to); // -1 означает добавление или удаление. false при конфликте.
    bool chooseBookmark(qint64 ms, bool play); // Выделить и опционально выполнить Enter.
    bool adjacentBookmark(bool next); // Перейти относительно текущего времени, false на границе.
    void mute(); // Восстановление возвращает последнюю ненулевую громкость.
    void adjustVolume(int step); // Приращение в процентах.
signals:
    void localInput(); // Отменить удалённый захват до обработки локального ввода.
    void bookmarkFile(const QString& path); // Начало новой сессии даже для повторного открытия того же файла.
    void bookmarkEdited(qint64 from, qint64 to); // −1 вместо from при добавлении, вместо to при удалении.
    void reservedHeightChanged(); // Обновить вписывание кадра при смене расположения панели.
    void panelChanged(); // Изменился слой DXGI, требуется обновить вывод окна.
    void scrubFrameChanged(); // Показать кадр индекса на активной поверхности.
    void activity(); // Движение мыши либо клавиатурный ввод.
    void retryRequested(); // Повторить поиск или получение файла.
    void skipRequested(); // Продолжить в том же направлении.
    void adjacentRequested(bool next); // Найти соседнее видео текущего чата в направлении next.
    void closeRequested();
    void miniRequested();
    void fullscreenRequested();
    void saveRequested();
protected:
    void paintEvent(QPaintEvent*) override;
    bool eventFilter(QObject*, QEvent*) override;
private:
    class Button;
    class Slider;
    enum Action { Save, Close, Restore, Sound, Previous, FrameBack, Toggle, FrameForward, Next, Slow, Stretch, Scratch, Repeat,
                  Speed, Mini, Full, Dock, Settings, Retry, Skip, Count };
    void layoutControls(); // Расстановка в зависимости от ширины, режима и анимации.
    void layoutVolume(); // Оставить место для времени и номера кадра при изменении ширины или длительности.
    void drawButton(QPainter& painter, Action action);
    void drawTimeline(QPainter& painter);
    double bookmarkX(qint64 ms, bool jog) const; // Локальная координата основной шкалы или ленты, включая дробную фазу.
    void drawBookmarks(QPainter& p, bool jog); // Обе шкалы используют общие данные и выделение.
    bool bookmarkEvent(bool jog, QMouseEvent* mouse); // Захват маркера раньше seek или вращения джога.
    void editBookmark(qint64 from, qint64 to); // Применить законченное редактирование и запросить сохранение.
    bool previewVisible() const; // Миниатюра над шкалой заменяет джог только во время показа.
    void drawSlowRate(QPainter& painter); // Двунаправленная шкала SloMo над полосой позиции.
    void updateRuler(); // Заказать соседние метки до выхода позиции за границы текущего окна.
    void drawRuler(QPainter& painter, int width); // Риски кадров, секунд и дорожка меток над ползунком SloMo.
    void showMenu(Action owner); // Открыть список у нажатой кнопки, сверху или снизу от неё.
    void addRates(); // Скорости и интерполяция.
    void addCacheLimits(); // Бюджет оригиналов и длительность доступного кеша.
    void loadPreview(bool exact); // Сначала проверять кеш оригиналов. При промахе уточнять ключ после остановки мыши.
    void showPreview(qint64 ms, qint64 pts, const QImage& image, bool exact, bool cached); // Позиция мыши и время кадра в мс.
    void feedback(const QString& text); // Краткая подсказка действия по центру кадра. Пустая строка — play/pause.
    void refresh(const QRect& dirty = {}); // Перерисовать область панели или всю поверхность, если dirty пустая.
    void refreshTime(); // Обновить подписи позиции и номера кадра между кнопками.
    void syncPosition(); // Синхронно обновить обе шкалы и скорость по текущей позиции.
    void syncButtons(); // Подписи для мыши и средств доступности.

    VideoPlayerEngine* m_engine;
    QImage m_overlay; // Маска панели для смешивания на GPU.
    QRegion m_drawn; // Предыдущее покрытие текстуры панели.
    QRegion m_dirty; // Изменившиеся части панели в логических координатах.
    QWidget* m_surface = nullptr; // Поверхность окна. При смене родителя панели сбрасывается до переноса.
    Button* m_buttons[Count] = {};
    Slider *m_seek, *m_volume, *m_rate; // Позиция, громкость и скорость SloMo в сотых долях.
    QMenu* m_menu; // Одно всплывающее меню, содержимое обновляется при открытии.
    QMenu* m_compressor; // Подменю настроек видео с вариантами максимального усиления.
    Action m_menuOwner = Speed; // Выделяем кнопку открытого меню.
    QTimer m_jogPaint; // Срок ожидания нового кадра перед отдельным обновлением шкал.
    QTimer m_reserveTimer; // Отложенное расширение запаса меток на неподвижной ленте.
    qint64 m_reserveAt = -1; // Последняя позиция для различения простоя и перерисовки.
    qint64 m_frameTarget = -1; // Позиция незавершённого запроса ленты, мс.
    QString m_author, m_date, m_error, m_feedback;
    bool m_chatVideo = false; // Есть привязка к истории чата.
    VideoOrigin m_target; // Превью и подпись следующего ролика.
    int m_downloadPercent = -1; // 0..100, только переданные байты.
    bool m_failed = false; // Показать выбор действия после ошибки.
    QString m_navigation; // Подсказка о поиске, прогрессе или границе истории.
    QTimer m_notice; // Скрывает краткое сообщение после завершения поиска.
    QString m_fps; // Число внутри значка FPS, пусто до получения метаданных файла.
    QPixmap m_avatar;
    VideoSeek* m_index = nullptr;
    VideoFrameWindow m_frames; // Локальные метки кадров, независимые от прореженного индекса перемотки.
    quint64 m_frameRequest = 0; // Ожидаемый ответ индексатора, 0 при отсутствии запроса.
    QElapsedTimer m_rulerGap; // От промаха кеша до появления точных PTS под указателем.
    qint64 m_frameErrorAt = -1; // При ошибке не повторять тот же запрос на каждой развёртке.
    QByteArray m_keys; // Битовая карта ключей этого файла.
    int m_revision = 0; // Ревизия списка меток.
    QVector<qint64> m_bookmarks; // Уникальные миллисекунды в порядке показа, независимо от меток кадров.
    qint64 m_selected = -1, m_dragTime = -1; // Исходная и предварительная позиции выбранной метки.
    qint64 m_hoverTime = -1; // Позиция под мышью на дорожке меток основной шкалы, −1 вне дорожки.
    double m_dragOffset = 0; // Расстояние от указателя до центра маркера в начале переноса.
    bool m_selectedOnJog = false, m_dragging = false; // На джоге разрешён только перенос.
    bool m_localJog = false; // Только захват мышью получает MouseMove и UngrabMouse.
    double m_jogX = 0; // Последняя координата мыши на захваченной ленте, логические пиксели.
    QImage m_thumbnail, m_scrubFrame;
    qint64 m_thumbnailPts = -1; // Время кадра под указателем, в мс. Может отличаться от положения мыши.
    qint64 m_cachedPreview = -1; // Цель из кеша, которую не должен заменять запоздавший ключ индексатора.
    qint64 m_shownPts = VideoFrameMarks::None; // Последний показанный оригинал остаётся на экране в ожидании seek.
    qint64 m_scrubPts = VideoFrameMarks::None; // PTS миниатюры, временно заменившей оригинал при перемотке.
    QTimer m_previewTimer; // Точное превью только при остановке указателя.
    bool m_resume = false; // Восстановить воспроизведение при отпускании шкалы.
    int m_seekWheel = 0; // Накопленная часть деления колеса над основной шкалой, 120 единиц на шаг.
    int m_previousVolume = 100; // Последняя ненулевая громкость в процентах для возврата после mute.
    QVariantAnimation m_flash;
    qreal m_alpha = 0, m_slide = 0, m_radius = 0;
    bool m_mini = false, m_full = false;
    bool m_inlineJog = false; // На широком экране лента расположена справа от ряда кнопок.
    int m_reservedHeight = 0; // От верхней границы нижнего блока до края окна без анимации.
    int m_pad = 0, m_bar = 0, m_top = 0, m_bottom = 0, m_area = 0;
};
