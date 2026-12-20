/* GUI-модуль: VideoRenderWidget показывает готовые QImage; VideoPlayerWindow владеет файловым
 * VideoPlayerEngine и закрывается после полного проигрывания. Методы вызываются в GUI-потоке.
 * Родитель QObject владеет дочерними виджетами; closed сообщает о closeEvent, само окно не удаляет. */
#pragma once
#include "video_source.h"

#include <QWidget>
#include <memory>
#include <QImage>
#include <QString>
#include <QPoint>
#include <QPointer>
#include <QElapsedTimer>
#include <QTimer>

class VideoPlayerEngine;
class QWindow;

/* Кадр на чёрном фоне с сохранением пропорций. Без zoom заполняет доступную область, включая увеличение.
 * В трансляции колесо останавливается на совпадении ширины/высоты, а drag двигает только выступающие части кадра. */
class VideoRenderWidget : public QWidget {
    Q_OBJECT
public:
    explicit VideoRenderWidget(QWidget* parent = nullptr, bool zoomEnabled = false);
    void setFrame(const QImage& img, bool notifyPaint = false, unsigned rotation = 0); // Shared-снимок и ориентация.
    void setExternalFrameSize(QSize oriented); // Размер кадра внешнего renderer, без пикселей; нужен для zoom/pan.
    void setUpscaleToFit(bool enabled); // Вписать кадр с увеличением. При отключении восстановить сохранённый оконный вид.
    void setMirrored(bool mirrored); // Отразить готовое изображение горизонтально, не меняя кадр, масштаб или смещение.

    bool mirrored() const { return m_mirrored; }

    void setIdleCursorHidden(bool hidden); // Скрыть курсор видео, продолжая обновлять его обычную форму при zoom/pan.

    bool upscaleToFit() const { return m_upscaleToFit; }

    QSize physicalViewportSize() const; // Физическая область вывода, общая с GPU.

    double physicalZoom() const { return m_scale; } // 0 — вписать, иначе запрошенный физический масштаб.

    QPointF pan() const; // Допустимое смещение в пикселях ориентированного кадра.
    void setPreviewFrame(const QImage& img, quint16 diagnosticId = 0); // Последний кадр захвата; 0 выключает учёт кадра.
    QRect cameraLatencyTagRect() const; // Геометрия служебной метки в локальных координатах виджета.
    void setCameraLatencyTagVisible(bool visible); // Не меняет планирование кадра; метка рисуется вместе с кадром.
    bool requestFrameUpdate(); // GUI: true, если верхнее окно доставит сигнал frameUpdate.
    void clearFrame(); // Удаляет кадр, масштаб и drag, возвращает обычный курсор и чёрный фон.
signals:
    void frameUpdate(); // UpdateRequest верхнего окна до его перерисовки.
    void framePainted(); // Qt закончил рисовать запрошенный кадр.
    void taggedPreviewPainted(quint16 id); // Один раз на диагностический кадр, после завершения QPainter.
    void viewChanged(); // Изменился масштаб, сдвиг, режим вписывания или отражение.

protected:
    bool event(QEvent* event) override;
    bool eventFilter(QObject* watched, QEvent* event) override;
    void paintEvent(QPaintEvent* event) override;
    void resizeEvent(QResizeEvent* event) override;
    void wheelEvent(QWheelEvent* event) override;
    void mousePressEvent(QMouseEvent* event) override;
    void mouseMoveEvent(QMouseEvent* event) override;
    void mouseReleaseEvent(QMouseEvent* event) override;
    quint64 paintedPreviews() const { return m_paintedPreviews; } // Разные кадры превью, нарисованные Qt за время жизни виджета.

private:
    void applyFrame(const QImage& img, bool notifyPaint, quint16 diagnosticId, unsigned rotation = 0);
    QSize frameSize() const;
    bool m_notifyPaint = false, m_cameraLatencyTagVisible = false;
    quint16 m_pendingDiagnosticId = 0, m_diagnosticId = 0, m_paintedDiagnosticId = 0;
    qreal frameScale() const; // Логические пиксели Qt на пиксель изображения; 0 без кадра/доступной области.
    void constrainView(const char* reason); // Ограничивает масштаб/смещение после zoom, resize или смены экрана; reason — для TRACE.
    void resetZoom(); // Сбросить оба вида при новом размере кадра, не сохраняя сдвиг прежнего кадра.
    void finishDrag(); // Завершает pan без сброса выбранного участка; также при hide, потере окна/захвата мыши.
    void setViewCursor(Qt::CursorShape shape); // ArrowCursor восстанавливает наследуемый курсор, если он не скрыт.

    QImage m_frame; // Последний shared-кадр, пустой рисуется чёрным.
    QImage m_preview; // Последний вход превью, ожидающий UpdateRequest.
    QPointer<QWindow> m_frameWindow; // Верхнее окно обычного плеера или сетки.
    bool m_frameRequested = false;
    QElapsedTimer m_previewReport;
    unsigned m_previewReceived = 0, m_previewPainted = 0;
    quint64 m_paintedPreviews = 0; // Общий счётчик не сбрасывается при выводе секундного лога.
    qint64 m_previewPaintedKey = 0;
    const bool m_zoomEnabled; // Выбирается при создании, например в live-плеере включён zoom.
    qreal m_scale = 0; // Физические пиксели на пиксель кадра; 0 — автоматическое вписывание.
    QSize m_externalSize;
    unsigned m_rotation = 0;
    bool m_mirrored = false;
    QPointF m_offset; // Смещение от центра в пикселях исходного кадра.
    qreal m_windowedScale = 0;
    QPointF m_windowedOffset;
    bool m_upscaleToFit = false, m_keepRestoredZoom = false; // На промежуточных resize не затирать восстановленный оконный вид.
    QPointF m_lastMouse; // Предыдущая позиция мыши в логических координатах виджета во время pan.
    bool m_panning = false; // Активен drag левой кнопкой на увеличенном кадре.
    Qt::CursorShape m_viewCursor = Qt::ArrowCursor; // Форма курсора после снятия полноэкранного скрытия.
    bool m_idleCursorHidden = false; // Локально переопределяет курсор только у этого видео.
};

/* Файловое окно. playFile(path, origin) раскрывает карточку из чата, без origin сохраняет заданную геометрию.
 * requestClose() возвращает видео в сообщение. Пульт удерживает окно только от автоматического закрытия.
 * В мини-режиме сохраняется положение обычного окна. F/Alt+Enter — полный экран, P — мини, Esc — закрыть плеер. */
class VideoControls;
class VideoShade;
class VideoPlayerWindow : public QWidget {
    Q_OBJECT
public:
    explicit VideoPlayerWindow(QWidget* parent = nullptr);
    ~VideoPlayerWindow() override;

    VideoOrigin source() const { return m_source; } // Сообщение текущего файла либо пусто.
    VideoControls* controls() const { return m_controls; } // Панель плеера для подключения локальных меток.
    void setMotionEnabled(bool enabled); // Применить настройку RIFE из профиля перед playFile().
    void setCompressorDb(int db); // Предел усиления видео из профиля, 0 — выключено.
    void setCacheLimitMb(int mb); // Бюджет из профиля перед playFile(), ноль — автоматический выбор.
    void playFile(const QString& path, const VideoOrigin& origin = {});
    void requestClose();
    bool remoteActive() const; // При активном пульте не закрывать окно в конце файла и по клику в чате.
    void remotePolled() { if (m_mode != Chat) m_remotePoll.start(); } // Открытый пульт запросил состояние текущего файла.
    bool mini() const { return playbackMode() == Mini; }
    bool playbackFullScreen() const; // Выбранный режим, в том числе при закрытии посреди перехода.
    QRect playbackGeometry() const; // Геометрия обычного окна, без промежуточных кадров и миниатюры.
    QRect miniGeometry() const; // Сохранённое положение мини-плеера либо правый нижний угол доступного экрана.
    void restoreMini(const QRect& bounds); // После задания обычной геометрии, до первого playFile(). Пустой rect — по умолчанию.
signals:
    void motionEnabledChanged(bool enabled); // Запомнить разрешение на запуск RIFE.
    void compressorChanged(int db); // Запомнить выбор максимального усиления.
    void cacheLimitChanged(int mb); // Запомнить ручной выбор в профиле.
    void fileOpened(const QString& path); // Файл успешно открыт. Используется для отметки личного вложения.
    void closing(); // Отвязать ожидание ролика до начала анимации закрытия.
    void closed(); // Движок уже остановлен, можно вызвать deleteLater.

protected:
    bool event(QEvent* event) override; // Сбрасывает жест при потере захвата, фокуса окна или скрытии.
    void keyPressEvent(QKeyEvent* event) override;
    void mousePressEvent(QMouseEvent* event) override;
    void mouseMoveEvent(QMouseEvent* event) override;
    void mouseReleaseEvent(QMouseEvent* event) override;
    void mouseDoubleClickEvent(QMouseEvent* event) override;
    void closeEvent(QCloseEvent* event) override;
    void resizeEvent(QResizeEvent* event) override;
    void paintEvent(QPaintEvent* event) override;
    void moveEvent(QMoveEvent* event) override;
    bool eventFilter(QObject* watched, QEvent* event) override;

private slots:
    void onEngineOpened(int width, int height, qint64 durationMs, bool hasAudio);

private:
    enum Mode { Chat, Windowed, Mini, Full };
    Mode playbackMode() const { return m_mode == Chat ? m_beforeClose : m_mode; }
    struct Pose {
        QRectF bounds; // Экранные координаты кадра, независимые от временного покрытия окна.
        qreal radius = 0, open = 1, dim = 0, edge = 0, opacity = 1;
        QSizeF picture{}; // Размер полного изображения до обрезки. При развороте сохраняем достигнутый масштаб.
    };
    Pose pose(Mode mode, QRect bounds) const; // Конечные значения геометрии, затемнения и прозрачности.
    QRectF pictureRect(QRectF box) const; // Область кадра с учётом панели и перехода к карточке чата.
    QSizeF pictureSize(const Pose& pose) const; // В карточке заполняет рамку, в плеере вписывается целиком.
    QRect anchor() const; // Положение исходного сообщения, пустое при отсутствии на текущем экране.
    void transition(Mode mode, int duration); // Начало либо разворот с текущих координат.
    void requestFrame(); // Запрашивает один кадр окна, если есть движение или идёт воспроизведение.
    QImage blendSource() const; // Предыдущий кадр при Enter, при открытии — постер из чата.
    void syncFrame(); // Единый шаг по монотонным часам для видео, перемещения, постера и панели.
    void updateFrame(); // Помечает поверхность видео для перерисовки.
    void coverPlayer(); // На Windows оставить видимым только прозрачный слой перехода, сохранив события окна.
    void holdFrame(QWidget* previous); // Сохраняет последний кадр прежнего окна при переносе видео и панели.
    void framePresented(); // Обмен буферов активной поверхности или отрисовка её первого растрового кадра.
    void releaseFrame(); // Снимает перекрытие поверхностей после показа замены или при отмене перехода.
    bool paintUnderlay(QPainter& painter); // Копирует готовый фон под панель. При false нужно нарисовать кадр напрямую.
    void drawSurface(QPainter& painter, QPoint origin); // Единый проход OpenGL для кадра и панели.
    void drawFrame(QPainter& painter, QPoint origin); // Общий рисунок для OpenGL и программной поверхности.
    class MotionLayer;
    MotionLayer* detachLayer(); // Возвращает панель в плеер. Слой удаляем только после отрисовки его замены.
    void advance(qreal progress); // Применяет один кадр перехода.
    void settle(); // Возвращает нативному окну конечные размеры и активирует ввод.
    void project(); // Переносит текущую фазу на видео, подложку и элементы управления.
    void idleGeometry(); // Учитывает ручное изменение размера или перенос за область кадра.
    void restorePoster(); // Возвращает постер в чат. До следующей развёртки плеер ещё держит тот же кадр.
    void toggleFullscreen();
    void toggleMini();
    void showControls();
    void fadeControls(bool show);
    void saveVideo(); // Выбор имени и фоновое сохранение локального файла.

    enum Gesture {
        Idle, DragWindow,
        ResizeLeft, ResizeRight, ResizeTop, ResizeBottom,
        ResizeTopLeft, ResizeTopRight, ResizeBottomLeft, ResizeBottomRight
    };
    Gesture hitTest(const QPoint& localPos) const; // Полоса 6 пикселей для изменения размера, внутри — перенос окна.
    void updateResizeCursor(const QPoint& localPos);
    void applyResize(const QPoint& globalPos); // Пропорции окна сохраняются на протяжении жеста.
    void cancelGesture(const char* reason); // Прервать жест без переключения воспроизведения, причина для лога.

    VideoControls* m_controls;
    VideoPlayerEngine* m_engine;
    VideoOrigin m_source;
    QPointer<VideoShade> m_shade; // Подложка — дочерний виджет окна чата.
    QRect m_normal, m_small; // Последние положения с учётом ручного перемещения.
    Mode m_mode = Windowed, m_panel = Windowed, m_oldPanel = Windowed;
    Mode m_beforeClose = Windowed; // Возврат в карточку меняет цель анимации на Chat, но сохраняет режим для следующего видео.
    Pose m_from, m_to, m_pose;
    bool m_kwinFullscreen = false; // KWin сам масштабирует окно при входе и выходе из полноэкранного режима.
    bool m_transition = false, m_switching = false, m_firstFrame = false;
    qreal m_alpha = 0, m_slide = 0, m_startAlpha = 0, m_startSlide = 0;
    QImage m_underlay; // Готовые пиксели окна до наложения панели. Только при неподвижной геометрии.
    qint64 m_underlayKey = 0; // cacheKey изображения, из которого получен фон.
    unsigned m_saved = 0, m_restored = 0; // Первичные отрисовки фона и восстановления за сеанс.
    bool m_opaqueWindow = false; // На Windows альфа нужна только слою перехода. Плеер выводит обычный непрозрачный кадр.
    MotionLayer* m_layer = nullptr; // Анимация поверх непрозрачного окна Windows или за границами окна X11.
    QWidget* m_held = nullptr; // При закрытии удерживаем сам плеер, при завершении открытия — MotionLayer.
    qreal m_presentedAt = -1; // Время вывода первого кадра замены в мс. До этого старое окно не очищаем.
    bool directOutput() const; // DXGI выводит кадры непосредственно в окно Windows.
#ifdef Q_OS_WIN
    std::unique_ptr<class VideoDxgi> m_dxgi; // Устройство, шейдер и буферы вывода.
    bool presentDirect(); // Показать кадр с панелью. При отказе перейти на растровый вывод.
#endif
    QWidget* m_gpu = nullptr; // Слой видео под обычными кнопками. Без OpenGL рисуем прямо в окне.
    QElapsedTimer m_clock; // Общая монотонная шкала времени. Все отметки ниже в мс.
    static constexpr int BookmarkBlendMs = 150; // Длительность смешивания кадров при переходе по Enter.
    QImage m_bookmarkFrame; // Снимок перед сменой позиции. Освобождаем после смешивания.
    qreal m_motionStart = 0, m_fadeStart = 0, m_blendStart = 0, m_blend = 1;
    qreal m_fadeFrom = 0, m_fadeTo = 0; // При развороте начинаем с видимой прозрачности.
    int m_motionDuration = 0, m_fadeDuration = 0, m_motionFrames = 0;
    struct {
        qreal start = 0, first = 0, last = 0; // Вход в переход, первый и последний шаг по часам окна, мс.
        qreal gap = 0, tick = 0, layout = 0, draw = 0; // Максимумы интервала, выдачи видео, геометрии и рисования, мс.
        int late = 0; // Интервалы длиннее полутора периодов экрана.
    } m_timing;
    bool m_requested = false; // Поглощаем только свой UpdateRequest, иначе Qt повторно перерисует старый кадр.
    bool m_awaitSwap = false; // В активном переходе OpenGL следующий шаг приходит после обмена буферов.
    qreal m_nextFrame = 0; // Ограничение для платформ, выдающих UpdateRequest чаще частоты экрана.
    QElapsedTimer m_remotePoll; // Через 2 с без опроса снова разрешено автоматическое закрытие.
    QTimer m_hideTimer, m_click;
    Gesture m_gesture = Idle; // Перенос и изменение размера взаимно исключаются.
    bool m_moved = false; // Пересекли порог переноса, клик по видео отменён.
    QRect m_startGeometry; // Геометрия окна в начале жеста.
    QPoint m_startGlobal; // Глобальные координаты нажатия.
};
