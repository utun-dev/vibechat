/* Общий miniaudio-контекст и микшер desktop: сигналы, PCM, MP3, stream и до двух VoiceAudioIo (call/radio).
 * API и singleton принадлежат GUI; аппаратный output смешивает 48k stereo и отдаёт итоговый PCM как reference для AEC.
 * init подготавливает микшер/context без обязательного playback; output открывается по спросу, восстанавливается после сбоев
 * и закрывается после 500мс без источников. Видео на паузе, Call и stream удерживают выход. Radio — до завершения RX-drain.
 * Зависимые capture devices закрываются в прямом contextAboutToReset; освобождение ресурсов stream требует detachStream. */
#pragma once
#include "stream_mix_timing.h"
#include "../../cgathui_common/video/video_audio_mode.h"
#include "video_transport.h"

#include <QObject>
#include <QHash>
#include <QString>
#include <QByteArray>
#include <vector>
#include <memory>
#include <optional>
#include <map>
#include <array>
#include <cstdint>
#include <functional>
#include <mutex>
#include <QTimer>
#include "audio_device.h"
#ifdef __linux__
#include "alsa_handoff.h"
#endif
#include "../../cgathui_common/mp3/mp3_spectrum_tap.h"
#include "../../cgathui_common/mp3/mp3_audio_curve.h"

struct ma_engine;
struct ma_resource_manager;
struct ma_context;
struct ma_decoder;
struct ma_sound;
class VoiceAudioIo;
class VideoPcm;
class VideoCompressor;
#ifdef __linux__
class AlsaMixSource;
#endif

class SoundManager : public QObject {
    Q_OBJECT
public:
    struct EventSettings {
        bool enabled = true; // Допуск нового play/playLoop этого события.
        float volume = 0.8f; // Множитель общей громкости сигнала, 0..1.
    };

    static SoundManager* instance(); // Процессный singleton; первый вызов в GUI, destructor выполняет shutdown.

    bool init(); // Идемпотентно создать микшер/recovery; context может быть не готов, playback открывается по спросу.
    void shutdown(); // Закрыть устройства, PCM и сигналы; contextAboutToReset предшествует uninit. Повтор безопасен.

    void setEnabled(bool enabled); // Разрешение последующих play/playLoop; текущие звуки, raw PCM и voice не останавливает.
    bool isEnabled() const;
    void setVolume(float volume); // Ограничить 0..1 для нового сигнала/PCM-узла; уже созданные узлы и voice не меняет.
    float volume() const;

    /* Сохранить enable/volume для следующих play/playLoop; volume ограничивается 0..1. Настройки не пишутся в БД. */
    void setEvent(const QString& name, bool enabled, float volume);
    EventSettings eventSettings(const QString& name) const; // Неизвестное имя возвращает defaults EventSettings.

    bool loadSound(const QString& name, const QString& filePath); // После init: декодировать короткий файл в 48k stereo PCM; false при дубле/сбое.
    void play(const QString& name); // С начала проиграть событие, если разрешено; громкость master * event.

    /* GUI: прослушать событие с явной общей громкостью 0..1, не меняя настройки enable/volume.
     * false при отсутствии mixer/звука/ошибке start; причина в логе. Повтор заменяет предыдущий звук этого события. */
    bool preview(const QString& name, float volume);
    void playLoop(const QString& name); // Один отслеживаемый цикл: при общем enable сначала останавливает предыдущий, затем проверяет событие.
    void stopLoop(); // Остановить/перемотать отслеживаемый цикл независимо от enable; остальные PCM не затрагивает.

    ma_context* context(); // Заимствован до contextAboutToReset; nullptr до готовности/во время recovery/после shutdown.

    /* Разобрать key текущего backend в обязательный id. false для default/нет context/битого ID; id тогда не использовать. */
    static bool deviceId(const QString& key, ma_device_id* id);
    void setDevices(const QString& output, const QString& input); // Сохранить желаемые ID (пусто=default), смена output переоткрывает его.
#ifdef _WIN32
    void setWaveRt(bool enabled); // Применить Windows-only настройку к открытым и новым маршрутам.
#endif
#ifdef __linux__
    // 0 — системный звук, 1 — только вывод ALSA, 2 — прямые выход и микрофон.
    static constexpr const char* directAlsaSetting = "audio_capture_direct";
    bool directAlsa() const { return m_directAlsa; }
    bool directCapture() const { return m_directCapture; }

    // GUI: применить режим и ID одним переключением без пересоздания контекста и графа PCM.
    void setLinuxAudioRouting(const QString& output, const QString& input, bool directOutput, bool directInput = false);
    void setDirectAlsa(bool direct); // Явно переключить оба направления вместе.

    int64_t linuxDirectSwitchAt() const { return m_linuxDirectSwitchAt; } // Отсчёт передачи PCM для активных и новых capture sessions.

    static QString resolveCaptureDevice(const QString& input); // Default получает тот же ключ, что и сессия захвата.

    QString captureWarning(const QString& input) const { return m_captureWarnings.value(input); }

    void setCaptureWarning(const QString& input, const QString& warning); // Результат реальной попытки для выбранного ID.
#endif
    QString playbackDevice() const { return m_playbackId; } // Желаемый ID, может отличаться от fallback/физического выхода.

    QString captureDevice() const { return m_captureId; } // Желаемый вход; зависимые владельцы применяют его по devicesChanged.

    /* GUI: voice заимствован до detachVoice/shutdown; список меняется при остановленном output.
     * Сначала снимает прежнее подключение voice; false при неготовом context/превышении общего лимита двух источников.
     * true означает регистрацию для выбранного выхода с default fallback/recovery, не аппаратную готовность. */
    bool attachVoice(VoiceAudioIo* voice, const QString& output);
    void detachVoice(VoiceAudioIo* voice); // Завершает доступ output callback к voice; nullptr/отсутствующий voice допустимы.
    /* mix добавляет PCM 48k stereo в float-буфер: frames на канал, firstTimeUs — steady clock первого фрейма.
     * generation — метка переустройства общего output, сравнивать на неравенство. Аргументы заимствованы до возврата.
     * Callback быстрый, не вызывает API менеджера. GUI detach ждёт читателей прежнего списка.
     * ID/владельцы отдельны от VoiceAudioIo; каждому источнику нужны собственные media-часы. */
    using StreamMix = std::function<void(float*, unsigned, int64_t, uint64_t)>;
    bool attachStream(uint64_t id, StreamMix mix, unsigned reserve = StreamMixBuffer::DefaultReserve); // После init, уникальный ненулевой id.
    using StreamOutput = StreamMixOutput;
    using StreamRender = StreamMixTiming;
    unsigned waveRtRingFrames() const { return m_output.waveRtRingFrames(); }

    unsigned waveRtTargetFrames() const { return m_output.waveRtTargetFrames(); }
    using TimedStreamMix = std::function<void(float*, unsigned, const StreamRender&)>;
    // ALSA: reserve — запас PCM в кадрах отдельного производителя. 0 только для неблокирующего чтения
    // уже готовой очереди источника. На системном выходе сохраняется прежний callback устройства.
    bool attachTimedStream(uint64_t id, TimedStreamMix mix, unsigned reserve = StreamMixBuffer::DefaultReserve);
#ifdef __linux__
    // GUI: для буферизованного источника меняет цель в кадрах 48 кГц, в т.ч. на следующий запуск ALSA.
    bool setStreamReserve(uint64_t id, unsigned frames);
    // Текущий запас и часы источника. Нет значения для прямого чтения либо при закрытом ALSA.
    std::optional<StreamMixBuffer> streamBuffer(uint64_t id) const;
#endif
    void detachStream(uint64_t id); // Удаляет callback синхронно; освобождать его внешние ресурсы можно после возврата.

    QString playbackRoute(const QString& requested) { return resolveOutput(requested); } // GUI: разрешить выбранный/default ID.

    QString actualPlaybackRoute() { return m_actualOutput.isEmpty() ? resolveOutput(m_playbackId) : m_actualOutput; }

    void referenceStream(const QString& route, const int16_t* pcm, unsigned frames, int64_t firstTimeUs); // Только AEC, из push-потока.
    /* Подписка на PCM приложения для прямого ALSA и обхода отсутствующего loopback.
     * frames == 0 означает известную тишину основного микшера начиная с firstTimeUs.
     * remove ждёт завершения callback. В callback допустимо только копирование PCM. */
    using HardwareReference = std::function<void(const int16_t*, unsigned, int64_t, uint64_t, bool direct, AudioReferenceGap)>;
    void addHardwareReference(const void* owner, const QString& route, HardwareReference callback);
    void removeHardwareReference(const void* owner);

    void hardwareReference(const QString& route, const int16_t*, unsigned, int64_t, uint64_t device, bool direct = true,
                           AudioReferenceGap gap = AudioReferenceGap::None);

    bool exclusiveOutput() const { return outputAvailable() && m_output.exclusiveOutput(); }

    bool useCommonOutputForDirectStream() const; // При запросе монопольного общего выхода не открываем второй writer, включая fallback.

    QString outputWarning() const { return m_outputWarning; }
#if defined(__linux__) || defined(_WIN32)
    void retryOutput(); // GUI: повторить открытие общего выхода с предупреждением. В простое сразу закрыть устройство.
#endif
    audio_path::Device playbackInfo() const { return outputAvailable() ? m_output.pathInfo() : audio_path::Device{}; }
    bool outputAvailable() const { return m_output.initialized() && !m_resetting; } // Наличие device вне reset, не проверка прогресса callback.

    using PlaybackId = uint64_t;
    /* GUI: отдельная сессия interleaved s16, frameCount>0 на канал, sampleRate>0, channels=1/2.
     * Нужен микшер после init; устройство может восстанавливаться. Возврат: ненулевой handle либо 0 при ошибке.
     * owner должен содержать PCM начиная с data() и удерживает неизменяемые данные; без owner они копируются.
     * Заданный speed включает регулируемый темп с первого блока, включая 1×. Без speed читаем PCM напрямую.
     * Обычная сессия живёт до stopPcm/shutdown, включая конец/паузу. transient удаляется recovery-таймером, когда перестаёт играть. */
    PlaybackId playRawPcm(const int16_t* pcm, int frameCount, int sampleRate, int channels,
                         std::shared_ptr<std::vector<int16_t>> owner = {}, bool transient = false,
                         float gain = 1, std::optional<float> speed = {}, VideoAudioMode mode = VideoAudioMode::Repeat);
    // Подготовить файловый PCM с позиции frame, вернуть handle или 0 при ошибке. Запуск после limitPcm через resumePcm.
    PlaybackId playVideoPcm(std::shared_ptr<VideoPcm> pcm, uint64_t frame, float gain, float speed, VideoAudioMode mode);
    void setVideoCompressor(PlaybackId id, int db); // Предел усиления 10..50 дБ с шагом 10. Ноль выключает компрессор.
    // Усиление 0..1 и скорость −3..3. Режим SloMo переключается внутри микшера со склейкой.
    // При передаче управления между SoundTouch и SloMo anchorMs задаёт общую с видео позицию перехода.
    void setPcmMix(PlaybackId id, float gain, float speed, VideoAudioMode mode = VideoAudioMode::Repeat, std::optional<double> anchorMs = {});
    // Изменить множитель громкости 0..1 за ms в микшере, независимо от gain. from=-1 продолжает с текущего уровня.
    void fadePcm(PlaybackId id, float from, float to, int ms);
    // Ограничить часы SoundTouch концом готового видео в исходных PCM-кадрах. UINT64_MAX снимает предел.
    void limitPcm(PlaybackId id, uint64_t ready, float scale = 1.f);
    // Задать траекторию джога в миллисекундах без переоткрытия узла. false при недоступном источнике.
    bool jogPcm(PlaybackId id, const VideoPlaybackClock& clock);

    // GUI: замер после Play. startUs и frameUs по steady_clock, мкс. Ноль frameUs означает отсутствие смены кадра.
    void beginVideoResume(PlaybackId id, int64_t startUs, qint64 pauseMs);
    void reportVideoResume(PlaybackId id, int64_t frameUs, const char* reason); // Завершить замер и вывести одну сводку.
    void setVideoPaused(PlaybackId id, bool paused); // Удерживать выход во время паузы видео, в том числе при перемотке.
    void pausePcm(PlaybackId id); // Остановить и отсоединить узел от графа, дождавшись текущего чтения; неизвестный id — no-op.
    void resumePcm(PlaybackId id); // Подключить/запустить существующий узел; неизвестный id — no-op.
    void stopPcm(PlaybackId id); // Удалить сессию и освободить её owner после завершения чтения графа.
    // В исходных PCM-фреймах, сохраняет playing/paused. В режиме повтора только обновляет центр, без перезапуска узла.
    bool seekPcm(PlaybackId id, uint64_t frame); // false при сбое.
    uint64_t pcmCursor(PlaybackId id) const; // Исходные PCM-фреймы с учётом seek; для отсутствующего узла 0, максимум длина сессии.
    bool isPcmPlaying(PlaybackId id) const; // Флаг playing узла; не гарантия работающего устройства, неизвестный id — false.
    int pcmSampleRate(PlaybackId id) const; // Исходная частота либо 0 для неизвестного id.

    struct MusicPosition {
        uint64_t frame = 0; // Позиция для UI в исходных PCM-фреймах; пока идёт seek — запрошенная цель.
        bool ended = false; // Декодер достиг конца, а не просто поставлен на паузу.
        uint64_t playingFrame = 0; // Позиция фактически выданного в микшер PCM, в исходных фреймах.
        bool seekPending = false; // Новая позиция готовится или ждёт переключения.
        bool pauseFading = false; // Пауза уже запрошена, но ещё передаётся конец fade-out.
        bool startPending = false; // MP3 ещё не пущен в граф, пока не готов выход или первая позиция.
        int64_t scheduledUs = 0; // Объявленный старт с нулевого кадра в сетевой шкале, 0 для обычного пуска.
        int64_t presentationUs = 0; // Время выхода PCM на границе playingFrame, в сетевой шкале.
    };
    /* GUI: запустить кешированный MP3, заменив старый. frames/rate — длина и частота исходного PCM, volume — 0..1.
     * fadeIn включает нарастание. При startFrame > 0 начинает только с готовой позиции, не проигрывая начало.
     * До готовности выхода источник остаётся остановленным. false при ошибке графа или открытия. */
    // preroll вызывается в GUI у готового старта с нуля. true включает сетевую паузу в 500 мс.
    bool playMusic(const QString& path, uint64_t frames, int rate, float volume, bool fadeIn = false, uint64_t startFrame = 0,
                   std::function<bool()> preroll = {});

    bool setMusicPaused(bool paused, bool fade); // Пауза/продолжение. fade задаёт переход, false-результат означает ошибку.
    bool seekMusic(uint64_t frame); // Подготовить позицию в исходных фреймах, не прерывая текущий звук и не меняя паузу.
    bool musicPosition(MusicPosition& position) const; // false при отсутствии потока или ошибке курсора.
    void setMusicVolume(float volume); // Цель усиления 0..1 только для MP3, плавно во время звучания. Нет источника — no-op.
    void setMusicVadDuck(int db, int holdMs); // GUI: параметры только локального MP3. 0 дБ выключает эффект.
    void publishStreamPreviewVad(bool active); // Захват: свежая речь в превью только для локального MP3, без блокировки рендера.
    void stopMusic(); // Синхронно освободить поток и закрыть файл. Отсутствие источника допустимо.

    void observeMusic(Mp3SpectrumTap::Observer observer); // GUI: {} дожидается завершения копирования PCM и снимает подписку.
    Mp3SpectrumTap& musicSpectrum() { return *m_musicSpectrum; } // GUI: PCM музыкального узла после fade, до громкости.

    Mp3SpectrumTap::Status readMusicSpectrum(int64_t now, Mp3SpectrumTap::Window& window); // GUI: окно из текущего PCM, без seek.
    static int64_t networkPresentationTime(int64_t steadyUs); // Время AudioDevice из steady_clock в локальную шкалу сетевых пакетов.

    struct DeviceInfo {
        QString name; // Читаемое имя устройства.
        bool isDefault = false; // Default, сообщённый backend при перечислении.
        QString id; // Непрозрачный backend/base64 ID для настроек/deviceId.
    };
    /* GUI: снимок устройств текущего context; пустой список при отсутствии context/ошибке перечисления. */
    static QVector<DeviceInfo> enumeratePlaybackDevices();
    static QVector<DeviceInfo> enumerateCaptureDevices();

signals:
    void outputWarningChanged();
#if defined(__linux__) || defined(_WIN32)
    void outputRetrying(const QString& route, bool starting); // Снять monitor этого выхода перед попыткой и обновить AEC после неё.
#endif
    void musicStarted(); // GUI: узел MP3 запущен или назначен, можно передать позицию и время слушателям.
    void musicPrerollCancelled(bool rearm); // GUI: отменить старт. rearm — затем будет отдельный старт на новом выходе.
    void contextAboutToReset(); // Прямые GUI-обработчики синхронно закрывают зависимые устройства перед uninit, также при shutdown.
    void contextRestored(); // Новый context готов; output в этот момент ещё может быть не открыт.
    void devicesChanged(); // Изменились желаемые ID setDevices, не событие обнаружения hotplug.
#ifdef _WIN32
    void waveRtAboutToChange(); // Отсоединить микрофон и loopback до освобождения прежнего выхода.
    void waveRtChanged(); // Push-выходы переоткрывают маршрут с новым backend.
#endif
#ifdef __linux__
    void captureWarningChanged();
    void linuxAudioModeAboutToChange(bool directInput, bool outputChanged); // Остановить только изменяемое направление.
    void linuxAudioModeChanged(); // Новый режим и ID опубликованы, можно переоткрывать прежних подписчиков.
#endif

private:
    friend class AcousticLatencyTest; // Собственный микшер для устройств черновика без смены активных маршрутов.
    SoundManager();
    ~SoundManager();

    // Только под m_engineRenderLock. Нулевые времена означают, что этап ещё не достигнут.
    struct VideoResume {
        int64_t start = 0, pauseMs = 0; // Команда Play в мкс и длительность паузы.
        int64_t started = 0, callback = 0, pcm = 0, signal = 0, mix = 0, output = 0; // steady_clock, мкс.
        bool cold = false, measured = false; // Был ли выход закрыт и известна ли аппаратная привязка.
        int mode = -1; // Первый режим DSP, -1 пока источник не читали.
        uint64_t gaps = 0; // Число PCM-кадров тишины из-за нехватки видео либо звука.
    };
    std::map<PlaybackId, VideoResume> m_videoResumes; // Активные замеры до отчёта либо удаления сессии.
    struct AlsaSession;
    struct PcmSession {
        AlsaSession* alsa = nullptr; // Только GUI, пока данный узел подключён к отдельной очереди.
        std::mutex renderLock; // Состояние видео на отдельном выходе этого источника.
        double leadMs = 0; // Ожидание до вывода текущего PCM, только внутри отдельного графа.
        void releaseOutput(); // Отключить и дождаться производителя перед заменой узла.
        ma_sound* sound = nullptr; // Собственный узел графа; пересоздаётся при seek/restart сигнала.
        ma_audio_buffer* buffer = nullptr; // Собственный источник: копия PCM либо заимствование из owner.
        std::shared_ptr<std::vector<int16_t>> owner; // Удерживает исходный PCM до удаления узла/буфера.
        std::shared_ptr<VideoPcm> video; // Пополняемый PCM вместо ma_audio_buffer только у плеера.
        std::unique_ptr<VideoCompressor> compressor; // Общее состояние для всех режимов и перемоток одного видео.
        uint64_t frames = 0, origin = 0; // Полная длина и начало текущего узла, исходные фреймы.
        int rate = 0; // Частота исходного PCM, Гц.
        struct Tempo;
        std::unique_ptr<Tempo> tempo; // Читает PCM через SoundTouch или повторяет участок. Живёт до отсоединения узла.
        uint64_t cursor(uint64_t rendered) const; // Выходные фреймы от начала узла → позиция в исходном PCM.
        VideoAudioMode mode = VideoAudioMode::Repeat; // Обработка звука по часам видео.
        float gain = 1, speed = 1; // Относительно общего уровня и исходного темпа.
        bool adjustable = false; // Темп меняется без пересоздания источника, в том числе при проходе через 1×.
        bool transient = false; // Удалить из m_pcmSessions, когда узел больше не playing (включая pause).
        bool detached = false; // Узел отсоединён от engine endpoint при pause.
        bool videoPaused = false; // Сессия сохраняет аудиовыход на паузе, до Play/EOF/stop.
        ~PcmSession(); // Завершает чтение графа и уничтожает sound/buffer до освобождения owner.
    };
    PcmSession* pcmSession(PlaybackId id) const; // GUI: заимствованная сессия либо nullptr.
    ma_result startPcmNode(PcmSession& session); // Подключить к текущему микшеру и запустить готовый sound.
    bool createPcmNode(PcmSession& session, bool playing); // Новый sound поверх готового buffer; false при init/start ошибке.
    bool outputDemanded(); // GUI: общий output нужен ожидающему MP3, играющим PCM/sounds, voice или stream.
    void startOutputIfNeeded(); // Немедленно открыть output при спросе/готовом context; работающее устройство не трогает.
    ma_sound* openMusicDeck(const QString& path, uint32_t& rate); // Открыть остановленный потоковый узел на общем графе.
    bool startPreparedMusic(); // Запустить ожидающий MP3 только после готовности позиции и выхода, иначе оставить ожидание.
    bool cancelPrerollLocked(); // Остановить назначенный старт до выдачи PCM. Вызывать под m_engineRenderLock.
    bool drainMusicSeek(); // Подготовить последнюю цель и переставить узлы на границе блока после выдержки.
    bool holdMusicSeek() const; // Не переключать узел до 100 мс выданного PCM от предыдущей перемотки.
    void recoverAudio(); // GUI-таймер: recovery, очистка transient и idle-close общего output после 500мс без источников.
    bool openContext(); // Создать context с backoff 250..2000мс при ошибке; true публикует contextRestored.
    /* Открыть/запустить общий output с fallback на default. idleResume сохраняет playback epoch/buffers Radio;
     * обычное открытие и настоящий recovery сбрасывают playback voice. */
    enum class OutputOpenMode { Normal, ProbeExclusive }; // Проверка в простое не держит системный PCM.
    void openOutput(bool idleResume = false, OutputOpenMode mode = OutputOpenMode::Normal);
    void closeIdleOutput(qint64 idleMs);
    void setOutputWarning(const QString&);

    struct VoiceRoute {
        AudioDevice device; // Собственный отдельный playback; подключённые voice принадлежат вызывающему.
        QString wanted, actual; // Разрешённый ID маршрута и последний успешный ID с учётом default fallback.
        std::array<VoiceAudioIo*, 2> voices{}; // Заимствованные voice этого выхода, меняются только при остановленном device.
    };
    QString resolveOutput(const QString& requested); // Найденный ID либо ID default; пусто при отсутствии подходящего устройства.
    bool openVoiceRoute(VoiceRoute& route); // Открыть отдельный output с fallback; false при неготовности/отказе backend.
    void mergeVoiceRoutes(); // GUI: объединить совпавшие физические выходы, исключая двойное проигрывание/AEC reference.
    void refreshDirectReferenceRoutes(); // GUI: опубликовать копию маршрутов voice для прямых выходов.

    /* Output: смешать engine/voices/streams, ограничить PCM и передать AEC reference; вернуть число ошибок чтения engine. */
    static unsigned renderOutput(ma_engine* engine, const std::array<VoiceAudioIo*, 2>& voices,
                                 float* out, unsigned frames, int64_t firstTimeUs, bool measured, SoundManager* streams = nullptr,
                                 bool waveRt = false, bool acceptedReference = false);
    std::mutex m_streamLock; // Только управление подписчиками, вне callback.
    unsigned renderEngine(float* out, unsigned count, int64_t firstTimeUs, bool timed, bool musicOnly = false);
    struct StreamInput;
    using StreamList = std::map<uint64_t, std::shared_ptr<StreamInput>>;
    struct StreamSnapshot {
        StreamList streams; // Удерживает callbacks до завершения чтения прежнего списка.
#ifdef __linux__
        std::vector<AlsaMixSource*> local; // Владелец AlsaSession сначала исключает очередь из снимка.
#endif
    };
#ifdef __linux__
    AlsaSession* m_alsaSession = nullptr; // Только между успешным открытием и закрытием ALSA. Владелец — callback выхода.
#endif
    std::unique_ptr<StreamSnapshot> m_streamSnapshot;
    std::atomic<const StreamSnapshot*> m_rtStreams{nullptr};
    std::atomic<unsigned> m_streamReaders{0};
    void publishStreamList(); // GUI: перепубликовать после изменения состава источников.
    std::mutex m_directReferenceLock;
    std::atomic<unsigned> m_referenceSkipped{0}; // Не задерживать ALSA при переподключении опоры AEC.
    bool m_referenceInterrupted = false; // Только callback общего выхода, обозначить границу следующей порции.
    std::atomic<unsigned> m_hardwareReferenceCount{0};
    std::atomic<int64_t> m_appReferenceEndUs{0}; // Монотонная граница последнего PCM основного микшера.
    std::map<const void*, std::pair<QString, HardwareReference>> m_hardwareReferences; // Под тем же lock, выход не владеет capture.
    std::array<std::pair<VoiceAudioIo*, QString>, 2> m_directReferenceRoutes{};
    StreamList m_streams; // Callbacks живут до явного detachStream, в том числе через recovery/shutdown.
    std::atomic<uint64_t> m_outputGeneration{0}; // Метка переустройства output для stream callback.
    float m_streamLimiter = 1.0f; // Только output callback; быстрый attack, release 100ms.
    std::atomic<unsigned> m_renderErrors{0}; // Ошибки общего output, потребляются/логируются GUI-таймером.
    std::array<VoiceAudioIo*, 2> m_voices{}; // Заимствованные voice общего выхода; изменение при остановленном output.
    std::map<QString, std::unique_ptr<VoiceRoute>> m_voiceRoutes; // Собственные отдельные выходы по разрешённому ID.
    std::map<VoiceAudioIo*, QString> m_voiceSelections; // Исходный выбор voice сохраняется при объединении physical outputs.
    QString m_outputWarning;
#if defined(__linux__) || defined(_WIN32)
    QString m_exclusiveOutputReason; // Причина последнего отказа для выбранного монопольного выхода.
    bool m_retryingOutput = false; // GUI: защищает ручное переоткрытие от повторного входа через сигналы.
#endif
    bool m_exclusiveFailed = false;
    QString m_actualOutput; // Последний успешный ID общего выхода с учётом default fallback.
    bool m_resetting = false; // Context закрывается/ожидает восстановления; запрещает подключение voice и открытие их выходов.
    bool m_restoreSelections = false; // После запуска общего output нужно восстановить отдельные желаемые выходы voice.

    struct LoadedSound {
        std::shared_ptr<PcmSession> pcm; // Предварительно декодированный сигнал и собственный узел графа.
    };

    ma_engine* m_engine = nullptr; // Собственный микшер 48k stereo, не владеет аппаратным устройством/context.
    ma_resource_manager* m_musicResources = nullptr; // Два рабочих потока, чтобы seek не задерживал чтение играющего узла.
    mutable std::mutex m_engineRenderLock; // Граница блока для переключения двух MP3-узлов, без файлового I/O под lock.
    ma_context* m_context = nullptr; // Общий собственный context, заменяется при recovery.
    AudioDevice m_output; // Общий выход для engine, streams и присоединённых voice.
    QTimer m_recoveryTimer; // GUI: проверка восстановления/очистки каждые 200мс.
    QElapsedTimer m_clock; // Монотонные мс для backoff context и простоя общего output.
    qint64 m_outputIdleSince = -1; // Начало отсутствия источников общего output; -1 при спросе/закрытом устройстве.
    bool m_outputSleeping = false; // Закрыт именно по idle: повторное открытие сохраняет Radio playback без reset.
    qint64 m_contextRetryAt = 0; // Следующая допустимая попытка создать context, мс m_clock.
    int m_contextRetryDelay = 250; // Следующий backoff context, 250..2000мс.
    QString m_playbackId, m_captureId; // Сохранённые желаемые output/input, пусто=default.
#ifdef __linux__
    bool m_directAlsa = false, m_directCapture = false; // Запрос ALSA для воспроизведения и захвата соответственно.
    int64_t m_linuxDirectSwitchAt = 0; // Монотонные мс после закрытия старых потоков; 0 вне передачи.
    AlsaHandoff m_alsaOutputHandoff;
    QHash<QString, QString> m_captureWarnings;
#endif
    ma_backend m_backend = ma_backend_null; // Последний успешно открытый backend, сохраняется при recovery.
    bool m_backendSelected = false; // После первого открытия восстанавливается тот же backend.
    std::map<PlaybackId, std::unique_ptr<PcmSession>> m_pcmSessions; // Независимые raw PCM, owner освобождается с сессией.
    struct MusicFade;
    std::unique_ptr<Mp3SpectrumTap> m_musicSpectrum; // Живёт и между треками, остаётся привязан к одному окну.
    int m_musicSpectrumReadError = 0; // GUI: последний нештатный статус чтения будущих кадров, не повторяем один лог.
    std::unique_ptr<MusicFade> m_musicFade; // Общая огибающая для обоих MP3-узлов, меняется под m_engineRenderLock.
    std::atomic<uint64_t> m_streamPreviewVad{0}; // Последняя речь (мкс << 1) и бит активного превью.
    int m_musicDuckDb = 0, m_musicDuckHoldMs = 0; // Под m_engineRenderLock. Настройки задаёт окно MP3.
    Mp3VadDuck m_musicDuck; // Только рендер MP3, сохраняется между треками.
    uint64_t m_musicDuckAtUs = 0; // Последний рендер огибающей, чтобы не возобновлять устаревшее затухание после паузы.
    void updateMusicVadDuck(); // Цель огибающей из callback узла MP3, под m_engineRenderLock.
    ma_sound* m_music = nullptr; // Играющий либо поставленный на паузу узел MP3.
    ma_sound* m_musicStandby = nullptr; // Остановленный узел того же файла, готовит следующую позицию.
    uint32_t m_musicSourceRate = 0; // Исходная частота из плейлиста, единицы публичного API.
    uint32_t m_musicStreamRate = 0; // Частота PCM после ресурсного декодера miniaudio, единицы курсора узла.
    bool m_musicPaused = false; // Запрошенная пауза. До конца fade-out старый узел ещё воспроизводится.
    bool m_musicStartPending = false; // Play принят, запуск узла ждёт готовности аудиовыхода и позиции.
    bool m_musicStartFadeIn = false; // Применить fade после ожидания, не при предзаполнении устройства.
    bool m_musicStartingAtSeek = false; // Первый seek загруженного трека ещё не готов, узел в начале нельзя запускать.
    struct OutputClock {
        uint64_t generation, endFrame; // Поколение выхода и граница последнего блока в графе.
        int64_t endUs; // Прогноз слышимого времени этой границы, в сетевой шкале.
    };
    struct MusicPreroll {
        uint64_t generation, frame; // Назначенный кадр графа и поколение выхода, для которого он назначен.
        int64_t atUs, renderedUs = 0; // Объявленный и измеренный первый кадр. 0 — PCM ещё не выдан.
        bool invalid = false, reported = false;
    };
    double m_pcmLeadMs = 0; // Ожидание текущего блока до вывода, только внутри callback микшера.
    OutputClock m_outputClock{}; // Эти поля читаются и пишутся под m_engineRenderLock.
    std::optional<MusicPreroll> m_musicPreroll;
    std::function<bool()> m_musicPrerollRequested; // GUI: проверка живых слушателей при готовности источника.
    struct MusicSeek { uint64_t source, stream; }; // Одна позиция в единицах файла и ресурсного потока.
    std::optional<MusicSeek> m_musicSeek; // Только последняя запрошенная цель.
    std::optional<uint64_t> m_musicPrepared; // Таймстемп, который сейчас готовит/держит запасной узел.
    std::optional<uint64_t> m_musicOrigin; // Локальное время активного узла сразу после последнего переключения.
    QTimer m_musicSeekTimer; // Проверка готовности нового блока, выдержки старого и первого callback выхода.
    PlaybackId m_nextPlaybackId = 0; // Последний выданный handle; не сбрасывается shutdown.
    bool m_initialized = false; // Микшер создан, recovery разрешён; context/output могут отсутствовать.
    bool m_enabled = true; // Допуск новых сигналов play/playLoop.
    float m_volume = 0.8f; // Громкость последующих сигналов/создаваемых PCM-узлов.
    QHash<QString, EventSettings> m_eventSettings; // Настройки событий в памяти, сохраняются через shutdown.
    QHash<QString, LoadedSound> m_sounds; // Собственные загруженные сигналы, очищаются shutdown.
    QString m_loopName; // Имя единственного отслеживаемого циклического сигнала либо пусто.
};
