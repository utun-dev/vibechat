/* Реальные файлы FFmpeg, engine/window и PCM через null-device: EOF не завершает ещё идущее воспроизведение. */
#include "../src/videoplayer_engine.h"
#ifdef Q_OS_WIN
#include "../src/video_dxgi.h"
#endif
#include "../src/videoplayer_window.h"
#include "../src/video_controls.h"
#include "../src/video_remote.h"
#include <QJsonDocument>
#include <QtEndian>
#include "../src/video_preview.h"
#include "../src/video_seek.h"
#include "../src/video_cache_policy.h"
#include "../src/video_pcm_decoder.h"
#include "../src/video_compressor.h"
#include "../../cgathui_common/video/video_scrub_audio.h"
#include <QPainter>
#ifdef QT_OPENGLWIDGETS_LIB
#include <QOpenGLWidget>
#endif
#ifdef Q_OS_WIN
#include <winsock2.h>
#include <qt_windows.h>
#elif defined(Q_OS_LINUX)
#include <time.h>
#endif
#include <QScreen>
#include <QSlider>
#include <QPushButton>
#include <QMenu>
#include "../src/sound_manager.h"
#include <QtTest>
#include <QProcess>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QScopeGuard>
#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <thread>
extern "C" {
#include "debug_config.h"
#ifdef TEST_NULL_AUDIO
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#endif
}

// UpdateRequest включает синхронное рисование дочерних виджетов и вывод backing store.
class PlaybackApplication : public QApplication {
public:
    using QApplication::QApplication;
    QWidget* chat = nullptr;
    int chatPaints = 0, shadePaints = 0, videoPaints = 0, panelPaints = 0;
    QWidget* player = nullptr;
    QWidget* surface = nullptr;
    QWidget* controls = nullptr;
    qint64 sync = 0, video = 0, panel = 0;
    int updates = 0;
    std::function<void()> painted;
    qint64 updateStart = 0, updateEnd = 0;
    static qint64 nowNs() {
        using namespace std::chrono;
        return duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count();
    }

    bool notify(QObject* target, QEvent* event) override {
        qint64* total = nullptr;
        if (player && target == player && event->type() == QEvent::UpdateRequest) {
            updateStart = nowNs();
            total = &sync;
            ++updates;
        } else if (player && event->type() == QEvent::Paint) {
            if (target == surface) { total = &video; ++videoPaints; }
            if (target == controls) { total = &panel; ++panelPaints; }
            if (target == chat) ++chatPaints;
            if (target->objectName() == "videoShade") ++shadePaints;
        }
        if (!total) return QApplication::notify(target, event);
        QElapsedTimer clock;
        clock.start();
        const bool ok = QApplication::notify(target, event);
        *total += clock.nsecsElapsed();
        if (total == &sync) updateEnd = nowNs();
        if (total == &video && painted) painted();
        return ok;
    }
};

#ifdef Q_OS_LINUX
static double cpuMs(bool gui) {
    timespec time;
    if (clock_gettime(gui ? CLOCK_THREAD_CPUTIME_ID : CLOCK_PROCESS_CPUTIME_ID, &time)) qFatal("CPU profiling failed");
    return time.tv_sec * 1000. + time.tv_nsec / 1e6;
}
#elif defined(Q_OS_WIN)
static double cpuMs(bool gui) {
    FILETIME created, exited, kernel, user;
    const bool ok = gui ? GetThreadTimes(GetCurrentThread(), &created, &exited, &kernel, &user)
                        : GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user);
    if (!ok) qFatal("CPU profiling failed: %lu", GetLastError());
    auto ticks = [](FILETIME t) { return (quint64(t.dwHighDateTime) << 32) + t.dwLowDateTime; };
    return (ticks(kernel) + ticks(user)) / 10000.;
}
#endif

#ifdef TEST_NULL_AUDIO
static std::atomic<ma_device_data_proc> originalAudioCallback{nullptr};
static std::atomic<unsigned> outputOpens{0};
static std::atomic<uint64_t> nonzeroSamples{0};
static std::atomic<uint64_t> toneCycles{0};
static std::atomic<uint64_t> toneMagnitude{0};
static std::atomic<unsigned> toneJumps{0};
static std::atomic<bool> failAudioDecoder{false};
static std::atomic<unsigned> rejectedAudioDecoders{0};
static std::atomic<unsigned> decodeDelayMs{0};
static std::atomic<unsigned> decodeOnceMs{0}, silentBlocks{0};
static std::atomic<unsigned> audioDelayMs{0}, audioPackets{0};
static std::atomic<unsigned> videoSeeks{0}, decodedOriginals{0}, vaapiFrames{0};
extern "C" int __real_av_seek_frame(AVFormatContext*, int, int64_t, int);
extern "C" int __real_avcodec_receive_frame(AVCodecContext*, AVFrame*);
extern "C" int __wrap_av_seek_frame(AVFormatContext* format, int stream, int64_t ts, int flags) {
    ++videoSeeks;
    return __real_av_seek_frame(format, stream, ts, flags);
}
extern "C" int __wrap_avcodec_receive_frame(AVCodecContext* context, AVFrame* frame) {
    const int rc = __real_avcodec_receive_frame(context, frame);
    if (!rc && context->codec_type == AVMEDIA_TYPE_AUDIO) {
        ++audioPackets;
        if (const auto delay = audioDelayMs.load()) QThread::msleep(delay);
    }
    if (!rc && context->codec_type == AVMEDIA_TYPE_VIDEO) {
        ++decodedOriginals;
        if (const auto delay = decodeOnceMs.exchange(0)) QThread::msleep(delay);
        if (const auto delay = decodeDelayMs.load()) QThread::msleep(delay);
    }
    if (!rc && frame->format == AV_PIX_FMT_VAAPI && context->codec_type == AVMEDIA_TYPE_VIDEO) ++vaapiFrames;
    return rc;
}
extern "C" ma_result __real_ma_context_init(const ma_backend*, ma_uint32, const ma_context_config*, ma_context*);
extern "C" ma_result __real_ma_device_init(ma_context*, const ma_device_config*, ma_device*);
extern "C" int __real_avcodec_open2(AVCodecContext*, const AVCodec*, AVDictionary**);
extern "C" ma_result __wrap_ma_context_init(const ma_backend*, ma_uint32, const ma_context_config*, ma_context* context) {
    const ma_backend backend = qEnvironmentVariableIsSet("VIBECHAT_TEST_PULSE_RESUME") ? ma_backend_pulseaudio : ma_backend_null;
    return __real_ma_context_init(&backend, 1, nullptr, context);
}
static void observeAudio(ma_device* device, void* out, const void* in, ma_uint32 frames) {
    originalAudioCallback.load()(device, out, in, frames);
    const auto* pcm = static_cast<const float*>(out);
    uint64_t nonzero = 0;
    for (unsigned i = 0; i < frames * 2; ++i) nonzero += pcm[i] != 0;
    nonzeroSamples.fetch_add(nonzero);
    if (!nonzero) ++silentBlocks;
    static thread_local float previous = 0;
    unsigned cycles = 0;
    double magnitude = 0;
    for (unsigned i = 0; i < frames * 2; i += 2) {
        magnitude += std::abs(pcm[i]);
        if (previous <= 0 && pcm[i] > 0) ++cycles;
        if (std::abs(pcm[i] - previous) > .025f) ++toneJumps;
        previous = pcm[i];
    }
    toneCycles.fetch_add(cycles);
    toneMagnitude.fetch_add(uint64_t(magnitude * 32768));
}
extern "C" ma_result __wrap_ma_device_init(ma_context* context, const ma_device_config* config, ma_device* device) {
    ma_device_config copy = *config;
    if (copy.deviceType == ma_device_type_playback && copy.playback.format == ma_format_f32 && copy.playback.channels == 2) {
        ++outputOpens;
        originalAudioCallback = copy.dataCallback; copy.dataCallback = observeAudio;
    }
    return __real_ma_device_init(context, &copy, device);
}
extern "C" int __wrap_avcodec_open2(AVCodecContext* context, const AVCodec* codec, AVDictionary** options) {
    if (failAudioDecoder && context->codec_type == AVMEDIA_TYPE_AUDIO) {
        ++rejectedAudioDecoders;
        DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "fixture: refusing audio decoder codec=%d", context->codec_id);
        return AVERROR_DECODER_NOT_FOUND;
    }
    return __real_avcodec_open2(context, codec, options);
}
#endif

class VideoPlaybackTest : public QObject {
    Q_OBJECT
    QTemporaryDir directory;
    QString video(const char* name) const { return directory.filePath(QString::fromLatin1(name) + ".mkv"); }
    bool fixture(const char* name, const QString& videoDuration, const QString& audioDuration = {}, int fps = 25) {
        const bool motion = !strcmp(name, "motion");
        const auto size = motion || !strcmp(name, "large") ? "1280x720" : "160x90";
        QStringList args{"-y", "-hide_banner", "-loglevel", "error", "-f", "lavfi", "-i",
            QString("testsrc2=size=%1:rate=%2:duration=%3").arg(size).arg(motion ? 30 : fps).arg(videoDuration)};
        if (!audioDuration.isEmpty()) {
            const int hz = !strcmp(name, "overlap") ? 44100 : 48000;
            args << "-f" << "lavfi" << "-i" << QString("sine=frequency=440:sample_rate=%1:duration=%2").arg(hz).arg(audioDuration);
        }
        args << "-c:v" << "libx264" << "-preset" << "ultrafast" << "-pix_fmt" << "yuv420p";
        if (!strcmp(name, "windows-aac")) args << "-c:a" << "aac" << "-ac" << "2" << "-f" << "mp4";
        else if (!audioDuration.isEmpty()) args << "-c:a" << "pcm_s16le";
        if (!strcmp(name, "keys")) args << "-g" << "1";
        if (!strcmp(name, "blend")) args << "-vf" << "drawbox=color=red:t=fill,drawbox=color=blue:t=fill:enable='gte(t,1)'";
        if (!strcmp(name, "gop") || !strcmp(name, "forward")) args << "-g" << "150" << "-sc_threshold" << "0" << "-bf" << "3";
        if (!strncmp(name, "blocks", 6)) args << "-g" << "30" << "-sc_threshold" << "0" << "-bf" << "3";
        if (!strcmp(name, "ruler")) args << "-g" << "10" << "-sc_threshold" << "0" << "-bf" << "3";
        if (!strcmp(name, "vfr")) args << "-vf" << "select=not(eq(mod(n\\,3)\\,1))" << "-fps_mode" << "vfr";
        if (!strcmp(name, "blocks-mp4")) args << "-f" << "mp4";
        args << video(name);
        QProcess process; process.start(QStandardPaths::findExecutable("ffmpeg"), args);
        if (!process.waitForStarted() || !process.waitForFinished(20000) || process.exitCode()) {
            DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "fixture encode failed name=%s error=%s output=%s", name,
                qPrintable(process.errorString()), process.readAllStandardError().constData()); return false;
        }
        return true;
    }
private slots:
    void initTestCase() {
        debug_config_init(); debug_set_level(DEBUG_LEVEL_WARN);
        debug_set_category_level(DEBUG_CATEGORY_VIDEO, qEnvironmentVariableIsSet("VIBECHAT_TEST_VIDEO_TRACE") ? DEBUG_LEVEL_TRACE : DEBUG_LEVEL_DEBUG);
        debug_set_category_level(DEBUG_CATEGORY_MEDIA, DEBUG_LEVEL_DEBUG);
        if (QStandardPaths::findExecutable("ffmpeg").isEmpty()) QSKIP("ffmpeg executable is required for media fixtures");
        QVERIFY(directory.isValid());
        QVERIFY(fixture("keys", "4"));
        QVERIFY(fixture("long", "4")); QVERIFY(fixture("short", "0.4"));
        QVERIFY(fixture("audio-longer", "0.4", "1.2")); QVERIFY(fixture("video-longer", "1.2", "0.4"));
        QVERIFY(SoundManager::instance()->init());
    }
    void cleanupTestCase() { SoundManager::instance()->shutdown(); }

    void finishesAfterPresentation_data() {
        QTest::addColumn<QString>("name"); QTest::addColumn<qint64>("duration");
        QTest::addColumn<int>("minimumFrames");
        QTest::newRow("long-video") << "long" << qint64(4000) << 90;
        QTest::newRow("short-video") << "short" << qint64(400) << 10;
#ifdef TEST_NULL_AUDIO
        QTest::newRow("audio-longer") << "audio-longer" << qint64(1200) << 10;
        QTest::newRow("video-longer") << "video-longer" << qint64(1200) << 25;
#endif
    }
    void finishesAfterPresentation() {
        QFETCH(QString, name); QFETCH(qint64, duration); QFETCH(int, minimumFrames);
        VideoPlayerEngine engine; QSignalSpy frames(&engine, &VideoPlayerEngine::framePresented);
        QSignalSpy errors(&engine, &VideoPlayerEngine::error), finished(&engine, &VideoPlayerEngine::finished);
        QElapsedTimer elapsed; elapsed.start(); engine.open(video(qPrintable(name)));
        QTRY_COMPARE_WITH_TIMEOUT(finished.count(), 1, duration + 3000);
        QCOMPARE(errors.count(), 0); QCOMPARE(engine.state(), VideoPlayerEngine::Finished);
        QVERIFY2(elapsed.elapsed() >= duration - 80, "finished arrived before the media ended");
        QVERIFY2(engine.positionMs() >= duration - 40, "finished position precedes the media end");
        QVERIFY2(frames.count() >= minimumFrames, "video tail was not presented");
        QVERIFY(!engine.currentFrame().isNull());
        QTest::qWait(80); QCOMPARE(finished.count(), 1);
    }

    void pauseAndSeekAfterDecodeEof() {
        VideoPlayerEngine engine; QSignalSpy frames(&engine, &VideoPlayerEngine::framePresented);
        QSignalSpy finished(&engine, &VideoPlayerEngine::finished), errors(&engine, &VideoPlayerEngine::error);
        engine.open(video("short")); QTRY_VERIFY_WITH_TIMEOUT(frames.count() > 0, 1000);
        engine.pause(); QCOMPARE(engine.state(), VideoPlayerEngine::Paused);
        const int held = frames.count(); const qint64 position = engine.positionMs();
        QTest::qWait(500); QCOMPARE(frames.count(), held); QCOMPARE(engine.positionMs(), position); QCOMPARE(finished.count(), 0);
        engine.seekMs(0); engine.play(); QTRY_COMPARE_WITH_TIMEOUT(finished.count(), 1, 1500);
        QCOMPARE(errors.count(), 0); QVERIFY(frames.count() >= held + 8);
        engine.togglePlayPause(); QTRY_COMPARE_WITH_TIMEOUT(finished.count(), 2, 1500);
        QCOMPARE(errors.count(), 0);
    }

    void seekAndReopenDiscardQueuedEof() {
        VideoPlayerEngine engine; QSignalSpy finished(&engine, &VideoPlayerEngine::finished);
        QSignalSpy errors(&engine, &VideoPlayerEngine::error);
        bool firstOpen = true;
        connect(&engine, &VideoPlayerEngine::opened, &engine, [&] {
            if (!firstOpen) return;
            firstOpen = false;
            QTest::qSleep(40); // Короткий файл уже декодирован, но его EOF ещё стоит в GUI-очереди.
            engine.seekMs(300); engine.seekMs(0);
        });
        engine.open(video("short")); QTest::qWait(60);
        for (qint64 position : {300, 0, 250, 40, 0}) engine.seekMs(position);
        QCOMPARE(engine.state(), VideoPlayerEngine::Playing);
        QTest::qWait(120); QCOMPARE(finished.count(), 0);
        engine.open(video("long"));
        QTest::qWait(500); QCOMPARE(finished.count(), 0); QCOMPARE(engine.state(), VideoPlayerEngine::Playing);
        engine.seekMs(3800); QTRY_COMPARE_WITH_TIMEOUT(finished.count(), 1, 1500); QCOMPARE(errors.count(), 0);
    }

    void earlySeekUsesRequestedClock() {
        VideoPlayerEngine engine; QSignalSpy finished(&engine, &VideoPlayerEngine::finished);
        QSignalSpy errors(&engine, &VideoPlayerEngine::error), frames(&engine, &VideoPlayerEngine::framePresented);
        connect(&engine, &VideoPlayerEngine::opened, &engine, [&] { engine.seekMs(3800); });
        engine.open(video("long")); QTRY_COMPARE_WITH_TIMEOUT(finished.count(), 1, 1500);
        QCOMPARE(engine.positionMs(), qint64(4000)); QVERIFY(frames.count() > 0); QCOMPARE(errors.count(), 0);
    }

    void finishedCallbackCanOpenAndClose() {
        VideoPlayerEngine engine; QSignalSpy finished(&engine, &VideoPlayerEngine::finished);
        QSignalSpy errors(&engine, &VideoPlayerEngine::error);
        connect(&engine, &VideoPlayerEngine::finished, &engine, [&] {
            QCOMPARE(engine.state(), VideoPlayerEngine::Finished); QCOMPARE(engine.positionMs(), qint64(400));
            if (finished.count() == 1) engine.open(video("short"));
            else engine.close();
        });
        engine.open(video("short")); QTRY_COMPARE_WITH_TIMEOUT(finished.count(), 2, 2500);
        QCOMPARE(engine.state(), VideoPlayerEngine::Stopped); QCOMPARE(engine.positionMs(), qint64(0));
        QTest::qWait(100); QCOMPARE(finished.count(), 2); QCOMPARE(errors.count(), 0);
    }

#ifdef TEST_NULL_AUDIO
    void pausedVideoOutput() {
        const bool pulse = qEnvironmentVariableIsSet("VIBECHAT_TEST_PULSE_RESUME");
        if (pulse) debug_set_category_level(DEBUG_CATEGORY_CALL, DEBUG_LEVEL_INFO);
        QVERIFY(fixture("resume", "9", "9"));
        VideoPlayerEngine engine;
        engine.setMix(.025f, 1.f);
        const auto initial = nonzeroSamples.load();
        engine.open(video("resume"));
        QTRY_VERIFY_WITH_TIMEOUT(nonzeroSamples > initial && engine.positionMs() > 200, 2000);
        const auto opened = outputOpens.load();
        for (const int seconds : {1, 10, 120}) {
            if (!pulse && seconds > 1) break;
            engine.togglePlayPause();
            QTRY_COMPARE_WITH_TIMEOUT(engine.state(), VideoPlayerEngine::Paused, 900);
            const auto pts = engine.originalPts();
            const auto beforeWait = nonzeroSamples.load();
            QTest::qWait(seconds * 1000);
            QCOMPARE(engine.originalPts(), pts);
            QCOMPARE(nonzeroSamples.load(), beforeWait);
            QVERIFY(SoundManager::instance()->outputAvailable());
            const auto silent = nonzeroSamples.load();
            engine.togglePlayPause();
            QTRY_VERIFY_WITH_TIMEOUT(nonzeroSamples > silent && engine.originalPts() != pts, 1500);
            QTest::qWait(1100);
            QCOMPARE(engine.state(), VideoPlayerEngine::Playing);
            QCOMPARE(outputOpens.load(), opened);
        }
        engine.pause();
        engine.close();
        QTRY_VERIFY_WITH_TIMEOUT(!SoundManager::instance()->outputAvailable(), 2000);
    }

    void audioPauseAndReplay_data() {
        QTest::addColumn<QString>("name"); QTest::addColumn<bool>("audioTail");
        QTest::newRow("audio-longer") << "audio-longer" << true;
        QTest::newRow("video-longer") << "video-longer" << false;
    }
    void audioPauseAndReplay() {
        QFETCH(QString, name); QFETCH(bool, audioTail);
        VideoPlayerEngine engine; QSignalSpy finished(&engine, &VideoPlayerEngine::finished);
        QSignalSpy errors(&engine, &VideoPlayerEngine::error);
        const uint64_t before = nonzeroSamples;
        engine.open(video(qPrintable(name))); QTRY_VERIFY_WITH_TIMEOUT(engine.positionMs() >= 650, 2000);
        QVERIFY(engine.hasAudio()); QVERIFY(nonzeroSamples > before);
        engine.pause(); QCOMPARE(engine.state(), VideoPlayerEngine::Paused);
        const qint64 position = engine.positionMs();
        QTest::qWait(60); const uint64_t silent = nonzeroSamples;
        QTest::qWait(160); QCOMPARE(nonzeroSamples.load(), silent); QCOMPARE(engine.positionMs(), position);
        QCOMPARE(finished.count(), 0); engine.play();
        QTest::qWait(150);
        if (audioTail) QVERIFY(nonzeroSamples > silent);
        else QCOMPARE(nonzeroSamples.load(), silent); // Возобновление видео не перезапускает уже окончившееся аудио.
        QTRY_COMPARE_WITH_TIMEOUT(finished.count(), 1, 1500);
        const uint64_t ended = nonzeroSamples;
        engine.togglePlayPause(); QTRY_VERIFY_WITH_TIMEOUT(nonzeroSamples > ended, 1000);
        QTRY_COMPARE_WITH_TIMEOUT(finished.count(), 2, 2000);
        QCOMPARE(engine.positionMs(), qint64(1200)); QCOMPARE(errors.count(), 0);
    }

    void seekBackAfterAudioEnded() {
        VideoPlayerEngine engine; QSignalSpy finished(&engine, &VideoPlayerEngine::finished);
        QSignalSpy errors(&engine, &VideoPlayerEngine::error);
        engine.open(video("video-longer")); QTRY_VERIFY_WITH_TIMEOUT(engine.positionMs() >= 650, 2000);
        const uint64_t ended = nonzeroSamples;
        engine.seekMs(0); QTRY_VERIFY_WITH_TIMEOUT(nonzeroSamples > ended, 1000);
        QTRY_COMPARE_WITH_TIMEOUT(finished.count(), 1, 2000);
        QCOMPARE(engine.positionMs(), qint64(1200)); QCOMPARE(errors.count(), 0);
    }

    void audioDecoderFailureUsesVideoClock() {
        VideoPlayerEngine engine; QSignalSpy finished(&engine, &VideoPlayerEngine::finished);
        QSignalSpy errors(&engine, &VideoPlayerEngine::error);
        rejectedAudioDecoders = 0; failAudioDecoder = true;
        const auto restore = qScopeGuard([] { failAudioDecoder = false; });
        engine.open(video("audio-longer")); QTRY_COMPARE_WITH_TIMEOUT(finished.count(), 1, 2000);
        QCOMPARE(rejectedAudioDecoders.load(), 1u); QVERIFY(!engine.hasAudio());
        QCOMPARE(engine.positionMs(), qint64(400)); QCOMPARE(errors.count(), 0);
    }
#endif

    void indexFollowsScaleAndKeepsEndpoints() {
        VideoSeek index(video("keys"), 12);
        QSignalSpy indexed(&index, &VideoSeek::indexed), ready(&index, &VideoSeek::ready);
        index.request(3700);
        index.start(QThread::LowPriority);
        QTRY_COMPARE_WITH_TIMEOUT(indexed.size(), 1, 2000);
        QCOMPARE(indexed.first()[1].toInt(), 12);
        QCOMPARE(indexed.first()[0].toLongLong(), qint64(3960));
        QTRY_COMPARE_WITH_TIMEOUT(ready.size(), 1, 1500);
        QVERIFY(!ready.takeFirst()[2].value<QImage>().isNull());
        index.setScaleWidth(5);
        QTRY_COMPARE_WITH_TIMEOUT(indexed.size(), 2, 1000);
        QCOMPARE(indexed.last()[1].toInt(), 5);
        for (auto target : {0, 4000, 1550}) {
            index.request(target);
            QTRY_COMPARE_WITH_TIMEOUT(ready.size(), 1, 1500);
            const auto response = ready.takeFirst();
            QCOMPARE(response[0].toLongLong(), qint64(target));
            const auto key = response[1].toLongLong();
            if (target == 0) QCOMPARE(key, qint64(0));
            if (target == 4000) QCOMPARE(key, qint64(3960));
            // После 12 делений внутренние ключи лежат через 400 мс с центрами 200, 600, ..., 3800.
            if (target == 1550) QCOMPARE(key, qint64(1800));
            QVERIFY(!response[2].value<QImage>().isNull());
        }
        index.request(1550, true);
        QTRY_COMPARE_WITH_TIMEOUT(ready.size(), 1, 1500);
        QCOMPARE(ready.last()[1].toLongLong(), qint64(1520));
        QVERIFY(ready.last()[3].toBool());
        QSignalSpy frames(&index, &VideoSeek::framesReady);
        index.requestFrames(1900);
        QTRY_COMPARE_WITH_TIMEOUT(frames.size(), 1, 1500);
        const auto window = frames.first()[1].value<VideoFrameWindow>();
        QCOMPARE(window.marks.size(), 100);
        for (const auto& mark : window.marks) QVERIFY(mark.key);
    }

    void rulerMetadata() {
        QCOMPARE(VideoPreview::preciseTime(0), QStringLiteral("0:00.00"));
        QCOMPARE(VideoPreview::preciseTime(59999), QStringLiteral("0:59.99"));
        QCOMPARE(VideoPreview::preciseTime(75239), QStringLiteral("1:15.23"));
        QVERIFY(fixture("ruler", "12"));
        VideoSeek index(video("ruler"), 3);
        QSignalSpy frames(&index, &VideoSeek::framesReady);
        index.start(QThread::LowPriority);
        for (int target : {0, 4000, 5600, 8400, 2400, 11999}) {
            const auto serial = index.requestFrames(target);
            QTRY_COMPARE_WITH_TIMEOUT(frames.size(), 1, 2000);
            const auto response = frames.takeFirst();
            QCOMPARE(response[0].toULongLong(), serial);
            const auto window = response[1].value<VideoFrameWindow>();
            QVERIFY(window.covers(target, 36));
            QVERIFY(window.marks.size() <= VideoFrameWindow::Capacity);
            if (target == 0) QVERIFY(window.first && window.marks.first().ms == 0);
            if (target == 11999) QVERIFY(window.last && window.marks.last().ms == 11960);
            for (int i = 0; i < window.marks.size(); ++i) {
                const auto mark = window.marks[i];
                QCOMPARE(mark.ms, window.marks.front().ms + i * 40);
                QCOMPARE(mark.key, mark.ms % 400 == 0);
            }
        }
        QTRY_VERIFY_WITH_TIMEOUT(index.frameMarks()->frameNumber(11960).exact, 1500);
        QCOMPARE(index.frameMarks()->frameNumber(4000).value, 101);
        QCOMPARE(index.frameMarks()->frameNumber(11960).value, 300);
    }

    void rulerRing() {
        VideoFrameMarks cache;
        VideoFrameWindow window;
        constexpr auto none = VideoFrameMarks::None;
        cache.add(0, true, none, true, VideoFrameMarks::Packet);
        cache.add(40, false, 0, false, VideoFrameMarks::Packet);
        cache.add(120, false, none, false, VideoFrameMarks::Decoder);
        QVERIFY(cache.lookup(20, window, 0));
        QCOMPARE(window.marks.size(), 2);
        QVERIFY(!cache.lookup(80, window, 0));
        cache.add(80, true, 40, false, VideoFrameMarks::Decoder);
        cache.add(80, false, 40, false, VideoFrameMarks::Packet);
        cache.add(120, false, 80, false, VideoFrameMarks::Packet);
        cache.finish(120);
        QVERIFY(cache.lookup(80, window));
        QCOMPARE(window.marks.size(), 4);
        QVERIFY(window.marks.at(2).key);
        QVERIFY(cache.previousKeyFits(120, 1));
        QVERIFY(!cache.previousKeyFits(80, 1));
        QVERIFY(cache.previousKeyFits(80, 2));
        QVERIFY(cache.coversRange(0, 120));
        cache.moveTo(301000);
        cache.add(601000, true, none, false, VideoFrameMarks::Decoder);
        cache.add(0, false, none, true, VideoFrameMarks::Packet); // Запоздалый проход индексатора, та же ячейка кольца.
        QVERIFY(cache.lookup(601000, window, 0));
        QVERIFY(!cache.lookup(0, window, 0));
        cache.moveTo(0);
        QVERIFY(!cache.lookup(0, window, 0));
    }

    void frameNumberContinuity() {
        VideoFrameMarks cache;
        const auto none = VideoFrameMarks::None;
        cache.setFrameRate(25);
        cache.add(0, true, none, true, VideoFrameMarks::Decoder);
        cache.add(80, false, 0, false, VideoFrameMarks::Decoder);
        QCOMPARE(cache.frameNumber(80).value, 2);
        cache.add(240, true, none, false, VideoFrameMarks::Decoder); // Seek мимо неизвестного фрагмента.
        cache.add(280, false, 240, false, VideoFrameMarks::Decoder);
        QVERIFY(!cache.frameNumber(280).exact);
        cache.add(0, true, none, true, VideoFrameMarks::Scan); // Индексатор проходит те же кадры, затем закрывает пробел.
        cache.add(80, false, 0, false, VideoFrameMarks::Scan);
        cache.add(120, false, 80, false, VideoFrameMarks::Scan);
        cache.add(240, true, 120, false, VideoFrameMarks::Scan);
        cache.add(280, false, 240, false, VideoFrameMarks::Scan);
        QVERIFY(cache.frameNumber(280).exact);
        QCOMPARE(cache.frameNumber(280).value, 5);
        QCOMPARE(cache.frameNumber(80).value, 2);
        QCOMPARE(cache.frameNumber(120).value, 3);
    }

    void rulerPackets_data() {
        QTest::addColumn<int>("fps");
        QTest::newRow("3fps") << 3;
        QTest::newRow("30fps") << 30;
        QTest::newRow("60fps") << 60;
    }

    void rulerPackets() {
        QFETCH(int, fps);
        QVERIFY(fixture("ruler", "42", {}, fps));
        VideoSeek index(video("ruler"), 3);
        QSignalSpy frames(&index, &VideoSeek::framesReady);
#ifdef TEST_NULL_AUDIO
        const auto decoded = decodedOriginals.load();
#endif
        index.requestFrames(21000); // Запрос до старта индексатора — холодное окно.
        index.start(QThread::LowPriority);
        QTRY_COMPARE_WITH_TIMEOUT(frames.size(), 1, 1500);
        const auto window = frames.first()[1].value<VideoFrameWindow>();
        QVERIFY(window.covers(21000, VideoFrameMarks::Margin));
        auto n = qRound64(window.marks.front().ms * fps / 1000.);
        for (auto mark : window.marks) {
            QCOMPARE(mark.ms, qRound64(n * 1000. / fps));
            QCOMPARE(mark.key, n++ % 10 == 0);
        }
        QTRY_VERIFY_WITH_TIMEOUT(index.frameMarks()->frameNumber(window.marks.back().ms).exact, 1500);
        for (auto mark : window.marks)
            QCOMPARE(index.frameMarks()->frameNumber(mark.ms).value, 1 + qRound64(mark.ms * fps / 1000.));
#ifdef TEST_NULL_AUDIO
        QCOMPARE(decodedOriginals.load(), decoded);
#endif
    }

    void rulerLazyReserve() {
        QVERIFY(fixture("minutes", "660", {}, 3));
        VideoSeek index(video("minutes"), 6);
        QSignalSpy indexed(&index, &VideoSeek::indexed);
        auto cache = index.frameMarks();
        index.start(QThread::LowPriority);
        QTRY_COMPARE_WITH_TIMEOUT(indexed.size(), 1, 2000);
        VideoFrameWindow window;
        QVERIFY(cache->lookup(240000, window));
        cache->moveTo(620000);
        QVERIFY(!cache->lookup(620000, window, 0));
        QVERIFY(cache->frameNumber(620000).exact);
        QCOMPARE(cache->frameNumber(620000).value, 1861);
        cache->setVideoBusy(true);
        index.reserve(620000, 620000, 5);
        QTest::qWait(35);
        QVERIFY(!cache->lookup(620000, window, 0));
        cache->setVideoBusy(false);
        QTRY_VERIFY_WITH_TIMEOUT(cache->lookup(620000, window), 1500);
        QVERIFY(!cache->lookup(590000, window, 0));
        index.reserve(620000, 620000, 30);
        QTRY_VERIFY_WITH_TIMEOUT(cache->lookup(590000, window, 0), 1500);
    }

    void cachePolicy() {
        VideoCachePolicy policy;
        constexpr auto mb = VideoCachePolicy::MB;
        QCOMPARE(policy.update(0, 10000 * mb, 0), 2000);
        QCOMPARE(policy.update(0, 6500 * mb, 1800 * mb), 2000);
        QCOMPARE(policy.update(0, 6000 * mb, 1800 * mb), 1000);
        QCOMPARE(policy.update(0, 2600 * mb, 900 * mb), 500);
        QCOMPARE(policy.update(0, 1500 * mb, 400 * mb), 100);
        QCOMPARE(policy.update(0, 5000 * mb, 0), 100);
        QCOMPARE(policy.update(0, 5000 * mb, 0), 1000);
        QCOMPARE(policy.update(0, 0, 0), 100);
        QCOMPARE(policy.update(2000, 0, 0), 2000);
    }

#if defined(TEST_NULL_AUDIO) && defined(Q_OS_LINUX)
    void vaapiCache() {
        if (!qEnvironmentVariableIsSet("VIBECHAT_TEST_VAAPI")) QSKIP("Set VIBECHAT_TEST_VAAPI=1 on a VAAPI host");
        QVERIFY(fixture("large", "4"));
        const auto choice = qgetenv("VIBECHAT_VIDEO_VAAPI");
        const auto restore = qScopeGuard([&] {
            if (choice.isNull()) qunsetenv("VIBECHAT_VIDEO_VAAPI");
            else qputenv("VIBECHAT_VIDEO_VAAPI", choice);
        });
        QImage hardware;
        for (bool accelerated : {true, false}) {
            if (!accelerated) qputenv("VIBECHAT_VIDEO_VAAPI", "/dev/dri/nonexistent");
            const auto before = vaapiFrames.load();
            VideoPlayerEngine engine;
            engine.setCacheLimitMb(500);
            engine.open(video("large"));
            QTRY_VERIFY_WITH_TIMEOUT(!engine.currentFrame().isNull(), 3000);
            engine.pause();
            engine.seekMs(2400);
            QTRY_VERIFY_WITH_TIMEOUT(engine.originalPts() == 2400 && engine.originalReady(400), 3000);
            QCOMPARE(vaapiFrames.load() > before, accelerated);
            const auto decoded = decodedOriginals.load();
            engine.seekMs(400);
            QTRY_COMPARE_WITH_TIMEOUT(engine.originalPts(), 400, 1500);
            QCOMPARE(decodedOriginals.load(), decoded);
            const auto image = engine.currentFrame();
            QCOMPARE(image.size(), QSize(1280, 720));
            if (accelerated) {
                hardware = image;
                continue;
            }
            // libyuv и swscale по-разному округляют каналы при преобразовании YUV.
            qint64 delta = 0;
            for (int y = 0; y < image.height(); ++y) {
                for (int x = 0; x < image.width(); ++x) {
                    const auto a = hardware.pixel(x, y), b = image.pixel(x, y);
                    delta += qAbs(qRed(a) - qRed(b)) + qAbs(qGreen(a) - qGreen(b)) + qAbs(qBlue(a) - qBlue(b));
                }
            }
            const double mean = double(delta) / (3 * image.width() * image.height());
            DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "Test VAAPI: cached frame vs software mean absolute RGB error=%.3f", mean);
            QVERIFY(mean < 2.0);
        }
    }
#endif

    void resizeOnPause() {
        QVERIFY(fixture("gop", "6"));
        VideoPlayerEngine engine;
        engine.setCacheLimitMb(500);
        auto marks = std::make_shared<VideoFrameMarks>();
        engine.open(video("gop"), marks);
        QTRY_VERIFY_WITH_TIMEOUT(!engine.currentFrame().isNull(), 1500);
        engine.pause();
        engine.seekMs(5600);
        QTRY_VERIFY_WITH_TIMEOUT(engine.originalReady(5600), 1500);
        QCOMPARE(engine.cacheCapacity(), 500);
        QVERIFY(engine.originalReady(0));
        const auto image = engine.currentFrame();
#ifdef TEST_NULL_AUDIO
        const auto seeks = videoSeeks.load();
#endif
        engine.setCacheLimitMb(100);
        QTRY_COMPARE_WITH_TIMEOUT(engine.effectiveCacheMb(), 100, 1000);
        QVERIFY(engine.originalReady(1640));
        QVERIFY(!engine.originalReady(1600));
        VideoFrameWindow window;
        QVERIFY(marks->lookup(1600, window)); // Вытеснение изображения не удаляет его метку.
        for (auto limit : {500, 1000, 2000}) {
            engine.setCacheLimitMb(limit);
            QTRY_COMPARE_WITH_TIMEOUT(engine.cacheCapacity(), limit, 1000);
        }
        QCOMPARE(engine.currentFrame(), image);
        QCOMPARE(engine.positionMs(), 5600);
#ifdef TEST_NULL_AUDIO
        QCOMPARE(videoSeeks.load(), seeks);
#endif
    }

    void historyBlocks_data() {
        QTest::addColumn<QString>("name");
        QTest::newRow("mkv") << "blocks";
        QTest::newRow("mp4") << "blocks-mp4";
    }

    void historyBlocks() {
        QFETCH(QString, name);
        QVERIFY(fixture(qPrintable(name), "9"));
        VideoPlayerEngine engine;
        engine.open(video(qPrintable(name)));
        QTRY_VERIFY_WITH_TIMEOUT(!engine.currentFrame().isNull(), 1500);
        engine.pause();
        engine.seekMs(6000);
        QTRY_VERIFY_WITH_TIMEOUT(engine.originalReady(6000), 1500);
        QVERIFY(!engine.originalReady(5960));
        QVector<qint64> starts;
        connect(&engine, &VideoPlayerEngine::frameCacheChanged, &engine, [&] {
            for (auto t : {1200, 2400, 3600, 4800}) {
                if (!engine.originalReady(t)) continue;
                if (starts.empty() || t != starts.back()) starts << t;
                break;
            }
        });
        engine.stepFrame(-1);
        QTRY_VERIFY_WITH_TIMEOUT(engine.originalReady(2400), 1500);
        QCOMPARE(starts, QVector<qint64>({4800, 3600, 2400}));
        QVERIFY(!engine.originalReady(2360)); // В конце хватило бы места только на часть четвёртого GOP.
        for (int i = 0; i < 30; ++i) engine.stepFrame(-1);
        QTRY_VERIFY_WITH_TIMEOUT(engine.originalReady(1200), 1500);
        QCOMPARE(engine.positionMs(), 4760);
    }

    void rulerCache() {
        VideoPlayerEngine engine;
        engine.setFrameSync(true);
        engine.open(video("long"));
        QTRY_VERIFY_WITH_TIMEOUT(engine.originalReady(200), 1500);
        QVERIFY(engine.originalReady(0));
        QVERIFY(!engine.originalReady(240));
        engine.pause();
        engine.seekMs(3200);
        QVERIFY(!engine.originalReady(40));
        QTRY_VERIFY_WITH_TIMEOUT(engine.originalReady(3200), 1500);
        QTRY_VERIFY_WITH_TIMEOUT(engine.originalReady(1200), 1500);
        QVERIFY(!engine.originalReady(3240));
        engine.stepFrame(-1);
        QTRY_COMPARE_WITH_TIMEOUT(engine.positionMs(), 3160, 1500);
        QSignalSpy shown(&engine, &VideoPlayerEngine::framePresented);
        engine.seekMs(80);
        QTRY_COMPARE_WITH_TIMEOUT(shown.count(), 1, 1500);
        QVERIFY(engine.originalReady(80));
        QVERIFY(engine.originalReady(1200));
    }

    void forwardReserve() {
        for (auto mode : {VideoPlayerEngine::Native, VideoPlayerEngine::Smooth, VideoPlayerEngine::Slow}) {
            VideoPlayerEngine engine;
            engine.setFrameSync(true); // Без развёрток первый кадр неподвижен, очередь должна остановиться на пяти.
            engine.setMotion(mode);
            engine.open(video("keys"));
            QTRY_VERIFY_WITH_TIMEOUT(engine.originalReady(200), 1500);
            QTest::qWait(50);
            for (int i = 0; i <= 5; ++i) QVERIFY(engine.originalReady(i * 40));
            QVERIFY(!engine.originalReady(240));
            engine.pause();
            engine.seekMs(3200);
            QTRY_VERIFY_WITH_TIMEOUT(engine.originalReady(3200), 1500);
            QVERIFY(!engine.originalReady(3160)); // Все кадры ключевые. До разворота историю специально не читаем.
            engine.stepFrame(1);
            QTRY_COMPARE_WITH_TIMEOUT(engine.positionMs(), 3240, 1500);
            QTRY_VERIFY_WITH_TIMEOUT(engine.originalReady(3440), 1500);
            QVERIFY(!engine.originalReady(3480));
            QVERIFY(engine.originalReady(3200));
            engine.stepFrame(-1);
            QTRY_COMPARE_WITH_TIMEOUT(engine.positionMs(), 3200, 1500);
            QTRY_VERIFY_WITH_TIMEOUT(engine.originalReady(1200), 1500); // Половина буфера назад.
        }
    }

    void forwardHistory() {
        VideoPlayerEngine engine;
        engine.open(video("long"));
        QTRY_VERIFY_WITH_TIMEOUT(engine.positionMs() >= 400, 1200);
        engine.pause();
        const auto current = engine.positionMs() / 40 * 40;
        for (qint64 t = 0; t < current; t += 40) QVERIFY(engine.originalReady(t));
        engine.stepFrame(-1);
        QTRY_VERIFY_WITH_TIMEOUT(engine.positionMs() < current, 1000);
        QVERIFY(engine.originalReady(0));
        engine.play();
        QTRY_VERIFY_WITH_TIMEOUT(engine.positionMs() > current + 80, 1000);
        QVERIFY(engine.originalReady(0));
    }

    void forwardEviction() {
        QVERIFY(fixture("forward", "6"));
        VideoPlayerEngine engine;
        engine.setFrameSync(true);
        engine.open(video("forward"));
        QTRY_VERIFY_WITH_TIMEOUT(engine.originalReady(200), 1500);
        engine.pause();
        engine.seekMs(4400);
        QTRY_VERIFY_WITH_TIMEOUT(engine.originalReady(4400) && engine.originalReady(440), 1500);
        QVERIFY(!engine.originalReady(400));
        QVERIFY(!engine.originalReady(4440));
        // Без следующей развёртки декодер должен заменить ровно пять самых старых оригиналов.
#ifdef TEST_NULL_AUDIO
        const unsigned decoded = decodedOriginals.load();
#endif
        engine.play();
        QTRY_VERIFY_WITH_TIMEOUT(engine.originalReady(4600) && !engine.originalReady(600), 1500);
        for (int i = -94; i <= 5; ++i) QVERIFY(engine.originalReady(4400 + i * 40));
        QVERIFY(!engine.originalReady(4640));
#ifdef TEST_NULL_AUDIO
        QCOMPARE(decodedOriginals.load() - decoded, 5u);
#endif
    }

    void timelineCacheThickness() {
        QWidget host;
        host.resize(800, 450);
        VideoPlayerEngine engine;
        VideoControls controls(&engine, &host);
        controls.setGeometry(host.rect());
        auto* seek = controls.findChild<QSlider*>("videoSeek");
        QVERIFY(seek);
        engine.open(video("long"), controls.reset(video("long"), {}));
        QTRY_VERIFY_WITH_TIMEOUT(engine.cachedEndMs() >= 240, 1500);
        engine.pause();
        engine.seekMs(0); // Фиксируем бегунок в начале независимо от задержки таймера ОС.
        host.show();
        controls.project(false, false, 1., 0., 0., true);
        QTest::mouseMove(&controls, QPoint(4, 5));
        QTRY_VERIFY_WITH_TIMEOUT(engine.originalPts() == 0 && engine.cachedEndMs() >= 200, 1500);
        QCOMPARE(engine.cachedStartMs(), 0);
        QVERIFY(engine.cachedEndMs() + 80 < seek->maximum());
        QImage canvas(controls.size() * 2, QImage::Format_ARGB32_Premultiplied);
        canvas.setDevicePixelRatio(2);
        canvas.fill(Qt::black);
        controls.render(&canvas);
        const int y = 2 * (seek->geometry().bottom() + 1 - 20);
        const auto x = [&](qint64 ms) { return 2 * (seek->x() + int(ms * seek->width() / seek->maximum())); };
        const int inside = x(engine.cachedEndMs() - 20), outside = x(engine.cachedEndMs() + 80);
        QCOMPARE(canvas.pixel(inside, y), canvas.pixel(outside, y));
        for (int dy : {-5, 4}) QVERIFY(qBlue(canvas.pixel(inside, y + dy)) > qBlue(canvas.pixel(outside, y + dy)) + 30);
    }

#ifdef TEST_NULL_AUDIO
    void timelineWheelAudio() {
        QVERIFY(fixture("wheel-sound", "5", "5"));
        VideoPlayerEngine engine;
        QSignalSpy errors(&engine, &VideoPlayerEngine::error);
        engine.open(video("wheel-sound"));
        QTRY_VERIFY_WITH_TIMEOUT(engine.hasAudio() && engine.positionMs() > 200, 1500);
        engine.seekMs(1500);
        engine.wheelTimeline(1);
        QTest::qWait(50);
        engine.wheelTimeline(-2);
        QTRY_COMPARE_WITH_TIMEOUT(engine.speed(), 1.f, 500);
        QVERIFY(engine.positionMs() >= 1200 && engine.positionMs() < 1400);
        QTRY_VERIFY_WITH_TIMEOUT(engine.positionMs() >= 1450, 500);
        engine.setMotion(VideoPlayerEngine::Slow);
        engine.setSlowRate(-.5f);
        const auto start = engine.positionMs();
        engine.wheelTimeline(1);
        QCOMPARE(engine.sliderRate(), -.5f);
        QTRY_COMPARE_WITH_TIMEOUT(engine.speed(), -.5f, 500);
        QVERIFY(engine.positionMs() > start + 200);
        QTRY_VERIFY_WITH_TIMEOUT(engine.positionMs() < start + 200, 500);
        QCOMPARE(errors.size(), 0);
    }

    void cachedTimeline() {
        VideoPlayerEngine engine;
        engine.open(video("long"));
        QTRY_VERIFY_WITH_TIMEOUT(engine.originalReady(200), 1500);
        engine.pause();
        engine.seekMs(3200);
        QTRY_VERIFY_WITH_TIMEOUT(engine.originalPts() == 3200 && engine.originalReady(400), 1500);
        const unsigned seeks = videoSeeks.load(), decoded = decodedOriginals.load();
        QSignalSpy previews(&engine, &VideoPlayerEngine::previewReady);
        engine.previewFrame(1555);
        QTRY_COMPARE_WITH_TIMEOUT(previews.size(), 1, 1000);
        QCOMPARE(previews.front()[1].toLongLong(), 1520);
        QVERIFY(!previews.front()[2].value<QImage>().isNull());
        QCOMPARE(engine.positionMs(), 3200);
        QCOMPARE(engine.originalPts(), 3200);
        engine.wheelTimeline(-2);
        QTRY_VERIFY_WITH_TIMEOUT(!engine.needsTick() && engine.originalPts() == 2600, 1000);
        QCOMPARE(engine.positionMs(), 2600);
        DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "Test native timeline: preview and wheel extra FFmpeg seeks=%u decoded=%u",
                   videoSeeks.load() - seeks, decodedOriginals.load() - decoded);
        QCOMPARE(videoSeeks.load(), seeks);
        QCOMPARE(decodedOriginals.load(), decoded);
    }

    void reuseDecodedOriginals() {
        // Только движок, без параллельного VideoSeek. Считаем фактические вызовы FFmpeg.
        VideoPlayerEngine engine;
        engine.setFrameSync(true);
        engine.open(video("long"));
        QTRY_VERIFY_WITH_TIMEOUT(engine.originalReady(200), 1500);
        engine.pause();
        engine.seekMs(3480);
        QTRY_VERIFY_WITH_TIMEOUT(engine.originalReady(3480) && engine.originalReady(2520), 1500);
        const unsigned seeks = videoSeeks.load(), decoded = decodedOriginals.load();
        QSignalSpy shown(&engine, &VideoPlayerEngine::framePresented);
        engine.seekMs(2520);
        QTRY_COMPARE_WITH_TIMEOUT(shown.count(), 1, 1000);
        const auto anchor = engine.currentFrame();
        engine.stepFrame(-1);
        QTRY_COMPARE_WITH_TIMEOUT(engine.positionMs(), 2480, 1000);
        engine.stepFrame(1);
        QTRY_COMPARE_WITH_TIMEOUT(engine.positionMs(), 2520, 1000);
        QCOMPARE(engine.currentFrame(), anchor);
        engine.setMotion(VideoPlayerEngine::Slow);
        QSignalSpy snapshots(&engine, &VideoPlayerEngine::frameCacheChanged);
        engine.play();
        QTRY_VERIFY_WITH_TIMEOUT(!snapshots.isEmpty(), 1000);
        for (float speed : {-.25f, .25f, -.5f, .5f}) {
            snapshots.clear();
            engine.setSlowRate(speed);
            QTRY_VERIFY_WITH_TIMEOUT(!snapshots.isEmpty(), 1000);
            QVERIFY(engine.originalReady(1200));
        }
        DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "Test video cache: local seek, steps and four turns, extra FFmpeg seeks=%u decoded=%u",
                   videoSeeks.load() - seeks, decodedOriginals.load() - decoded);
        QCOMPARE(videoSeeks.load(), seeks);
        QCOMPARE(decodedOriginals.load(), decoded);
    }
#endif

    void arrowSeekOriginal() {
        // Один длинный GOP. Ключ 0 мс не должен промелькнуть на пути к оригиналу 3000 мс.
        QVERIFY(fixture("large", "4"));
        VideoPlayerWindow window;
        window.playFile(video("large"));
        auto* engine = window.findChild<VideoPlayerEngine*>();
        auto* seek = window.findChild<QSlider*>("videoSeek");
        auto* controls = window.controls();
        QVERIFY(engine && seek && controls);
        QTRY_VERIFY_WITH_TIMEOUT(engine->originalPts() >= 0 && seek->isVisible(), 1500);
        engine->pause();
        engine->seekMs(1000);
        QTRY_COMPARE_WITH_TIMEOUT(engine->originalPts(), 1000, 1500);
        QSignalSpy previews(engine, &VideoPlayerEngine::previewReady);
        QSignalSpy substitutions(controls, &VideoControls::scrubFrameChanged);
        QSignalSpy presented(engine, &VideoPlayerEngine::framePresented);
        connect(controls, &VideoControls::scrubFrameChanged, this, [engine, controls] {
            DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "Test arrow seek: preview substituted target=%lldms frame=%lld",
                       (long long)engine->positionMs(), (long long)controls->currentFrameNumber().value);
        });
        QTest::keyClick(seek, Qt::Key_Right);
        QTest::keyClick(seek, Qt::Key_Right);
        QCOMPARE(engine->positionMs(), 3000);
        QTRY_COMPARE_WITH_TIMEOUT(engine->originalPts(), 3000, 1500);
        QCOMPARE(presented.size(), 1);
        QTest::keyClick(&window, Qt::Key_Left);
        QTRY_COMPARE_WITH_TIMEOUT(engine->originalPts(), 2000, 1500);
        QCOMPARE(presented.size(), 2);
        QCOMPARE(substitutions.size(), 0);
        QCOMPARE(previews.size(), 0);
        QCOMPARE(engine->state(), VideoPlayerEngine::Paused);
    }

    void arrowSeekStep_data() {
        QTest::addColumn<QString>("name"); QTest::addColumn<qint64>("step");
        QTest::newRow("24s") << "regular" << qint64(5000);
        QTest::newRow("4s") << "long" << qint64(1000);
        QTest::newRow("400ms") << "short" << qint64(100);
    }

    void arrowSeekStep() {
        QFETCH(QString, name); QFETCH(qint64, step);
        if (name == "regular") QVERIFY(fixture("regular", "24"));
        VideoPlayerWindow window;
        auto* engine = window.findChild<VideoPlayerEngine*>(); QVERIFY(engine);
        window.playFile(video(qPrintable(name)));
        QTRY_COMPARE_WITH_TIMEOUT(engine->state(), VideoPlayerEngine::Playing, 1500);
        engine->pause();
        const auto middle = engine->durationMs() / 2;
        engine->seekMs(middle);
        QTest::keyClick(&window, Qt::Key_Right); QCOMPARE(engine->positionMs(), middle + step);
        QTest::keyClick(&window, Qt::Key_Left); QCOMPARE(engine->positionMs(), middle);
        QTest::keyClick(&window, Qt::Key_Left); QCOMPARE(engine->positionMs(), middle - step);
        auto* next = window.findChild<QPushButton*>("next"); QVERIFY(next);
        QVERIFY(next->isHidden());
        QCOMPARE(engine->positionMs(), middle - step);
        QCOMPARE(engine->state(), VideoPlayerEngine::Paused);
        window.close();
    }

    void adjacentVideoButtons() {
        VideoPlayerWindow window;
        window.resize(800, 450);
        auto source = std::make_shared<VideoSource>();
        source->messageKey = "first";
        window.playFile(video("long"), source);
        auto* panel = window.controls();
        auto* previous = panel->findChild<QPushButton*>("previous");
        auto* next = panel->findChild<QPushButton*>("next");
        QVERIFY(previous && next);
        QTRY_VERIFY_WITH_TIMEOUT(previous->isVisible() && next->isVisible() && panel->engine()->playRequested(), 1500);
        QSignalSpy requests(panel, &VideoControls::adjacentRequested);
        previous->click();
        next->click();
        QCOMPARE(requests.size(), 2);
        QCOMPARE(requests[0][0].toBool(), false);
        QCOMPARE(requests[1][0].toBool(), true);
        panel->navigationStatus("Downloading video · 42%", true);
        QCOMPARE(panel->engine()->state(), VideoPlayerEngine::Paused);
        QVERIFY(panel->pinned());
        window.close();
    }

    void frameStepCache_data() {
        QTest::addColumn<QString>("name"); QTest::addColumn<int>("frames");
        QTest::newRow("long-gop-and-b-frames") << "gop" << 300;
        QTest::newRow("memory-limit") << "large" << 100;
        QTest::newRow("all-keyframes") << "keys" << 100;
    }

    void frameStepCache() {
        QFETCH(QString, name); QFETCH(int, frames);
        if (name != "keys") QVERIFY(fixture(qPrintable(name), QString::number(frames / 25)));
        VideoPlayerEngine engine;
        engine.open(video(qPrintable(name)));
        QTRY_VERIFY_WITH_TIMEOUT(!engine.currentFrame().isNull(), 1500);
        engine.pause();
        QSignalSpy presented(&engine, &VideoPlayerEngine::framePresented);
        const qint64 last = (frames - 1) * 40;
        engine.seekMs(last + 12);
        QTRY_COMPARE_WITH_TIMEOUT(presented.size(), 1, 1500);
        if (name != "keys") {
            QTRY_VERIFY_WITH_TIMEOUT(engine.originalReady(last - 40), 1500);
            int cached = 0;
            for (int i = 0; i < frames; ++i) cached += engine.originalReady(last - i * 40);
            if (name == "gop") QCOMPARE(cached, 100);
            else QVERIFY(cached > 50 && cached <= 100000000 / (1280 * 720 * 3 / 2));
            QVERIFY(!engine.originalReady(last - cached * 40));
        }
        const QImage original = engine.currentFrame();
        QSignalSpy positions(&engine, &VideoPlayerEngine::positionChanged);
        for (int dir : {-1, 1}) {
            positions.clear();
            for (int i = 1; i < frames; ++i) engine.stepFrame(dir);
            QTRY_COMPARE_WITH_TIMEOUT(positions.size(), frames - 1, 5000);
            for (int i = 1; i < frames; ++i)
                QCOMPARE(positions[i - 1][0].toLongLong(), dir < 0 ? last - i * 40 : i * 40);
            QCOMPARE(engine.state(), VideoPlayerEngine::Paused);
        }
        QCOMPARE(engine.currentFrame(), original);
        engine.stepFrame(1); engine.stepFrame(-1);
        QTRY_COMPARE_WITH_TIMEOUT(engine.positionMs(), last - 40, 1000);
        presented.clear();
        engine.stepFrame(-1); engine.seekMs(160);
        QTRY_COMPARE_WITH_TIMEOUT(presented.size(), 1, 1500);
        QCOMPARE(engine.positionMs(), 160);
        engine.play();
        QTRY_VERIFY_WITH_TIMEOUT(engine.positionMs() > 250, 1000);
    }

    void frameStepControls() {
        QVERIFY(fixture("vfr", "2"));
        VideoSeek index(video("vfr"), 8);
        QSignalSpy frames(&index, &VideoSeek::framesReady);
        index.start(QThread::LowPriority);
        index.requestFrames(80);
        QTRY_COMPARE_WITH_TIMEOUT(frames.size(), 1, 1500);
        const auto marks = frames.first()[1].value<VideoFrameWindow>();
        QTRY_VERIFY_WITH_TIMEOUT(index.frameMarks()->frameNumber(marks.marks.last().ms).exact, 1500);
        for (int i = 0; i < marks.marks.size(); ++i)
            QCOMPARE(index.frameMarks()->frameNumber(marks.marks[i].ms).value, i + 1);
        QCOMPARE(marks.position(20.), .25);
        QCOMPARE(marks.position(40.), .5);
        QCOMPARE(marks.position(80.), 1.);
        QCOMPARE(marks.position(100.), 1.5);
        QCOMPARE(marks.shifted(0., 1.), 80.);
        QCOMPARE(marks.shifted(80., 1.), 120.);
        QCOMPARE(marks.shifted(100., -1.), 40.);
        QCOMPARE(marks.shifted(40., 1.), 100.);
        VideoPlayerWindow window;
        window.resize(320, 180);
        auto* engine = window.findChild<VideoPlayerEngine*>(); QVERIFY(engine);
        window.playFile(video("vfr"));
        auto* back = window.findChild<QPushButton*>("frameBack");
        auto* forward = window.findChild<QPushButton*>("frameForward");
        auto* seek = window.findChild<QSlider*>("videoSeek");
        QVERIFY(back && forward && seek && back->autoRepeat() && forward->autoRepeat());
        QTRY_VERIFY_WITH_TIMEOUT(!engine->currentFrame().isNull() && back->isVisible() && forward->isVisible(), 1000);
        QTest::keyClick(&window, Qt::Key_Right, Qt::ShiftModifier);
        QCOMPARE(engine->state(), VideoPlayerEngine::Paused);
        QSignalSpy shown(engine, &VideoPlayerEngine::framePresented);
        engine->seekMs(0);
        QTRY_COMPARE_WITH_TIMEOUT(shown.size(), 1, 1000);
        QTRY_VERIFY_WITH_TIMEOUT(window.controls()->currentFrameNumber().exact, 1000);
        QCOMPARE(window.controls()->currentFrameNumber().value, 1);
        QTest::mouseClick(forward, Qt::LeftButton);
        QTRY_COMPARE_WITH_TIMEOUT(engine->positionMs(), 80, 1000);
        QCOMPARE(window.controls()->currentFrameNumber().value, 2);
        QTest::keyClick(seek, Qt::Key_Right, Qt::ShiftModifier);
        QTRY_COMPARE_WITH_TIMEOUT(engine->positionMs(), 120, 1000);
        QCOMPARE(window.controls()->currentFrameNumber().value, 3);
        QTest::keyClick(&window, Qt::Key_Left, Qt::ShiftModifier);
        QTRY_COMPARE_WITH_TIMEOUT(engine->positionMs(), 80, 1000);
        QCOMPARE(window.controls()->currentFrameNumber().value, 2);
        QTest::mouseClick(back, Qt::LeftButton);
        QTRY_COMPARE_WITH_TIMEOUT(engine->positionMs(), 0, 1000);
        engine->play();
        QTRY_VERIFY_WITH_TIMEOUT(engine->positionMs() > 120, 1000);
    }

    void videoAboveControls() {
        VideoPlayerWindow window;
        window.resize(800, 450);
        window.playFile(video("long"));
        auto* engine = window.findChild<VideoPlayerEngine*>();
        auto* controls = window.controls();
        auto* dock = controls->findChild<QPushButton*>("dockControls");
        auto* slow = controls->findChild<QPushButton*>("slomo");
        auto* seek = controls->findChild<QSlider*>("videoSeek");
        auto* rate = controls->findChild<QSlider*>("slowRate");
        QVERIFY(engine && dock && slow && seek && rate);
        QTRY_VERIFY_WITH_TIMEOUT(!engine->currentFrame().isNull() && dock->isVisible() &&
                                 !controls->testAttribute(Qt::WA_TransparentForMouseEvents), 1500);
        engine->pause();
        QCOMPARE(controls->reservedHeight(), 0);
        QCOMPARE(window.childAt(dock->geometry().center()), dock);
        QTest::mouseClick(dock, Qt::LeftButton);
        QVERIFY(dock->isChecked());
        QCOMPARE(controls->height() - controls->reservedHeight(), seek->y() - 4);
        const auto normal = controls->reservedHeight();
        QTest::mouseClick(slow, Qt::LeftButton);
        QVERIFY(controls->reservedHeight() > normal);
        QCOMPARE(controls->height() - controls->reservedHeight(), rate->y() - 4);
#ifndef Q_OS_WIN
        // После вписывания testsrc2 слева от цветных полос остаётся чёрное поле.
        auto* surface = window.findChild<QWidget*>("videoGL");
        if (!surface) surface = &window;
        auto edge = [&] {
            const auto view = surface->grab().toImage();
            return view.pixelColor(QPoint(45, window.height() / 2) * view.devicePixelRatio()).value();
        };
        QTRY_VERIFY_WITH_TIMEOUT(edge() < 30, 500);
#endif
        QTest::mouseClick(dock, Qt::LeftButton);
        QCOMPARE(controls->reservedHeight(), 0);
#ifndef Q_OS_WIN
        QTRY_VERIFY_WITH_TIMEOUT(edge() > 80, 500);
#endif
    }

    void sourceFpsBadge() {
        QVERIFY(fixture("badge", "1", {}, 30));
        QWidget host;
        VideoPlayerEngine engine;
        VideoControls controls(&engine, &host);
        auto* dock = controls.findChild<QPushButton*>("dockControls");
        QVERIFY(dock);
        controls.resize(320, 180);
        controls.project(false, true, 1., 0., 0., true);
        const auto badge = [&] {
            QImage panel(controls.size(), QImage::Format_ARGB32_Premultiplied);
            panel.fill(Qt::transparent);
            QPainter painter(&panel);
            controls.drawPanel(painter, controls.rect());
            painter.end();
            return panel.copy(0, dock->y(), dock->x(), dock->height());
        };
        const auto empty = badge();
        controls.reset(video("badge"), {});
        QTRY_VERIFY_WITH_TIMEOUT(badge() != empty, 1500);
        const auto integer = badge();
        auto* index = controls.findChild<VideoSeek*>();
        QVERIFY(index);
        emit index->sourceRate(30000. / 1001.);
        QVERIFY(badge() != integer && badge() != empty);
        controls.reset(video("badge"), {});
        QCOMPARE(badge(), empty);
    }

    void videoVolumeScale() {
        QWidget host;
        VideoPlayerEngine engine;
        engine.setMix(mp3VolumeGain(37), 1.f);
        VideoControls controls(&engine, &host);
        QCOMPARE(controls.volumePercent(), 37);
        controls.mute();
        QCOMPARE(engine.volume(), 0.f);
        controls.mute();
        QCOMPARE(engine.volume(), mp3VolumeGain(37));
        float previous = -1.f;
        for (int value = 0; value <= 100; ++value) {
            controls.setVolumePercent(value);
            QCOMPARE(controls.volumePercent(), value);
            QCOMPARE(engine.volume(), mp3VolumeGain(value));
            QVERIFY(engine.volume() > previous);
            previous = engine.volume();
        }
        QCOMPARE(engine.volume(), 1.f);
        controls.setVolumePercent(50);
        QCOMPARE(engine.volume(), 1.f / 11);
        controls.setPlaybackMode(false, false, 1.5f);
        QCOMPARE(engine.volume(), 1.f / 11);
        controls.setPlaybackMode(true, false);
        QCOMPARE(engine.volume(), 1.f / 11);
    }

    void videoVolumeLayoutAndInput() {
        VideoPlayerWindow window;
        auto* controls = window.controls();
        auto* volume = controls->findChild<QSlider*>("videoVolume");
        auto* sound = controls->findChild<QPushButton*>("sound");
        auto* seek = controls->findChild<QSlider*>("videoSeek");
        QVERIFY(volume && sound && seek);
        for (int mode = 0; mode < 3; ++mode) {
            for (int width : {960, 320, 379, 380, 563, 564, 640, 750, 751, 960}) {
                controls->resize(width, width == 320 ? 180 : 360);
                controls->project(mode == 1, mode == 2, 1., 0., 0., true);
                QVERIFY(!sound->isHidden());
                for (int duration : {4000, 7200000}) {
                    seek->setMaximum(duration);
                    if (width == 320) QVERIFY(volume->isHidden());
                    if (width >= 563) QVERIFY(!volume->isHidden());
                }
                if (volume->isHidden()) continue;
                QVERIFY(controls->rect().contains(volume->geometry()));
                QVERIFY(!volume->geometry().intersects(seek->geometry()));
                for (auto* button : controls->findChildren<QPushButton*>()) {
                    if (!button->isHidden()) QVERIFY(!button->geometry().intersects(volume->geometry()));
                }
            }
        }
        // Панель рисует ползунок сама. Проверяем видимость ручки ещё до первого наведения.
        QImage panel(controls->size(), QImage::Format_ARGB32_Premultiplied);
        panel.fill(Qt::transparent);
        QPainter painter(&panel);
        controls->drawPanel(painter, controls->rect());
        painter.end();
        QVERIFY(panel.pixelColor(volume->geometry().right() - 8, volume->geometry().center().y()) == QColor(Qt::white));
        const auto center = volume->rect().center();
        QTest::mouseClick(volume, Qt::LeftButton, Qt::NoModifier, center);
        QCOMPARE(controls->volumePercent(), 50);
        QWheelEvent wheel(center, volume->mapToGlobal(center), {}, {0, 120}, Qt::NoButton, Qt::NoModifier, Qt::NoScrollPhase, false);
        QApplication::sendEvent(volume, &wheel);
        QCOMPARE(controls->volumePercent(), 55);
        QTest::keyClick(&window, Qt::Key_Down);
        QCOMPARE(controls->volumePercent(), 50);
        QCOMPARE(controls->engine()->volume(), mp3VolumeGain(50));
    }

    void wideJogLayout() {
        QWidget host;
        VideoPlayerEngine engine;
        engine.setMotion(VideoPlayerEngine::Slow);
        VideoControls controls(&engine, &host);
        auto* rate = controls.findChild<QSlider*>("slowRate");
        auto* seek = controls.findChild<QSlider*>("videoSeek");
        auto* dock = controls.findChild<QPushButton*>("dockControls");
        auto* toggle = controls.findChild<QPushButton*>("toggle");
        QVERIFY(rate && seek && dock && toggle);
        dock->setChecked(true);
        auto* stretch = controls.findChild<QPushButton*>("slowStretch");
        auto* scratch = controls.findChild<QPushButton*>("slowScratch");
        auto* repeat = controls.findChild<QPushButton*>("slowRepeat");
        auto* settings = controls.findChild<QPushButton*>("playerSettings");
        QVERIFY(stretch && scratch && repeat && settings);
        for (const int width : {320, 349, 350, 379, 380, 419, 420, 440, 640, 800, 1280, 1920, 3440}) {
            const bool mini = width == 320 || width == 350;
            controls.resize(width, width <= 350 ? 180 : 720);
            controls.project(mini, !mini, 1., 0., 0., true);
            QCOMPARE(stretch->geometry().right() + 1, scratch->x());
            QCOMPARE(scratch->geometry().right() + 1, repeat->x());
            for (auto* icon : {stretch, scratch, repeat, settings, dock}) {
                QVERIFY(!icon->isHidden() && controls.rect().contains(icon->geometry()));
                QVERIFY(!icon->geometry().intersects(rate->geometry()));
                QVERIFY(!icon->geometry().intersects(seek->geometry()));
                for (auto* button : controls.findChildren<QPushButton*>()) {
                    if (button != icon && !button->isHidden()) QVERIFY(!button->geometry().intersects(icon->geometry()));
                }
            }
            QCOMPARE(rate->width(), qMin(714, seek->width()));
            if (width >= 1920) {
                QVERIFY(qAbs(rate->geometry().center().y() - toggle->geometry().center().y()) <= 1);
                for (auto* button : controls.findChildren<QPushButton*>()) {
                    if (button->isHidden() || button->y() <= seek->y()) continue;
                    if (button->objectName() == "mini" || button->objectName() == "fullscreen")
                        QVERIFY(button->x() > rate->geometry().right());
                    else QVERIFY(button->geometry().right() < rate->x());
                }
                QCOMPARE(controls.height() - controls.reservedHeight(), seek->y() - 4);
            } else {
                QVERIFY(rate->geometry().bottom() < seek->y());
                QCOMPARE(controls.height() - controls.reservedHeight(), rate->y() - 4);
            }
        }
    }

    void seekPreviewGeometry() {
        const QRectF rail(25, 460, 750, 32);
        const auto landscape = VideoPreview::seekRect({1920, 1080}, 0, rail, 25, {800, 540});
        QCOMPARE(landscape.width(), 385.);
        QCOMPARE(landscape.left(), rail.left());
        const auto portrait = VideoPreview::seekRect({1920, 1080}, 90, rail, 775, {800, 540});
        QCOMPARE(portrait.height(), 217.5);
        QCOMPARE(portrait.width(), portrait.height() * 9 / 16);
        QCOMPARE(portrait.right(), rail.right());
        QCOMPARE(portrait, VideoPreview::seekRect({1080, 1920}, 0, rail, 775, {800, 540}));
        const QRectF narrow(15, 110, 290, 28);
        const auto wide = VideoPreview::seekRect({1920, 1080}, 0, narrow, 160, {320, 180});
        QCOMPARE(wide.size(), QSizeF(160, 90));
        const auto tall = VideoPreview::seekRect({1920, 1080}, 90, narrow, 160, {320, 180});
        QCOMPARE(tall.size(), QSizeF(90. * 9 / 16, 90));
        const auto small = VideoPreview::seekRect({1080, 1920}, 0, narrow, 160, {320, 200});
        QCOMPARE(small.top(), 7.);
        QCOMPARE(small.center().x(), 160.);
    }

    void seekKeyMarker() {
        QVERIFY(fixture("blocks-seek", "4"));
        VideoPlayerWindow window;
        window.resize(800, 450);
        window.playFile(video("blocks-seek"));
        auto* controls = window.controls();
        auto* seek = window.findChild<QSlider*>("videoSeek");
        auto* toggle = window.findChild<QPushButton*>("toggle");
        QVERIFY(controls && seek && toggle);
        QTRY_VERIFY_WITH_TIMEOUT(seek->isVisible() && seek->maximum() && !controls->testAttribute(Qt::WA_TransparentForMouseEvents), 1500);
        QVERIFY(controls->height() - toggle->geometry().bottom() - 1 <= 10);
        const int y = seek->height() - 20;
        const auto marker = [&](double position) {
            QImage panel(controls->size(), QImage::Format_ARGB32_Premultiplied);
            panel.fill(Qt::transparent);
            QPainter painter(&panel);
            controls->drawPanel(painter, controls->rect());
            painter.end();
            return panel.pixelColor(seek->x() + qRound(position * seek->width()), seek->y() + y) == QColor("#a1a1a1");
        };
        // GOP 30 при 25 fps. Для 1600 мс виден ключ 1200, для 2800 — 2400.
        const QPoint first(qRound(.4 * (seek->width() - 1)), y), next(qRound(.7 * (seek->width() - 1)), y);
        // Под XWayland синтетический MouseMove не гарантирует Enter и перемещение системного курсора.
        QVERIFY(QTest::qWaitForWindowExposed(&window));
        auto* engine = window.findChild<VideoPlayerEngine*>();
        QVERIFY(engine);
        engine->pause();
        QEnterEvent enter(first, seek->mapTo(&window, first), seek->mapToGlobal(first));
        QApplication::sendEvent(seek, &enter);
        QTRY_VERIFY_WITH_TIMEOUT(controls->panelRegion().contains(controls->rect().center()), 500);
        QTest::mousePress(seek, Qt::LeftButton, Qt::NoModifier, first);
        QTRY_VERIFY_WITH_TIMEOUT(marker(.3), 1500);
        QVERIFY(!controls->panelRegion().contains(controls->rect().center()));
        QMouseEvent drag(QEvent::MouseMove, next, seek->mapToGlobal(next), Qt::NoButton, Qt::LeftButton, Qt::NoModifier);
        QApplication::sendEvent(seek, &drag);
        QTRY_VERIFY_WITH_TIMEOUT(marker(.6), 1500);
        QVERIFY(!marker(.3));
        QTest::mouseRelease(seek, Qt::LeftButton, Qt::NoModifier, next);
        // После seek внутри GOP есть готовый оригинал для 2595 мс. При наведении и drag метка на 2560, не на ключе 2400.
        QTRY_VERIFY_WITH_TIMEOUT(engine->originalReady(2560), 1500);
        const QPoint cached(qRound(.649 * (seek->width() - 1)), y);
        QMouseEvent hover(QEvent::MouseMove, cached, seek->mapToGlobal(cached), Qt::NoButton, Qt::NoButton, Qt::NoModifier);
        QApplication::sendEvent(seek, &hover);
        QTRY_VERIFY_WITH_TIMEOUT(marker(.64), 1000);
        QVERIFY(!marker(.6));
        QTest::mousePress(seek, Qt::LeftButton, Qt::NoModifier, cached);
        QTRY_VERIFY_WITH_TIMEOUT(!controls->scrubFrame().isNull() && marker(.64), 1000);
        QTest::mouseRelease(seek, Qt::LeftButton, Qt::NoModifier, cached);
    }

    void rapidSeekAndPrecisePause() {
        VideoPlayerWindow window;
        auto* engine = window.findChild<VideoPlayerEngine*>();
        auto* seek = window.findChild<QSlider*>("videoSeek");
        auto* controls = window.findChild<VideoControls*>();
        QVERIFY(engine && seek && controls);
        window.playFile(video("long"));
        QTRY_VERIFY_WITH_TIMEOUT(!engine->currentFrame().isNull(), 1000);
        QTRY_VERIFY_WITH_TIMEOUT(seek->isVisible() && !controls->testAttribute(Qt::WA_TransparentForMouseEvents), 1000);
        engine->pause();
        const auto initial = engine->currentFrame().cacheKey();
        const auto held = engine->positionMs();
        const QPoint point(seek->width() * 3 / 5, seek->height() - 20);
        QTest::mousePress(seek, Qt::LeftButton, Qt::NoModifier, point);
        QTRY_VERIFY_WITH_TIMEOUT(!controls->scrubFrame().isNull(), 1500);
        QCOMPARE(engine->positionMs(), held);
        QTest::mouseRelease(seek, Qt::LeftButton, Qt::NoModifier, point);
        QTRY_VERIFY_WITH_TIMEOUT(engine->currentFrame().cacheKey() != initial, 1500);
        QVERIFY(controls->scrubFrame().isNull());
        QCOMPARE(engine->state(), VideoPlayerEngine::Paused);
        QVERIFY(qAbs(engine->positionMs() - 2400) < 20);
        QTest::keyClick(&window, Qt::Key_Space);
        QTRY_VERIFY(engine->positionMs() > 2500);
        QTest::keyClick(&window, Qt::Key_M); QCOMPARE(engine->volume(), 0.f);
        QTest::keyClick(&window, Qt::Key_M); QCOMPARE(engine->volume(), 1.f);
        auto* speed = controls->findChild<QPushButton*>("speed");
        auto* slow = controls->findChild<QPushButton*>("slomo");
        auto* stretch = controls->findChild<QPushButton*>("slowStretch");
        auto* scratch = controls->findChild<QPushButton*>("slowScratch");
        auto* repeat = controls->findChild<QPushButton*>("slowRepeat");
        auto* settings = controls->findChild<QPushButton*>("playerSettings");
        auto* menu = controls->findChild<QMenu*>();
        QVERIFY(speed && slow && stretch && scratch && repeat && settings && menu);
        QVERIFY(stretch->isHidden() && scratch->isHidden() && repeat->isHidden());
        QTest::mouseClick(slow, Qt::LeftButton);
        for (auto* mode : {stretch, scratch, repeat}) {
            QVERIFY(mode->isVisible() && !mode->toolTip().isEmpty() && !mode->accessibleName().isEmpty());
            QCOMPARE(controls->childAt(mode->geometry().center()), mode);
        }
        QCOMPARE(engine->slowAudio(), VideoAudioMode::Stretch);
        QVERIFY(stretch->isChecked());
        QTest::mouseClick(scratch, Qt::LeftButton);
        QCOMPARE(engine->slowAudio(), VideoAudioMode::Scratch);
        QVERIFY(!menu->isVisible() && scratch->isChecked() && !stretch->isChecked());
        QTest::mouseClick(repeat, Qt::LeftButton);
        QTest::mouseClick(repeat, Qt::LeftButton);
        QCOMPARE(engine->slowAudio(), VideoAudioMode::Repeat);
        QVERIFY(repeat->isChecked() && !scratch->isChecked());
        QTest::mouseClick(stretch, Qt::LeftButton);
        QCOMPARE(engine->slowAudio(), VideoAudioMode::Stretch);
        QVERIFY(stretch->isChecked() && !repeat->isChecked());
        engine->pause();
        const auto position = engine->positionMs();
        engine->setSlowAudio(VideoAudioMode::Scratch);
        QVERIFY(scratch->isChecked() && !stretch->isChecked());
        QTest::mouseClick(stretch, Qt::LeftButton);
        QCOMPARE(engine->state(), VideoPlayerEngine::Paused);
        QCOMPARE(engine->positionMs(), position);
        QCOMPARE(engine->slowAudio(), VideoAudioMode::Stretch);
        QTest::mouseClick(slow, Qt::LeftButton);
        QVERIFY(stretch->isHidden() && scratch->isHidden() && repeat->isHidden());
        QTest::mouseClick(settings, Qt::LeftButton);
        QVERIFY(menu->isVisible());
        QCOMPARE(engine->cacheLimitMb(), 0);
        QSignalSpy changed(&window, &VideoPlayerWindow::cacheLimitChanged);
        auto choices = menu->actions();
        auto* motion = choices.takeFirst();
        QVERIFY(motion->isChecked());
        QCOMPARE(motion->isEnabled(), VideoPlayerEngine::motionAvailable());
        if (motion->isEnabled()) {
            QSignalSpy toggled(&window, &VideoPlayerWindow::motionEnabledChanged);
            QTest::mouseClick(menu, Qt::LeftButton, {}, menu->actionGeometry(motion).center());
            QCOMPARE(toggled.count(), 1);
            QVERIFY(!engine->motionEnabled() && !engine->motionLoaded());
            QTest::mouseClick(settings, Qt::LeftButton);
            choices = menu->actions();
            QVERIFY(!choices.takeFirst()->isChecked());
        }
        auto* compressor = choices.takeFirst()->menu();
        QVERIFY(compressor);
        QCOMPARE(compressor->actions().size(), 7);
        QCOMPARE(engine->compressorDb(), 0);
        QSignalSpy gainChanged(&window, &VideoPlayerWindow::compressorChanged);
        compressor->actions().at(4)->trigger();
        QCOMPARE(engine->compressorDb(), 30);
        QCOMPARE(gainChanged.count(), 1);
        QVERIFY(compressor->actions().at(4)->isChecked());
        while (!choices.isEmpty() && !choices.front()->isEnabled()) choices.removeFirst();
        QCOMPARE(choices.size(), 5);
        QVERIFY(choices.front()->isChecked());
        for (int i = 0; i < choices.size(); ++i) QCOMPARE(choices[i]->data().toInt(), VideoCachePolicy::Options[i]);
        QTest::mouseClick(menu, Qt::LeftButton, {}, menu->actionGeometry(choices[2]).center());
        QCOMPARE(engine->cacheLimitMb(), 500);
        QCOMPARE(changed.count(), 1);
        QTest::mouseClick(settings, Qt::LeftButton);
        QVERIFY(menu->actions().at(menu->actions().size() - 3)->isChecked());
        menu->hide();
        QTest::mouseClick(speed, Qt::LeftButton);
        QVERIFY(menu->isVisible());
        QCOMPARE(menu->actions().size(), VideoPlayerEngine::motionAvailable() ? 11 : 10);
        QTest::mouseClick(menu, Qt::LeftButton, {}, menu->actionGeometry(menu->actions().back()).center());
        QCOMPARE(engine->speed(), 3.f);
        window.close();
    }

    void motionModuleToggle() {
        VideoPlayerEngine engine;
        QVERIFY(engine.motionEnabled());
        engine.setFrameSync(true);
        engine.setMotion(VideoPlayerEngine::Slow);
        engine.setSlowRate(.37f);
        engine.open(video("long"));
        QTRY_VERIFY_WITH_TIMEOUT(!engine.currentFrame().isNull(), 1500);
        engine.pause();
        const auto position = engine.positionMs();
        QCOMPARE(engine.motionLoaded(), VideoPlayerEngine::motionAvailable());
        engine.setMotionEnabled(false);
        QVERIFY(!engine.motionLoaded());
        QCOMPARE(engine.positionMs(), position);
        QCOMPARE(engine.state(), VideoPlayerEngine::Paused);
        QCOMPARE(engine.motion(), VideoPlayerEngine::Slow);
        QCOMPARE(engine.sliderRate(), .37f);
        engine.open(video("short"));
        QTRY_VERIFY_WITH_TIMEOUT(!engine.currentFrame().isNull(), 1500);
        engine.setFrameSync(false);
        engine.setFrameSync(true);
        QVERIFY(!engine.motionEnabled() && !engine.motionLoaded());
        engine.setMotionEnabled(true);
        QCOMPARE(engine.motionLoaded(), VideoPlayerEngine::motionAvailable());
        QCOMPARE(engine.speed(), .37f);
        engine.stop();
        QVERIFY(!engine.motionLoaded());
    }

    void frameSyncOwnsPresentationUntilHidden() {
        VideoPlayerEngine engine;
        QSignalSpy finished(&engine, &VideoPlayerEngine::finished);
        engine.setFrameSync(true);
        engine.open(video("short"));
        QTRY_COMPARE_WITH_TIMEOUT(engine.state(), VideoPlayerEngine::Playing, 1500);
        QTest::qWait(110);
        QCOMPARE(engine.positionMs(), 0);
        engine.presentTick();
        QVERIFY(engine.positionMs() >= 100);
        const auto presented = engine.positionMs();
        QTest::qWait(55);
        QCOMPARE(engine.positionMs(), presented);
        engine.setFrameSync(false);
        QTRY_COMPARE_WITH_TIMEOUT(finished.count(), 1, 1500);
    }

    // Настоящий цикл событий без 10-мс пауз QTest::qWait между кадрами.
    void animatedChatRoundTrip() {
        QWidget chat;
        const auto area = QGuiApplication::primaryScreen()->availableGeometry();
        chat.setGeometry(area.adjusted(20, 40, -20, -40));
        chat.show();
        QVERIFY(QTest::qWaitForWindowExposed(&chat));
        const auto size = QSize(1152, 648).boundedTo(chat.size());
        const QRect player(area.center() - QPoint(size.width() / 2, size.height() / 2), size);
        VideoPlayerWindow window;
        window.setGeometry(player);
        auto source = std::make_shared<VideoSource>();
        source->viewport = &chat;
        source->bounds = [area] { return QRect(area.right() - 540, area.bottom() - 340, 426, 240); };
        source->poster = QImage(336, 600, QImage::Format_RGB32);
        source->poster.fill(Qt::darkBlue);
        QEventLoop loop;
        connect(&window, &VideoPlayerWindow::closed, &loop, &QEventLoop::quit);
        QTimer watchdog;
        watchdog.setSingleShot(true);
        connect(&watchdog, &QTimer::timeout, &loop, &QEventLoop::quit);
        bool opened = false;
        window.playFile(video("long"), source);
        QTimer::singleShot(650, &loop, [&] {
            opened = source->active && source->progress == 1 && window.geometry() == player;
            window.requestClose();
        });
        watchdog.start(3000);
        loop.exec();
        QVERIFY(watchdog.isActive());
        QVERIFY(opened);
        QVERIFY(!window.isVisible() && !source->active && source->progress == 0);
        QVERIFY(!chat.findChild<QWidget*>("videoShade"));
    }

    void animatedOriginAndMiniRestore() {
        struct Chat : QWidget {
            VideoOrigin source;
            bool returned = false;
            void paintEvent(QPaintEvent*) override {
                if (source && !source->active && source->progress == 0) returned = true;
            }
        } chat;
        chat.resize(760, 550); chat.show();
        VideoPlayerWindow window;
        const QRect normal(45, 80, 650, 366);
        window.setGeometry(normal);
        auto source = std::make_shared<VideoSource>();
        source->viewport = &chat;
        QRect card(50, 210, 320, 180);
        source->bounds = [&] { return card; };
        source->poster = QImage(card.size(), QImage::Format_RGB32); source->poster.fill(Qt::darkBlue);
        auto* engine = window.findChild<VideoPlayerEngine*>();
        QSignalSpy opened(&window, &VideoPlayerWindow::fileOpened), closed(&window, &VideoPlayerWindow::closed);
        window.playFile(video("long"), source);
        QVERIFY(source->active);
        QTRY_VERIFY_WITH_TIMEOUT(source->progress > 0 && source->progress < 1, 300);
        QCOMPARE(window.playbackGeometry(), normal);
        QTRY_COMPARE_WITH_TIMEOUT(source->progress, 1., 1000);
        QTRY_COMPARE(opened.size(), 1);
        engine->pause();
        const auto held = engine->positionMs();
        QTest::keyClick(&window, Qt::Key_P);
        QTRY_VERIFY_WITH_TIMEOUT(window.mini() && window.width() < 450, 1500);
        QCOMPARE(window.playbackGeometry(), normal);
        card.translate(0, -80);
        window.playFile(video("long"), source);
        QTRY_VERIFY_WITH_TIMEOUT(!window.mini() && window.geometry() == normal, 1500);
        QCOMPARE(engine->positionMs(), held); QCOMPARE(opened.size(), 1);
        QTest::keyClick(&window, Qt::Key_F);
        QTRY_VERIFY_WITH_TIMEOUT(window.isFullScreen(), 1000);
        auto* controls = window.findChild<VideoControls*>();
        QVERIFY(controls);
        QTRY_VERIFY_WITH_TIMEOUT(!controls->testAttribute(Qt::WA_TransparentForMouseEvents), 1000);
        auto* full = controls->findChild<QPushButton*>("fullscreen");
        QVERIFY(full && full->toolTip().endsWith(" · F"));
        // Настоящая карточка должна отрисоваться до закрытия, пока ещё видна поверхность плеера.
        chat.source = source;
        bool restoredBeforeClose = false;
        connect(&window, &VideoPlayerWindow::closed, &chat, [&] { restoredBeforeClose = chat.returned && window.isVisible(); });
        QTest::keyClick(&window, Qt::Key_Escape);
        QTRY_COMPARE_WITH_TIMEOUT(closed.size(), 1, 1500);
        QVERIFY(!window.isVisible());
        QCOMPARE(engine->state(), VideoPlayerEngine::Stopped);
        QVERIFY(restoredBeforeClose);
        QCOMPARE(source->progress, 0.); QVERIFY(!source->active);
        QCOMPARE(window.playbackGeometry(), normal);
        QVERIFY(!chat.findChild<QWidget*>("videoShade"));
    }

    void portraitTransitionKeepsBarsClear() {
        // В файле 64×32 с поворотом. После поворота верх зелёный, низ красный, как у превью из кеша.
        QFile data(QFINDTESTDATA("data/preview_video_rotated.b64"));
        QVERIFY(data.open(QIODevice::ReadOnly));
        const auto mp4 = QByteArray::fromBase64(data.readAll());
        QFile clip(directory.filePath("portrait.mp4"));
        QVERIFY(clip.open(QIODevice::WriteOnly));
        QCOMPARE(clip.write(mp4), mp4.size());
        clip.close();

        VideoPlayerWindow window;
        window.setGeometry(60, 80, 640, 360);
        auto source = std::make_shared<VideoSource>();
        source->bounds = [] { return QRect(220, 170, 320, 180); };
        source->poster = QImage(32, 64, QImage::Format_RGB32);
        source->poster.fill(Qt::red);
        QPainter poster(&source->poster);
        poster.fillRect(0, 0, 32, 32, Qt::darkGreen);
        poster.end();

        auto checkPicture = [&] {
            // От заполнения карточки по ширине (320) до вписывания по высоте (360 / 2).
            const int half = qRound((320 - 140 * source->progress) / 2);
            auto* surface = window.controls()->parentWidget();
            QImage view;
#ifdef Q_OS_WIN
            // DXGI выводит в native окно, QWidget::grab видит только растровый backing store.
            if (QApplication::platformName() == "windows") {
                if (surface == &window) QTest::qWait(60);
                const auto at = window.mapToGlobal(QPoint()) - window.screen()->geometry().topLeft();
                view = window.screen()->grabWindow(0, at.x(), at.y(), window.width(), window.height()).toImage();
            } else
#endif
            view = surface->grab().toImage();
            QVERIFY(!view.isNull());
            const auto pixel = [&](int x, int y) {
                const auto scale = view.devicePixelRatio();
                return view.pixelColor(qRound((320 + x) * scale), qRound((180 + y) * scale));
            };
            for (int side : {-1, 1}) {
                const auto bar = pixel(side * (half + 6), 0);
                QVERIFY(bar.alpha() == 255 && bar.value() < 20);
                const auto top = pixel(side * (half - 6), -26), bottom = pixel(side * (half - 6), 26);
                QVERIFY(top.green() > 80 && top.red() < 40);
                QVERIFY(bottom.red() > 180 && bottom.green() < 40);
            }
        };
        auto* engine = window.findChild<VideoPlayerEngine*>();
        window.playFile(clip.fileName(), source);
        QTRY_VERIFY_WITH_TIMEOUT(source->progress > .25 && source->progress < .9, 1000);
        checkPicture();
        QTRY_COMPARE_WITH_TIMEOUT(source->progress, 1., 1500);
        QVERIFY(!engine->currentFrame().isNull());
        engine->pause();
        QCOMPARE(engine->videoRotation(), 270);
        checkPicture();
        window.requestClose();
        QTRY_VERIFY_WITH_TIMEOUT(source->progress < .7 && source->progress > .1, 1000);
        checkPicture();
        QTRY_VERIFY_WITH_TIMEOUT(!window.isVisible(), 1000);
    }

    void offsetCardKeepsNativePlayerFixed() {
        QWidget chat;
        chat.setGeometry(0, 0, 780, 560);
        chat.show();
        VideoPlayerWindow window;
        const QRect normal(344, 245, 420, 236);
        const QRect card(42, 40, 260, 146);
        window.setGeometry(normal);
        window.winId(); // Как после восстановления положения из настроек.
        auto source = std::make_shared<VideoSource>();
        source->viewport = &chat;
        source->bounds = [card] { return card; };
        source->poster = QImage(card.size(), QImage::Format_RGB32);
        source->poster.fill(Qt::darkBlue);
        auto* panel = window.findChild<VideoControls*>();
        QVERIFY(panel);
        const auto panelRect = [panel] { return panel->geometry().translated(panel->parentWidget()->geometry().topLeft()); };
        const bool x11 = QApplication::platformName() == "xcb";
        // Первый кадр замены ещё рисуется. В этот момент старый буфер должен оставаться видимым.
        struct Handoff : QObject {
            QWidget* player = nullptr;
            QPointer<QWidget> layer;
            bool opening = false, closing = false;
            bool eventFilter(QObject* obj, QEvent* e) override {
                if (e->type() != QEvent::Paint) return false;
                if (obj == player && layer && layer->isVisible() && !layer->updatesEnabled()) opening = true;
                if (obj->objectName() == "videoMotionLayer" && player->isVisible() && !player->updatesEnabled()) closing = true;
                return false;
            }
        } handoff;
        handoff.player = &window;
        if (x11) qApp->installEventFilter(&handoff);
        QSignalSpy moved(window.windowHandle(), &QWindow::xChanged);
        QSignalSpy resized(window.windowHandle(), &QWindow::widthChanged);
        QSignalSpy closed(&window, &VideoPlayerWindow::closed);

        window.playFile(video("long"), source);
        QCOMPARE(panelRect(), card);
        QVERIFY(panel->isHidden());
        if (x11) {
            QVERIFY(window.testAttribute(Qt::WA_X11NetWmWindowTypeUtility));
            QCOMPARE(window.geometry(), normal);
            QVERIFY(panel->window()->windowFlags().testFlag(Qt::WindowTransparentForInput));
            handoff.layer = panel->window();
        }
        QTRY_COMPARE_WITH_TIMEOUT(source->progress, 1., 1500);
        QVERIFY(!window.testAttribute(Qt::WA_X11NetWmWindowTypeUtility));
        QCOMPARE(panel->parentWidget(), &window);
        QCOMPARE(panelRect(), normal);
        QVERIFY(panel->isVisible());
        if (x11) {
            QTRY_VERIFY_WITH_TIMEOUT(!handoff.layer, 1000);
            QVERIFY(handoff.opening);
        }
        window.requestClose();
        window.requestClose();
        QCOMPARE(panelRect(), normal);
        if (x11) QCOMPARE(window.geometry(), normal);
        QTRY_COMPARE_WITH_TIMEOUT(closed.size(), 1, 1500);
        if (x11) {
            QVERIFY(handoff.closing);
            QVERIFY(window.updatesEnabled());
            QCOMPARE(moved.size(), 0);
            QCOMPARE(resized.size(), 0);
        }
        QVERIFY(!source->active);
        QCOMPARE(panel->parentWidget(), &window);
        QTRY_VERIFY(!window.findChild<QWidget*>("videoMotionLayer"));
    }

    void hideDuringReturnDoesNotWaitForSwap() {
        VideoPlayerWindow window;
        auto source = std::make_shared<VideoSource>();
        source->bounds = [] { return QRect(40, 100, 300, 170); };
        QSignalSpy closed(&window, &VideoPlayerWindow::closed);
        window.playFile(video("long"), source);
        QTRY_VERIFY_WITH_TIMEOUT(source->progress > 0, 1000);
        window.requestClose();
        window.hide();
        QTRY_COMPARE_WITH_TIMEOUT(closed.size(), 1, 1000);
        QVERIFY(!source->active);
        QCOMPARE(source->progress, 0.);
    }

    void reverseBeforeOpenFinishes() {
        VideoPlayerWindow window;
        window.setGeometry(320, 220, 420, 236);
        auto source = std::make_shared<VideoSource>();
        source->bounds = [] { return QRect(40, 100, 300, 170); };
        QSignalSpy closed(&window, &VideoPlayerWindow::closed);
        window.playFile(video("long"), source);
        QTRY_VERIFY_WITH_TIMEOUT(source->progress > 0 && source->progress < 1, 300);
        const auto at = source->progress;
        window.requestClose();
        QVERIFY(qAbs(source->progress - at) < .001);
        QTRY_COMPARE_WITH_TIMEOUT(closed.size(), 1, 1200);
        QVERIFY(!source->active);
    }

    void playbackRate() {
        VideoPlayerEngine engine;
        engine.setMix(.5f, 2.f);
        QElapsedTimer timer;
        timer.start(); engine.open(video("long"));
        QTRY_VERIFY_WITH_TIMEOUT(engine.positionMs() >= 700, 1200);
        QVERIFY(timer.elapsed() < 650);
        engine.setMix(.5f, .5f);
        const auto base = engine.positionMs();
        QTest::qWait(350);
        QVERIFY(engine.positionMs() - base >= 120 && engine.positionMs() - base < 300);
    }

    void rulerClock() {
        VideoPlayerEngine engine;
        engine.setMotion(VideoPlayerEngine::Slow);
        engine.open(video("long"));
        QTRY_VERIFY_WITH_TIMEOUT(!engine.currentFrame().isNull(), 1500);
        engine.seekMs(1600);
        for (const float rate : {.01f, -.01f}) {
            engine.setSlowRate(rate);
            QVector<double> ticks;
            auto connection = connect(&engine, &VideoPlayerEngine::positionChanged, this, [&] { ticks.append(engine.presentationMs()); });
            QTRY_VERIFY_WITH_TIMEOUT(ticks.size() >= 5, 800);
            disconnect(connection);
            bool submillisecond = false;
            for (int i = 1; i < ticks.size(); ++i) {
                const double step = (ticks[i] - ticks[i - 1]) * (rate < 0 ? -1 : 1);
                QVERIFY(step > 0);
                if (step < 1.) submillisecond = true;
            }
            QVERIFY(submillisecond);
            engine.setSlowRate(0);
            const auto held = engine.presentationMs();
            QTest::qWait(40);
            QCOMPARE(engine.presentationMs(), held);
        }
    }

    void rulerSubpixel() {
        QWidget host;
        host.resize(800, 450);
        VideoPlayerEngine engine;
        engine.setFrameSync(true);
        VideoControls controls(&engine, &host);
        controls.setGeometry(host.rect());
        engine.setMotion(VideoPlayerEngine::Slow);
        controls.reset(video("long"), {});
        auto* rate = controls.findChild<QSlider*>("slowRate");
        auto* index = controls.findChild<VideoSeek*>();
        QVERIFY(rate && index);
        VideoFrameWindow window;
        engine.open(video("long"), index->frameMarks());
        QTRY_VERIFY_WITH_TIMEOUT(!engine.currentFrame().isNull(), 1500);
        engine.pause();
        engine.seekMs(1600);
        host.show();
        controls.project(false, false, 1., 0., 0., true);
        rate->setFocus();
        QTest::mouseMove(&controls, QPoint(4, 5));
        QTRY_VERIFY_WITH_TIMEOUT(index->frameMarks()->lookup(1600, window), 1500);
        QTRY_VERIFY_WITH_TIMEOUT(engine.originalPts() == 1600 && engine.originalReady(1400), 1500);
        engine.beginJog(); // seek за правую границу кеша изменил бы цвет риски во время замера.
        QCOMPARE(rate->size(), QSize(714, 61));
        const double center = rate->x() + (rate->width() - 1) * .5;
        for (double dpr : {1., 1.25, 1.5, 2.}) {
            QImage canvas(controls.size() * dpr, QImage::Format_ARGB32_Premultiplied);
            canvas.setDevicePixelRatio(dpr);
            int initialPeak = 0;
            double initialWeight = 0;
            // 25 fps, шаг 8 px. За миллисекунду центр яркости должен пройти ровно 0,2 px.
            for (int delta = 0; delta <= 5; ++delta) {
                engine.moveJog(1600 + delta);
                canvas.fill(QColor("#273245"));
                controls.render(&canvas);
                const int y = qRound((rate->y() + 15) * dpr);
                const int x = int((center - 40) * dpr);
                const int background = qRed(canvas.pixel(x + qRound(3 * dpr), y));
                double weight = 0., moment = 0.;
                int peak = 0;
                for (int i = x - qRound(2.5 * dpr); i <= x + qRound(2.5 * dpr); ++i) {
                    const int value = qMax(0, qRed(canvas.pixel(i, y)) - background);
                    peak = qMax(peak, value);
                    weight += value;
                    moment += value * (i + .5);
                }
                QVERIFY2(weight > 30, qPrintable(QString("DPR=%1 delta=%2 background=%3").arg(dpr).arg(delta).arg(background)));
                const double actual = moment / weight / dpr;
                const double expected = center - 40 - delta * .2;
                // Риска движется, но пиковая и суммарная яркость не должны пульсировать.
                if (!delta) { initialPeak = peak; initialWeight = weight; }
                const auto detail = QString("DPR=%1 delta=%2 cached=%3 peak=%4/%5 weight=%6/%7")
                    .arg(dpr).arg(delta).arg(engine.originalReady(1400)).arg(peak).arg(initialPeak).arg(weight).arg(initialWeight);
                QVERIFY2(qAbs(peak - initialPeak) <= 1, qPrintable(detail));
                QVERIFY2(qAbs(weight - initialWeight) <= .025 * initialWeight, qPrintable(detail));
                QVERIFY2(qAbs(actual - expected) < .075, qPrintable(QString("DPR=%1 x=%2 expected=%3").arg(dpr).arg(actual).arg(expected)));
                QVERIFY(qRed(canvas.pixel(int(center * dpr), int((rate->y() + 5) * dpr))) > 240);
                // 2-я секунда находится на десять кадров правее центра при 1600 мс.
                const double second = center + 80. - delta * .2;
                const int row = int((rate->y() + 20.75) * dpr);
                const int base = qRed(canvas.pixel(int((second - 8.) * dpr), row));
                weight = moment = 0.;
                for (int i = int((second - 4.) * dpr); i <= int((second + 4.) * dpr); ++i) {
                    const int value = qMax(0, qRed(canvas.pixel(i, row)) - base);
                    weight += value;
                    moment += value * (i + .5);
                }
                QVERIFY(weight > 300);
                QVERIFY(qAbs(moment / weight / dpr - second) < .12);
            }
        }
        controls.project(false, true, 1., 0., 0., true);
        QCOMPARE(rate->size(), QSize(714, 61));
        host.resize(320, 180);
        controls.setGeometry(host.rect());
        controls.project(true, false, 1., 0., 0., true);
        QCOMPARE(rate->height(), 61);
        auto* speed = controls.findChild<QPushButton*>("speed");
        QVERIFY(speed && speed->isVisible());
        for (const auto* button : controls.findChildren<QPushButton*>()) {
            if (button != speed && button->isVisible()) QVERIFY(!button->geometry().intersects(speed->geometry()));
        }
    }

    void slowMotionControls() {
        VideoPlayerWindow window;
        window.resize(800, 450);
        window.playFile(video("long"));
        auto* engine = window.findChild<VideoPlayerEngine*>();
        auto* controls = window.findChild<VideoControls*>();
        auto* button = window.findChild<QPushButton*>("slomo");
        auto* rate = window.findChild<QSlider*>("slowRate");
        QVERIFY(button && controls && rate && engine);
        QTRY_VERIFY_WITH_TIMEOUT(button->isVisible() && !controls->testAttribute(Qt::WA_TransparentForMouseEvents), 1500);
        QVERIFY(!rate->isVisible());
        engine->seekMs(2300);
        QTest::mouseClick(button, Qt::LeftButton);
        QVERIFY(button->isChecked() && rate->isVisible());
        QCOMPARE(rate->minimum(), -300);
        QCOMPARE(rate->maximum(), 300);
        QCOMPARE(rate->value(), 100);
        QTest::mouseClick(rate, Qt::LeftButton, Qt::NoModifier, QPoint(64, 10));
        QCOMPARE(rate->value(), 100);
        QTRY_VERIFY_WITH_TIMEOUT(engine->speed() > 0 && engine->speed() < 1.f, 300);
        const QPoint zero(rate->width() / 2, rate->height() - 15);
        for (int target : {100, 0}) {
            for (int delta : {-9, -4, 4, 9}) {
                const int x = 47 + qRound((rate->width() - 95) * (300 + target + delta) / 600.);
                QTest::mouseClick(rate, Qt::LeftButton, Qt::NoModifier, QPoint(x, zero.y()));
                if (qAbs(delta) == 4) QCOMPARE(rate->value(), target);
                else QVERIFY(qAbs(rate->value() - target - delta) <= 1);
            }
            rate->setValue(target + 1);
            QCOMPARE(engine->speed(), (target + 1) / 100.f);
        }
        QTest::mousePress(rate, Qt::LeftButton, Qt::NoModifier, zero);
        QCOMPARE(rate->value(), 0);
        QCOMPARE(engine->state(), VideoPlayerEngine::Playing);
        const auto held = engine->positionMs();
        QTest::qWait(100);
        QCOMPARE(engine->positionMs(), held);
        QTest::mouseMove(rate, QPoint(3, zero.y()));
        QTRY_COMPARE_WITH_TIMEOUT(engine->speed(), -3.f, 500);
        QCOMPARE(engine->state(), VideoPlayerEngine::Playing);
        QSignalSpy frames(engine, &VideoPlayerEngine::framePresented);
        QTRY_VERIFY_WITH_TIMEOUT(held - engine->positionMs() >= 400 && frames.count() >= 5, 1200);
        const auto back = engine->positionMs();
        QTest::mouseMove(rate, QPoint(rate->width() - 3, zero.y()));
        QTRY_COMPARE_WITH_TIMEOUT(engine->speed(), 3.f, 500);
        QTRY_VERIFY_WITH_TIMEOUT(engine->positionMs() >= back + 200, 700);
        QTest::mouseRelease(rate, Qt::LeftButton, Qt::NoModifier, zero);
        QCOMPARE(engine->speed(), 0.f);
        QCOMPARE(engine->state(), VideoPlayerEngine::Playing);
        rate->setValue(-37);
        QCOMPARE(engine->speed(), -.37f);
        engine->seekMs(100);
        QTRY_COMPARE_WITH_TIMEOUT(engine->state(), VideoPlayerEngine::Finished, 1000);
        QCOMPARE(engine->positionMs(), 0);
        QVERIFY(window.isVisible());
        rate->setValue(45);
        QTRY_VERIFY_WITH_TIMEOUT(engine->positionMs() > 100, 800);
        QTest::mouseClick(button, Qt::LeftButton);
        QVERIFY(!rate->isVisible());
        QCOMPARE(engine->speed(), 1.f);
        window.close();
    }

    void wheelProfile() {
        VideoWheelMotion wheel;
        wheel.plan(1000, 0, 1200);
        QCOMPARE(wheel.duration, 300.);
        double rate = 0;
        QCOMPARE(wheel.sample(150, rate), 1100.);
        QVERIFY(std::abs(rate - 4. / 3) < 1e-6);
        for (int t = 0; t <= 150; ++t) {
            double left, right;
            const auto x = wheel.sample(t, left);
            const auto y = wheel.sample(300 - t, right);
            QVERIFY(std::abs(x + y - 2200.) < 1e-6);
            QVERIFY(std::abs(left - right) < 1e-6);
        }
        const auto pos = wheel.sample(100, rate);
        wheel.plan(pos, rate, 800);
        double previous = rate;
        for (int t = 0; t <= std::ceil(wheel.duration); ++t) {
            wheel.sample(t, rate);
            QVERIFY(std::abs(rate - previous) <= VideoWheelMotion::Accel + 1e-6);
            previous = rate;
        }
        QCOMPARE(wheel.sample(1000, rate), 800.);
        QCOMPARE(rate, 0.);
        wheel.plan(40000, 0, 500);
        wheel.sample(wheel.duration / 2, rate);
        QCOMPARE(rate, -16.);
        // По ходу движения гасятся только добавленные колесом скорость и смещение.
        for (const double slider : {-3., -.5, .5, 1., 3.}) {
            const auto sign = slider < 0 ? -1. : 1.;
            const auto step = sign * VideoWheelMotion::Step;
            wheel.plan(4000, slider, 4000 + step, slider);
            for (int t = 0; t <= 340; ++t) {
                const double position = wheel.sample(t, rate);
                QVERIFY(rate * sign >= std::abs(slider));
                if (t >= 300) {
                    QCOMPARE(position, 4000 + step + slider * t);
                    QCOMPARE(rate, slider);
                }
            }
            const auto current = wheel.sample(100, rate);
            const auto before = rate;
            wheel.plan(current, rate, wheel.targetAt(100) + step, slider);
            QCOMPARE(wheel.sample(0, rate), current);
            QCOMPARE(rate, before);
            QCOMPARE(wheel.sample(500, rate), 4000 + 2 * step + slider * 600);
            QCOMPARE(rate, slider);
            wheel.plan(40000, slider, 40000 + sign * 30000, slider);
            wheel.sample(wheel.duration / 2, rate);
            QCOMPARE(rate, sign * 16.);
        }
        wheel.planTimeline(1000, 1300);
        QCOMPARE(wheel.sample(50, rate), 1100.);
        QCOMPARE(rate, 2.);
        wheel.planTimeline(1100, 1600);
        QCOMPARE(wheel.sample(75, rate), 1350.);
        QCOMPARE(rate, 500. / 150.);
        QCOMPARE(wheel.sample(150, rate), 1600.);
        VideoPlaybackRamp ramp{1000, 0, true};
        double x;
        QCOMPARE(ramp.sample(150, 1, x), .5);
        QCOMPARE(x, 1037.5);
        QCOMPARE(ramp.sample(300, 1, x), 1.);
        QCOMPARE(x, 1150.);
        ramp = {x, 1, false};
        QCOMPARE(ramp.sample(300, -1, x), 0.);
        QCOMPARE(x, 1000.);
        for (double rate : {-1., 1.}) {
            ramp = {1000, 1, false, 1000 + rate * 137};
            double previous = 1000, speed = 1.;
            for (int i = 0; i <= 300; ++i) {
                const auto next = ramp.sample(i, rate, x);
                QVERIFY(next >= 0 && next <= speed);
                QVERIFY((x - previous) * rate >= 0);
                speed = next;
                previous = x;
            }
            QCOMPARE(speed, 0.);
            QCOMPARE(x, ramp.stop);
        }
    }

    void timelineWheel() {
        VideoPlayerWindow window;
        window.resize(800, 450);
        window.playFile(video("long"));
        auto* engine = window.findChild<VideoPlayerEngine*>();
        auto* seek = window.findChild<QSlider*>("videoSeek");
        QVERIFY(engine && seek);
        QTRY_VERIFY_WITH_TIMEOUT(seek->isVisible() && !engine->currentFrame().isNull(), 1500);
        engine->pause();
        engine->seekMs(1000);
        QSignalSpy keys(window.controls(), &VideoControls::scrubFrameChanged);
        auto wheel = [&](int angle) {
            const QPoint point(seek->width() / 2, seek->height() - 20);
            QWheelEvent event(point, seek->mapToGlobal(point), {}, {0, angle}, Qt::NoButton, Qt::NoModifier, Qt::NoScrollPhase, false);
            QApplication::sendEvent(seek, &event);
            QVERIFY(event.isAccepted());
        };
        QElapsedTimer clock;
        clock.start();
        wheel(120);
        QCOMPARE(engine->positionMs(), 1000);
        QCOMPARE(engine->speed(), 2.f);
        QTRY_VERIFY_WITH_TIMEOUT(engine->positionMs() > 1000 && engine->positionMs() < 1300, 200);
        wheel(120);
        QVERIFY(engine->speed() > 2.f);
        QTRY_VERIFY_WITH_TIMEOUT(engine->positionMs() == 1600 && !engine->needsTick(), 500);
        QVERIFY(clock.elapsed() >= 150 && clock.elapsed() < 500);
        wheel(240); wheel(-240); wheel(-60); wheel(-60);
        QTRY_VERIFY_WITH_TIMEOUT(engine->positionMs() == 1300 && !engine->needsTick(), 500);
        QTRY_VERIFY_WITH_TIMEOUT(qAbs(engine->originalPts() - 1300) <= 40, 1000);
        QCOMPARE(seek->value(), 1300);
        QCOMPARE(engine->state(), VideoPlayerEngine::Paused);
        QCOMPARE(keys.size(), 0);
        wheel(-600);
        QTRY_VERIFY_WITH_TIMEOUT(engine->positionMs() == 0 && !engine->needsTick(), 500);
        wheel(1800);
        QTRY_VERIFY_WITH_TIMEOUT(engine->positionMs() == engine->durationMs() && !engine->needsTick(), 500);
        engine->seekMs(1000);
        engine->play();
        wheel(120);
        QTRY_VERIFY_WITH_TIMEOUT(engine->positionMs() > 1400, 1000);
        QCOMPARE(engine->state(), VideoPlayerEngine::Playing);
        QCOMPARE(engine->speed(), 1.f);
        QCOMPARE(keys.size(), 0);
    }

    void jogWheel() {
        VideoPlayerWindow window;
        window.resize(800, 450);
        window.playFile(video("long"));
        auto* engine = window.findChild<VideoPlayerEngine*>();
        auto* rate = window.findChild<QSlider*>("slowRate");
        auto* button = window.findChild<QPushButton*>("slomo");
        QTRY_VERIFY_WITH_TIMEOUT(button->isVisible() && !engine->currentFrame().isNull(), 1500);
        QTest::mouseClick(button, Qt::LeftButton);
        engine->pause();
        engine->seekMs(1000);
        auto wheel = [&](int angle) {
            const QPoint point(200, 12);
            QWheelEvent event(point, rate->mapToGlobal(point), {}, {0, angle}, Qt::NoButton, Qt::NoModifier, Qt::NoScrollPhase, false);
            QApplication::sendEvent(rate, &event);
            QVERIFY(event.isAccepted());
        };
        QElapsedTimer time;
        time.start();
        wheel(120);
        QCOMPARE(engine->positionMs(), 1000);
        QTRY_VERIFY_WITH_TIMEOUT(engine->positionMs() > 1000 && engine->positionMs() < 1200, 250);
        QTRY_VERIFY_WITH_TIMEOUT(engine->positionMs() == 1200 && !engine->needsTick(), 800);
        QVERIFY(time.elapsed() >= 290 && time.elapsed() < 600);
        QCOMPARE(engine->state(), VideoPlayerEngine::Paused);
        wheel(120);
        QTest::qWait(70);
        wheel(120); wheel(-120); wheel(-120); wheel(-120);
        QTRY_VERIFY_WITH_TIMEOUT(engine->positionMs() == 1000 && !engine->needsTick(), 1200);
        wheel(-60); wheel(-60);
        QTRY_VERIFY_WITH_TIMEOUT(engine->positionMs() == 800 && !engine->needsTick(), 800);
        engine->seekMs(3940);
        wheel(120);
        QTRY_VERIFY_WITH_TIMEOUT(engine->positionMs() == 4000 && !engine->needsTick(), 800);
    }

    void jogWheelTempo_data() {
        QTest::addColumn<int>("direction");
        QTest::newRow("forward") << 1;
        QTest::newRow("reverse") << -1;
    }

    void jogWheelTempo() {
        QFETCH(int, direction);
        QVERIFY(fixture("wheel-tempo", "6", "6"));
        VideoPlayerEngine engine;
        engine.setMotionEnabled(false);
        engine.setMotion(VideoPlayerEngine::Slow);
        engine.setSlowAudio(VideoAudioMode::Scratch);
        engine.open(video("wheel-tempo"));
        QTRY_VERIFY_WITH_TIMEOUT(engine.positionMs() >= 700, 1500);
        if (direction < 0) {
            engine.setSlowRate(-.5f);
            engine.seekMs(5200);
            QTRY_VERIFY_WITH_TIMEOUT(engine.positionMs() < 5100 && engine.originalPts() >= 0, 1000);
        }
        float low = 0, high = 0;
        connect(&engine, &VideoPlayerEngine::speedChanged, &engine, [&] {
            low = std::min(low, engine.speed());
            high = std::max(high, engine.speed());
        });
        for (float speed : {.5f, 2.f}) {
            const auto slider = speed * direction;
            engine.setSlowRate(slider);
            low = high = engine.speed();
#ifdef TEST_NULL_AUDIO
            const auto silence = silentBlocks.load();
#endif
            engine.wheelJog(direction);
            if (speed == 2.f) {
                QTest::qWait(90);
                engine.wheelJog(direction);
            }
            QTest::qWait(550);
            DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "Test jog wheel: slider=%.3fx range=%.3f..%.3fx end=%.3fx",
                       engine.sliderRate(), low, high, engine.speed());
            QVERIFY(direction > 0 ? high > slider && low >= slider : low < slider && high <= slider);
            QCOMPARE(engine.speed(), slider);
            QCOMPARE(engine.sliderRate(), slider);
#ifdef TEST_NULL_AUDIO
            QCOMPARE(silentBlocks.load(), silence);
#endif
        }
        engine.seekMs(direction > 0 ? engine.durationMs() - 250 : 250);
        engine.wheelJog(direction);
        QTRY_COMPARE_WITH_TIMEOUT(engine.state(), VideoPlayerEngine::Finished, 1000);
        QCOMPARE(engine.positionMs(), direction > 0 ? engine.durationMs() : 0);
    }

    void pauseOriginal() {
        QVERIFY(fixture("vfr", "3"));
        auto marks = std::make_shared<VideoFrameMarks>();
        VideoPlayerEngine engine;
        engine.setMotion(VideoPlayerEngine::Slow);
        engine.setSlowRate(1.f);
        engine.open(video("vfr"), marks);
        QTRY_VERIFY_WITH_TIMEOUT(engine.positionMs() > 250, 1500);
        for (const float rate : {1.f, -.5f, .03f, 2.f}) {
            engine.setSlowRate(rate);
            engine.seekMs(1200);
            QTRY_VERIFY_WITH_TIMEOUT(engine.originalPts() >= 0 && qAbs(engine.positionMs() - 1200) > 2, 1000);
            const auto start = engine.positionMs();
            engine.togglePlayPause();
            QTRY_COMPARE_WITH_TIMEOUT(engine.state(), VideoPlayerEngine::Paused, 600);
            if (rate == .03f) {
                // На 0,03× проходим 4,5 мс и сохраняем дробную позицию между оригиналами.
                QVERIFY(std::abs(engine.presentationMs() - start - 4.5) <= .51);
                engine.play();
                continue;
            }
            QCOMPARE(engine.positionMs(), engine.originalPts());
            QCOMPARE(engine.presentationMs(), double(engine.originalPts()));
            QVERIFY(engine.positionMs() % 120 == 0 || engine.positionMs() % 120 == 80);
            if (rate < 0) QVERIFY(engine.positionMs() < start);
            if (rate >= 1) QVERIFY(engine.positionMs() > start);
            engine.play();
        }
    }

    void playPauseRamp() {
        VideoPlayerEngine engine;
        engine.setFrameSync(true);
        engine.open(video("long"));
        QTRY_VERIFY_WITH_TIMEOUT(!engine.currentFrame().isNull(), 1500);
        engine.pause();
        engine.seekMs(1200);
        engine.togglePlayPause();
        QTest::qWait(325);
        engine.presentTick();
        QCOMPARE(engine.positionMs(), 1350);
        QTRY_VERIFY_WITH_TIMEOUT(engine.originalReady(1520), 1000);
        engine.togglePlayPause();
        QVERIFY(!engine.playRequested());
        QTest::qWait(325);
        engine.presentTick();
        QCOMPARE(engine.state(), VideoPlayerEngine::Paused);
        QCOMPARE(engine.positionMs(), 1480);
        QCOMPARE(engine.originalPts(), engine.positionMs());
        engine.togglePlayPause();
        QTest::qWait(50);
        engine.presentTick();
        engine.togglePlayPause();
        QTest::qWait(160);
        engine.presentTick();
        QCOMPARE(engine.state(), VideoPlayerEngine::Paused);
        QCOMPARE(engine.positionMs(), engine.originalPts());
        QCOMPARE(engine.positionMs(), 1480);
    }

    void bookmarkBlend() {
        QVERIFY(fixture("blend", "3"));
        VideoPlayerWindow window;
        window.resize(640, 360);
        window.playFile(video("blend"));
        auto* engine = window.findChild<VideoPlayerEngine*>();
        QVERIFY(engine);
        QTRY_VERIFY_WITH_TIMEOUT(engine->positionMs() >= 80 && !engine->currentFrame().isNull(), 1500);
        engine->pause();
        QSignalSpy changes(engine, &VideoPlayerEngine::bookmarkFrameChanging);
        engine->playBookmark(1600);
        QTRY_COMPARE_WITH_TIMEOUT(changes.size(), 1, 1000);
#ifndef Q_OS_WIN
        auto* surface = window.findChild<QWidget*>("videoGL");
        if (!surface) surface = &window;
        auto sample = [&] {
            auto pixel = surface->grab(QRect(surface->rect().center(), QSize(2, 2))).toImage();
            return pixel.isNull() ? QColor() : pixel.pixelColor(0, 0);
        };
        bool mixed = false;
        for (int i = 0; i < 12; ++i) {
            const auto color = sample();
            if (color.red() > 25 && color.blue() > 25) mixed = true;
            QTest::qWait(10);
        }
        QVERIFY(mixed);
        QTRY_VERIFY_WITH_TIMEOUT(sample().blue() > 220 && sample().red() < 15, 500);
#else
        QTest::qWait(160);
#endif
        QVERIFY(engine->positionMs() > 1600);
        engine->seekMs(200);
        QTRY_VERIFY_WITH_TIMEOUT(engine->originalPts() >= 0 && engine->originalPts() < 1000, 1000);
        QCOMPARE(changes.size(), 1);
    }

    void videoRemote() {
        VideoPlayerWindow window;
        VideoRemoteController remote(&window);
        auto* panel = window.controls();
        auto* engine = panel->engine();
        const QByteArray group(32, 'g'), peer(32, 'p');
        auto origin = std::make_shared<VideoSource>();
        origin->group = QString::fromLatin1(group.toHex());
        origin->name = "test.mp4";
        QSignalSpy announcements(&remote, &VideoRemoteController::remoteEvent);
        QVERIFY(fixture("remote", "6"));
        window.playFile(video("remote"), origin);
        QTRY_COMPARE_WITH_TIMEOUT(announcements.size(), 1, 2000);
        QCOMPARE(announcements.first().at(0).toByteArray(), group);
        QVERIFY(announcements.first().at(1).toByteArray().isEmpty());
        QCOMPARE(QJsonDocument::fromJson(announcements.first().at(2).toByteArray()).object()["event"].toString(), QString("opened"));
        QTRY_VERIFY_WITH_TIMEOUT(!engine->currentFrame().isNull(), 2000);
        engine->pause();
        int seq = 0;
        QString session;
        auto send = [&](QString op, int value = 0, QJsonObject args = {}) {
            args["v"] = 1;
            args["seq"] = ++seq;
            args["session"] = session;
            args["op"] = op;
            args["value"] = value;
            const auto payload = QJsonDocument(args).toJson(QJsonDocument::Compact);
            return QJsonDocument::fromJson(remote.reply(group, peer, payload)).object();
        };
        QVERIFY(remote.reply(peer, peer, R"({"v":1,"seq":1,"op":"probe"})").isEmpty());
        auto initial = send("state");
        session = initial["session"].toString();
        QVERIFY(!session.isEmpty());
        QVERIFY(!initial["history"].toBool(true));
        QVERIFY(!send("adjacent", 1)["ok"].toBool());
        QSignalSpy activity(panel, &VideoControls::activity);
        QCOMPARE(send("volume", 37)["volume"].toInt(), 37);
        QCOMPARE(engine->volume(), mp3VolumeGain(37));
        for (const int db : {10, 20, 30, 40, 50, 0}) {
            const auto response = send("compressor", db);
            QVERIFY(response["ok"].toBool());
            QCOMPARE(response["compressor"].toInt(-1), db);
            QCOMPARE(response["volume"].toInt(), 37);
            QCOMPARE(engine->volume(), mp3VolumeGain(37));
            QCOMPARE(engine->compressorDb(), db);
        }
        for (const int db : {-10, 5, 15, 60}) QVERIFY(!send("compressor", db)["ok"].toBool());
        QCOMPARE(send("state")["compressor"].toInt(-1), 0);
        QCOMPARE(send("mute")["volume"].toInt(), 0);
        QCOMPARE(send("mute")["volume"].toInt(), 37);
        QCOMPARE(engine->volume(), mp3VolumeGain(37));
        QCOMPARE(activity.size(), 0);
        const int rev = send("state")["rev"].toInt();
        QJsonObject add{{"rev", rev}, {"from", -1}};
        QVERIFY(send("edit", 100, add)["ok"].toBool());
        QVERIFY(!send("edit", 300, add)["ok"].toBool());
        add["rev"] = rev + 1;
        QVERIFY(send("edit", 300, add)["ok"].toBool());
        auto reply = send("state");
        QCOMPARE(QByteArray::fromBase64(reply["marks"].toString().toLatin1()).toHex(), QByteArray("000000640000012c"));
        QVERIFY(send("edit", 400, {{"from", 300}, {"rev", rev + 2}})["ok"].toBool());
        engine->seekMs(200);
        QCOMPARE(send("prev")["selected"].toInt(), 100);
        engine->seekMs(200);
        QCOMPARE(send("next")["selected"].toInt(), 400);
        engine->seekMs(4399);
        QCOMPARE(send("prev")["selected"].toInt(), 100);
        engine->seekMs(4400);
        QCOMPARE(send("prev")["selected"].toInt(), 400);
        engine->seekMs(400);
        QCOMPARE(send("prev")["selected"].toInt(), 100);
        engine->seekMs(200);
        QCOMPARE(send("next")["selected"].toInt(), 400);
        QVERIFY(send("enter", 400, {{"rev", rev + 3}})["ok"].toBool());
        QVERIFY(send("edit", -1, {{"from", 400}, {"rev", rev + 3}})["ok"].toBool());
        QVERIFY(send("slow", 1)["ok"].toBool());
        QVERIFY(send("rate", -60)["ok"].toBool());
        QCOMPARE(engine->sliderRate(), -.6f);
        --seq;
        QVERIFY(!send("rate", 60)["ok"].toBool());
        QCOMPARE(send("rate", 0)["rate"].toInt(), 0);
        for (int i = 0; i < 3; ++i) QCOMPARE(send("audio", i)["audio"].toInt(), i);
        engine->pause();
        engine->seekMs(1600);
        QTRY_COMPARE_WITH_TIMEOUT(engine->originalPts(), qint64(1600), 1500);
        QJsonObject strip;
        QTRY_VERIFY_WITH_TIMEOUT((strip = send("state", 0, {{"frameAt", 5400}, {"sent", 123}})).contains("frames"), 1500);
        QCOMPARE(strip["sent"].toInt(), 123);
        const auto marks = QByteArray::fromBase64(strip["frames"].toString().toLatin1());
        QVERIFY(marks.size() >= 5 && marks.size() <= 640 && marks.size() % 5 == 0);
        QVERIFY(qFromBigEndian<qint32>(marks.constData()) <= 5400);
        QVERIFY(qFromBigEndian<qint32>(marks.constData() + marks.size() - 5) >= 5400);
        for (const int rate : {0, 100, -100}) {
            QVERIFY(send("rate", rate)["ok"].toBool());
            if (rate) {
                engine->play();
                QTest::qWait(120);
            }
            const auto shown = engine->originalPts();
            const auto at = engine->presentationMs();
            const auto began = send("begin", 700, {{"kind", "jog"}});
            QVERIFY(began["ok"].toBool());
            QCOMPARE(began["anchor"].toDouble(), at);
            const int held = seq;
            QSignalSpy changes(engine, &VideoPlayerEngine::framePresented);
            QTest::qWait(310);
            send("hold", 700, {{"grab", held}});
            QTest::qWait(50);
            QCOMPARE(changes.size(), 0);
            QCOMPARE(engine->originalPts(), shown);
            const auto released = send("end", 700, {{"grab", held}});
            QVERIFY(released["ok"].toBool());
            if (rate) {
                const auto coast = released["coast"].toObject();
                QCOMPARE(coast["start"].toDouble(), 0.);
                QCOMPARE(coast["target"].toDouble(), rate / 100.);
                QCOMPARE(coast["elapsed"].toDouble(), 0.);
                QCOMPARE(coast["scale"].toDouble(), 1.);
            } else QVERIFY(!released.contains("coast"));
            QCOMPARE(engine->presentationMs(), at);
            QCOMPARE(engine->state(), rate ? VideoPlayerEngine::Playing : VideoPlayerEngine::Paused);
            if (rate) QTRY_VERIFY_WITH_TIMEOUT((engine->presentationMs() - at) * rate > 0, 600);
            engine->pause();
        }
        QVERIFY(send("rate", 0)["ok"].toBool());
        const auto anchor = engine->presentationMs();
        QVERIFY(send("begin", 0, {{"kind", "jog"}})["ok"].toBool());
        const int grab = seq;
        QVERIFY(engine->jogHeld());
        send("move", 700, {{"grab", grab}, {"delta", 200}});
        QTRY_VERIFY_WITH_TIMEOUT(qAbs(engine->presentationMs() - anchor - 200.) < .01, 800);
        QTRY_VERIFY_WITH_TIMEOUT(!engine->jogHeld(), 1600);
        QVERIFY(!send("end", 800, {{"grab", grab}})["ok"].toBool());
        QVERIFY(send("begin", 0, {{"kind", "jog"}})["ok"].toBool());
        const int throwing = seq;
        QTest::qWait(32);
        const auto thrown = send("end", 0, {{"grab", throwing}, {"delta", -80}});
        QCOMPARE(thrown["coast"].toObject()["decay"].toDouble(), VideoPlayerEngine::JogDecayMs);
        QVERIFY(thrown["speed"].toDouble() < 0 && !thrown["playing"].toBool());
        QTest::qWait(100);
        QVERIFY(engine->presentationMs() < thrown["display"].toDouble());
        engine->stopJog();
        QTRY_COMPARE_WITH_TIMEOUT(panel->keyMap().size(), 256, 2000);
        QVector<qint64> many;
        for (int i = 0; i < 400; ++i) many.append(i);
        panel->setBookmarks(many);
        auto page = send("state");
        QCOMPARE(QByteArray::fromBase64(page["marks"].toString().toLatin1()).size(), 180 * 4);
        page = send("state", 0, {{"first", 360}, {"rev", panel->bookmarkRevision()}});
        QCOMPARE(page["first"].toInt(), 360);
        QCOMPARE(QByteArray::fromBase64(page["marks"].toString().toLatin1()).size(), 40 * 4);
        auto keys = send("state", 0, {{"first", 400}, {"rev", panel->bookmarkRevision()}});
        QCOMPARE(QByteArray::fromBase64(keys["keys"].toString().toLatin1()).size(), 256);
        QVERIFY(send("begin", 0, {{"kind", "seek"}})["ok"].toBool());
        const int seek = seq;
        send("move", 800, {{"grab", seek}});
        QCOMPARE(engine->positionMs(), 800);
        emit panel->localInput();
        QVERIFY(!send("end", 900, {{"grab", seek}})["ok"].toBool());
        QCOMPARE(engine->positionMs(), 800);
        auto chatVideo = std::make_shared<VideoSource>(*origin);
        chatVideo->chat = origin->group;
        chatVideo->messageKey = QString(64, 'a');
        window.playFile(video("long"), chatVideo);
        QTRY_VERIFY_WITH_TIMEOUT(!send("probe").isEmpty(), 1500);
        QVERIFY(send("probe")["session"].toString() != session);
        QVERIFY(!send("play", 1)["ok"].toBool());
        QSignalSpy steps(panel, &VideoControls::adjacentRequested);
        QVERIFY(!send("adjacent", -1)["ok"].toBool()); // Команда от прошлого файла.
        initial = send("state");
        QVERIFY(initial["history"].toBool());
        session = initial["session"].toString();
        QVERIFY(!send("adjacent", 0)["ok"].toBool());
        QVERIFY(!send("adjacent", 2)["ok"].toBool());
        QVERIFY(send("slow", 1)["ok"].toBool());
        QVERIFY(send("adjacent", -1)["ok"].toBool());
        --seq;
        QVERIFY(!send("adjacent", -1)["ok"].toBool());
        QVERIFY(send("slow", 0)["ok"].toBool());
        QVERIFY(send("adjacent", 1)["ok"].toBool());
        QCOMPARE(steps.size(), 2);
        QCOMPARE(steps.at(0).at(0).toBool(), false);
        QCOMPARE(steps.at(1).at(0).toBool(), true);
        QVERIFY(engine->motion() != VideoPlayerEngine::Slow);
        engine->pause();
        engine->seekMs(engine->durationMs() - 300);
        QVERIFY(send("state").contains("position"));
        engine->play();
        QTRY_COMPARE_WITH_TIMEOUT(engine->state(), VideoPlayerEngine::Finished, 1500);
        QTest::qWait(400);
        QVERIFY(window.isVisible());
        QSignalSpy events(&remote, &VideoRemoteController::remoteEvent);
        const auto play = send("play", 1);
        QVERIFY(play["ok"].toBool());
        QCOMPARE(events.size(), 1);
        const auto event = QJsonDocument::fromJson(events.first().at(2).toByteArray()).object();
        QCOMPARE(event["event"].toString(), QString("ramp"));
        QCOMPARE(event["ramp"].toObject()["factor"].toDouble(), 0.);
        QVERIFY(event["stamp"].toDouble() < play["stamp"].toDouble());
        QCOMPARE(play["ramp"].toObject()["duration"].toDouble(), 300.);
        QVERIFY(send("state").contains("position"));
        QVERIFY(window.remoteActive());
        events.clear();
        auto* closeButton = panel->findChild<QPushButton*>("close");
        QVERIFY(closeButton);
        closeButton->click();
        QTRY_VERIFY_WITH_TIMEOUT(!window.isVisible(), 1500);
        QVERIFY(send("probe").isEmpty());
        QVERIFY(!events.isEmpty());
        QCOMPARE(events.last().at(0).toByteArray(), group);
        QVERIFY(events.last().at(1).toByteArray().isEmpty());
        const auto closed = QJsonDocument::fromJson(events.last().at(2).toByteArray()).object();
        QCOMPARE(closed["event"].toString(), QString("closed"));
        QCOMPARE(closed["session"].toString(), session);
    }

    void bookmarkMouseAndKeys() {
        VideoPlayerWindow window;
        window.resize(800, 450);
        window.playFile(video("long"));
        auto* engine = window.findChild<VideoPlayerEngine*>();
        auto* controls = window.controls();
        auto* seek = window.findChild<QSlider*>("videoSeek");
        auto* rate = window.findChild<QSlider*>("slowRate");
        auto* button = window.findChild<QPushButton*>("slomo");
        QTRY_VERIFY_WITH_TIMEOUT(seek->isVisible() && !controls->testAttribute(Qt::WA_TransparentForMouseEvents) &&
                                 !engine->currentFrame().isNull(), 1500);
        engine->pause();
        engine->seekMs(1400);
        QSignalSpy edits(controls, &VideoControls::bookmarkEdited);
        // Реальная маршрутизация двух щелчков через окно, на 12 px ниже оси перемотки.
        const QPoint point(seek->width() / 2, seek->height() - 8);
        const auto inWindow = seek->mapTo(&window, point);
        QCOMPARE(window.childAt(inWindow), seek);
        QTest::mouseMove(window.windowHandle(), inWindow);
        QTRY_COMPARE_WITH_TIMEOUT(seek->cursor().shape(), Qt::CrossCursor, 500);
        QTest::mouseDClick(window.windowHandle(), Qt::LeftButton, Qt::NoModifier, inWindow);
        QCOMPARE(seek->cursor().shape(), Qt::SizeHorCursor);
        QCOMPARE(edits.size(), 1);
        QCOMPARE(engine->positionMs(), 1400);
        const auto first = controls->bookmarks().first();
        QVERIFY(qAbs(first - 2000) < 5);
        const auto dest = point + QPoint(40, 0);
        const auto drag = [](QWidget* slider, QPoint a, QPoint b) {
            QTest::mousePress(slider, Qt::LeftButton, Qt::NoModifier, a);
            QTest::mouseMove(slider, b, 15);
            QTest::mouseRelease(slider, Qt::LeftButton, Qt::NoModifier, b);
        };
        drag(seek, point, dest);
        QCOMPARE(edits.size(), 2);
        QCOMPARE(engine->positionMs(), 1400);
        const auto second = controls->bookmarks().first();
        QVERIFY(second > first + 180);
        QTest::mouseClick(button, Qt::LeftButton);
        engine->setSlowRate(0);
        engine->seekMs(second - 200);
        QTRY_VERIFY_WITH_TIMEOUT(engine->originalReady((second - 200) / 40 * 40), 1500);
        VideoFrameWindow marks;
        QTRY_VERIFY_WITH_TIMEOUT(controls->findChild<VideoSeek*>()->frameMarks()->lookup(second, marks), 1500);
        const QPoint flag(rate->width() / 2 + 40, 29);
        const auto onJog = rate->mapTo(&window, flag);
        QCOMPARE(window.childAt(onJog), rate);
        QTest::mouseMove(window.windowHandle(), onJog);
        QTRY_COMPARE_WITH_TIMEOUT(rate->cursor().shape(), Qt::SizeHorCursor, 500);
        drag(rate, flag, flag + QPoint(16, 0));
        QCOMPARE(edits.size(), 3);
        QCOMPARE(controls->bookmarks().first(), second + 80);
        QCOMPARE(engine->positionMs(), second - 200);
        QTest::keyClick(&window, Qt::Key_Delete);
        QCOMPARE(controls->bookmarks().size(), 1);
        const QPoint onMain(qRound((second + 80.) * (seek->width() - 1) / 4000.), dest.y());
        QTest::mouseClick(seek, Qt::LeftButton, Qt::NoModifier, onMain);
        QTest::keyClick(&window, Qt::Key_Return);
        QTRY_VERIFY_WITH_TIMEOUT(engine->positionMs() > second + 80 && engine->playRequested(), 800);
        QVERIFY(engine->speed() > 0);
        QTest::keyClick(&window, Qt::Key_Enter);
        QVERIFY(!engine->playRequested());
        QTRY_VERIFY_WITH_TIMEOUT(engine->playRequested() && engine->positionMs() >= second + 80, 600);
        QTest::keyClick(&window, Qt::Key_Delete);
        QVERIFY(controls->bookmarks().isEmpty());
        QTest::mouseDClick(seek, Qt::LeftButton, Qt::NoModifier, point);
        QTest::mouseDClick(seek, Qt::LeftButton, Qt::NoModifier, point);
        QVERIFY(controls->bookmarks().isEmpty());
        QCOMPARE(edits.size(), 6);

        engine->pause();
        controls->setBookmarks({second + 80, 800});
        QTest::keyClick(&window, Qt::Key_Return);
        QCOMPARE(engine->positionMs(), 800);
        QTest::mouseClick(seek, Qt::LeftButton, Qt::NoModifier, onMain);
        controls->setBookmarks({400, 800, second + 80}); // Поздняя загрузка не переопределяет выбор.
        QTest::mouseClick(seek, Qt::LeftButton, Qt::NoModifier, QPoint(seek->width() / 4, 5));
        QTest::mouseClick(seek, Qt::LeftButton, Qt::NoModifier, point);
        engine->pause();
        QVERIFY(engine->positionMs() < 1400);
        QTest::keyClick(&window, Qt::Key_Enter);
        QCOMPARE(engine->positionMs(), second + 80);
    }

    void jogReturnToSlider() {
        VideoPlayerWindow window;
        window.resize(800, 450);
        QVERIFY(fixture("return-sound", "4", "4"));
        window.playFile(video("return-sound"));
        auto* engine = window.findChild<VideoPlayerEngine*>();
        auto* rate = window.findChild<QSlider*>("slowRate");
        auto* slow = window.findChild<QPushButton*>("slomo");
        QTRY_VERIFY_WITH_TIMEOUT(slow->isVisible() && !engine->currentFrame().isNull(), 1500);
        QTest::mouseClick(slow, Qt::LeftButton);
        engine->setSlowAudio(VideoAudioMode::Scratch);
        engine->seekMs(1800);
        engine->setSlowRate(.5f);
        QCOMPARE(rate->value(), 50);
        QTRY_VERIFY_WITH_TIMEOUT(engine->originalReady(1680), 1500);
        QSignalSpy changes(rate, &QSlider::valueChanged);
        engine->beginJog();
        engine->moveJog(1700.);
#ifdef TEST_NULL_AUDIO
        const auto before = nonzeroSamples.load();
#endif
        engine->endJog();
        QVERIFY(engine->speed() < 0);
        QTRY_VERIFY_WITH_TIMEOUT(engine->speed() > 0 && engine->speed() < .5f, 1300);
        QCOMPARE(rate->value(), 50);
        QTRY_COMPARE_WITH_TIMEOUT(engine->speed(), .5f, 1300);
        QCOMPARE(rate->value(), 50);
#ifdef TEST_NULL_AUDIO
        QVERIFY(nonzeroSamples.load() > before + 12000);
#endif
        engine->wheelJog(-1);
        QTRY_VERIFY_WITH_TIMEOUT(engine->speed() < 0, 400);
        QCOMPARE(rate->value(), 50);
        QTRY_VERIFY_WITH_TIMEOUT(engine->speed() > 0 && engine->speed() < .5f, 800);
        QTRY_COMPARE_WITH_TIMEOUT(engine->speed(), .5f, 1300);
        QCOMPARE(rate->value(), 50);
        QCOMPARE(changes.count(), 0);
    }

    void jogReturnReverseFast() {
        VideoPlayerEngine engine;
        engine.setMotion(VideoPlayerEngine::Slow);
        engine.open(video("long"));
        QTRY_VERIFY_WITH_TIMEOUT(!engine.currentFrame().isNull(), 1200);
        engine.seekMs(3700);
        engine.setSlowRate(-2.f);
        engine.beginJog();
        engine.endJog();
        QTRY_VERIFY_WITH_TIMEOUT(engine.speed() < -1 && engine.speed() > -2, 600);
        const auto pts = engine.originalPts();
        QTRY_VERIFY_WITH_TIMEOUT(engine.originalPts() >= 0 && engine.originalPts() < pts, 400);
        QTRY_COMPARE_WITH_TIMEOUT(engine.speed(), -2.f, 1500);
        const auto at = engine.positionMs();
        QTRY_VERIFY_WITH_TIMEOUT(engine.positionMs() < at - 80, 500);
        QCOMPARE(engine.sliderRate(), -2.f);
    }

    void jogMouse() {
        VideoPlayerWindow window;
        window.resize(800, 450);
        window.playFile(video("long"));
        auto* engine = window.findChild<VideoPlayerEngine*>();
        auto* rate = window.findChild<QSlider*>("slowRate");
        auto* button = window.findChild<QPushButton*>("slomo");
        QVERIFY(engine && button && rate);
        QTRY_VERIFY_WITH_TIMEOUT(button->isVisible() && !engine->currentFrame().isNull(), 1500);
        QTest::mouseClick(button, Qt::LeftButton);
        engine->setSlowRate(0);
        engine->seekMs(1800);
        QTRY_VERIFY_WITH_TIMEOUT(engine->originalReady(1800), 1500);
        const QPoint grab(200, 12), left(160, 12), right(240, 32);
        QTest::mousePress(rate, Qt::LeftButton, Qt::NoModifier, grab);
        QVERIFY(engine->jogHeld());
        QTest::mouseMove(rate, left, 20);
        QCOMPARE(engine->positionMs(), 2000);
        QVERIFY(engine->speed() > 1);
        QTest::mouseRelease(rate, Qt::LeftButton, Qt::NoModifier, left);
        const auto initial = engine->speed();
        QVERIFY(initial > 1);
        QTRY_VERIFY_WITH_TIMEOUT(engine->positionMs() > 2050 && engine->speed() < initial, 500);
        QTest::mousePress(rate, Qt::LeftButton, Qt::NoModifier, grab);
        const auto at = engine->presentationMs();
        QCOMPARE(engine->speed(), 0.f);
        QTest::qWait(100);
        QCOMPARE(engine->presentationMs(), at);
        // Пересекаем ползунок темпа, не теряя захват ленты.
        QTest::mouseMove(rate, right, 16);
        QVERIFY(qAbs(engine->presentationMs() - (at - 200.)) < .01);
        QVERIFY(engine->speed() < -1);
        QTest::mouseRelease(rate, Qt::LeftButton, Qt::NoModifier, right);
        QTRY_VERIFY_WITH_TIMEOUT(engine->presentationMs() < at - 240., 500);
        QTRY_COMPARE_WITH_TIMEOUT(engine->speed(), 0.f, 2200);
        const auto settled = engine->positionMs();
        QVERIFY(settled > 0);
        QTest::qWait(100);
        QCOMPARE(engine->positionMs(), settled);
        QCOMPARE(engine->state(), VideoPlayerEngine::Playing);
        rate->setValue(50);
        QTRY_VERIFY_WITH_TIMEOUT(engine->positionMs() > settled + 80, 600);
    }

    void transitionCadence() {
        if (!qEnvironmentVariableIsSet("VIBECHAT_TEST_TRANSITION")) QSKIP("Set VIBECHAT_TEST_TRANSITION=1 on a desktop");
        QVERIFY(fixture("large", "4"));
        QWidget host;
        host.setGeometry(40, 40, 1024, 720);
        host.show();
        QVERIFY(QTest::qWaitForWindowExposed(&host));
        VideoPlayerWindow window;
        // Как при восстановлении окна из чата, закрепляем координаты до show(), чтобы WM не перенёс окно в середине перехода.
        const QRect screen = window.screen()->availableGeometry();
        window.setGeometry(QRect(screen.center() - QPoint(576, 324), QSize(1152, 648)));
        const auto source = std::make_shared<VideoSource>();
        source->viewport = &host;
        source->bounds = [] { return QRect(100, 100, 320, 180); };
        source->poster = QImage(320, 180, QImage::Format_RGB32);
        // Пурпурный постер виден и до выдачи первого кадра аппаратным декодером.
        source->poster.fill(Qt::magenta);
        // Обычный event loop, без поллинга QTest::qWait между кадрами.
        auto run = [](int ms) {
            QEventLoop loop;
            QTimer::singleShot(ms, Qt::PreciseTimer, &loop, &QEventLoop::quit);
            loop.exec();
        };
        for (int pass = 0; pass < 2; ++pass) {
            window.playFile(video("large"), source);
            QTimer probe;
            const bool verify = qEnvironmentVariableIsSet("VIBECHAT_TEST_LAYER_PIXELS");
            bool visible = false;
            if (verify) {
                probe.setTimerType(Qt::PreciseTimer);
                connect(&probe, &QTimer::timeout, &window, [&] {
                    if (source->progress < .85 || source->progress >= 1.) return;
                    probe.stop();
                    auto* panel = window.controls();
                    const auto at = panel->parentWidget()->geometry().topLeft() + panel->pos();
                    const auto point = at + QPoint(0, panel->height() / 3) - window.screen()->geometry().topLeft();
                    QImage row;
#ifdef Q_OS_LINUX
                    // XWayland не выдаёт содержимое экрана через корневое окно X11. Читаем активную поверхность Qt.
                    auto* surface = panel->parentWidget();
                    const auto local = panel->pos() + QPoint(0, panel->height() / 3);
                    const auto strip = QRect(local, QSize(panel->width(), 2)).intersected(surface->rect());
                    if (auto* gl = surface->findChild<QWidget*>("videoGL")) surface = gl;
                    if (!strip.isEmpty()) row = surface->grab(strip).toImage();
#else
                    row = window.screen()->grabWindow(0, point.x(), point.y(), panel->width(), 2).toImage();
#endif
                    int colored = 0;
                    for (int x = 0; x < row.width(); ++x) {
                        const auto color = row.pixelColor(x, 0);
                        if (std::max(color.green(), color.red()) > 100 && color.saturation() > 100) ++colored;
                    }
                    DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "Test transition: progress=%.3f poster/video colored=%d/%d",
                               source->progress, colored, row.width());
                    visible = colored > row.width() / 4;
                    if (!visible && !row.isNull()) {
                        qWarning() << "Transition: active" << window.isActiveWindow() << "panel" << panel->geometry() << "at" << point
                                   << "center" << row.pixelColor(row.width()/2, 0);
                    }
                });
                probe.start(4);
            }
            run(800);
            if (verify) QVERIFY(visible);
            QCOMPARE(source->progress, 1.);
            QVERIFY(window.isVisible());
            if (pass) {
                const auto normal = window.geometry();
                const auto full = window.screen()->geometry();
                // При системном эффекте KWin панель сразу принимает конечный размер в обоих направлениях.
                QTimer sample;
                bool intermediate = false;
                connect(&sample, &QTimer::timeout, &window, [&] {
                    const int w = window.controls()->width();
                    if (w != normal.width() && w != full.width()) intermediate = true;
                });
                if (qEnvironmentVariableIsSet("VIBECHAT_TEST_KWIN_FULLSCREEN")) sample.start(10);
                QTest::keyClick(&window, Qt::Key_F);
                run(850);
                QVERIFY(window.isFullScreen());
                QVERIFY(!intermediate);
                QTest::keyClick(&window, Qt::Key_F);
                run(850);
                QVERIFY(!window.isFullScreen());
                QCOMPARE(window.geometry(), normal);
                QVERIFY(!intermediate);
                QTest::keyClick(&window, Qt::Key_F);
                run(850);
                QVERIFY(window.isFullScreen());
            }
            window.requestClose();
            run(650);
            QVERIFY(!window.isVisible());
            QVERIFY(!source->active);
        }
    }

    void jogDisplayCadence() {
        if (!qEnvironmentVariableIsSet("VIBECHAT_TEST_JOG")) QSKIP("Set VIBECHAT_TEST_JOG=1 for the display test");
        QVERIFY(fixture("large", "4"));
        struct Player : VideoPlayerWindow {
            VideoPlayerEngine* engine = findChild<VideoPlayerEngine*>();
            int paints = 0, originals = 0;
            QElapsedTimer interval;
            double longest = 0;
            qint64 last = -1;
            void painted() {
                if (!engine->jogHeld()) return;
                ++paints;
                if (engine->originalPts() == last) return;
                if (interval.isValid()) longest = std::max(longest, interval.nsecsElapsed() / 1e6);
                interval.start();
                last = engine->originalPts();
                ++originals;
            }
        } window;
        auto* engine = window.engine;
        window.setCacheLimitMb(500);
        window.resize(1152, 648);
        const bool full = qEnvironmentVariableIsSet("VIBECHAT_TEST_JOG_FULL");
        const bool chat = qEnvironmentVariableIsSet("VIBECHAT_TEST_JOG_CHAT");
        QWidget host;
        VideoOrigin source;
        if (chat) {
            host.setGeometry(40, 40, 1024, 720);
            host.show();
            source = std::make_shared<VideoSource>();
            source->viewport = &host;
            source->bounds = [] { return QRect(100, 100, 320, 180); };
            source->poster = QImage(320, 180, QImage::Format_RGB32);
            source->poster.fill(Qt::darkBlue);
        } else if (full) window.showFullScreen();
        window.playFile(video("large"), source);
        if (chat) {
            QTRY_COMPARE_WITH_TIMEOUT(source->progress, 1., 1500);
            QTRY_VERIFY_WITH_TIMEOUT(!window.findChild<QWidget*>("videoMotionLayer"), 1000);
            if (full) {
                QTest::keyClick(&window, Qt::Key_F);
                QTRY_VERIFY_WITH_TIMEOUT(window.isFullScreen() && !window.findChild<QWidget*>("videoMotionLayer")
                                         && !window.controls()->testAttribute(Qt::WA_TransparentForMouseEvents), 1500);
            }
        }
        auto* rate = window.findChild<QSlider*>("slowRate");
        auto* slow = window.findChild<QPushButton*>("slomo");
        QTRY_VERIFY_WITH_TIMEOUT(slow->isVisible() && !engine->currentFrame().isNull(), 1500);
#if defined(Q_OS_WIN) || defined(Q_OS_LINUX)
        if (qEnvironmentVariableIsSet("VIBECHAT_TEST_JOG_PLAY")) {
            auto& counters = *static_cast<PlaybackApplication*>(qApp);
            counters.player = &window;
            counters.controls = window.controls();
            counters.surface = window.findChild<QWidget*>("videoGL");
            if (!counters.surface) counters.surface = &window;
            counters.updates = counters.panelPaints = counters.videoPaints = 0;
            QSignalSpy frames(engine, &VideoPlayerEngine::framePresented);
            QElapsedTimer timer;
            const double cpu = cpuMs(false), gui = cpuMs(true);
            timer.start();
            QTest::qWait(1800);
            const double elapsed = timer.nsecsElapsed() / 1e6;
            counters.player = counters.controls = counters.surface = nullptr;
            DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "Test playback: %.1fms frames=%d updates=%d video=%d panel=%d CPU process=%.2f cores gui=%.2f cores",
                       elapsed, int(frames.count()), counters.updates, counters.videoPaints, counters.panelPaints,
                       (cpuMs(false) - cpu) / elapsed, (cpuMs(true) - gui) / elapsed);
            QVERIFY(frames.count() > 1);
        }
#endif
        QTest::mouseClick(slow, Qt::LeftButton);
        engine->setSlowRate(0);
        engine->seekMs(3600);
        QTRY_VERIFY_WITH_TIMEOUT(engine->originalPts() == 3600 && engine->originalReady(400), 3000);
        const QPoint grab(50, 12);
        QTest::mousePress(rate, Qt::LeftButton, Qt::NoModifier, grab);
        QVERIFY(engine->jogHeld());
        QEventLoop loop;
        QElapsedTimer clock;
        QTimer mouse;
        mouse.setTimerType(Qt::PreciseTimer);
        auto& profile = *static_cast<PlaybackApplication*>(qApp);
        profile.sync = profile.video = profile.panel = profile.updates = 0;
        profile.chatPaints = profile.shadePaints = profile.videoPaints = profile.panelPaints = 0;
        profile.chat = &host;
        profile.player = &window;
        profile.surface = window.findChild<QWidget*>("videoGL");
        if (!profile.surface) profile.surface = &window;
        profile.painted = [&window] { window.painted(); };
#ifdef QT_OPENGLWIDGETS_LIB
        // Отделяем рисование виджета от композиции и ожидания swap внутри UpdateRequest.
        QObject observer;
        qint64 inputAt = -1, readyAt = -1, composeAt = -1, inputToReady = 0, readyToCompose = 0, composeToSwap = 0;
        int swaps = 0, samples = 0, composed = 0;
        qint64 composeStart = 0, composeEnd = 0, updateOverlap = 0, swapOverlap = 0;
        QVector<qint64> waits;
        waits.reserve(2048);
        if (auto* gl = qobject_cast<QOpenGLWidget*>(profile.surface)) {
            connect(engine, &VideoPlayerEngine::framePresented, &observer, [&] {
                if (clock.isValid() && inputAt >= 0) {
                    const auto posted = engine->jogPostedNs();
                    if (posted) {
                        waits.append(engine->jogGuiWaitNs());
                        updateOverlap += qMax<qint64>(0, profile.updateEnd - qMax(profile.updateStart, posted));
                        swapOverlap += qMax<qint64>(0, composeEnd - qMax(composeStart, posted));
                    }
                    readyAt = clock.nsecsElapsed();
                    inputToReady += readyAt - inputAt;
                    ++samples;
                }
            });
            connect(gl, &QOpenGLWidget::aboutToCompose, &observer, [&] {
                if (!clock.isValid()) return;
                composeStart = profile.nowNs();
                composeAt = clock.nsecsElapsed();
                if (readyAt >= 0) {
                    readyToCompose += composeAt - std::exchange(readyAt, -1);
                    ++composed;
                }
            });
            connect(gl, &QOpenGLWidget::frameSwapped, &observer, [&] {
                if (composeAt < 0) return;
                composeEnd = profile.nowNs();
                composeToSwap += clock.nsecsElapsed() - std::exchange(composeAt, -1);
                ++swaps;
            });
        }
#endif
        profile.controls = window.findChild<VideoControls*>();
        window.last = engine->originalPts();
        int moves = 0;
        const int passes = qBound(1, qEnvironmentVariableIntValue("VIBECHAT_TEST_JOG_PASSES"), 101) | 1;
        qint64 input = 0;
        connect(&mouse, &QTimer::timeout, &loop, [&] {
            const int distance = qMin(640 * passes, int(clock.elapsed() * 2));
            const int x = 640 - qAbs(distance % 1280 - 640);
            const QPoint point = grab + QPoint(x, 0);
            QMouseEvent move(QEvent::MouseMove, point, rate->mapToGlobal(point), Qt::NoButton, Qt::LeftButton, Qt::NoModifier);
            const auto start = clock.nsecsElapsed();
#ifdef QT_OPENGLWIDGETS_LIB
            inputAt = start;
#endif
            QCoreApplication::sendEvent(rate, &move);
            input += clock.nsecsElapsed() - start;
            ++moves;
            if (distance == passes * 640) loop.quit();
        });
#if defined(Q_OS_WIN) || defined(Q_OS_LINUX)
        const double cpu = cpuMs(false), gui = cpuMs(true);
#endif
        clock.start();
        mouse.start(2);
        loop.exec();
        mouse.stop();
        profile.player = nullptr;
        profile.painted = {};
        const double elapsed = clock.nsecsElapsed() / 1e6;
#if defined(Q_OS_WIN) || defined(Q_OS_LINUX)
        const double used = cpuMs(false) - cpu;
        DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "Test jog profile: pid=%lld CPU process=%.2f cores gui=%.2f cores cpu_ms/original=%.3f",
                   (long long)QCoreApplication::applicationPid(), used / elapsed, (cpuMs(true) - gui) / elapsed, used / qMax(1, window.originals));
#endif
#ifdef QT_OPENGLWIDGETS_LIB
        if (!waits.isEmpty()) {
            std::sort(waits.begin(), waits.end());
            const double k = 1e-6 / waits.size();
            DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "Test jog delivery: samples=%d ms p50=%.3f p95=%.3f max=%.3f mean_overlap_update=%.3f including_swap=%.3f",
                       int(waits.size()), waits[waits.size() / 2] * 1e-6, waits[waits.size() * 95 / 100] * 1e-6, waits.last() * 1e-6,
                       updateOverlap * k, swapOverlap * k);
        }
        if (swaps && samples && composed) {
            DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "Test jog profile: GL samples=%d swaps=%d mean_ms last_input_to_RGB=%.3f RGB_to_compose=%.3f compose_swap=%.3f",
                       samples, swaps, inputToReady * 1e-6 / samples, readyToCompose * 1e-6 / composed, composeToSwap * 1e-6 / swaps);
        }
#endif
        const double scale = 1e-6 / qMax(1, profile.updates);
        DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "Test jog profile: %.1f fps updates=%d mean_ms sync=%.3f video=%.3f panel=%.3f other=%.3f mouse/event=%.3f",
                   1000 * window.originals / elapsed, profile.updates, profile.sync * scale, profile.video * scale, profile.panel * scale,
                   (profile.sync - profile.video - profile.panel) * scale, input * 1e-6 / qMax(1, moves));
        DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "Test jog drag: %dx%d %.1fHz elapsed=%lldms moves=%d paints=%d originals=%d maxGap=%.2fms cursor=%lldms",
                   window.width(), window.height(), window.screen()->refreshRate(), (long long)clock.elapsed(),
                   moves, window.paints, window.originals, window.longest,
                   (long long)engine->positionMs());
        DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "Test jog profile: paints chat=%d shade=%d video=%d panel=%d",
                   profile.chatPaints, profile.shadePaints, profile.videoPaints, profile.panelPaints);
        QCOMPARE(engine->positionMs(), 400);
        QVERIFY(window.originals > 1);
#ifdef Q_OS_WIN
        if (qEnvironmentVariableIsSet("VIBECHAT_TEST_DXGI")) {
            QVERIFY(engine->picture().nv12);
            QVERIFY(engine->picture().rgb.isNull());
            QVERIFY(!window.controls()->updatesEnabled() && profile.surface == &window);
        }
        if (full && QApplication::platformName() == "windows") {
            QTRY_COMPARE_WITH_TIMEOUT(engine->speed(), 0.f, 1000);
            QTRY_COMPARE_WITH_TIMEOUT(rate->value(), 0, 1000);
            // В полноэкранном GL на RX 480 grabWindow читает старый кадр. Проверяем буфер Qt и затем
            // вывод через композитор Windows, оставив два пикселя рабочего стола за границей окна.
            const bool gl = profile.surface != &window;
            if (gl) {
                QTest::qWait(100);
                const auto point = rate->mapTo(&window, QPoint(rate->width() / 2, rate->height() - 15));
                const auto image = profile.surface->grab().toImage();
                QVERIFY(!image.isNull());
                const auto pixel = image.pixelColor(point * image.devicePixelRatio());
                qInfo() << "Test jog profile: fullscreen GL thumb" << pixel;
                QVERIFY(pixel.lightness() > 225);
                window.resize(window.width() - 2, window.height() - 2);
            }
            QTest::qWait(150);
            // У testsrc2 на трети высоты идут насыщенные цветные полосы. События Paint могут идти даже при чёрном экране.
            const auto row = window.screen()->grabWindow(0, 0, window.height() / 3, window.width(), 2).toImage();
            QVERIFY(!row.isNull());
            int colored = 0;
            for (int x = 0; x < row.width(); ++x) {
                const auto color = row.pixelColor(x, 0);
                if (color.value() > 120 && color.saturation() > 100) ++colored;
            }
            qInfo() << "Test jog profile: testsrc2 visible pixels" << colored << "/" << row.width()
                    << "native panel" << bool(window.controls()->internalWinId());
            if (colored <= row.width() / 4) {
                qWarning() << "Jog: active" << window.isActiveWindow() << "geometry" << window.geometry()
                           << "center" << row.pixelColor(row.width()/2, 0);
            }
            QVERIFY(colored > row.width() / 4);
            QVERIFY(engine->jogHeld());
            const auto center = rate->mapToGlobal(QPoint(rate->width() / 2, rate->height() - 15));
            QCOMPARE(QApplication::widgetAt(center), rate);
            const auto local = center - window.screen()->geometry().topLeft();
            const auto thumb = window.screen()->grabWindow(0, local.x() - 3, local.y() - 3, 6, 6).toImage();
            QVERIFY(!thumb.isNull());
            const auto ink = thumb.pixelColor(thumb.width() / 2, thumb.height() / 2);
            qInfo() << "Test jog profile: rate thumb" << ink;
            QCOMPARE(rate->value(), 0);
            QVERIFY(ink.lightness() > 225);
            if (gl) {
                window.resize(window.screen()->size());
                window.showFullScreen();
            }
        }
#endif
        QTest::mouseRelease(rate, Qt::LeftButton, Qt::NoModifier, grab + QPoint(640, 0));
        engine->setSlowRate(0);
        QTest::qWait(100);
#ifdef Q_OS_LINUX
        if (full && profile.surface != &window) {
            QTRY_COMPARE_WITH_TIMEOUT(rate->value(), 0, 1000);
            QCOMPARE(profile.panelPaints, 0);
            const auto point = rate->mapTo(&window, QPoint(rate->width() / 2, rate->height() - 15));
            const auto image = profile.surface->grab().toImage();
            QVERIFY(!image.isNull());
            const auto pixel = image.pixelColor(point * image.devicePixelRatio());
            qInfo() << "Test jog profile: fullscreen GL thumb" << pixel;
            QVERIFY(pixel.lightness() > 225);
            QCOMPARE(window.childAt(point), rate);
        }
#endif
        for (const int h : {200, window.height()}) {
            profile.player = &window;
            profile.sync = profile.video = profile.panel = profile.updates = 0;
            profile.chatPaints = profile.shadePaints = profile.videoPaints = profile.panelPaints = 0;
            auto* target = window.controls()->updatesEnabled() ? profile.controls : profile.surface;
            for (int i = 0; i < 32; ++i) {
                target->update(0, window.height() - h, window.width(), h);
                QCoreApplication::sendPostedEvents(&window, QEvent::UpdateRequest);
            }
            profile.player = nullptr;
            QVERIFY(profile.updates >= 32);
            const double k = 1e-6 / profile.updates;
            DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "Test jog profile: paused h=%d paints chat=%d shade=%d video=%d panel=%d "
                       "mean_ms sync=%.3f video=%.3f panel=%.3f",
                       h, profile.chatPaints, profile.shadePaints, profile.videoPaints, profile.panelPaints,
                       profile.sync*k, profile.video*k, profile.panel*k);
        }
        profile.chat = profile.surface = profile.controls = nullptr;
        if (chat) {
            window.requestClose();
            QTRY_VERIFY_WITH_TIMEOUT(!window.isVisible() && !source->active, 1500);
        }
    }

    void jogCachedBurst() {
        VideoPlayerEngine engine;
        engine.setFrameSync(true);
        engine.setMotion(VideoPlayerEngine::Slow);
        engine.open(video("long"));
        QTRY_VERIFY_WITH_TIMEOUT(engine.originalReady(200), 1500);
        engine.pause();
        engine.seekMs(3960); // Прогреваем и правый край, который джог теперь может дочитать в фоне.
        QTRY_VERIFY_WITH_TIMEOUT(engine.originalReady(3960), 1500);
        engine.seekMs(3200);
        QTRY_VERIFY_WITH_TIMEOUT(engine.originalPts() == 3200 && engine.originalReady(400), 1500);
        engine.beginJog();
        QSignalSpy frames(&engine, &VideoPlayerEngine::framePresented);
#ifdef TEST_NULL_AUDIO
        const auto seeks = videoSeeks.load(), decoded = decodedOriginals.load();
#endif
        engine.moveJog(3120.);
        QTRY_COMPARE_WITH_TIMEOUT(engine.originalPts(), 3120, 1000);
        // Мышь быстрее экрана. На каждой развёртке показываем последнюю цель, без очереди промежуточных RGB.
        for (int tick = 1; tick <= 8; ++tick) {
            for (int move = 1; move <= 32; ++move) engine.moveJog(3120. - (tick - 1) * 160 - move * 5);
            const auto target = 3120 - tick * 160;
            QCOMPARE(engine.positionMs(), target);
            QTest::qWait(5);
            QCOMPARE(frames.count(), tick);
            engine.presentTick(1000. / 120.);
            QTRY_COMPARE_WITH_TIMEOUT(engine.originalPts(), target, 1000);
        }
        // Разворот отменяет ещё не отправленную позицию, отпускание выдаёт последнюю и без следующего тика.
        engine.moveJog(1600.);
        engine.moveJog(2000.);
        QTRY_COMPARE_WITH_TIMEOUT(engine.originalPts(), 2000, 1000);
        engine.moveJog(2160.);
        engine.endJog();
        QTRY_COMPARE_WITH_TIMEOUT(engine.originalPts(), 2160, 1000);
        QCOMPARE(frames.count(), 11);
#ifdef TEST_NULL_AUDIO
        QCOMPARE(videoSeeks.load(), seeks);
        QCOMPARE(decodedOriginals.load(), decoded);
#endif
    }

    void jogKeyInterval() {
        VideoPlayerEngine engine;
        engine.setFrameSync(true);
        engine.setMotion(VideoPlayerEngine::Slow);
        engine.open(video("keys"));
        QTRY_COMPARE_WITH_TIMEOUT(engine.cachedEndMs(), 240, 1500);
        engine.pause();
        engine.beginJog();
#ifdef TEST_NULL_AUDIO
        const auto seeks = videoSeeks.load();
#endif
        engine.moveJog(280); // Ровно один GOP после конца кеша.
        QTRY_COMPARE_WITH_TIMEOUT(engine.originalPts(), 280, 1000);
        QTRY_COMPARE_WITH_TIMEOUT(engine.cachedEndMs(), 2720, 1000); // 60 кадров впереди, очередь показа не растёт.
        QCOMPARE(engine.originalPts(), 280);
        QVERIFY(engine.originalReady(0));
#ifdef TEST_NULL_AUDIO
        QCOMPARE(videoSeeks.load(), seeks);
#endif
        engine.moveJog(3400); // Дальше нового окна и следующего ключа.
        QTRY_COMPARE_WITH_TIMEOUT(engine.originalPts(), 3400, 1000);
        QTRY_VERIFY_WITH_TIMEOUT(!engine.originalReady(0), 1000);
#ifdef TEST_NULL_AUDIO
        QCOMPARE(videoSeeks.load(), seeks + 1);
#endif
    }

    void jogReverseWindow() {
        QVERIFY(fixture("blocks-reverse", "12"));
        VideoPlayerEngine engine;
        engine.setFrameSync(true);
        engine.setMotion(VideoPlayerEngine::Slow);
        engine.open(video("blocks-reverse"));
        QTRY_VERIFY_WITH_TIMEOUT(engine.originalReady(200), 1000);
        engine.pause();
        engine.seekMs(6000);
        QTRY_COMPARE_WITH_TIMEOUT(engine.originalPts(), 6000, 1000);
        engine.beginJog();
        engine.moveJog(5960);
        QTRY_COMPARE_WITH_TIMEOUT(engine.originalPts(), 5960, 1000);
        // Два GOP по 30 кадров. За одним дополнительным кадром к третьему ключу не идём.
        QTRY_COMPARE_WITH_TIMEOUT(engine.cachedStartMs(), 3600, 1000);
        QTest::qWait(40);
        QCOMPARE(engine.cachedStartMs(), 3600);
        QCOMPARE(engine.cachedEndMs(), 6040);
        engine.moveJog(6000);
        QTRY_COMPARE_WITH_TIMEOUT(engine.cachedEndMs(), 8440, 1000);
        QCOMPARE(engine.cachedStartMs(), 4440);
        QCOMPARE(engine.originalPts(), 6000);
        QVERIFY(engine.originalReady(5960));
    }

#ifdef TEST_NULL_AUDIO
    void jogLongGop() {
        QVERIFY(fixture("gop", "14"));
        VideoPlayerEngine engine;
        engine.setFrameSync(true);
        engine.setMotion(VideoPlayerEngine::Slow);
        engine.open(video("gop"));
        QTRY_VERIFY_WITH_TIMEOUT(engine.originalReady(200), 1000);
        engine.pause();
        const auto reset = qScopeGuard([] { decodeDelayMs = 0; });
        decodeDelayMs = 4;
        engine.seekMs(8000);
        QTRY_COMPARE_WITH_TIMEOUT(engine.originalPts(), 8000, 1500);
        QCOMPARE(engine.cachedStartMs(), 6000);
        const auto seeks = videoSeeks.load();
        engine.beginJog();
        engine.moveJog(7960);
        QTRY_COMPARE_WITH_TIMEOUT(engine.originalPts(), 7960, 1000);
        QCOMPARE(videoSeeks.load(), seeks);
        // Для следующего стыка нужен проход по 150 кадрам. При ускорении начинаем его с запасом > ⅓ кеша.
        engine.moveJog(7480);
        engine.presentTick();
        QTRY_VERIFY_WITH_TIMEOUT(videoSeeks.load() > seeks, 500);
        QVERIFY(engine.originalPts() >= 7400);
        QCOMPARE(engine.cachedStartMs(), 6000);
        engine.stopJog();
        QTest::qWait(30);
        const auto stopped = decodedOriginals.load();
        QTest::qWait(100);
        QCOMPARE(decodedOriginals.load(), stopped);
        QCOMPARE(engine.cachedStartMs(), 6000);
        QVERIFY(engine.originalReady(8000));
    }

    void jogPrefetchBurst_data() {
        QTest::addColumn<int>("delay");
        QTest::newRow("normal") << 4;
        QTest::newRow("slow") << 8;
    }

    // Медленный проход, бросок на 30 кадров и возвраты внутри этого участка. Задержка до выдачи оригинала.
    void jogPrefetchBurst() {
        QFETCH(int, delay);
        QVERIFY(fixture("blocks-burst", "12"));
        VideoPlayerEngine engine;
        engine.setFrameSync(true);
        engine.setMotionEnabled(false);
        engine.setMotion(VideoPlayerEngine::Slow);
        engine.open(video("blocks-burst"));
        QTRY_VERIFY_WITH_TIMEOUT(engine.originalReady(200), 1000);
        engine.pause();
        engine.seekMs(4400);
        QTRY_COMPARE_WITH_TIMEOUT(engine.originalPts(), 4400, 1000);
        const auto reset = qScopeGuard([] { decodeDelayMs = 0; });
        decodeDelayMs = delay;
        const auto seeks = videoSeeks.load(), decoded = decodedOriginals.load();
        engine.beginJog();
        for (int i = 1; i <= 20; ++i) {
            engine.moveJog(4400 + i * 40);
            engine.presentTick();
            QTest::qWait(4 * delay);
        }
        const auto edge = engine.cachedEndMs();
        unsigned misses = 0;
        double longest = 0;
        for (int i = 0; i < 10; ++i) {
            const int target = i % 2 ? 5200 : 6400;
            if (!engine.originalReady(target)) ++misses;
            QElapsedTimer timer;
            timer.start();
            engine.moveJog(target);
            engine.presentTick();
            qint64 nextTick = 8;
            while (engine.originalPts() != target && timer.elapsed() < 1000) {
                QCoreApplication::processEvents();
                if (timer.elapsed() >= nextTick) { engine.presentTick(8); nextTick += 8; }
                QThread::msleep(1);
            }
            QCOMPARE(engine.originalPts(), target);
            longest = std::max(longest, timer.nsecsElapsed() / 1e6);
            QTest::qWait(15);
        }
        engine.stopJog();
        DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "Test jog prefetch: edge=%lldms misses=%u maxWait=%.2fms decoded=%u seeks=%u",
                   (long long)edge, misses, longest, decodedOriginals.load() - decoded, videoSeeks.load() - seeks);
        QCOMPARE(misses, 0u);
        QCOMPARE(videoSeeks.load(), seeks);
    }

    void forwardBackpressure() {
        VideoPlayerEngine engine;
        engine.setFrameSync(true);
        engine.setMotion(VideoPlayerEngine::Slow);
        engine.open(video("long"));
        QTRY_COMPARE_WITH_TIMEOUT(engine.cachedEndMs(), 240, 1500);
        engine.pause();
        const auto reset = qScopeGuard([] { decodeDelayMs = 0; });
        decodeDelayMs = 18;
        const auto seeks = videoSeeks.load();
        engine.beginJog();
        for (int i = 1; i <= 30; ++i) {
            engine.moveJog(240 + i * 40.);
            QTest::qWait(2);
            QVERIFY(engine.positionMs() <= engine.originalPts() + 40);
        }
        QVERIFY(engine.positionMs() < 1440);
        QTRY_COMPARE_WITH_TIMEOUT(engine.positionMs(), 1440, 1500);
        QCOMPARE(engine.originalPts(), 1440);
        engine.moveJog(2600);
        QTest::qWait(60);
        const auto at = engine.positionMs();
        engine.moveJog(at - 120);
        QTRY_COMPARE_WITH_TIMEOUT(engine.originalPts(), at - 120, 1000);
        engine.moveJog(3200);
        engine.endJog();
        engine.stopJog();
        QTest::qWait(120);
        QCOMPARE(engine.positionMs(), at - 120);
        QVERIFY(engine.originalReady(0));
        QCOMPARE(videoSeeks.load(), seeks);
    }

    void slowDecoderReverse() {
        QVERIFY(fixture("blocks-slow", "5"));
        VideoPlayerEngine engine;
        engine.setMotionEnabled(false);
        engine.setMotion(VideoPlayerEngine::Slow);
        engine.open(video("blocks-slow"));
        QTRY_VERIFY_WITH_TIMEOUT(engine.originalReady(200), 1000);
        engine.pause();
        engine.seekMs(2000);
        QTRY_COMPARE_WITH_TIMEOUT(engine.originalPts(), 2000, 1000);
        const auto reset = qScopeGuard([] { decodeDelayMs = 0; });
        decodeDelayMs = 35; // 30 кадров предыдущего GOP требуют больше секунды, при −2× запас кончился бы за 400 мс.
        engine.setSlowRate(-2);
        engine.play();
        QTest::qWait(600);
        DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "Test reverse: after 600ms position=%lldms edge=%lldms",
                   (long long)engine.positionMs(), (long long)engine.cachedStartMs());
        QVERIFY(engine.positionMs() > 1200 && engine.positionMs() < 1900);
        QCOMPARE(engine.sliderRate(), -2.f);
        QTRY_VERIFY_WITH_TIMEOUT(engine.positionMs() < 1100, 2200);
        QVERIFY(engine.originalReady(2000));
    }

    void slowDecoderReverseDrag() {
        QVERIFY(fixture("blocks-hand", "5"));
        VideoPlayerEngine engine;
        engine.setMotionEnabled(false);
        engine.setMotion(VideoPlayerEngine::Slow);
        engine.open(video("blocks-hand"));
        QTRY_VERIFY_WITH_TIMEOUT(engine.originalReady(200), 1000);
        engine.pause();
        engine.seekMs(2000);
        QTRY_COMPARE_WITH_TIMEOUT(engine.originalPts(), 2000, 1000);
        const auto reset = qScopeGuard([] { decodeDelayMs = 0; });
        decodeDelayMs = 35;
        engine.beginJog();
        engine.moveJog(1960);
        QTRY_COMPARE_WITH_TIMEOUT(engine.originalPts(), 1960, 1000);
        QTest::qWait(150);
        engine.moveJog(1260);
        QCOMPARE(engine.jogInputMs(-1), 1260.);
        QVERIFY(engine.presentationMs() > 1500);
        const auto at = engine.presentationMs();
        QCOMPARE(engine.jogInputMs(1), at);
        engine.moveJog(at + 40);
        engine.endJog();
        engine.stopJog();
        QTest::qWait(100);
        QCOMPARE(engine.presentationMs(), at + 40);
        QVERIFY(engine.originalReady(2000));
    }

    void videoCompressor() {
        VideoCompressor compressor;
        std::array<float, 960> stereo;
        auto render = [&](double speed, float level, int blocks) {
            for (int i = 0; i < blocks; ++i) {
                for (int j = 0; j < 960; j += 2) {
                    stereo[j] = level;
                    stereo[j + 1] = -level / 2;
                }
                compressor.process(stereo.data(), 480, 48000, 2, speed);
            }
        };
        render(1., .01f, 20);
        QCOMPARE(stereo[0], .01f);
        QCOMPARE(compressor.processed, 0u);
        compressor.configure(50);
        render(.099, .001f, 100);
        render(-.099, .001f, 100);
        QCOMPARE(compressor.gainDb(), 0.f);
        render(.1, .001f, 100);
        QVERIFY(std::abs(compressor.gainDb() - 6.0206f) < .001f);
        render(-.1, .001f, 100);
        QVERIFY(std::abs(stereo[958] - .004f) < .00001f);
        QCOMPARE(stereo[959], -stereo[958] / 2);
        const auto before = compressor.gainDb();
        render(0., .001f, 100);
        QCOMPARE(compressor.gainDb(), before);
        render(0., 1.f, 50);
        QVERIFY(std::abs(compressor.gainDb() - (before - 10.f)) < .001f);
        QVERIFY(stereo[958] <= 1.f);
        QVERIFY(compressor.limited > 0);
        render(-.01, 1.f, 50);
        QVERIFY(compressor.gainDb() < 0.f);
        // Сначала ещё 200 мс действует предыдущий пик. Для подъёма от −5,6 до +10 дБ нужно ещё 2,6 с.
        for (int db : {10, 20, 30, 40, 50}) {
            compressor.configure(db);
            render(-1., .0001f, 300);
            DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "Test video compressor: max=%ddB gain=%.3fdB", db, compressor.gainDb());
            QVERIFY(std::abs(compressor.gainDb() - db) < .001f);
        }
        compressor.configure(10);
        QCOMPARE(compressor.gainDb(), 10.f);
        compressor.configure(0);
        render(1., .002f, 5);
        QCOMPARE(stereo[958], .002f);
    }

    void videoCompressorOutput() {
        QVERIFY(fixture("compression", "6", "6"));
        VideoPlayerEngine engine;
        engine.setMix(.1f, 1.f);
        engine.open(video("compression"));
        QTRY_VERIFY_WITH_TIMEOUT(engine.positionMs() > 200, 1500);
        auto average = [] {
            const auto start = toneMagnitude.load(), samples = nonzeroSamples.load();
            QTest::qWait(150);
            return (toneMagnitude.load() - start) / double(std::max<uint64_t>(1, nonzeroSamples.load() - samples));
        };
        const auto normal = average();
        QVERIFY(normal > 0);
        QVERIFY(engine.setCompressorDb(20));
        QTest::qWait(800);
        QVERIFY(average() > 1.5 * normal);
        engine.seekMs(1500);
        QTest::qWait(150);
        QVERIFY(average() > 1.5 * normal);
        engine.setMix(0.f, 1.f);
        QTest::qWait(100);
        QCOMPARE(average(), 0.);
        QVERIFY(engine.setCompressorDb(0));
        engine.setMix(.1f, 1.f);
        QTest::qWait(100);
        QVERIFY(std::abs(average() / normal - 1.) < .1);
    }

    void progressivePcm() {
        QVERIFY(fixture("progress", "8", "8"));
        audioPackets = 0;
        audioDelayMs = 3;
        const auto reset = qScopeGuard([] { audioDelayMs = 0; });
        VideoPlayerEngine engine;
        const auto samples = nonzeroSamples.load();
        engine.open(video("progress"));
        QTRY_VERIFY_WITH_TIMEOUT(engine.originalReady(80) && nonzeroSamples.load() > samples + 1500, 1000);
        DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "Test progressive PCM: already playing at packet %u", audioPackets.load());
        QVERIFY(audioPackets.load() < 200);
        engine.open(video("short"));
        QTRY_COMPARE_WITH_TIMEOUT(engine.state(), VideoPlayerEngine::Finished, 1500);
        QVERIFY(!engine.hasAudio());
    }

    void pcmSupersededSeek() {
        QVERIFY(fixture("supersede", "1", "390"));
        std::atomic<std::shared_ptr<VideoPcm>> ready;
        audioDelayMs = 3;
        const auto reset = qScopeGuard([] { audioDelayMs = 0; });
        std::jthread decoder([&, path = video("supersede")](std::stop_token stop) {
            decodeVideoPcm(stop, path, [&](auto pcm) { ready.store(std::move(pcm)); });
        });
        QTRY_VERIFY_WITH_TIMEOUT(ready.load(), 2000);
        auto pcm = ready.load();
        QVERIFY(!pcm->whole);
        const int rate = pcm->rate;
        pcm->select(75 * rate, 1);
        QTRY_VERIFY_WITH_TIMEOUT(pcm->filling.load() == 1 && pcm->windows[1].count.load() > 0, 500);
        pcm->select(80 * rate, 1); // То же окно. Декодирование продолжается.
        QCOMPARE(pcm->windows[1].target.load(), 71LL * rate);
        pcm->select(150 * rate, -1);
        QCOMPARE(pcm->windows[1].target.load(), 134LL * rate);
        audioDelayMs = 0;
        QTRY_COMPARE_WITH_TIMEOUT(pcm->filling.load(), -1, 1500);
        const auto& w = pcm->select(150 * rate, -1);
        QVERIFY(w.start <= 150 * rate && w.end() > 150 * rate);
        QCOMPARE(pcm->frames.load(), VideoPcm::UnknownLength);
        // Возврат в незавершённое первое окно не должен оставлять дыру до конца его ёмкости.
        pcm->select(12 * rate, 1);
        QTRY_COMPARE_WITH_TIMEOUT(pcm->filling.load(), -1, 1500);
        const auto& back = pcm->select(12 * rate, 1);
        QVERIFY(back.start <= 12 * rate && back.end() > 12 * rate);
    }

    void pcmOverlap() {
        QVERIFY(fixture("overlap", "80", "396"));
        std::atomic<std::shared_ptr<VideoPcm>> ready;
        std::jthread decoder([&, path = video("overlap")](std::stop_token stop) {
            decodeVideoPcm(stop, path, [&](auto pcm) { ready.store(std::move(pcm)); });
        });
        QTRY_VERIFY_WITH_TIMEOUT(ready.load(), 2000);
        auto pcm = ready.load();
        QVERIFY(!pcm->whole);
        QCOMPARE(pcm->rate, 44100);
        QTRY_COMPARE_WITH_TIMEOUT(pcm->filling.load(), -1, 1500);
        const auto* previous = &pcm->windows[0];
        for (const int step : {1, 1, 1, -1, -1, -1}) {
            const auto rate = pcm->rate;
            const auto base = previous->start;
            pcm->select(base + (step > 0 ? 15 : 5) * rate, step);
            QTRY_COMPARE_WITH_TIMEOUT(pcm->filling.load(), -1, 1500);
            const auto& next = pcm->select(base + (step > 0 ? 19 : 1) * rate, step);
            QVERIFY(&next != previous);
            const auto begin = std::max(base, next.start);
            const auto end = std::min(previous->end(), next.end());
            QVERIFY(end - begin > 3 * rate);
            DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "Test PCM: compare windows %lld -> %lld overlap=%lld frames",
                       (long long)base, (long long)next.start, (long long)(end - begin));
            QVERIFY(std::equal(previous->pcm.data() + (begin - base), previous->pcm.data() + (end - base),
                               next.pcm.data() + (begin - next.start)));
            previous = &next;
        }
    }

    void longPcmPlayback_data() {
        QTest::addColumn<QString>("name");
        QTest::newRow("mono") << "pcm-windows";
        QTest::newRow("stereo") << "windows-aac";
    }

    void longPcmPlayback() {
        QFETCH(QString, name);
        QVERIFY(fixture(qPrintable(name), "45", name == "windows-aac" ? "185" : "360"));
        VideoPlayerEngine engine;
        engine.setMotionEnabled(false);
        engine.setMotion(VideoPlayerEngine::Slow);
        engine.open(video(qPrintable(name)));
        QTRY_VERIFY_WITH_TIMEOUT(engine.positionMs() >= 80, 1500);
        engine.seekMs(17100);
        engine.setSlowRate(2);
        QTRY_VERIFY_WITH_TIMEOUT(engine.positionMs() >= 17400, 1200);
        auto silence = silentBlocks.load();
        const auto jumps = toneJumps.load();
        QTRY_VERIFY_WITH_TIMEOUT(engine.positionMs() >= 18700, 1400);
        QCOMPARE(silentBlocks.load(), silence);
        DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "Test PCM: forward window jumps=%u", toneJumps.load() - jumps);
        QCOMPARE(toneJumps.load(), jumps);
        engine.setSlowAudio(VideoAudioMode::Scratch);
        engine.setSlowRate(-2);
        QTest::qWait(100);
        silence = silentBlocks.load();
        QTRY_VERIFY_WITH_TIMEOUT(engine.positionMs() <= 16900, 1800);
        QCOMPARE(silentBlocks.load(), silence);
        engine.seekMs(39500);
        QTRY_VERIFY_WITH_TIMEOUT(engine.positionMs() < 39100, 1300);
        const auto audible = nonzeroSamples.load();
        QTRY_VERIFY_WITH_TIMEOUT(nonzeroSamples.load() > audible + 12000, 1000);
        QVERIFY(engine.hasAudio());
    }

    void rapidTurns() {
        QVERIFY(fixture("turns", "9", "9", 60));
        VideoPlayerEngine engine;
        engine.setMotionEnabled(false);
        engine.setMotion(VideoPlayerEngine::Slow);
        engine.open(video("turns"));
        QTRY_VERIFY_WITH_TIMEOUT(engine.positionMs() >= 350, 1500);
        engine.setSlowRate(3);
        QTRY_VERIFY_WITH_TIMEOUT(engine.positionMs() >= 1900, 1300);
        const auto silence = silentBlocks.load();
        for (int i = 0; i < 10; ++i) {
            engine.setSlowRate(-2);
            QTest::qWait(70);
            engine.setSlowRate(2);
            QTest::qWait(70);
        }
        DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "Test rapid turns: 20 changes silentBlocks=%u", silentBlocks.load() - silence);
        QCOMPARE(silentBlocks.load(), silence);
        QVERIFY(engine.positionMs() > 900 && engine.positionMs() < 3200);
    }

    void transientVideoGap() {
        QVERIFY(fixture("gap", "6", "6", 60));
        VideoPlayerEngine engine;
        engine.setMotionEnabled(false);
        engine.open(video("gap"));
        QTRY_VERIFY_WITH_TIMEOUT(engine.positionMs() >= 150 && engine.hasAudio(), 1500);
        engine.setMix(1, 3);
        QTest::qWait(300);
        const auto before = silentBlocks.load();
        const auto samples = nonzeroSamples.load();
        const auto reset = qScopeGuard([] { decodeOnceMs = 0; });
        decodeOnceMs = 85;
        QTest::qWait(350);
        QCOMPARE(decodeOnceMs.load(), 0u);
        const auto silent = silentBlocks.load() - before;
        const auto audible = nonzeroSamples.load() - samples;
        DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "Test audio gap: 60fps 3x delay=85ms silentBlocks=%u samples=%llu", silent, (unsigned long long)audible);
        QVERIFY(audible > 24000);
        QCOMPARE(silent, 0u);
    }

    void slowDecoderPlayback() {
        QVERIFY(fixture("limited-audio", "4", "4"));
        VideoPlayerEngine engine;
        engine.setMotionEnabled(false);
        engine.open(video("limited-audio"));
        QTRY_VERIFY_WITH_TIMEOUT(engine.hasAudio() && engine.originalReady(200), 1500);
        const auto reset = qScopeGuard([] { decodeDelayMs = 0; });
        decodeDelayMs = 45;
        engine.setMix(1, 3);
        const auto start = engine.positionMs();
        for (int i = 0; i < 30; ++i) {
            QTest::qWait(20);
            QVERIFY(engine.positionMs() <= engine.cachedEndMs() + 40);
        }
        const auto limited = engine.positionMs();
        QVERIFY(limited > start + 300 && limited < start + 1250);
        decodeDelayMs = 0;
        QTRY_VERIFY_WITH_TIMEOUT(engine.positionMs() > limited + 1400, 1000);
        QCOMPARE(engine.speed(), 3.f);
        QTRY_COMPARE_WITH_TIMEOUT(engine.state(), VideoPlayerEngine::Finished, 2000);
    }

    void slowDecoderWheel() {
        VideoPlayerEngine engine;
        engine.open(video("long"));
        QTRY_VERIFY_WITH_TIMEOUT(engine.originalReady(200), 1000);
        engine.pause();
        const auto reset = qScopeGuard([] { decodeDelayMs = 0; });
        decodeDelayMs = 24;
        const auto seeks = videoSeeks.load();
        const auto goal = engine.positionMs() + 1200;
        engine.wheelTimeline(4);
        QTest::qWait(180);
        QVERIFY(engine.positionMs() < goal);
        QTRY_COMPARE_WITH_TIMEOUT(engine.positionMs(), goal, 2000);
        QTRY_VERIFY_WITH_TIMEOUT(!engine.needsTick(), 1000);
        QCOMPARE(videoSeeks.load(), seeks);
        QVERIFY(engine.originalReady(0));
    }
#endif

    void jogLatestWithinGop() {
        VideoPlayerEngine engine;
        engine.setFrameSync(true);
        engine.open(video("long"));
        QTRY_VERIFY_WITH_TIMEOUT(engine.originalReady(200), 1500);
        engine.pause();
        engine.setMotion(VideoPlayerEngine::Slow);
        engine.beginJog();
        QSignalSpy frames(&engine, &VideoPlayerEngine::framePresented);
#ifdef TEST_NULL_AUDIO
        const auto seeks = videoSeeks.load();
#endif
        engine.moveJog(2400.);
        // Оставляем старый RGB в очереди Qt, пока мышь развернулась и выбрала новую цель.
        QTest::qSleep(50);
        engine.moveJog(400.);
        QTRY_COMPARE_WITH_TIMEOUT(frames.count(), 1, 1500);
        const auto exact = engine.currentFrame();
        QCOMPARE(engine.positionMs(), 400);
#ifdef TEST_NULL_AUDIO
        QCOMPARE(videoSeeks.load(), seeks);
#endif
        engine.endJog();
        engine.seekMs(400);
        QTRY_COMPARE_WITH_TIMEOUT(frames.count(), 2, 1500);
        QCOMPARE(engine.currentFrame(), exact);
    }

    void jogPausedAndBoundaries() {
        VideoPlayerEngine engine;
        engine.setFrameSync(true);
        engine.open(video("long"));
        QTRY_VERIFY_WITH_TIMEOUT(engine.originalReady(200), 1500);
        engine.pause();
        engine.setMotion(VideoPlayerEngine::Slow);
        engine.seekMs(1560);
        QTRY_VERIFY_WITH_TIMEOUT(engine.originalReady(1560), 1500);
        const auto expected = engine.currentFrame();
        engine.seekMs(800);
        QSignalSpy frames(&engine, &VideoPlayerEngine::framePresented);
        QTRY_COMPARE_WITH_TIMEOUT(frames.count(), 1, 1000);
        frames.clear();
        engine.beginJog();
        engine.moveJog(1560.);
        QVERIFY(engine.speed() > 1);
        QTRY_COMPARE_WITH_TIMEOUT(frames.count(), 1, 1000);
        QCOMPARE(engine.currentFrame(), expected);
        QTest::qWait(110);
        engine.endJog();
        QCOMPARE(engine.speed(), 0.f);
        QCOMPARE(engine.positionMs(), 1560);
        QCOMPARE(engine.state(), VideoPlayerEngine::Paused);
        engine.beginJog();
        engine.moveJog(5000.);
        QTRY_COMPARE_WITH_TIMEOUT(engine.positionMs(), 4000, 1500);
        QCOMPARE(engine.speed(), 0.f);
        engine.moveJog(-100.);
        engine.endJog();
        QCOMPARE(engine.positionMs(), 0);
        QCOMPARE(engine.speed(), 0.f);
        QTRY_VERIFY_WITH_TIMEOUT(engine.originalReady(0), 1000);
        engine.stepFrame(1);
        QTRY_COMPARE_WITH_TIMEOUT(engine.positionMs(), 40, 1000);
        engine.beginJog();
        engine.moveJog(600.);
        engine.endJog();
        engine.seekMs(2400);
        engine.presentTick();
        QCOMPARE(engine.speed(), 0.f);
        QCOMPARE(engine.positionMs(), 2400);
    }

    void playbackForecast() {
        VideoPlaybackClock clock{VideoPlaybackClock::Linear, 1000., 3.};
        QCOMPARE(clock.ahead(110.), 330.);
        clock.kind = VideoPlaybackClock::Return;
        clock.coast = {-2.f, 1.f};
        clock.elapsed = 300.;
        clock.scale = .5;
        // За 110 мс точка ещё левее начальной, но уже движется вправо.
        QVERIFY(clock.at(110.).ms < clock.position);
        QVERIFY(clock.ahead(110.) > 0);
        QCOMPARE(clock.at(110.).speed, .5 * clock.coast.speed(410.));
        clock.kind = VideoPlaybackClock::Wheel;
        clock.elapsed = 0;
        clock.wheel.planTimeline(1000., 700.);
        QCOMPARE(clock.at(120.).ms, 880.);
        QCOMPARE(clock.at(120.).speed, -1.);
        QCOMPARE(clock.at(300.).speed, 0.);
        clock.kind = VideoPlaybackClock::Ramp;
        clock.ramp = {1000., 0., true};
        QCOMPARE(clock.at(310.).ms, 1480.);
        QCOMPARE(clock.at(310.).speed, 3.);
        clock.ramp = {1000., 1., false, 1440.};
        QCOMPARE(clock.at(310.).ms, 1440.);
        QCOMPARE(clock.at(310.).speed, 0.);
    }

    void scratchReturn() {
        const VideoTempoReturn curve{-2.f, 1.f};
        QCOMPARE(curve.speed(0), -2.);
        QVERIFY(std::abs(curve.speed(380)) < 1e-12);
        QCOMPARE(curve.speed(540), 1. - 30. / 190.);
        QCOMPARE(curve.speed(600), 1.);
        QCOMPARE(curve.speed(750), 1.);
        // 540 мс линейного разгона и 60 мс параболического завершения.
        const double expected = 540 * (-2 + curve.speed(540)) / 2 + 60 * (1 - 10. / 190.) + 100;
        QVERIFY(std::abs(curve.distance(0, 700) - expected) < 1e-10);
        for (unsigned rate : {8000u, 22050u, 44100u, 48000u, 192000u}) {
            float steps[257];
            double elapsed = 0, frames = 0, error = 0;
            for (unsigned i = 0; i < rate * 7 / 10;) {
                const auto n = std::min(257u, rate * 7 / 10 - i);
                elapsed = curve.steps(steps, n, rate, elapsed, 1.f);
                for (unsigned j = 0; j < n; ++j) {
                    frames += steps[j];
                    const double exact = curve.distance(0, ++i * 1000. / rate) * rate / 1000.;
                    error = std::max(error, std::abs(frames - exact));
                }
            }
            DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "Test Scratch return: rate=%u maximum position error=%.8f frames", rate, error);
            QVERIFY(error < .001);
        }
    }

    void scratchAndStretch() {
        constexpr int rate = 48000;
        std::vector<int16_t> pcm(4 * rate);
        for (int i = 0; i < 2 * rate; ++i) {
            const double phase = i * 6.28318530718 * 440. / rate;
            pcm[2 * i] = int16_t(8000 * std::sin(phase));
            pcm[2 * i + 1] = int16_t(8000 * std::cos(phase));
        }
        VideoScrubAudio audio(pcm.data(), 2 * rate, rate, 2);
        std::vector<float> out(rate);
        for (float speed : {.5f, -.5f, 0.f}) {
            audio.reset(VideoAudioMode::Scratch);
            audio.setSpeed(speed);
            // Тики GUI приходят независимо от 10-мс блоков микшера (экран 144 Гц).
            for (int i = 0; i < rate / 2; i += 480) {
                const int tick = i * 144 / rate;
                audio.moveTo(rate + int(tick * rate / 144. * speed));
                audio.render(out.data() + 2 * i, 480);
            }
            double maxError = 0;
            int cycles = 0;
            double direction = 0;
            for (int i = 2; i < rate; i += 2) {
                cycles += out[i - 2] <= 0 && out[i] > 0;
                const double cross = out[i] * out[i - 1] - out[i - 2] * out[i + 1];
                direction += cross;
                if (i >= 960) {
                    const double dot = out[i] * out[i - 2] + out[i + 1] * out[i - 1];
                    const double step = std::atan2(cross, dot) * rate / (6.28318530718 * 440.);
                    maxError = std::max(maxError, std::abs(step - speed));
                }
            }
            DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "Test scratch: speed=%.2fx frequency=%dHz max step error=%.5fx", speed, cycles * 2, maxError);
            QVERIFY(maxError < .005);
            if (!speed) QVERIFY(std::all_of(out.begin(), out.end(), [](float v) { return !v; }));
            else {
                QVERIFY(std::abs(cycles - 110) <= 1);
                QVERIFY(direction * speed > 1);
            }
        }
        audio.reset(VideoAudioMode::Stretch);
        audio.render(out.data(), rate / 2);
        double energy = 0, change = 0;
        int cycles = 0;
        for (int i = 8192; i < rate; i += 2) {
            energy += out[i] * out[i];
            change += std::abs(out[i] - out[i - 4096]);
            cycles += out[i - 2] <= 0 && out[i] > 0;
        }
        const auto hz = cycles * 2. * rate / (rate - 8192);
        DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "Test stretch: hold frequency=%.2fHz energy=%.3f change=%.3f", hz, energy, change);
        QVERIFY(energy > 150 && energy < 1400);
        QVERIFY(std::abs(hz - 440.) < 20);
        QVERIFY(change > 500);
        audio.moveTo(2 * rate);
        audio.render(nullptr, 8192);
        audio.render(out.data(), rate / 2);
        QVERIFY(std::all_of(out.begin(), out.end(), [](float v) { return !v; }));
    }

    void scrubWindowRebind() {
        // Переключаем окно в середине склейки и обратно. Сравниваем каждый отсчёт с цельной дорожкой.
        constexpr int rate = 48000, shift = rate / 2, block = rate / 100;
        std::vector<int16_t> pcm(2 * rate);
        for (int i = 0; i < 2 * rate; ++i) pcm[i] = int16_t(12500 * std::sin(i * .037) + 3600 * std::cos(i * .0031));
        for (auto mode : {VideoAudioMode::Repeat, VideoAudioMode::Scratch, VideoAudioMode::Stretch}) {
            VideoScrubAudio full(pcm.data(), pcm.size(), rate, 1);
            VideoScrubAudio window(pcm.data(), rate, rate, 1);
            full.reset(mode);
            window.reset(mode);
            std::vector<float> expected(block), actual(block);
            int base = 0;
            for (int i = 0; i < 40; ++i) {
                const int next = i >= 11 && i < 28 ? shift : 0;
                if (next != base) {
                    window.rebind(pcm.data() + next, next - base);
                    window.setReadableFrames(rate);
                    base = next;
                }
                const int cursor = 3 * rate / 4 + std::min(i, 40 - i) * block / 2;
                const float speed = i < 20 ? .5f : -.5f;
                full.setSpeed(speed);
                window.setSpeed(speed);
                full.moveTo(cursor);
                window.moveTo(cursor - base);
                full.render(expected.data(), block);
                window.render(actual.data(), block);
                QVERIFY(actual == expected);
            }
            DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "Test PCM window: mode=%d matched %d samples across two switches", int(mode), 40 * block);
        }
    }

    void scrubHoldWindow() {
        constexpr int rate = 48000, center = rate / 2, cycle = rate * 120 / 1000;
        std::vector<int16_t> pcm(rate);
        pcm[center] = 16384;
        // Соседние звуки в 50 мс от курсора попадали в старое окно 150 мс.
        pcm[center - rate / 20] = pcm[center + rate / 20] = -16384;
        VideoScrubAudio audio(pcm.data(), rate, rate, 1);
        audio.moveTo(center);
        audio.setSpeed(0.f);
        std::vector<float> out(2 * cycle);
        audio.render(out.data(), out.size());
        QCOMPARE(*std::min_element(out.begin(), out.end()), 0.f);
        QCOMPARE(*std::max_element(out.begin(), out.end()), .5f);
        QVERIFY(std::equal(out.begin(), out.begin() + cycle, out.begin() + cycle));
    }

    void scrubStereo() {
        // Каналы образуют квадратурную пару. Знак определителя показывает, куда читаются сэмплы.
        constexpr int rate = 44100;
        constexpr int length = 6 * rate;
        std::vector<int16_t> pcm(2 * length);
        for (int i = 0; i < length; ++i) {
            const double phase = i * 6.28318530718 * 440. / rate;
            pcm[2 * i] = int16_t(16000 * std::sin(phase));
            pcm[2 * i + 1] = int16_t(16000 * std::cos(phase));
        }
        VideoScrubAudio audio(pcm.data(), length, rate, 2);
        std::vector<float> out(2 * rate);
        for (float speed : {0.f, .12f, -.25f, -1.f, 4.f, -4.f}) {
            audio.setSpeed(speed);
            for (int i = 0; i < rate; i += 479) {
                audio.moveTo((speed < 0 ? length - rate : rate) + int(i * speed));
                audio.render(out.data() + 2 * i, std::min(479, rate - i));
            }
            int cycles = 0;
            for (int i = rate / 10 * 2; i < rate * 2; i += 2) {
                QVERIFY(out[i] * out[i - 1] - out[i + 1] * out[i - 2] > 0);
                QVERIFY(std::abs(out[i] - out[i - 2]) < .04f);
                if (out[i - 2] <= 0 && out[i] > 0) ++cycles;
            }
            DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "Test scrub: speed=%.2fx stereo forward pitch=%.2fHz", speed, cycles / .9);
            QVERIFY(std::abs(cycles / .9 - 440.) < 3.);
        }
        audio.moveTo(length);
        audio.render(nullptr, rate / 10);
        audio.render(out.data(), 512);
        for (int i = 0; i < 1024; ++i) QCOMPARE(out[i], 0.f);
    }

#ifdef TEST_NULL_AUDIO
    void playBookmarkFade() {
        QVERIFY(fixture("fade", "5", "5"));
        VideoPlayerEngine engine;
        engine.setSlowAudio(VideoAudioMode::Repeat);
        engine.open(video("fade"));
        QTRY_VERIFY_WITH_TIMEOUT(engine.positionMs() > 150 && engine.hasAudio(), 1500);
        const auto level = [] {
            const auto before = toneMagnitude.load();
            QTest::qWait(80);
            return double(toneMagnitude.load() - before);
        };
        const double full = level();
        QVERIFY(full > 0);
        const auto check = [&](bool play) {
            const auto a = level() / full;
            const auto b = level() / full;
            const auto c = level() / full;
            DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "Test PCM fade play=%d relative levels %.3f %.3f %.3f", play, a, b, c);
            QVERIFY(play ? a < b && b < c : a > b && b > c);
            QVERIFY(qMin(a, c) < .5 && qMax(a, c) > .5);
        };
        engine.togglePlayPause();
        check(false);
        QTRY_COMPARE_WITH_TIMEOUT(engine.state(), VideoPlayerEngine::Paused, 500);
        QTest::qWait(40);
        QCOMPARE(level(), 0.);
        engine.togglePlayPause();
        check(true);
        QTest::qWait(150);
        engine.playBookmark(2000);
        check(false);
        QTRY_VERIFY_WITH_TIMEOUT(engine.positionMs() >= 2000 && engine.playRequested(), 500);
        check(true);
        QTest::qWait(150);
        QVERIFY(level() > full * .8);
    }

    void selectedRampAudio() {
        QVERIFY(fixture("ramp-modes", "5", "5"));
        VideoPlayerEngine engine;
        QSignalSpy errors(&engine, &VideoPlayerEngine::error);
        engine.open(video("ramp-modes"));
        QTRY_VERIFY_WITH_TIMEOUT(engine.positionMs() > 100 && engine.hasAudio(), 1500);
        for (auto mode : {VideoAudioMode::Stretch, VideoAudioMode::Scratch, VideoAudioMode::Repeat}) {
            engine.setSlowAudio(mode);
            engine.togglePlayPause();
            QTRY_COMPARE_WITH_TIMEOUT(engine.state(), VideoPlayerEngine::Paused, 500);
            QTest::qWait(60);
            const auto before = toneCycles.load();
            engine.playBookmark(1000);
            QTRY_VERIFY_WITH_TIMEOUT(engine.playRequested() && engine.positionMs() >= 1000, 500);
            QTest::qWait(65);
            engine.setMix(.8f, 1.f);
            QTest::qWait(105);
            const auto cycles = toneCycles.load() - before;
            // При разгоне Scratch тон 440 Гц растёт от нуля. Остальные режимы сохраняют высоту.
            DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "Test ramp audio: mode=%d cycles=%llu", int(mode), (unsigned long long)cycles);
            if (mode == VideoAudioMode::Scratch) QVERIFY(cycles > 3 && cycles < 48);
            else QVERIFY(cycles > 48);
            QTRY_VERIFY_WITH_TIMEOUT(engine.positionMs() > 1250, 500);
        }
        QCOMPARE(errors.size(), 0);
    }

    void playBookmarkWithAudio() {
        QVERIFY(fixture("ramp-sound", "4", "4"));
        VideoPlayerEngine engine;
        QSignalSpy errors(&engine, &VideoPlayerEngine::error);
        engine.open(video("ramp-sound"));
        QTRY_VERIFY_WITH_TIMEOUT(engine.positionMs() > 80 && engine.hasAudio(), 1500);
        engine.togglePlayPause();
        QTRY_COMPARE_WITH_TIMEOUT(engine.state(), VideoPlayerEngine::Paused, 500);
        QTest::qWait(70);
        const auto silent = nonzeroSamples.load();
        QTest::qWait(80);
        QCOMPARE(nonzeroSamples.load(), silent);
        engine.playBookmark(1200);
        QTRY_VERIFY_WITH_TIMEOUT(engine.positionMs() > 1300 && engine.playRequested(), 1000);
        QVERIFY(nonzeroSamples.load() > silent + 4000);
        engine.setMotion(VideoPlayerEngine::Slow);
        engine.setSlowRate(-.5f);
        engine.playBookmark(2800);
        QTRY_VERIFY_WITH_TIMEOUT(engine.positionMs() > 2500 && engine.positionMs() < 2750, 1000);
        QCOMPARE(engine.speed(), -.5f);
        engine.setSlowRate(0);
        engine.wheelJog(1);
        const auto target = qRound64(engine.presentationMs() + 200.);
        QTRY_VERIFY_WITH_TIMEOUT(!engine.needsTick(), 800);
        QCOMPARE(engine.positionMs(), target);
        const auto audible = nonzeroSamples.load();
        QTest::qWait(90);
        QVERIFY(nonzeroSamples.load() > audible);
        engine.playBookmark(1800);
        QTRY_VERIFY_WITH_TIMEOUT(engine.playRequested() && engine.positionMs() < 1750, 1000);
        QCOMPARE(engine.speed(), -.5f);
        QCOMPARE(errors.size(), 0);
    }

    void jogAudio() {
        QVERIFY(fixture("jog-sound", "5", "5"));
        VideoPlayerEngine engine;
        engine.open(video("jog-sound"));
        QTRY_VERIFY_WITH_TIMEOUT(engine.hasAudio() && !engine.currentFrame().isNull(), 1200);
        engine.setMotion(VideoPlayerEngine::Slow);
        engine.seekMs(1500);
        engine.beginJog();
        for (int direction : {1, -1}) {
            const auto before = nonzeroSamples.load();
            const auto from = engine.positionMs();
            for (int i = 1; i <= 12; ++i) {
                QTest::qWait(20);
                engine.moveJog(from + i * direction * 80.);
            }
            QVERIFY(direction * engine.speed() > 1);
            QVERIFY(nonzeroSamples.load() > before + 8000);
        }
        engine.endJog();
        engine.pause();
        QCOMPARE(engine.speed(), 0.f);
        QTest::qWait(100);
        const auto silent = nonzeroSamples.load();
        engine.beginJog();
        engine.moveJog(2500);
        QTest::qWait(130);
        engine.endJog();
        QCOMPARE(nonzeroSamples.load(), silent);
        QCOMPARE(engine.positionMs(), 2500);
        engine.setSlowRate(.5f);
        engine.play();
        QTRY_VERIFY_WITH_TIMEOUT(engine.positionMs() > 2600 && nonzeroSamples.load() > silent + 4000, 1000);
    }

    void scrubPlayback() {
        VideoPlayerEngine engine;
        engine.open(video("video-longer"));
        QTRY_VERIFY_WITH_TIMEOUT(engine.positionMs() >= 120, 1200);
        engine.setMotion(VideoPlayerEngine::Slow);
        engine.setSlowRate(0);
        engine.seekMs(200);
        auto audible = [](bool expected) {
            QTest::qWait(100); // Хвост фрагмента и уже отданный устройству PCM.
            const auto before = nonzeroSamples.load();
            QTest::qWait(110);
            const auto samples = nonzeroSamples.load() - before;
            DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "Test scrub: audible=%d nonzero=%llu", expected, (unsigned long long)samples);
            return expected ? samples > 4000 : samples == 0;
        };
        QVERIFY(audible(true));
        QCOMPARE(engine.positionMs(), 200);
        engine.togglePlayPause();
        QTRY_COMPARE_WITH_TIMEOUT(engine.state(), VideoPlayerEngine::Paused, 500);
        QVERIFY(audible(false));
        engine.togglePlayPause();
        QCOMPARE(engine.speed(), 0.f);
        QVERIFY(audible(true));
        engine.seekMs(650); // Видео длиннее дорожки.
        QVERIFY(audible(false));
        engine.seekMs(300);
        engine.setSlowRate(-.25f);
        QVERIFY(audible(true));
        engine.setSlowRate(.12f);
        QVERIFY(audible(true));
        engine.setMix(0.f, 0.f);
        QVERIFY(audible(false));
        engine.setMix(1.f, -.5f);
        QTRY_COMPARE_WITH_TIMEOUT(engine.state(), VideoPlayerEngine::Finished, 1400);
        QVERIFY(audible(false));
        engine.setSlowRate(.24f);
        QVERIFY(audible(true));
        engine.seekMs(1160);
        QTRY_COMPARE_WITH_TIMEOUT(engine.state(), VideoPlayerEngine::Finished, 800);
    }
#endif

    void slowMotionAudioAndTurn() {
        VideoPlayerEngine engine;
        engine.open(video("video-longer"));
        QTRY_VERIFY_WITH_TIMEOUT(engine.positionMs() >= 220, 1000);
        engine.setMotion(VideoPlayerEngine::Slow);
        engine.setSlowRate(-.25f);
        const auto begin = engine.positionMs();
        QTest::qWait(300);
        QVERIFY(begin - engine.positionMs() >= 50 && begin - engine.positionMs() <= 105);
        engine.setSlowRate(0);
        const auto held = engine.positionMs();
        QTest::qWait(80);
        QCOMPARE(engine.positionMs(), held);
        engine.setSlowRate(.12f);
        QTest::qWait(300);
        QVERIFY(engine.positionMs() > held + 15 && engine.positionMs() < held + 65);
        engine.setSlowRate(.5f);
        QTRY_VERIFY_WITH_TIMEOUT(engine.positionMs() > held + 120, 600);
        for (int v : {-30, -85, -15, 0, 3, 10, 28, 54, -40, 0, 80}) engine.setSlowRate(v / 100.f);
        QTRY_VERIFY_WITH_TIMEOUT(engine.positionMs() > 500, 1000);
    }

    void motionRamp() {
        if (!qEnvironmentVariableIsSet("VIBECHAT_TEST_MOTION")) QSKIP("Set VIBECHAT_TEST_MOTION=1 on a Vulkan GPU");
        QVERIFY(VideoPlayerEngine::motionAvailable());
        QVERIFY(fixture("motion", "6"));
        VideoPlayerEngine engine;
#ifdef Q_OS_WIN
        auto dxgi = VideoDxgi::create();
        if (dxgi) engine.setVideoDevice(dxgi->device());
#endif
        engine.setFrameSync(true);
        QTimer display;
        display.setTimerType(Qt::PreciseTimer);
        connect(&display, &QTimer::timeout, &engine, [&] { engine.presentTick(16.); });
        display.start(16);
        int inserted = 0;
        qint64 last = -1;
        connect(&engine, &VideoPlayerEngine::framePresented, this, [&] {
            const auto pts = engine.originalPts();
            if (pts >= 0 && pts == last) ++inserted;
            last = pts;
        });
        engine.open(video("motion"));
        QTRY_VERIFY_WITH_TIMEOUT(engine.positionMs() >= 3500, 5000);
        QCOMPARE(inserted, 0);
        engine.setMix(0.f, 2.f);
        QTest::qWait(150);
        QCOMPARE(inserted, 0);
        engine.setMix(0.f, 1.f);
        engine.togglePlayPause();
        QTRY_COMPARE_WITH_TIMEOUT(engine.state(), VideoPlayerEngine::Paused, 700);
        QCOMPARE(engine.positionMs(), engine.originalPts());
        QCOMPARE(engine.presentationMs(), double(engine.originalPts()));
        const auto paused = engine.currentFrame();
        const int brake = std::exchange(inserted, 0);
        const auto pts = engine.positionMs();
        engine.seekMs(pts);
        QTRY_COMPARE_WITH_TIMEOUT(engine.originalPts(), pts, 1000);
        QCOMPARE(engine.currentFrame(), paused);
        inserted = 0;
        engine.togglePlayPause();
        QTest::qWait(370);
        const int accelerate = std::exchange(inserted, 0);
        engine.playBookmark(1000);
        QTRY_VERIFY_WITH_TIMEOUT(engine.positionMs() < 1500 && engine.playRequested(), 750);
        QTest::qWait(360);
        DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "Test motion: inserted on pause=%d play=%d bookmark=%d", brake, accelerate, inserted);
        QVERIFY(brake > 0 && accelerate > 0 && inserted > 0);
        QCOMPARE(engine.motion(), VideoPlayerEngine::Native);
    }

    void motionPlayback_data() {
        QTest::addColumn<int>("factor");
        QTest::newRow("720p30-quarter") << 4;
        QTest::newRow("720p30-smooth") << 2;
    }

    void motionPlayback() {
        if (!qEnvironmentVariableIsSet("VIBECHAT_TEST_MOTION")) QSKIP("Set VIBECHAT_TEST_MOTION=1 on a Vulkan GPU");
        QVERIFY(VideoPlayerEngine::motionAvailable());
        QFETCH(int, factor);
        // Первый запуск Vulkan на RX 480 включает компиляцию шейдеров до 3 с.
        const int seconds = factor == 4 ? 2 : 5;
        QVERIFY(fixture("motion", QString::number(seconds), QString::number(seconds)));
        VideoPlayerEngine engine;
#ifdef Q_OS_WIN
        auto dxgi = VideoDxgi::create();
        if (qEnvironmentVariableIsSet("VIBECHAT_TEST_DXGI")) QVERIFY(dxgi);
        if (dxgi) engine.setVideoDevice(dxgi->device());
#endif
        const auto mode = factor == 4 ? VideoPlayerEngine::Slow : VideoPlayerEngine::Smooth;
        engine.setMotion(mode);
        const auto speed = factor == 4 ? .25f : 1.f;
        QCOMPARE(engine.speed(), 1.f);
        engine.setMix(0.f, speed);
        QSignalSpy finished(&engine, &VideoPlayerEngine::finished);
        int frames = 0, warm = 0, distinct = 0;
        qint64 lastOriginal = -1;
        QImage previous;
#ifdef Q_OS_WIN
        int nv12 = 0, rgb = 0;
#endif
        connect(&engine, &VideoPlayerEngine::framePresented, this, [&] {
#ifdef Q_OS_WIN
            if (engine.picture().nv12) ++nv12;
            else if (!engine.picture().rgb.isNull()) ++rgb;
#endif
            ++frames;
            if (engine.positionMs() >= (seconds - 1) * 1000) {
                ++warm;
                // Повторная выдача того же изображения не считается интерполяцией.
                const auto pts = engine.originalPts();
                const auto sample = engine.currentFrame().scaled(80, 45).convertToFormat(QImage::Format_RGB32);
                if (pts == lastOriginal && pts >= 0 && !sample.isNull() && sample != previous) ++distinct;
                lastOriginal = pts;
                previous = sample;
            }
        });
        // Имитируем развёртку 60 Гц независимо от доступности дисплея в CI.
        QElapsedTimer clock;
        QTimer display;
        display.setTimerType(Qt::PreciseTimer);
        display.setSingleShot(true);
        constexpr double period = 1000. / 60;
        int ticks = 0;
        engine.setFrameSync(true);
        connect(&display, &QTimer::timeout, &engine, [&] {
            engine.presentTick(period);
            ++ticks;
            const double now = clock.nsecsElapsed() / 1e6;
            display.start(qMax(1, qRound((std::floor(now / period + .5) + 1) * period - now)));
        });
        clock.start();
        display.start(0);
        engine.open(video("motion"));
        QVERIFY(finished.wait(11000));
        DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "Test motion: 720p30 speed=%.2f frames=%d elapsed=%lldms last_second=%d fps=%.2f distinct_inserts=%d",
                   speed, frames, (long long)clock.elapsed(), warm, warm * speed, distinct);
#ifdef Q_OS_WIN
        DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "Test motion: DXGI originals=%d RGB frames=%d", nv12, rgb);
        if (qEnvironmentVariableIsSet("VIBECHAT_TEST_DXGI")) QVERIFY(nv12 && rgb);
#endif
        QCOMPARE(engine.motion(), mode);
        QCOMPARE(engine.currentFrame().size(), QSize(1280, 720));
        QVERIFY(std::abs(clock.elapsed() - seconds * 1000 / speed) < 400);
        QVERIFY2(warm > 30 && distinct > 0, "No distinct intermediate frames presented after warm-up");
        QVERIFY(frames <= ticks + 1);
        if (mode == VideoPlayerEngine::Slow) {
            frames = 0;
            engine.setSlowRate(-.25f);
            QTRY_VERIFY_WITH_TIMEOUT(engine.positionMs() < 1750, 1700);
            QVERIFY(frames > 10);
            const auto back = engine.positionMs();
            engine.setSlowRate(0);
            QTest::qWait(100);
            QVERIFY(qAbs(engine.positionMs() - back) < 10);
            engine.setSlowRate(.37f);
            QTRY_VERIFY_WITH_TIMEOUT(engine.positionMs() > back + 50, 900);
            // Проверяем интерполяцию на выбеге до остановки. Возврат через ноль проверяет jogReturnToSlider.
            engine.setSlowRate(0);
            engine.beginJog();
            const auto start = engine.positionMs();
            frames = 0;
            engine.moveJog(start - 40.);
            engine.endJog();
            QVERIFY(engine.speed() < -1);
            QTest::qWait(850);
            QVERIFY(engine.speed() < 0 && engine.speed() > -1);
            const auto span = start - engine.positionMs();
            DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "Test jog: reverse glide frames=%d span=%lldms speed=%.3fx", frames, (long long)span, engine.speed());
            QVERIFY(frames > span * 30 / 1000 + 1);
            engine.setSlowRate(.37f);
            engine.setFrameSync(false);
            QTest::qWait(80);
            engine.setFrameSync(true);
        }
        engine.seekMs(400);
        engine.play();
        QTRY_VERIFY_WITH_TIMEOUT(engine.positionMs() >= 450, 1200);
        engine.pause();
        engine.seekMs(1000);
        QSignalSpy seekFrame(&engine, &VideoPlayerEngine::framePresented);
        QVERIFY(seekFrame.wait(1200));
        engine.stepFrame(-1);
        QTRY_COMPARE_WITH_TIMEOUT(engine.positionMs(), 967, 1500);
        engine.setMotion(VideoPlayerEngine::Native);
        QCOMPARE(engine.motion(), VideoPlayerEngine::Native);
    }

#ifdef TEST_NULL_AUDIO
    void slowAudioCrossfade() {
        VideoPlayerEngine engine;
        engine.setSlowAudio(VideoAudioMode::Repeat);
        engine.open(video("audio-longer"));
        QTRY_VERIFY_WITH_TIMEOUT(engine.positionMs() > 80, 1200);
        engine.setMotion(VideoPlayerEngine::Slow);
        QTest::qWait(50);
        const auto before = toneJumps.load();
        const auto audible = nonzeroSamples.load();
        for (int i = 0; i < 12; ++i) {
            engine.setSlowRate(.23f);
            QTest::qWait(23);
            engine.setSlowRate(.30f);
            QTest::qWait(24);
        }
        for (int i = 0; i < 10; ++i) {
            engine.setSlowRate(.24f);
            QTest::qWait(6);
            engine.setSlowRate(.26f);
            QTest::qWait(6);
        }
        engine.setSlowRate(.30f);
        const auto jumps = toneJumps.load() - before;
        DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "Test SloMo: 44 SoundTouch transitions jumps=%u cursor=%lldms", jumps, (long long)engine.positionMs());
        QCOMPARE(jumps, 0u);
        QVERIFY(nonzeroSamples.load() - audible > 44000);
        for (auto mode : {VideoAudioMode::Scratch, VideoAudioMode::Stretch, VideoAudioMode::Repeat}) {
            const auto stamp = engine.positionMs();
            engine.setSlowAudio(mode);
            QTest::qWait(140);
            QVERIFY(engine.positionMs() > stamp);
            QCOMPARE(engine.speed(), .30f);
        }
        QCOMPARE(toneJumps.load() - before, 0u);
    }

    void continuousTempo() {
        // У синуса 440 Гц с амплитудой 1/8 шаг между отсчётами при 48 кГц не превышает 0.008.
        VideoPlayerEngine engine;
        engine.setMix(1.f, 1.f);
        engine.open(video("audio-longer"));
        QTRY_VERIFY_WITH_TIMEOUT(engine.positionMs() > 80, 1200);
        const auto before = toneJumps.load();
        const auto audible = nonzeroSamples.load();
        auto last = engine.positionMs();
        for (int step = 0; step < 32; ++step) {
            engine.setMix(1.f, .25f + std::abs(16 - step) * .0625f);
            QTest::qWait(18);
            QVERIFY(engine.positionMs() >= last);
            last = engine.positionMs();
        }
        const auto jumps = toneJumps.load() - before;
        DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "Test tempo sweep: jumps=%u audible=%llu frames cursor=%lldms", jumps,
                   (unsigned long long)((nonzeroSamples.load() - audible) / 2), (long long)last);
        QVERIFY(nonzeroSamples.load() - audible > 48000);
        QCOMPARE(jumps, 0u);
        QTRY_COMPARE_WITH_TIMEOUT(engine.state(), VideoPlayerEngine::Finished, 2000);
    }

    void tempoPreservesPitch_data() {
        QTest::addColumn<float>("speed");
        QTest::newRow("quarter") << .25f;
        QTest::newRow("slow") << .5f;
        QTest::newRow("fast") << 2.f;
        QTest::newRow("triple") << 3.f;
    }

    void tempoPreservesPitch() {
        QFETCH(float, speed);
        VideoPlayerEngine engine;
        engine.setMix(1.f, speed);
        const auto initial = nonzeroSamples.load(), begin = toneCycles.load();
        engine.open(video("audio-longer"));
        QTRY_COMPARE_WITH_TIMEOUT(engine.state(), VideoPlayerEngine::Finished, 6000);
        const auto seconds = double(nonzeroSamples.load() - initial) / (48000 * 2);
        const auto hz = (toneCycles.load() - begin) / seconds;
        DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "Test tone: tempo=%.2fx audible=%.3fs frequency=%.2fHz", speed, seconds, hz);
        QVERIFY(std::abs(seconds - 1.2 / speed) < .08);
        QVERIFY(std::abs(hz - 440.) < 12.);
    }

    void pcmMixSurvivesSeek() {
        VideoPlayerEngine engine;
        engine.setMix(0.f, .5f);
        const auto silent = nonzeroSamples.load();
        engine.open(video("audio-longer"));
        QTRY_VERIFY_WITH_TIMEOUT(engine.positionMs() >= 100, 1500);
        engine.seekMs(160);
        QTest::qWait(260);
        QCOMPARE(nonzeroSamples.load(), silent);
        QVERIFY(engine.positionMs() >= 230 && engine.positionMs() < 390);
        engine.setMix(1.f, 2.f);
        QTRY_VERIFY_WITH_TIMEOUT(nonzeroSamples.load() > silent, 500);
        QTRY_COMPARE_WITH_TIMEOUT(engine.state(), VideoPlayerEngine::Finished, 900);
    }
#endif


    void missingFileStopsWithoutFinishing() {
        VideoPlayerEngine engine; QSignalSpy finished(&engine, &VideoPlayerEngine::finished);
        QSignalSpy errors(&engine, &VideoPlayerEngine::error);
        engine.open(video("missing")); QTRY_COMPARE_WITH_TIMEOUT(errors.count(), 1, 1000);
        QCOMPARE(finished.count(), 0); QCOMPARE(engine.state(), VideoPlayerEngine::Stopped);
        QVERIFY(engine.currentFrame().isNull()); QVERIFY(!engine.hasAudio());
    }

    void windowClosesOnlyAfterPlayback() {
        VideoPlayerWindow window; auto* engine = window.findChild<VideoPlayerEngine*>(); QVERIFY(engine);
        QSignalSpy frames(engine, &VideoPlayerEngine::framePresented), closed(&window, &VideoPlayerWindow::closed);
        QSignalSpy errors(engine, &VideoPlayerEngine::error);
        QElapsedTimer elapsed; elapsed.start(); window.playFile(video("short"));
        QTest::qWait(150); QVERIFY(window.isVisible()); QCOMPARE(closed.count(), 0);
        QTRY_COMPARE_WITH_TIMEOUT(closed.count(), 1, 1500);
        QVERIFY(elapsed.elapsed() >= 380); QVERIFY(frames.count() >= 10); QCOMPARE(errors.count(), 0);
        QVERIFY(!window.isVisible());
    }

    void windowDragAfterControls() {
        VideoPlayerWindow window;
        window.setGeometry(80, 90, 640, 360);
        auto source = std::make_shared<VideoSource>();
        source->bounds = [] { return QRect(100, 100, 320, 180); };
        source->poster = QImage(320, 180, QImage::Format_RGB32);
        source->poster.fill(Qt::darkBlue);
        window.playFile(video("long"), source);
        auto* engine = window.findChild<VideoPlayerEngine*>();
        QTRY_COMPARE_WITH_TIMEOUT(engine->state(), VideoPlayerEngine::Playing, 1500);
        engine->pause();
        auto* controls = window.controls();
        const auto ready = [&] { return controls->isVisible() && !controls->testAttribute(Qt::WA_TransparentForMouseEvents); };
        QTRY_VERIFY_WITH_TIMEOUT(ready(), 1500);
        auto* handle = window.windowHandle();
        const auto drag = [&](QPoint delta) {
            const QRect start = window.geometry();
            // В мини-плеере центр кадра занят ползунком SloMo.
            const auto point = window.mini() ? QPoint(24, 32) : window.rect().center();
            QVERIFY(!controls->childAt(point));
            QTest::mousePress(handle, Qt::LeftButton, Qt::NoModifier, point);
            QTest::mouseMove(handle, point + delta);
            QTest::mouseRelease(handle, Qt::LeftButton, Qt::NoModifier, point);
            QTRY_COMPARE_WITH_TIMEOUT(window.geometry(), start.translated(delta), 500);
        };
        auto* slow = controls->findChild<QPushButton*>("slomo");
        auto* rate = controls->findChild<QSlider*>("slowRate");
        QVERIFY(slow && rate);
        QTest::mouseClick(slow, Qt::LeftButton);
        QVERIFY(rate->isVisible());
        QTest::mousePress(rate, Qt::LeftButton, Qt::NoModifier, QPoint(240, 12));
        QTest::mouseRelease(rate, Qt::LeftButton, Qt::NoModifier, QPoint(220, 12));
        drag({30, 20});
        // Потеря захвата на правой границе без MouseButtonRelease.
        const QPoint edge(window.width() - 2, window.height() / 2);
        QMouseEvent press(QEvent::MouseButtonPress, edge, window.mapToGlobal(edge), Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
        QApplication::sendEvent(&window, &press);
        QEvent lost(QEvent::UngrabMouse);
        QApplication::sendEvent(&window, &lost);
        drag({-30, -20});
        for (auto key : {Qt::Key_F, Qt::Key_F, Qt::Key_P, Qt::Key_F, Qt::Key_F}) {
            const bool full = key == Qt::Key_F && !window.isFullScreen();
            QTest::keyClick(&window, key);
            QTRY_VERIFY_WITH_TIMEOUT(ready(), 1500);
            QCOMPARE(window.isFullScreen(), full);
            QCOMPARE(window.mini(), key == Qt::Key_P);
            if (!full) drag(window.mini() ? QPoint(-32, -20) : QPoint(32, 20));
        }
    }

    void windowKeepsGeometryAcrossFiles() {
        VideoPlayerWindow window;
        auto* engine = window.findChild<VideoPlayerEngine*>(); QVERIFY(engine);
        QSignalSpy opened(engine, &VideoPlayerEngine::opened);
        window.setGeometry(60, 70, 560, 320);
        window.playFile(video("long"));
        const QRect expected = window.geometry();
        QTRY_COMPARE_WITH_TIMEOUT(opened.count(), 1, 1500);
        QCOMPARE(window.geometry(), expected); QVERIFY(!window.isFullScreen());
        window.setGeometry(90, 100, 480, 360);
        const QRect moved = window.geometry();
        window.playFile(video("long"));
        QTRY_COMPARE_WITH_TIMEOUT(opened.count(), 2, 1500);
        QCOMPARE(window.geometry(), moved);
        QTest::mouseClick(&window, Qt::LeftButton);
        QTRY_COMPARE_WITH_TIMEOUT(engine->state(), VideoPlayerEngine::Paused, 1000);
        QTest::mouseDClick(&window, Qt::LeftButton);
        QVERIFY(window.isFullScreen());
        QTest::qWait(260);
        QCOMPARE(engine->state(), VideoPlayerEngine::Paused);
        window.playFile(video("long"));
        QTRY_COMPARE_WITH_TIMEOUT(opened.count(), 3, 1500);
        QVERIFY(window.isFullScreen());
        QTest::keyClick(&window, Qt::Key_F);
        QVERIFY(!window.isFullScreen());
        QCOMPARE(window.geometry(), moved);
        QTest::keyClick(&window, Qt::Key_Return, Qt::AltModifier);
        QVERIFY(window.isFullScreen());
        QTest::keyClick(&window, Qt::Key_Escape);
        QVERIFY(!window.isVisible());
    }

    void destroyPlayingWindow() {
        auto window = std::make_unique<VideoPlayerWindow>();
        QPointer<VideoPlayerEngine> engine = window->findChild<VideoPlayerEngine*>(); QVERIFY(engine);
        window->playFile(video("long"));
        QTRY_VERIFY_WITH_TIMEOUT(engine->videoWidth() > 0 && engine->state() == VideoPlayerEngine::Playing, 1500);
        window.reset(); // Удаление активного окна останавливает worker до разрушения QWidget и его слотов.
        QVERIFY(engine.isNull());
    }
};

int main(int argc, char** argv) {
    PlaybackApplication app(argc, argv);
    app.setAttribute(Qt::AA_Use96Dpi);
    VideoPlaybackTest test;
    return QTest::qExec(&test, argc, argv);
}
#include "test_video_playback.moc"
