#pragma once

#include "video_transport.h"
#include "../../cgathui_common/video/video_audio_mode.h"
#include "video_picture.h"
#include <QObject>
#include <QImage>
#include <QString>
#include <QTimer>
#include <QVector>
#include <QElapsedTimer>
#include <QAtomicInt>
#include <QAtomicInteger>
#include <deque>
#include <vector>
#include <memory>
#include <utility>
#include <cstdint>

class QThread;
class VideoMotion;
class VideoDevice;
class VideoFrameMarks;

class VideoPcm;
Q_DECLARE_METATYPE(std::shared_ptr<VideoPcm>)

/* Файловый FFmpeg-плеер: публичные методы/сигналы — GUI, декодирование — отдельный поток.
 * open запускает воспроизведение асинхронно; close останавливает и ждёт worker.
 * EOF декодера относится к эпохе seek и лишь завершает вход. Playing/Paused сохраняются до показа последнего
 * кадра на полную длительность и окончания PCM; после этого Finished/finished приходят один раз.
 * Аудио-курсор задаёт часы до конца PCM, далее работает монотонный таймер. Seek/open сбрасывают EOF. */
class VideoPlayerEngine : public QObject {
    Q_OBJECT
public:
    enum State { Stopped = 0, Playing = 1, Paused = 2, Finished = 3 }; // Загрузка также Stopped; Finished только после доигрывания.

    enum Motion { Native, Smooth, Slow }; // Оригиналы, удвоение FPS либо двунаправленный SloMo.

    explicit VideoPlayerEngine(QObject* parent = nullptr);
    ~VideoPlayerEngine() override;

    // Запустить worker вместо прежнего файла. marks — общий кеш меток того же файла, если есть лента.
    void open(const QString& path, std::shared_ptr<VideoFrameMarks> marks = {});
    void setCacheLimitMb(int mb); // 0 — Авто, либо один из лимитов VideoCachePolicy. Действует и на паузе.
    int cacheLimitMb() const { return m_cacheLimit.loadRelaxed(); } // Выбор пользователя.
    int effectiveCacheMb() const { return m_effectiveMb; } // Активный бюджет в МБ после измерения памяти.
    int cacheCapacity() const { return m_cacheCapacity; } // Оценка числа оригиналов по текущему формату буферов.
    qint64 cachedStartMs() const { return m_cachedPts.empty() ? 0 : m_cachedPts.front(); } // Начало непрерывного участка в кеше.
    qint64 cachedEndMs() const { return m_cachedPts.empty() ? 0 : m_cachedEnd; } // Исключая правую границу, 0 при пустом кеше.
    double cacheSeconds() const { return m_cacheSeconds; } // Приблизительное время в кеше с учётом FPS.
    void setFrameSync(bool enabled); // При видимом окне presentTick вызывает окно. В фоне и без окна часы обслуживает сам движок.
    void presentTick(double periodMs = 16.); // На развёртке окна, periodMs — период экрана либо фонового таймера.
    void play(); // Возобновляет Paused; в остальных состояниях ничего не делает.
    void pause(); // Приостанавливает Playing, включая доигрывание после EOF; сохраняет кадр и позицию.
    void setMix(float gain, float speed); // Громкость 0..1, скорость 0.25..3 (в SloMo от −3 до +3).
    static bool motionAvailable(); // Рядом с плеером есть процесс RIFE и модели для этой сборки.
    void setMotion(Motion mode); // При смене режима скорость устанавливается на 1×.
    void setMotionEnabled(bool enabled); // Загрузить или выгрузить RIFE без смены режима, скорости и позиции.
    bool motionEnabled() const { return m_motionEnabled; } // Выбор в профиле, независимо от доступности GPU.
    bool motionLoaded() const { return bool(m_motion); } // У плеера есть сеанс RIFE, включая прогрев.
    void setSlowAudio(VideoAudioMode mode); // Сменить обработку звука SloMo, сохранив позицию и скорость.
    VideoAudioMode slowAudio() const { return m_slowAudio; } // Выбранный вариант для текущего окна.
    bool setCompressorDb(int db); // 0 отключает компрессор. Предел 10..50 дБ с шагом 10. false при неверном значении.
    int compressorDb() const { return m_compressorDb; } // Предел после обработки звука во всех режимах.
    Motion motion() const { return m_mode; }
    void setSlowRate(float rate); // Шкала −3..+3. На нуле кадр неподвижен и слышен его звук. Пауза останавливает оба.
    float sliderRate() const { return m_sliderRate; } // Выбранный темп SloMo, независимо от движения ленты и выбега.
    void stopJog(); // Снять захват, погасить инерцию и сохранить положение ползунка.
    void previewFrame(qint64 ms); // Последняя цель под указателем. Ответ previewReady, позиция плеера не меняется.
    void wheelTimeline(int steps); // Колесо над основной шкалой. Шаг 300 мс, 150 мс без ожидания декодера.
    void wheelJog(double steps); // Колесо над лентой SloMo, поддерживает дробные деления.
    void playBookmark(qint64 ms); // Затормозить, перейти к метке и плавно продолжить показ.
    bool playRequested() const { return m_rampClock.isValid() ? m_ramp.play : m_state == Playing; }
    void beginJog(); // Схватить ленту SloMo, сразу погасить движение. Пауза сохраняет тишину.
    void moveJog(double ms); // Позиция под указателем в мс. Скорость определяется по последним движениям мыши.
    // При смене знака следующего смещения ленты сразу отсчитываем кадры от показанной позиции.
    double jogInputMs(double frames = 0) const {
        if (m_dragTarget >= 0 && frames <= 0) return m_dragTarget;
        return m_jogGoal >= 0 && frames * m_cachedJog >= 0 ? m_jogGoal : m_displayMs;
    }
    void endJog(); // Отпустить ленту. Выбег рассчитывается по монотонным часам на развёртках.
    qint64 jogGuiWaitNs() const { return m_jogGuiWaitNs; } // Время доставки последнего кадра в GUI.
    qint64 jogPostedNs() const { return m_jogPostedNs; } // steady_clock, нс. Когда worker отправил последний кадр джога в GUI.
    static constexpr double JogDecayMs = 300.; // Постоянная времени свободного выбега, общая с пультом.
    bool jogCoasting() const { return !m_jogHeld && !m_wheelClock.isValid() && !m_jogReturning && m_jogRate != 0; }
    bool jogHeld() const { return m_jogHeld; } // Лента захвачена мышью.
    bool needsTick() const {
        return m_jogGoal >= 0 || m_wheelClock.isValid() || m_jogReturning || m_jogRate != 0 ||
               (m_state == Playing && (m_speed != 0 || m_rampClock.isValid()));
    }
    float volume() const { return m_gain; }
    float speed() const { return m_jogRate != 0 ? m_jogRate : m_speed; } // Включая мгновенную скорость джога.
    void togglePlayPause(); // Playing ↔ Paused; Finished запускает заново через seek(0).
    void stepFrame(int direction); // Пауза и соседний кадр в порядке показа: -1 назад, +1 вперёд. На краю остаётся текущий.
    void seekMs(qint64 ms); // Асинхронный seek, мс от начала; ограничивается [0, duration], если длительность известна.
    void stop(); // Отменяет worker, удаляет очередь и PCM, сбрасывает позицию/длительность; поток освобождает close.
    void close(); // stop, quit и ожидание worker до 2с, затем освобождение worker/QThread; также вызывается деструктором.

    State state() const { return m_state; }

    qint64 durationMs() const { return m_durationMs; } // Длительность контейнера/видеопотока, 0 — неизвестна либо stop.

    qint64 positionMs() const { return m_positionMs; } // Последняя позиция часов/seek; при Finished — конец принятого медиа.

    // Снимок перехода Play/Pause для пульта. elapsed — уже прошедшее время от команды в мс.
    VideoPlaybackClock playbackClock() const { return trajectory(m_displayMs, speed()); }
    double presentationMs() const { return m_displayMs; } // Позиция развёртки в мс с дробной частью для ленты SloMo.
    qint64 originalPts() const { return m_originalPts.loadRelaxed(); } // PTS последнего оригинала, −1 до показа или при seek.
    bool originalReady(qint64 ptsMs) const; // Исходный кадр с этим PTS есть в кеше, на экране либо в очереди показа.

    bool hasAudio() const { return m_hasAudio; } // Найден аудиотрек; становится false при отказе декодирования/PCM или stop.

    int videoWidth() const { return m_videoWidth; }

    int videoHeight() const { return m_videoHeight; }

    int videoRotation() const { return m_videoRotation; } // Угол для вывода currentFrame() и кадров перемотки, по часовой стрелке.

    QString filePath() const { return m_path; }

    void setVideoDevice(std::shared_ptr<VideoDevice> device) { m_device = std::move(device); } // До open. Пустое устройство оставляет CPU.
    const VideoPicture& picture() const { return m_renderFrame; } // Для вывода без чтения NV12 на CPU.
    QImage currentFrame() const; // Неизменяемый снимок показанного RGB-кадра, пустой до первого показа/после stop.

signals:
    void opened(int width, int height, qint64 durationMs, bool hasAudio); // Метаданные найдены; декодирование/PCM ещё могут завершиться ошибкой.
    void positionChanged(qint64 ms); // Текущая позиция при показе либо seek; при pause таймер остановлен.
    void stateChanged(int state); // Новое значение State уже записано; одинаковое состояние повторно не публикуется.
    void finished(); // Текущее воспроизведение завершено; все поля обновлены до сигнала, можно close/open/seek.
    void error(const QString& msg); // Ошибка текущего open; воспроизведение остановлено до сигнала.
    void speedChanged(); // Изменился темп, в том числе переход на неподвижный кадр и обратно.
    void slowAudioChanged(); // Изменился режим обработки звука, в том числе на паузе.
    void compressorChanged(int db); // Выбор в настройках или на пульте для сохранения в профиле.
    void motionEnabledChanged(bool enabled); // Сохранить выбор пользователя в профиле.
    void cacheLimitChanged(int mb); // Изменился выбор пользователя. Автоподстройка его не меняет.
    void previewReady(qint64 ms, qint64 pts, const QImage& image); // Цель и PTS в мс. Пустое изображение при промахе кеша.
    void frameCacheChanged(); // Обновилась подсветка покадрового кеша, в том числе на паузе.
    void bookmarkFrameChanging(); // Кадр метки готов. До возврата из сигнала currentFrame() содержит предыдущий кадр.
    void framePresented(); // currentFrame уже обновлён; запоздалые промежуточные кадры могут пропускаться.

private slots:
    void onWorkerOpened(int width, int height, qint64 durationMs, bool hasAudio, int rotation);
    void onAudioDecoded(std::shared_ptr<VideoPcm> pcm);
    void onFrameDecoded(const VideoPicture& image, qint64 ptsMs, qint64 endMs, int epoch);
    void onWorkerError(const QString& msg);
    void onDecodeFinished(int epoch);

private:
    void setState(State s);
    void traceResume(qint64 startUs); // Начать замер от команды Play, steady_clock в мкс.
    void reportResume(const char* reason); // Итог замера при остановке либо через секунду после Play.
    VideoPlaybackClock trajectory(double ms, double rate) const; // Текущая траектория в мс для видео и PCM.
    void forecast(const VideoPlaybackClock& clock); // Публикует ожидаемый путь в поток FFmpeg.
    qint64 videoBoundary(int direction) const; // Общая граница хода для видео и PCM, в мс исходника.
    double timerPosition() const; // Монотонная позиция между тиками без ведущего SoundTouch.
    double transportScale(double rate, double dt); // Доля запрошенного темпа по запасу кадров и времени подготовки, dt в мс.
    void limitAudio(); // Синхронизировать границу выдачи PCM с очередью готовых кадров.
    void prepareMotion(); // Загрузить RIFE для открытого видео при первом показе окна. Держим до отключения или stop().
    bool timelineActive() const { return m_wheelClock.isValid() && m_wheel.timeline; } // Линейная прокрутка основной шкалы.
    // На переходах позицию и мгновенную скорость задаёт jogPcm, независимо от режима видео.
    float pcmSpeed() const { return m_rampClock.isValid() || timelineActive() ? 0.f : m_speed; }
    VideoAudioMode pcmMode() const { return m_rampClock.isValid() || timelineActive() ? m_slowAudio : m_audioMode; }
    qint64 pauseFrame(double start, double span) const; // Ближайший достижимый PTS к середине направленного пути span в мс, −1 без цели.
    void beginRamp(bool play, qint64 bookmark = -1); // Изменить направление перехода без скачка скорости.
    void endRamp(); // Вернуть часы воспроизведения и синхронизировать PCM с достигнутой позицией.
    void startBookmark(qint64 ms); // Перейти с остановленного кадра к метке и запустить разгон.
    void tickWheel(); // Продвинуть движение колеса до текущей развёртки.
    void followDrag(double target, float rate); // Учитывать время до предыдущего ключа при движении мышью назад.
    void cancelJogGoal(); // Снять ожидающую цель и отменить ещё не показанный ответ.
    void publishJog(double target, float rate); // Обновить часы и PCM только по доступной позиции.
    void updateJog(double ms, float rate); // Передать позицию декодеру и звуку. rate измеряется в долях обычной скорости.
    void queueJogFrame(qint64 position, int direction, bool cached); // Цель в мс. Внутри кеша не отменяем RGB того же хода.
    bool jogGlide() const; // При выбеге до 1× можно снова интерполировать соседние оригиналы.
    void returnFromJog(); // Вернуться к темпу ползунка после броска или прокрутки против хода.
    void resumeAfterJog(); // Передать достигнутую позицию обычным часам без промежуточного сброса скорости.
    void tickJog(); // Выбег или остановка под неподвижной мышью.
    void resumePlayback(); // Запустить часы с текущим темпом, включая временный ноль при захвате ленты на EOF.
    void applySlowRate(float rate, float jogRate = 0); // При передаче управления джогу сохраняем начальную скорость движения ленты.
    void queueVideo(qint64 ms, bool seek = false); // Заказать поток оригиналов. Только явный seek сразу ограничивает звук.
    qint64 clockMs(); // PCM, затем непрерывный монотонный таймер после окончания аудио.
    bool alignAudio(qint64 ms, bool seek = true); // Совместить позицию PCM с видео и выбрать источник часов. При ошибке останавливает плеер.
    double presentationTime(qint64 clock); // Непрерывная позиция между квантами PCM, мс.
    void clearPending(bool keepCache = false); // Отменить выдачу и RIFE. При локальном переходе сохранить метки оригиналов.
    void presentStep(const VideoPicture& image, qint64 ptsMs); // Публикует выбранный кадр и его время без запуска аудиочасов.

    uint64_t m_openGeneration = 0; // Меняется при open/stop; отбрасывает queued-сигналы прежнего файла.
    QString m_path; // Последний запрошенный путь, сохраняется при stop/close.
    QThread* m_thread = nullptr; // Владеет engine; worker исполняет run до abort.
    class Worker* m_worker = nullptr; // Создаётся на open, удаляется на close.

    State m_state = Stopped; // Публичное состояние показа, независимо от опережающего декодирования.
    qint64 m_durationMs = 0; // Из метаданных, используется для ограничения seek/слайдера.
    qint64 m_positionMs = 0; // Мс; при pause удерживается, при stop сбрасывается.
    bool m_hasAudio = false; // Есть аудиотрек, для которого ещё не потребовался fallback на системные часы.
    int m_videoWidth = 0; // Исходные размеры видеопотока из opened, сохраняются при stop.
    int m_videoHeight = 0; // Высота в пикселях.
    int m_videoRotation = 0; // Поворот контейнера в градусах. RGB-буфер остаётся в исходной ориентации.

    /* управление worker'ом (атомики, доступны из обоих потоков) */
    QAtomicInt m_abort{0}; // 1 — прекратить run.
    QAtomicInt m_reverse{0}; // Направление чтения для эпохи seek, не меняется при остановке в нуле.
    QAtomicInt m_paused{0}; // 1 — удерживать декодирование видео; seek всё равно обрабатывается.
    QAtomicInteger<qint64> m_seekTargetMs{0}; // Цель последнего seek в мс, публикуется перед m_epoch.
    QAtomicInt m_buffered{0}; // Все отправленные, ещё не показанные/отброшенные кадры, включая queued-сигналы Qt.
    QAtomicInt m_epoch{0}; // GUI публикует новый target до release-инкремента; worker обрабатывает каждую последнюю эпоху.

    /* презентация (только GUI-поток) */
    std::shared_ptr<VideoDevice> m_device; // Общее устройство аппаратного вывода и декодирования Windows.
    std::deque<std::pair<VideoPicture, qint64>> m_pending; // Кадр и метка по ходу движения (при обратном ходе −PTS), мс.
    QAtomicInt m_cacheLimit{100}; // Для автономного движка 100 МБ. Окно чата задаёт настройку профиля до open.
    int m_effectiveMb = 0, m_cacheCapacity = 0; // Оценка после получения первых оригиналов.
    double m_cacheSeconds = 0;
    qint64 m_cachedEnd = 0; // Конец показа последнего кадра в снимке кеша, мс.
    std::deque<qint64> m_cachedPts; // Снимок меток VideoFrameCache текущей эпохи в порядке возрастания.
    QAtomicInteger<qint64> m_originalPts{-1}; // Последний показанный оригинал. Декодер считает запас относительно него.
    double m_displayMs = 0; // Время показа до округления позиции ползунка до мс.
    bool m_jogHeld = false; // Пока мышь нажата, позицию меняет только пользователь.
    double m_dragTarget = -1; // Отложенное движение назад в пределах готового кеша до пополнения запаса.
    QElapsedTimer m_dragClock; // Время продвижения по ленте, независимо от частоты событий мыши.
    double m_jogGoal = -1; // Цель за границей кеша. Отрицательная при отсутствии ожидания.
    float m_requestedJogRate = 0; // Темп запроса до ограничения декодером.
    QElapsedTimer m_deliveryClock; // Интервал между готовыми порциями.
    double m_wheelDelay = 0; // Время ожидания кадров вне траектории колеса, мс.
    int m_cachedJog = 0; // Направление непрерывного движения в кеше, 0 после промаха или остановки.
    bool m_jogDeferred = false; // До следующей развёртки меняется только цель в m_positionMs.
    unsigned m_jogTimed = 0; // Число полученных при захвате кадров с замерами.
    qint64 m_queueNs = 0, m_seekNs = 0, m_rgbNs = 0, m_guiNs = 0; // Суммарные задержки очередей, поиска и конвертации.
    qint64 m_jogGuiWaitNs = 0; // Ожидание последнего кадра в очереди Qt, нс.
    qint64 m_jogPostedNs = 0; // Для измерения перекрытия очереди с отрисовкой предыдущего кадра.
    unsigned m_jogMoves = 0, m_jogRequests = 0, m_jogShown = 0; // Статистика текущего перетаскивания.
    unsigned m_jogTicks = 0, m_jogCached = 0; // Шаги экрана и запросы внутри известного диапазона кеша.
    QElapsedTimer m_jogDuration; // Полная длительность захвата мышью для сводки при отпускании.
    VideoTempoReturn m_returnCurve; // Одинаковая траектория для видеочасов и Scratch.
    double m_returnMs = 0; // Время движения без ожидания декодера.
    bool m_jogReturning = false; // Продолжать развёртки даже при переходе через ноль или разгоне с места.
    float m_jogRate = 0; // Скорость ленты при перетаскивании и выбеге, независимо от ползунка −3..+3.
    QElapsedTimer m_wheelClock, m_rampClock; // Действительны только во время соответствующего перехода.
    VideoWheelMotion m_wheel; // Только колесо, у мыши остаётся прямое управление и свободный выбег.
    VideoPlaybackRamp m_ramp; // Разгон и торможение по Play/Pause, включая переход по Enter.
    qint64 m_bookmarkTarget = -1; // После остановки перейти к этой метке. −1 — просто остановиться.
    int m_bookmarkEpoch = -1; // Разгон по Enter начинается с показа точного кадра именно этого seek.
    float m_sliderRate = 1.f; // Положение ползунка SloMo, включая выбранный вручную ноль.
    float m_lastSlowRate = 1.f; // Возобновление по Enter из нуля.
    QElapsedTimer m_jogClock; // Интервал между движениями мыши или развёртками выбега.
    QElapsedTimer m_presentation; // Время после последней развёртки для сглаживания порций PCM.
    VideoAudioMode m_slowAudio = VideoAudioMode::Stretch; // Выбор на панели SloMo.
    VideoAudioMode m_audioMode = VideoAudioMode::Repeat; // Обработка при установившейся скорости, вне SloMo действует обычный темп.
    Motion m_mode = Native; // Управление скоростью работает и без доступного GPU.
    bool m_motionEnabled = true; // Разрешение на запуск RIFE для текущего и следующих файлов.
    bool m_useRife = false; // Отключается при ошибке процесса до открытия следующего файла.
    std::unique_ptr<VideoMotion> m_motion; // На весь файл, включая паузы и смену темпа.
    mutable VideoPicture m_renderFrame; // Последний представленный кадр, общий снимок для currentFrame.
    bool m_synthetic = false; // Нельзя отдавать синтезированный кадр новой сессии RIFE в качестве исходного.
    qint64 m_renderPtsMs = 0; // Метка показанного кадра, независимо от положения аудиочасов между кадрами.
    double m_flow = 1; // Плавное ограничение по запасу, без изменения скорости ползунка.
    double m_wheelLast = 0; // Реальное время на предыдущем тике колеса, мс.
    QElapsedTimer m_starved; // Время ожидания оригиналов, для диагностики и восстановления темпа.
    QElapsedTimer m_jogLate; // Первый промах после отпускания джога. Под мышью граница остаётся строгой.
    bool m_decodeEof = false; // EOF только текущей эпохи; не меняет состояние/возможность паузы.
    qint64 m_videoEndMs = 0; // Максимальный конец принятого кадра: PTS + его длительность.
    qint64 m_drainReportAt = 0; // Последний DEBUG-снимок доигрывания по m_elapsed, мс; не чаще раза в секунду.
    bool m_frameSync = false; // Окно запрашивает кадры у композитора.
    QTimer m_backgroundTimer; // Позволяет доиграть звук и получить EOF при скрытом окне и в автономном режиме.
    QTimer m_resumeReport; // Однократный отчёт GUI, не влияет на часы плеера.
    QElapsedTimer m_pauseAge; // Длительность паузы до следующего Play.
    qint64 m_resumePts = 0, m_resumeFrameUs = 0; // PTS на паузе (мс) и момент первого другого кадра (steady_clock, мкс).
    uint64_t m_audioPlayback = 0; // Принадлежащая engine PCM-сессия SoundManager, 0 — отсутствует.
    int m_audioSampleRate = 0; // Гц принятого PCM; 0 при отсутствии аудио/fallback.
    std::shared_ptr<VideoPcm> m_pcm; // Общие окна аудиодекодера и микшера. Живут до stop, включая replay.
    uint64_t audioFrames() const; // Опубликованная граница дорожки в PCM-кадрах, уточняется при EOF.
    float m_gain = 1, m_speed = 1; // Настройки окна сохраняются при смене файла.
    int m_compressorDb = 0; // Компрессор видео выключен до первого выбора предела.
    bool m_seekPending = false; // Первый кадр новой эпохи надо показать и на паузе.
    bool m_continuous = false; // При перестройке очереди после джога используем известный запас прежней эпохи.
    unsigned m_skipped = 0; // Диагностика отставания GUI в текущем файле.
    bool m_audioClock = false; // Часы ещё следуют PCM; после его конца продолжаются через m_elapsed.
    QElapsedTimer m_elapsed; // Монотонные часы без аудио либо после его конца; перезапускаются при play/seek.
    double m_elapsedBaseMs = 0; // Медиапозиция, соответствующая нулю m_elapsed, мс.
};
