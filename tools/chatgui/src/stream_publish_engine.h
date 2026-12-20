/* Desktop publisher принадлежит MainWindow и переживает закрытие окна управления.
 * Публичные методы — GUI-поток: start открывает actor/capture, но первый KEY и Live приходят асинхронно.
 * reconfigure публикует желаемую конфигурацию; ошибка видео откатывает к последней рабочей, повторная ошибка останавливает.
 * Захват/конвертация изолированы в video capture процессе; GUI и encoder получают только собственные CPU QImage.
 * Audio callback копирует PCM; Opus/video кодируются в отдельных workers, данные уходят через общий C publisher actor.
 * setPreview показывает камеру/OBS без actor/encoder/микрофона; start использует уже открытый захват.
 * stop сразу закрывает admission publisher; камера/OBS остаются для видимого preview, остальной захват закрывается асинхронно.
 * active остаётся true до окончания actor и producers публикации; локальное preview не препятствует следующему start.
 * Деструктор передаёт закрытие capture независимому supervisor, ожидая лишь encoder/audio с обработкой Qt events. */
#pragma once
#include <QObject>
#include <QTimer>
#include <QVariant>
#include <QImage>
#include <QList>
#include <array>
#include <atomic>
#include <memory>
#include "live_video_encoder.h"
#include "stream_video_modes.h"
#include "audio_capture.h"
#include "camera_controls.h"
#include "audio_capture_lease.h"
#include "stream_mic_vad.h"
#include "../../../src/stream/stream_publisher.h"

class StreamRtlaInput;
struct stream_speech_activity;
enum class StreamAudioInput { None, Microphone, Obs }; // Выбор локального PCM, независимый от приёма RTLA.

struct StreamVideoSource {
    enum Kind { Camera, Screen, Obs }; // Первые два значения соответствуют VideoCaptureKind.
    Kind kind = Camera; // Backend захвата.
    QString name; // Отображаемое имя; не часть идентичности источника.
    QByteArray id; // Camera device-id, дескриптор screen либо "portal" для системного выбора Wayland.
    QSize size; // Физический размер screen; может быть неизвестен до первого кадра portal.
    QList<StreamVideoMode> modes; // Режимы камеры из объявленных возможностей; screen-режимы строятся отдельно.
    bool operator==(const StreamVideoSource&) const = default; // Сравнение снимков каталога, включая имя, размер и режимы.
    bool sameSource(const StreamVideoSource& other) const { // Сравнивает backend/handles, без имени, разрешения и списка режимов.
        return kind == other.kind && id == other.id;
    }
};
struct StreamPublishConfig {
    etcp_rs_limits rsLimits = etcp_rs_stream_default(); // Параметры ETCP, не меняют capture/encoder.
    StreamVideoSource source; // Выбранный capture; camera-режим должен поддерживать video.width/height и inputFps().
    LiveVideoConfig video; // Параметры encoder; поддерживаемый codec, fps 1..60, размеры в допустимом диапазоне encoder.
    int cameraFps = 0; // Явный выбор скоростного режима (>60). При 0 разрешено прореживание до video.fps.
    int requestedFps() const { return cameraFps ? cameraFps : video.fps; } // Пункт меню, в том числе при восстановлении настроек.
    int inputFps() const { // Частота захвата. Без каталога доступность режима проверит worker при открытии камеры.
        if (source.kind != StreamVideoSource::Camera || source.modes.isEmpty()) return requestedFps();
        return stream_video_camera_input(source.modes, QSize(video.width, video.height), requestedFps());
    }

    void setInputFps(int fps) {
        cameraFps = source.kind == StreamVideoSource::Camera && fps > VideoCaptureRate::Standard ? fps : 0;
        video.fps = cameraFps ? VideoCaptureRate::Standard : fps;
    }
    StreamAudioInput audioInput = StreamAudioInput::Microphone; // Источник PCM; кодек и режим трансляции от него не зависят.
    bool rtlaEnabled = false; // Добавляет UDP к микрофону либо публикует только UDP, если локального источника нет.
    bool rtlaMuteWithMic = true; // При mute глушить и RTLA. false оставляет UDP в эфире.
    bool hasLocalAudio() const { return audioInput != StreamAudioInput::None; }

    bool hasAudio() const { return hasLocalAudio() || rtlaEnabled; }

    bool sendsAudio(bool muted) const { return hasAudio() && (!muted || (rtlaEnabled && !rtlaMuteWithMic)); }
    bool startMuted = false; // Начальный mute применяется до запуска capture; дальнейшее переключение через setMuted().
    bool showCursor = true; // Учитывается поддерживаемым screen backend; portal разрешает выбор только до открытия сессии.
    bool usbFpsPriority = false; // Direct USB: удерживать частоту за счёт выдержки при нехватке света.
    bool usbHardwareJpeg = true; // Direct USB в эфире: пробовать GPU с резервным CPU. false — декодировать JPEG на CPU.
    bool nativeSize = false, automaticBitrate = false; // Screen: исходные размеры до 4096 и пересчёт bitrate при уточнении размера.
    unsigned stripes = 0; // В меню 0 — обычный режим, 1 — целый кадр сразу, 4 — четыре независимые полосы.
    bool adaptiveQp = false; // При перерасходе битрейта плавно повышать потолок выше video.maxQp, затем возвращать.
};
struct StreamObsTelemetry {
    static constexpr int64_t MaxWaitUs = 1000000; // Лимит ожидания одного видеокадра.
    size_t frames = 0, bytes = 0; // Сырые кадры в локальной очереди синхронизации.
    int64_t waitUs = 0, audioAgeUs = -1, videoAgeUs = -1; // Возраст очереди и данных на входе, -1 пока данных нет.
    uint64_t timeoutDrops = 0, gapDrops = 0, memoryDrops = 0; // За текущий захват OBS.
};
struct StreamVideoDropCounts {
    uint64_t usbErrors = 0; // Кадры, потерянные при приёме пакетов Direct USB или проверке MJPEG.
    uint64_t otherDrops = 0; // Остальные потери, не включая плановое снижение FPS.
};
struct StreamAecBandReading {
    int deltaDb10; // После − до по одному блоку, десятые дБ.
    std::optional<int> aboveNoiseDb10; // Вход над тишиной, после заполнения окна 500 мс.
    int64_t endUs; // Монотонная метка конца последнего блока PCM.
    unsigned generation; // Поколение непрерывного захвата.
    bool live; // Эфир и превью имеют независимые поколения.
};
class StreamPublishEngine : public QObject {
    Q_OBJECT
public:
    // Пустой obsEndpoint выбирает стандартный локальный сокет OBS пользователя.
    explicit StreamPublishEngine(QObject* parent = nullptr, const QString& obsEndpoint = {});
    ~StreamPublishEngine() override;
    bool start(const QString& group, const StreamPublishConfig& config); // true — запуск принят; результат/ошибки ещё асинхронны. false может начать stop.
    bool setRsLimits(etcp_rs_limits limits); // Live, без смены захвата, кодека или эпохи.
    bool reconfigure(const StreamPublishConfig& config); // true — принято, не подтверждение KEY; audio сохраняется текущий, cursor portal менять нельзя.
    void stop(); // Останавливает публикацию; видимое camera-preview сохраняется, workers/microphone и actor завершаются через tick.
    bool active() const; // Actor-id ещё принадлежит engine, включая запуск и остановку/дренирование.
    bool running() const; // Producers публикации работают либо ждут portal/CPU; локальное preview сюда не входит, stop сразу даёт false.
    bool captureReleased() const; // Workers и аппаратный захват отпущены; actor может ещё доставлять данные.
    uint64_t epoch() const; // Последняя известная эпоха, включая завершённую публикацию.
    // GUI: речь принятого к публикации PCM. Чужая группа/эпоха и остановка дают пустой снимок.
    stream_speech_activity speechActivity(const QString& group, uint64_t epoch, uint64_t now) const;
    QString group() const; // Группа текущего actor, 0 после его окончательного завершения.
    StreamPublishConfig config() const; // Копия wanted под lock; может ещё ожидать применения/отката.
    uint64_t videoBitrate() const; // Фактический выход video encoder за последний интервал около секунды, бит/с; читать в GUI-потоке.
    double videoEncoderInputFps() const; // Кадры на входе за последние 20 завершённых интервалов по 100 мс.
    int64_t cameraAssemblyUs() const; // Начало захвата → готовность всех полос последнего кадра, мкс. -1 без свежего измерения.
    int videoMaxQp() const; // Текущий потолок QP с учётом адаптации; -1 — настройки encoder.
    StreamVideoDropCounts videoDropCounts() const; // Раздельный снимок счётчиков потерь с начала публикации.
    bool videoRateWarning() const; // GUI-снимок устойчивого недобора FPS или пропусков до кодировщика.
#ifdef CHATGUI_POSE
    QByteArray cameraDevice() const; // id уже открываемой камеры для совместного чтения previewVideoChanged.
    StreamVideoMode cameraMode() const; // Размер и частота текущего захвата. Пустой размер, если камера не выбрана.
    void setAnalysisPreview(bool enabled); // Дополнительный потребитель USB preview без управления захватом.
#endif
    QVariant previewFrame() const; // Собственный CPU QImage; пустой QVariant без кадра, lifetime не связан с capture.
    void setPreview(bool enabled, const StreamPublishConfig& config = {}); // Локальная камера/OBS; false освобождает захват, если нет TX.
    std::array<unsigned, 2> takeAudioPeaks(); // GUI снимает и сбрасывает peak S16 L/R (0..32768) после mix/mute, в OBS-превью — сырой PCM.
    void setMicPreview(bool enabled, bool ultra = false); // Локальные индикаторы без публикации или воспроизведения PCM.
    void setMicVadSettings(StreamMicVadSettings settings); // Общий снимок для превью и эфира, без reconfigure видео.
    StreamMicVadSettings micVadSettings() const;
    int micVadSetting() const; // -1 — эффект выключен; 0..60 — положительная величина ослабления.
    StreamVadState micVadState() const; // Состояние актуального локального микрофона, GUI-поток.
    std::optional<StreamVadReading> micVadReading() const; // Последняя оценка актуального захвата без аудиоданных, GUI-поток.
    std::optional<StreamAecBandReading> aecBandReading() const; // Локальный снимок двух уровней, GUI-поток.
    void resetAecNoiseFloor(); // Отбрасывает историю уровня тишины, не затрагивая AEC и быструю разность.
    QList<int> codecs() const; // Кодеки LiveVideoEncoder, найденные при создании; пусто без поддержки capture.
    static QList<int> stripedCodecs(); // Кодеки с зарегистрированным FFmpeg encoder для полос; GPU проверяется при запуске.
    QList<StreamVideoSource> sources() const; // Последний асинхронный snapshot worker; до sourcesChanged список может быть пуст.
    bool obsAvailable() const; // Локальный плагин завершил handshake, raw output может оставаться выключенным.
    StreamObsTelemetry obsTelemetry() const; // GUI-снимок OBS, включая предпросмотр. Сетевой буфер сюда не входит.
    bool switchingSource() const; // Готовится связанный переход видео и локального PCM.
    void refreshSources(); // Запросить новый snapshot через IPC; GUI не опрашивает аппаратный backend.
    bool cameraControlsAvailable(const QByteArray& device) const; // Выбранный источник совпадает с текущей системной камерой.
    quint64 requestCameraControls(const QByteArray& device, quint32 control = 0, qint32 value = 0); // 0 при отказе.
    static bool supported(); // Возможности сборки HAVE_STREAM_CAPTURE; не гарантия наличия устройства или рабочего encoder.
    static bool cursorSupported(const StreamVideoSource& source); // Наличие cursor backend для выбранного screen/платформы.
    void setMuted(bool muted); // Только running+audio: глушит микрофон и, по настройке, UDP; меняет флаг actor при уходе всего звука.
    bool setAudioInput(StreamAudioInput input); // Live: заменить захват, сохраняя mute и эпоху; false при отказе, видео сохраняется.
    StreamAudioInput selectedAudioInput() const; // Выбор для GUI, включая пока не открывшийся микрофон.
    bool setRtlaEnabled(bool enabled); // Меняет RTLA независимо от микрофона; false, если переключение сейчас невозможно.
    bool setRtlaMuteWithMic(bool enabled); // Меняет область mute, в том числе в эфире; false во время запуска или остановки.
    void setRtlaPreview(bool enabled); // Запрос окна источника на приём до эфира; live-приём не зависит от окна.
    StreamRtlaInput& rtlaInput(); // Отдельные настройки и диагностика UDP-приёмника, GUI-поток.
    bool muted() const; // Текущее mute; сбрасывается при start.
    uint64_t softwareEncodingRequest() const; // Поколение ожидающего запроса CPU либо 0.

    // Ответ только текущему запросу; устаревший игнорируется, отказ вызывает rollback/stop.
    void answerSoftwareEncoding(uint64_t generation, bool allow);
signals:
    void codecsChanged(); // Сигнал перечня codec; текущая реализация определяет список один раз в конструкторе.
    void sourcesChanged(); // Изменился каталог или уточнён размер экрана; GUI перечитывает sources/config.
    void sourceCatalogStopped(); // Worker вышел после stop; видимое окно может возобновить опрос устройств.
    void cameraControlsAvailabilityChanged();
    void cameraControlsReceived(quint64 request, const CameraControlResult& result);
    void stateChanged(const QString& state); // Пользовательский текст запуска, Live, применения, остановки или ожидания CPU/portal.
    void configurationChanged(); // Настройки подтверждены либо изменилось состояние start/stop/mute; перечитать config/active/running.

    // Кадр камеры несёт монотонный PTS и поколение источника. Для других кадров PTS=-1.
    void previewVideoChanged(const QVariant& frame, qint64 cameraPts = -1, quint64 sourceGeneration = 0);
    void telemetryChanged(const stream_publisher_status& status); // Снимок actor, примерно каждые 100мс вне ожидания workers.
    void errorOccurred(const QString& error); // Ошибка может привести к rollback либо stop; сама не означает active=false.
    void audioChannelsChanged(int channels); // Фактический mono/stereo вход; mono дублируется в stereo-транспорт.

    // HW не открылся; требуется явный ответ для CPU.
    void softwareEncodingRequested(uint64_t generation, const QString& codec, const QString& details);
private:
    struct Impl;
    std::unique_ptr<Impl> m; // Workers, Qt capture backend, wanted/good generations, очередь PCM и последний video/preview.
    std::unique_ptr<StreamRtlaInput> m_rtla; // Приёмник живёт дольше окна и отсоединяет callback до уничтожения m.
    bool m_rtlaPreview = false;
    AudioCapture m_capture{AudioCapture::Measurement::AecBand}; // Микрофон 48 кГц, без кодирования в callback.
    AudioCaptureLease m_previewLease; // Shared, действует только пока открывается или закрывается превью.
    AudioCapture m_previewCapture{AudioCapture::Measurement::AecBand}; // Та же Session, если выбранный вход уже используется.
    enum class MicWait { None, Start, Enable, Switch, Close };
    std::atomic<MicWait> m_micWait{MicWait::None}; // Состояние открытия в GUI. Поток звука уточняет по нему причину ожидания PCM.
    QString m_captureId; // Общий с рацией выбор SoundManager; devicesChanged переоткрывает только аудиозахват.
    AudioCaptureLease m_microphone{AudioCaptureLease::Mode::Exclusive}; // Удерживается до закрытия устройства и завершения workers.
    QTimer m_timer; // GUI 100мс (20мс при остановке): finishStop, actor/telemetry/bitrate/таймауты и локальное превью при отсутствии публикации.
    bool openSource(const StreamPublishConfig& config); // Команда отдельному capture-процессу; ошибки приходят асинхронно.
    bool openNativeSource(const StreamPublishConfig& config, bool stage); // Камера или экран, в staging не очищает текущий кадр.
    bool openObsInput(bool publishing); // Переиспользует сессию для превью и публикации, последней требуется PCM.
    bool stageObsSwitch(const StreamPublishConfig& config);
    void stageSwitchMicrophone(uint64_t ticket);
    void cancelObsSwitch(uint64_t ticket, const QString& error);
    void commitObsSwitch(uint64_t ticket, uint32_t revision, const LiveEncodedFrame& key);
    void captureObsAudio(uint64_t session, const QByteArray& pcm, int64_t pts);
    void updatePreviewSource(); // Без публикации открывает выбранную камеру/OBS либо освобождает захват.
    void closeSource(); // Очищает кадры и освобождает backend.
    bool openMicrophone(AudioCapture::Decision decision);
    void updateMicDelivery(); // GUI: уровневый гейт требует PCM и замера DSP из одного окна.
    void updateMicPreview(); // GUI: открывает, восстанавливает или освобождает пассивную подписку.
    void closeMicPreview(bool wait = false); // wait перед уничтожением аудиоконтекста.
    void startMicrophone(); // После запуска видео забирает вход превью либо открывает устройство, пока audio worker выдаёт тишину.
    bool openLiveMicrophone();
    bool applyAudioInput(StreamAudioInput input);
    bool updateAudio(const StreamPublishConfig& previous); // Меняет encoder/флаг actor только при появлении или уходе всего звука.
    void audioEnableFailed();
    void updateRtla(); // Согласует окно предварительного приёма и активного производителя аудио.

    // Только текущее поколение: rollback к good либо stop; cameraError добавляет пояснение об ошибке подключения камеры.
    void sourceFailed(uint64_t generation, const QString& error, bool cameraError = false);
    void publicationFailed(uint64_t id, const QString& error); // Ошибка всей текущей публикации, без video rollback: errorOccurred и stop.
    void tick(); // GUI-проверка состояния actor/остановки, capture/audio timeout и статистики.
    bool finishStop(); // true — workers, микрофон и capture завершились; FIN уже дренируется независимо в actor.
    void videoLoop(StreamPublishConfig initial); // Video worker: encoder/revision, HW→CPU consent, KEY, bitrate/QP и feed actor.
    void audioLoop(); // Audio worker: 20мс stereo, compressor/Opus, пропуск устаревших blocks, feed actor.
    void captureAudio(const AudioCapture::Frame& frame); // Hardware callback: до 960 frames на элемент ограниченной очереди, без allocations/codec.
    void captureRtla(const int16_t* stereo, unsigned frames, int64_t firstUs, uint64_t route, bool gap); // Только UDP без микрофона.
};
