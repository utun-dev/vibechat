#include <QComboBox>
#include <QDoubleSpinBox>
#include <QLocale>
/* Настоящие FFmpeg/Opus/uAV2/RS и ядро. X11 capture дополнительно запускается под Xvfb.
 * Null miniaudio подаёт два разных тона вместо физического микрофона, не подменяя encoder/публикацию. */
#include <QtTest>
#include <QTimer>
#include <QLabel>
#include <QLayout>
#include <QCheckBox>
#include <QSpinBox>
#include <QMenu>
#include <QMenuBar>
#include <QActionGroup>
#include <QToolButton>
#include <QPushButton>
#include <QMessageBox>
#include <QJsonDocument>
#include <QJsonArray>
#include <QJsonObject>
#include <QScreen>
#include <QWindow>
#include <QDir>
#include <QTemporaryDir>
#include <QProcess>
#include <QFile>
#include <QTemporaryFile>
#include <QLoggingCategory>
#include <QScopeGuard>
#include <QPainter>
#include <QPixmap>
#include <QTranslator>
#include <QLineEdit>
#include <QScrollBar>
#include <QSlider>
#include <QTableWidget>
#include <atomic>
#include <thread>
#include <cmath>
#include <mutex>
#include <optional>
#ifdef TEST_NULL_AUDIO
#include <pthread.h>
#endif
#include "../src/live_video_encoder.h"
#include "../src/gui_theme.h"
#include "../src/stream_qp_control.h"
#include "../src/mic_capture_dsp.h"
#include "voice_dsp/mic_processor.h"
#include "../src/stream_publish_engine.h"
#include "../src/audio_path.h"
#include "../src/stream_input_frame_rate.h"
#include "../src/stream_publish_video_queue.h"
#include "../src/stream_stripe_fifo.h"
#include "../src/stream_video_stripes.h"
#ifdef HAVE_FFMPEG
#include "../src/live_video_pixels.h"
#endif
#include "../src/video_capture_source.h"
#include "../src/videoplayer_window.h"
#include "../src/stream_publish_window.h"
#include "../src/stream_rtla_window.h"
#include "../src/stream_lc3plus.h"
#include "rtla_sender_fixture.h"
#include "frameless_drag_fixture.h"
#include "../src/stream_stats_window.h"
#include "../src/sound_manager.h"
#include "../transport/stream_bridge.h"
#ifdef HAVE_FFMPEG
#include "../src/stream_software_decoder.h"
#endif
extern "C" {
#include "utun_instance.h"
#include "u_async.h"
#include "chat/chat_core.h"
#include "chat/chat_setting.h"
#include "stream/stream.h"
#include "stream/stream_playback_audio.h"
#include "stream/stream_member.h"
#include "debug_config.h"
#include "mem.h"
#include "sqlite3.h"
#include "opus_codec.h"
#include "audio_compressor.h"
#include "video/video.h"
#ifdef HAVE_FFMPEG
#include <libavutil/mem.h>
#endif
}
#ifdef HAVE_STREAM_CAPTURE
#include <QVideoWidget>
#include <QVideoSink>
#include <QVideoFrame>
#include "stream_capture_fixture.h"
#include "stream_usb_capture_fixture.h"
#ifdef TEST_USB_GPU_VIDEO
#include "usb_publish_camera_fixture.h"
#endif
#endif
#ifdef HAVE_STREAM_OBS
#include "stream_obs_fixture.h"
#endif
#ifdef UTUN_STREAM_X11_CURSOR
#include "../src/stream_screen_cursor.h"
#include <QtGui/qguiapplication_platform.h>
#include <X11/Xlib.h>
#include <X11/Xatom.h>
#undef None
#undef Status
#endif
#ifdef UTUN_STREAM_WIN_CURSOR
#include "../src/stream_screen_cursor.h"
#include <QtGui/qscreen_platform.h>
#include <qt_windows.h>
#endif

#if defined(TEST_NULL_AUDIO) || defined(Q_OS_WIN)
struct VideoFeed { uint64_t pts, captureToEncode; uint32_t revision; unsigned stripe; bool key, fullKey; int result; uint64_t ageUs = 0; };
static std::mutex videoFeedLock;
static std::atomic<bool> trackVideoFeed{false}, remoteUsbSession{false}, usbWorkerRestarted{false}, usbRawRequired{false};
static std::atomic<bool> usbExposureRecovered{false};
static std::atomic<unsigned> usbFaultStage{0};
static void observeUsbSession(int, const char*, const char* message) {
    if (std::strstr(message, "USB test fault sequence started")) usbFaultStage = 1;
    if (std::strstr(message, "USB test fault sequence completed")) usbFaultStage = 2;
    if (std::strstr(message, "desktop Direct USB GPU publisher generation=")) remoteUsbSession = true;
    if (std::strstr(message, "USB GPU capture worker failed, reopening raw capture")) usbWorkerRestarted = true;
    if (std::strstr(message, "USB exposure recovery completed")) usbExposureRecovered = true;
    if (std::strstr(message, "JPEG lacks independently decodable strips")) usbRawRequired = true;
}
static std::vector<VideoFeed> videoFeeds;
#endif

#ifdef TEST_NULL_AUDIO
static ma_device_data_proc captureCallback;
// В ручном прогоне используем настоящий backend для микшера, захвата и диагностики устройства.
static bool physicalAudio = false;
static std::atomic<unsigned> physicalUnderruns{0}, physicalWaits{0}, physicalPairs{0};
static void observePhysicalAudio(int, const char*, const char* message) {
    if (std::strstr(message, "source=direct reason=alsa_underrun filter=retain")) ++physicalUnderruns;
    if (!std::strstr(message, "reference timing ") || !std::strstr(message, "source=direct ")) return;
    unsigned pairs = 0, waits = 0;
    if (const auto* p = std::strstr(message, " pairs="); p && std::sscanf(p, " pairs=%u", &pairs) == 1) physicalPairs += pairs;
    if (const auto* p = std::strstr(message, " ref_wait_blocks="); p && std::sscanf(p, " ref_wait_blocks=%u", &waits) == 1) physicalWaits += waits;
}
static std::atomic<bool> failAudioEncoding{false};
static std::atomic<bool> suppressMicrophone{false}, silentMicrophone{false}, slowCaptureClose{false};
static std::atomic<bool> failCaptureOpen{false}, holdCaptureOpen{false};
static std::atomic<unsigned> captureOpens{0}, audioEncodes{0};
static std::atomic<int> sourceRateTarget{0};
struct RtlaImpulse {
    unsigned phase = 0, offset = 0;
    uint64_t position = 0, pts = 0;
    int64_t injected = 0, encoded = 0, admitted = 0;
};
static std::atomic<unsigned> rtlaProbePhase{0};
static std::atomic<bool> rtlaTrackPublisher{false};
static std::atomic<bool> rtlaGainProbe{false};
static std::atomic<unsigned> rtlaCompressorCalls{0}, rtlaUdpAtCompressor{0};
static std::atomic<uint64_t> rtlaFeedPts{0};
static std::mutex rtlaProbeLock;
struct ObsFeed { bool video; uint64_t pts; };
static std::mutex obsFeedLock;
static std::atomic<bool> trackObsFeed{false};
static std::vector<ObsFeed> obsFeeds;
static std::atomic<bool> trackStartup{false};
static std::atomic<int> firstMicDelayMs{0};
struct StartupPacket { uint64_t pts; QByteArray bytes; int64_t sentUs, queuedUs; };
static std::vector<StartupPacket> startupAudio;
static unsigned startupVideo = 0;
static std::optional<RtlaImpulse> injectedImpulse;
static std::vector<RtlaImpulse> rtlaImpulses;
static thread_local std::optional<RtlaImpulse> encodedImpulse;
static int64_t rtlaProbeUs() {
    return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
extern "C" int __real_audio_compressor_process_frame(struct audio_compressor*, const int16_t*, int16_t*, size_t);
extern "C" int __wrap_audio_compressor_process_frame(struct audio_compressor* ac, const int16_t* in, int16_t* out, size_t count) {
    encodedImpulse.reset();
    if (const auto delay = firstMicDelayMs.exchange(0)) std::this_thread::sleep_for(std::chrono::milliseconds(delay));
    if (rtlaTrackPublisher.load()) {
        ++rtlaCompressorCalls;
        for (size_t i = 0; i < count; i += 2) if (std::abs(int(in[i])) > 1800) { ++rtlaUdpAtCompressor; break; }
    }
    if (rtlaProbePhase.load()) for (size_t i = 1; i < count; i += 2) {
        if (in[i] > -27000) continue;
        const auto now = rtlaProbeUs();
        const std::lock_guard<std::mutex> guard(rtlaProbeLock);
        if (injectedImpulse && now - injectedImpulse->injected < 75000) {
            encodedImpulse = std::exchange(injectedImpulse, {});
            encodedImpulse->offset = unsigned(i / 2); encodedImpulse->encoded = now;
        }
        break;
    }
    const int result = __real_audio_compressor_process_frame(ac, in, out, count);
    // Предсказуемое изменение gain для проверки места микшера, независимо от реакции VAD.
    if (!result && rtlaGainProbe.load()) for (size_t i = 0; i < count; ++i) out[i] /= 8;
    return result;
}
#endif
#if defined(TEST_NULL_AUDIO) || defined(Q_OS_WIN)
extern "C" int __real_stream_publisher_feed_timed(stream_publisher*, uint64_t, int, unsigned, uint64_t, int, int,
    const uint8_t*, size_t, const stream_media_format*, const stream_latency_source*, int);
extern "C" int __wrap_stream_publisher_feed_timed(stream_publisher* publisher, uint64_t id, int video, unsigned stripe, uint64_t pts, int key,
    int fullKey, const uint8_t* data, size_t size, const stream_media_format* format, const stream_latency_source* timing, int vadActive) {
#ifdef TEST_NULL_AUDIO
    const auto now = encodedImpulse ? rtlaProbeUs() : 0;
#endif
    const auto result = __real_stream_publisher_feed_timed(publisher, id, video, stripe, pts, key, fullKey, data, size, format, timing, vadActive);
#ifdef TEST_NULL_AUDIO
    if (result == 1 && trackStartup) {
        const std::lock_guard guard(obsFeedLock);
        if (!video) {
            const auto sent = int64_t(stream_latency_now());
            startupAudio.push_back({pts, QByteArray(reinterpret_cast<const char*>(data), int(size)), sent,
                timing && timing->input ? sent - int64_t(timing->input) : -1});
        }
        else if (!stripe) ++startupVideo;
    }
    if (result == 1 && trackObsFeed) {
        const std::lock_guard<std::mutex> guard(obsFeedLock);
        obsFeeds.push_back({video != 0, pts});
    }
#endif
    if (video && trackVideoFeed) {
        const std::lock_guard<std::mutex> guard(videoFeedLock);
        const auto captureToEncode = timing && timing->captured && timing->process >= timing->captured ? timing->process - timing->captured : 0;
        const auto age = timing && timing->captured ? stream_latency_now() - timing->captured : 0;
        videoFeeds.push_back({pts, captureToEncode, format->revision, stripe, key != 0, fullKey != 0, result, age});
    }
#ifdef TEST_NULL_AUDIO
    if (!video && result == 1 && rtlaTrackPublisher.load()) rtlaFeedPts.store(pts);
    if (!video && encodedImpulse) {
        if (result == 1) {
            const std::lock_guard<std::mutex> guard(rtlaProbeLock);
            encodedImpulse->pts = pts; encodedImpulse->admitted = now; rtlaImpulses.push_back(*encodedImpulse);
        }
        encodedImpulse.reset();
    }
#endif
    return result;
}
#endif
#ifdef TEST_NULL_AUDIO
extern "C" int __real_stream_publisher_video_rate(stream_publisher*, uint64_t, int, int, int);
extern "C" int __wrap_stream_publisher_video_rate(stream_publisher* p, uint64_t id, int automatic, int nominal, int minimum) {
    int target = __real_stream_publisher_video_rate(p, id, automatic, nominal, minimum);
    int forced = sourceRateTarget;
    return target > 0 && automatic && forced ? std::clamp(forced, minimum, nominal) : target;
}
#ifdef HAVE_FFMPEG
static std::atomic<unsigned> softwareOpens{0}, hardwareOpens{0};
// Сценарии обрыва уже начатой полосы требуют работающего кодера. Пока идёт проба,
// очередь вправе заменить первый кадр целиком, не отправив его начальную полосу.
struct UsbFirstFrameGate {
    QTemporaryFile marker;
    const unsigned before = softwareOpens.load();
    bool hold() { return marker.open() && qputenv("UTUN_TEST_USB_FIRST_FRAME_GATE", marker.fileName().toLocal8Bit()); }
    bool ready(unsigned count) const { return softwareOpens.load() >= before + 2 * count; } // Проба и рабочий контекст каждой полосы.
    ~UsbFirstFrameGate() { qunsetenv("UTUN_TEST_USB_FIRST_FRAME_GATE"); }
};
static std::atomic<bool> failHardware{false};
static std::atomic<unsigned> slowVideoEncodeMs{0};
static std::atomic<unsigned> cameraPaceReports{0}, cameraPaceWaits{0};
static void observeCameraPace(int, const char*, const char* message) {
    if (!std::strstr(message, "desktop video pipeline ")) return;
    if (!std::strstr(message, " pace=0/0/0 ")) ++cameraPaceWaits;
    ++cameraPaceReports;
}
extern "C" int __real_avcodec_send_frame(AVCodecContext*, const AVFrame*);
extern "C" int __wrap_avcodec_send_frame(AVCodecContext* ctx, const AVFrame* frame) {
    if (const auto delay = slowVideoEncodeMs.load(); delay && frame) std::this_thread::sleep_for(std::chrono::milliseconds(delay));
    return __real_avcodec_send_frame(ctx, frame);
}
static std::atomic<bool> requireGuiAtThreadExit{false};
static std::atomic<unsigned> threadExitArmed{0}, threadExitCompleted{0};
static pthread_key_t guiThreadExitKey;
static void guiThreadExit(void*) {
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    QMetaObject::invokeMethod(qApp, [] { threadExitCompleted++; }, Qt::BlockingQueuedConnection);
}
extern "C" int __real_avcodec_open2(AVCodecContext*, const AVCodec*, AVDictionary**);
extern "C" int __wrap_avcodec_open2(AVCodecContext* context, const AVCodec* codec, AVDictionary** options) {
    if (av_codec_is_encoder(codec)) {
        if (requireGuiAtThreadExit && QThread::currentThread() != qApp->thread()) {
            if (!pthread_getspecific(guiThreadExitKey)) {
                pthread_setspecific(guiThreadExitKey, &guiThreadExitKey); threadExitArmed++;
            }
        }
        QByteArray name(codec->name);
        bool hardware = name.endsWith("_nvenc") || name.endsWith("_qsv") || name.endsWith("_amf") || name.endsWith("_vaapi");
        if (hardware) {
            hardwareOpens++;
            if (context->bit_rate == 12200000 && qEnvironmentVariableIsSet("UTUN_TEST_REJECT_USB_BITRATE")) {
                // Пока открывается замена, старый комплект успевает выдать очередной KEY.
                QThread::msleep(1200);
                return AVERROR(ENODEV);
            }
            if (failHardware) {
                av_log(context, AV_LOG_ERROR, "Test driver failure for %s: required API 13.1, found 13.0\n", codec->name);
                return AVERROR(ENODEV);
            }
        }
        else {
            const int result = __real_avcodec_open2(context, codec, options);
            ++softwareOpens;
            return result;
        }
    }
    return __real_avcodec_open2(context, codec, options);
}
#endif
static std::atomic<int> encodedBitrate{0};
static thread_local opus_codec_encoder_t* configuredOpus = nullptr;
static thread_local int configuredBitrate = 0;
extern "C" int __real_opus_codec_encoder_bitrate_set(opus_codec_encoder_t*, int);
extern "C" int __wrap_opus_codec_encoder_bitrate_set(opus_codec_encoder_t* encoder, int bps) {
    const int result = __real_opus_codec_encoder_bitrate_set(encoder, bps);
    if (!result && trackStartup) {
        configuredOpus = encoder;
        configuredBitrate = bps;
    }
    return result;
}
extern "C" int __real_opus_codec_encode(opus_codec_encoder_t*, const int16_t*, int, uint8_t*, int);
extern "C" int __wrap_opus_codec_encode(opus_codec_encoder_t* encoder, const int16_t* pcm, int frames, uint8_t* data, int capacity) {
    audioEncodes++;
    const int result = failAudioEncoding.exchange(false) ? -1 : __real_opus_codec_encode(encoder, pcm, frames, data, capacity);
    if (result > 0 && trackStartup && encoder == configuredOpus) encodedBitrate = configuredBitrate;
    return result;
}
extern "C" ma_result __real_ma_context_init(const ma_backend*, ma_uint32, const ma_context_config*, ma_context*);
extern "C" ma_result __real_ma_device_init(ma_context*, const ma_device_config*, ma_device*);
extern "C" int __real_audio_linux_system_capture_available(const ma_context*);
extern "C" int __wrap_audio_linux_system_capture_available(const ma_context* context) {
    if (physicalAudio) return __real_audio_linux_system_capture_available(context);
    return context && context->backend == ma_backend_null;
}
extern "C" ma_result __wrap_ma_context_init(const ma_backend* backends, ma_uint32 count, const ma_context_config* config, ma_context* context) {
    if (physicalAudio) return __real_ma_context_init(backends, count, config, context);
    ma_backend backend = ma_backend_null; return __real_ma_context_init(&backend, 1, nullptr, context);
}
static void injectMicrophone(ma_device* device, void* out, const void*, ma_uint32 frames) {
    if (suppressMicrophone) return;
    static uint64_t position = 0;
    std::vector<int16_t> pcm(frames * device->capture.channels);
    const auto phase = rtlaProbePhase.load();
    const bool rtlaStereo = rtlaTrackPublisher && device->capture.channels == 2;
    std::optional<uint64_t> impulse;
    for (unsigned i = 0; i < frames; i++, position++) {
        pcm[i * device->capture.channels] = rtlaStereo ? 0 : (int16_t)(1200 * std::sin(2 * 3.141592653589793 * 440 * position / 48000));
        if (device->capture.channels == 2) {
            pcm[i * 2 + 1] = (int16_t)(3600 * std::sin(2 * 3.141592653589793 * 880 * position / 48000));
            if (phase && position % 3840 == 17) { pcm[i * 2 + 1] = -30000; impulse = position; }
        }
    }
    if (silentMicrophone) std::fill(pcm.begin(), pcm.end(), 0);
    if (impulse) {
        const std::lock_guard<std::mutex> guard(rtlaProbeLock);
        injectedImpulse = RtlaImpulse{phase, 0, *impulse, 0, rtlaProbeUs()};
    }
    captureCallback(device, out, pcm.data(), frames);
}
extern "C" ma_result __wrap_ma_device_init(ma_context* context, const ma_device_config* config, ma_device* device) {
    if (physicalAudio) return __real_ma_device_init(context, config, device);
    auto copy = *config;
    if (copy.deviceType == ma_device_type_capture && copy.capture.format == ma_format_s16) {
        captureOpens++;
        for (int i = 0; holdCaptureOpen && i < 2000; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        if (failCaptureOpen) return MA_NO_DEVICE;
        if (rtlaTrackPublisher && !copy.periodSizeInFrames) {
            copy.periodSizeInFrames = 480; copy.periodSizeInMilliseconds = 0;
        }
        captureCallback = copy.dataCallback; copy.dataCallback = injectMicrophone;
    }
    return __real_ma_device_init(context, &copy, device);
}
extern "C" void __real_ma_device_uninit(ma_device*);
extern "C" void __wrap_ma_device_uninit(ma_device* device) {
    if (device->type == ma_device_type_capture && slowCaptureClose) std::this_thread::sleep_for(std::chrono::milliseconds(700));
    __real_ma_device_uninit(device);
}
#endif

#ifdef HAVE_FFMPEG
static QStringList ffmpegDiagnosticMessages;
static void captureFfmpegDiagnostic(int, const char*, const char* message) {
    if (strstr(message, "UTUN_AMF_LOG_TEST") || strstr(message, "ffmpeg headers:"))
        ffmpegDiagnosticMessages.append(QString::fromUtf8(message));
}
#endif

static QStringList captureDiagnostics;
static void captureLifecycleLog(int, const char*, const char* message) {
    if (QThread::currentThread() == qApp->thread() && QByteArray(message).contains("capture "))
        captureDiagnostics.append(QString::fromUtf8(message));
}

/* Только native-capture тесты сопоставляют внешний snapshot с экранами своего Qt application. */
static QScreen* testScreen(const StreamVideoSource& source) {
    for (auto* screen : QGuiApplication::screens()) {
        int duplicate = 0;
        for (auto* other : QGuiApplication::screens()) {
            if (other == screen) break;
            if (other->name() == screen->name() && other->manufacturer() == screen->manufacturer()
                && other->model() == screen->model() && other->serialNumber() == screen->serialNumber()) ++duplicate;
        }
        const auto id = QJsonDocument(QJsonArray{screen->name(), screen->manufacturer(), screen->model(),
            screen->serialNumber(), duplicate}).toJson(QJsonDocument::Compact);
        if (id == source.id) return screen;
    }
    return nullptr;
}

class StreamPublishTest : public QObject {
    Q_OBJECT
    UASYNC* ua = nullptr;
    UTUN_INSTANCE* inst = nullptr;
    QTimer poll;
    QString channel;
    uint64_t group = 0;
    size_t allocations = 0;
    static QMenu* menu(QWidget& controls, const char* name) { return controls.findChild<QMenu*>(name); }
    static QVariant chosen(QMenu* menu) {
        auto* action = menu->findChild<QActionGroup*>()->checkedAction(); return action ? action->data() : QVariant();
    }
    static QList<QAction*> choices(QMenu* menu) {
        QList<QAction*> result;
        for (auto* action : menu->actions()) if (action->isCheckable()) result.append(action);
        return result;
    }
    static void choose(QMenu* menu, const QVariant& data) {
        for (auto* action : choices(menu)) if (action->data() == data) { action->trigger(); return; }
        QFAIL("Missing menu choice");
    }
    static QByteArray keyframe(int codec, int width = 160, int height = 90, uint64_t pts = 100000) {
#ifndef HAVE_FFMPEG
        Q_UNUSED(codec); Q_UNUSED(width); Q_UNUSED(height); Q_UNUSED(pts);
        return QByteArray(4, '\0') + "opaque access unit";
#else
        LiveVideoEncoder encoder; LiveVideoConfig config; config.width = width; config.height = height; config.codec = codec;
        if (!encoder.open(config)) return {};
        QImage image(width, height, QImage::Format_RGB32); image.fill(QColor(45, 130, 220));
        QList<LiveEncodedFrame> output;
        if (!encoder.encode(image, pts, true, output)) return {};
        // Обычный режим допускает задержку, например, на AMF. Для полос проверяем немедленный выход отдельно.
        if (output.isEmpty() && !encoder.encode({}, 0, false, output, true)) return {};
        if (output.isEmpty() || !output.front().key) return {};
        return output.front().data;
#endif
    }
    bool record(uint64_t id, StreamRecordKind kind, StreamRecord& out, int64_t position = 0) {
        QElapsedTimer elapsed; elapsed.start();
        while (elapsed.elapsed() < 2500) {
            if (gui_stream_pull(id, out, position, true, 60000000) && out.kind == kind) return true;
            QTest::qWait(1);
        }
        return false;
    }
    bool live(uint64_t id) {
        stream_publisher_status status;
        return gui_stream_publish_status(id, status) && status.state == STREAM_PUBLISHER_LIVE && status.epoch;
    }
    bool ended(uint64_t id) {
        stream_publisher_status status;
        return gui_stream_publish_status(id, status) && status.state == STREAM_PUBLISHER_ENDED;
    }
private slots:
    void statisticsButtonWindow() {
        StreamPublishEngine engine;
        StreamPublishWindow controls(&engine, QString(64, 'd'));
        auto* button = controls.findChild<QPushButton*>("streamStatistics");
        QVERIFY(button); QVERIFY(!button->isEnabled());
        stream_publisher_status status{}; status.epoch=42;
        emit engine.telemetryChanged(status);
        QVERIFY(button->isEnabled()); button->click();
        auto* window=controls.findChild<QWidget*>("streamStatisticsWindow");
        QVERIFY(window); QVERIFY(window->isVisible()); window->close();
        button->click(); QCOMPARE(controls.findChild<QWidget*>("streamStatisticsWindow"), window);
        QVERIFY(window->isVisible()); window->close();
    }
    void statisticsGraphs() {
        QCOMPARE(streamStatsRate(0), QStringLiteral("0"));
        QCOMPARE(streamStatsRate(999), QStringLiteral("999"));
        QCOMPARE(streamStatsRate(1500), QStringLiteral("1.5K"));
        QCOMPARE(streamStatsRate(999950), QStringLiteral("1M"));
        QCOMPARE(streamStatsRate(1200000), QStringLiteral("1.2M"));
        QCOMPARE(streamStatsRate(32000000), QStringLiteral("32M"));
        StreamStatsCanvas canvas(nullptr); canvas.resize(1140,600); canvas.now=310000;
        stream_stat_node node{}; node.node.ed[31]=42; node.count=90; canvas.selected=nodeKey(node.node);
        for(unsigned i=0;i<node.count;i++) {
            auto& s=node.samples[i];s.at_ms=40000+i*3000;s.sequence=i+1;s.generation=1;
            s.v[ST_LAG]=100+i*10;s.v[ST_DT]=s.v[ST_OBSERVED]=s.v[ST_AUDIO_OBSERVED]=3000;s.v[ST_PAUSE_MS]=(i%7)*400;
            s.v[ST_VIDEO_OUTPUT_LAG_MS]=s.v[ST_LAG]+180;s.v[ST_VIDEO_PAUSE_MAX_MS]=17+i*20;
            s.v[ST_PAUSE_MAX]=s.v[ST_PAUSE_MS];
            s.v[ST_NAT]=1+i/30;s.v[ST_CPU]=25000+i*100;
            s.v[ST_TX]=100000+i*1000;s.v[ST_RX]=200000+i*2000;s.v[ST_UASYNC]=1500+i*50;
        }
        canvas.nodes.push_back(node);QVERIFY(!canvas.grab().isNull());
        const QString screenshot=qEnvironmentVariable("UTUN_TEST_STREAM_STATS_SCREENSHOT");
        if (!screenshot.isEmpty()) QVERIFY(canvas.grab().save(screenshot));
        canvas.nodes[0].samples[node.count-1].v[ST_VIDEO_OUTPUT_LAG_MS]=UINT64_MAX;
        canvas.nodes[0].samples[node.count-1].v[ST_VIDEO_PAUSE_MAX_MS]=UINT64_MAX;
        canvas.nodes[0].samples[node.count-1].v[ST_AUDIO_OBSERVED]=0;
        canvas.nodes[0].samples[node.count-1].v[ST_PAUSE_MAX]=UINT64_MAX;
        QVERIFY(!canvas.grab().isNull());
        canvas.now+=STREAM_STATS_STALE_MS;QVERIFY(!canvas.grab().isNull());
        canvas.nodes.clear();QVERIFY(!canvas.grab().isNull());
        StreamStatsWindow window(channel, 1, nullptr);window.show();
        auto* table=window.findChild<QTableWidget*>("streamStatisticsNodes");QVERIFY(table);
        auto* details=window.findChild<QLabel*>("streamStatisticsDetails");QVERIFY(details);
        auto* summary=window.findChild<QLabel*>("streamStatisticsSummary");QVERIFY(summary);
        window.displaySnapshot({node},310000);
        QCOMPARE(table->item(0,5)->text(),QStringLiteral("1170"));
        QCOMPARE(table->item(0,6)->text(),QStringLiteral("1797"));
        QVERIFY(summary->text().contains(QStringLiteral("медиана 1170 / P95 1170 / max 1170")));
        table->selectRow(0);window.displaySnapshot({node},310000);
        QVERIFY(details->text().contains(QStringLiteral("До сборки, мс: 990")));
        node.samples[node.count-1].v[ST_VIDEO_OUTPUT_LAG_MS]=UINT64_MAX;
        node.samples[node.count-1].v[ST_VIDEO_PAUSE_MAX_MS]=UINT64_MAX;
        window.displaySnapshot({node},310000);
        QCOMPARE(table->item(0,5)->text(),QStringLiteral("нет данных"));
        QCOMPARE(table->item(0,6)->text(),QStringLiteral("нет данных"));
        window.close();
    }
    void sendBufferTimeDisplay() {
        StreamPublishEngine engine; StreamPublishWindow controls(&engine, channel);
        auto* value = controls.findChild<QLabel*>("streamBufferValue"); QVERIFY(value);
        QCOMPARE(value->text(), QStringLiteral("—"));
        stream_publisher_status status{}; status.buffer.count = status.buffer.total = 3;
        status.buffer.peers[0] = {.peer = 1, .worst_us = 140000, .best_us = 100000, .subflows = 2};
        status.buffer.peers[1] = {.peer = 2, .worst_us = 400000, .best_us = 300000, .subflows = 2};
        status.buffer.peers[2] = {.peer = 3, .worst_us = 12500000, .best_us = 11000000, .subflows = 2};
        emit engine.telemetryChanged(status); QCOMPARE(value->text(), QStringLiteral("13 s"));
        const QString screenshot = qEnvironmentVariable("UTUN_TEST_STREAM_BUFFER_SCREENSHOT");
        if (!screenshot.isEmpty()) { controls.show(); QVERIFY(controls.grab().save(screenshot)); }
        status.buffer.peers[2].worst_us = 9700000;
        emit engine.telemetryChanged(status); QCOMPARE(value->text(), value->locale().toString(9.7, 'f', 1) + " s");
        status.buffer.peers[2].worst_us = 400000;
        emit engine.telemetryChanged(status); QCOMPARE(value->text(), value->locale().toString(0.4, 'f', 1) + " s");
        status.buffer.peers[2].worst_us = 31200000;
        emit engine.telemetryChanged(status); QCOMPARE(value->text(), QStringLiteral("31 s"));
        status.buffer.peers[2].worst_us = UINT64_MAX;
        emit engine.telemetryChanged(status); QCOMPARE(value->text(), QStringLiteral("?"));
    }
    void initTestCase() {
        debug_config_init(); debug_set_level(DEBUG_LEVEL_WARN); debug_set_category_level(DEBUG_CATEGORY_STREAM, DEBUG_LEVEL_DEBUG);
        debug_set_category_level(DEBUG_CATEGORY_SYS, DEBUG_LEVEL_ERROR);
        debug_set_category_level(DEBUG_CATEGORY_VIDEO, DEBUG_LEVEL_DEBUG);
        if (qEnvironmentVariableIsSet("UTUN_TEST_DEBUG")) debug_set_category_level(DEBUG_CATEGORY_VIDEO, DEBUG_LEVEL_TRACE);
        if (qEnvironmentVariableIsSet("UTUN_TEST_SCREEN_CAPTURE")) {
            qunsetenv("WAYLAND_DISPLAY"); qputenv("XDG_SESSION_TYPE", "x11");
            QLoggingCategory::setFilterRules("qt.multimedia.*=true");
        }
        allocations = u_get_allocated_count(); ua = uasync_create(); QVERIFY(ua);
        inst = utun_instance_create_from_str(ua,
            "[global]\nauto_sockets=no\n[chatserver]\ngroup_autoconnect=0\nstorage_autoload=0\nmember_files_enabled=0\n");
        QVERIFY(inst); QCOMPARE(utun_core_start(inst), 0); QCOMPARE(chat_service_start(inst), 0);
        chat_core_create_channel_auto(inst, "Desktop publisher test"); sqlite3_stmt* statement = nullptr;
        QCOMPARE(sqlite3_prepare_v2(chat_core_get_db(inst), "SELECT channel_id FROM channels LIMIT 1", -1, &statement, nullptr), SQLITE_OK);
        QCOMPARE(sqlite3_step(statement), SQLITE_ROW); channel = QString::fromUtf8((const char*)sqlite3_column_text(statement, 0));
        group = topo_groups_channel_slot(inst->topo_groups, qPrintable(channel));
        sqlite3_finalize(statement); QVERIFY(group); QVERIFY(gui_stream_attach(inst)); uasync_mark_running(ua);
        connect(&poll, &QTimer::timeout, this, [this] { uasync_poll(ua, 0); }); poll.start(1);
    }
#ifndef HAVE_STREAM_CAPTURE
    void captureUnavailableRefusesPublication() {
        StreamPublishEngine engine;
        if (StreamPublishEngine::supported()) QTRY_VERIFY_WITH_TIMEOUT(!engine.sources().isEmpty(), 5000);
        QVERIFY(!StreamPublishEngine::supported()); QVERIFY(engine.sources().isEmpty());
        QVERIFY(engine.codecs().isEmpty()); QVERIFY(!engine.previewFrame().isValid());
        StreamPublishWindow window(&engine, channel); window.show();
        auto* source = menu(window, "streamVideoSource");
        QVERIFY(source); QCOMPARE(choices(source).size(), 0);
        QPushButton* start = nullptr;
        for (auto* button : window.findChildren<QPushButton*>())
            if (button->text() == QCoreApplication::translate("ChatGui", "Start stream")) start = button;
        QVERIFY(start); QVERIFY(!start->isEnabled());
        QSignalSpy errors(&engine, &StreamPublishEngine::errorOccurred);
        QSignalSpy states(&engine, &StreamPublishEngine::stateChanged);
        QTest::mouseClick(start, Qt::LeftButton); QCOMPARE(errors.count(), 0);
        QVERIFY(!engine.start(channel, StreamPublishConfig{}));
        QCOMPARE(errors.count(), 1); QVERIFY(!errors.front().front().toString().isEmpty());
        QTest::qWait(120); QVERIFY(!engine.active()); QVERIFY(!engine.running()); QCOMPARE(engine.group(), QString());
        QCOMPARE(states.count(), 0); QCOMPARE(engine.videoBitrate(), uint64_t(0)); QCOMPARE(engine.videoMaxQp(), -1);
        AudioCaptureLease microphone; QVERIFY(microphone.acquire()); microphone.release();
        engine.stop(); engine.stop(); QVERIFY(!engine.active());
        DEBUG_INFO(DEBUG_CATEGORY_STREAM, "disabled capture verified: UI start disabled, API refused, actor and microphone unowned");
    }
#endif
    void amfDriverDiagnosticsRespectCategoryFilter() {
#ifdef HAVE_FFMPEG
        video_ffmpeg_init();
        auto previousDebug = g_debug_config.category_levels[DEBUG_CATEGORY_DEBUG];
        auto previousVideo = g_debug_config.category_levels[DEBUG_CATEGORY_VIDEO];
        AVCodecContext* context = avcodec_alloc_context3(nullptr); QVERIFY(context);
        auto cleanup = qScopeGuard([&] {
            context->codec = nullptr; avcodec_free_context(&context); debug_set_log_hook(nullptr);
            debug_set_category_level(DEBUG_CATEGORY_DEBUG, previousDebug);
            debug_set_category_level(DEBUG_CATEGORY_VIDEO, previousVideo); ffmpegDiagnosticMessages.clear();
        });
        AVCodec codec{}; codec.name = "hevc_amf"; context->codec = &codec;
        debug_set_log_hook(captureFfmpegDiagnostic);
        debug_set_category_level(DEBUG_CATEGORY_DEBUG, DEBUG_LEVEL_TRACE);
        debug_set_category_level(DEBUG_CATEGORY_VIDEO, DEBUG_LEVEL_WARN);
        av_log(context, AV_LOG_DEBUG, "UTUN_AMF_LOG_TEST unrelated debug category\n");
        QCOMPARE(ffmpegDiagnosticMessages.size(), 0);
        debug_set_category_level(DEBUG_CATEGORY_VIDEO, DEBUG_LEVEL_TRACE);
        av_log(context, AV_LOG_DEBUG, "UTUN_AMF_LOG_TEST driver value=%d\n", 17);
        QCOMPARE(ffmpegDiagnosticMessages.size(), 1);
        QVERIFY(ffmpegDiagnosticMessages.front().contains("encoder=hevc_amf: UTUN_AMF_LOG_TEST driver value=17"));
        av_log(context, AV_LOG_DEBUG, "UTUN_AMF_LOG_TEST Debug: AMFEncoderUVEHEVCImpl::QueryOutput()\n");
        av_log(context, AV_LOG_DEBUG, "UTUN_AMF_LOG_TEST Trace: SubmitToEncoder() End: frame pts=17\n");
        QCOMPARE(ffmpegDiagnosticMessages.size(), 1);
        codec.name = "libx264";
        av_log(context, AV_LOG_DEBUG, "UTUN_AMF_LOG_TEST unrelated encoder\n");
        av_log(nullptr, AV_LOG_DEBUG, "UTUN_AMF_LOG_TEST unrelated context\n");
        QCOMPARE(ffmpegDiagnosticMessages.size(), 1);
        codec.name = "hevc_amf"; debug_set_category_level(DEBUG_CATEGORY_VIDEO, DEBUG_LEVEL_INFO);
        av_log(context, AV_LOG_DEBUG, "UTUN_AMF_LOG_TEST driver disabled\n");
        QCOMPARE(ffmpegDiagnosticMessages.size(), 1);
        av_log(nullptr, AV_LOG_ERROR, "UTUN_AMF_LOG_TEST normal error\n");
        QCOMPARE(ffmpegDiagnosticMessages.size(), 2);
        QVERIFY(ffmpegDiagnosticMessages.back().contains("normal error"));
        debug_set_category_level(DEBUG_CATEGORY_VIDEO, DEBUG_LEVEL_TRACE);
        av_log(context, AV_LOG_DEBUG, "UTUN_AMF_LOG_TEST Warning: AMFEncoderUVEHEVCImpl::QueryOutput() failed\n");
        QCOMPARE(ffmpegDiagnosticMessages.size(), 3);
        QVERIFY(ffmpegDiagnosticMessages.back().contains("Warning:"));
        av_log_set_callback(av_log_default_callback); video_ffmpeg_init();
        av_log(context, AV_LOG_DEBUG, "UTUN_AMF_LOG_TEST callback restored\n");
        QCOMPARE(ffmpegDiagnosticMessages.size(), 4);
        QVERIFY(ffmpegDiagnosticMessages.back().contains("callback restored"));
#else
        QSKIP("FFmpeg unavailable");
#endif
    }
    void etcpRsSettings() {
        StreamPublishEngine engine;
        StreamPublishWindow controls(&engine, channel);
        auto* maxK = menu(controls, "streamRsMaxK"); QVERIFY(maxK);
        auto* parity = menu(controls, "streamRsParity8"); QVERIFY(parity);
        QCOMPARE(chosen(maxK).toInt(), 64); QCOMPARE(chosen(parity).toInt(), 3);
        QCOMPARE(choices(maxK).size(), 3); QCOMPARE(choices(parity).size(), 4);
        const QStringList parityLabels{
            QLocale().toString(25) + QLatin1Char('%'), QLocale().toString(37.5, 'f', 1) + QLatin1Char('%'),
            QLocale().toString(50) + QLatin1Char('%'), QLocale().toString(62.5, 'f', 1) + QLatin1Char('%')
        };
        for (int i = 0; i < parityLabels.size(); ++i) QCOMPARE(choices(parity)[i]->text(), parityLabels[i]);
        QVERIFY(parity->title().endsWith(parityLabels[1]));
        QSignalSpy changes(&controls, &StreamPublishWindow::settingsChanged);
        choose(maxK, 128); choose(parity, 5);
        QVERIFY(!changes.isEmpty());
        const auto saved = changes.last().front().toString();
        StreamPublishWindow reopened(&engine, channel, nullptr, saved);
        QCOMPARE(chosen(menu(reopened, "streamRsMaxK")).toInt(), 128);
        QCOMPARE(chosen(menu(reopened, "streamRsParity8")).toInt(), 5);
        QVERIFY(menu(reopened, "streamRsParity8")->title().endsWith(parityLabels.back()));
    }
    void latencyMenuAndSavedChoices() {
        qputenv("UTUN_STREAM_CAPTURE_FIXTURE", "camera");
        auto restore = qScopeGuard([] { qunsetenv("UTUN_STREAM_CAPTURE_FIXTURE"); });
        StreamPublishEngine engine;
        if (StreamPublishEngine::supported()) QTRY_VERIFY(!engine.sources().isEmpty());
        for (int saved : {0, 1, 2, 3, 4}) {
            StreamPublishWindow window(&engine, channel, nullptr, QStringLiteral("{\"stripes\":%1}").arg(saved));
            auto* latency = menu(window, "streamPublishLatency");
            QVERIFY(latency);
            QList<int> options;
            for (auto* action : choices(latency)) options.append(action->data().toInt());
            QCOMPARE(options, QList<int>({0, 1, 4}));
            QCOMPARE(chosen(latency).toInt(), saved == 2 || saved == 3 ? 1 : saved);
        }
    }

    void captureSettingsSurviveReopening() {
        QString saved;
        QSize selectedSize;
        {
            StreamPublishEngine engine;
            if (StreamPublishEngine::supported()) QTRY_VERIFY_WITH_TIMEOUT(!engine.sources().isEmpty(), 5000);
            StreamPublishWindow controls(&engine, channel);
            connect(&controls, &StreamPublishWindow::settingsChanged, this, [&saved](const QString& value) { saved = value; });
            auto* codec = menu(controls, "streamVideoCodec");
            if (StreamPublishEngine::supported()) QTRY_VERIFY_WITH_TIMEOUT(!choices(codec).isEmpty(), 15000);
            auto sources = engine.sources();
            int screen = -1;
            for (int i = 0; i < sources.size(); i++) if (sources[i].kind == StreamVideoSource::Screen && !sources[i].size.isEmpty()) { screen = i; break; }
            if (screen < 0) QSKIP("No enumerated screen for capture settings");
            choose(menu(controls, "streamVideoSource"), screen);
            auto* cursor = controls.findChild<QCheckBox*>("streamShowCursor"); QVERIFY(cursor); QVERIFY(cursor->isChecked());
            cursor->setChecked(false);
            QSize maximum = stream_video_screen_size(sources[screen].size);
            auto* resolution = menu(controls, "streamVideoResolution");
            QCOMPARE(chosen(resolution).toSize(), maximum); QCOMPARE(chosen(menu(controls, "streamVideoFps")).toInt(), 30);
            QVERIFY(choices(resolution).size() >= 2);
            choices(resolution).last()->trigger(); // Меньший размер сохраняется при повторном открытии.
            selectedSize = chosen(resolution).toSize(); choose(menu(controls, "streamVideoFps"), 60);
            choose(menu(controls, "streamVideoBitrate"), 4000000);
            choose(menu(controls, "streamMaxQp"), 23);
            controls.findChild<QCheckBox*>("streamAdaptiveQp")->setChecked(true);
            choose(menu(controls, "streamVideoRotation"), 270);
            choose(menu(controls, "streamAudioSource"), QVariant());
            if (choices(codec).size() > 1) choices(codec).last()->trigger();
            auto* latency = menu(controls, "streamPublishLatency");
            QCOMPARE(chosen(latency).toInt(), 0);
            choose(latency, 4);
            QVERIFY(!saved.isEmpty());
        }
        const auto stored = QJsonDocument::fromJson(saved.toUtf8()).object();
        QCOMPARE(stored.value("width").toInt(), selectedSize.width()); QCOMPARE(stored.value("fps").toInt(), 60);
        QVERIFY(!stored.value("native_size").toBool());
        QCOMPARE(stored.value("bitrate").toInt(), 4000000); QCOMPARE(stored.value("rotation").toInt(), 270);
        QVERIFY(!stored.value("audio").toBool());
        QVERIFY(!stored.value("show_cursor").toBool(true));
        QCOMPARE(stored.value("max_qp").toInt(), 23); QVERIFY(stored.value("adaptive_qp").toBool());
        StreamPublishEngine reopenedEngine;
        StreamPublishWindow reopened(&reopenedEngine, channel, nullptr, saved);
        QSignalSpy changes(&reopened, &StreamPublishWindow::settingsChanged);
        if (StreamPublishEngine::supported()) QTRY_VERIFY_WITH_TIMEOUT(!reopenedEngine.codecs().isEmpty(), 15000);
        // Каталог устройств и список кодеков приходят независимо.
        QTRY_COMPARE(chosen(menu(reopened, "streamVideoResolution")).toSize(), selectedSize);
        QCOMPARE(chosen(menu(reopened, "streamVideoFps")).toInt(), 60);
        QCOMPARE(stored.value("stripes").toInt(), 4);
        QCOMPARE(chosen(menu(reopened, "streamPublishLatency")).toInt(), 4);
        QCOMPARE(menu(reopened, "streamVideoCodec")->menuAction()->isEnabled(), !StreamPublishEngine::stripedCodecs().isEmpty());
        QCOMPARE(chosen(menu(reopened, "streamVideoBitrate")).toInt(), 4000000);
        QCOMPARE(chosen(menu(reopened, "streamMaxQp")).toInt(), 23);
        QVERIFY(reopened.findChild<QCheckBox*>("streamAdaptiveQp")->isChecked());
        if (StreamPublishEngine::stripedCodecs().contains(STREAM_MEDIA_H264))
            QTRY_COMPARE(chosen(menu(reopened, "streamVideoCodec")).toInt(), STREAM_MEDIA_H264);
        QCOMPARE(chosen(menu(reopened, "streamVideoRotation")).toInt(), 270);
        QVERIFY(!chosen(menu(reopened, "streamAudioSource")).isValid());
        QVERIFY(!reopened.findChild<QCheckBox*>("streamShowCursor")->isChecked());
        QVERIFY(changes.isEmpty()); // Асинхронный список кодеков не перезаписывает сохранённый выбор.
        choose(menu(reopened, "streamVideoBitrate"), 0);
        QCOMPARE(changes.size(), 1);
        auto automatic = changes.takeFirst().front().toString();
        QCOMPARE(QJsonDocument::fromJson(automatic.toUtf8()).object().value("bitrate").toInt(-1), 0);
        StreamPublishWindow restoredAuto(&reopenedEngine, channel, nullptr, automatic);
        QCOMPARE(chosen(menu(restoredAuto, "streamVideoBitrate")).toInt(), 0);
    }
    void qpAdaptationFollowsBitrateWithoutSpikes() {
        StreamQpControl qp; qp.reset(28, 1000000, true, 0);
        QCOMPARE(qp.update(1000000, 1000000), 28); // До двух секунд одиночный KEY не меняет потолок.
        QCOMPARE(qp.update(0, 2000000), 29);
        QCOMPARE(qp.update(1000000, 4000000), 30); // Не более одного пункта за интервал.
        for (int64_t now = 6000000; now <= 12000000; now += 2000000) qp.update(250000, now);
        QCOMPARE(qp.limit(), 30); // Запаздывание среднего не повышает QP, когда фактический битрейт уже в норме.
        for (int64_t now = 14000000; now <= 30000000; now += 2000000) qp.update(10000, now);
        QCOMPARE(qp.limit(), 28); // Возвращаем выбранный потолок, не снижаем его дальше.
        qp.reset(28, 1000000, false, 0); QCOMPARE(qp.update(10000000, 2000000), 28);
        qp.reset(50, 1000000, true, 0);
        QCOMPARE(qp.update(1000000, 2000000), 51); QCOMPARE(qp.update(1000000, 4000000), 51);
        qp.reset(24, 4000000, true, 10000000);
        QCOMPARE(qp.update(1000, 11000000), 24); QCOMPARE(qp.bitrate(), uint64_t(0));
    }
    void maximumQpConstrainsEncodedHevc() {
#ifdef HAVE_FFMPEG
        auto previousVideo = g_debug_config.category_levels[DEBUG_CATEGORY_VIDEO];
        auto cleanup = qScopeGuard([&] {
            debug_set_log_hook(nullptr); debug_set_category_level(DEBUG_CATEGORY_VIDEO, previousVideo);
            ffmpegDiagnosticMessages.clear();
        });
        debug_set_log_hook(captureFfmpegDiagnostic); debug_set_category_level(DEBUG_CATEGORY_VIDEO, DEBUG_LEVEL_TRACE);
        QImage image(320, 192, QImage::Format_RGB32);
        uint32_t random = 1;
        for (int y = 0; y < image.height(); ++y) {
            auto* row = reinterpret_cast<uint32_t*>(image.scanLine(y));
            for (int x = 0; x < image.width(); ++x) { random = random * 1664525 + 1013904223; row[x] = 0xff000000 | (random & 0xffffff); }
        }
        int previousQp = -1, previousBytes = 0;
        for (int ceiling : {18, 35}) {
            LiveVideoConfig config; config.codec = STREAM_MEDIA_H265; config.width = 320; config.height = 192;
            config.bitrate = 64000; config.maxQp = ceiling;
            LiveVideoEncoder encoder;
            QVERIFY2(encoder.open(config, LiveVideoEncoder::Backend::SoftwareOnly), qPrintable(encoder.error()));
            ffmpegDiagnosticMessages.clear(); QList<LiveEncodedFrame> output;
            QVERIFY(encoder.encode(image, 100000, true, output)); QCOMPARE(output.size(), 1); QVERIFY(output.front().key);
            int initial = 0, actual = -1;
            for (const auto& line : ffmpegDiagnosticMessages) {
                if (line.contains("init_qp_minus26")) initial = line.section('=', -1).trimmed().toInt();
                if (line.contains("slice_qp_delta")) actual = 26 + initial + line.section('=', -1).trimmed().toInt();
            }
            QVERIFY(actual >= 0); QVERIFY2(actual <= ceiling, qPrintable(QStringLiteral("QP %1 > %2").arg(actual).arg(ceiling)));
            if (previousQp >= 0) { QVERIFY(actual > previousQp); QVERIFY(output.front().data.size() < previousBytes); }
            previousQp = actual; previousBytes = output.front().data.size();
        }
#else
        QSKIP("FFmpeg unavailable");
#endif
    }
    void proportionalScreenModes_data() {
        QTest::addColumn<QSize>("source"); QTest::addColumn<QSize>("maximum"); QTest::addColumn<QSize>("reduced");
        QTest::newRow("full-hd") << QSize(1920, 1080) << QSize(1920, 1080) << QSize(1280, 720);
        QTest::newRow("16-10") << QSize(1920, 1200) << QSize(1920, 1200) << QSize(1152, 720);
        QTest::newRow("ultrawide") << QSize(3440, 1440) << QSize(3440, 1440) << QSize(1720, 720);
        QTest::newRow("limited") << QSize(5120, 1440) << QSize(4096, 1152) << QSize(2560, 720);
        QTest::newRow("retina") << QSize(5120, 2880) << QSize(4096, 2304) << QSize(1280, 720);
        QTest::newRow("portrait") << QSize(1440, 5120) << QSize(1152, 4096) << QSize(720, 2560);
        QTest::newRow("odd") << QSize(1365, 767) << QSize(1364, 766) << QSize(1280, 720);
    }
    void proportionalScreenModes() {
        QFETCH(QSize, source); QFETCH(QSize, maximum); QFETCH(QSize, reduced);
        auto modes = stream_video_screen_modes(source); QVERIFY(!modes.isEmpty()); QCOMPARE(modes.front().size, maximum);
        QVERIFY(modes.contains({reduced, 30}));
        QList<StreamVideoMode> seen;
        for (const auto& mode : modes) {
            QVERIFY(mode.size.width() <= 4096 && mode.size.height() <= 4096);
            QVERIFY(mode.size.width() <= source.width() && mode.size.height() <= source.height());
            QVERIFY(!(mode.size.width() % 2) && !(mode.size.height() % 2));
            double scale = std::min(double(mode.size.width()) / source.width(), double(mode.size.height()) / source.height());
            QVERIFY(std::abs(mode.size.width() - source.width() * scale) < 8);
            QVERIFY(std::abs(mode.size.height() - source.height() * scale) < 8);
            QVERIFY(!seen.contains(mode)); seen.append(mode);
        }
        int selected = stream_video_select_mode(modes, {reduced, 60}, true);
        QCOMPARE(modes[selected].size, maximum); QCOMPARE(modes[selected].fps, 60);
        selected = stream_video_select_mode(modes, {reduced, 60}, false);
        QCOMPARE(modes[selected].size, reduced); QCOMPARE(modes[selected].fps, 60);
    }
    void cameraAdvertisedModes() {
        QList<StreamVideoMode> modes;
        stream_video_add_camera_modes(modes, {1920, 1080}, 29.97, 29.97);
        QCOMPARE(modes.size(), 4); QVERIFY(modes.contains({{1920, 1080}, 30}));
        stream_video_add_camera_modes(modes, {1920, 1080}, 29.97, 29.97); QCOMPARE(modes.size(), 4);
        stream_video_add_camera_modes(modes, {1280, 720}, 15, 60);
        QVERIFY(modes.contains({{1280, 720}, 15})); QVERIFY(modes.contains({{1280, 720}, 60}));
        QVERIFY(!modes.contains({{1920, 1080}, 60})); QVERIFY(modes.contains({{1920, 1080}, 15}));
        stream_video_add_camera_modes(modes, {640, 480}, 7, 7); QVERIFY(modes.contains({{640, 480}, 7}));
        int count = modes.size();
        stream_video_add_camera_modes(modes, {5120, 2880}, 30, 30);
        stream_video_add_camera_modes(modes, {1281, 720}, 30, 30);
        stream_video_add_camera_modes(modes, {1280, 720}, 60, 30);
        QCOMPARE(modes.size(), count);
        stream_video_add_camera_modes(modes, {1280, 720}, 100, 100);
        QVERIFY(modes.contains({{1280, 720}, 60}));
        stream_video_add_camera_modes(modes, {1920, 1080}, 50, 50);
        QVERIFY(modes.contains({{1920, 1080}, 30})); QVERIFY(modes.contains({{1920, 1080}, 50}));
        QVERIFY(!modes.contains({{1920, 1080}, 60}));
        stream_video_add_camera_modes(modes, {640, 360}, 330, 330);
        QVERIFY(modes.contains({{640, 360}, 60})); QVERIFY(modes.contains({{640, 360}, 30}));
        QVERIFY(!stream_video_camera_supports({640, 480}, 30, 30, {{1280, 720}, 30}));
    }
    void highCameraAdvertisedModes() {
        QList<StreamVideoMode> modes;
        const QSize small(640, 360), large(1920, 1080), medium(1280, 720);
        stream_video_add_camera_modes(modes, large, 30, 60, VideoCaptureRate::High);
        stream_video_add_camera_modes(modes, medium, 119.88, 119.88, VideoCaptureRate::High);
        stream_video_add_camera_modes(modes, small, 90, 479.52, VideoCaptureRate::High);
        QVERIFY(modes.contains({medium, 120})); QVERIFY(!modes.contains({medium, 144}));
        QVERIFY(!modes.contains({medium, 30}));
        const auto choices = stream_video_publish_modes(modes);
        for (int fps : VideoCaptureRate::StreamModes) {
            QVERIFY(choices.contains({medium, fps}));
            QCOMPARE(stream_video_camera_input(modes, medium, fps), 120);
        }
        QCOMPARE(stream_video_camera_input(modes, large, 24), 60);
        QCOMPARE(stream_video_camera_input(modes, large, 50), 60);
        stream_video_add_camera_modes(modes, large, 29.97, 29.97, VideoCaptureRate::High);
        QCOMPARE(stream_video_camera_input(modes, large, 24), 30);
        QCOMPARE(stream_video_camera_input(modes, large, 30), 30);
        QCOMPARE(stream_video_camera_input(modes, small, 50), 90);
        QCOMPARE(stream_video_camera_input(modes, medium, 100), 0);
        const QList<StreamVideoMode> fixed{{large, 100}, {large, 60}, {large, 30}, {medium, 37}};
        QCOMPARE(stream_video_camera_input(fixed, large, 50), 60);
        QCOMPARE(stream_video_camera_input(fixed, large, 25), 30);
        QCOMPARE(stream_video_camera_input(fixed, medium, 24), 37);
        QVERIFY(!stream_video_publish_modes(fixed).contains({medium, 50}));
        QVERIFY(modes.contains({small, 90})); QVERIFY(modes.contains({small, 480}));
        QVERIFY(!modes.contains({large, 75}));
        QVERIFY(!stream_video_camera_supports(small, 90, 500, {small, 481}, VideoCaptureRate::High));
        QVERIFY(!stream_video_camera_supports(small, 90, 480, {small, 480}));
    }
    void missingCameraHasContext_data() {
        QTest::addColumn<QString>("language");
        QTest::newRow("English") << QString("en"); QTest::newRow("Russian") << QString("ru");
    }
    void missingCameraHasContext() {
#ifdef HAVE_STREAM_CAPTURE
        QFETCH(QString, language);
        QTranslator translator;
        QVERIFY(translator.load(QCoreApplication::applicationDirPath() + "/translations/chatgui_" + language + ".qm"));
        QVERIFY(qApp->installTranslator(&translator));
        auto restore = qScopeGuard([&] { qApp->removeTranslator(&translator); });
        StreamPublishEngine engine;
        if (StreamPublishEngine::supported()) QTRY_VERIFY_WITH_TIMEOUT(!engine.sources().isEmpty(), 5000);
        if (!engine.codecs().contains(1)) QSKIP("H.264 encoder unavailable");
        StreamPublishConfig config; config.audioInput = StreamAudioInput::None;
        config.source.kind = StreamVideoSource::Camera; config.source.id = "utun-missing-camera";
        config.video.codec = 1; config.video.width = 640; config.video.height = 480;
        QSignalSpy errors(&engine, &StreamPublishEngine::errorOccurred);
        QVERIFY(engine.start(channel, config)); // Запуск принят; отсутствие камеры сообщает изолированный worker.
        QTRY_COMPARE_WITH_TIMEOUT(errors.size(), 1, 3000);
        const QString message = errors.front().front().toString();
        const QString expected = QCoreApplication::translate("ChatGui", "Camera connection error: %1");
        if (language == "ru") QCOMPARE(expected, QStringLiteral("Ошибка подключения к камере: %1"));
        QVERIFY(message.startsWith(expected.left(expected.indexOf("%1"))));
        QVERIFY(message.contains(QStringLiteral("Camera is unavailable")));
        QTRY_VERIFY_WITH_TIMEOUT(!engine.active(), 3000);
        DEBUG_INFO(DEBUG_CATEGORY_STREAM, "missing camera has readable context: %s", qUtf8Printable(message));
#else
        QSKIP("Qt camera capture unavailable");
#endif
    }
    void screenSelectionAndRefresh() {
        StreamPublishEngine engine;
        if (StreamPublishEngine::supported()) QTRY_VERIFY_WITH_TIMEOUT(!engine.sources().isEmpty(), 5000);
        StreamPublishWindow controls(&engine, channel);
        auto* sourceBox = menu(controls, "streamVideoSource");
        auto* resolution = menu(controls, "streamVideoResolution");
        auto sources = engine.sources();
        QSignalSpy changes(&controls, &StreamPublishWindow::settingsChanged);
        QList<QByteArray> screenIds;
        unsigned screens = 0;
        for (int i = 0; i < sources.size(); i++) {
            if (sources[i].kind != StreamVideoSource::Screen || sources[i].size.isEmpty()) continue;
            QVERIFY(!screenIds.contains(sources[i].id)); screenIds.append(sources[i].id);
            screens++; changes.clear(); choose(sourceBox, i);
            QSize size = stream_video_screen_size(sources[i].size);
            QCOMPARE(chosen(resolution).toSize(), size); QCOMPARE(changes.size(), 1);
            QVERIFY(sourceBox->findChild<QActionGroup*>()->checkedAction()->text().contains(sources[i].name));
            choices(resolution).last()->trigger(); QSize selectedSize = chosen(resolution).toSize(); changes.clear();
            emit engine.sourcesChanged(); QCOMPARE(chosen(resolution).toSize(), selectedSize); QVERIFY(changes.isEmpty());
        }
        if (!screens) QSKIP("No enumerated screens");
    }
    void framelessPreviewWindow() {
        StreamPublishEngine engine;
        StreamPublishWindow window(&engine, channel); window.show();
        QVERIFY(window.windowFlags().testFlag(Qt::FramelessWindowHint));
        auto* close = window.findChild<QToolButton*>(QStringLiteral("streamPreviewClose")); QVERIFY(close && close->isVisible());
        auto* title = window.findChild<QLabel*>(QStringLiteral("streamPreviewTitle")); QVERIFY(title);
        auto* source = window.findChild<QLabel*>(QStringLiteral("streamPreviewSource")); QVERIFY(source);
        auto* live = window.findChild<QLabel*>(QStringLiteral("streamPreviewLive")); QVERIFY(live);
        auto* frame = window.findChild<QWidget*>(QStringLiteral("streamPreviewFrame")); QVERIFY(frame);
#ifdef HAVE_STREAM_CAPTURE
        auto* mirror = window.findChild<QCheckBox*>(QStringLiteral("streamPreviewMirror")); QVERIFY(mirror && mirror->isVisible());
        auto* preview = window.findChild<VideoRenderWidget*>(QStringLiteral("streamCameraPreview")); QVERIFY(preview);
        QSignalSpy config(&engine, &StreamPublishEngine::configurationChanged);
        QVERIFY(!mirror->isChecked() && !preview->mirrored());
        mirror->click(); QVERIFY(preview->mirrored()); QVERIFY(config.isEmpty());
        mirror->click(); QVERIFY(!preview->mirrored());
#endif
        auto* disabled = window.findChild<QPushButton*>(QStringLiteral("streamStatistics")); QVERIFY(disabled && !disabled->isEnabled());
        QCOMPARE(source->text(), source->toolTip());
        QVERIFY(title->geometry().right() < source->geometry().left());
        QVERIFY(std::abs(title->geometry().center().y() - source->geometry().center().y()) <= 1);
        const int lineHeight = source->height();
        const QString longName = QStringLiteral("USB camera with a long model name ").repeated(24).trimmed();
        source->setText(longName); window.layout()->activate();
        QCOMPARE(source->height(), lineHeight);
        QVERIFY(source->width() < source->fontMetrics().horizontalAdvance(longName));
        QVERIFY(live->geometry().left() - source->geometry().right() >= 48);
        if (QGuiApplication::platformName() == QStringLiteral("offscreen")) {
            const QPoint gap(live->geometry().left() - 24, title->geometry().center().y()), delta(40, 35);
            QVERIFY(!window.childAt(gap));
            const auto before = window.pos();
            dragFramelessFixture(window, frame->geometry().center(), delta); QCOMPARE(window.pos(), before);
            dragFramelessFixture(window, disabled->geometry().center(), delta); QCOMPARE(window.pos(), before);
            dragFramelessFixture(window, gap, delta); QCOMPARE(window.pos(), before + delta);
        }
        QSignalSpy closed(&window, &StreamPublishWindow::closed);
        close->click(); QCOMPARE(closed.size(), 1); QVERIFY(!window.isVisible());
    }

    void compactControlMenus() {
        StreamPublishEngine engine;
        if (StreamPublishEngine::supported()) QTRY_VERIFY_WITH_TIMEOUT(!engine.sources().isEmpty(), 5000);
        StreamPublishWindow controls(&engine, channel); controls.show();
        const auto initialSize = controls.size();
        controls.resize(controls.minimumSize()); QTest::qWait(20);
        auto* bar = controls.findChild<QMenuBar*>("streamControls"); QVERIFY(bar);
        auto* start = controls.findChild<QPushButton*>("streamStart"); QVERIFY(start);
        auto* sound = controls.findChild<QToolButton*>("streamSound"); QVERIFY(sound);
        auto* buffer = controls.findChild<QWidget*>("streamBufferIndicator"); QVERIFY(buffer);
        auto* signal = controls.findChild<QWidget*>("streamPublishSignal"); QVERIFY(signal);
        auto* previewFrame = controls.findChild<QWidget*>("streamPreviewFrame"); QVERIFY(previewFrame);
        auto* meter = controls.findChild<QWidget*>("streamAudioLevel"); QVERIFY(meter);
        const QString screenshot = qEnvironmentVariable("UTUN_TEST_STREAM_CONTROLS_SCREENSHOT");
        for (const auto& theme : {QStringLiteral("light"), QStringLiteral("dark")}) {
            const auto palette = guiThemePalette(theme); controls.setPalette(palette);
            const auto card = signal->grab();
            QCOMPARE(card.toImage().pixelColor(QPoint(signal->width() / 2, 4) * card.devicePixelRatio()), palette.button().color());
        }
        if (!screenshot.isEmpty()) {
            controls.resize(initialSize); QCoreApplication::processEvents();
            QVERIFY(controls.grab().save(screenshot));
            controls.resize(controls.minimumSize()); QCoreApplication::processEvents();
        }
        QRect previous;
        for (auto* action : bar->actions()) {
            const QRect button = bar->actionGeometry(action); QCOMPARE(button.size(), QSize(48, 48));
            if (!previous.isNull()) QCOMPARE(button.left() - previous.right() - 1, 4);
            previous = button;
        }
        auto* sourceAction = menu(controls, "streamVideoSource")->menuAction();
        const QIcon sourceIcon = sourceAction->icon();
        QPixmap marker(80, 72); marker.fill(Qt::magenta); sourceAction->setIcon(QIcon(marker));
        const QImage rendered = bar->grab().toImage(); QRect iconBounds;
        for (int y = 0; y < rendered.height(); y++) for (int x = 0; x < rendered.width(); x++) {
            QColor color = rendered.pixelColor(x, y);
            if (color.red() > 240 && color.blue() > 240 && color.green() < 15) iconBounds |= QRect(x, y, 1, 1);
        }
        sourceAction->setIcon(sourceIcon);
        DEBUG_DEBUG(DEBUG_CATEGORY_STREAM, "desktop stream rendered icon=%dx%d sound_icon=%dx%d scale=%.2f",
            iconBounds.width(), iconBounds.height(), sound->iconSize().width(), sound->iconSize().height(), rendered.devicePixelRatio());
        QCOMPARE(iconBounds.size(), QSize(40, 36) * rendered.devicePixelRatio());
        QCOMPARE(sound->iconSize(), QSize(40, 36));
        QCOMPARE(buffer->height(), 48);
        QVERIFY(buffer->width() >= buffer->minimumWidth() && buffer->width() <= buffer->maximumWidth());
        QCOMPARE(buffer->parentWidget(), signal); QCOMPARE(meter->parentWidget(), signal);
        QCOMPARE(buffer->geometry().center().y(), meter->geometry().center().y());
        const auto* band = controls.findChild<QWidget*>("streamAecBandIndicator"); QVERIFY(band && band->parentWidget() == signal);
        const auto* graph = band->findChild<QWidget*>("streamAecBandGraph"); QVERIFY(graph);
        QCOMPARE(graph->size(), meter->size());
        QVERIFY(band->geometry().left() > meter->geometry().right() && band->geometry().right() < buffer->geometry().left());
        QVERIFY(previewFrame->geometry().top() > bar->geometry().bottom());
        QVERIFY(signal->geometry().top() > previewFrame->geometry().bottom());
        QVERIFY(std::abs(bar->geometry().center().y() - start->geometry().center().y()) <= 1);
        QVERIFY(bar->geometry().right() < sound->geometry().left()); QVERIFY(sound->geometry().right() < start->geometry().left());
        auto* qp = menu(controls, "streamMaxQp"); QCOMPARE(choices(qp).size(), 6); QCOMPARE(chosen(qp).toInt(), 28);
        auto* audio = menu(controls, "streamAudioSource");
        choose(audio, QVariant()); QVERIFY(!chosen(audio).isValid()); QVERIFY(!sound->isChecked());
        choose(audio, QString()); QVERIFY(chosen(audio).isValid()); QVERIFY(sound->isChecked());
        QVERIFY(sound->isEnabled()); QSignalSpy errors(&engine, &StreamPublishEngine::errorOccurred);
        QSignalSpy settings(&controls, &StreamPublishWindow::settingsChanged);
        QTest::mouseClick(sound, Qt::LeftButton); QVERIFY(!sound->isChecked()); QVERIFY(!engine.active()); QVERIFY(errors.isEmpty());
        QVERIFY(!settings.isEmpty()); const QString mutedSettings = settings.last().front().toString();
        QVERIFY(QJsonDocument::fromJson(mutedSettings.toUtf8()).object().value("muted").toBool());
        choose(menu(controls, "streamVideoBitrate"), 0); QVERIFY(!sound->isChecked());
        StreamPublishEngine reopenedEngine; StreamPublishWindow reopened(&reopenedEngine, channel, nullptr, mutedSettings);
        QVERIFY(!reopened.findChild<QToolButton*>("streamSound")->isChecked());
        QTest::mouseClick(sound, Qt::LeftButton); QVERIFY(sound->isChecked()); QVERIFY(errors.isEmpty());
        auto* resolution = menu(controls, "streamVideoResolution"); auto* fps = menu(controls, "streamVideoFps");
        for (auto* submenu : {resolution, fps, qp, audio}) {
            QVERIFY(!submenu->actions().first()->text().isEmpty()); QVERIFY(!submenu->actions().first()->isCheckable());
            QVERIFY(bar->rect().contains(bar->actionGeometry(submenu->menuAction())));
        }
        QTest::mouseClick(bar, Qt::LeftButton, {}, bar->actionGeometry(resolution->menuAction()).center());
        QTRY_VERIFY(resolution->isVisible());
        QTest::mouseClick(bar, Qt::LeftButton, {}, bar->actionGeometry(fps->menuAction()).center());
        QTRY_VERIFY(fps->isVisible()); QVERIFY(!resolution->isVisible());
        QTest::mouseClick(bar, Qt::LeftButton, {}, bar->actionGeometry(fps->menuAction()).center());
        QTRY_VERIFY(!fps->isVisible());
        const auto sources = engine.sources();
        for (int i = 0; i < sources.size(); i++) {
            choose(menu(controls, "streamVideoSource"), i);
            const auto modes = sources[i].kind == StreamVideoSource::Camera
                ? stream_video_publish_modes(sources[i].modes) : stream_video_screen_modes(sources[i].size);
            for (auto* sizeAction : choices(resolution)) {
                sizeAction->trigger(); const QSize size = chosen(resolution).toSize();
                for (auto* rate : choices(fps)) QCOMPARE(rate->isEnabled(), modes.contains({size, rate->data().toInt()}));
                if (!modes.isEmpty()) QVERIFY(modes.contains({size, chosen(fps).toInt()}));
            }
        }
    }
    void initiallyMutedStream() {
#if defined(HAVE_STREAM_CAPTURE) && defined(TEST_NULL_AUDIO)
        if (!qEnvironmentVariableIsSet("UTUN_TEST_SCREEN_CAPTURE")) QSKIP("Run under isolated Xvfb");
        QVERIFY(SoundManager::instance()->init());
        StreamPublishEngine engine;
        if (StreamPublishEngine::supported()) QTRY_VERIFY_WITH_TIMEOUT(!engine.sources().isEmpty(), 5000); StreamPublishConfig config; config.startMuted = true;
        config.video.width = 320; config.video.height = 180; config.video.fps = 15;
        for (const auto& source : engine.sources()) if (source.kind == StreamVideoSource::Screen && testScreen(source)) {
            config.source = source; break;
        }
        QVERIFY(testScreen(config.source));
        connect(&engine, &StreamPublishEngine::softwareEncodingRequested, &engine,
            [&engine](uint64_t generation) { engine.answerSoftwareEncoding(generation, true); });
        QVERIFY(engine.start(channel, config)); QVERIFY(engine.muted());
        stream_member_state member{};
        QTRY_VERIFY_WITH_TIMEOUT(stream_member_load(inst, group, stream_address_read(inst->my_ed25519_pubkey), &member, nullptr) == STREAM_OK && member.published, 5000);
        QVERIFY(!member.audio_enabled); uint64_t epoch = member.source.source_epoch;
        engine.setMuted(false); QVERIFY(!engine.muted());
        QTRY_VERIFY_WITH_TIMEOUT(stream_member_load(inst, group, stream_address_read(inst->my_ed25519_pubkey), &member, nullptr) == STREAM_OK && member.audio_enabled, 2000);
        QCOMPARE(member.source.source_epoch, epoch);
        engine.stop(); QTRY_VERIFY_WITH_TIMEOUT(!engine.active(), 4000);
#else
        QSKIP("Capture and null audio are required");
#endif
    }
    void nativeScreenCapture_data() {
        QTest::addColumn<int>("codec");
        QTest::newRow("h264") << int(STREAM_MEDIA_H264);
        QTest::newRow("h265") << int(STREAM_MEDIA_H265);
    }
    void nativeScreenCapture() {
#ifdef HAVE_STREAM_CAPTURE
        if (!qEnvironmentVariableIsSet("UTUN_TEST_SCREEN_CAPTURE")) QSKIP("Run with native screen capture enabled");
        QFETCH(int, codec);
        StreamPublishEngine engine;
        if (StreamPublishEngine::supported()) QTRY_VERIFY_WITH_TIMEOUT(!engine.sources().isEmpty(), 5000); QTRY_VERIFY_WITH_TIMEOUT(!engine.codecs().isEmpty(), 15000);
        if (!engine.codecs().contains(codec)) QSKIP("Requested encoder unavailable");
        connect(&engine, &StreamPublishEngine::softwareEncodingRequested, &engine,
            [&engine](uint64_t generation) { engine.answerSoftwareEncoding(generation, true); });
        QSignalSpy errors(&engine, &StreamPublishEngine::errorOccurred);
        StreamPublishConfig config; config.audioInput = StreamAudioInput::None; config.nativeSize = true; config.automaticBitrate = true;
        config.video.width = 640; config.video.height = 360; config.video.fps = 15;
        config.video.codec = codec;
        uint64_t epoch = 0; unsigned captured = 0;
        for (const auto& source : engine.sources()) {
            if (source.kind != StreamVideoSource::Screen || source.size.isEmpty()) continue;
            // При дробном DPI size*dpr округляется; сверяемся с физическими пикселями снимка.
            QSize capturedSize = testScreen(source)->grabWindow(0).size(); QVERIFY(!capturedSize.isEmpty());
            QSize expected = stream_video_screen_size(capturedSize);
            config.source = source; config.source.size = {}; // Как portal: размер станет известен только из первого кадра.
            if (!engine.active()) {
                QVERIFY(engine.start(channel, config));
                stream_member_state member{};
                QTRY_VERIFY_WITH_TIMEOUT(stream_member_load(inst, group, stream_address_read(inst->my_ed25519_pubkey), &member, nullptr) == STREAM_OK && member.published, 5000);
                epoch = member.source.source_epoch; QVERIFY(gui_stream_open(204, channel, inst->my_ed25519_pubkey, epoch));
                StreamRecord opened; QVERIFY(record(204, StreamRecordKind::Opened, opened));
            } else QVERIFY(engine.reconfigure(config));
            bool matched = false; StreamRecord frame; QElapsedTimer elapsed; elapsed.start();
            while (!matched && elapsed.elapsed() < 8000) {
                if (gui_stream_pull(204, frame, 0, true, 60000000) && frame.kind == StreamRecordKind::Video)
                    matched = frame.format.width == expected.width() && frame.format.height == expected.height();
                QTest::qWait(1);
            }
            QVERIFY(matched); QCOMPARE(engine.config().source.id, source.id); QCOMPARE(engine.config().source.size, capturedSize);
            QCOMPARE(engine.config().video.width, expected.width()); QCOMPARE(engine.config().video.height, expected.height());
            QVERIFY(errors.isEmpty()); captured++;
            uint64_t previous = frame.pts; unsigned following = 0;
            elapsed.restart();
            while (following < 8 && elapsed.elapsed() < 12000) {
                if (gui_stream_pull(204, frame, 0, true, 60000000) && frame.kind == StreamRecordKind::Video) {
                    QVERIFY(frame.pts > previous); previous = frame.pts; following++;
                }
                QTest::qWait(1);
            }
            QCOMPARE(following, 8u); // Проверяем продолжение видео, а не только появление первого KEY.
        }
        if (!captured) QSKIP("No enumerated screens");
        engine.stop(); QTRY_VERIFY_WITH_TIMEOUT(!engine.active(), 4000); gui_stream_stop(204);
#else
        QSKIP("Screen capture unavailable");
#endif
    }
    void screenCursorOverlay() {
#ifdef UTUN_STREAM_X11_CURSOR
        if (!qEnvironmentVariableIsSet("UTUN_TEST_SCREEN_CAPTURE")) QSKIP("Run under isolated Xvfb");
        auto* native = qGuiApp->nativeInterface<QNativeInterface::QX11Application>(); QVERIFY(native);
        Display* display = native->display();
        for (auto* screen : QGuiApplication::screens()) {
            QWindow target(screen); target.setFlags(Qt::FramelessWindowHint | Qt::BypassWindowManagerHint);
            target.setGeometry(QRect(screen->geometry().topLeft() + QPoint(20, 20), QSize(200, 160))); target.show();
            QVERIFY(QTest::qWaitForWindowExposed(&target));
            char bits[32]; memset(bits, 0xff, sizeof(bits));
            Pixmap bitmap = XCreateBitmapFromData(display, target.winId(), bits, 16, 16); QVERIFY(bitmap);
            auto releaseBitmap = qScopeGuard([&] { XFreePixmap(display, bitmap); });
            XColor foreground{}, background{}; foreground.red = foreground.blue = 65535;
            Cursor cursor = XCreatePixmapCursor(display, bitmap, bitmap, &foreground, &background, 3, 4); QVERIFY(cursor);
            auto releaseCursor = qScopeGuard([&] { XFreeCursor(display, cursor); });
            XDefineCursor(display, target.winId(), cursor);
            XWarpPointer(display, 0, target.winId(), 0, 0, 0, 0, 40, 50); XSync(display, false);
            QPoint position(qRound(20 * screen->devicePixelRatio()) + 40, qRound(20 * screen->devicePixelRatio()) + 50);
            StreamScreenCursor overlay(screen);
            QImage frame(screen->size() * screen->devicePixelRatio(), QImage::Format_RGB32);
            frame.setDevicePixelRatio(screen->devicePixelRatio()); frame.fill(Qt::black);
            QVERIFY(overlay.draw(frame));
            QImage expected(frame.size(), QImage::Format_RGB32); expected.fill(Qt::black);
            { QPainter painter(&expected); painter.fillRect(QRect(position - QPoint(3, 4), QSize(16, 16)), Qt::magenta); }
            QCOMPARE(frame, expected); // Включая hotspot, 64-битный Xlib и физические пиксели HiDPI.
            for (auto* other : QGuiApplication::screens()) {
                if (other == screen) continue;
                StreamScreenCursor otherOverlay(other);
                QImage otherFrame(other->size() * other->devicePixelRatio(), QImage::Format_RGB32); otherFrame.fill(Qt::black);
                QImage blank = otherFrame;
                QVERIFY(otherOverlay.draw(otherFrame)); QCOMPARE(otherFrame, blank);
            }
            StreamPublishEngine engine;
            if (StreamPublishEngine::supported()) QTRY_VERIFY_WITH_TIMEOUT(!engine.sources().isEmpty(), 5000); QTRY_VERIFY_WITH_TIMEOUT(!engine.codecs().isEmpty(), 15000);
            StreamPublishConfig config; config.audioInput = StreamAudioInput::None;
            for (const auto& source : engine.sources()) if (source.kind == StreamVideoSource::Screen && testScreen(source) == screen) config.source = source;
            QVERIFY(testScreen(config.source)); QVERIFY(config.showCursor);
            config.video.width = 320; config.video.height = 180;
            QSignalSpy errors(&engine, &StreamPublishEngine::errorOccurred);
            QVERIFY(engine.start(channel, config));
            auto cursorShown = [&] {
                QImage preview = engine.previewFrame().value<QImage>();
                return !preview.isNull() && preview.pixelColor(position) == QColor(Qt::magenta);
            };
            QTRY_VERIFY_WITH_TIMEOUT(cursorShown(), 5000);
            StreamPublishWindow controls(&engine, channel);
            auto* toggle = controls.findChild<QCheckBox*>("streamShowCursor"); QVERIFY(toggle); QVERIFY(toggle->isChecked());
            toggle->setChecked(false); QVERIFY(!engine.config().showCursor);
            QTRY_VERIFY_WITH_TIMEOUT(!cursorShown(), 5000);
            toggle->setChecked(true); QVERIFY(engine.config().showCursor);
            QTRY_VERIFY_WITH_TIMEOUT(cursorShown(), 5000);
            QVERIFY(errors.isEmpty()); engine.stop(); QTRY_VERIFY_WITH_TIMEOUT(!engine.active(), 4000);
        }
#else
        QSKIP("X11 cursor unavailable");
#endif
    }
    void windowsScreenCursorOverlay() {
#ifdef UTUN_STREAM_WIN_CURSOR
        if (!qEnvironmentVariableIsSet("UTUN_TEST_SCREEN_CAPTURE")) QSKIP("Run on an isolated Windows desktop");
        if (QGuiApplication::platformName() != "windows") QSKIP("Requires the Windows platform plugin");
        POINT saved{}; QVERIFY(GetCursorPos(&saved));
        auto restorePosition = qScopeGuard([&] { SetCursorPos(saved.x, saved.y); });
        for (auto* screen : QGuiApplication::screens()) {
            auto* native = screen->nativeInterface<QNativeInterface::QWindowsScreen>(); QVERIFY(native);
            MONITORINFO monitor{}; monitor.cbSize = sizeof(monitor);
            QVERIFY(GetMonitorInfoW(native->handle(), &monitor));
            QPoint origin(monitor.rcMonitor.left, monitor.rcMonitor.top);
            QWindow target(screen); target.setFlags(Qt::FramelessWindowHint | Qt::WindowStaysOnTopHint);
            target.setGeometry(QRect(screen->geometry().topLeft(), QSize(200, 160))); target.show();
            QVERIFY(QTest::qWaitForWindowExposed(&target));
            BYTE mask[32]; memset(mask, 0xff, sizeof(mask));
            // AND=1, XOR=1 инвертирует фон; прозрачная картинка курсора этот случай не воспроизводит.
            HCURSOR cursor = CreateCursor(nullptr, 3, 4, 16, 16, mask, mask); QVERIFY(cursor);
            auto releaseCursor = qScopeGuard([&] { DestroyCursor(cursor); });
            HCURSOR previous = GetCursor();
            auto restoreCursor = qScopeGuard([&] { SetCursor(previous); });
            StreamScreenCursor overlay(screen);
            const QColor background(0x12, 0x34, 0x56), inverted(0xed, 0xcb, 0xa9);
            for (QPoint position : {QPoint(60, 70), QPoint(0, 0)}) {
                QVERIFY(SetCursorPos(origin.x() + position.x(), origin.y() + position.y()));
                SetCursor(cursor);
                CURSORINFO info{}; info.cbSize = sizeof(info); QVERIFY(GetCursorInfo(&info));
                QVERIFY(info.flags & CURSOR_SHOWING); QVERIFY(info.hCursor == cursor);
                QImage frame(monitor.rcMonitor.right - monitor.rcMonitor.left,
                    monitor.rcMonitor.bottom - monitor.rcMonitor.top, QImage::Format_RGB32);
                frame.setDevicePixelRatio(screen->devicePixelRatio()); frame.fill(background);
                QImage blank = frame;
                QVERIFY(overlay.draw(frame));
                QImage expected(frame.size(), QImage::Format_RGB32); expected.fill(background);
                { QPainter painter(&expected); painter.fillRect(QRect(position - QPoint(3, 4), QSize(16, 16)), inverted); }
                QCOMPARE(frame, expected); // Hotspot, физический размер HiDPI и обрезание у края монитора.
                QCOMPARE(frame.devicePixelRatio(), qreal(1));
                SetCursor(nullptr); frame = blank;
                QVERIFY(overlay.draw(frame)); QCOMPARE(frame, blank);
            }
            QVERIFY(SetCursorPos(origin.x() + 60, origin.y() + 70)); SetCursor(cursor);
            for (auto* other : QGuiApplication::screens()) {
                if (other == screen) continue;
                StreamScreenCursor otherOverlay(other);
                QImage frame(other->size() * other->devicePixelRatio(), QImage::Format_RGB32); frame.fill(background);
                QImage blank = frame; QVERIFY(otherOverlay.draw(frame)); QCOMPARE(frame, blank);
            }
            StreamPublishEngine engine;
            if (StreamPublishEngine::supported()) QTRY_VERIFY_WITH_TIMEOUT(!engine.sources().isEmpty(), 5000);
            for (const auto& source : engine.sources()) {
                if (source.kind != StreamVideoSource::Screen || testScreen(source) != screen) continue;
                QVERIFY(StreamPublishEngine::cursorSupported(source));
                StreamPublishWindow controls(&engine, channel);
                auto* sources = menu(controls, "streamVideoSource"); QVERIFY(sources);
                auto all = engine.sources();
                for (int i = 0; i < all.size(); i++) if (all[i].sameSource(source)) choose(sources, i);
                auto* toggle = controls.findChild<QCheckBox*>("streamShowCursor"); QVERIFY(toggle);
                QVERIFY(!toggle->isHidden()); QVERIFY(toggle->isChecked());
            }
        }
#else
        QSKIP("Windows cursor unavailable");
#endif
    }
    void broadcastAllowsRadioMicrophone() {
        AudioCaptureLease call(AudioCaptureLease::Mode::Phone), radio(AudioCaptureLease::Mode::Radio), recorder,
            publisher(AudioCaptureLease::Mode::Exclusive);
        QVERIFY(call.acquire()); QVERIFY(radio.acquire()); QVERIFY(recorder.acquire()); QVERIFY(!publisher.acquire());
        call.release(); radio.release(); QVERIFY(!publisher.acquire()); recorder.release();
        QVERIFY(publisher.acquire()); QVERIFY(!call.acquire()); QVERIFY(radio.acquire()); QVERIFY(!recorder.acquire());
        QVERIFY(publisher.acquire()); publisher.release();
        AudioCaptureLease::phoneReserved = true;
        auto restoreMedia = qScopeGuard([] { AudioCaptureLease::phoneReserved = false; });
        QVERIFY(call.acquire()); QVERIFY(call.acquire()); call.release(); call.release();
        QVERIFY(!publisher.acquire());
        AudioCaptureLease::phoneReserved = false;
        QVERIFY(publisher.acquire());
    }
    void encoderRoundTrip_data() {
        QTest::addColumn<int>("codec");
        auto codecs = LiveVideoEncoder::available();
        if (codecs.isEmpty()) QTest::newRow("unavailable") << 0;
        for (int codec : codecs) QTest::newRow(qPrintable(LiveVideoEncoder::codecName(codec))) << codec;
    }
    void encoderRoundTrip() {
#ifdef HAVE_FFMPEG
        QFETCH(int, codec); if (!codec) QSKIP("No supported encoder");
        auto previousVideo = g_debug_config.category_levels[DEBUG_CATEGORY_VIDEO];
        auto cleanup = qScopeGuard([&] {
            if (codec != STREAM_MEDIA_H265) return;
            debug_set_log_hook(nullptr); debug_set_category_level(DEBUG_CATEGORY_VIDEO, previousVideo);
            ffmpegDiagnosticMessages.clear();
        });
        if (codec == STREAM_MEDIA_H265) {
            ffmpegDiagnosticMessages.clear(); debug_set_log_hook(captureFfmpegDiagnostic);
            debug_set_category_level(DEBUG_CATEGORY_VIDEO, DEBUG_LEVEL_TRACE);
        }
        auto encoded = keyframe(codec); QVERIFY(!encoded.isEmpty());
        if (codec == STREAM_MEDIA_H265) {
            QString headers = ffmpegDiagnosticMessages.join('\n');
            QVERIFY2(headers.contains("Packet:"), qPrintable(headers));
            QVERIFY2(headers.contains("init_qp_minus26"), qPrintable(headers));
            QVERIFY2(headers.contains("slice_qp_delta"), qPrintable(headers));
            QVERIFY(!headers.contains("profile_compatibility_flag"));
        }
        const uint8_t *config = nullptr, *frame = nullptr; size_t configLength = 0, frameLength = 0;
        QCOMPARE(stream_media_key_parse((const uint8_t*)encoded.constData(), encoded.size(), &config, &configLength, &frame, &frameLength), STREAM_OK);
        const char* names[] = {"", "h264", "hevc", "vp9", "av1", "vvc"};
        const AVCodecDescriptor* descriptor = avcodec_descriptor_get_by_name(names[codec]); QVERIFY(descriptor);
        const AVCodec* decoder = streamSoftwareDecoder(descriptor->id); QVERIFY(decoder);
        AVCodecContext* context = avcodec_alloc_context3(decoder); QVERIFY(context);
        if (configLength) {
            context->extradata = (uint8_t*)av_mallocz(configLength + AV_INPUT_BUFFER_PADDING_SIZE); QVERIFY(context->extradata);
            memcpy(context->extradata, config, configLength); context->extradata_size = (int)configLength;
        }
        QCOMPARE(avcodec_open2(context, decoder, nullptr), 0);
        AVPacket* packet = av_packet_alloc(); AVFrame* decoded = av_frame_alloc(); QVERIFY(packet && decoded);
        QCOMPARE(av_new_packet(packet, (int)frameLength), 0); memcpy(packet->data, frame, frameLength);
        QCOMPARE(avcodec_send_packet(context, packet), 0); QCOMPARE(avcodec_receive_frame(context, decoded), 0);
        QCOMPARE(decoded->width, 160); QCOMPARE(decoded->height, 90);
        av_frame_free(&decoded); av_packet_free(&packet); avcodec_free_context(&context);
#else
        QSKIP("FFmpeg unavailable");
#endif
    }
    void publishRevisionAndFinish() {
        uint64_t id = 101, viewer = 201;
        stream_media_format format{160, 90, 0, STREAM_MEDIA_H264, 0, 1};
        QVERIFY(gui_stream_publish_open(id, channel, format)); QTRY_VERIFY(live(id));
        stream_publisher_status status; QVERIFY(gui_stream_publish_status(id, status)); uint64_t epoch = status.epoch;
        QVERIFY(gui_stream_open(viewer, channel, inst->my_ed25519_pubkey, epoch)); StreamRecord out; QVERIFY(record(viewer, StreamRecordKind::Opened, out));
        auto first = keyframe(STREAM_MEDIA_H264); QVERIFY(!first.isEmpty());
        QCOMPARE(gui_stream_publish_feed(id, true, 100000, true, first, &format), 1);
        QVERIFY(record(viewer, StreamRecordKind::Video, out)); QCOMPARE(out.format.revision, 1u); QCOMPARE(out.data, first);
        format.width = 128; format.height = 80; format.rotation = 270; format.revision = 2;
        QCOMPARE(gui_stream_publish_feed(id, true, 200000, false, QByteArray("P"), &format), 0);
        auto second = keyframe(STREAM_MEDIA_H264, 128, 80, 200000); QVERIFY(!second.isEmpty());
        QCOMPARE(gui_stream_publish_feed(id, true, 200000, true, second, &format), 1);
        QVERIFY(record(viewer, StreamRecordKind::Video, out)); QCOMPARE(out.format.revision, 2u); QCOMPARE(out.format.rotation, (uint16_t)270);
        QVERIFY(gui_stream_publish_status(id, status)); QCOMPARE(status.epoch, epoch);
        gui_stream_publish_stop(id); QVERIFY(record(viewer, StreamRecordKind::End, out)); QTRY_VERIFY_WITH_TIMEOUT(ended(id), 4000);
        QCOMPARE(gui_stream_publish_feed(id, true, 300000, true, second, &format), -1); gui_stream_stop(viewer);
    }
#if defined(__linux__) && defined(TEST_NULL_AUDIO) && defined(HAVE_STREAM_CAPTURE)
    void directAlsaMicrophoneBroadcast() {
        const auto music = qEnvironmentVariable("UTUN_TEST_ALSA_MUSIC");
        if (music.isEmpty()) QSKIP("Set UTUN_TEST_ALSA_MUSIC to a music clip and run on an isolated X11 screen");
        physicalAudio = true;
        auto* sound = SoundManager::instance();
        const auto aecLevel = g_debug_config.category_levels[DEBUG_CATEGORY_AEC], callLevel = g_debug_config.category_levels[DEBUG_CATEGORY_CALL];
        auto reset = qScopeGuard([&] {
            sound->shutdown(); physicalAudio = false; debug_set_log_hook(nullptr);
            debug_set_category_level(DEBUG_CATEGORY_AEC, aecLevel); debug_set_category_level(DEBUG_CATEGORY_CALL, callLevel);
        });
        physicalUnderruns = physicalWaits = physicalPairs = 0;
        debug_set_log_hook(observePhysicalAudio);
        debug_set_category_level(DEBUG_CATEGORY_AEC, DEBUG_LEVEL_DEBUG);
        debug_set_category_level(DEBUG_CATEGORY_CALL, DEBUG_LEVEL_DEBUG);
        QVERIFY(sound->init()); sound->setDirectAlsa(true);
        QVERIFY(sound->loadSound("music", music)); sound->setVolume(.35f);
        std::atomic<bool> stall{false};
        QVERIFY(sound->attachStream(107, [&](float*, unsigned, int64_t, uint64_t) {
            if (stall.exchange(false)) std::this_thread::sleep_for(std::chrono::milliseconds(12));
        }));
        auto detach = qScopeGuard([&] { sound->stopLoop(); sound->detachStream(107); });
        sound->playLoop("music");
        StreamPublishEngine engine;
        connect(&engine, &StreamPublishEngine::softwareEncodingRequested, &engine,
                [&engine](uint64_t generation) { engine.answerSoftwareEncoding(generation, true); });
        QTRY_VERIFY_WITH_TIMEOUT(!engine.sources().isEmpty(), 5000);
        StreamPublishConfig config; config.video.width = 320; config.video.height = 180; config.video.fps = 15;
        for (const auto& source : engine.sources()) if (source.kind == StreamVideoSource::Screen) { config.source = source; break; }
        QVERIFY(!config.source.id.isEmpty()); QVERIFY(engine.start(channel, config));
        QTRY_VERIFY_WITH_TIMEOUT(engine.running() && engine.epoch(), 10000);
        QVERIFY(gui_stream_open(207, channel, inst->my_ed25519_pubkey, engine.epoch()));
        auto close = qScopeGuard([] { gui_stream_stop(207); });
        StreamRecord out; QVERIFY(record(207, StreamRecordKind::Audio, out));
        const auto first = out.pts;
        uint64_t maxPtsStep = 0;
        qint64 lastPullUs = 0, maxPullStepUs = 0;
        const auto runtime = std::max(16, qEnvironmentVariableIntValue("UTUN_TEST_ALSA_SECONDS"));
        QElapsedTimer elapsed; elapsed.start(); int disruptions = 0;
        while (elapsed.elapsed() < runtime * 1000LL) {
            if (disruptions < 3 && elapsed.elapsed() >= 5000 + 1000 * disruptions) { stall = true; ++disruptions; }
            const auto pts = out.pts;
            QVERIFY(record(207, StreamRecordKind::Audio, out, pts));
            QVERIFY(out.pts > pts);
            maxPtsStep = std::max(maxPtsStep, out.pts - pts);
            const auto pullUs = elapsed.nsecsElapsed() / 1000;
            maxPullStepUs = std::max(maxPullStepUs, pullUs - lastPullUs);
            lastPullUs = pullUs;
        }
        qInfo("Physical ALSA microphone broadcast: viewer_audio_us=%llu max_pts_step_us=%llu max_pull_step_us=%lld "
              "feeder_stalls=%d retained=%u ref_waits=%u", (unsigned long long)(out.pts - first), (unsigned long long)maxPtsStep,
              (long long)maxPullStepUs, disruptions, physicalUnderruns.load(), physicalWaits.load());
        QVERIFY(!stall.load()); QVERIFY(out.pts > first + 14000000);
        // Локальный зритель получает 20-мс пакеты микрофона даже при опустошении кольца воспроизведения.
        QVERIFY(maxPtsStep < 40000);
        QVERIFY(physicalUnderruns.load() >= 3); QVERIFY(physicalPairs.load() >= 1000); QCOMPARE(physicalWaits.load(), 0u);
        engine.stop();
    }
#endif
    void audioToggleKeepsEpochAndTrack() {
        uint64_t id = 104;
        stream_media_format format{160, 90, 0, STREAM_MEDIA_H264, STREAM_MEDIA_OPUS_STEREO, 1};
        QVERIFY(gui_stream_publish_open(id, channel, format)); QTRY_VERIFY(live(id));
        stream_publisher_status status{}; QVERIFY(gui_stream_publish_status(id, status)); QVERIFY(status.audio_enabled);
        uint64_t epoch = status.epoch;
        stream_member_state member{};
        QCOMPARE(stream_member_load(inst, group, stream_address_read(inst->my_ed25519_pubkey), &member, nullptr), STREAM_OK); QVERIFY(member.audio_enabled);
        QVERIFY(gui_stream_publish_audio(id, false));
        QTRY_VERIFY(gui_stream_publish_status(id, status) && !status.audio_enabled);
        QCOMPARE(status.epoch, epoch);
        QCOMPARE(stream_member_load(inst, group, stream_address_read(inst->my_ed25519_pubkey), &member, nullptr), STREAM_OK); QVERIFY(!member.audio_enabled);
        QVERIFY(!gui_stream_publish_audio(id + 1, true));
        QVERIFY(gui_stream_publish_audio(id, true));
        QTRY_VERIFY(gui_stream_publish_status(id, status) && status.audio_enabled); QCOMPARE(status.epoch, epoch);
        auto* encoder = opus_codec_encoder_create(48000, 2); QVERIFY(encoder);
        int16_t silence[1920]{}; uint8_t packet[STREAM_MEDIA_MAX_OPUS];
        int size = opus_codec_encode(encoder, silence, 960, packet, sizeof(packet)); QVERIFY(size > 0);
        opus_codec_encoder_destroy(encoder);
        QCOMPARE(gui_stream_publish_feed(id, false, 100000, false, QByteArray(reinterpret_cast<const char*>(packet), size)), 1);
        gui_stream_publish_stop(id); QVERIFY(!gui_stream_publish_audio(id, false)); QTRY_VERIFY_WITH_TIMEOUT(ended(id), 4000);
        format.audio_codec = 0;
        QVERIFY(gui_stream_publish_open(++id, channel, format)); QTRY_VERIFY(live(id));
        QVERIFY(!gui_stream_publish_audio(id, true)); gui_stream_publish_stop(id); QTRY_VERIFY_WITH_TIMEOUT(ended(id), 4000);
    }
    void liveSoftwareBitrateKeepsDecoder() {
#ifdef HAVE_FFMPEG
        LiveVideoEncoder encoder; LiveVideoConfig config; config.width = config.height = 16;
        QVERIFY(encoder.open(config));
        if (encoder.name() != "libx264") QSKIP("The available hardware encoder uses video-only replacement for bitrate changes");
        QImage image(16, 16, QImage::Format_RGB32); image.fill(Qt::red); QList<LiveEncodedFrame> output;
        QVERIFY(encoder.encode(image, 100000, true, output)); QVERIFY(!output.isEmpty() && output.front().key);
        const uint8_t *configuration, *frame; size_t configLength, frameLength;
        auto first = output.front().data;
        QCOMPARE(stream_media_key_parse((const uint8_t*)first.constData(), first.size(), &configuration, &configLength, &frame, &frameLength), STREAM_OK);
        auto* decoder = avcodec_alloc_context3(avcodec_find_decoder(AV_CODEC_ID_H264)); QVERIFY(decoder);
        decoder->extradata = (uint8_t*)av_mallocz(configLength + AV_INPUT_BUFFER_PADDING_SIZE); QVERIFY(decoder->extradata);
        memcpy(decoder->extradata, configuration, configLength); decoder->extradata_size = (int)configLength;
        QCOMPARE(avcodec_open2(decoder, decoder->codec, nullptr), 0);
        AVPacket* packet = av_packet_alloc(); AVFrame* decoded = av_frame_alloc(); QVERIFY(packet && decoded);
        QCOMPARE(av_new_packet(packet, (int)frameLength), 0); memcpy(packet->data, frame, frameLength);
        QCOMPARE(avcodec_send_packet(decoder, packet), 0); QCOMPARE(avcodec_receive_frame(decoder, decoded), 0);
        av_packet_unref(packet); av_frame_unref(decoded);
        QVERIFY(encoder.setBitrate(500000)); image.fill(Qt::blue); output.clear();
        QVERIFY(encoder.encode(image, 133333, false, output)); QVERIFY(!output.isEmpty() && !output.front().key);
        QCOMPARE(av_new_packet(packet, output.front().data.size()), 0); memcpy(packet->data, output.front().data.constData(), packet->size);
        QCOMPARE(avcodec_send_packet(decoder, packet), 0); QCOMPARE(avcodec_receive_frame(decoder, decoded), 0);
        QCOMPARE(decoded->width, 16); QCOMPARE(decoded->height, 16);
        av_packet_free(&packet); av_frame_free(&decoded); avcodec_free_context(&decoder);
#else
        QSKIP("FFmpeg unavailable");
#endif
    }
    void overloadRequiresKey() {
        uint64_t id = 102; stream_media_format format{160, 90, 0, STREAM_MEDIA_H264, 0, 1};
        QVERIFY(gui_stream_publish_open(id, channel, format)); QTRY_VERIFY(live(id));
        QByteArray large(1200000, '\0'); large[4] = '\1';
        QCOMPARE(gui_stream_publish_feed(id, true, 100000, true, large, &format), 1);
        QCOMPARE(gui_stream_publish_feed(id, true, 200000, false, large, &format), 0);
        stream_publisher_status status; QVERIFY(gui_stream_publish_status(id, status)); QVERIFY(status.need_key);
        QCOMPARE(gui_stream_publish_feed(id, true, 300000, false, QByteArray("P"), &format), 0);
        auto key = keyframe(STREAM_MEDIA_H264); QVERIFY(!key.isEmpty());
        QCOMPARE(gui_stream_publish_feed(id, true, 400000, true, key, &format), 1);
        QVERIFY(gui_stream_publish_status(id, status)); QVERIFY(!status.need_key);
        QTest::qWait(150); QVERIFY(gui_stream_publish_status(id, status)); QVERIFY(status.sample_us);
        QCOMPARE(status.total_bytes, status.video_bytes + status.audio_bytes + status.stream_bytes + status.transport_bytes + status.inflight_bytes);
        gui_stream_publish_stop(id); QTRY_VERIFY_WITH_TIMEOUT(ended(id), 4000);
    }
    void cameraEncoderSlots_data() {
        QTest::addColumn<unsigned>("stripes");
        for (unsigned count : {1u, 2u, 3u, 4u}) QTest::newRow(qPrintable(QString::number(count))) << count;
    }

    void cameraEncoderSlots() {
        QFETCH(unsigned, stripes);
        StreamPublishVideoQueue queue;
        using Offer = StreamPublishVideoQueue::Offer;
        auto offer = [&](uint64_t number, unsigned index) {
            QImage image(4, 4, QImage::Format_RGB32); image.fill(qRgb(number, index, 0));
            return queue.append(number, 1000 * number, 1000 * number + 1, stripes, index, image, 1000 * number + 10 + index);
        };
        auto check = [&](const std::optional<StreamPublishVideoQueue::Part>& part, uint64_t number, unsigned index) {
            QVERIFY(part); QVERIFY(!part->aborted); QCOMPARE(part->last, index + 1 == stripes);
            QCOMPARE(part->number, number); QCOMPARE(part->index, index); QCOMPARE(part->pts, qint64(1000 * number));
            QCOMPARE(part->captured, 1000 * number + 1); QCOMPARE(part->input, 1000 * number + 10 + index);
            QCOMPARE(part->image.pixel(0, 0), qRgb(number, index, 0));
        };
        QCOMPARE(offer(1, 0), Offer::Accepted);
        const auto first = queue.take(); check(first, 1, 0);
        QVERIFY(!queue.hasPart()); // Уже работает над первой полосой, не ожидая хвоста.
        for (unsigned index = 1; index < stripes; ++index) QCOMPARE(offer(1, index), Offer::Accepted);
        for (unsigned index = 0; index < stripes; ++index) QCOMPARE(offer(2, index), Offer::Accepted);
        for (unsigned index = 0; index < stripes; ++index)
            QCOMPARE(offer(3, index), index + 1 == stripes ? Offer::Replaced : Offer::Accepted);
        for (unsigned index = 1; index < stripes; ++index) check(queue.take(), 1, index);
        QVERIFY(!queue.hasPart()); // Хвост уже вынесен из слота, но он принадлежит кодировщику до finish.
        check(first, 1, 0);
        queue.finish(1);
        QVERIFY(!queue.abort(2)); // Отложенный кадр уступил место последнему полному.
        if (stripes > 1) {
            QCOMPARE(offer(4, 0), Offer::Accepted);
            QVERIFY(queue.abort(4)); // Обрыв свежего кадра не затрагивает предыдущий полный.
        }
        for (unsigned index = 0; index < stripes; ++index) check(queue.take(), 3, index);
        queue.finish(3);
        QVERIFY(!queue.hasPart());

        QCOMPARE(offer(4, 0), Offer::Accepted); check(queue.take(), 4, 0);
        if (stripes > 1) {
            QVERIFY(queue.abort(4));
            for (unsigned index = 0; index < stripes; ++index) QCOMPARE(offer(5, index), Offer::Accepted);
            auto interrupted = queue.take(); QVERIFY(interrupted && interrupted->last && interrupted->aborted);
            QCOMPARE(interrupted->number, uint64_t(4)); queue.finish(4);
            for (unsigned index = 0; index < stripes; ++index) check(queue.take(), 5, index);
            queue.finish(5);
        } else queue.finish(4);
        QVERIFY(!queue.hasPart());
    }

    void stripeEncoderSettings() {
        for (const int codec : {STREAM_MEDIA_H264, STREAM_MEDIA_H265, STREAM_MEDIA_VP9, STREAM_MEDIA_AV1}) {
            LiveVideoConfig source;
            source.height = 1080; source.bitrate = 12000001; source.codec = codec; source.rotation = 90;
            auto video = source;
            StreamVideoStripes::configure(video, 0, 0, 1080);
            QVERIFY(video == source);
            StreamVideoStripes::configure(video, 1, 0, 1080);
            QCOMPARE(video.bitrate, source.bitrate); QCOMPARE(video.height, 1080);
            QVERIFY(video.manualKeyframes);
            for (const int rate : {256000, 256001, source.bitrate}) {
                int sum = 0, top = 0;
                for (const int bottom : {272,544,816,1080}) {
                    video = source; video.bitrate = rate;
                    StreamVideoStripes::configure(video, 4, top, bottom);
                    QCOMPARE(video.height, bottom-top); QCOMPARE(video.rotation, 0);
                    QVERIFY(video.manualKeyframes);
                    QVERIFY(video.bitrate >= 64000);
                    sum += video.bitrate; top = bottom;
                }
                QCOMPARE(sum, rate);
            }
        }
    }

    void stripedCodecMenu() {
#ifdef HAVE_STREAM_CAPTURE
        const auto striped = StreamPublishEngine::stripedCodecs();
        if (!striped.contains(STREAM_MEDIA_H265) || !striped.contains(STREAM_MEDIA_H264)) QSKIP("libx264/libx265 unavailable");
        qputenv("UTUN_STREAM_CAPTURE_FIXTURE", "camera");
        auto restore = qScopeGuard([] { qunsetenv("UTUN_STREAM_CAPTURE_FIXTURE"); });
        StreamPublishEngine engine; QTRY_VERIFY(!engine.sources().isEmpty());
        StreamPublishWindow window(&engine, channel);
        auto* latency = menu(window, "streamPublishLatency");
        auto* codec = menu(window, "streamVideoCodec");
        choose(codec, STREAM_MEDIA_H264);
        QSignalSpy settings(&window, &StreamPublishWindow::settingsChanged);
        choose(latency, 1); QCOMPARE(chosen(codec).toInt(), STREAM_MEDIA_H264);
        QCOMPARE(choices(codec).size(), striped.size());
        choose(codec, STREAM_MEDIA_H265); QVERIFY(!settings.isEmpty());
        const QString saved = settings.last().front().toString();
        const auto pins = QJsonDocument::fromJson(saved.toUtf8()).object();
        QCOMPARE(pins.value("codec").toInt(), STREAM_MEDIA_H264);
        QCOMPARE(pins.value("striped_codec").toInt(), STREAM_MEDIA_H265);
        QCOMPARE(pins.value("stripes").toInt(), 1);
        choose(latency, 0); QCOMPARE(chosen(codec).toInt(), STREAM_MEDIA_H264);
        choose(latency, 4); QCOMPARE(chosen(codec).toInt(), STREAM_MEDIA_H265);
        StreamPublishWindow reopened(&engine, channel, nullptr, saved);
        QCOMPARE(chosen(menu(reopened, "streamPublishLatency")).toInt(), 1);
        QCOMPARE(chosen(menu(reopened, "streamVideoCodec")).toInt(), STREAM_MEDIA_H265);
#else
        QSKIP("Desktop capture unavailable");
#endif
    }

    void rgbConversionKeepsBt709() {
#ifdef HAVE_FFMPEG
        if (Q_BYTE_ORDER != Q_LITTLE_ENDIAN) QSKIP("libyuv path requires little-endian RGB32");
        const auto makeFrame = [](QSize size, AVPixelFormat format) {
            AVFrame* frame = av_frame_alloc();
            if (!frame) return frame;
            frame->width = size.width(); frame->height = size.height(); frame->format = format;
            frame->colorspace = AVCOL_SPC_BT709; frame->color_range = AVCOL_RANGE_MPEG;
            if (av_frame_get_buffer(frame, 32) < 0) av_frame_free(&frame);
            return frame;
        };
        // Эталон BT.709 limited, вычисленный из RGB, а не из другого конвертера.
        const struct Color { QRgb rgb; int y, u, v; } colors[]{
            {qRgb(0, 0, 0), 16, 128, 128}, {qRgb(255, 255, 255), 235, 128, 128}, {qRgb(128, 128, 128), 126, 128, 128},
            {qRgb(255, 0, 0), 63, 102, 240}, {qRgb(0, 255, 0), 173, 42, 26}, {qRgb(0, 0, 255), 32, 240, 118},
            {qRgb(255, 255, 0), 219, 16, 138}, {qRgb(0, 255, 255), 188, 154, 16}, {qRgb(255, 0, 255), 78, 214, 230},
            {qRgb(218, 163, 126), 164, 106, 154},
        };
        const QSize size(162, 58); // Некратная SIMD ширина, разный stride у входа и выходов.
        const int stride = size.width() * 4 + 128;
        QByteArray storage(stride * size.height(), char(0x5a));
        QImage image(reinterpret_cast<uchar*>(storage.data()), size.width(), size.height(), stride, QImage::Format_RGB32);
        QVERIFY(!image.isNull());
        for (int y = 0; y < size.height(); ++y) {
            auto* row = reinterpret_cast<QRgb*>(image.scanLine(y));
            for (int x = 0; x < size.width(); ++x) row[x] = colors[std::min(x / 16, 9)].rgb;
        }
        auto* nv12 = makeFrame(size, AV_PIX_FMT_NV12);
        auto* i420 = makeFrame(size, AV_PIX_FMT_YUV420P);
        const auto cleanup = qScopeGuard([&] { av_frame_free(&nv12); av_frame_free(&i420); });
        QVERIFY(nv12 && i420);
        QCOMPARE(liveRgbTo420(image, *nv12), size.height());
        QCOMPARE(liveRgbTo420(image, *i420), size.height());
        for (int y = 0; y < size.height(); ++y) {
            const auto* rowNV = nv12->data[0] + y * nv12->linesize[0];
            const auto* rowI = i420->data[0] + y * i420->linesize[0];
            const auto* uv = nv12->data[1] + y / 2 * nv12->linesize[1];
            const auto* u = i420->data[1] + y / 2 * i420->linesize[1];
            const auto* v = i420->data[2] + y / 2 * i420->linesize[2];
            for (int x = 0; x < size.width(); ++x) {
                const auto& expected = colors[std::min(x / 16, 9)];
                QVERIFY(std::abs(int(rowNV[x]) - expected.y) <= 1);
                QVERIFY(std::abs(int(uv[x & ~1]) - expected.u) <= 1);
                QVERIFY(std::abs(int(uv[x | 1]) - expected.v) <= 1);
                QCOMPARE(rowI[x], rowNV[x]);
                QCOMPARE(u[x / 2], uv[x & ~1]);
                QCOMPARE(v[x / 2], uv[x | 1]);
            }
        }
        QCOMPARE(liveRgbTo420(QImage(160, 58, QImage::Format_RGB32), *i420), 0);
        QCOMPARE(liveRgbTo420(QImage(size, QImage::Format_RGBA8888), *nv12), 0);
#else
        QSKIP("FFmpeg unavailable");
#endif
    }

    void videoRescaleKeepsGeometryAndPlanes() {
#ifdef HAVE_FFMPEG
        QImage rgb(64, 32, QImage::Format_RGB32);
        rgb.fill(Qt::red);
        QCOMPARE(fitLiveRgb32(rgb, rgb.size(), true).constBits(), rgb.constBits());
        const auto box = fitLiveRgb32(rgb, QSize(32, 32), true);
        QCOMPARE(box.size(), QSize(32, 32));
        QCOMPARE(box.pixel(16, 7), qRgb(0, 0, 0));
        QCOMPARE(box.pixel(0, 8), qRgb(255, 0, 0));
        QCOMPARE(box.pixel(31, 23), qRgb(255, 0, 0));
        QCOMPARE(box.pixel(16, 24), qRgb(0, 0, 0));

        LiveNv12Frame input{QByteArray(64 * 32 * 3 / 2, char(63)), QSize(64, 32)};
        for (int i = 64 * 32; i < input.pixels.size(); i += 2) {
            input.pixels[i] = char(102);
            input.pixels[i + 1] = char(240);
        }
        QByteArray scratch;
        for (auto format : {AV_PIX_FMT_NV12, AV_PIX_FMT_YUV420P}) {
            auto* frame = av_frame_alloc();
            QVERIFY(frame);
            const auto cleanup = qScopeGuard([&] { av_frame_free(&frame); });
            frame->format = format; frame->width = 64; frame->height = 48;
            QCOMPARE(av_frame_get_buffer(frame, 32), 0);
            const bool planar = format == AV_PIX_FMT_YUV420P;
            const QRect dst(8, 8, 48, 24);
            for (int p = 0; p < (planar ? 3 : 2); ++p) {
                const int rows = p ? frame->height / 2 : frame->height;
                std::memset(frame->data[p], p ? 128 : 16, frame->linesize[p] * rows);
            }
            QCOMPARE(scaleLiveNv12(input, *frame, dst, scratch), dst.height());
            for (int y = 0; y < frame->height; ++y) {
                for (int x = 0; x < frame->width; ++x) {
                    const bool content = dst.contains(x, y);
                    QCOMPARE(frame->data[0][y * frame->linesize[0] + x], uint8_t(content ? 63 : 16));
                    const auto* u = frame->data[1] + y / 2 * frame->linesize[1];
                    const auto* v = planar ? frame->data[2] + y / 2 * frame->linesize[2] : u;
                    QCOMPARE(u[planar ? x / 2 : (x & ~1)], uint8_t(content ? 102 : 128));
                    QCOMPARE(v[planar ? x / 2 : (x | 1)], uint8_t(content ? 240 : 128));
                }
            }
        }
#else
        QSKIP("FFmpeg unavailable");
#endif
    }

    void stripeRandomAccess_data() {
        QTest::addColumn<int>("codec");
        for (int codec = STREAM_MEDIA_H264; codec <= STREAM_MEDIA_AV1; ++codec)
            QTest::newRow(qPrintable(LiveVideoEncoder::codecName(codec))) << codec;
    }
    void stripeRandomAccess() {
#ifdef HAVE_FFMPEG
        QFETCH(int, codec);
        const AVCodecID ids[] = {AV_CODEC_ID_NONE, AV_CODEC_ID_H264, AV_CODEC_ID_HEVC, AV_CODEC_ID_VP9, AV_CODEC_ID_AV1};
        for (auto size : {QSize(16, 16), QSize(160, 18), QSize(160, 32), QSize(1280, 176)}) {
            LiveVideoConfig config; config.width = size.width(); config.height = size.height();
            config.codec = codec; config.bitrate = 250000; config.manualKeyframes = true;
            LiveVideoEncoder encoder;
            QVERIFY2(encoder.open(config, LiveVideoEncoder::Backend::SoftwareOnly), qPrintable(encoder.error()));
            for (unsigned index = 0; index < 6; ++index) {
                const bool key = !index || index == 3 || index == 4;
                QImage image(size, QImage::Format_RGB32); image.fill(index % 2 ? Qt::red : Qt::blue);
                const uint64_t pts = 100000 + 48647 * index;
                QList<LiveEncodedFrame> output;
                QVERIFY2(encoder.encode(image, pts, key, output), qPrintable(encoder.error()));
                QCOMPARE(output.size(), 1); QCOMPARE(output.front().pts, pts); QCOMPARE(output.front().key, key);
                if (!key) continue;
                const auto& data = output.front().data;
                const uint8_t *header, *access; size_t headerSize, accessSize;
                QCOMPARE(stream_media_key_parse(reinterpret_cast<const uint8_t*>(data.constData()), data.size(),
                    &header, &headerSize, &access, &accessSize), STREAM_OK);
                auto* decoder = avcodec_alloc_context3(streamSoftwareDecoder(ids[codec]));
                auto* packet = av_packet_alloc(); auto* frame = av_frame_alloc();
                auto cleanup = qScopeGuard([&] { avcodec_free_context(&decoder); av_packet_free(&packet); av_frame_free(&frame); });
                QVERIFY(decoder && packet && frame); decoder->thread_count = 1;
                if (headerSize) {
                    decoder->extradata = static_cast<uint8_t*>(av_mallocz(headerSize + AV_INPUT_BUFFER_PADDING_SIZE));
                    QVERIFY(decoder->extradata); decoder->extradata_size = int(headerSize);
                    std::memcpy(decoder->extradata, header, headerSize);
                }
                QCOMPARE(avcodec_open2(decoder, decoder->codec, nullptr), 0);
                QCOMPARE(av_new_packet(packet, accessSize), 0);
                std::memcpy(packet->data, access, accessSize);
                QCOMPARE(avcodec_send_packet(decoder, packet), 0); QCOMPARE(avcodec_receive_frame(decoder, frame), 0);
                QCOMPARE(QSize(frame->width, frame->height), size); QCOMPARE(frame->pict_type, AV_PICTURE_TYPE_I);
            }
        }
#else
        QSKIP("FFmpeg unavailable");
#endif
    }

    void asyncStripeFifoCollectsCompleteFramesInOrder() {
        StreamStripeFifo fifo;
        using Result = StreamStripeFifo::Output;
        const auto packet = [](uint64_t pts, bool key) { return LiveEncodedFrame{QByteArray("unit"), pts, key}; };
        auto* first = fifo.append(10, 100, 90, 3);
        auto* second = fifo.append(20, 200, 190, 2);
        auto* third = fifo.append(30, 300, 290, 0);
        QVERIFY(first && second && third);
        QVERIFY(fifo.hasKey(3));
        QVERIFY(!fifo.append(40, 400, 390, 0));
        first->submitted = second->submitted = 3; third->submitted = 1;
        QCOMPARE(fifo.store(0, packet(21, false), 201), Result::UnknownPts);
        QCOMPARE(fifo.store(1, packet(30, false), 301), Result::Unsubmitted);
        QCOMPARE(fifo.store(0, packet(20, true), 201), Result::WrongKey);
        QCOMPARE(fifo.store(0, packet(20, false), 202), Result::Accepted);
        QCOMPARE(fifo.store(0, packet(20, false), 203), Result::Duplicate);
        QCOMPARE(fifo.store(1, packet(20, true), 204), Result::Accepted);
        QVERIFY(!fifo.publishable()); // Готовый второй кадр не обгоняет незаконченный первый.
        QCOMPARE(fifo.store(0, packet(10, true), 206), Result::Accepted);
        QCOMPARE(fifo.publishable(), first);
        ++first->next;
        QVERIFY(!fifo.publishable()); // Следующий готовый PTS ждёт полосу 1 первого кадра.
        QCOMPARE(fifo.store(1, packet(10, true), 205), Result::Accepted);
        QVERIFY(fifo.publishable());
        QCOMPARE(fifo.front()->capturedAt, uint64_t(90));
        QCOMPARE(fifo.front()->timing[0].encoded, uint64_t(206));
        fifo.pop();
        QVERIFY(fifo.publishable() && fifo.front()->pts == 20);
        fifo.pop();
        fifo.discard();
        QVERIFY(!fifo.publishable());
        auto* nextKey = fifo.append(40, 400, 390, 3);
        QVERIFY(nextKey && fifo.hasKey(3)); nextKey->submitted = 3;
        QCOMPARE(fifo.store(0, packet(30, false), 401), Result::Accepted);
        QVERIFY(fifo.publishable() && fifo.front()->discarded);
        QVERIFY(fifo.front()->units[0].data.isEmpty());
        fifo.pop();
        QCOMPARE(fifo.front()->pts, uint64_t(40));
    }

    void stripedHardware_data() {
        QTest::addColumn<int>("codec");
        QTest::addColumn<int>("fps");
        QTest::newRow("h264") << int(STREAM_MEDIA_H264) << 30;
        QTest::newRow("h265") << int(STREAM_MEDIA_H265) << 30;
        QTest::newRow("h264-1080p60") << int(STREAM_MEDIA_H264) << 60;
        QTest::newRow("h265-1080p60") << int(STREAM_MEDIA_H265) << 60;
    }

    void stripedHardware() {
#if defined(HAVE_STREAM_CAPTURE) && defined(HAVE_FFMPEG) && (defined(TEST_NULL_AUDIO) || defined(Q_OS_WIN))
        if (!qEnvironmentVariableIsSet("UTUN_TEST_STRIPED_GPU")) QSKIP("Set UTUN_TEST_STRIPED_GPU=1 on a supported GPU");
        QFETCH(int, codec);
        QFETCH(int, fps);
        qputenv("UTUN_STREAM_CAPTURE_FIXTURE", fps == 60 ? "usb-direct-fullhd60" : "usb-direct-hd"); trackVideoFeed = true;
        auto restore = qScopeGuard([] {
            qunsetenv("UTUN_STREAM_CAPTURE_FIXTURE"); trackVideoFeed = false;
            const std::lock_guard<std::mutex> guard(videoFeedLock); videoFeeds.clear();
        });
#ifdef TEST_NULL_AUDIO
        const auto softwareBefore = softwareOpens.load(), hardwareBefore = hardwareOpens.load();
#endif
        StreamPublishEngine engine; QTRY_COMPARE_WITH_TIMEOUT(engine.sources().size(), 1, 4000);
        StreamPublishConfig config; config.source = engine.sources().front(); config.stripes = 4;
        config.video.width = fps == 60 ? 1920 : 1280; config.video.height = fps == 60 ? 1080 : 720;
        config.video.fps = fps; config.video.bitrate = fps == 60 ? 12000000 : 8000000;
        config.video.codec = codec; config.audioInput = StreamAudioInput::None;
        QSignalSpy requests(&engine, &StreamPublishEngine::softwareEncodingRequested), errors(&engine, &StreamPublishEngine::errorOccurred);
        const auto feedCount = [] { const std::lock_guard<std::mutex> guard(videoFeedLock); return videoFeeds.size(); };
        QVERIFY(engine.start(channel, config));
        const unsigned expectedFrames = fps == 60 ? 180 : 60;
        QTRY_VERIFY_WITH_TIMEOUT(feedCount() >= expectedFrames * config.stripes || !requests.isEmpty() || !errors.isEmpty(), 8000);
        QVERIFY2(requests.isEmpty(), qPrintable(requests.isEmpty() ? QString() : requests.front().at(2).toString()));
        QVERIFY2(errors.isEmpty(), qPrintable(errors.isEmpty() ? QString() : errors.front().front().toString()));
#ifdef TEST_NULL_AUDIO
        QCOMPARE(softwareOpens.load(), softwareBefore); QVERIFY(hardwareOpens.load() > hardwareBefore);
#endif
        std::vector<VideoFeed> sent;
        { const std::lock_guard<std::mutex> guard(videoFeedLock); sent = videoFeeds; }
        const size_t frames = sent.size() / config.stripes;
        QVERIFY(frames >= expectedFrames);
        std::array<bool, 4> rotated{};
        bool delta = false;
        for (size_t frame = 0; frame < frames; ++frame) {
            const auto& first = sent[frame * config.stripes];
            unsigned keys = 0;
            for (unsigned index = 0; index < config.stripes; ++index) {
                const auto& stripe = sent[frame * config.stripes + index];
                QCOMPARE(stripe.stripe, index); QCOMPARE(stripe.pts, first.pts); QCOMPARE(stripe.fullKey, first.fullKey);
                QCOMPARE(stripe.result, 1);
                if (stripe.key) { ++keys; if (!stripe.fullKey) rotated[index] = true; }
            }
            if (frame == 0) QVERIFY(first.fullKey);
            if (first.fullKey) QCOMPARE(keys, config.stripes); else QVERIFY(keys <= 1);
            delta |= keys == 0;
        }
        QVERIFY(delta);
        QVERIFY(std::all_of(rotated.begin(), rotated.end(), [](bool seen) { return seen; }));
        const auto elapsed = sent[(frames - 1) * config.stripes].pts - sent[10 * config.stripes].pts;
        QVERIFY(elapsed > 0);
        const double outputFps = (frames - 11) * 1000000.0 / elapsed;
        QTRY_VERIFY(engine.cameraAssemblyUs() > 0);
        qInfo("striped hardware %s: %zu complete frames, steady output %.2f fps, latest camera-to-assembly %lld us",
            qPrintable(LiveVideoEncoder::codecName(codec)), frames, outputFps, (long long)engine.cameraAssemblyUs());
        QVERIFY(outputFps >= fps * 0.9);
        engine.stop(); QTRY_VERIFY_WITH_TIMEOUT(!engine.active(), 4000);
#else
        QSKIP("Desktop capture/FFmpeg fixture unavailable");
#endif
    }

    void usbEncoderBackpressure_data() {
        QTest::addColumn<unsigned>("stripes"); QTest::addColumn<int>("codec");
        for (unsigned count : {1u, 2u, 3u, 4u}) {
            QTest::newRow(qPrintable(QString::number(count))) << count << STREAM_MEDIA_H264;
            if (count > 1) QTest::newRow(qPrintable(QStringLiteral("hevc-%1").arg(count))) << count << STREAM_MEDIA_H265;
        }
    }

    void usbEncoderBackpressure() {
#if defined(HAVE_STREAM_CAPTURE) && defined(TEST_NULL_AUDIO) && defined(HAVE_FFMPEG)
        QFETCH(unsigned, stripes); QFETCH(int, codec);
        const bool hevc = codec == STREAM_MEDIA_H265;
        if (!LiveVideoEncoder::hasEncoder(hevc ? "libx265" : "libx264")) QSKIP("Software encoder unavailable");
        UsbFirstFrameGate gate; QVERIFY(gate.hold());
        qputenv("UTUN_STREAM_CAPTURE_FIXTURE", "usb-direct"); failHardware = true; trackVideoFeed = true;
        auto restore = qScopeGuard([] {
            qunsetenv("UTUN_STREAM_CAPTURE_FIXTURE"); failHardware = trackVideoFeed = false; slowVideoEncodeMs = 0;
            const std::lock_guard<std::mutex> guard(videoFeedLock); videoFeeds.clear();
        });
        auto feeds = [] { const std::lock_guard<std::mutex> guard(videoFeedLock); return videoFeeds; };
        StreamPublishEngine engine; QTRY_COMPARE_WITH_TIMEOUT(engine.sources().size(), 1, 4000);
        StreamPublishWindow window(&engine, channel);
        connect(&engine, &StreamPublishEngine::softwareEncodingRequested, &window, [&] {
            auto* dialog = window.findChild<QMessageBox*>("streamCpuConfirmation"); QVERIFY(dialog); dialog->done(QMessageBox::Yes);
        });
        auto* warning = window.findChild<QWidget*>("streamVideoWarning"); QVERIFY(warning);
        auto* icon = warning->findChild<QWidget*>("streamVideoWarningIcon"); QVERIFY(icon);
        auto* blink = warning->findChild<QTimer*>("streamVideoWarningBlink"); QVERIFY(blink);
        window.show();
        StreamPublishConfig config; config.source = engine.sources().front(); config.stripes = stripes > 1 ? stripes : 0;
        config.video.width = 160; config.video.height = 96; config.video.fps = 30; config.video.bitrate = 500000;
        config.video.codec = codec; config.audioInput = StreamAudioInput::None;
        QVERIFY(engine.start(channel, config));
        QTRY_VERIFY_WITH_TIMEOUT(gate.ready(stripes), 4000); QVERIFY(gate.marker.remove());
        QTRY_VERIFY_WITH_TIMEOUT(feeds().size() >= 4 * stripes, 5000);
        QTRY_VERIFY(engine.epoch() != 0);
        auto* assembly = window.findChild<QWidget*>("streamCameraAssembly"); QVERIFY(assembly);
        auto* assemblyValue = assembly->findChild<QLabel*>("streamCameraAssemblyValue"); QVERIFY(assemblyValue);
        auto* statusRow = window.findChild<QLayout*>("streamPublishStatusRow"); QVERIFY(statusRow);
        auto* levels = window.findChild<QWidget*>("streamMicLevelsIndicator"); QVERIFY(levels);
        QVERIFY(statusRow->indexOf(levels) >= 0);
        QCOMPARE(statusRow->indexOf(assembly), statusRow->indexOf(levels) + 1);
        auto* topLive = window.findChild<QLabel*>("streamPreviewLive"); QVERIFY(topLive && topLive->text().contains(">Live</span>"));
        if (stripes > 1) {
            const auto first = feeds().front();
            QVERIFY2(first.captureToEncode > 0 && first.captureToEncode < 150000, "stripe 0 must start before the worker releases the tail");
            QTRY_VERIFY(!assembly->isHidden());
            QVERIFY(assemblyValue->text().endsWith(QStringLiteral(" ms")));
            QCOMPARE(assembly->accessibleName(), QStringLiteral("Encoding latency: ") + assemblyValue->text());
            QVERIFY(engine.cameraAssemblyUs() > 0);
        } else QVERIFY(assembly->isHidden());
        QVERIFY(warning->isHidden()); QVERIFY(!blink->isActive());
        const auto epoch = engine.epoch();
        const auto beforeSlow = feeds().size();
        slowVideoEncodeMs = (80 + stripes - 1) / stripes;
        const bool checkWarning = !hevc && (stripes == 1 || stripes == 4);
        if (checkWarning) {
            QTRY_VERIFY_WITH_TIMEOUT(engine.videoRateWarning(), 4000);
            QVERIFY(warning->isVisible()); QVERIFY(blink->isActive());
            const auto iconWasHidden = icon->isHidden();
            QTRY_VERIFY_WITH_TIMEOUT(icon->isHidden() != iconWasHidden, 1000);
            window.hide(); QVERIFY(!blink->isActive());
            window.show(); QVERIFY(blink->isActive());
        } else QTRY_VERIFY_WITH_TIMEOUT(feeds().size() >= beforeSlow + 8 * stripes, 3000);
        QCOMPARE(engine.videoDropCounts().usbErrors, uint64_t(0));
        QVERIFY(engine.videoDropCounts().otherDrops > 0);
        const auto slowEnd = feeds().size();
        slowVideoEncodeMs = 0;
        if (checkWarning) {
            QTRY_VERIFY_WITH_TIMEOUT(!engine.videoRateWarning(), 7000);
            QVERIFY(warning->isHidden()); QVERIFY(!blink->isActive());
        }
        QCOMPARE(engine.epoch(), epoch);
        const auto sent = feeds();
        unsigned expected = 0;
        uint64_t pts = 0;
        bool skippedWholeFrame = false;
        for (size_t i = 0; i < sent.size(); ++i) {
            const auto& frame = sent[i];
            QCOMPARE(frame.result, 1); QCOMPARE(frame.revision, sent.front().revision); QCOMPARE(frame.stripe, expected);
            if (expected) QCOMPARE(frame.pts, pts);
            else {
                QVERIFY(frame.pts > pts);
                if (i > beforeSlow && i < slowEnd && frame.pts - pts >= 55000) skippedWholeFrame = true;
                pts = frame.pts;
            }
            if (stripes > 1) QCOMPARE(frame.fullKey, frame.pts == sent.front().pts);
            expected = (expected + 1) % stripes;
        }
        QVERIFY(skippedWholeFrame);
        window.close(); engine.stop(); QTRY_VERIFY_WITH_TIMEOUT(!engine.active(), 4000);
#else
        QSKIP("Desktop capture/FFmpeg fixture unavailable");
#endif
    }

    void usbCaptureInterrupted_data() {
        QTest::addColumn<bool>("overrun");
        QTest::newRow("usb-error") << false;
        QTest::newRow("decoder-overrun") << true;
    }
    void usbCaptureInterrupted() {
#if defined(HAVE_STREAM_CAPTURE) && defined(TEST_NULL_AUDIO) && defined(HAVE_FFMPEG)
        QFETCH(bool, overrun);
        if (!LiveVideoEncoder::available(LiveVideoEncoder::Backend::SoftwareOnly).contains(STREAM_MEDIA_H264)) QSKIP("H.264 unavailable");
        UsbFirstFrameGate gate; QVERIFY(gate.hold());
        qputenv("UTUN_STREAM_CAPTURE_FIXTURE", overrun ? "usb-direct-overrun" : "usb-direct-drop"); failHardware = trackVideoFeed = true;
        auto restore = qScopeGuard([] {
            qunsetenv("UTUN_STREAM_CAPTURE_FIXTURE"); failHardware = trackVideoFeed = false;
            const std::lock_guard<std::mutex> guard(videoFeedLock); videoFeeds.clear();
        });
        auto feeds = [] { const std::lock_guard<std::mutex> guard(videoFeedLock); return videoFeeds; };
        StreamPublishEngine engine; QTRY_COMPARE_WITH_TIMEOUT(engine.sources().size(), 1, 4000);
        connect(&engine, &StreamPublishEngine::softwareEncodingRequested, &engine,
            [&engine](uint64_t generation) { engine.answerSoftwareEncoding(generation, true); });
        StreamPublishConfig config; config.source = engine.sources().front(); config.stripes = 4;
        config.video.width = 160; config.video.height = 96; config.video.fps = 30; config.video.bitrate = 500000;
        config.video.codec = STREAM_MEDIA_H264; config.audioInput = StreamAudioInput::None;
        QVERIFY(engine.start(channel, config));
        QTRY_VERIFY_WITH_TIMEOUT(gate.ready(config.stripes), 4000); QVERIFY(gate.marker.remove());
        QTRY_VERIFY_WITH_TIMEOUT(feeds().size() >= 13, 4000); // Два полных кадра, одна полоса оборванного и следующий полный кадр.
        const auto sent = feeds();
        for (unsigned index = 0; index < 13; ++index) {
            const unsigned stripe = index < 9 ? index % 4 : index - 9;
            QCOMPARE(sent[index].stripe, stripe); QCOMPARE(sent[index].result, 1);
            QCOMPARE(sent[index].fullKey, index < 4);
            QCOMPARE(sent[index].revision, sent.front().revision);
        }
        QVERIFY(sent[9].pts > sent[8].pts);
        const auto drops = engine.videoDropCounts();
        QCOMPARE(drops.usbErrors, uint64_t(!overrun));
        QCOMPARE(drops.otherDrops, uint64_t(overrun));
        QVERIFY(!engine.videoRateWarning());
        engine.stop(); QTRY_VERIFY_WITH_TIMEOUT(!engine.active(), 4000);
#else
        QSKIP("Desktop capture/FFmpeg fixture unavailable");
#endif
    }

    void automaticSourceBitrate_data() {
        QTest::addColumn<int>("codec");
        QTest::newRow("h264-in-place") << int(STREAM_MEDIA_H264);
        QTest::newRow("h265-replace") << int(STREAM_MEDIA_H265);
    }
    void automaticSourceBitrate() {
#if defined(HAVE_STREAM_CAPTURE) && defined(TEST_NULL_AUDIO) && defined(HAVE_FFMPEG)
        QFETCH(int, codec);
        if (!LiveVideoEncoder::available(LiveVideoEncoder::Backend::SoftwareOnly).contains(codec)) QSKIP("Software encoder unavailable");
        qputenv("UTUN_STREAM_CAPTURE_FIXTURE", "camera"); failHardware = true;
        auto reset = qScopeGuard([] { qunsetenv("UTUN_STREAM_CAPTURE_FIXTURE"); failHardware = false; sourceRateTarget = 0; });
        StreamPublishEngine engine; QTRY_VERIFY_WITH_TIMEOUT(!engine.sources().isEmpty(), 4000);
        connect(&engine, &StreamPublishEngine::softwareEncodingRequested, &engine,
            [&engine](uint64_t generation) { engine.answerSoftwareEncoding(generation, true); });
        StreamPublishConfig config; config.audioInput = StreamAudioInput::None; config.automaticBitrate = true;
        for (const auto& source : engine.sources()) if (source.kind == StreamVideoSource::Camera) { config.source = source; break; }
        QVERIFY(!config.source.id.isEmpty()); config.video.width = 320; config.video.height = 180;
        config.video.fps = 15; config.video.bitrate = 1000000; config.video.codec = codec;
        QSignalSpy errors(&engine, &StreamPublishEngine::errorOccurred);
        QVERIFY(engine.start(channel, config));
        stream_member_state member{};
        QTRY_VERIFY_WITH_TIMEOUT(stream_member_load(inst, group, stream_address_read(inst->my_ed25519_pubkey), &member, nullptr) == STREAM_OK && member.published, 5000);
        QVERIFY(gui_stream_open(220, channel, inst->my_ed25519_pubkey, member.source.source_epoch));
        auto viewer = qScopeGuard([] { gui_stream_stop(220); });
        StreamRecord video; QVERIFY(record(220, StreamRecordKind::Opened, video)); QVERIFY(record(220, StreamRecordKind::Video, video));
        const uint32_t revision = video.format.revision; const uint64_t pts = video.pts; const unsigned opened = softwareOpens;
        sourceRateTarget = 800000;
        bool advanced = false; QElapsedTimer elapsed; elapsed.start();
        while (elapsed.elapsed() < 6000) {
            if (gui_stream_pull(220, video, 0, true, 60000000) && video.kind == StreamRecordKind::Video && video.pts > pts + 1500000) {
                advanced = true; break;
            }
            QTest::qWait(1);
        }
        QVERIFY(advanced); QVERIFY(errors.isEmpty()); QVERIFY(engine.config().automaticBitrate);
        QCOMPARE(engine.config().video.bitrate, 1000000);
        if (codec == STREAM_MEDIA_H264) { QCOMPARE(video.format.revision, revision); QCOMPARE(softwareOpens.load(), opened); }
        else { QVERIFY(video.format.revision > revision); QVERIFY(softwareOpens.load() > opened); }
        config.automaticBitrate = false; QVERIFY(engine.reconfigure(config));
        QTRY_VERIFY(!engine.config().automaticBitrate); QCOMPARE(engine.config().video.bitrate, 1000000);
        gui_stream_stop(220); viewer.dismiss(); engine.stop(); QTRY_VERIFY_WITH_TIMEOUT(!engine.active(), 4000);
#else
        QSKIP("Capture/FFmpeg fixture unavailable");
#endif
    }
    void localCameraPreviewLifecycle() {
#if defined(HAVE_STREAM_CAPTURE) && defined(TEST_NULL_AUDIO)
        auto* sound = SoundManager::instance(); QVERIFY(sound->init()); sound->setDevices({}, {});
        auto shutdownSound = qScopeGuard([sound] { sound->shutdown(); });
        qputenv("UTUN_STREAM_CAPTURE_FIXTURE", "camera");
        captureDiagnostics.clear(); debug_set_log_hook(captureLifecycleLog);
        auto restore = qScopeGuard([] { qunsetenv("UTUN_STREAM_CAPTURE_FIXTURE"); debug_set_log_hook(nullptr); captureDiagnostics.clear(); });
        StreamPublishEngine engine; QTRY_COMPARE_WITH_TIMEOUT(engine.sources().size(), 4, 4000);
        StreamPublishWindow controls(&engine, channel);
        auto* vad = controls.findChild<QComboBox*>("streamMicVad"); QVERIFY(vad && vad->currentIndex() == 0);
        auto* db = controls.findChild<QSpinBox*>("streamMicVadDb"); QVERIFY(db);
        QCOMPARE(db->minimum(), 0); QCOMPARE(db->maximum(), 60); QCOMPARE(db->value(), 15);
        auto* vadStart = controls.findChild<QSpinBox*>("streamMicVadStart"); QVERIFY(vadStart);
        auto* vadHold = controls.findChild<QSpinBox*>("streamMicVadHold"); QVERIFY(vadHold);
        QCOMPARE(vadStart->value(), 60); QCOMPARE(vadHold->value(), 50);
        QSignalSpy settings(&controls, &StreamPublishWindow::settingsChanged);
        vad->setCurrentIndex(int(StreamGateMode::Silero)); db->setValue(27); vadStart->setValue(45);
        QCOMPARE(vadHold->maximum(), 45); QCOMPARE(vadHold->value(), 45); vadHold->setValue(40);
        QCOMPARE(engine.micVadSetting(), 27); QVERIFY(!settings.isEmpty());
        const auto json = QJsonDocument::fromJson(settings.last().front().toString().toUtf8()).object();
        QCOMPARE(json.value("mic_gate_mode").toInt(), int(StreamGateMode::Silero)); QCOMPARE(json.value("mic_vad_db").toInt(), 27);
        QCOMPARE(json.value("mic_vad_start").toInt(), 45); QCOMPARE(json.value("mic_vad_hold").toInt(), 40);
        auto requestCount = [] {
            return std::count_if(captureDiagnostics.cbegin(), captureDiagnostics.cend(),
                [](const QString& line) { return line.contains("capture request generation="); });
        };
        const auto opens = captureOpens.load(), encodes = audioEncodes.load();
        const auto hardware = hardwareOpens.load(), software = softwareOpens.load();
        stream_member_state before{}; QCOMPARE(stream_member_load(inst, group, stream_address_read(inst->my_ed25519_pubkey), &before, nullptr), STREAM_OK);
        QVERIFY(!before.published); QCOMPARE(requestCount(), 0);
        QSignalSpy errors(&engine, &StreamPublishEngine::errorOccurred), frames(&engine, &StreamPublishEngine::previewVideoChanged);
        auto image = [&] { return engine.previewFrame().value<QImage>(); };
        controls.show();
        QTRY_COMPARE(captureOpens.load(), opens + 1);
        QTRY_VERIFY(engine.micVadState() != StreamVadState::Unavailable);
        auto* band = controls.findChild<QWidget*>("streamAecBandIndicator"); QVERIFY(band && band->isVisible());
        auto* aboveBand = band->findChild<QLabel*>("streamAecBandAboveNoise"); QVERIFY(aboveBand);
        auto* deltaBand = band->findChild<QLabel*>("streamAecBandDelta"); QVERIFY(deltaBand && deltaBand->isVisible());
        auto* bandGraph = band->findChild<QWidget*>("streamAecBandGraph"); QVERIFY(bandGraph && bandGraph->isVisible());
        const auto curveColumns = [bandGraph](bool delta) {
            const auto graph = bandGraph->grab().toImage();
            int columns = 0;
            for (int x = graph.width() / 4; x < graph.width(); ++x) for (int y = 0; y < graph.height(); ++y) {
                const auto c = graph.pixelColor(x, y);
                const bool drawn = delta ? c.green() - c.red() > 30 && c.green() - c.blue() > 12 :
                    c.red() - c.green() > 20 && c.green() - c.blue() > 25;
                if (drawn) { ++columns; break; }
            }
            return columns;
        };
        const auto isNumericDb = [](const QLabel* field) {
            const auto report = field->text();
            bool ok = false;
            if (report.endsWith(QStringLiteral(" dB"))) QLocale().toDouble(report.left(report.size() - 3), &ok);
            return ok;
        };
        auto* settingsMenu = menu(controls, "streamExtraSettings"); QVERIFY(settingsMenu);
        auto* resetQuiet = settingsMenu->findChild<QAction*>("streamAecNoiseReset");
        QVERIFY(resetQuiet && settingsMenu->actions().contains(resetQuiet) && resetQuiet->isEnabled());
        QVERIFY(!band->findChild<QToolButton*>("streamAecNoiseReset"));
        QTRY_VERIFY(engine.aecBandReading() && isNumericDb(aboveBand));
        QTRY_VERIFY(isNumericDb(deltaBand) && curveColumns(true) > 6);
        resetQuiet->trigger();
        QVERIFY(engine.aecBandReading() && !engine.aecBandReading()->aboveNoiseDb10 && aboveBand->text().endsWith(QChar(0x2014)));
        QVERIFY(isNumericDb(deltaBand) && curveColumns(true) > 6); // История зелёной линии остаётся.
        QTRY_VERIFY(engine.aecBandReading() && engine.aecBandReading()->aboveNoiseDb10 && isNumericDb(aboveBand));
        const auto firstBand = engine.aecBandReading(); QVERIFY(firstBand && !firstBand->live);
        QTRY_VERIFY(engine.aecBandReading().value_or(StreamAecBandReading{}).endUs > firstBand->endUs);
        auto* recognition = controls.findChild<QWidget*>("streamMicVadRecognition"); QVERIFY(recognition && recognition->isVisible());
        auto* statusRow = controls.findChild<QLayout*>("streamPublishStatusRow"); QVERIFY(statusRow);
        auto* streamState = controls.findChild<QLabel*>("streamPublishState"); QVERIFY(streamState && streamState->isHidden());
        auto* levels = controls.findChild<QWidget*>("streamMicLevelsIndicator"); QVERIFY(levels && levels->isHidden());
        QVERIFY(statusRow->indexOf(levels) == 0 && statusRow->indexOf(streamState) > 0);
        auto* probability = recognition->findChild<QLabel*>("streamMicVadProbability"); QVERIFY(probability);
        auto* thresholds = recognition->findChild<QLabel*>("streamMicVadThresholds"); QVERIFY(thresholds);
        auto* decision = recognition->findChild<QLabel*>("streamMicVadDecision"); QVERIFY(decision);
        auto* state = recognition->findChild<QLabel*>("streamMicVadState"); QVERIFY(state);
        auto* levelsState = levels->findChild<QWidget*>("streamMicLevelsState"); QVERIFY(levelsState);
        auto* levelsName = levels->findChild<QLabel*>(); QVERIFY(levelsName && levelsName->text() == QStringLiteral("By levels"));
        const auto dotColor = [levelsState] { const auto dot = levelsState->grab().toImage(); return dot.pixelColor(dot.rect().center()); };
        QTRY_VERIFY(engine.micVadReading() && probability->text().endsWith('%'));
        QVERIFY(thresholds->text().contains("45%") && thresholds->text().contains("40%"));
        vadStart->setValue(65);
        QTRY_VERIFY(thresholds->text().contains("65%"));
        vad->setCurrentIndex(int(StreamGateMode::Off));
        QTRY_VERIFY(!engine.micVadReading() && probability->text().endsWith(QChar(0x2014)));
        QVERIFY(engine.aecBandReading());
        vad->setCurrentIndex(int(StreamGateMode::Levels));
        QVERIFY(db->isEnabled() && !vadStart->isEnabled());
        resetQuiet->trigger(); // Пока нет новой оценки тишины, уровень не выполнен и кружок серый.
        QTRY_VERIFY(!recognition->isVisible() && levelsName->isVisible() && !levelsState->toolTip().isEmpty());
        QVERIFY(levelsState->isVisible() && !state->isVisible() && !decision->isVisible());
        QCOMPARE(dotColor(), QColor(128, 128, 128));
        QVERIFY(!levelsState->toolTip().isEmpty() && levelsState->accessibleName() == levelsState->toolTip());
        QVERIFY(!thresholds->isVisible());
        vad->setCurrentIndex(int(StreamGateMode::Silero)); QTRY_VERIFY(engine.micVadReading().has_value());
        QTRY_VERIFY(!levelsState->isVisible() && state->isVisible() && decision->isVisible() && thresholds->isVisible());
        QTRY_VERIFY_WITH_TIMEOUT(!image().isNull(), 3000); QCOMPARE(image().pixelColor(10, 10), QColor(Qt::red));
        const auto firstFrame = frames.size(); QTRY_VERIFY(frames.size() > firstFrame + 1);
        auto* cameraTest = controls.findChild<QToolButton*>("streamCameraLatencyTest"); QVERIFY(cameraTest && cameraTest->isEnabled());
        auto* testPattern = controls.findChild<QWidget*>("cameraLatencyStimulus"); QVERIFY(testPattern && !testPattern->isVisible());
        const auto initialRequests = requestCount();
        auto* cameraPreview = controls.findChild<VideoRenderWidget*>("streamCameraPreview"); QVERIFY(cameraPreview);
        QSignalSpy diagnosticPaint(cameraPreview, &VideoRenderWidget::taggedPreviewPainted);
        cameraTest->click(); QTRY_VERIFY(testPattern->isVisible()); QVERIFY(cameraTest->isChecked());
        QTRY_VERIFY(cameraPreview->isVisible() && cameraPreview->grab().toImage().pixelColor(cameraPreview->rect().center()) == Qt::red);
        QCOMPARE(diagnosticPaint.size(), 0); // Даже калибровка не подменяет штатное превью.
        QTest::keyClick(&controls, Qt::Key_Escape);
        QTRY_VERIFY(!testPattern->isVisible()); QVERIFY(controls.isVisible() && !cameraTest->isChecked());
        QCOMPARE(requestCount(), initialRequests);
        QVERIFY(!engine.active() && !engine.running()); QCOMPARE(engine.group(), QString());
        QCOMPARE(captureOpens.load(), opens + 1); QCOMPARE(audioEncodes.load(), encodes);
        QCOMPARE(hardwareOpens.load(), hardware); QCOMPARE(softwareOpens.load(), software);
        stream_member_state local{}; QCOMPARE(stream_member_load(inst, group, stream_address_read(inst->my_ed25519_pubkey), &local, nullptr), STREAM_OK);
        QCOMPARE(local.version, before.version); QVERIFY(!local.published);
        AudioCaptureLease lease; QVERIFY(lease.acquire()); lease.release();
        choose(menu(controls, "streamVideoSource"), 1);
        QTRY_VERIFY(!image().isNull() && image().pixelColor(10, 10) == QColor(Qt::blue));
        choose(menu(controls, "streamVideoResolution"), QSize(320, 180));
        QTRY_COMPARE(image().size(), QSize(320, 180));
        choose(menu(controls, "streamAudioSource"), QVariant());
        QTRY_VERIFY(engine.captureReleased());
        QVERIFY(!engine.micVadReading() && !recognition->isVisible());
        QVERIFY(!engine.aecBandReading() && !band->isVisible());
        QVERIFY(!resetQuiet->isEnabled());
        connect(&engine, &StreamPublishEngine::softwareEncodingRequested, &controls, [&](uint64_t) {
            auto* question = controls.findChild<QMessageBox*>("streamCpuConfirmation"); QVERIFY(question); question->done(QMessageBox::Yes);
        });
        auto* start = controls.findChild<QPushButton*>("streamStart"); QVERIFY(start && start->isEnabled());
        const auto requests = requestCount();
        QTRY_VERIFY(cameraTest->isEnabled()); cameraTest->click(); QVERIFY(testPattern->isVisible());
        start->click(); QVERIFY(!testPattern->isVisible() && !cameraTest->isVisible());
        QTRY_VERIFY_WITH_TIMEOUT(([&] {
            stream_member_state member{};
            return stream_member_load(inst, group, stream_address_read(inst->my_ed25519_pubkey), &member, nullptr) == STREAM_OK && member.published;
        })(), 5000);
        stream_member_state published{};
        QCOMPARE(stream_member_load(inst, group, stream_address_read(inst->my_ed25519_pubkey), &published, nullptr), STREAM_OK);
        QVERIFY(gui_stream_open(219, channel, inst->my_ed25519_pubkey, published.source.source_epoch));
        auto viewer = qScopeGuard([] { gui_stream_stop(219); });
        StreamRecord video; QVERIFY(record(219, StreamRecordKind::Opened, video)); QVERIFY(record(219, StreamRecordKind::Video, video));
        const auto firstPts = video.pts;
        QCOMPARE(requestCount(), requests); QVERIFY(engine.running());
        controls.close(); QVERIFY(engine.running());
        QVERIFY(record(219, StreamRecordKind::Video, video)); QVERIFY(video.pts > firstPts);
        controls.show();
        start->click(); QTRY_VERIFY_WITH_TIMEOUT(!engine.active(), 4000);
        QTRY_VERIFY(!image().isNull() && image().pixelColor(10, 10) == QColor(Qt::blue));
        const auto stoppedFrames = frames.size(); QTRY_VERIFY(frames.size() > stoppedFrames + 1);
        QCOMPARE(requestCount(), requests); QCOMPARE(captureOpens.load(), opens + 1); QCOMPARE(audioEncodes.load(), encodes);
        auto* capture = engine.findChild<VideoCapture*>(); QVERIFY(capture);
        QSignalSpy closed(capture, &VideoCapture::stopped);
        controls.close(); QVERIFY(capture->closing()); QVERIFY(!engine.previewFrame().isValid());
        controls.show(); // Новое открытие до завершения прежнего worker: захват откладывается до stopped.
        QTRY_VERIFY_WITH_TIMEOUT(!image().isNull(), 3000); QVERIFY(closed.size() >= 1);
        QCOMPARE(image().pixelColor(10, 10), QColor(Qt::blue)); QCOMPARE(requestCount(), requests + 1);
        controls.close(); QTRY_VERIFY_WITH_TIMEOUT(!capture->closing(), 3000); QVERIFY(!engine.previewFrame().isValid());
        QVERIFY(errors.isEmpty());
        DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "[PASS] local camera and microphone preview: no actor/encoder, audio selection, reused video, stop/close/reopen");

        controls.show(); choose(menu(controls, "streamAudioSource"), QString());
        QTRY_VERIFY(engine.micVadReading().has_value());
        MicCaptureDsp::setStages(0);
        const auto restoreStages = qScopeGuard([] { MicCaptureDsp::setStages(voice_dsp::MicPreset); });
        vad->setCurrentIndex(int(StreamGateMode::Levels));
        {
            silentMicrophone = true;
            auto restoreMicPcm = qScopeGuard([] { silentMicrophone = false; });
            resetQuiet->trigger(); QTest::qWait(650);
            QTRY_VERIFY(engine.aecBandReading().value_or(StreamAecBandReading{}).aboveNoiseDb10 == 0);
            QTRY_VERIFY(engine.micVadState() == StreamVadState::Reduced);
            QTRY_COMPARE(dotColor(), QColor(128, 128, 128));
        }
        QTRY_VERIFY(engine.aecBandReading().value_or(StreamAecBandReading{}).aboveNoiseDb10.value_or(0) > 300);
        QTRY_VERIFY(engine.micVadState() == StreamVadState::Speech);
        QTRY_COMPARE(dotColor(), QColor(53, 180, 111));
        QVERIFY(!decision->isVisible());
        QTRY_VERIFY(curveColumns(false) > 6 && curveColumns(true) > 6);
        QTest::qWait(120); // Дать гейту полностью открыться перед проверкой выдержки.
        {
            silentMicrophone = true;
            auto restoreMicPcm = qScopeGuard([] { silentMicrophone = false; });
            QTRY_COMPARE(dotColor(), QColor(223, 164, 52));
            QTRY_VERIFY(!decision->isVisible());
        }
        QTRY_COMPARE(dotColor(), QColor(53, 180, 111));
        const auto previewOpens = captureOpens.load();
        start->click(); QTRY_VERIFY(engine.running());
        QTRY_VERIFY(engine.aecBandReading().value_or(StreamAecBandReading{}).live);
        QTRY_VERIFY(engine.aecBandReading().value_or(StreamAecBandReading{}).aboveNoiseDb10.value_or(0) > 300);
        QTRY_VERIFY(engine.micVadState() == StreamVadState::Speech);
        QTRY_VERIFY(engine.epoch() != 0);
        const auto generation = engine.epoch();
        const auto speech = [&] { return engine.speechActivity(channel, generation, stream_latency_now()); };
        QTRY_VERIFY(speech().duration_us >= 100000 && speech().active);
        QCOMPARE(captureOpens.load(), previewOpens);
        QCOMPARE(engine.speechActivity(channel, generation ^ 1, stream_latency_now()).last_us, uint64_t(0));
        engine.setMuted(true); QVERIFY(!engine.micVadReading());
        QVERIFY(!speech().active); QVERIFY(speech().last_us > 0);
        QVERIFY(!engine.aecBandReading());
        engine.stop(); QTRY_VERIFY_WITH_TIMEOUT(!engine.active(), 4000);
        vad->setCurrentIndex(int(StreamGateMode::Silero));
        QTRY_VERIFY(engine.micVadReading().has_value());
        controls.close(); QTRY_VERIFY(!engine.micVadReading());
#else
        QSKIP("Camera preview fixture requires capture and null audio");
#endif
    }
    void highCameraPublishesNear60Fps() {
#if defined(HAVE_STREAM_CAPTURE) && defined(TEST_NULL_AUDIO)
        if (!LiveVideoEncoder::available(LiveVideoEncoder::Backend::SoftwareOnly).contains(STREAM_MEDIA_H264)) QSKIP("H.264 unavailable");
        qputenv("UTUN_STREAM_CAPTURE_FIXTURE", "camera-fast"); failHardware = true;
        auto restore = qScopeGuard([] { qunsetenv("UTUN_STREAM_CAPTURE_FIXTURE"); failHardware = false; });
        StreamPublishEngine engine; QTRY_VERIFY(!engine.sources().isEmpty());
        StreamPublishWindow controls(&engine, channel);
        QSignalSpy saved(&controls, &StreamPublishWindow::settingsChanged);
        connect(&engine, &StreamPublishEngine::softwareEncodingRequested, &controls, [&] {
            auto* question = controls.findChild<QMessageBox*>("streamCpuConfirmation"); QVERIFY(question); question->done(QMessageBox::Yes);
        });
        controls.show();
        auto* fpsMenu = menu(controls, "streamVideoFps");
        choose(menu(controls, "streamVideoCodec"), STREAM_MEDIA_H264);
        choose(menu(controls, "streamAudioSource"), QVariant());
        choose(fpsMenu, 90);
        QVERIFY(!saved.isEmpty());
        QCOMPARE(QJsonDocument::fromJson(saved.last().first().toString().toUtf8()).object().value("fps").toInt(), 90);
        auto* start = controls.findChild<QPushButton*>("streamStart"); QVERIFY(start && start->isEnabled()); start->click();
        stream_member_state member{};
        QTRY_VERIFY_WITH_TIMEOUT(stream_member_load(inst, group, stream_address_read(inst->my_ed25519_pubkey), &member, nullptr) == STREAM_OK
            && member.published, 5000);
        const auto epoch = member.source.source_epoch;
        QVERIFY(gui_stream_open(217, channel, inst->my_ed25519_pubkey, epoch));
        auto viewer = qScopeGuard([] { gui_stream_stop(217); });
        StreamRecord video;
        QVERIFY(record(217, StreamRecordKind::Opened, video)); QVERIFY(record(217, StreamRecordKind::Video, video));
        const auto firstRevision = video.format.revision;
        auto outputRate = [&](uint32_t minimumRevision) {
            uint64_t first = 0, last = 0;
            int count = 0; QElapsedTimer clock; clock.start();
            while (clock.elapsed() < 4500) {
                if (gui_stream_pull(217, video, 0, true, 60000000) && video.kind == StreamRecordKind::Video
                    && video.format.revision >= minimumRevision) {
                    if (last && video.pts <= last) return 0.0;
                    if (!count) first = video.pts;
                    last = video.pts; ++count;
                    if (last - first >= 1000000) return (count - 1) * 1000000.0 / (last - first);
                } else QTest::qWait(1);
            }
            return 0.0;
        };
        const auto normal = outputRate(firstRevision);
        qInfo("camera 90 FPS, viewer %.2f FPS", normal); QVERIFY(normal >= 53 && normal <= 62);
        QCOMPARE(engine.config().video.fps, 60); QCOMPARE(engine.config().inputFps(), 90);
        choose(fpsMenu, 480);
        const auto faster = outputRate(firstRevision + 1);
        qInfo("camera 480 FPS, viewer %.2f FPS", faster); QVERIFY(faster >= 53 && faster <= 62);
        QCOMPARE(engine.config().video.fps, 60); QCOMPARE(engine.config().inputFps(), 480);
        for (int target : {25, 15}) {
            const auto revision = video.format.revision;
            choose(fpsMenu, target);
            const auto rate = outputRate(revision + 1);
            qInfo("camera 30 FPS, target %d FPS, viewer %.2f FPS", target, rate);
            QVERIFY(std::abs(rate - target) < 2);
            QCOMPARE(engine.config().inputFps(), 30);
            QCOMPARE(engine.config().video.fps, target);
        }
        QCOMPARE(engine.epoch(), epoch);
        controls.close(); engine.stop(); QTRY_VERIFY_WITH_TIMEOUT(!engine.active(), 4000);
#else
        QSKIP("Desktop camera fixture unavailable");
#endif
    }

    void cameraOutputFpsMenu() {
#ifdef HAVE_STREAM_CAPTURE
        qputenv("UTUN_STREAM_CAPTURE_FIXTURE", "usb-direct-100");
        const auto reset = qScopeGuard([] { qunsetenv("UTUN_STREAM_CAPTURE_FIXTURE"); });
        StreamPublishEngine engine;
        QTRY_VERIFY(!engine.sources().isEmpty());
        QString saved;
        {
            StreamPublishWindow window(&engine, channel);
            auto* rates = menu(window, "streamVideoFps");
            QCOMPARE(chosen(rates).toInt(), 30);
            int marked = 0;
            for (auto* action : choices(rates)) {
                if (action->data().toInt() > 60) continue;
                QVERIFY(action->isEnabled());
                QVERIFY(action->text().contains("100"));
                ++marked;
            }
            QCOMPARE(marked, 6);
            QSignalSpy settings(&window, &StreamPublishWindow::settingsChanged);
            choose(rates, 25);
            QVERIFY(!settings.isEmpty());
            saved = settings.last().front().toString();
            QCOMPARE(QJsonDocument::fromJson(saved.toUtf8()).object().value("fps").toInt(), 25);
        }
        StreamPublishWindow reopened(&engine, channel, nullptr, saved);
        QCOMPARE(chosen(menu(reopened, "streamVideoFps")).toInt(), 25);
#else
        QSKIP("Camera capture unavailable");
#endif
    }

    void usbJpegDecoderSettings() {
        QVERIFY(!StreamPublishConfig{}.usbFpsPriority);
        QVERIFY(!VideoCaptureConfig{}.usbFpsPriority);
#ifdef TEST_USB_GPU_VIDEO
        qputenv("UTUN_STREAM_CAPTURE_FIXTURE", "gpu-mjpeg");
        const auto reset = qScopeGuard([] { qunsetenv("UTUN_STREAM_CAPTURE_FIXTURE"); });
        StreamPublishEngine engine;
        QTRY_VERIFY(!engine.sources().isEmpty());
        QString saved;
        {
            StreamPublishWindow window(&engine, channel, nullptr, QStringLiteral("{\"usb_fps_priority\":true}"));
            auto* priority = window.findChild<QCheckBox*>("streamUsbFpsPriority");
            QVERIFY(priority && !priority->isChecked());
            auto* decoder = window.findChild<QComboBox*>("streamUsbJpegDecoder");
            QVERIFY(decoder && !decoder->isHidden() && decoder->isEnabled());
            QCOMPARE(decoder->count(), 2);
            QVERIFY(decoder->currentData().toBool());
            QSignalSpy settings(&window, &StreamPublishWindow::settingsChanged);
            decoder->setCurrentIndex(decoder->findData(false));
            QCOMPARE(settings.size(), 1);
            saved = settings.last().front().toString();
            const auto json = QJsonDocument::fromJson(saved.toUtf8()).object();
            QCOMPARE(json.value("usb_hardware_jpeg"), QJsonValue(false));
            QVERIFY(!json.contains("usb_fps_priority"));
        }
        StreamPublishWindow reopened(&engine, channel, nullptr, saved);
        auto* decoder = reopened.findChild<QComboBox*>("streamUsbJpegDecoder");
        QVERIFY(decoder && !decoder->isHidden() && !decoder->currentData().toBool());
        QSignalSpy settings(&reopened, &StreamPublishWindow::settingsChanged);
        decoder->setCurrentIndex(decoder->findData(true));
        QCOMPARE(settings.size(), 1);
        const auto json = QJsonDocument::fromJson(settings.last().front().toString().toUtf8()).object();
        QCOMPARE(json.value("usb_hardware_jpeg"), QJsonValue(true));
#else
        QSKIP("USB GPU publication backend unavailable");
#endif
    }

    void usbPreviewStartStop() {
#if defined(TEST_USB_GPU_VIDEO) && defined(TEST_NULL_AUDIO)
        qputenv("UTUN_STREAM_CAPTURE_FIXTURE", "gpu-mjpeg");
        qputenv("UTUN_TEST_USB_SINGLE_OPEN", "1");
        trackVideoFeed = true;
        const auto cleanup = qScopeGuard([] {
            qunsetenv("UTUN_STREAM_CAPTURE_FIXTURE"); qunsetenv("UTUN_TEST_USB_SINGLE_OPEN");
            trackVideoFeed = false;
            const std::lock_guard guard(videoFeedLock); videoFeeds.clear();
        });
        StreamPublishEngine engine;
        const auto release = qScopeGuard([&] { UsbPublishCameraFixture::releaseAfterFailure(engine); });
        QTRY_VERIFY(!engine.sources().isEmpty());
        StreamPublishConfig cfg; cfg.source = engine.sources().first(); cfg.audioInput = StreamAudioInput::None;
        cfg.video.width = 1920; cfg.video.height = 1080; cfg.setInputFps(60);
        cfg.video.codec = STREAM_MEDIA_H264; cfg.video.bitrate = 12000000; cfg.automaticBitrate = false;
        cfg.video.backend = QStringLiteral("libx264");
        QSignalSpy errors(&engine, &StreamPublishEngine::errorOccurred);
        connect(&engine, &StreamPublishEngine::softwareEncodingRequested, &engine,
            [&](quint64 ticket) { engine.answerSoftwareEncoding(ticket, true); });
        int frames = 0, resets = 0;
        connect(&engine, &StreamPublishEngine::previewVideoChanged, &engine, [&](const QVariant& image) {
            if (image.isValid()) ++frames; else if (frames) ++resets;
        });
        engine.setPreview(true, cfg);
        QTRY_VERIFY(frames >= 3);
        for (bool hardware : {false, true}) {
            cfg.usbHardwareJpeg = hardware;
            cfg.stripes = hardware ? 0 : 4;
            const auto sent = [] { const std::lock_guard guard(videoFeedLock); return videoFeeds.size(); };
            const auto baseline = sent();
            const auto preview = frames;
            QElapsedTimer clock; clock.start();
            QVERIFY(engine.start(channel, cfg));
            QVERIFY(engine.previewFrame().isValid());
            QTRY_VERIFY_WITH_TIMEOUT(sent() > baseline + 4 && frames > preview, 6000);
            const auto first = clock.restart();
            engine.stop();
            QVERIFY(engine.previewFrame().isValid());
            QTRY_VERIFY_WITH_TIMEOUT(!engine.active(), 1200);
            const auto stopped = clock.elapsed();
            const int last = frames;
            QTRY_VERIFY(frames > last + 2);
            QCOMPARE(resets, 0); QVERIFY(errors.isEmpty());
            qInfo("USB retained media=%d startup_to_5_units_ms=%lld stop_ms=%lld frames=%d", hardware, (long long)first, (long long)stopped, frames);
        }
#else
        QSKIP("USB worker fixture unavailable");
#endif
    }
    void usbGpuPublication_data() {
        QTest::addColumn<int>("codec"); QTest::addColumn<unsigned>("stripes"); QTest::addColumn<bool>("cpu");
        const bool noHardware = qEnvironmentVariableIsSet("UTUN_TEST_NO_HW");
        for (const int codec : {1,2}) for (const unsigned n : {0,1,2,3,4}) {
            if (noHardware && codec == 1 && !n) continue; // Целый H.264 уже проверяет cpu-fallback.
            const QByteArray mode = QByteArray::number(codec) + '-' + QByteArray::number(n);
            const QByteArray label = noHardware ? "cpu-auto-" + mode : mode;
            QTest::newRow(label.constData()) << codec << n << noHardware;
        }
        QTest::newRow("cpu-fallback") << 1 << 0u << true;
    }
    void usbGpuPublication() {
#if defined(TEST_USB_GPU_VIDEO)
        if (!qEnvironmentVariableIsSet("UTUN_TEST_GPU_SECONDS")) QSKIP("Set UTUN_TEST_GPU_SECONDS for the hardware publication test");
        QFETCH(int, codec); QFETCH(unsigned, stripes); QFETCH(bool, cpu);
        const QByteArray physical = qgetenv("UTUN_TEST_USB_SOURCE");
        const auto id = physical.isEmpty() ? QByteArray("uvc-usb:fixture-jpeg") : physical;
        if (physical.isEmpty()) qputenv("UTUN_STREAM_CAPTURE_FIXTURE", "gpu-mjpeg");
        remoteUsbSession = false; debug_set_log_hook(observeUsbSession);
        const auto streamDebug = g_debug_config.category_levels[DEBUG_CATEGORY_STREAM];
        debug_set_category_level(DEBUG_CATEGORY_STREAM, DEBUG_LEVEL_WARN);
        trackVideoFeed = true;
        const auto reset = qScopeGuard([&]{
            qunsetenv("UTUN_STREAM_CAPTURE_FIXTURE"); trackVideoFeed = false; debug_set_log_hook(nullptr);
            debug_set_category_level(DEBUG_CATEGORY_STREAM,streamDebug);
            const std::lock_guard guard(videoFeedLock); videoFeeds.clear();
        });
        StreamPublishEngine engine;
        const auto source = [&]{
            for (const auto& candidate : engine.sources()) if (candidate.id.startsWith(id)) return candidate;
            return StreamVideoSource{};
        };
        QTRY_VERIFY_WITH_TIMEOUT(!source().id.isEmpty(),6000);
        StreamPublishConfig cfg; cfg.source = source(); cfg.audioInput = StreamAudioInput::None;
        cfg.video.width=1920; cfg.video.height=1080; cfg.video.codec=codec;
        const auto requestedFps = qEnvironmentVariableIntValue("UTUN_TEST_USB_FPS");
        cfg.setInputFps(requestedFps > 0 ? requestedFps : 60);
        cfg.video.bitrate=12000000; cfg.automaticBitrate=false; cfg.stripes=stripes;
        cfg.usbFpsPriority = !qEnvironmentVariableIsSet("UTUN_TEST_USB_AUTO_EXPOSURE");
        if (cpu && !qEnvironmentVariableIsSet("UTUN_TEST_NO_HW")) cfg.video.backend = QStringLiteral("libx264");
        unsigned requests = 0, previews = 0, reduced = 0;
        connect(&engine, &StreamPublishEngine::softwareEncodingRequested, &engine, [&](quint64 ticket){
            ++requests; engine.answerSoftwareEncoding(ticket, true);
        });
        connect(&engine, &StreamPublishEngine::previewVideoChanged, &engine, [&](const QVariant& v) {
            const auto image = v.value<QImage>();
            if (!image.isNull()) ++previews;
            if (image.size() == QSize(960,540)) ++reduced;
        });
        const auto feeds = [] { std::lock_guard guard(videoFeedLock); return videoFeeds.size(); };
        auto releaseCapture = qScopeGuard([&] {
            if (QTest::currentTestFailed()) UsbPublishCameraFixture::releaseAfterFailure(engine);
        });
        engine.setPreview(true,cfg);
        QVERIFY(engine.start(channel,cfg));
        QTRY_VERIFY_WITH_TIMEOUT(feeds() >= 5*std::max(1u,stripes) && previews > 1,12000);
        if (!physical.isEmpty() && qEnvironmentVariableIsSet("UTUN_TEST_USB_CONTROLS")) {
            QTRY_VERIFY(engine.cameraControlsAvailable(cfg.source.id));
            QTest::qWait(1000); // Проверяем состояние после запуска сенсора, а не только немедленный ответ SET_CUR.
            CameraControlResult snapshot;
            quint64 completed = 0;
            const auto response = connect(&engine, &StreamPublishEngine::cameraControlsReceived, this,
                [&](quint64 ticket, const CameraControlResult& result) { completed = ticket; snapshot = result; });
            auto disconnectControls = qScopeGuard([&] { disconnect(response); });
            auto ticket = engine.requestCameraControls(cfg.source.id); QVERIFY(ticket);
            QTRY_COMPARE_WITH_TIMEOUT(completed, ticket, 3000);
            QVERIFY(snapshot.error.isEmpty()); QVERIFY(!snapshot.controls.empty());
            CameraControl brightness;
            for (const auto& c : snapshot.controls) {
                qInfo("USB_CONTROL id=%u label=%s value=%d range=%d..%d step=%d writable=%d", c.id, qPrintable(c.label),
                    c.value, c.minimum, c.maximum, c.step, int(c.writable));
                if (c.label == "Brightness" && c.accepts(c.value)) brightness = c;
            }
            if (brightness.id) {
                ticket = engine.requestCameraControls(cfg.source.id, brightness.id, brightness.value); QVERIFY(ticket);
                QTRY_COMPARE_WITH_TIMEOUT(completed, ticket, 3000);
                QVERIFY(snapshot.error.isEmpty());
                QVERIFY(std::any_of(snapshot.controls.cbegin(), snapshot.controls.cend(), [&](const CameraControl& c) {
                    return c.id == brightness.id && c.value == brightness.value;
                }));
            }
        }
        const bool soak = qEnvironmentVariableIsSet("UTUN_TEST_USB_SOAK");
        CameraControl exposure;
        quint64 controlTicket = 0;
        int exposureChanges = 0, rateChanges = 0;
        CameraControlResult controlReply;
        const auto changed = connect(&engine, &StreamPublishEngine::cameraControlsReceived, &engine,
            [&](quint64 ticket, const CameraControlResult& result) {
                if (ticket != controlTicket) return;
                controlReply = result; controlTicket = 0;
            });
        auto disconnectChanged = qScopeGuard([&] { disconnect(changed); });
        if (soak) {
            QVERIFY(!physical.isEmpty() && cfg.usbFpsPriority && codec == STREAM_MEDIA_H265);
            QTRY_VERIFY(engine.cameraControlsAvailable(cfg.source.id));
            controlTicket = engine.requestCameraControls(cfg.source.id);
            QVERIFY(controlTicket);
            QTRY_VERIFY(!controlTicket);
            QVERIFY2(controlReply.error.isEmpty(), qPrintable(controlReply.error));
            for (const auto& c : controlReply.controls) if (c.unit == CameraControlUnit::Exposure100us) exposure = c;
            QVERIFY(exposure.accepts(exposure.value) && exposure.value > exposure.minimum);
        }
        const auto before = feeds();
        const auto initialPreviews = previews, initialReduced = reduced;
        const auto drops = engine.videoDropCounts();
        QElapsedTimer duration; duration.start();
        const int runMs = 1000*std::clamp(qEnvironmentVariableIntValue("UTUN_TEST_GPU_SECONDS"),1,3600);
        while (duration.elapsed() < runMs) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 2);
            uasync_poll(ua,0); QThread::msleep(1);
            if (!soak) continue;
            QVERIFY2(controlReply.error.isEmpty(), qPrintable(controlReply.error));
            if (duration.elapsed() >= 2300 + rateChanges * 300000) {
                QCOMPARE(engine.config().video.bitrate, cfg.video.bitrate);
                cfg.video.bitrate = rateChanges % 2 ? 12000000 : 12200000;
                QVERIFY(engine.reconfigure(cfg));
                qInfo("USB_SOAK bitrate=%d time_ms=%lld", cfg.video.bitrate, (long long)duration.elapsed());
                ++rateChanges;
            }
            if (duration.elapsed() >= 7000 + exposureChanges * 150000) {
                QVERIFY(!controlTicket);
                const int low = exposure.minimum + ((exposure.value - exposure.minimum) / exposure.step / 4) * exposure.step;
                const auto value = exposureChanges % 2 ? exposure.value : low;
                controlTicket = engine.requestCameraControls(cfg.source.id, exposure.id, value);
                QVERIFY(controlTicket);
                qInfo("USB_SOAK exposure_100us=%d time_ms=%lld", value, (long long)duration.elapsed());
                ++exposureChanges;
            }
        }
        if (soak) {
            QVERIFY(!controlTicket && controlReply.error.isEmpty());
            QCOMPARE(engine.config().video.bitrate, cfg.video.bitrate);
        }
        const auto after = feeds();
        const auto totals = engine.videoDropCounts();
        QVERIFY(after > before);
        const bool remote = remoteUsbSession.load();
        QCOMPARE(remote, !cpu);
        qInfo("USB_GPU_PREVIEW codec=%d stripes=%u duration_ms=%lld frames=%u reduced=%u", codec, stripes,
            (long long)duration.elapsed(), previews-initialPreviews, reduced-initialReduced);
        if (physical.isEmpty() && remote) QVERIFY(reduced > initialReduced);
        if (cpu) QCOMPARE(reduced, 0u);
        size_t duringPause = 0;
        if (remote) {
            // Ядро fixture работает в этом потоке. Обслуживаем сеть, удерживая только GUI event loop.
            QElapsedTimer paused; paused.start();
            while (paused.elapsed() < 300) { uasync_poll(ua,0); QThread::msleep(1); }
            duringPause = feeds()-after;
            QVERIFY2(duringPause > std::max(1u,stripes)*2, "GPU stream depends on GUI acknowledgments");
        }
        if (cpu) QCOMPARE(requests,1u);
        QTest::qWait(100);
        {
            const std::lock_guard guard(videoFeedLock);
            const auto admitted = std::count_if(videoFeeds.begin()+before, videoFeeds.begin()+after, [](const VideoFeed& feed){ return feed.result == 1; });
            if (requestedFps > 0) {
                uint64_t first = 0, last = 0;
                unsigned frames = 0;
                for (auto i = before; i < after; ++i) {
                    const auto& feed = videoFeeds[i];
                    if (feed.stripe || feed.result != 1) continue;
                    if (!frames) first = feed.pts;
                    else QVERIFY(feed.pts > last);
                    last = feed.pts; ++frames;
                }
                QVERIFY(frames > 1);
                const double actual = (frames - 1) * 1000000.0 / (last - first);
                qInfo("USB_FPS input=%d target=%d delivered=%.2f frames=%u", cfg.inputFps(), cfg.video.fps, actual, frames);
                QVERIFY(actual <= cfg.video.fps * 1.05 + 1);
            }
            qInfo("USB_GPU_PUBLICATION codec=%d stripes=%u cpu_requests=%u access_units=%llu during_gui_pause=%llu usb_errors=%llu other_drops=%llu admitted_units=%llu",
                codec,stripes,requests,(unsigned long long)(after-before),(unsigned long long)duringPause,
                (unsigned long long)(totals.usbErrors-drops.usbErrors),(unsigned long long)(totals.otherDrops-drops.otherDrops),(unsigned long long)admitted);
            for (unsigned index = 0; index < std::max(1u,stripes); ++index) {
                std::vector<uint64_t> ages;
                for (auto i=before; i<after; ++i) if (videoFeeds[i].stripe == index && videoFeeds[i].result == 1 && videoFeeds[i].ageUs)
                    ages.push_back(videoFeeds[i].ageUs);
                if (ages.empty()) continue;
                std::sort(ages.begin(),ages.end());
                qInfo("USB_GPU_AGE codec=%d stripes=%u index=%u samples=%zu capture_to_admission_p50_us=%llu p95_us=%llu",
                    codec,stripes,index,ages.size(),(unsigned long long)ages[ages.size()/2],(unsigned long long)ages[ages.size()*95/100]);
            }
        }
        if (remote && codec == STREAM_MEDIA_H264 && stripes == 4) {
            uint32_t previous;
            size_t changeAt;
            {
                const std::lock_guard guard(videoFeedLock);
                previous = videoFeeds.back().revision;
                changeAt = videoFeeds.size();
            }
            const auto dropsAtChange = engine.videoDropCounts();
            const auto epoch = engine.epoch();
            cfg.video.bitrate += 200000;
            const auto fullKeyAfterChange = [&] {
                const std::lock_guard guard(videoFeedLock);
                unsigned mask = 0;
                uint64_t pts = 0;
                for (auto i = videoFeeds.rbegin(); i != videoFeeds.rend() && i->revision > previous; ++i) {
                    if (i->result != 1 || !i->fullKey) continue;
                    if (pts != i->pts) { pts = i->pts; mask = 0; }
                    mask |= 1u << i->stripe;
                    if (mask == (1u << stripes)-1) return true;
                }
                return false;
            };
            bool confirmed = false, premature = false;
            const auto update = connect(&engine, &StreamPublishEngine::configurationChanged, &engine, [&] {
                if (engine.config().video.bitrate != cfg.video.bitrate) return;
                confirmed = true;
                premature |= !fullKeyAfterChange();
            });
            const auto disconnectUpdate = qScopeGuard([&]{ disconnect(update); });
            QVERIFY(engine.reconfigure(cfg));
            QTRY_VERIFY_WITH_TIMEOUT(fullKeyAfterChange(), 10000);
            QTRY_VERIFY(confirmed);
            QVERIFY(!premature);
            QCOMPARE(engine.epoch(), epoch);
            // Считаем потери и после первого KEY, пока драйвер освобождает все прежние сессии.
            const auto switched = feeds();
            QTRY_VERIFY_WITH_TIMEOUT(feeds() >= switched + 12*stripes, 3000);
            const auto dropsAfterChange = engine.videoDropCounts();
            const std::lock_guard guard(videoFeedLock);
            uint64_t previousPts = videoFeeds[changeAt - 1].pts, maxGap = 0, afterGap = 0;
            unsigned continued = 0, updated = 0;
            for (size_t i = changeAt; i < videoFeeds.size(); ++i) {
                const auto& feed = videoFeeds[i];
                if (feed.result != 1 || feed.stripe) continue;
                auto& gap = updated ? afterGap : maxGap;
                gap = std::max(gap, feed.pts - previousPts);
                previousPts = feed.pts;
                if (feed.revision > previous) ++updated;
                else { QVERIFY(!updated); ++continued; }
            }
            QVERIFY(updated >= 12);
            qInfo("USB_GPU_BITRATE continued_frames=%u max_pts_gap_us=%llu other_drops=%llu updated_frames=%u post_key_max_gap_us=%llu",
                continued, (unsigned long long)maxGap, (unsigned long long)(dropsAfterChange.otherDrops - dropsAtChange.otherDrops),
                updated, (unsigned long long)afterGap);
        }
        if (remote && qEnvironmentVariableIsSet("UTUN_TEST_USB_JPEG_SWITCH")) {
            const auto epoch = engine.epoch();
            const auto units = std::max(1u, stripes);
            for (const bool hardware : {false, true}) {
                remoteUsbSession = false;
                QSignalSpy confirmed(&engine, &StreamPublishEngine::configurationChanged);
                cfg.usbHardwareJpeg = hardware;
                QVERIFY(engine.reconfigure(cfg));
                QTRY_VERIFY_WITH_TIMEOUT(!confirmed.isEmpty(), 10000);
                const auto expected = hardware ? QSize(960, 540) : QSize(cfg.video.width, cfg.video.height);
                QTRY_COMPARE_WITH_TIMEOUT(engine.previewFrame().value<QImage>().size(), expected, 5000);
                const auto first = feeds();
                QTRY_VERIFY_WITH_TIMEOUT(feeds() >= first + 5 * units, 5000);
                QCOMPARE(engine.epoch(), epoch);
                QCOMPARE(engine.config().usbHardwareJpeg, hardware);
                QCOMPARE(remoteUsbSession.load(), hardware);
                QCOMPARE(requests, 0u);
                qInfo("USB_JPEG_SWITCH gpu=%d codec=%d stripes=%u epoch=%llu", hardware, codec, stripes, (unsigned long long)epoch);
            }
        }
        engine.setPreview(false,cfg); engine.stop();
        QTRY_VERIFY_WITH_TIMEOUT(!engine.active(),6000);
        QVERIFY(engine.captureReleased());
#else
        QSKIP("USB GPU publication backend unavailable");
#endif
    }

    void usbGpuBitrateRejected() {
#if defined(TEST_USB_GPU_VIDEO) && defined(HAVE_FFMPEG) && defined(TEST_NULL_AUDIO)
        if (!qEnvironmentVariableIsSet("UTUN_TEST_GPU_SECONDS")) QSKIP("Hardware publication test");
        qputenv("UTUN_TEST_REJECT_USB_BITRATE","1"); qputenv("UTUN_STREAM_CAPTURE_FIXTURE","gpu-mjpeg");
        trackVideoFeed = true; remoteUsbSession = false; debug_set_log_hook(observeUsbSession);
        const auto reset = qScopeGuard([&]{
            qunsetenv("UTUN_TEST_REJECT_USB_BITRATE"); qunsetenv("UTUN_STREAM_CAPTURE_FIXTURE");
            trackVideoFeed = false; debug_set_log_hook(nullptr);
            const std::lock_guard guard(videoFeedLock); videoFeeds.clear();
        });
        StreamPublishEngine engine;
        QSignalSpy errors(&engine,&StreamPublishEngine::errorOccurred), requests(&engine,&StreamPublishEngine::softwareEncodingRequested);
        QTRY_VERIFY(!engine.sources().empty());
        StreamPublishConfig cfg; cfg.source = engine.sources().front(); cfg.audioInput = StreamAudioInput::None;
        cfg.video.width=1920; cfg.video.height=1080; cfg.setInputFps(60); cfg.stripes=1;
        cfg.video.codec=STREAM_MEDIA_H264; cfg.video.bitrate=12000000; cfg.automaticBitrate=false;
        const auto keys = [] {
            std::lock_guard guard(videoFeedLock);
            return std::count_if(videoFeeds.begin(),videoFeeds.end(),[](auto& f){return f.result == 1 && f.fullKey;});
        };
        QVERIFY(engine.start(channel,cfg));
        QTRY_VERIFY_WITH_TIMEOUT(remoteUsbSession && keys() >= 1,8000);
        const auto epoch = engine.epoch();
        cfg.video.bitrate = 12200000;
        QVERIFY(engine.reconfigure(cfg));
        QTRY_COMPARE_WITH_TIMEOUT(errors.size(), 1, 6000);
        QCOMPARE(engine.config().video.bitrate, 12000000);
        QTRY_VERIFY_WITH_TIMEOUT(keys() >= 3,3000);
        QCOMPARE(engine.epoch(), epoch);
        QVERIFY(engine.running()); QVERIFY(requests.empty());
        engine.stop(); QTRY_VERIFY_WITH_TIMEOUT(!engine.active(),6000);
#else
        QSKIP("USB GPU publication backend unavailable");
#endif
    }

    void usbGpuFrameCancellation_data() {
        QTest::addColumn<bool>("backlog");
        QTest::newRow("broken-uvc") << false;
        QTest::newRow("unstarted-backlog") << true;
    }
    void usbGpuFrameCancellation() {
#ifdef TEST_USB_GPU_VIDEO
        if (!qEnvironmentVariableIsSet("UTUN_TEST_GPU_SECONDS")) QSKIP("Hardware publication test");
        QFETCH(bool, backlog);
        const char* fault = backlog ? "UTUN_TEST_USB_BACKLOG" : "UTUN_TEST_USB_GAPS";
        qputenv(fault,"1"); qputenv("UTUN_STREAM_CAPTURE_FIXTURE","gpu-mjpeg");
        trackVideoFeed = true; remoteUsbSession = false; usbFaultStage = 0; debug_set_log_hook(observeUsbSession);
        const auto reset = qScopeGuard([&]{
            qunsetenv(fault); qunsetenv("UTUN_STREAM_CAPTURE_FIXTURE");
            trackVideoFeed = false; debug_set_log_hook(nullptr);
            const std::lock_guard guard(videoFeedLock); videoFeeds.clear();
        });
        StreamPublishEngine engine;
        QTRY_VERIFY(!engine.sources().empty());
        StreamPublishConfig cfg; cfg.source = engine.sources().front(); cfg.audioInput = StreamAudioInput::None;
        cfg.video.width=1920; cfg.video.height=1080; cfg.setInputFps(60); cfg.stripes=2;
        cfg.video.codec=STREAM_MEDIA_H264; cfg.video.bitrate=12000000; cfg.automaticBitrate=false;
        QVERIFY(engine.start(channel,cfg));
        // Отделяем прогрев до кадра 60. Обрывы на кадрах 120 и 168, затем ждём полный оборот плановых KEY.
        const bool started = QTest::qWaitFor([] { return usbFaultStage == 1; }, 5000);
        const auto warmup = engine.videoDropCounts();
        size_t first;
        {
            std::lock_guard guard(videoFeedLock);
            first = videoFeeds.size();
        }
        const bool finished = started && QTest::qWaitFor([] { return usbFaultStage == 2; }, 5000);
        const auto drops = engine.videoDropCounts();
        engine.stop(); QTRY_VERIFY_WITH_TIMEOUT(!engine.active(),6000);
        qInfo("USB_GPU_FAULT warmup_units=%zu warmup_drops=%llu measured_drops=%llu usb_errors=%llu", first,
            (unsigned long long)warmup.otherDrops, (unsigned long long)(drops.otherDrops-warmup.otherDrops), (unsigned long long)drops.usbErrors);
        QVERIFY(started && first); QVERIFY(finished); QVERIFY(remoteUsbSession);
        QCOMPARE(warmup.usbErrors, 0u);
        QCOMPARE(drops.usbErrors, backlog ? 0u : 3u);
        if (backlog) QVERIFY(drops.otherDrops > warmup.otherDrops);
        else QCOMPARE(drops.otherDrops, warmup.otherDrops);
        {
            std::lock_guard guard(videoFeedLock);
            uint64_t previous = 0, topPts = 0, lastKey = 0;
            unsigned gaps = 0, keys = 0, topParts = 0, rolling = 0;
            for (size_t i = 0; i < videoFeeds.size(); ++i) {
                const auto& unit = videoFeeds[i];
                QCOMPARE(unit.result,1);
                if (unit.key && !unit.fullKey) {
                    if (lastKey) QVERIFY(unit.pts - lastKey >= 500000);
                    QCOMPARE(unit.stripe, rolling % 2);
                    ++rolling; lastKey = unit.pts;
                }
                if (!unit.stripe) { ++topParts; topPts = unit.pts; continue; }
                QCOMPARE(unit.pts,topPts);
                if (backlog && i >= first && previous && unit.pts - previous > 200000) ++gaps; // После пачки снова идут полные кадры.
                if (!backlog && i >= first && previous && unit.pts - previous != 1000000/60) {
                    QCOMPARE(unit.pts - previous, 2u*(1000000/60));
                    QCOMPARE(topParts,2u); // Издатель уже принял верхнюю полосу повреждённого кадра.
                    QVERIFY(!unit.fullKey); // Опоры синхронны, полный KEY не нужен.
                    ++gaps;
                } else QCOMPARE(topParts,1u);
                if (unit.fullKey) ++keys;
                previous = unit.pts; topParts = 0;
            }
            qInfo("USB_GPU_RECOVERY incomplete=%u full_keys=%u rolling_keys=%u", gaps, keys, rolling);
            QCOMPARE(gaps, backlog ? 1u : 2u);
            QCOMPARE(keys, 1u); // Только стартовый полный KEY.
            if (!backlog) QVERIFY(rolling >= 5);
        }
#else
        QSKIP("USB GPU publication backend unavailable");
#endif
    }

    void usbGpuRecovery_data() {
        QTest::addColumn<bool>("crash");
        QTest::newRow("worker-exit") << true;
        QTest::newRow("jpeg-without-restarts") << false;
    }
    void usbGpuRecovery() {
#ifdef TEST_USB_GPU_VIDEO
        if (!qEnvironmentVariableIsSet("UTUN_TEST_GPU_SECONDS")) QSKIP("Hardware publication test");
        QFETCH(bool, crash);
        // На стенде сбой инициируется извне после сообщения о сохранении экспозиции.
        const auto physical = crash && qEnvironmentVariableIsSet("UTUN_TEST_USB_EXTERNAL_CRASH") ? qgetenv("UTUN_TEST_USB_SOURCE") : QByteArray();
        const char* fault = crash ? "UTUN_TEST_JPEG_CRASH" : "UTUN_TEST_JPEG_NO_RESTART";
        if (physical.isEmpty()) { qputenv(fault,"1"); qputenv("UTUN_STREAM_CAPTURE_FIXTURE","gpu-mjpeg"); }
        usbExposureRecovered = false;
        trackVideoFeed = true; remoteUsbSession = usbWorkerRestarted = usbRawRequired = false;
        debug_set_log_hook(observeUsbSession);
        const auto reset = qScopeGuard([&]{
            qunsetenv(fault); qunsetenv("UTUN_STREAM_CAPTURE_FIXTURE"); trackVideoFeed = false; debug_set_log_hook(nullptr);
            const std::lock_guard guard(videoFeedLock); videoFeeds.clear();
        });
        StreamPublishEngine engine;
        QSignalSpy errors(&engine,&StreamPublishEngine::errorOccurred), requests(&engine,&StreamPublishEngine::softwareEncodingRequested);
        StreamPublishConfig cfg;
        const auto selectSource = [&] {
            for (const auto& source : engine.sources()) if (physical.isEmpty() || source.id == physical) {
                cfg.source = source; return true;
            }
            return false;
        };
        QTRY_VERIFY(selectSource());
        cfg.audioInput = StreamAudioInput::None;
        cfg.video.width=1920; cfg.video.height=1080; cfg.setInputFps(60); cfg.stripes = crash ? 0 : 2;
        if (!physical.isEmpty()) { cfg.video.codec = STREAM_MEDIA_H265; cfg.stripes = 4; cfg.usbFpsPriority = true; }
        auto releaseCapture = qScopeGuard([&] {
            if (QTest::currentTestFailed()) UsbPublishCameraFixture::releaseAfterFailure(engine);
        });
        QVERIFY(engine.start(channel,cfg));
        QTRY_VERIFY_WITH_TIMEOUT(crash ? usbWorkerRestarted.load() : usbRawRequired.load(),10000);
        if (!physical.isEmpty()) QVERIFY(usbExposureRecovered.load());
        const auto admitted = [] {
            std::lock_guard guard(videoFeedLock); return std::count_if(videoFeeds.begin(),videoFeeds.end(),[](auto& f){return f.result == 1;});
        };
        auto before = admitted();
        QTRY_VERIFY_WITH_TIMEOUT(admitted() > before+15,8000);
        if (crash) QVERIFY(remoteUsbSession);
        QVERIFY(errors.empty()); QVERIFY(requests.empty()); QVERIFY(engine.running());
        engine.stop(); QTRY_VERIFY_WITH_TIMEOUT(!engine.active(),6000);
#else
        QSKIP("USB GPU publication backend unavailable");
#endif
    }

    void usbGpuSourceSwitch() {
#if defined(TEST_USB_GPU_VIDEO) && defined(HAVE_STREAM_OBS)
        if (!qEnvironmentVariableIsSet("UTUN_TEST_GPU_SECONDS")) QSKIP("Hardware publication test");
        qputenv("UTUN_STREAM_CAPTURE_FIXTURE","gpu-mjpeg"); trackVideoFeed = true;
        remoteUsbSession = false; debug_set_log_hook(observeUsbSession);
        const auto reset = qScopeGuard([]{
            qunsetenv("UTUN_STREAM_CAPTURE_FIXTURE"); trackVideoFeed = false; debug_set_log_hook(nullptr);
            const std::lock_guard guard(videoFeedLock); videoFeeds.clear();
        });
        const QString endpoint = StreamObsInput::endpoint() + QStringLiteral("-test-") + QString::number(QCoreApplication::applicationPid());
        StreamPublishEngine engine(nullptr, endpoint);
        connect(&engine, &StreamPublishEngine::softwareEncodingRequested, &engine,
            [&engine](quint64 ticket){ engine.answerSoftwareEncoding(ticket, true); });
        QSignalSpy errors(&engine,&StreamPublishEngine::errorOccurred);
        StreamObsFixture obs(endpoint);
        QTRY_VERIFY(engine.obsAvailable() && !engine.sources().empty());
        StreamPublishConfig camera; camera.source = engine.sources().front(); camera.audioInput = StreamAudioInput::None;
        camera.video.width=1920; camera.video.height=1080; camera.setInputFps(60);
        auto fromObs = camera;
        fromObs.source = {StreamVideoSource::Obs, QStringLiteral("OBS"), QByteArray("obs"), QSize(320,180), {}};
        fromObs.video.width=320; fromObs.video.height=180; fromObs.video.fps=30;
        // На RX 480 активный AMF-контекст другого процесса может занять аппаратный энкодер на всё время подготовки.
        // В этой проверке исходный OBS кодирует CPU, чтобы проверить именно переход на GPU внутри USB worker.
        fromObs.video.backend = QStringLiteral("libx264");
        QVERIFY(engine.start(channel,fromObs));
        const auto admitted = [](unsigned revision) {
            std::lock_guard guard(videoFeedLock);
            return std::count_if(videoFeeds.begin(),videoFeeds.end(),[&](auto& f){return f.result == 1 && f.revision == revision;});
        };
        QTRY_VERIFY_WITH_TIMEOUT(admitted(1) > 5,8000);
        auto epoch = engine.epoch();
        QVERIFY(engine.reconfigure(camera));
        QTRY_VERIFY_WITH_TIMEOUT(remoteUsbSession && admitted(2) > 5,10000);
        camera.video.bitrate += 200000;
        QVERIFY(engine.reconfigure(camera)); QTRY_VERIFY_WITH_TIMEOUT(admitted(3) > 5,10000);
        QVERIFY(engine.reconfigure(fromObs)); QTRY_VERIFY_WITH_TIMEOUT(admitted(4) > 5,10000);
        QCOMPARE(engine.epoch(),epoch); QVERIFY(errors.empty()); QVERIFY(!obs.protocolError);
        engine.stop(); QTRY_VERIFY_WITH_TIMEOUT(!engine.active(),6000);
#else
        QSKIP("USB GPU and OBS backends required");
#endif
    }

    void camera60HasNoSecondPacer() {
#if defined(HAVE_STREAM_CAPTURE) && defined(TEST_NULL_AUDIO) && defined(HAVE_FFMPEG)
        if (!LiveVideoEncoder::hasEncoder("libx264")) QSKIP("Software H.264 encoder unavailable");
        qputenv("UTUN_STREAM_CAPTURE_FIXTURE", "usb-direct-60");
        failHardware = trackVideoFeed = true;
        // Кодирование ощутимо дольше нуля, но с запасом укладывается в период камеры.
        slowVideoEncodeMs = 6;
        cameraPaceReports = cameraPaceWaits = 0;
        const auto videoLevel = g_debug_config.category_levels[DEBUG_CATEGORY_VIDEO];
        debug_set_category_level(DEBUG_CATEGORY_VIDEO, DEBUG_LEVEL_DEBUG);
        debug_set_log_hook(observeCameraPace);
        const auto restore = qScopeGuard([videoLevel] {
            qunsetenv("UTUN_STREAM_CAPTURE_FIXTURE"); failHardware = trackVideoFeed = false; slowVideoEncodeMs = 0;
            debug_set_log_hook(nullptr); debug_set_category_level(DEBUG_CATEGORY_VIDEO, videoLevel);
            const std::lock_guard<std::mutex> guard(videoFeedLock); videoFeeds.clear();
        });
        const auto feeds = [] {
            const std::lock_guard<std::mutex> guard(videoFeedLock);
            return std::count_if(videoFeeds.begin(), videoFeeds.end(), [](const auto& f) { return f.result == 1; });
        };
        StreamPublishEngine engine;
        QTRY_COMPARE_WITH_TIMEOUT(engine.sources().size(), 1, 4000);
        connect(&engine, &StreamPublishEngine::softwareEncodingRequested, &engine,
            [&engine](uint64_t generation) { engine.answerSoftwareEncoding(generation, true); });
        unsigned captured = 0;
        connect(&engine, &StreamPublishEngine::previewVideoChanged, &engine, [&] { ++captured; });
        StreamPublishConfig config; config.source = engine.sources().front(); config.audioInput = StreamAudioInput::None;
        config.video.width = 160; config.video.height = 96; config.video.fps = 60; config.video.codec = STREAM_MEDIA_H264;
        config.automaticBitrate = false;
        QVERIFY(engine.start(channel, config));
        QTRY_VERIFY_WITH_TIMEOUT(feeds() >= 10, 5000);
        const auto initialCapture = captured;
        const auto initialFeeds = feeds();
        const auto epoch = engine.epoch();
        QTest::qWait(1600);
        const auto input = captured - initialCapture;
        const auto output = feeds() - initialFeeds;
        qInfo("USB Direct 60 FPS without stripes: capture=%u admitted=%lld", input, static_cast<long long>(output));
        QVERIFY(input >= 80);
        QVERIFY(output >= input - 5);
        QVERIFY(cameraPaceReports > 0);
        QCOMPARE(cameraPaceWaits.load(), 0u);
        QCOMPARE(engine.epoch(), epoch);
        QVERIFY(!engine.videoRateWarning());
        engine.stop(); QTRY_VERIFY_WITH_TIMEOUT(!engine.active(), 4000);
#else
        QSKIP("Desktop camera fixture unavailable");
#endif
    }

    void encoderInputFpsUsesTwoSecondWindow() {
        StreamInputFrameRate rate;
        for (uint64_t interval = 0; interval < 20; ++interval)
            for (unsigned frame = 0; frame < 6; ++frame) rate.add(interval * 100000 + frame * 16000);
        const uint64_t end = 2000000;
        QCOMPARE(rate.fps(end - 1), 57.0);
        QCOMPARE(rate.fps(end), 60.0);
        rate.add(end);
        QCOMPARE(rate.fps(end + 99999), 60.0);
        QCOMPARE(rate.fps(end + 100000), 57.5);
        QCOMPARE(rate.fps(4100000), 0.0);
        rate.reset(); QCOMPARE(rate.fps(end), 0.0);
    }

    void compactPublishSignal() {
        StreamPublishEngine engine;
        StreamPublishWindow window(&engine, channel);
        window.show();
        auto* stats = window.findChild<QLabel*>("streamPublishStats");
        auto* usb = window.findChild<QLabel*>("streamUsbLoss");
        auto* dropped = window.findChild<QLabel*>("streamOtherLoss");
        auto* retransmits = window.findChild<QLabel*>("streamRetransmits");
        auto* state = window.findChild<QLabel*>("streamPublishState");
        auto* warning = window.findChild<QWidget*>("streamVideoWarning");
        QVERIFY(stats && usb && dropped && retransmits && state && warning);
        QVERIFY(warning->isHidden() && state->isHidden());
        QVERIFY(!window.findChild<QWidget*>("streamObsStats"));
        stream_publisher_status sample{};
        sample.total_bytes = 123456;
        sample.inflight_bytes = 2048;
        sample.retransmits = 1007;
        emit engine.telemetryChanged(sample);
        QCOMPARE(stats->text(), QStringLiteral("0.0 Mbit/s 0.0fps QP— 123KB"));
        QCOMPARE(usb->text(), QStringLiteral("0"));
        QCOMPARE(dropped->text(), QStringLiteral("0"));
        QCOMPARE(retransmits->text(), QStringLiteral("007"));
        QCOMPARE(usb->toolTip(), QStringLiteral("Frames lost in USB capture"));
        QCOMPARE(dropped->toolTip(), QStringLiteral("Other dropped frames"));
        QCOMPARE(retransmits->toolTip(), QStringLiteral("ETCP retransmissions"));
        window.resize(window.minimumWidth(), window.height());
        QTRY_VERIFY(stats->contentsRect().width() >= stats->fontMetrics().horizontalAdvance(stats->text()));
        auto* previous = stats;
        for (auto* counter : {usb, dropped, retransmits}) {
            QVERIFY(counter->isVisible());
            QVERIFY(counter->contentsRect().left() > 0);
            QVERIFY(counter->geometry().left() > previous->geometry().right());
            QVERIFY(std::abs(counter->geometry().center().y() - stats->geometry().center().y()) <= 1);
            QVERIFY(counter->contentsRect().width() >= counter->fontMetrics().horizontalAdvance(counter->text()));
            previous = counter;
        }
        QVERIFY(stats->toolTip().contains(QStringLiteral("Inflight: 2.0 KiB")));
        emit engine.stateChanged(QStringLiteral("Starting"));
        emit engine.errorOccurred(QStringLiteral("First line\nExtra detail"));
        QTRY_VERIFY(!warning->isHidden());
        QVERIFY(state->isVisible());
        QCOMPARE(state->text(), QStringLiteral("Starting"));
        QTRY_VERIFY(std::abs(warning->geometry().center().y() - state->geometry().center().y()) <= 3);
        QVERIFY(warning->geometry().center().y() > stats->geometry().center().y());
        QVERIFY(warning->toolTip().contains(QStringLiteral("First line<br>Extra detail")));
        emit engine.stateChanged(QStringLiteral("Live"));
        QVERIFY(state->isHidden());
    }
    void cameraSettingsDuringPreviewAndPublication() {
#if defined(HAVE_STREAM_CAPTURE) && defined(TEST_NULL_AUDIO) && (defined(Q_OS_WIN) || defined(Q_OS_LINUX))
        if (LiveVideoEncoder::available(LiveVideoEncoder::Backend::SoftwareOnly).isEmpty()) QSKIP("Software encoder unavailable");
        qputenv("UTUN_STREAM_CAPTURE_FIXTURE", "camera");
        auto restore = qScopeGuard([] { qunsetenv("UTUN_STREAM_CAPTURE_FIXTURE"); });
        StreamPublishEngine engine; QTRY_COMPARE_WITH_TIMEOUT(engine.sources().size(), 4, 4000);
        StreamPublishWindow controls(&engine, channel);
        auto* action = controls.findChild<QAction*>("streamCameraSettings"); QVERIFY(action); QVERIFY(!action->isEnabled());
        controls.show();
        QTRY_VERIFY(action->isEnabled()); action->trigger();
        QPointer<QWidget> panel = controls.findChild<QWidget*>("streamCameraControlsDialog"); QVERIFY(panel && panel->isVisible());
        auto focus = [&]() -> QSlider* { return panel ? panel->findChild<QSlider*>("cameraControl_2") : nullptr; };
        QTRY_VERIFY(focus() && !focus()->isEnabled());
        auto* automatic = panel->findChild<QCheckBox*>("cameraControl_1"); QVERIFY(automatic && automatic->isChecked());
        automatic->click(); QTRY_VERIFY(focus() && focus()->isEnabled());
        focus()->setValue(8);
        auto pixel = [&] { const auto frame = engine.previewFrame().value<QImage>(); return frame.isNull() ? QColor() : frame.pixelColor(10, 10); };
        QTRY_COMPARE(pixel(), QColor(Qt::green));
        QTRY_VERIFY(focus() && focus()->isEnabled());
        QCOMPARE(focus()->value(), 8);

        choose(menu(controls, "streamAudioSource"), QVariant());
        connect(&engine, &StreamPublishEngine::softwareEncodingRequested, &controls, [&] {
            auto* question = controls.findChild<QMessageBox*>("streamCpuConfirmation"); QVERIFY(question); question->done(QMessageBox::Yes);
        });
        auto* start = controls.findChild<QPushButton*>("streamStart"); QVERIFY(start && start->isEnabled()); start->click();
        stream_member_state member{};
        QTRY_VERIFY_WITH_TIMEOUT(stream_member_load(inst, group, stream_address_read(inst->my_ed25519_pubkey), &member, nullptr) == STREAM_OK
            && member.published, 5000);
        const auto epoch = member.source.source_epoch;
        QVERIFY(gui_stream_open(218, channel, inst->my_ed25519_pubkey, epoch));
        auto viewer = qScopeGuard([] { gui_stream_stop(218); });
        StreamRecord video; QVERIFY(record(218, StreamRecordKind::Opened, video)); QVERIFY(record(218, StreamRecordKind::Video, video));
        const auto revision = video.format.revision;
        const auto pts = video.pts;
        QTRY_VERIFY(action->isEnabled()); action->trigger();
        panel = controls.findChild<QWidget*>("streamCameraControlsDialog"); QVERIFY(panel && panel->isVisible());
        QTRY_VERIFY(focus() && focus()->isEnabled()); QCOMPARE(focus()->value(), 8);
        QSignalSpy frames(&engine, &StreamPublishEngine::previewVideoChanged);
        focus()->setValue(4);
        QTRY_COMPARE(pixel(), QColor(Qt::red));
        QTRY_VERIFY(focus() && focus()->isEnabled()); QVERIFY(!frames.isEmpty());
        QVERIFY(record(218, StreamRecordKind::Video, video)); QVERIFY(video.pts > pts); QCOMPARE(video.format.revision, revision);
        QCOMPARE(engine.epoch(), epoch); QVERIFY(engine.running());
        QCOMPARE(focus()->value(), 4);
        choose(menu(controls, "streamVideoSource"), 1);
        QTRY_VERIFY(!panel); QTRY_COMPARE(pixel(), QColor(Qt::blue));
        controls.close(); engine.stop(); QTRY_VERIFY_WITH_TIMEOUT(!engine.active(), 4000);
#else
        QSKIP("Desktop camera fixture unavailable");
#endif
    }
    void localCameraPreviewFailure() {
#ifdef HAVE_STREAM_CAPTURE
        qputenv("UTUN_STREAM_CAPTURE_FIXTURE", "camera");
        auto restore = qScopeGuard([] { qunsetenv("UTUN_STREAM_CAPTURE_FIXTURE"); });
        StreamPublishEngine engine; QTRY_COMPARE_WITH_TIMEOUT(engine.sources().size(), 4, 4000);
        StreamPublishWindow controls(&engine, channel); controls.show();
        QTRY_VERIFY_WITH_TIMEOUT(engine.previewFrame().isValid(), 3000);
        QSignalSpy errors(&engine, &StreamPublishEngine::errorOccurred);
        choose(menu(controls, "streamVideoSource"), 2);
        QTRY_COMPARE_WITH_TIMEOUT(errors.size(), 1, 3000);
        QVERIFY(errors.front().front().toString().contains("Camera connection error"));
        QVERIFY(!engine.active() && !engine.running() && !engine.previewFrame().isValid());
        QTest::qWait(300); QCOMPARE(errors.size(), 1); // Ошибка preview не запускает бесконечный повтор.
        choose(menu(controls, "streamVideoSource"), 0);
        QTRY_VERIFY_WITH_TIMEOUT(engine.previewFrame().isValid(), 3000);
        QCOMPARE(engine.previewFrame().value<QImage>().pixelColor(10, 10), QColor(Qt::red));
        choose(menu(controls, "streamVideoSource"), 3); // Выбор экрана до Start не открывает захват/portal.
        QVERIFY(!engine.previewFrame().isValid() && !engine.active());
        controls.close();
#else
        QSKIP("Capture unavailable");
#endif
    }
    void localCameraPreview60Fps() {
#ifdef HAVE_STREAM_CAPTURE
        qputenv("UTUN_STREAM_CAPTURE_FIXTURE", "camera");
        auto restore = qScopeGuard([] { qunsetenv("UTUN_STREAM_CAPTURE_FIXTURE"); });
        StreamPublishEngine engine; QTRY_VERIFY(!engine.sources().isEmpty());
        StreamPublishWindow controls(&engine, channel); controls.show();
        QTRY_VERIFY(engine.previewFrame().isValid());
        choose(menu(controls, "streamVideoFps"), 60);
        QTRY_VERIFY(engine.previewFrame().isValid());
        auto* preview = controls.findChild<VideoRenderWidget*>(); QVERIFY(preview);
        struct PaintCounter : QObject {
            int paints = 0;
            bool eventFilter(QObject*, QEvent* event) override {
                if (event->type() == QEvent::Paint) ++paints;
                return false;
            }
        } paintCounter;
        preview->installEventFilter(&paintCounter);
        unsigned frames = 0;
        connect(&engine, &StreamPublishEngine::previewVideoChanged, &paintCounter, [&](const QVariant& frame) { if (frame.isValid()) ++frames; });
        QTest::qWait(1000);
        DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "fixture 60fps preview frames=%u paints=%d", frames, paintCounter.paints);
        QVERIFY(frames >= 45); // Ни 33-мс таймер, ни рендер не должны урезать превью до 30 FPS.
        if (QGuiApplication::platformName() == QStringLiteral("offscreen")) QVERIFY(paintCounter.paints >= 42);
        auto* rate = controls.findChild<QLabel*>("streamPreviewFps");
        QVERIFY(rate && rate->isVisible());
        QTRY_VERIFY_WITH_TIMEOUT(rate->text().endsWith(" FPS"), 1500);
        const double fps = rate->text().section(' ', 0, 0).toDouble();
        qInfo("Preview label %s", qPrintable(rate->text()));
        QVERIFY(fps > 0 && fps < 70);
        if (QGuiApplication::platformName() == QStringLiteral("offscreen")) QVERIFY(fps >= 40);
        controls.close(); QTRY_VERIFY(engine.captureReleased());
        QVERIFY(rate->text().isEmpty());
#else
        QSKIP("Camera preview fixture requires capture");
#endif
    }
    void isolatedCaptureStop_data() {
        QTest::addColumn<QByteArray>("mode"); QTest::addColumn<bool>("destroyEngine");
        QTest::newRow("screen-stop") << QByteArray("stop") << false;
        QTest::newRow("native-destructor") << QByteArray("destroy") << false;
        QTest::newRow("engine-destruction") << QByteArray("stop") << true;
#if QT_VERSION >= QT_VERSION_CHECK(6, 8, 0)
        QTest::newRow("conversion") << QByteArray("convert") << false;
#endif
    }
    void isolatedCaptureStop() {
#ifdef HAVE_STREAM_CAPTURE
        QFETCH(QByteArray, mode); QFETCH(bool, destroyEngine);
        captureDiagnostics.clear(); debug_set_log_hook(captureLifecycleLog);
        auto restoreLog = qScopeGuard([] { debug_set_log_hook(nullptr); captureDiagnostics.clear(); });
        qputenv("UTUN_STREAM_CAPTURE_FIXTURE", mode);
        auto restore = qScopeGuard([] { qunsetenv("UTUN_STREAM_CAPTURE_FIXTURE"); });
        auto engine = std::make_unique<StreamPublishEngine>();
        QTRY_VERIFY_WITH_TIMEOUT(!engine->sources().isEmpty(), 4000);
        StreamPublishConfig config; config.audioInput = StreamAudioInput::None; config.showCursor = false;
        config.source = engine->sources().front(); config.video.width = 320; config.video.height = 180; config.video.fps = 15;
        connect(engine.get(), &StreamPublishEngine::softwareEncodingRequested, engine.get(),
            [&](uint64_t generation) { engine->answerSoftwareEncoding(generation, true); });
        uint64_t id = 0;
        connect(engine.get(), &StreamPublishEngine::telemetryChanged, this, [&](const stream_publisher_status& status) { id = status.id; });
        QSignalSpy errors(engine.get(), &StreamPublishEngine::errorOccurred);
        QVERIFY(engine->start(channel, config)); QTRY_VERIFY_WITH_TIMEOUT(id, 3000);
        if (mode != "convert") QTRY_VERIFY_WITH_TIMEOUT(engine->previewFrame().isValid(), 3000);
        else QTest::qWait(200); // Worker уже вошёл в заведомо блокирующий map.
        unsigned ticks = 0; qint64 previous = 0, gap = 0; QElapsedTimer elapsed; elapsed.start(); QTimer heartbeat;
        connect(&heartbeat, &QTimer::timeout, this, [&] {
            const qint64 now = elapsed.elapsed(); gap = std::max(gap, now - previous); previous = now; ++ticks;
        }); heartbeat.start(10);
        QPointer<VideoCapture> capture = engine->findChild<VideoCapture*>(); QVERIFY(capture);
        if (destroyEngine) { engine.reset(); QVERIFY(elapsed.elapsed() < 500); }
        else {
            QSignalSpy stopped(capture, &VideoCapture::stopped);
            engine->stop(); QVERIFY(elapsed.elapsed() < 100); QVERIFY(capture->closing());
            QTRY_VERIFY_WITH_TIMEOUT(([&] {
                stream_publisher_status status{};
                return gui_stream_publish_status(id, status) && status.state == STREAM_PUBLISHER_ENDED;
            })(), 1000);
            QVERIFY(capture->closing()); // FIN уже отправлен, аппаратное закрытие ещё висит.
            QTRY_COMPARE_WITH_TIMEOUT(stopped.count(), 1, 3000);
            QVERIFY(!capture->closing()); QTRY_VERIFY_WITH_TIMEOUT(!engine->active(), 4000);
            QVERIFY(errors.isEmpty());
            // Тот же engine открывает новую сессию после подтверждённого выхода прежнего worker.
            qputenv("UTUN_STREAM_CAPTURE_FIXTURE", "idle");
            QVERIFY(engine->start(channel, config)); QTRY_VERIFY_WITH_TIMEOUT(engine->previewFrame().isValid(), 3000);
            engine->stop(); QTRY_VERIFY_WITH_TIMEOUT(!engine->active(), 4000);
        }
        QTRY_VERIFY_WITH_TIMEOUT(ended(id) || (engine && engine->active()), 4000);
        // Без зрителей FIN больше не удерживает actor до выхода зависшего capture worker.
        if (destroyEngine) QTRY_VERIFY_WITH_TIMEOUT(captureDiagnostics.join('\n').contains("forced=1"), 3000);
        QVERIFY(ticks > 50); QVERIFY2(gap < 200, qPrintable(QString::number(gap)));
        const auto diagnostics = captureDiagnostics.join('\n');
        const QString expectedStage = mode == "destroy" ? QStringLiteral("source.destroy")
            : mode == "convert" ? QStringLiteral("convert") : QStringLiteral("screen.stop");
        QVERIFY2(diagnostics.contains("capture stop timeout") && diagnostics.contains("last_stage=" + expectedStage), qPrintable(diagnostics));
        QVERIFY2(diagnostics.contains("forced=1") && !diagnostics.contains("capture process exited pid=0"), qPrintable(diagnostics));
        DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "[PASS] isolated publisher stop mode=%s destroy=%d GUI_gap_ms=%lld ticks=%u",
            mode.constData(), destroyEngine, (long long)gap, ticks);
#else
        QSKIP("Capture unavailable");
#endif
    }
    void isolatedStaticScreen() {
#ifdef HAVE_STREAM_CAPTURE
        qputenv("UTUN_STREAM_CAPTURE_FIXTURE", "idle");
        auto restore = qScopeGuard([] { qunsetenv("UTUN_STREAM_CAPTURE_FIXTURE"); });
        StreamPublishEngine engine; QTRY_VERIFY_WITH_TIMEOUT(!engine.sources().isEmpty(), 4000);
        StreamPublishConfig config; config.audioInput = StreamAudioInput::None; config.showCursor = false;
        config.source = engine.sources().front(); config.video.width = 320; config.video.height = 180; config.video.fps = 15;
        connect(&engine, &StreamPublishEngine::softwareEncodingRequested, &engine,
            [&](uint64_t generation) { engine.answerSoftwareEncoding(generation, true); });
        QSignalSpy errors(&engine, &StreamPublishEngine::errorOccurred);
        QVERIFY(engine.start(channel, config)); QTRY_VERIFY_WITH_TIMEOUT(engine.previewFrame().isValid(), 3000);
        QTest::qWait(5600); QVERIFY(engine.running()); QVERIFY(errors.isEmpty());
        engine.stop(); QTRY_VERIFY_WITH_TIMEOUT(!engine.active(), 4000);
#else
        QSKIP("Capture unavailable");
#endif
    }
    void captureConversionFailure() {
#ifdef HAVE_STREAM_CAPTURE
        qputenv("UTUN_STREAM_CAPTURE_FIXTURE", "bad-frame");
        auto restore = qScopeGuard([] { qunsetenv("UTUN_STREAM_CAPTURE_FIXTURE"); });
        StreamPublishEngine engine; QTRY_VERIFY_WITH_TIMEOUT(!engine.sources().isEmpty(), 4000);
        StreamPublishConfig config; config.audioInput = StreamAudioInput::None; config.showCursor = false; config.source = engine.sources().front();
        config.video.width = 320; config.video.height = 180;
        QSignalSpy errors(&engine, &StreamPublishEngine::errorOccurred);
        QVERIFY(engine.start(channel, config)); QTRY_VERIFY_WITH_TIMEOUT(!errors.isEmpty(), 3000);
        QVERIFY(errors.front().front().toString().contains("frame conversion failed"));
        QTRY_VERIFY_WITH_TIMEOUT(!engine.active(), 4000);
#else
        QSKIP("Capture unavailable");
#endif
    }
    void replacementCameraGetsFullStartupTime() {
#ifdef HAVE_STREAM_CAPTURE
        qputenv("UTUN_STREAM_CAPTURE_FIXTURE", "camera");
        auto restore = qScopeGuard([] { qunsetenv("UTUN_STREAM_CAPTURE_FIXTURE"); });
        VideoCapture capture(nullptr, VideoCapture::Usage::Stream);
        QSignalSpy errors(&capture, &VideoCapture::failed);
        QSignalSpy frames(&capture, &VideoCapture::frameReady);
        connect(&capture, &VideoCapture::failed, &capture, [&] {
            if (errors.size() != 1) return;
            // Повтор запрошен до finished старого процесса. Задерживаем доставку finished дольше таймаута камеры.
            capture.configure({true, "fixture-red", 320, 180, 1});
            QThread::msleep(5100);
        });
        capture.configure({true, "fixture-error", 320, 180, 15});
        QTRY_VERIFY_WITH_TIMEOUT(!frames.isEmpty() || errors.size() > 1, 10000);
        QCOMPARE(errors.size(), 1);
        QVERIFY(!frames.isEmpty());
        capture.stop();
        QTRY_VERIFY_WITH_TIMEOUT(!capture.closing(), 3000);
#else
        QSKIP("Camera capture unavailable");
#endif
    }

    void reopenSameCameraAfterCaptureFailure() {
#if defined(HAVE_STREAM_CAPTURE) && defined(HAVE_FFMPEG)
        if (!LiveVideoEncoder::available(LiveVideoEncoder::Backend::SoftwareOnly).contains(STREAM_MEDIA_H264)) QSKIP("H.264 unavailable");
        qputenv("UTUN_STREAM_CAPTURE_FIXTURE", "camera");
        auto restore = qScopeGuard([] { qunsetenv("UTUN_STREAM_CAPTURE_FIXTURE"); });
        StreamPublishEngine engine; QTRY_VERIFY(!engine.sources().isEmpty());
        StreamPublishConfig config; config.source = engine.sources().front(); config.audioInput = StreamAudioInput::None;
        config.video.width = 320; config.video.height = 180; config.video.fps = 15; config.video.codec = STREAM_MEDIA_H264;
        config.video.backend = QStringLiteral("libx264");
        connect(&engine, &StreamPublishEngine::softwareEncodingRequested, &engine,
            [&](uint64_t generation) { engine.answerSoftwareEncoding(generation, true); });
        QSignalSpy errors(&engine, &StreamPublishEngine::errorOccurred);
        auto* capture = engine.findChild<VideoCapture*>(); QVERIFY(capture);
        QSignalSpy frames(capture, &VideoCapture::frameReady);
        QVERIFY(engine.start(channel, config));
        QTRY_VERIFY_WITH_TIMEOUT(engine.epoch() != 0 && frames.size() > 5, 4000);
        const auto epoch = engine.epoch();
        // Ошибка действующего устройства, без смены источника в GUI. Восстановление требует заново открыть тот же режим.
        capture->configure({true, "fixture-error", 320, 180, 15});
        QTRY_COMPARE_WITH_TIMEOUT(errors.size(), 1, 3000);
        frames.clear();
        QTRY_VERIFY_WITH_TIMEOUT(frames.size() >= 3, 4000);
        QCOMPARE(engine.epoch(), epoch); QVERIFY(engine.running()); QCOMPARE(errors.size(), 1);
        engine.stop(); QTRY_VERIFY_WITH_TIMEOUT(!engine.active(), 4000);
#else
        QSKIP("Camera capture/FFmpeg unavailable");
#endif
    }

    void badMjpegDropsFramesWithoutEndingPublication() {
#if defined(HAVE_STREAM_CAPTURE) && defined(HAVE_FFMPEG)
        if (!LiveVideoEncoder::available(LiveVideoEncoder::Backend::SoftwareOnly).contains(STREAM_MEDIA_H264)) QSKIP("H.264 unavailable");
        qputenv("UTUN_STREAM_CAPTURE_FIXTURE", "camera-mjpeg-drop"); trackVideoFeed = true;
        auto restore = qScopeGuard([] {
            qunsetenv("UTUN_STREAM_CAPTURE_FIXTURE"); trackVideoFeed = false;
            const std::lock_guard<std::mutex> guard(videoFeedLock); videoFeeds.clear();
        });
        const auto sentCount = [] { const std::lock_guard<std::mutex> guard(videoFeedLock); return videoFeeds.size(); };
        StreamPublishEngine engine; QTRY_COMPARE_WITH_TIMEOUT(engine.sources().size(), 1, 4000);
        StreamPublishConfig config; config.source = engine.sources().front(); config.audioInput = StreamAudioInput::None;
        config.video.width = 320; config.video.height = 180; config.video.fps = 15; config.video.codec = STREAM_MEDIA_H264;
        connect(&engine, &StreamPublishEngine::softwareEncodingRequested, &engine,
            [&](uint64_t generation) { engine.answerSoftwareEncoding(generation, true); });
        QSignalSpy errors(&engine, &StreamPublishEngine::errorOccurred);
        QVERIFY(engine.start(channel, config));
        QTRY_VERIFY_WITH_TIMEOUT(engine.epoch() != 0 && sentCount() > 0, 4000);
        const auto epoch = engine.epoch();
        QTRY_VERIFY_WITH_TIMEOUT(engine.videoDropCounts().otherDrops > 0, 4000);
        QCOMPARE(engine.videoDropCounts().usbErrors, uint64_t(0));
        const auto afterDrops = sentCount();
        QTRY_VERIFY_WITH_TIMEOUT(sentCount() > afterDrops, 2000);
        QCOMPARE(engine.epoch(), epoch); QVERIFY(engine.running()); QVERIFY(errors.isEmpty());
        engine.stop(); QTRY_VERIFY_WITH_TIMEOUT(!engine.active(), 4000);
#else
        QSKIP("Camera capture/FFmpeg unavailable");
#endif
    }
    void stopWithGuiThreadCleanup_data() {
        QTest::addColumn<bool>("destroy");
        QTest::newRow("stop") << false;
        QTest::newRow("destructor") << true;
    }
    void stopWithGuiThreadCleanup() {
#if defined(HAVE_STREAM_CAPTURE) && defined(TEST_NULL_AUDIO) && defined(HAVE_FFMPEG)
        if (!qEnvironmentVariableIsSet("UTUN_TEST_SCREEN_CAPTURE")) QSKIP("Run under isolated Xvfb");
        QFETCH(bool, destroy);
        requireGuiAtThreadExit = true; failHardware = true; threadExitArmed = threadExitCompleted = 0;
        QCOMPARE(pthread_key_create(&guiThreadExitKey, guiThreadExit), 0);
        auto reset = qScopeGuard([] { requireGuiAtThreadExit = false; failHardware = false; pthread_key_delete(guiThreadExitKey); });
        auto engine = std::make_unique<StreamPublishEngine>();
        QTRY_VERIFY_WITH_TIMEOUT(!engine->sources().isEmpty(), 5000);
        uint64_t id = 0;
        connect(engine.get(), &StreamPublishEngine::telemetryChanged, this, [&](const stream_publisher_status& status) { id = status.id; });
        connect(engine.get(), &StreamPublishEngine::softwareEncodingRequested, engine.get(),
            [&](uint64_t generation, const QString&, const QString&) { engine->answerSoftwareEncoding(generation, true); });
        StreamPublishConfig config; config.audioInput = StreamAudioInput::None; config.video.width = 320; config.video.height = 180; config.video.fps = 15;
        for (const auto& source : engine->sources()) if (source.kind == StreamVideoSource::Screen) { config.source = source; break; }
        QVERIFY(!config.source.id.isEmpty()); QVERIFY(engine->start(channel, config));
        QTRY_COMPARE_WITH_TIMEOUT(threadExitArmed.load(), 1u, 4000);
        QTRY_VERIFY(id != 0);
        unsigned heartbeats = 0; QTimer heartbeat;
        connect(&heartbeat, &QTimer::timeout, this, [&] { heartbeats++; }); heartbeat.start(10);
        QElapsedTimer elapsed; elapsed.start();
        if (destroy) {
            engine.reset(); QVERIFY(elapsed.elapsed() < 3000);
        } else {
            engine->stop(); QVERIFY(elapsed.elapsed() < 300); QVERIFY(engine->active());
            QCOMPARE(threadExitCompleted.load(), 0u);
            QTRY_VERIFY_WITH_TIMEOUT(!engine->active(), 4000);
        }
        QCOMPARE(threadExitCompleted.load(), 1u); QVERIFY(heartbeats >= 5);
        DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "[PASS] publisher stop destroy=%d GUI-dependent TLS cleanup completed heartbeat=%u elapsed_ms=%lld",
            destroy, heartbeats, (long long)elapsed.elapsed());
        QTRY_VERIFY_WITH_TIMEOUT(ended(id), 4000); // Core продолжает FIN drain после удаления desktop engine.
#else
        QSKIP("Capture test requires FFmpeg and null audio wrappers");
#endif
    }
    void encoderFailuresPreserveDriverDetails() {
#if defined(TEST_NULL_AUDIO) && defined(HAVE_FFMPEG)
        if (!avcodec_find_encoder_by_name("h264_nvenc") || !avcodec_find_encoder_by_name("h264_qsv"))
            QSKIP("Test needs two registered hardware encoders");
        failHardware = true; hardwareOpens = 0; softwareOpens = 0;
        auto reset = qScopeGuard([] { failHardware = false; });
        LiveVideoConfig config; config.width = 320; config.height = 180;
        LiveVideoEncoder encoder;
        QVERIFY(!encoder.open(config, LiveVideoEncoder::Backend::HardwareOnly));
        const QString details = encoder.error();
        QVERIFY2(details.contains("h264_nvenc:"), qPrintable(details));
        QVERIFY2(details.contains("h264_qsv:"), qPrintable(details));
        QVERIFY2(details.contains("Test driver failure for h264_nvenc: required API 13.1, found 13.0"), qPrintable(details));
        QVERIFY2(details.contains("Test driver failure for h264_qsv: required API 13.1, found 13.0"), qPrintable(details));
        QVERIFY(details.indexOf("h264_nvenc:") < details.indexOf("\n\nh264_qsv:"));
        QVERIFY(hardwareOpens.load() >= 2); QCOMPARE(softwareOpens.load(), 0u);
        QVERIFY(encoder.open(config, LiveVideoEncoder::Backend::SoftwareOnly)); QVERIFY(encoder.error().isEmpty());
#else
        QSKIP("Encoder instrumentation unavailable");
#endif
    }
    void cpuConsent_data() {
        QTest::addColumn<bool>("allow");
        QTest::addColumn<int>("stripedCodec");
        QTest::newRow("decline") << false << 0;
        QTest::newRow("allow") << true << 0;
        QTest::newRow("striped-decline") << false << int(STREAM_MEDIA_H265);
        QTest::newRow("striped-allow") << true << int(STREAM_MEDIA_H265);
        QTest::newRow("avc-striped-decline") << false << int(STREAM_MEDIA_H264);
        QTest::newRow("avc-striped-allow") << true << int(STREAM_MEDIA_H264);
        QTest::newRow("vp9-striped-decline") << false << int(STREAM_MEDIA_VP9);
        QTest::newRow("vp9-striped-allow") << true << int(STREAM_MEDIA_VP9);
        QTest::newRow("av1-striped-decline") << false << int(STREAM_MEDIA_AV1);
        QTest::newRow("av1-striped-allow") << true << int(STREAM_MEDIA_AV1);
    }
    void cpuConsent() {
#if defined(HAVE_STREAM_CAPTURE) && defined(TEST_NULL_AUDIO) && defined(HAVE_FFMPEG)
        if (!qEnvironmentVariableIsSet("UTUN_TEST_SCREEN_CAPTURE")) QSKIP("Run under isolated Xvfb");
        QFETCH(bool, allow); QFETCH(int, stripedCodec);
        const char* encoders[] = {"", "libx264", "libx265", "libvpx-vp9", "libaom-av1"};
        if (stripedCodec && !LiveVideoEncoder::hasEncoder(encoders[stripedCodec])) QSKIP("Software encoder unavailable");
        failHardware = true; softwareOpens = 0; audioEncodes = 0;
        auto reset = qScopeGuard([] { failHardware = false; });
        StreamPublishEngine engine;
        if (StreamPublishEngine::supported()) QTRY_VERIFY_WITH_TIMEOUT(!engine.sources().isEmpty(), 5000);
        StreamPublishWindow controls(&engine, channel); controls.show();
        QSignalSpy errors(&engine, &StreamPublishEngine::errorOccurred);
        QSignalSpy requests(&engine, &StreamPublishEngine::softwareEncodingRequested);
        StreamPublishConfig config; config.audioInput = StreamAudioInput::None; config.video.width = 320; config.video.height = 180; config.video.fps = 15;
        if (stripedCodec) { config.stripes = 4; config.video.codec = stripedCodec; }
        for (const auto& source : engine.sources()) if (source.kind == StreamVideoSource::Screen) { config.source = source; break; }
        QVERIFY(!config.source.id.isEmpty()); QCOMPARE(softwareOpens.load(), 0u);
        QVERIFY(engine.start(channel, config)); QTRY_COMPARE(requests.size(), 1);
        uint64_t generation = requests.front().front().toULongLong();
        auto* question = controls.findChild<QMessageBox*>("streamCpuConfirmation"); QVERIFY(question);
        QCOMPARE(question->detailedText(), requests.front().at(2).toString());
        const auto attempts = question->detailedText().split("\n\n", Qt::SkipEmptyParts);
        const auto reasons = question->informativeText().split('\n', Qt::SkipEmptyParts);
        QCOMPARE(reasons.size(), attempts.size());
        for (int i = 0; i < reasons.size(); ++i) {
            QVERIFY(reasons[i].startsWith(attempts[i].simplified().left(80)));
            QVERIFY(reasons[i].size() <= 200);
        }
        // На сборках без аппаратного VP9 и AV1 меню должно запрашивать согласие и без ошибки драйвера.
        if (stripedCodec <= STREAM_MEDIA_H265) QVERIFY(question->informativeText().contains("required API 13.1, found 13.0"));
        else QVERIFY(!question->informativeText().isEmpty());
        QCOMPARE(question->textFormat(), Qt::PlainText);
        QCOMPARE(question->defaultButton(), question->button(QMessageBox::No));
        QTest::qWait(allow && !stripedCodec ? 8200 : 150); // Время ответа человека не является timeout первого кадра.
        QCOMPARE(softwareOpens.load(), 0u); QCOMPARE(audioEncodes.load(), 0u); QVERIFY(errors.isEmpty());
        engine.answerSoftwareEncoding(generation + 1, true); QCOMPARE(engine.softwareEncodingRequest(), generation);
        question->done(allow ? QMessageBox::Yes : QMessageBox::No);
        if (allow) {
            QTRY_VERIFY(softwareOpens.load() > 0); QTRY_VERIFY(engine.previewFrame().isValid());
            QVERIFY(errors.isEmpty()); engine.stop();
        } else {
            QTRY_VERIFY(!engine.running()); QCOMPARE(errors.size(), 1); QCOMPARE(softwareOpens.load(), 0u);
        }
        QTRY_VERIFY_WITH_TIMEOUT(!engine.active(), 4000);
        // Согласие не сохраняется между трансляциями.
        unsigned before = softwareOpens.load();
        QVERIFY(engine.start(channel, config)); QTRY_COMPARE(requests.size(), 2);
        QCOMPARE(softwareOpens.load(), before); engine.stop();
        engine.answerSoftwareEncoding(generation, true); QCOMPARE(softwareOpens.load(), before);
        QTRY_VERIFY_WITH_TIMEOUT(!engine.active(), 4000);
        // Уничтожение окна с открытым вопросом отменяет запуск после удаления его дочерних виджетов.
        disconnect(&engine, &StreamPublishEngine::softwareEncodingRequested, &controls, nullptr);
        auto* temporary = new StreamPublishWindow(&engine, channel);
        QVERIFY(engine.start(channel, config)); QTRY_COMPARE(requests.size(), 3);
        QVERIFY(temporary->findChild<QMessageBox*>("streamCpuConfirmation")); delete temporary;
        QTRY_VERIFY_WITH_TIMEOUT(!engine.active(), 4000); QCOMPARE(softwareOpens.load(), before);
#else
        QSKIP("Capture and encoder instrumentation unavailable");
#endif
    }
    void sharedMicrophoneSelection() {
#ifdef TEST_NULL_AUDIO
        auto* sound = SoundManager::instance(); QVERIFY(sound->init());
        sound->setDevices(QString(), QString());
        auto reset = qScopeGuard([sound] { sound->setDevices(QString(), QString()); sound->shutdown(); });
        const auto inputs = sound->enumerateCaptureDevices(); QVERIFY(!inputs.isEmpty());
        StreamPublishEngine engine, otherEngine;
        StreamPublishWindow controls(&engine, channel), other(&otherEngine, channel);
        QSignalSpy changed(&controls, &StreamPublishWindow::microphoneChanged);
        choose(menu(controls, "streamAudioSource"), inputs.front().id);
        QCOMPARE(sound->captureDevice(), inputs.front().id); QCOMPARE(changed.size(), 1);
        QCOMPARE(chosen(menu(other, "streamAudioSource")).toString(), inputs.front().id);
        sound->setDevices(QString(), QString());
        QCOMPARE(chosen(menu(controls, "streamAudioSource")).toString(), QString());
        choose(menu(controls, "streamAudioSource"), QVariant());
        sound->setDevices(QString(), inputs.front().id);
        QVERIFY(!chosen(menu(controls, "streamAudioSource")).isValid());
        QCOMPARE(chosen(menu(other, "streamAudioSource")).toString(), inputs.front().id);
#else
        QSKIP("Null audio instrumentation unavailable");
#endif
    }
    void liveMicrophoneSelection() {
#if defined(HAVE_STREAM_CAPTURE) && defined(TEST_NULL_AUDIO) && defined(HAVE_FFMPEG)
        if (!qEnvironmentVariableIsSet("UTUN_TEST_SCREEN_CAPTURE")) QSKIP("Run under isolated Xvfb");
        auto* sound = SoundManager::instance(); QVERIFY(sound->init()); sound->setDevices(QString(), QString());
        auto reset = qScopeGuard([sound] { sound->setDevices(QString(), QString()); sound->shutdown(); });
        captureOpens = 0; audioEncodes = 0;
        const auto inputs = sound->enumerateCaptureDevices(); QVERIFY(!inputs.isEmpty());
        StreamPublishEngine engine;
        QTRY_VERIFY_WITH_TIMEOUT(!engine.sources().isEmpty(), 5000);
        connect(&engine, &StreamPublishEngine::softwareEncodingRequested, &engine,
            [&engine](uint64_t generation) { engine.answerSoftwareEncoding(generation, true); });
        QSignalSpy errors(&engine, &StreamPublishEngine::errorOccurred);
        StreamPublishConfig config; config.video.width = 320; config.video.height = 180; config.video.fps = 15;
        for (const auto& source : engine.sources()) if (source.kind == StreamVideoSource::Screen) { config.source = source; break; }
        QVERIFY(!config.source.id.isEmpty()); QVERIFY(engine.start(channel, config));
        QTRY_VERIFY(audioEncodes.load() > 0);
        stream_member_state before{};
        QTRY_VERIFY(stream_member_load(inst, group, stream_address_read(inst->my_ed25519_pubkey), &before, nullptr) == STREAM_OK && before.published);
        StreamPublishWindow controls(&engine, channel);
        auto* audio = menu(controls, "streamAudioSource"); QVERIFY(audio->menuAction()->isEnabled());
        QVERIFY(choices(audio).front()->isEnabled());
        const unsigned opened = captureOpens.load(), encoded = audioEncodes.load();
        slowCaptureClose = true;
        auto restoreClose = qScopeGuard([] { slowCaptureClose = false; });
        choose(audio, inputs.front().id);
        QCOMPARE(captureOpens.load(), opened + 1); QTRY_VERIFY(audioEncodes.load() > encoded + 5);
        QVERIFY(engine.running()); QVERIFY(errors.isEmpty());
        const unsigned nextOpened = captureOpens.load(), nextEncoded = audioEncodes.load();
        sound->setDevices(QString(), QString()); // Тот же путь devicesChanged, которым пользуется рация.
        QCOMPARE(captureOpens.load(), nextOpened + 1); QTRY_VERIFY(audioEncodes.load() > nextEncoded + 5);
        QVERIFY(engine.running()); QVERIFY(errors.isEmpty());
        QCOMPARE(chosen(audio).toString(), QString());
        stream_member_state after{};
        QCOMPARE(stream_member_load(inst, group, stream_address_read(inst->my_ed25519_pubkey), &after, nullptr), STREAM_OK);
        QCOMPARE(after.source.source_epoch, before.source.source_epoch);
        DEBUG_INFO(DEBUG_CATEGORY_STREAM, "fixture live microphone switches=2 slow_close_ms=700 epoch=%llx audio_encodes=%u",
            (unsigned long long)after.source.source_epoch, audioEncodes.load());
        engine.stop(); QTRY_VERIFY_WITH_TIMEOUT(!engine.active(), 4000);
#else
        QSKIP("Capture and encoder instrumentation unavailable");
#endif
    }
    void broadcastSettingsKeepMicVadWithoutMixerDucking() {
        StreamPublishEngine engine;
        const QString settings = QStringLiteral(R"({"mic_gate_mode":2,"mic_vad_db":15,"mixer_duck_db":23})");
        StreamPublishWindow controls(&engine, channel, nullptr, settings);
        QVERIFY(!controls.findChild<QWidget*>("streamMixerDuckDb"));
        auto* depth = controls.findChild<QSpinBox*>("streamMicVadDb"); QVERIFY(depth);
        QCOMPARE(depth->value(), 15);
        QSignalSpy changed(&controls, &StreamPublishWindow::settingsChanged);
        depth->setValue(35);
        QVERIFY(!changed.isEmpty());
        const auto saved = QJsonDocument::fromJson(changed.last().front().toString().toUtf8()).object();
        QCOMPARE(saved.value("mic_vad_db").toInt(), 35);
    }

    void broadcastLevelsTimingSettings() {
        StreamPublishEngine engine;
        QString saved;
        {
            const QString settings = QStringLiteral(R"({"mic_gate_mode":2,"audio_source":"microphone"})");
            StreamPublishWindow controls(&engine, channel, nullptr, settings);
            auto* mode = controls.findChild<QComboBox*>("streamMicVad");
            auto* opening = controls.findChild<QComboBox*>("streamMicLevelsOpen");
            auto* partialClose = controls.findChild<QComboBox*>("streamMicLevelsPartialClose");
            auto* hold = controls.findChild<QDoubleSpinBox*>("streamMicLevelsReleaseHold");
            QVERIFY(mode && opening && partialClose && hold);
            QVERIFY(opening->isEnabled() && partialClose->isEnabled() && hold->isEnabled());
            QCOMPARE(hold->minimum(), 0.0); QCOMPARE(hold->maximum(), 3.0); QCOMPARE(hold->singleStep(), 0.1);
            QCOMPARE(hold->value(), 0.7);
            QCOMPARE(opening->count(), 4);
            for (int i = 0; i < opening->count(); ++i) QCOMPARE(opening->itemData(i).toInt(), 20 * (i + 1));
            QCOMPARE(opening->currentData().toInt(), 80);
            QCOMPARE(partialClose->count(), 8);
            for (int i = 0; i < partialClose->count(); ++i) QCOMPARE(partialClose->itemData(i).toInt(), 20 * (i + 1));
            QCOMPARE(partialClose->currentData().toInt(), 100);

            QSignalSpy changed(&controls, &StreamPublishWindow::settingsChanged);
            opening->setCurrentIndex(opening->findData(40)); partialClose->setCurrentIndex(partialClose->findData(160)); hold->setValue(3.0);
            QCOMPARE(engine.micVadSettings().levelsOpenMs, 40); QCOMPARE(engine.micVadSettings().levelsPartialCloseMs, 160);
            QCOMPARE(engine.micVadSettings().levelsReleaseHoldDs, 30);
            hold->setValue(0);
            QCOMPARE(engine.micVadSettings().levelsReleaseHoldDs, 0);
            mode->setCurrentIndex(int(StreamGateMode::Silero));
            QVERIFY(!opening->isEnabled() && !partialClose->isEnabled() && !hold->isEnabled());
            mode->setCurrentIndex(int(StreamGateMode::Off));
            QVERIFY(!opening->isEnabled() && !partialClose->isEnabled() && !hold->isEnabled());
            mode->setCurrentIndex(int(StreamGateMode::Levels));
            QVERIFY(opening->isEnabled() && partialClose->isEnabled() && hold->isEnabled());
            hold->setValue(1.3);
            QVERIFY(!changed.isEmpty());
            saved = changed.last().front().toString();
            const auto json = QJsonDocument::fromJson(saved.toUtf8()).object();
            QCOMPARE(json.value("mic_levels_open_ms").toInt(), 40); QCOMPARE(json.value("mic_levels_release_hold_ds").toInt(), 13);
            QCOMPARE(json.value("mic_levels_partial_close_ms").toInt(), 160);
            choose(menu(controls, "streamAudioSource"), QVariant());
            QVERIFY(!opening->isEnabled() && !partialClose->isEnabled() && !hold->isEnabled());
        }
        StreamPublishWindow restored(&engine, channel, nullptr, saved);
        auto* opening = restored.findChild<QComboBox*>("streamMicLevelsOpen");
        auto* partialClose = restored.findChild<QComboBox*>("streamMicLevelsPartialClose");
        auto* hold = restored.findChild<QDoubleSpinBox*>("streamMicLevelsReleaseHold");
        QVERIFY(opening && partialClose && hold && opening->isEnabled() && partialClose->isEnabled() && hold->isEnabled());
        QCOMPARE(opening->currentData().toInt(), 40); QCOMPARE(hold->value(), 1.3);
        QCOMPARE(partialClose->currentData().toInt(), 160);
        QCOMPARE(engine.micVadSettings().levelsOpenMs, 40); QCOMPARE(engine.micVadSettings().levelsReleaseHoldDs, 13);
        QCOMPARE(engine.micVadSettings().levelsPartialCloseMs, 160);
    }

    void rtlaReceiverAndWindow() {
        QUdpSocket occupied;
        QVERIFY(occupied.bind(QHostAddress::LocalHost, 0, QUdpSocket::DontShareAddress));
        const auto port = occupied.localPort();
        auto settings = StreamRtlaInput::defaults();
        QCOMPARE(rtla::endpointText(settings.listen), std::string("0.0.0.0:5552"));
        settings.listen = {{127, 0, 0, 1}, port};
        const auto saved = QString::fromUtf8(QJsonDocument(QJsonObject{{"audio_source", "none"},
            {"rtla", streamRtlaSave(settings)}}).toJson(QJsonDocument::Compact));
        StreamPublishEngine engine;
        StreamPublishWindow controls(&engine, channel, nullptr, saved);
        QSignalSpy settingsChanged(&controls, &StreamPublishWindow::settingsChanged);
        QSignalSpy microphoneChanged(&controls, &StreamPublishWindow::microphoneChanged);
        controls.show();
        auto* button = controls.findChild<QToolButton*>("streamRtlaSettings");
        QVERIFY(button && button->isVisible());
        QVERIFY(!controls.findChild<StreamRtlaWindow*>()); button->click();
        auto* panel = controls.findChild<StreamRtlaWindow*>();
        QVERIFY(panel && panel->isVisible() && !panel->isModal());
        auto* power = panel->findChild<QPushButton*>("streamRtlaPower"); QVERIFY(power && !power->isChecked());
        auto* muteWithMic = panel->findChild<QCheckBox*>("streamRtlaMuteWithMic"); QVERIFY(muteWithMic && muteWithMic->isChecked());
        QVERIFY(!engine.config().rtlaEnabled);
        muteWithMic->click(); QVERIFY(!engine.config().rtlaMuteWithMic);
        QCOMPARE(engine.rtlaInput().status().audio.listenState, rtla::ListenState::off);
        const auto iconOff = button->icon().cacheKey();
        power->click(); QVERIFY(power->isChecked()); QVERIFY(engine.config().rtlaEnabled);
        QVERIFY(button->icon().cacheKey() != iconOff);
        QCOMPARE(menu(controls, "streamAudioSource")->findChild<QActionGroup*>()->checkedAction()->text(), QStringLiteral("No microphone"));
        QTRY_COMPARE(engine.rtlaInput().status().audio.listenState, rtla::ListenState::failed);
        auto* address = panel->findChild<QLineEdit*>("streamRtlaIp"); QVERIFY(address);
        auto* error = panel->findChild<QLabel*>("streamRtlaError"); QVERIFY(error);
        address->setFocus(); address->setText("bad address"); QTest::keyClick(address, Qt::Key_Return);
        QVERIFY(error->isVisible()); QCOMPARE(engine.rtlaInput().config().listen, settings.listen);
        address->setText(QStringLiteral("127.0.0.1:%1").arg(port)); QTest::keyClick(address, Qt::Key_Return);
        QVERIFY(!error->isVisible());
        auto* label = panel->findChild<QLineEdit*>("streamRtlaName"); QVERIFY(label);
        label->setFocus(); label->setText("Broadcast mixer"); QTest::keyClick(label, Qt::Key_Return);
        QVERIFY(!settingsChanged.isEmpty());
        const auto json = QJsonDocument::fromJson(settingsChanged.last().front().toString().toUtf8()).object();
        QCOMPARE(json.value("rtla").toObject().value("name").toString(), QStringLiteral("Broadcast mixer"));
        QVERIFY(json.value("rtla").toObject().value("enabled").toBool());
        QVERIFY(!json.value("rtla").toObject().value("mute_with_mic").toBool(true));
        occupied.close();
        QTRY_COMPARE(engine.rtlaInput().status().audio.listenState, rtla::ListenState::open);
        auto* sources = panel->findChild<QWidget*>("streamRtlaSources"); QVERIFY(sources);
        QTest::keyClick(sources, Qt::Key_Right);
        QCOMPARE(engine.rtlaInput().config().minMs, settings.minMs + 1);
        QTest::keyClick(sources, Qt::Key_Right, Qt::ShiftModifier);
        QCOMPARE(engine.rtlaInput().config().maxMs, settings.maxMs + 1);
        const auto beforeDrag = settingsChanged.size();
        const QPoint begin(sources->width() / 2, 39), end(begin.x() + 14, begin.y());
        QTest::mousePress(sources, Qt::LeftButton, Qt::NoModifier, begin);
        QTest::mouseMove(sources, end);
        QTest::qWait(130);
        QCOMPARE(settingsChanged.size(), beforeDrag);
        QCOMPARE(engine.rtlaInput().config().minMs, settings.minMs + 1);
        QTest::mouseRelease(sources, Qt::LeftButton, Qt::NoModifier, end);
        QCOMPARE(settingsChanged.size(), beforeDrag + 1);
        QVERIFY(engine.rtlaInput().config().minMs > settings.minMs + 1);
        QCOMPARE(engine.rtlaInput().config().maxMs, settings.maxMs + 1);
        QTest::mousePress(sources, Qt::LeftButton, Qt::NoModifier, end);
        QTest::mouseMove(sources, begin);
        QTest::keyClick(sources, Qt::Key_Escape);
        QTest::mouseRelease(sources, Qt::LeftButton, Qt::NoModifier, begin);
        QCOMPARE(settingsChanged.size(), beforeDrag + 1);
        QVERIFY(panel->isVisible());
        auto connected = [sources] {
            QStringList result;
            for (auto* label : sources->findChildren<QLabel*>("streamRtlaSourceName"))
                if (label->isVisible()) result.append(label->text());
            return result;
        };
        auto sender = std::make_unique<RtlaSenderFixture>(port, true);
        QTRY_COMPARE(connected(), QStringList{QStringLiteral("Test DAW")});
        auto incoming = [&engine] { return engine.rtlaInput().status().audio.sources.front(); };
        QTRY_VERIFY(incoming().playing && incoming().peakDbfs > -12 && incoming().recovered > 0);
        {
            RtlaSenderFixture second(port, false, "Studio Mix");
            QTRY_VERIFY(connected().contains(QStringLiteral("Studio Mix")));
            const auto screenshot = qEnvironmentVariable("UTUN_TEST_RTLA_SCREENSHOT");
            if (!screenshot.isEmpty()) {
                QTRY_VERIFY(engine.rtlaInput().status().audio.sources[1].playing);
                panel->resize(panel->width(), panel->sizeHint().height());
                QVERIFY(panel->grab().save(screenshot));
            }
            RtlaSenderFixture third(port, true, "Sampler"), fourth(port, true, "Master"), fifth(port, true, "Remote");
            auto* scroll = sources->findChild<QScrollBar*>("streamRtlaScroll"); QVERIFY(scroll);
            QTRY_COMPARE(scroll->maximum(), 1);
            QCOMPARE(connected().size(), 4);
            QTest::keyClick(sources, Qt::Key_PageDown); QCOMPARE(scroll->value(), 1);
            QVERIFY(!connected().contains(QStringLiteral("Test DAW")));
            QTest::keyClick(sources, Qt::Key_PageUp); QCOMPARE(scroll->value(), 0);
        }
        auto* clear = panel->findChild<QPushButton*>("streamRtlaClear"); QVERIFY(clear); clear->click();
        QTRY_VERIFY(incoming().playing && incoming().recovered == 0);
        QVERIFY(!engine.active()); QVERIFY(microphoneChanged.isEmpty());
        panel->close(); QVERIFY(!panel->isVisible());
        QTRY_VERIFY(incoming().playing); button->click();
        QCOMPARE(controls.findChild<StreamRtlaWindow*>(), panel); QVERIFY(panel->isVisible());
        sender.reset(); QTRY_VERIFY(connected().isEmpty());
        power->click(); QVERIFY(!power->isChecked()); QVERIFY(button->isVisible());
        QTRY_VERIFY(rtlaTestPortFree(port));
        controls.close(); QVERIFY(!panel->isVisible());
        StreamPublishEngine legacyEngine;
        StreamPublishWindow legacy(&legacyEngine, channel, nullptr, QStringLiteral("{\"audio_source\":\"rtla\"}"));
        QVERIFY(legacyEngine.config().rtlaEnabled);
        QVERIFY(legacyEngine.config().rtlaMuteWithMic);
        QCOMPARE(menu(legacy, "streamAudioSource")->findChild<QActionGroup*>()->checkedAction()->text(), QStringLiteral("No microphone"));
        StreamPublishEngine restoredEngine;
        StreamPublishWindow restored(&restoredEngine, channel, nullptr, QString::fromUtf8(QJsonDocument(json).toJson(QJsonDocument::Compact)));
        QVERIFY(!restoredEngine.config().rtlaMuteWithMic);
    }

    void rtlaLanDiscovery() {
        if (!qEnvironmentVariableIsSet("RTLA_TEST_LAN")) QSKIP("Requires a LAN interface");
        QUdpSocket probe; QVERIFY(probe.bind(QHostAddress::AnyIPv4, 0, QUdpSocket::DontShareAddress));
        auto config = StreamRtlaInput::defaults(); config.listen.port = probe.localPort(); probe.close();
        StreamPublishEngine engine; QVERIFY(engine.rtlaInput().setConfig(config).empty());
        rtla::Discovery plugin(rtla::discoveryPort); plugin.start();
        QVERIFY(engine.setRtlaEnabled(true)); engine.setRtlaPreview(true);
        auto found = [&] {
            const auto view = plugin.snapshot();
            return std::any_of(view.listeners.begin(), view.listeners.end(), [&](const auto& peer) {
                return peer.endpoint.port == config.listen.port && peer.endpoint.ip[0] != 127 && peer.name == config.name;
            });
        };
        QTRY_VERIFY(found());
        engine.setRtlaPreview(false); QTRY_VERIFY_WITH_TIMEOUT(!found(), 5000);
    }

    void liveRtlaSelection_data() {
        QTest::addColumn<bool>("striped");
        QTest::newRow("opus") << false;
        QTest::newRow("lc3plus") << true;
    }

    void obsSourceSwitchAndMute() {
#if defined(HAVE_STREAM_OBS) && defined(TEST_NULL_AUDIO) && defined(HAVE_FFMPEG)
        // Этот тест различает источники по уровням синтетических тонов. DSP проверяется отдельно на PCM.
        MicCaptureDsp::setStages(0);
        auto restoreMic = qScopeGuard([] { MicCaptureDsp::setStages(voice_dsp::MicPreset); });
        qputenv("UTUN_STREAM_CAPTURE_FIXTURE", "camera");
        auto fixture = qScopeGuard([] { qunsetenv("UTUN_STREAM_CAPTURE_FIXTURE"); });
        const auto compressor = QByteArray::number(chat_setting_get_int(inst, "radio_compressor_enabled", 1));
        QCOMPARE(chat_setting_set(inst, "radio_compressor_enabled", "0"), 0);
        auto restoreCompressor = qScopeGuard([&] { chat_setting_set(inst, "radio_compressor_enabled", compressor.constData()); });
        auto* sound = SoundManager::instance(); QVERIFY(sound->init()); sound->setDevices({}, {});
        auto shutdownSound = qScopeGuard([sound] { sound->shutdown(); });
        QUdpSocket socket; QVERIFY(socket.bind(QHostAddress::LocalHost, 0, QUdpSocket::DontShareAddress));
        const auto port = socket.localPort(); socket.close();
        RtlaSenderFixture rtlaSender(port, false);
        StreamPublishEngine engine;
        auto rtla = StreamRtlaInput::defaults(); rtla.listen = {{127, 0, 0, 1}, port};
        QVERIFY(engine.rtlaInput().setConfig(rtla).empty());
        StreamPublishWindow controls(&engine, channel); controls.show();
        auto* source = menu(controls, "streamVideoSource"); auto* audio = menu(controls, "streamAudioSource");
        auto* latency = menu(controls, "streamPublishLatency");
        auto* start = controls.findChild<QPushButton*>("streamStart");
        auto* mute = controls.findChild<QToolButton*>("streamSound");
        auto* udp = controls.findChild<QToolButton*>("streamRtlaSettings");
        auto* meter = controls.findChild<QWidget*>("streamAudioLevel"); auto* buffer = controls.findChild<QWidget*>("streamBufferIndicator");
        auto* help = controls.findChild<QToolButton*>("streamObsHelp");
        QVERIFY(source && audio && latency && start && mute && udp && meter && buffer);
        QVERIFY(!controls.findChild<QLabel*>("streamObsStats") && help && !help->isVisible());
        QCOMPARE(meter->size(), QSize(84, 32)); QVERIFY(meter->geometry().right() < buffer->geometry().left());
        QTRY_COMPARE(engine.sources().size(), 4);
        auto obsAction = [&]() -> QAction* {
            for (auto* action : choices(source)) if (action->text().startsWith("OBS")) return action;
            return nullptr;
        };
        auto obsIndex = [&] { return obsAction() ? obsAction()->data().toInt() : -1; };
        auto levelVisible = [&](unsigned channel) {
            const auto image = meter->grab().toImage(); const auto ratio = image.devicePixelRatio();
            // Слабый правый канал RTLA остаётся ниже этой точки, громкий сигнал OBS — выше.
            return image.pixelColor(qRound(62 * ratio), qRound((channel ? 24 : 8) * ratio)) == QColor(53, 180, 111);
        };
        QTRY_VERIFY(obsAction());
        choose(latency, 4); QCOMPARE(chosen(latency).toInt(), 4); QVERIFY(obsAction()->isEnabled());
        QSignalSpy settings(&controls, &StreamPublishWindow::settingsChanged);
        choose(source, obsIndex()); QVERIFY(!audio->menuAction()->isEnabled()); QVERIFY(!start->isEnabled()); QVERIFY(udp->isEnabled());
        QVERIFY(help->isVisible() && help->toolTip().contains(QStringLiteral("OBS sync queue")));
        help->click();
        auto* guide = controls.findChild<QDialog*>("streamObsGuide"); QVERIFY(guide && guide->isVisible() && !guide->isModal()); guide->close();
        QCOMPARE(chosen(latency).toInt(), 0); QVERIFY(!latency->menuAction()->isEnabled());
        QVERIFY(!settings.isEmpty());
        QCOMPARE(QJsonDocument::fromJson(settings.last().front().toString().toUtf8()).object().value("stripes").toInt(-1), 0);
        choose(source, 0); QVERIFY(audio->menuAction()->isEnabled()); QVERIFY(latency->menuAction()->isEnabled());
        QVERIFY(!help->isVisible());
        StreamObsFixture obs; obs.audioDelayUs = 280000;
        QTRY_VERIFY(engine.obsAvailable());
        const auto opensBeforePreview = captureOpens.load();
        choose(source, obsIndex());
        QTRY_VERIFY(!engine.previewFrame().value<QImage>().isNull()); QTRY_VERIFY(levelVisible(1)); QVERIFY(!levelVisible(0));
        QVERIFY(!engine.active()); QCOMPARE(captureOpens.load(), opensBeforePreview); QCOMPARE(obs.starts, 1u);
        controls.hide(); QTRY_COMPARE(obs.stops, 1u); QVERIFY(!engine.previewFrame().isValid());
        controls.show(); QTRY_COMPARE(obs.starts, 2u); QTRY_VERIFY(!engine.previewFrame().value<QImage>().isNull());
        choose(source, 0); QTRY_COMPARE(obs.stops, 2u);
        connect(&engine, &StreamPublishEngine::softwareEncodingRequested, &engine,
            [&engine](uint64_t generation) { engine.answerSoftwareEncoding(generation, true); });
        QSignalSpy errors(&engine, &StreamPublishEngine::errorOccurred);
        StreamPublishConfig config; config.video.width = 320; config.video.height = 180; config.video.fps = 15;
        config.source = engine.sources().front(); config.rtlaEnabled = true;
        QVERIFY(engine.start(channel, config));
        QSignalSpy states(&engine, &StreamPublishEngine::stateChanged);
        QTRY_VERIFY_WITH_TIMEOUT(!states.isEmpty() && states.last().front().toString() == "Live", 5000);
        QTRY_VERIFY(engine.epoch() != 0); const auto epoch = engine.epoch();
        constexpr uint64_t Viewer = 234;
        QVERIFY(gui_stream_open(Viewer, channel, inst->my_ed25519_pubkey, epoch));
        auto closeViewer = qScopeGuard([&] { gui_stream_stop(Viewer); });
        auto* decoder = opus_codec_decoder_create(48000, 2); QVERIFY(decoder);
        auto freeDecoder = qScopeGuard([&] { opus_codec_decoder_destroy(decoder); });
        uint64_t audioPts = 0, videoPts = 0;
        auto observe = [&](bool withObs, bool withMic, bool withRtla) {
            unsigned matches = 0;
            QElapsedTimer time; time.start();
            while (matches < 5 && time.elapsed() < 3500) {
                StreamRecord out;
                if (!gui_stream_pull(Viewer, out, 0, true, 60000000)) { QTest::qWait(2); continue; }
                if (out.kind == StreamRecordKind::Video) { if (out.pts <= videoPts) return false; videoPts = out.pts; }
                if (out.kind != StreamRecordKind::Audio) continue;
                if (out.pts <= audioPts) return false;
                audioPts = out.pts;
                int16_t samples[1920];
                const auto frames = opus_codec_decode(decoder, reinterpret_cast<const uint8_t*>(out.data.constData()), out.data.size(), samples, 960);
                if (frames != 960) return false;
                int left = 0, right = 0;
                for (int i = 0; i < frames; ++i) { left += std::abs(int(samples[2 * i])); right += std::abs(int(samples[2 * i + 1])); }
                const bool rtlaHere = left > 3500 * frames, obsHere = right > 4400 * frames;
                const bool micHere = !obsHere && right > 1400 * frames;
                if (rtlaHere == withRtla && obsHere == withObs && micHere == withMic) ++matches;
            }
            return matches == 5;
        };
        QVERIFY(observe(false, true, true));
        const auto opens = captureOpens.load();
        obs.rejectStart = true; choose(source, obsIndex());
        QTRY_COMPARE(errors.count(), 1); QVERIFY(engine.running()); QCOMPARE(engine.config().audioInput, StreamAudioInput::Microphone);
        QVERIFY(observe(false, true, true));
        obs.rejectStart = false; choose(source, obsIndex());
        QTRY_COMPARE_WITH_TIMEOUT(engine.config().source.kind, StreamVideoSource::Obs, 6000);
        QVERIFY(!audio->menuAction()->isEnabled()); QCOMPARE(engine.config().audioInput, StreamAudioInput::Obs);
        QCOMPARE(captureOpens.load(), opens); QCOMPARE(engine.epoch(), epoch); QVERIFY(observe(true, false, true));
        QTRY_VERIFY(!engine.previewFrame().value<QImage>().isNull());
        QTRY_VERIFY(levelVisible(0) && levelVisible(1));
        mute->click(); QTRY_VERIFY(engine.muted());
        stream_member_state member{};
        auto publishedAudio = [&] { return stream_member_load(inst, group, stream_address_read(inst->my_ed25519_pubkey), &member, nullptr) == STREAM_OK
            && member.published && member.audio_enabled; };
        QTRY_VERIFY(!publishedAudio());
        QVERIFY(engine.setRtlaMuteWithMic(false)); QTRY_VERIFY(publishedAudio()); QVERIFY(observe(false, false, true));
        QTRY_VERIFY(levelVisible(0) && !levelVisible(1));
        mute->click(); QVERIFY(observe(true, false, true));
        choose(source, 2); // Камера, у которой старт всегда завершается ошибкой.
        QTRY_COMPARE(errors.count(), 2); QCOMPARE(engine.config().source.kind, StreamVideoSource::Obs); QVERIFY(observe(true, false, true));
        choose(source, 0);
        QTRY_COMPARE_WITH_TIMEOUT(engine.config().source.kind, StreamVideoSource::Camera, 6000);
        QVERIFY(audio->menuAction()->isEnabled()); QCOMPARE(engine.config().audioInput, StreamAudioInput::Microphone);
        QCOMPARE(engine.epoch(), epoch); QTRY_VERIFY(obs.stops >= 2); QVERIFY(observe(false, true, true));
        choose(source, obsIndex()); QTRY_COMPARE_WITH_TIMEOUT(engine.config().source.kind, StreamVideoSource::Obs, 6000);
        QVERIFY(!obs.protocolError); obs.disconnect(); QTRY_VERIFY(!engine.running()); QTRY_COMPARE(errors.count(), 3);
        QTRY_VERIFY_WITH_TIMEOUT(!engine.active(), 4000);
        choose(source, 0); choose(audio, QVariant()); choose(source, obsIndex());
        StreamObsFixture reconnected;
        QTRY_VERIFY(engine.obsAvailable());
        QTRY_VERIFY(start->isEnabled()); QVERIFY(!audio->menuAction()->isEnabled());
        QTRY_COMPARE(reconnected.starts, 1u); QTRY_VERIFY(!engine.previewFrame().value<QImage>().isNull());
        const auto opensBeforeObsStart = captureOpens.load();
        const auto stateCount = states.count(); start->click();
        QTRY_VERIFY_WITH_TIMEOUT(states.count() > stateCount && states.last().front().toString() == "Live", 5000);
        QCOMPARE(engine.config().audioInput, StreamAudioInput::Obs); QCOMPARE(captureOpens.load(), opensBeforeObsStart);
        QCOMPARE(reconnected.starts, 1u); QCOMPARE(reconnected.stops, 0u); QVERIFY(!reconnected.protocolError);
        engine.stop(); QTRY_VERIFY_WITH_TIMEOUT(!engine.active(), 4000);
        QCOMPARE(reconnected.stops, 0u); QVERIFY(!engine.previewFrame().value<QImage>().isNull());
        const auto restartStateCount = states.count(); start->click();
        QTRY_VERIFY_WITH_TIMEOUT(states.count() > restartStateCount && states.last().front().toString() == "Live", 5000);
        QCOMPARE(reconnected.starts, 1u);
        QVERIFY(QMetaObject::invokeMethod(audio, "aboutToShow")); // Перечитать устройства без потери сохранённого «Без микрофона».
        choose(source, 0);
        QTRY_COMPARE_WITH_TIMEOUT(engine.config().source.kind, StreamVideoSource::Camera, 6000);
        QCOMPARE(engine.config().audioInput, StreamAudioInput::None); QCOMPARE(captureOpens.load(), opensBeforeObsStart);
        QTRY_VERIFY(reconnected.stops == 1); engine.stop(); QTRY_VERIFY_WITH_TIMEOUT(!engine.active(), 4000);
#else
        QSKIP("OBS/RTLA mixed publication fixture requires desktop capture and null audio");
#endif
    }

    void obsVideoWaitsForAudio() {
#if defined(HAVE_STREAM_OBS) && defined(TEST_NULL_AUDIO) && defined(HAVE_FFMPEG)
        { const std::lock_guard<std::mutex> guard(obsFeedLock); obsFeeds.clear(); }
        trackObsFeed = true;
        auto stopTracking = qScopeGuard([] { trackObsFeed = false; });
        StreamPublishEngine engine;
        connect(&engine, &StreamPublishEngine::softwareEncodingRequested, &engine,
            [&engine](uint64_t generation) { engine.answerSoftwareEncoding(generation, true); });
        QSignalSpy errors(&engine, &StreamPublishEngine::errorOccurred);
        QSignalSpy preview(&engine, &StreamPublishEngine::previewVideoChanged);
        StreamObsFixture obs; obs.audioDelayUs = 350000;
        QTRY_VERIFY(engine.obsAvailable());
        StreamPublishConfig config; config.video.width = 320; config.video.height = 180; config.video.fps = 30;
        config.source = {StreamVideoSource::Obs, QStringLiteral("OBS"), QByteArray("obs"), QSize(320, 180), {}};
        QVERIFY(engine.start(channel, config));
        auto count = [](bool video) {
            const std::lock_guard<std::mutex> guard(obsFeedLock);
            return std::count_if(obsFeeds.begin(), obsFeeds.end(), [video](const auto& f) { return f.video == video; });
        };
        QTRY_VERIFY_WITH_TIMEOUT(count(true) >= 5, 6000);
        QVERIFY(!engine.previewFrame().value<QImage>().isNull());
        const auto initialPreview = preview.count();
        QTRY_VERIFY(preview.count() > initialPreview); // Активный OBS продолжает обновлять сетку без окна управления.
        QVERIFY(engine.obsTelemetry().audioAgeUs >= 350000);
        QVERIFY(engine.obsTelemetry().frames > 0);
        QCOMPARE(engine.obsTelemetry().timeoutDrops, 0u);
        const auto initialAudio = count(false), initialVideo = count(true);
        obs.audioDelayUs = 1180000;
        QTRY_VERIFY_WITH_TIMEOUT(engine.obsTelemetry().timeoutDrops >= 3, 4000);
        QTRY_VERIFY(count(false) > initialAudio + 8);
        const auto videoWhileExpired = count(true);
        QVERIFY(videoWhileExpired >= initialVideo);
        const auto audioWhileExpired = count(false);
        QTRY_VERIFY(count(false) > audioWhileExpired + 5);
        QCOMPARE(count(true), videoWhileExpired);
        obs.audioDelayUs = 0;
        QTRY_VERIFY(count(true) >= videoWhileExpired + 5);
        auto verifyAligned = [] {
            const std::lock_guard<std::mutex> guard(obsFeedLock);
            std::vector<uint64_t> audioPts;
            for (const auto& f : obsFeeds) {
                if (!f.video) { audioPts.push_back(f.pts); continue; }
                const auto after = std::upper_bound(audioPts.begin(), audioPts.end(), f.pts);
                if (after == audioPts.begin() || f.pts - *std::prev(after) >= 20000) {
                    qWarning("OBS published video without matching audio pts=%llu last_audio=%llu", (unsigned long long)f.pts,
                        audioPts.empty() ? 0ull : (unsigned long long)audioPts.back()); return false;
                }
            }
            return true;
        };
        QVERIFY(verifyAligned()); QVERIFY(errors.isEmpty()); QVERIFY(!obs.protocolError);
        engine.stop(); QTRY_VERIFY(!engine.active()); QCOMPARE(engine.obsTelemetry().frames, 0u);
#else
        QSKIP("OBS publication fixture requires desktop capture");
#endif
    }

    void liveRtlaSelection() {
#if defined(HAVE_STREAM_CAPTURE) && defined(TEST_NULL_AUDIO) && defined(HAVE_FFMPEG)
        QFETCH(bool, striped);
        if (striped && !streamLc3Available()) QSKIP("LC3plus library unavailable");
        { const std::lock_guard<std::mutex> guard(rtlaProbeLock); rtlaImpulses.clear(); injectedImpulse.reset(); }
        rtlaFeedPts = 0; rtlaCompressorCalls = 0; rtlaUdpAtCompressor = 0; rtlaTrackPublisher = true;
        auto stopProbe = qScopeGuard([] { rtlaProbePhase = 0; rtlaGainProbe = false; rtlaTrackPublisher = false; });
        const auto compressor = QByteArray::number(chat_setting_get_int(inst, "radio_compressor_enabled", 1));
        QCOMPARE(chat_setting_set(inst, "radio_compressor_enabled", "0"), 0); // Амплитуды различают источники, без влияния AGC/VAD.
        auto restoreCompressor = qScopeGuard([&] { chat_setting_set(inst, "radio_compressor_enabled", compressor.constData()); });
        MicCaptureDsp::setStages(0); // Тоны различают маршруты; фильтрация проверяется отдельным PCM-тестом.
        auto restoreMic = qScopeGuard([] { MicCaptureDsp::setStages(voice_dsp::MicPreset); });
        qputenv("UTUN_STREAM_CAPTURE_FIXTURE", "camera");
        auto clearFixture = qScopeGuard([] { qunsetenv("UTUN_STREAM_CAPTURE_FIXTURE"); });
        auto* sound = SoundManager::instance(); QVERIFY(sound->init()); sound->setDevices({}, {});
        auto reset = qScopeGuard([sound] { suppressMicrophone = false; sound->shutdown(); });
        QUdpSocket socket; QVERIFY(socket.bind(QHostAddress::LocalHost, 0, QUdpSocket::DontShareAddress));
        const auto port = socket.localPort(); socket.close();
        StreamPublishEngine engine;
        auto rtla = StreamRtlaInput::defaults(); rtla.listen = {{127, 0, 0, 1}, port};
        QVERIFY(engine.rtlaInput().setConfig(rtla).empty());
        QTRY_COMPARE(engine.sources().size(), 4);
        connect(&engine, &StreamPublishEngine::softwareEncodingRequested, &engine,
            [&engine](uint64_t generation) { engine.answerSoftwareEncoding(generation, true); });
        QSignalSpy errors(&engine, &StreamPublishEngine::errorOccurred);
        StreamPublishConfig config; config.video.width = 320; config.video.height = 180; config.video.fps = 15;
        config.source = engine.sources().front(); config.stripes = striped ? 4 : 0;
        if (striped) {
            config.audioInput = StreamAudioInput::None; config.rtlaEnabled = true;
            config.startMuted = true; config.rtlaMuteWithMic = false;
        }
        const auto initialOpens = captureOpens.load();
        QVERIFY(engine.start(channel, config));
        stream_member_state member{};
        auto published = [&](bool audio) {
            return stream_member_load(inst, group, stream_address_read(inst->my_ed25519_pubkey), &member, nullptr) == STREAM_OK
                && member.published && member.audio_enabled == audio;
        };
        QTRY_VERIFY(published(true));
        const auto epoch = member.source.source_epoch;
        const uint64_t viewer = 233;
        QVERIFY(gui_stream_open(viewer, channel, inst->my_ed25519_pubkey, epoch));
        auto closeViewer = qScopeGuard([&] { gui_stream_stop(viewer); });
        std::deque<StreamRecord> batch;
        StreamRecord out;
        auto next = [&] {
            if (batch.empty() && !gui_stream_pull_batch(viewer, batch, 0, 3, 60000000)) return false;
            out = std::move(batch.front()); batch.pop_front(); return true;
        };
        auto waitKind = [&](StreamRecordKind kind, uint64_t after = 0) {
            QElapsedTimer time; time.start();
            while (time.elapsed() < 2800) {
                if (!next()) { QTest::qWait(1); continue; }
                if (out.kind == kind && out.pts >= after) return true;
            }
            return false;
        };
        QVERIFY(waitKind(StreamRecordKind::Opened)); QVERIFY(waitKind(StreamRecordKind::Video));
        const auto firstVideo = out.pts;
        bool realCompressorEnabled = false;
        StreamPublishWindow controls(&engine, channel); controls.show();
        auto* audio = menu(controls, "streamAudioSource"); QVERIFY(audio);
        auto* button = controls.findChild<QToolButton*>("streamRtlaSettings"); QVERIFY(button); button->click();
        auto* panel = controls.findChild<StreamRtlaWindow*>(); QVERIFY(panel);
        auto* power = panel->findChild<QPushButton*>("streamRtlaPower"); QVERIFY(power);
        auto* muteWithMic = panel->findChild<QCheckBox*>("streamRtlaMuteWithMic"); QVERIFY(muteWithMic);
        QCOMPARE(muteWithMic->isChecked(), !striped);
        if (striped) {
#ifdef HAVE_STREAM_OBS
            auto* source = menu(controls, "streamVideoSource"); QVERIFY(source);
            const auto actions = choices(source);
            const auto obs = std::find_if(actions.begin(), actions.end(), [](auto* action) { return action->text().startsWith("OBS"); });
            QVERIFY(obs != actions.end()); QVERIFY(!(*obs)->isEnabled());
            QCOMPARE(chosen(menu(controls, "streamPublishLatency")).toInt(), 4);
#endif
            QCOMPARE(captureOpens.load(), initialOpens); QVERIFY(engine.muted()); QCOMPARE(rtlaCompressorCalls.load(), 0u);
            muteWithMic->click(); QTRY_VERIFY(published(false));
            engine.setMuted(false); QTRY_VERIFY(published(true));
            choose(audio, QString()); QTRY_COMPARE(engine.config().audioInput, StreamAudioInput::Microphone);
            power->click(); QVERIFY(!engine.config().rtlaEnabled);
        }
        auto* opus = striped ? nullptr : opus_codec_decoder_create(48000, 2);
        auto* lc3 = striped ? streamLc3Create(false) : nullptr; QVERIFY(opus || lc3);
        auto freeDecoder = qScopeGuard([&] { if (opus) opus_codec_decoder_destroy(opus); if (lc3) streamLc3Destroy(lc3); });
        uint64_t audioPts = 0, videoPts = firstVideo;
        enum Content { MicrophoneOnly, UdpOnly, Mixed, AttenuatedMix };
        using Levels = std::array<double, 2>;
        auto observe = [&](Content content, Levels* levels = nullptr) {
            // Снимаем уровни после перехода кодека, а не с его хвоста при смене gain.
            const auto floor = rtlaFeedPts.load() + (levels ? 40000 : 0);
            QElapsedTimer time; time.start();
            unsigned good = 0, decoded = 0, withMic = 0, withUdp = 0;
            uint64_t peakLeft = 0, peakRight = 0;
            Levels sum{};
            while (time.elapsed() < 2800 && good < 8) {
                if (!next()) { QTest::qWait(1); continue; }
                if (out.kind == StreamRecordKind::Video) { videoPts = std::max(videoPts, out.pts); continue; }
                if (out.kind != StreamRecordKind::Audio) continue;
                if (audioPts && out.pts <= audioPts) {
                    qWarning("RTLA decoded non-monotone PTS previous=%llu got=%llu", (unsigned long long)audioPts, (unsigned long long)out.pts);
                    return false;
                }
                audioPts = out.pts;
                int16_t pcm[1920];
                const auto* bytes = reinterpret_cast<const uint8_t*>(out.data.constData());
                const auto frames = striped ? streamLc3Decode(lc3, bytes, out.data.size(), pcm) : opus_codec_decode(opus, bytes, out.data.size(), pcm, 960);
                if (frames != (striped ? 60 : 960)) { qWarning("RTLA decoded unexpected frames=%d", frames); return false; }
                if (audioPts <= floor) continue;
                uint64_t left = 0, right = 0;
                for (int i = 0; i < frames; ++i) { left += std::abs(int(pcm[2 * i])); right += std::abs(int(pcm[2 * i + 1])); }
                const bool haveUdp = left > unsigned(frames * 2800);
                const bool haveMicrophone = right > unsigned(frames * 1100);
                ++decoded; withMic += haveMicrophone; withUdp += haveUdp;
                peakLeft = std::max(peakLeft, left / frames); peakRight = std::max(peakRight, right / frames);
                if (haveUdp == (content != MicrophoneOnly) && (content == AttenuatedMix || haveMicrophone == (content != UdpOnly))) {
                    ++good; sum[0] += double(left) / frames; sum[1] += double(right) / frames;
                }
            }
            if (good < 8) qWarning("RTLA viewer content=%d after_pts=%llu last_pts=%llu decoded=%u matching=%u mic=%u udp=%u peak_pcm=%llu/%llu",
                int(content), (unsigned long long)floor, (unsigned long long)audioPts, decoded, good, withMic, withUdp,
                (unsigned long long)peakLeft, (unsigned long long)peakRight);
            if (levels && good) *levels = {sum[0] / good, sum[1] / good};
            return good == 8;
        };
        auto samples = [](unsigned phase) {
            std::vector<RtlaImpulse> result;
            const std::lock_guard<std::mutex> guard(rtlaProbeLock);
            for (const auto& impulse : rtlaImpulses) if (impulse.phase == phase) result.push_back(impulse);
            return result;
        };
        QVERIFY(observe(MicrophoneOnly));
        rtlaProbePhase = 1; QTRY_VERIFY(samples(1).size() >= 8); rtlaProbePhase = 0;
        const auto opens = captureOpens.load();
        engine.setMuted(true); QTRY_VERIFY(published(false));
        power->click(); QVERIFY(power->isChecked()); QVERIFY(engine.muted()); QVERIFY(engine.config().rtlaEnabled);
        QCOMPARE(engine.config().audioInput, StreamAudioInput::Microphone);
        QCOMPARE(captureOpens.load(), opens); QCOMPARE(member.source.source_epoch, epoch);
        controls.close();
        QTRY_COMPARE(engine.rtlaInput().status().audio.listenState, rtla::ListenState::open);
        engine.setMuted(false); QTRY_VERIFY(published(true));
        rtlaProbePhase = 2; QTRY_VERIFY(samples(2).size() >= 8); rtlaProbePhase = 0;
        auto sender = std::make_unique<RtlaSenderFixture>(port, false);
        QVERIFY(observe(Mixed)); QVERIFY(videoPts > firstVideo);
        rtlaProbePhase = 3; QTRY_VERIFY(samples(3).size() >= 8); rtlaProbePhase = 0;
        const auto baseline = samples(1).front();
        std::array<int64_t, 3> encodedP50{}, encodedP95{}, feedP50{}, feedP95{}, leadP50{};
        for (unsigned phase = 1; phase <= 3; ++phase) {
            std::vector<int64_t> encoded, feed, lead;
            for (const auto& sample : samples(phase)) {
                QCOMPARE(sample.offset, baseline.offset); // Маркер в том же месте кадра для одного и того же шага PCM.
                const int64_t micPts = int64_t(sample.pts) + int64_t(sample.offset) * 1000000 / 48000;
                encoded.push_back(sample.encoded - sample.injected); feed.push_back(sample.admitted - sample.injected);
                lead.push_back(sample.injected - micPts);
            }
            std::sort(encoded.begin(), encoded.end()); std::sort(feed.begin(), feed.end()); std::sort(lead.begin(), lead.end());
            const auto idx = phase - 1;
            encodedP50[idx] = encoded[encoded.size() / 2]; encodedP95[idx] = encoded[(encoded.size() * 95 - 1) / 100];
            feedP50[idx] = feed[feed.size() / 2]; feedP95[idx] = feed[(feed.size() * 95 - 1) / 100]; leadP50[idx] = lead[lead.size() / 2];
            qInfo("RTLA timing %s phase=%u offset=%u dsp_us p50=%lld p95=%lld feed_us p50=%lld p95=%lld capture_to_pts_delta_us=%lld",
                striped ? "LC3plus" : "Opus", phase, baseline.offset, (long long)encodedP50[idx], (long long)encodedP95[idx],
                (long long)feedP50[idx], (long long)feedP95[idx], (long long)(leadP50[idx] - leadP50[0]));
            QVERIFY2(feedP50[idx] - feedP50[0] < 1250, "Mixer added at least one RTLA playout period to microphone PCM");
        }
        connect(&engine, &StreamPublishEngine::telemetryChanged, &controls,
            [&](const stream_publisher_status& status) { realCompressorEnabled = status.compressor_enabled; });
        QCOMPARE(chat_setting_set(inst, "radio_compressor_enabled", "1"), 0);
        QTRY_VERIFY(realCompressorEnabled);
        Levels normal{}, attenuated{};
        QVERIFY(observe(Mixed, &normal));
        rtlaGainProbe = true;
        QVERIFY(observe(AttenuatedMix, &attenuated));
        rtlaGainProbe = false;
        qInfo("RTLA compressor scope %s UDP mean=%.1f->%.1f microphone mean=%.1f->%.1f compressor_calls=%u udp_at_compressor=%u",
            striped ? "LC3plus" : "Opus", normal[0], attenuated[0], normal[1], attenuated[1],
            rtlaCompressorCalls.load(), rtlaUdpAtCompressor.load());
        QVERIFY(std::abs(attenuated[0] / normal[0] - 1) < 0.15);
        QVERIFY(attenuated[1] < normal[1] * 0.65);
        QCOMPARE(rtlaUdpAtCompressor.load(), 0u);
        QCOMPARE(chat_setting_set(inst, "radio_compressor_enabled", "0"), 0);
        QTRY_VERIFY(!realCompressorEnabled);
        controls.show(); button->click();
        engine.setMuted(true); QTRY_VERIFY(published(false));
        muteWithMic->click(); QVERIFY(!engine.config().rtlaMuteWithMic); QVERIFY(engine.muted());
        QTRY_VERIFY(published(true)); QVERIFY(observe(UdpOnly));
        power->click(); QTRY_VERIFY(published(false));
        power->click(); QTRY_VERIFY(published(true)); QVERIFY(observe(UdpOnly));
        muteWithMic->click(); QVERIFY(engine.config().rtlaMuteWithMic); QTRY_VERIFY(published(false));
        engine.setMuted(false); QTRY_VERIFY(published(true));
        controls.close();
        QVERIFY(observe(Mixed));
        QVERIFY(engine.setRtlaEnabled(false));
        QTRY_VERIFY(rtlaTestPortFree(port)); QVERIFY(published(true)); QVERIFY(observe(MicrophoneOnly));
        QVERIFY(engine.setRtlaEnabled(true)); QVERIFY(observe(Mixed));
        QCOMPARE(captureOpens.load(), opens); QCOMPARE(member.source.source_epoch, epoch);
        engine.setMicVadSettings({StreamGateMode::Silero, 15});
        {
            silentMicrophone = true;
            auto restoreMicPcm = qScopeGuard([] { silentMicrophone = false; });
            QTRY_VERIFY_WITH_TIMEOUT(engine.micVadState() == StreamVadState::Reduced, 6500);
            QVERIFY(engine.micVadReading() && !engine.micVadReading()->speech);
            QVERIFY(observe(UdpOnly)); QVERIFY(published(true)); QCOMPARE(member.source.source_epoch, epoch);
            engine.setMuted(true); QVERIFY(!engine.micVadReading());
            engine.setMuted(false);
        }
        engine.setMicVadSettings({StreamGateMode::Off, 15}); QVERIFY(observe(Mixed));
        if (!striped) {
            auto narrow = rtla; narrow.minMs = 3; narrow.maxMs = 15; // Между блоком захвата (10 мс) и кадром Opus (20 мс).
            QCOMPARE(engine.rtlaInput().status().audio.hostBlock, 480u);
            QVERIFY(engine.rtlaInput().setConfig(narrow).empty());
            QVERIFY(observe(Mixed)); QVERIFY(!engine.rtlaInput().status().audio.maxBelowBlock);
        }
        auto shortBuffer = rtla; shortBuffer.minMs = shortBuffer.maxMs = 1;
        QVERIFY(engine.rtlaInput().setConfig(shortBuffer).empty());
        QTRY_VERIFY(engine.rtlaInput().status().audio.maxBelowBlock);
        QVERIFY(observe(MicrophoneOnly));
        QVERIFY(engine.rtlaInput().setConfig(rtla).empty());
        QTRY_VERIFY(!engine.rtlaInput().status().audio.maxBelowBlock);
        QVERIFY(observe(Mixed));
        sender.reset();
        QTRY_VERIFY(!engine.rtlaInput().status().audio.sources.front().peer.port);
        QVERIFY(published(true)); QVERIFY(observe(MicrophoneOnly));
        sender = std::make_unique<RtlaSenderFixture>(port, false);
        QTRY_VERIFY(engine.rtlaInput().status().audio.sources.front().playing);
        QVERIFY(observe(Mixed));
        const auto devices = SoundManager::enumerateCaptureDevices(); QVERIFY(!devices.isEmpty());
        {
            slowCaptureClose = true;
            auto restoreClose = qScopeGuard([] { slowCaptureClose = false; });
            engine.setMicVadSettings({StreamGateMode::Silero, 15}); QTRY_VERIFY(engine.micVadReading().has_value());
            sound->setDevices({}, devices.front().id);
            QCOMPARE(engine.config().audioInput, StreamAudioInput::None);
            QVERIFY(!engine.micVadReading());
            QVERIFY(observe(UdpOnly));
            QTRY_COMPARE(engine.config().audioInput, StreamAudioInput::Microphone);
            QTRY_VERIFY(engine.micVadReading().has_value()); engine.setMicVadSettings({StreamGateMode::Off, 15});
            QVERIFY(observe(Mixed)); QCOMPARE(captureOpens.load(), opens + 1);
        }
        suppressMicrophone = true;
        QTRY_COMPARE(engine.config().audioInput, StreamAudioInput::None);
        QVERIFY(published(true)); QVERIFY(observe(UdpOnly));
        const auto callsWithoutMic = rtlaCompressorCalls.load();
        AudioCaptureLease unusedMicrophone; QTRY_VERIFY(unusedMicrophone.acquire()); unusedMicrophone.release();
        QCOMPARE(captureOpens.load(), opens + 1);
        controls.show(); button->click();
        engine.setMuted(true); QTRY_VERIFY(published(false));
        muteWithMic->click(); QTRY_VERIFY(published(true)); QVERIFY(observe(UdpOnly));
        QCOMPARE(rtlaCompressorCalls.load(), callsWithoutMic);
        power->click(); QTRY_VERIFY(published(false));
        QVERIFY(engine.running()); QCOMPARE(member.source.source_epoch, epoch);
        QTRY_VERIFY(rtlaTestPortFree(port));
        suppressMicrophone = false;
        choose(audio, QString()); QTRY_COMPARE(engine.config().audioInput, StreamAudioInput::Microphone);
        engine.setMuted(false);
        QTRY_VERIFY(published(true)); QCOMPARE(member.source.source_epoch, epoch); QVERIFY(captureOpens.load() > opens + 1);
        QVERIFY(waitKind(StreamRecordKind::Audio, audioPts + 1));
        QVERIFY(errors.isEmpty()); engine.stop(); QTRY_VERIFY(!engine.active());
#else
        QSKIP("Capture and null audio instrumentation unavailable");
#endif
    }
    void startWithDirectCaptureChoice() {
#if defined(HAVE_STREAM_CAPTURE) && defined(TEST_NULL_AUDIO) && defined(HAVE_FFMPEG)
        if (!qEnvironmentVariableIsSet("UTUN_TEST_SCREEN_CAPTURE")) QSKIP("Run under isolated Xvfb");
        auto* sound = SoundManager::instance(); QVERIFY(sound->init());
        sound->setDevices({}, {}); sound->setDirectAlsa(true);
        auto reset = qScopeGuard([sound] { sound->setDirectAlsa(false); sound->shutdown(); });
        audioEncodes = 0;
        StreamPublishEngine engine;
        QTRY_VERIFY_WITH_TIMEOUT(!engine.sources().isEmpty(), 5000);
        connect(&engine, &StreamPublishEngine::softwareEncodingRequested, &engine,
            [&engine](uint64_t generation) { engine.answerSoftwareEncoding(generation, true); });
        StreamPublishConfig config; config.video.width = 320; config.video.height = 180; config.video.fps = 15; config.audioInput = StreamAudioInput::Microphone;
        for (const auto& source : engine.sources()) if (source.kind == StreamVideoSource::Screen) { config.source = source; break; }
        QVERIFY(!config.source.id.isEmpty());
        auto warning = []() -> QMessageBox* {
            for (auto* widget : QApplication::topLevelWidgets())
                if (widget->objectName() == "linuxDirectCaptureUnavailable" && widget->isVisible()) return qobject_cast<QMessageBox*>(widget);
            return nullptr;
        };
        QVERIFY(engine.start(channel, config));
        QTRY_VERIFY(engine.active() && engine.running() && warning());
        QTRY_VERIFY(audioEncodes.load() > 2);
        QTest::qWait(350);
        QVERIFY(engine.running() && engine.config().hasAudio() && warning());
        auto* box = warning();
        for (auto* button : box->buttons()) if (box->buttonRole(button) == QMessageBox::ActionRole) { button->click(); break; }
        QTRY_VERIFY_WITH_TIMEOUT(audioEncodes.load() > 0, 5000);
        QVERIFY(engine.running() && sound->directAlsa());
        QVERIFY(engine.setAudioInput(StreamAudioInput::None));
        QVERIFY(engine.setAudioInput(StreamAudioInput::Microphone));
        QTRY_VERIFY_WITH_TIMEOUT(engine.running() && !engine.config().hasAudio() && warning(), 2000);
        warning()->reject();
        QTRY_VERIFY_WITH_TIMEOUT(!warning(), 2000);
        QVERIFY(engine.running() && !engine.config().hasAudio());
        engine.stop();
        QTRY_VERIFY_WITH_TIMEOUT(!engine.active(), 4000);
#else
        QSKIP("Capture and encoder instrumentation unavailable");
#endif
    }
    void startWithoutMicrophone_data() {
        QTest::addColumn<int>("scenario");
        QTest::newRow("no-capture-device") << 0;
        QTest::newRow("selected-device-unavailable") << 1;
        QTest::newRow("explicit-no-audio") << 2;
    }
    void startWithoutMicrophone() {
#if defined(HAVE_STREAM_CAPTURE) && defined(TEST_NULL_AUDIO)
        if (!qEnvironmentVariableIsSet("UTUN_TEST_SCREEN_CAPTURE")) QSKIP("Run under isolated Xvfb");
        QFETCH(int, scenario);
        auto* sound = SoundManager::instance(); QVERIFY(sound->init());
        sound->setDevices(QString(), scenario == 1 ? QStringLiteral("unavailable-input") : QString());
        failCaptureOpen = scenario == 0; audioEncodes = 0; captureOpens = 0;
        auto reset = qScopeGuard([sound] { failCaptureOpen = false; sound->setDevices(QString(), QString()); sound->shutdown(); });
        StreamPublishEngine engine;
        QTRY_VERIFY_WITH_TIMEOUT(!engine.sources().isEmpty(), 5000);
        connect(&engine, &StreamPublishEngine::softwareEncodingRequested, &engine,
            [&engine](uint64_t generation) { engine.answerSoftwareEncoding(generation, true); });
        QSignalSpy errors(&engine, &StreamPublishEngine::errorOccurred);
        StreamPublishConfig config; config.audioInput = scenario != 2 ? StreamAudioInput::Microphone : StreamAudioInput::None;
        config.video.width = 320; config.video.height = 180; config.video.fps = 15;
        for (const auto& source : engine.sources()) if (source.kind == StreamVideoSource::Screen) { config.source = source; break; }
        QVERIFY(!config.source.id.isEmpty()); QVERIFY(engine.start(channel, config)); QTRY_VERIFY(!engine.config().hasAudio());
        stream_member_state member{};
        QTRY_VERIFY(stream_member_load(inst, group, stream_address_read(inst->my_ed25519_pubkey), &member, nullptr) == STREAM_OK && member.published);
        QVERIFY(gui_stream_open(210, channel, inst->my_ed25519_pubkey, member.source.source_epoch));
        auto closeViewer = qScopeGuard([] { gui_stream_stop(210); });
        StreamRecord out; QVERIFY(record(210, StreamRecordKind::Opened, out)); QVERIFY(record(210, StreamRecordKind::Video, out));
        QCOMPARE(out.format.audio_codec, uint8_t(STREAM_MEDIA_OPUS_STEREO));
        if (scenario == 2) QCOMPARE(audioEncodes.load(), 0u);
        QTRY_VERIFY(stream_member_load(inst, group, stream_address_read(inst->my_ed25519_pubkey), &member, nullptr) == STREAM_OK && !member.audio_enabled);
        if (scenario == 2) QCOMPARE(captureOpens.load(), 0u);
        AudioCaptureLease microphone; QVERIFY(microphone.acquire()); microphone.release();
        QVERIFY(engine.running()); QVERIFY(errors.isEmpty());
        DEBUG_INFO(DEBUG_CATEGORY_STREAM, "fixture video without microphone scenario=%d audio_codec=%u capture_opens=%u",
            scenario, out.format.audio_codec, captureOpens.load());
        StreamPublishWindow controls(&engine, channel);
        auto* audio = menu(controls, "streamAudioSource");
        QVERIFY(audio->menuAction()->isEnabled()); QVERIFY(choices(audio).front()->isEnabled());
        failCaptureOpen = false;
        const auto encodesBeforeMic = audioEncodes.load();
        choose(audio, QString()); // Включается и при неизменившемся общем ID микрофона.
        QTRY_VERIFY(engine.config().hasAudio()); QTRY_VERIFY(audioEncodes.load() > encodesBeforeMic);
        stream_member_state enabled{};
        QTRY_VERIFY(stream_member_load(inst, group, stream_address_read(inst->my_ed25519_pubkey), &enabled, nullptr) == STREAM_OK && enabled.audio_enabled);
        QCOMPARE(enabled.source.source_epoch, member.source.source_epoch);
        QVERIFY(record(210, StreamRecordKind::Audio, out));
        const auto audioPts = out.pts;
        choose(audio, QVariant());
        QVERIFY(!engine.config().hasAudio()); QVERIFY(engine.running()); QVERIFY(audio->menuAction()->isEnabled());
        stream_member_state disabled{};
        QTRY_VERIFY(stream_member_load(inst, group, stream_address_read(inst->my_ed25519_pubkey), &disabled, nullptr) == STREAM_OK && !disabled.audio_enabled);
        QCOMPARE(disabled.source.source_epoch, member.source.source_epoch);
        choose(audio, QString());
        QTRY_VERIFY(engine.config().hasAudio());
        do { QVERIFY(record(210, StreamRecordKind::Audio, out)); } while (out.pts <= audioPts);
        QVERIFY(engine.running()); QVERIFY(errors.isEmpty());
        DEBUG_INFO(DEBUG_CATEGORY_STREAM, "fixture live audio selection scenario=%d toggles=3 epoch=%llx audio_PTS=%llu->%llu",
            scenario, (unsigned long long)member.source.source_epoch, (unsigned long long)audioPts, (unsigned long long)out.pts);
        engine.stop(); QTRY_VERIFY_WITH_TIMEOUT(!engine.active(), 4000);
#else
        QSKIP("Capture and null audio instrumentation unavailable");
#endif
    }
    void lc3LiveBitrate() {
        if (!streamLc3Available()) QSKIP("LC3plus library unavailable");
        auto* encoder = streamLc3Create(true);
        auto* decoder = streamLc3Create(false);
        auto release = qScopeGuard([&] { streamLc3Destroy(encoder); streamLc3Destroy(decoder); });
        QVERIFY(encoder && decoder);
        int16_t pcm[2 * STREAM_MEDIA_LC3PLUS_SAMPLES]{};
        uint8_t packet[STREAM_MEDIA_LC3PLUS_MAX_BYTES]{};
        for (int kbps : {256, 320, 384, 256}) {
            const int size = streamLc3Encode(encoder, pcm, packet, kbps, sizeof(packet));
            QCOMPARE(size, kbps * 5 / 32);
            QCOMPARE(streamLc3Decode(decoder, packet, size, pcm), STREAM_MEDIA_LC3PLUS_SAMPLES);
        }
        QVERIFY(streamLc3Encode(encoder, pcm, packet, 384, 40) < 0);
        QVERIFY(streamLc3Decode(decoder, packet, 41, pcm) < 0);
    }

    // stream_worker_smoke обменивается этими пакетами с APK. У каждого отправителя своя пара частот.
    void lc3Stereo() {
        const auto dir = qEnvironmentVariable("UTUN_TEST_LC3_DIR");
        if (dir.isEmpty() && !streamLc3Available()) QSKIP("LC3plus library unavailable");
        constexpr int samples = STREAM_MEDIA_LC3PLUS_SAMPLES, bytes = STREAM_MEDIA_LC3PLUS_BYTES, count = 240;
        constexpr double step = 2 * 3.141592653589793 / 48000;
        QFile input(QDir(dir).filePath("android.lc3"));
        const bool imported = !dir.isEmpty() && input.exists();
        QByteArray packets(count * bytes, Qt::Uninitialized);
        if (imported) {
            QVERIFY(input.open(QIODevice::ReadOnly)); QCOMPARE(input.size(), packets.size());
            QCOMPARE(input.read(packets.data(), packets.size()), packets.size());
        } else {
            auto* encoder = streamLc3Create(true); QVERIFY(encoder);
            auto release = qScopeGuard([&] { streamLc3Destroy(encoder); });
            for (int i = 0; i < count; ++i) {
                int16_t pcm[2 * samples];
                for (int j = 0; j < samples; ++j) for (int c = 0; c < 2; ++c)
                    pcm[2 * j + c] = int16_t(6000 * std::sin(step * (500 + c * 400) * (i * samples + j)));
                QCOMPARE(streamLc3Encode(encoder, pcm, reinterpret_cast<uint8_t*>(packets.data()) + i * bytes), bytes);
            }
            if (!dir.isEmpty()) {
                QFile output(QDir(dir).filePath("desktop.lc3"));
                QVERIFY(output.open(QIODevice::WriteOnly | QIODevice::NewOnly)); QCOMPARE(output.write(packets), packets.size());
            }
        }
        auto* decoder = streamLc3Create(false); QVERIFY(decoder);
        auto release = qScopeGuard([&] { streamLc3Destroy(decoder); });
        double x[2]{}, y[2]{};
        for (int i = 0; i < count; ++i) {
            int16_t pcm[2 * samples];
            QCOMPARE(streamLc3Decode(decoder, reinterpret_cast<const uint8_t*>(packets.constData()) + i * bytes, bytes, pcm), samples);
            if (i < count / 3) continue;
            for (int j = 0; j < samples; ++j) for (int c = 0; c < 2; ++c) {
                double phase = step * ((imported ? 400 : 500) + c * 400) * (i * samples + j);
                x[c] += pcm[2 * j + c] * std::cos(phase); y[c] += pcm[2 * j + c] * std::sin(phase);
            }
        }
        for (int c = 0; c < 2; ++c) {
            double amplitude = 2 * std::hypot(x[c], y[c]) / ((count - count / 3) * samples);
            qInfo("LC3plus %s -> desktop channel=%d amplitude=%.1f", imported ? "Android" : "desktop", c, amplitude);
            QVERIFY(amplitude > 4500 && amplitude < 7500);
        }
    }
    void microphoneChunks() {
#ifdef TEST_NULL_AUDIO
        auto* sound = SoundManager::instance();
        QVERIFY(sound->init());
        sound->setDevices({}, {});
        const auto reset = qScopeGuard([&] {
            AudioCapture::setMicStages({true, true, true, true, true, true});
            sound->shutdown();
        });
        const std::array<bool, 6> fast{false, false, false, true, true, true};
        AudioCapture::setMicStages(fast);
        std::atomic<unsigned> small{0}, processed{0}, meters{0}, wrong{0};
        AudioCapture capture(AudioCapture::Measurement::AecBand);
        auto meter = [&](const AudioCapture::Frame& f) { if (f.frames == 480) ++meters; };
        capture.setStreamChunks(meter);
        QVERIFY(capture.open({}, AudioCapture::Role::Stream, 2, 1, [](int, int) { return true; }, [] {},
            [&](const AudioCapture::Frame& f) {
                if (f.missing) return;
                if (capture.streamChunks() && f.frames < 480) ++small;
                else if (!capture.streamChunks() && f.frames == 480) ++processed;
                else ++wrong;
            }, true));
        QVERIFY(capture.streamChunks());
        QTRY_VERIFY(small >= 8 && meters > 0);
        AudioCapture::setMicStages({false, false, true, true, true, true});
        QVERIFY(!capture.streamChunks());
        QTRY_VERIFY(processed >= 2);
        AudioCapture::setMicStages(fast);
        const auto before = small.load();
        QTRY_VERIFY(small > before);
        capture.setStreamChunks({});
        QVERIFY(!capture.streamChunks());
        const auto count = processed.load();
        QTRY_VERIFY(processed > count);
        capture.close();
        QCOMPARE(wrong.load(), 0u);
#else
        QSKIP("Null audio instrumentation unavailable");
#endif
    }
    void microphoneStartupBacklog_data() {
        QTest::addColumn<int>("stripes");
        QTest::addColumn<bool>("chunks");
        QTest::newRow("opus") << 0 << false;
        QTest::newRow("lc3-whole") << 1 << false;
        QTest::newRow("lc3-four") << 4 << false;
        QTest::newRow("lc3-whole-chunks") << 1 << true;
        QTest::newRow("lc3-four-chunks") << 4 << true;
    }
    void microphoneStartupBacklog() {
#if defined(HAVE_STREAM_CAPTURE) && defined(TEST_NULL_AUDIO) && defined(HAVE_FFMPEG)
        QFETCH(int, stripes);
        QFETCH(bool, chunks);
        if (stripes && !streamLc3Available()) QSKIP("LC3plus library unavailable");
        auto* sound = SoundManager::instance(); QVERIFY(sound->init()); sound->setDevices({}, {});
        qputenv("UTUN_STREAM_CAPTURE_FIXTURE", "camera-fast");
        failHardware = trackStartup = true;
        encodedBitrate = 0;
        const int savedKbps = audio_path::streamOpus.get();
        if (chunks) AudioCapture::setMicStages({false, false, false, true, true, true});
        const auto reset = qScopeGuard([&] {
            audio_path::streamOpus.set(savedKbps);
            if (chunks) AudioCapture::setMicStages({true, true, true, true, true, true});
            failHardware = trackStartup = false; firstMicDelayMs = 0;
            qunsetenv("UTUN_STREAM_CAPTURE_FIXTURE"); sound->shutdown();
            const std::lock_guard guard(obsFeedLock); startupAudio.clear(); startupVideo = 0;
        });
        StreamPublishEngine engine;
        if (chunks) engine.setMicVadSettings({StreamGateMode::Off, 15});
        QTRY_VERIFY(!engine.sources().isEmpty());
        StreamPublishConfig cfg; cfg.source = engine.sources().first(); cfg.video.width = 160; cfg.video.height = 96;
        cfg.setInputFps(60); cfg.stripes = stripes;
        QSignalSpy errors(&engine, &StreamPublishEngine::errorOccurred);
        connect(&engine, &StreamPublishEngine::softwareEncodingRequested, &engine,
            [&](quint64 ticket) { engine.answerSoftwareEncoding(ticket, true); });
        engine.setPreview(true, cfg); engine.setMicPreview(true, stripes != 0);
        QTRY_VERIFY(engine.previewFrame().isValid());
        QTest::qWait(100);
        // Пока издатель занят, микрофон продолжает отдавать блоки DSP или короткие порции.
        firstMicDelayMs = 160;
        const auto begin = int64_t(stream_latency_now());
        QVERIFY(engine.start(channel, cfg));
        const auto firstMic = [] {
            const std::lock_guard guard(obsFeedLock);
            return std::any_of(startupAudio.begin(), startupAudio.end(), [](const auto& packet) { return packet.queuedUs >= 0; });
        };
        QTRY_VERIFY_WITH_TIMEOUT(firstMic(), 2500);
        if (!stripes) {
            QCOMPARE(encodedBitrate.load(), savedKbps * 1000);
            for (int kbps : audio_path::streamOpusRates) {
                audio_path::streamOpus.set(kbps);
                QTRY_COMPARE_WITH_TIMEOUT(encodedBitrate.load(), kbps * 1000, 1000);
            }
        }
        engine.stop();
        QTRY_VERIFY_WITH_TIMEOUT(!engine.active(), 1500);
        QVERIFY(errors.isEmpty()); QCOMPARE(firstMicDelayMs.load(), 0);
        const auto& first = *std::find_if(startupAudio.begin(), startupAudio.end(), [](const auto& packet) { return packet.queuedUs >= 0; });
        const auto age = first.sentUs - begin - int64_t(first.pts);
        qInfo("First live PCM stripes=%d stall_ms=160 queue_us=%lld pts_age_us=%lld", stripes, (long long)first.queuedUs, (long long)age);
        QCOMPARE(first.pts, startupAudio.front().pts); // Готовый вход превью не требует тишины, иначе пауза DSP создаёт GAP.
        QVERIFY(first.queuedUs < 50000);
        QVERIFY(age < 100000);
#else
        QSKIP("Capture and null audio instrumentation unavailable");
#endif
    }
    void delayedMicrophone_data() {
        QTest::addColumn<int>("stripes");
        QTest::addColumn<bool>("opening");
        QTest::newRow("opus") << 0 << true;
        QTest::newRow("lc3plus") << 4 << true;
        QTest::newRow("first-pcm-opus") << 0 << false;
        QTest::newRow("first-pcm-lc3-whole") << 1 << false;
        QTest::newRow("first-pcm-lc3-four") << 4 << false;
    }
    void delayedMicrophone() {
#if defined(HAVE_STREAM_CAPTURE) && defined(TEST_NULL_AUDIO) && defined(HAVE_FFMPEG)
        QFETCH(int, stripes);
        QFETCH(bool, opening);
        const bool striped = stripes != 0;
        if (striped && !streamLc3Available()) QSKIP("LC3plus library unavailable");
        auto* sound = SoundManager::instance(); QVERIFY(sound->init()); sound->setDevices({}, {});
        qputenv("UTUN_STREAM_CAPTURE_FIXTURE", "camera-fast");
        failHardware = trackStartup = true;
        holdCaptureOpen = opening; suppressMicrophone = !opening;
        const auto reset = qScopeGuard([&] {
            failHardware = holdCaptureOpen = suppressMicrophone = trackStartup = false;
            qunsetenv("UTUN_STREAM_CAPTURE_FIXTURE"); sound->shutdown();
            const std::lock_guard guard(obsFeedLock); startupAudio.clear(); startupVideo = 0;
        });
        StreamPublishEngine engine;
        QTRY_VERIFY(!engine.sources().isEmpty());
        StreamPublishConfig cfg; cfg.source = engine.sources().first(); cfg.video.width = 160; cfg.video.height = 96;
        cfg.setInputFps(60); cfg.stripes = stripes;
        QSignalSpy errors(&engine, &StreamPublishEngine::errorOccurred);
        connect(&engine, &StreamPublishEngine::softwareEncodingRequested, &engine,
            [&](quint64 ticket) { engine.answerSoftwareEncoding(ticket, true); });
        const auto opens = captureOpens.load();
        engine.setPreview(true, cfg);
        if (!opening) engine.setMicPreview(true, striped);
        QTRY_VERIFY(engine.previewFrame().isValid());
        if (!opening) QTRY_VERIFY(captureOpens > opens);
        QElapsedTimer clock; clock.start();
        QVERIFY(engine.start(channel, cfg));
        const auto startMs = clock.elapsed();
        QVERIFY(startMs < 250);
        QTRY_VERIFY(captureOpens > opens);
        const auto started = [] {
            const std::lock_guard guard(obsFeedLock);
            return startupVideo >= 2 && startupAudio.size() >= 3;
        };
        QTRY_VERIFY_WITH_TIMEOUT(started(), 1000);
        if (opening) QTest::qWait(350); // Открывающийся драйвер ещё не обязан отдавать звук.
        QVERIFY(engine.config().hasAudio());
        size_t silent;
        { const std::lock_guard guard(obsFeedLock); silent = startupAudio.size(); if (opening) QVERIFY(startupVideo > 6); }
        holdCaptureOpen = suppressMicrophone = false;
        QTest::qWait(300);
        QVERIFY(errors.isEmpty() && engine.running() && engine.config().hasAudio());
        engine.stop();
        QTRY_VERIFY_WITH_TIMEOUT(!engine.active(), 1200);
        auto* opus = striped ? nullptr : opus_codec_decoder_create(48000, 2);
        auto* lc3 = striped ? streamLc3Create(false) : nullptr; QVERIFY(opus || lc3);
        auto freeDecoder = qScopeGuard([&] { if (opus) opus_codec_decoder_destroy(opus); if (lc3) streamLc3Destroy(lc3); });
        int peak = 0;
        const auto period = striped ? 1250u : 20000u;
        for (size_t i = 0; i < startupAudio.size(); ++i) {
            const auto& packet = startupAudio[i];
            if (i) QVERIFY(packet.pts >= startupAudio[i-1].pts + period);
            int16_t pcm[1920];
            const auto* data = reinterpret_cast<const uint8_t*>(packet.bytes.constData());
            int count = striped ? streamLc3Decode(lc3, data, packet.bytes.size(), pcm) : opus_codec_decode(opus, data, packet.bytes.size(), pcm, 960);
            QCOMPARE(count, striped ? 60 : 960);
            for (int j = 0; j < count * 2; ++j) peak = std::max(peak, std::abs(int(pcm[j])));
            if (i < silent) QVERIFY(peak < 20);
        }
        QVERIFY(peak > 100);
        qInfo("Delayed microphone codec=%s delay=%s start_ms=%lld silence=%zu audio=%zu video=%u peak=%d",
            striped ? "LC3plus" : "Opus", opening ? "open" : "first PCM", (long long)startMs, silent, startupAudio.size(), startupVideo, peak);
        if (!opening) return;
        holdCaptureOpen = true;
        const auto before = captureOpens.load();
        QVERIFY(engine.start(channel, cfg));
        QTRY_VERIFY(captureOpens > before);
        clock.restart(); engine.stop();
        QVERIFY(clock.elapsed() < 250);
        holdCaptureOpen = false;
        QTRY_VERIFY_WITH_TIMEOUT(!engine.active(), 1200);
        QVERIFY(errors.isEmpty());
#else
        QSKIP("Capture and encoder instrumentation unavailable");
#endif
    }
    void microphoneFailure_data() {
        QTest::addColumn<bool>("initialFailure");
        QTest::newRow("no-first-frame") << true;
        QTest::newRow("stops-after-silence") << false;
    }
    void microphoneFailure() {
#if defined(HAVE_STREAM_CAPTURE) && defined(TEST_NULL_AUDIO) && defined(HAVE_FFMPEG)
        if (!qEnvironmentVariableIsSet("UTUN_TEST_SCREEN_CAPTURE")) QSKIP("Run under isolated Xvfb");
        QFETCH(bool, initialFailure);
        auto* sound = SoundManager::instance(); QVERIFY(sound->init());
        failHardware = true; suppressMicrophone = initialFailure; silentMicrophone = true; slowCaptureClose = true;
        softwareOpens = 0; hardwareOpens = 0; audioEncodes = 0; captureOpens = 0;
        auto reset = qScopeGuard([sound] {
            failHardware = suppressMicrophone = silentMicrophone = slowCaptureClose = false; sound->shutdown();
        });
        StreamPublishEngine engine;
        if (StreamPublishEngine::supported()) QTRY_VERIFY_WITH_TIMEOUT(!engine.sources().isEmpty(), 5000);
        StreamPublishWindow controls(&engine, channel);
        QSignalSpy errors(&engine, &StreamPublishEngine::errorOccurred);
        QSignalSpy requests(&engine, &StreamPublishEngine::softwareEncodingRequested);
        connect(&engine, &StreamPublishEngine::softwareEncodingRequested, &engine,
            [&engine](uint64_t generation) { engine.answerSoftwareEncoding(generation, true); });
        StreamPublishConfig config; config.video.width = 320; config.video.height = 180; config.video.fps = 15;
        for (const auto& source : engine.sources()) if (source.kind == StreamVideoSource::Screen) { config.source = source; break; }
        QVERIFY(engine.start(channel, config));
        if (!initialFailure) {
            QTRY_VERIFY(audioEncodes.load() > 0); QVERIFY(errors.isEmpty());
            QTest::qWait(500); QVERIFY(engine.config().hasAudio()); // Цифровая тишина продолжает поступать: это не timeout.
        }
        stream_member_state before{};
        QTRY_VERIFY(stream_member_load(inst, group, stream_address_read(inst->my_ed25519_pubkey), &before, nullptr) == STREAM_OK && before.published);
        suppressMicrophone = true;
        QElapsedTimer clock; clock.start(); qint64 previous = clock.elapsed(), maxGap = 0;
        QTimer heartbeat; heartbeat.setInterval(10);
        connect(&heartbeat, &QTimer::timeout, this, [&] {
            auto now = clock.elapsed(); maxGap = std::max(maxGap, now - previous); previous = now;
        });
        heartbeat.start(); QTRY_VERIFY_WITH_TIMEOUT(!engine.config().hasAudio(), 800);
        const qint64 timeoutMs = clock.elapsed(); QVERIFY(timeoutMs < 800);
        QVERIFY(engine.running()); QVERIFY(errors.isEmpty());
        QVERIFY(!chosen(menu(controls, "streamAudioSource")).isValid());
        stream_member_state after{};
        QTRY_VERIFY(stream_member_load(inst, group, stream_address_read(inst->my_ed25519_pubkey), &after, nullptr) == STREAM_OK && !after.audio_enabled);
        QVERIFY(after.published); QCOMPARE(after.source.source_epoch, before.source.source_epoch);
        QVERIFY(gui_stream_open(211, channel, inst->my_ed25519_pubkey, after.source.source_epoch));
        auto closeViewer = qScopeGuard([] { gui_stream_stop(211); });
        StreamRecord out; QVERIFY(record(211, StreamRecordKind::Opened, out)); QVERIFY(record(211, StreamRecordKind::Video, out));
        const auto firstPts = out.pts;
        QTest::qWait(1100);
        do { QVERIFY(record(211, StreamRecordKind::Video, out)); } while (out.pts <= firstPts + 1000000);
        QCOMPARE(out.format.audio_codec, uint8_t(STREAM_MEDIA_OPUS_STEREO)); // Формат эпохи сохраняется, audio_enabled уже снят.
        QVERIFY(engine.running()); QVERIFY(errors.isEmpty());
        heartbeat.stop(); QVERIFY2(maxGap < 400, qPrintable(QString::number(maxGap)));
        QCOMPARE(captureOpens.load(), 1u);
        AudioCaptureLease microphone; QVERIFY(microphone.acquire()); microphone.release();
        if (initialFailure) QVERIFY(audioEncodes.load() >= 3); // Тишина в ожидании первого физического PCM.
        DEBUG_INFO(DEBUG_CATEGORY_STREAM, "fixture microphone timeout initial=%d detected_ms=%lld video_PTS=%llu->%llu epoch=%llx audio_enabled=0",
            initialFailure, (long long)timeoutMs, (unsigned long long)firstPts, (unsigned long long)out.pts,
            (unsigned long long)after.source.source_epoch);
        suppressMicrophone = false;
        choose(menu(controls, "streamAudioSource"), QString());
        QVERIFY(engine.config().hasAudio());
        QTRY_VERIFY(stream_member_load(inst, group, stream_address_read(inst->my_ed25519_pubkey), &after, nullptr) == STREAM_OK && after.audio_enabled);
        QCOMPARE(after.source.source_epoch, before.source.source_epoch);
        QVERIFY(record(211, StreamRecordKind::Audio, out)); QVERIFY(engine.running()); QVERIFY(errors.isEmpty());
        engine.stop(); QTRY_VERIFY_WITH_TIMEOUT(!engine.active(), 4000);
#else
        QSKIP("Capture and encoder instrumentation unavailable");
#endif
    }
    void controlsEscapeKeepsPublication() {
#if defined(HAVE_STREAM_CAPTURE) && defined(TEST_NULL_AUDIO)
        if (!qEnvironmentVariableIsSet("UTUN_TEST_SCREEN_CAPTURE")) QSKIP("Run under isolated Xvfb");
        QVERIFY(SoundManager::instance()->init());
        QLabel pattern("Publisher controls fixture"); pattern.resize(320, 180); pattern.show();
        StreamPublishEngine engine;
        if (StreamPublishEngine::supported()) QTRY_VERIFY_WITH_TIMEOUT(!engine.sources().isEmpty(), 5000); QTRY_VERIFY_WITH_TIMEOUT(!engine.codecs().isEmpty(), 15000);
        connect(&engine, &StreamPublishEngine::softwareEncodingRequested, &engine,
            [&engine](uint64_t generation) { engine.answerSoftwareEncoding(generation, true); });
        StreamPublishConfig config; config.audioInput = StreamAudioInput::None; config.video.width = 640; config.video.height = 360; config.video.fps = 15;
        for (const auto& source : engine.sources()) if (source.kind == StreamVideoSource::Screen) { config.source = source; break; }
        QVERIFY(!config.source.id.isEmpty()); QVERIFY(engine.start(channel, config));
        stream_member_state before{};
        QTRY_VERIFY_WITH_TIMEOUT(stream_member_load(inst, group, stream_address_read(inst->my_ed25519_pubkey), &before, nullptr) == STREAM_OK && before.published, 5000);
        QVERIFY(gui_stream_open(205, channel, inst->my_ed25519_pubkey, before.source.source_epoch));
        StreamRecord out; QVERIFY(record(205, StreamRecordKind::Opened, out)); QVERIFY(record(205, StreamRecordKind::Video, out));
        const uint64_t firstPts = out.pts;
        StreamPublishWindow controls(&engine, channel); controls.show(); controls.activateWindow();
        QVERIFY(QTest::qWaitForWindowActive(&controls));
        auto* preview = controls.findChild<VideoRenderWidget*>(); QVERIFY(preview);
        QTRY_VERIFY(engine.previewFrame().isValid());
        QTRY_VERIFY(!preview->grab().isNull());
        QSignalSpy closed(&controls, &StreamPublishWindow::closed);
        auto* choice = controls.findChild<QMenuBar*>(); QVERIFY(choice); choice->setFocus();
        QTest::keyClick(choice, Qt::Key_Escape);
        QTRY_COMPARE(closed.count(), 1); QVERIFY(!controls.isVisible()); QVERIFY(engine.running());
        QVERIFY(record(205, StreamRecordKind::Video, out)); QVERIFY(out.pts > firstPts);
        stream_member_state after{};
        QCOMPARE(stream_member_load(inst, group, stream_address_read(inst->my_ed25519_pubkey), &after, nullptr), STREAM_OK);
        QCOMPARE(after.source.source_epoch, before.source.source_epoch); QVERIFY(after.published);
        DEBUG_INFO(DEBUG_CATEGORY_STREAM, "fixture publisher controls Esc: epoch=%llx video_PTS=%llu->%llu running=1",
            (unsigned long long)after.source.source_epoch, (unsigned long long)firstPts, (unsigned long long)out.pts);
        gui_stream_stop(205); engine.stop(); QTRY_VERIFY_WITH_TIMEOUT(!engine.active(), 4000);
#else
        QSKIP("Publisher controls fixture requires Qt Multimedia and null audio");
#endif
    }

    void defaultSourceSelection_data() {
        QTest::addColumn<int>("kind");
        QTest::addColumn<QByteArray>("savedId");
        QTest::addColumn<QByteArray>("expected");
        QTest::newRow("first available") << int(StreamVideoSource::Camera) << QByteArray() << QByteArray("fixture-red");
        QTest::newRow("saved source") << int(StreamVideoSource::Screen) << QByteArray("fixture-screen") << QByteArray("fixture-screen");
        QTest::newRow("unavailable modes") << int(StreamVideoSource::Camera) << QByteArray("fixture-no-modes") << QByteArray("fixture-red");
        QTest::newRow("retired window") << 2 << QByteArray("old") << QByteArray("fixture-red");
    }
    void defaultSourceSelection() {
#ifdef HAVE_STREAM_CAPTURE
        QFETCH(int, kind); QFETCH(QByteArray, savedId); QFETCH(QByteArray, expected);
        qputenv("UTUN_STREAM_CAPTURE_FIXTURE", "source-defaults");
        auto reset = qScopeGuard([] { qunsetenv("UTUN_STREAM_CAPTURE_FIXTURE"); });
        const auto settings = QJsonDocument(QJsonObject{{"source_kind", kind}, {"source_id", QString::fromLatin1(savedId.toBase64())},
            {"width", 640}, {"height", 360}, {"fps", 15}}).toJson(QJsonDocument::Compact);
        StreamPublishEngine engine;
        for (int open = 0; open < 2; ++open) {
            StreamPublishWindow controls(&engine, channel, nullptr, QString::fromUtf8(settings));
            auto* sources = menu(controls, "streamVideoSource");
            QTRY_COMPARE_WITH_TIMEOUT(engine.sources().size(), 5, 4000);
            QTRY_VERIFY(choices(sources).size() >= engine.sources().size());
            QVERIFY(!choices(sources).front()->isEnabled());
            const auto selection = chosen(sources);
            QVERIFY(selection.isValid());
            QCOMPARE(engine.sources().at(selection.toInt()).id, expected);
            if (expected == savedId) {
                QCOMPARE(chosen(menu(controls, "streamVideoResolution")).toSize(), QSize(640, 360));
                QCOMPARE(chosen(menu(controls, "streamVideoFps")).toInt(), 15);
            }
        }
#else
        QSKIP("Qt capture unavailable");
#endif
    }

    void screenCapture() {
#if defined(HAVE_STREAM_CAPTURE) && defined(TEST_NULL_AUDIO)
        if (!qEnvironmentVariableIsSet("UTUN_TEST_SCREEN_CAPTURE")) QSKIP("Real display capture runs separately under Xvfb");
        auto* sound = SoundManager::instance(); QVERIFY(sound->init());
        QLabel pattern("Desktop capture test"); pattern.setWindowTitle("UTUN capture fixture"); pattern.resize(320, 180);
        pattern.setStyleSheet("background: #c04020; color: white; font-size: 20px;"); pattern.show(); QTest::qWait(100);
#ifdef UTUN_STREAM_X11_CURSOR
        // Xvfb без WM: добавляем окно в EWMH-каталог, чтобы проверить его отсутствие среди источников.
        auto* native = qGuiApp->nativeInterface<QNativeInterface::QX11Application>(); QVERIFY(native);
        Display* display = native->display(); const Window root = XDefaultRootWindow(display);
        const Atom clients = XInternAtom(display, "_NET_CLIENT_LIST", False);
        Atom oldType = 0; int oldFormat = 0; unsigned long oldCount = 0, remaining = 0; unsigned char* oldClients = nullptr;
        QCOMPARE(XGetWindowProperty(display, root, clients, 0, 65536, False, AnyPropertyType,
            &oldType, &oldFormat, &oldCount, &remaining, &oldClients), Success);
        const Window fixtureWindow = pattern.winId();
        XChangeProperty(display, root, clients, XA_WINDOW, 32, PropModeReplace,
            reinterpret_cast<const unsigned char*>(&fixtureWindow), 1); XSync(display, False);
        auto restoreClients = qScopeGuard([&] {
            if (oldType) XChangeProperty(display, root, clients, oldType, oldFormat, PropModeReplace, oldClients, int(oldCount));
            else XDeleteProperty(display, root, clients);
            if (oldClients) XFree(oldClients);
            XSync(display, False);
        });
#endif
        StreamPublishEngine engine;
        if (StreamPublishEngine::supported()) QTRY_VERIFY_WITH_TIMEOUT(!engine.sources().isEmpty(), 5000); QTRY_VERIFY_WITH_TIMEOUT(!engine.codecs().isEmpty(), 15000);
        connect(&engine, &StreamPublishEngine::softwareEncodingRequested, &engine,
            [&engine](uint64_t generation) { engine.answerSoftwareEncoding(generation, true); });
        StreamPublishConfig config; config.video.width = 640; config.video.height = 360; config.video.fps = 15;
        for (const auto& source : engine.sources()) if (source.kind == StreamVideoSource::Screen) { config.source = source; break; }
        const auto sources = engine.sources();
        QVERIFY(std::none_of(sources.cbegin(), sources.cend(), [&pattern](const auto& source) {
            return source.name == pattern.windowTitle();
        }));
        QVERIFY(!config.source.id.isEmpty());
        QSignalSpy errors(&engine, &StreamPublishEngine::errorOccurred);
        QVERIFY(engine.start(channel, config));
        QTRY_VERIFY_WITH_TIMEOUT(engine.config().video.codec == STREAM_MEDIA_H264, 10000);
        uint64_t epoch = 0;
        QElapsedTimer wait; wait.start();
        while (!epoch && wait.elapsed() < 5000) {
            stream_member_state member{};
            if (stream_member_load(inst, group, stream_address_read(inst->my_ed25519_pubkey), &member, nullptr) == STREAM_OK && member.published) epoch = member.source.source_epoch;
            QTest::qWait(1);
        }
        QVERIFY(epoch); QVERIFY(gui_stream_open(202, channel, inst->my_ed25519_pubkey, epoch));
        StreamRecord out; QVERIFY(record(202, StreamRecordKind::Opened, out)); QVERIFY(record(202, StreamRecordKind::Video, out));
        StreamPublishWindow controls(&engine, channel); controls.show();
        auto* preview = controls.findChild<VideoRenderWidget*>(); QVERIFY(preview);
        QTRY_VERIFY(engine.previewFrame().isValid());
        QTRY_VERIFY(!preview->grab().isNull());
        QSignalSpy closed(&controls, &StreamPublishWindow::closed);
        controls.activateWindow(); QVERIFY(QTest::qWaitForWindowActive(&controls));
        auto* sourceChoice = controls.findChild<QMenuBar*>(); QVERIFY(sourceChoice); sourceChoice->setFocus();
        QTest::keyClick(sourceChoice, Qt::Key_Escape);
        QTRY_COMPARE(closed.count(), 1); QVERIFY(!controls.isVisible()); QVERIFY(engine.running());
        uint64_t first = out.pts; unsigned audio = 0, video = 0; uint64_t latest = first, left = 0, right = 0;
        auto* decoder = opus_codec_decoder_create(48000, 2); QVERIFY(decoder);
        QElapsedTimer elapsed; elapsed.start();
        while (elapsed.elapsed() < 1800) {
            if (gui_stream_pull(202, out, 0, true, 60000000)) {
                if (out.kind == StreamRecordKind::Video) { video++; latest = out.pts; }
                if (out.kind == StreamRecordKind::Audio) {
                    audio++; int16_t pcm[1920]; QCOMPARE(opus_codec_decode(decoder, (const uint8_t*)out.data.constData(), out.data.size(), pcm, 960), 960);
                    for (int i = 0; i < 960; i++) { left += (int64_t)pcm[2 * i] * pcm[2 * i]; right += (int64_t)pcm[2 * i + 1] * pcm[2 * i + 1]; }
                }
            }
            QTest::qWait(1);
        }
        QVERIFY(video >= 10); QVERIFY(audio >= 40); QVERIFY(latest > first + 1000000); QVERIFY(left && right > left * 3);
        QTRY_VERIFY_WITH_TIMEOUT(engine.videoBitrate() > 0, 3000);
        auto* stats = controls.findChild<QLabel*>("streamPublishStats"); QVERIFY(stats);
        QVERIFY(stats->text().startsWith(QStringLiteral("%1 Mbit/s ").arg(engine.videoBitrate() / 1000000.0, 0, 'f', 1)));
        QVERIFY(stats->text().contains(QStringLiteral("fps QP")));
        QVERIFY(!stats->text().contains('\n'));
        DEBUG_INFO(DEBUG_CATEGORY_STREAM, "[PASS] publisher displays measured video bitrate bps=%llu",
            (unsigned long long)engine.videoBitrate());
        AudioCapture radio;
        std::atomic<uint64_t> radioFrames{0};
        QVERIFY(radio.open({}, AudioCapture::Role::Radio, 1, 303, [](int, int) { return true; }, [] {},
            [&radioFrames](const AudioCapture::Frame& frame) {
                for (unsigned i = 0; i < frame.frames * frame.channels; i++)
                    if (frame.pcm[i]) { radioFrames++; break; }
            }));
        for (bool muted : {true, false}) {
            auto before = radioFrames.load(); engine.setMuted(muted); QCOMPARE(engine.muted(), muted);
            stream_member_state member{};
            QTRY_VERIFY(stream_member_load(inst, group, stream_address_read(inst->my_ed25519_pubkey), &member, nullptr) == STREAM_OK && member.audio_enabled == !muted);
            QCOMPARE(member.source.source_epoch, epoch);
            int peak = 0; unsigned checked = 0;
            elapsed.restart();
            while (elapsed.elapsed() < 1200) {
                if (gui_stream_pull(202, out, 0, true, 60000000) && out.kind == StreamRecordKind::Audio) {
                    int16_t pcm[1920];
                    QCOMPARE(opus_codec_decode(decoder, (const uint8_t*)out.data.constData(), out.data.size(), pcm, 960), 960);
                    if (elapsed.elapsed() > 400) {
                        checked++; for (int16_t sample : pcm) peak = std::max(peak, std::abs((int)sample));
                    }
                }
                QTest::qWait(1);
            }
            QVERIFY(checked >= 20); QVERIFY(muted ? peak < 5 : peak > 100);
            QVERIFY(radioFrames.load() > before + 10); QVERIFY(radio.running());
        }
        radio.close();
        opus_codec_decoder_destroy(decoder);
        auto next = config; next.video.bitrate = 1000000; next.video.rotation = 90;
        if (engine.codecs().contains(STREAM_MEDIA_VP9)) next.video.codec = STREAM_MEDIA_VP9;
        QVERIFY(engine.reconfigure(next)); bool revised = false;
        elapsed.restart(); while (!revised && elapsed.elapsed() < 5000) {
            if (gui_stream_pull(202, out, 0, true, 60000000) && out.kind == StreamRecordKind::Video && out.format.revision >= 2) revised = true;
            QTest::qWait(1);
        }
        QVERIFY(revised); QCOMPARE(out.format.rotation, (uint16_t)90); QCOMPARE(out.format.video_codec, (uint8_t)next.video.codec);
        QVERIFY(record(202, StreamRecordKind::Audio, out)); QVERIFY(out.pts > first + 1000000);
        stream_member_state member{};
        QCOMPARE(stream_member_load(inst, group, stream_address_read(inst->my_ed25519_pubkey), &member, nullptr), STREAM_OK); QCOMPARE(member.source.source_epoch, epoch);
        const auto workingRevision = out.format.revision; const auto rollbackPts = out.pts;
        auto invalid = next; invalid.video.fps = 61;
        QVERIFY(engine.reconfigure(invalid));
        QTRY_COMPARE_WITH_TIMEOUT(engine.config().video.fps, 15, 5000);
        QTRY_COMPARE(errors.size(), 1); errors.clear();
        QTRY_VERIFY_WITH_TIMEOUT(engine.previewFrame().isValid(), 5000);
        bool restored = false;
        elapsed.restart(); while (!restored && elapsed.elapsed() < 5000) {
            if (gui_stream_pull(202, out, 0, true, 60000000) && out.kind == StreamRecordKind::Video
                && out.format.revision == workingRevision && out.pts > rollbackPts) restored = true;
            QTest::qWait(1);
        }
        QVERIFY(restored);
        QVERIFY(errors.isEmpty()); failAudioEncoding = true;
        QTRY_VERIFY(!engine.running()); QTRY_COMPARE(errors.size(), 1);
        QTRY_VERIFY_WITH_TIMEOUT(engine.captureReleased(), 2000);
        QVERIFY(!errors.front().front().toString().contains("restored"));
        AudioCaptureLease microphone; QTRY_VERIFY_WITH_TIMEOUT(microphone.acquire(), 2000); microphone.release();
        QTRY_VERIFY_WITH_TIMEOUT(!engine.active(), 4000);
        gui_stream_stop(202); sound->shutdown();
#else
        QSKIP("Qt screen capture or null audio unavailable");
#endif
    }
    void concurrentDetach() {
        uint64_t id = 103; stream_media_format format{160, 90, 0, STREAM_MEDIA_H264, 0, 1};
        QVERIFY(gui_stream_publish_open(id, channel, format)); QTRY_VERIFY(live(id)); auto key = keyframe(STREAM_MEDIA_H264); QVERIFY(!key.isEmpty());
        std::atomic<bool> ready{false}; std::thread producer([&] {
            ready = true; for (uint64_t pts = 1; gui_stream_publish_feed(id, true, pts, true, key, &format) >= 0; pts++) {}
        });
        while (!ready) std::this_thread::yield(); gui_stream_detach(inst); producer.join();
        QVERIFY(!gui_stream_ready()); QVERIFY(gui_stream_attach(inst));
    }
    void cleanupTestCase() {
        poll.stop(); gui_stream_detach(inst); uasync_mark_stopped(ua); utun_instance_destroy(inst); uasync_destroy(ua, 1);
        QCOMPARE(u_get_allocated_count(), allocations);
    }
};
/* Ручная проверка физической камеры без профиля и сетевого ядра: используется настоящее окно и capture worker. */
#ifdef HAVE_STREAM_CAPTURE
static int cameraPreview(int argc, char** argv) {
    QApplication app(argc, argv);
    debug_config_init(); debug_set_level(DEBUG_LEVEL_INFO); debug_set_category_level(DEBUG_CATEGORY_VIDEO, DEBUG_LEVEL_DEBUG);
    QTranslator translator;
    if (translator.load(QDir(QCoreApplication::applicationDirPath()).filePath("translations/chatgui_ru.qm"))) app.installTranslator(&translator);
    const QByteArray id = argc > 2 ? QByteArray(argv[2]) : QByteArray();
    StreamPublishEngine engine;
    StreamPublishWindow window(&engine, QString());
    auto* test = window.findChild<QToolButton*>("streamCameraLatencyTest");
    auto* sources = window.findChild<QMenu*>("streamVideoSource");
    if (!test || !sources) return 2;
    QTimer selectSource;
    QObject::connect(&selectSource, &QTimer::timeout, &window, [&] {
        if (!id.isEmpty()) {
            const auto list = engine.sources();
            const auto found = std::find_if(list.cbegin(), list.cend(), [&](const auto& source) { return source.id.startsWith(id); });
            if (found == list.cend()) return;
            for (auto* item : sources->actions()) {
                if (!item->isCheckable() || item->data().toInt() != found - list.cbegin()) continue;
                if (!item->isChecked()) item->trigger();
                break;
            }
        }
        if (!test->isEnabled()) return;
        selectSource.stop(); test->click();
    });
    auto* best = app.primaryScreen();
    for (auto* screen : app.screens()) if (best && screen->refreshRate() > best->refreshRate()) best = screen;
    if (best) { window.winId(); window.windowHandle()->setScreen(best); window.move(best->availableGeometry().topLeft()); }
    window.showMaximized(); selectSource.start(100);
    return app.exec();
}
#endif

int main(int argc, char** argv) {
#ifdef HAVE_STREAM_CAPTURE
    if (argc >= 2 && QByteArray(argv[1]) == "--camera-latency-preview")
        return cameraPreview(argc, argv);
#endif
    if (argc >= 2 && QByteArray(argv[1]) == "--video-capture-worker") {
#ifdef HAVE_STREAM_CAPTURE
        const auto fixture = qgetenv("UTUN_STREAM_CAPTURE_FIXTURE");
        if (!fixture.isEmpty()) {
            QGuiApplication app(argc, argv); debug_config_init(); debug_set_level(DEBUG_LEVEL_INFO);
#ifdef TEST_USB_GPU_VIDEO
            if (fixture == "gpu-mjpeg") {
                debug_set_category_level(DEBUG_CATEGORY_VIDEO, DEBUG_LEVEL_DEBUG);
                return video_capture_worker_run(QString::fromLocal8Bit(argv[2]), std::make_unique<UsbPublishCameraFixture>(), VideoCapture::Usage::Stream, true);
            }
#endif
            if (fixture == "usb-direct" || fixture == "usb-direct-drop")
                return StreamUsbCaptureFixture::run(QString::fromLocal8Bit(argv[2]), fixture.endsWith("-drop") ? 3 : 0);
            if (fixture == "usb-direct-overrun")
                return StreamUsbCaptureFixture::run(QString::fromLocal8Bit(argv[2]), 3, 30, VideoCaptureProtocol::UsbDropCause::DecodeOverrun);
            if (fixture == "usb-direct-60") return StreamUsbCaptureFixture::run(QString::fromLocal8Bit(argv[2]), 0, 60);
            if (fixture == "usb-direct-100") return StreamUsbCaptureFixture::run(QString::fromLocal8Bit(argv[2]), 0, 100);
            if (fixture == "usb-direct-hd")
                return StreamUsbCaptureFixture::run(QString::fromLocal8Bit(argv[2]), 0, 30, VideoCaptureProtocol::UsbDropCause::UsbError, {1280, 720});
            if (fixture == "usb-direct-fullhd60")
                return StreamUsbCaptureFixture::run(QString::fromLocal8Bit(argv[2]), 0, 60, VideoCaptureProtocol::UsbDropCause::UsbError, {1920, 1080});
            return video_capture_worker_run(QString::fromLocal8Bit(argv[2]), std::make_unique<StreamCaptureFixture>(fixture),
                VideoCapture::Usage::Stream);
        }
#endif
        return video_capture_worker_main(argc, argv);
    }
    QApplication app(argc, argv); StreamPublishTest test; return QTest::qExec(&test, argc, argv);
}
#include "test_stream_publish.moc"
