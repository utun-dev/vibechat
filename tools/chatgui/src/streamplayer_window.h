/* Просмотр одной live-сессии (group, source, epoch): конструктор запускает подключение и worker.
 * GUI владеет окном; audio worker получает батчи/готовит PCM, video worker единолично владеет FFmpeg.
 * Low Latency читает PCM в общем микшере WaveRT/ALSA либо в отдельном выходе. Low Glitches использует SoundManager.
 * Нативный GPU worker планирует показ; на Qt canvas это делает GUI. Zoom/drag ограничены физическим 1:1.
 * Публичные методы вызываются в GUI-потоке; закрытие отменяет свой reader и завершает worker до уничтожения поверхности.
 * После конца/ошибки окно остаётся открытым с последним кадром; родительский grid решает, когда удалить или пересоздать player. */
#pragma once

#include <QWidget>
#include <thread>
#include <atomic>
#include <QTimer>
#include <QVariantAnimation>
#include <QPointer>
#include <memory>
#include <cstdint>

class VideoRenderWidget;
class QLabel;
class QCloseEvent;
class QKeyEvent;
class QMouseEvent;
class QPushButton;
class QComboBox;
class QCheckBox;
class QScrollArea;
class StreamLatencySwitch;
class StreamAudioDelayGraph;
struct stream_speech_activity;
struct StreamStartupLoad;
class StreamFrameGraphWindow;
namespace StreamWindowStyle { class Card; }

class StreamPlayerWindow : public QWidget {
    Q_OBJECT
public:
    void stopAsync(); // GUI: скрыть/отсоединить output; join выполняется в отдельном worker.

    bool released() const { return m_joinDone.load(); } // После stopAsync все worker завершены, объект ещё жив.

    void retire(); // Скрыть и удалить через event loop после остановки.

    bool asynchronousOutput() const { return m_hasGpuWorker; } // GUI: закрывать асинхронно даже после fallback.

    // group/source/epoch фиксируют media-сессию; name — подпись. embedded передаёт управление окном grid и уплотняет layout.
    explicit StreamPlayerWindow(const QString& group, const QByteArray& source, uint64_t epoch, const QString& name,
                                QWidget* parent = nullptr, bool embedded = false);

    ~StreamPlayerWindow() override;

    // GUI-поток: обновить подпись, tooltip и заголовок окна; decoder, reader, аудиочасы и громкость сохраняются.
    void setSourceName(const QString& name);
    void setPlaybackSwitchVisible(bool visible); // Общие настройки на нижней строке сетки либо у развёрнутого плеера.
    void setWindowControlsVisible(bool visible); // Grid показывает fullscreen/close у развёрнутой плитки без пересоздания playback.
    // GUI: общая нижняя строка принимает панель крупного плеера; nullptr возвращает её владельцу.
    void setSpeakerControls(bool speakerMode, QWidget* host);
    // Речевые интервалы, дошедшие до DAC; now — монотонные микросекунды stream_latency_now().
    stream_speech_activity speechActivity(uint64_t now) const;
    bool ultraLowLatencySource() const; // Автоматическое положение общей кнопки задержки для этого источника.

    // fullscreen переносит панель поверх кадра. upscaleToFit вписывает кадр с увеличением и без оверлея (например, в сетке).
    void setVideoPresentation(bool fullscreen, bool upscaleToFit);
    void stop(); // Идемпотентная окончательная остановка; повторного старта нет, сама finished/failed не устанавливает.
    bool finished() const; // Полное естественное доигрывание либо терминальное закрытие/ошибка; не просто stop().
    bool failed() const; // Ошибка, для которой grid должен переподключиться; штатные SOURCE_CHANGED/MEMBER/GROUP/SERVICE дают false.
    StreamStartupLoad startupLoad() const; // GUI: относительная стоимость отстающего декодера при первом запуске.
    bool stopOverloadedDecoder(); // GUI: повторно проверить перегрузку и остановить до ручного повтора. true при остановке.
    void resetStartupLoad(); // GUI: после освобождения ресурсов другой плиткой требуем два новых замера.
    int drainTimeoutMs() const; // finished → 0; иначе запас ready-clock в мс + 2000, ограниченный [2000, 30000], для grid.
signals:
    void statusChanged(const QString& status); // Статус/ошибка из worker; GUI показывает сообщение через queued-соединение.
    void retryRequested(); // Пользователь запросил новый player для того же источника и эпохи.
    void framePresented(); // Кадр передан Qt; для GPU уведомление только на первом кадре, cadence измеряется вне GUI.
    void fullscreenRequested(); // Embedded: владелец переключает fullscreen общего окна grid.
    void closeRequested(); // Embedded: владелец возвращает сетку вместо закрытия playback плитки.
protected:
    void closeEvent(QCloseEvent* event) override;
    void keyPressEvent(QKeyEvent* event) override;
    void showEvent(QShowEvent* event) override;
    void changeEvent(QEvent* event) override;
    bool focusNextPrevChild(bool next) override;
    bool eventFilter(QObject* watched, QEvent* event) override;
private:
    struct Playback;
    std::unique_ptr<Playback> m_playback; // Владелец reader-id, двух worker, очередей/часов и DSP; разделяемые данные под lock/атомиками.
    std::thread m_joinThread; // Join всех workers; QWidget удаляется после released.
    std::atomic<bool> m_joinDone{false};
    bool m_retired = false, m_hasGpuWorker = false; // GUI. deleteLater после завершения stopAsync.
    bool m_audioAttached = false; // GUI зарегистрировал callback общего output; detach завершается до удаления Playback.
#ifdef __linux__
    bool m_linuxAudioChanging = false; // Двухфазное переключение. Между close и новым режимом не открывать выход.
#endif
    QString m_directDeviceKey; // Последний выбор выхода для прямого устройства, независимо от выбора микрофона.
    QTimer m_timer; // Телеметрия, завершение output и показ Low glitches.
    QTimer m_videoDeadline; // Разбудить GUI к PTS следующего кадра во время догона.
    QTimer m_controlsIdle; // Одноразовое скрытие полноэкранной панели.
    QVariantAnimation m_controlsSlide; // Доля видимой высоты оверлея от 0 до 1.
    bool m_lowLatencyGui = false; // Последний режим GUI, чтобы переключение разбудило уже готовый кадр.
    StreamLatencySwitch* m_playbackSwitch = nullptr; // Тумблер общего режима с автоматическим выбором для этого источника.
    QComboBox* m_extraReserve = nullptr; // Общий дополнительный запас рядом с переключателем режима.
    QComboBox* m_audioExtraReserve = nullptr; // Фиксированная добавка аудио к запасу видео.
    VideoRenderWidget* m_render = nullptr; // Дочерний renderer с zoom, сохраняющий вид при следующих кадрах того же размера.
    StreamWindowStyle::Card* m_videoFrame = nullptr; // Рамка только у отдельного окна, в fullscreen убирает отступы.
    StreamWindowStyle::Card* m_controlsPanel = nullptr; // Нижняя панель в layout либо оверлей над renderer.
    QMargins m_windowedMargins;
    const bool m_embedded; // В обычной сетке оставляет прежнее компактное оформление.
    bool m_fullscreenVideo = false, m_controlsShown = false; // m_controlsShown — цель анимации, а не видимость QWidget.
    enum class FullscreenClick { None, Reveal, Exit };
    FullscreenClick m_fullscreenClick = FullscreenClick::None; // Действие по клику на момент нажатия; сбрасывается при drag.
    QPoint m_fullscreenPress; // Глобальные координаты нажатия для порога drag.
    QPoint m_fullscreenPointer; // Последняя позиция для отсева синтетического движения при сдвиге оверлея.
    uint64_t m_fullscreenRevision = 0; // Не выполнять отложенный выход после смены вида или скрытия окна.
    QLabel* m_title = nullptr; // Подпись источника; принадлежит QObject-дереву окна, меняется без перезапуска playback.
    QLabel* m_status = nullptr; // Статус подключения, ожидания, завершения либо ошибки; скрыт во время показа.
    QLabel* m_deliveryWarning = nullptr; // Отставание без доступного свежего KEY; показ продолжается.
    QLabel* m_decoderWarning = nullptr; // Переход на CPU и пропущенные полосы показанного кадра.
    QWidget* m_decoderError = nullptr; // Терминальная ошибка поверх видео с ручным повтором, в том числе в сетке.
    QLabel* m_decoderMode = nullptr; // Число полос и декодеры показанного кадра.
    QLabel* m_telemetry = nullptr; // Цепочка узлов, переходы и tempo.
    QLabel* m_volumeCaption = nullptr; // Подпись шкалы в отдельном окне и fullscreen.
    StreamAudioDelayGraph* m_audioDelayGraph = nullptr; // История локального пути PCM и разрывы фактического выхода.
    QPushButton* m_statisticsToggle = nullptr; // Показывает подробности текущего плеера поверх видео.
    QPointer<StreamFrameGraphWindow> m_frameGraphs; // Отдельное окно и sampler, закрываются до остановки playback.
    QScrollArea* m_statisticsOverlay = nullptr; // Панель ограничена геометрией renderer, длинные таблицы прокручиваются.
    QLabel* m_statisticsText = nullptr;
    QString m_latencyDetails, m_networkDetails; // HTML двух таблиц из текущих GUI-снимков.
    QPushButton *m_fullscreen = nullptr, *m_close = nullptr; // Кнопки справа в нижней панели; embedded делегирует их действия grid.
    QCheckBox* m_mirror = nullptr; // Локальное отражение для этого плеера, не общее для сетки.
    int64_t m_telemetryAt = 0; // Монотонное время последней телеметрии, микросекунды steady_clock.
    int64_t m_audioDelayAt = 0; // Мини-график обновляется отдельно от сетевой телеметрии, мкс steady_clock.
    void showStatus(const QString& status); // Показать строку состояния с сообщением в GUI-потоке.
    void showDecoderError(); // GUI: объяснить остановку из-за перегрузки, не запускать автоматический повтор.
    void finishAsync(); // Остановить reader и освободить декодер и буферы в фоне. Видимость определяет вызывающий.
    void attachAudio(); // Регистрирует callback 48кГц stereo; он забирает ближайший PCM и учитывает часы DAC/generation output.
    void detachAudio(bool suspend = false); // GUI: при смене маршрута не ждать закрытия устройства.
    void updateLatency(); // GUI: обновить сквозные задержки, очереди и ёмкость выхода из текущих снимков.
    void syncVideoObservation(); // GUI: исключить скрытый/свёрнутый вывод из удалённой статистики.
    void updateStatistics(); // GUI: показать последние таблицы поверх видео, если кнопка включена.
    void showFrameGraphs(); // GUI: открыть или поднять графики именно этого viewer.
    void resizeStatistics(); // GUI: подогнать видимую часть панели под renderer.
    void updateWindowStyle(); // Оформить панели по текущей палитре с учётом сетки/fullscreen.
    void resizeFullscreenControls(); // Разместить оверлей с текущим прогрессом анимации.
    void resetFullscreenInteraction(); // Остановить таймер и анимацию, очистить жест и восстановить курсор.
    void animateFullscreenControls(bool shown); // Выдвинуть/убрать оверлей без скачка при смене направления.
    void showFullscreenControls(); // Вернуть курсор, выдвинуть панель и продлить её показ.
    void hideIdleFullscreenControls(); // Запустить уход после простоя, если панель не используется.
    void fullscreenMouse(QObject* watched, QMouseEvent* mouse); // Движение и короткий левый клик в fullscreen, без перехвата pan.
    void tick(); // GUI обновляет телеметрию и отсоединяет output при завершении.
    void presentVideo(bool lowLatency); // GUI выбирает допустимый кадр и передаёт его renderer.
    void queueVideoUpdate(); // Video worker ставит одно объединяемое уведомление в GUI.
    void requestVideoUpdate(); // GUI запрашивает обновление окна, когда кадр можно показать.
#ifdef HAVE_STREAM_GPU_OUTPUT
    void startGpuOutput(); // GUI: подготовить нативное окно и запустить renderer до декодера.
    void syncGpuView(); // GUI: передать последние физические размеры и zoom/pan.
    void renderGpu(); // Владелец backend и видеочасов в GPU-режиме.
#endif
    void decode(); // Audio worker: открывает/закрывает свой reader, получает события/батчи, готовит PCM, управляет resync/tempo.
    void decodeVideo(); // Video worker: ограниченная очередь кадров, revision/generation, FFmpeg drain и отбрасывание старых результатов.
};
