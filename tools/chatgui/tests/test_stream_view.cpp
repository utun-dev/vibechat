#ifdef STREAM_CATCHUP_TEST
#include "../tests/stream_catchup_probe.h"
#endif
#include "../src/stream_playback_preferences.h"
/* Настоящее ядро/actor, подписанный медиаблок и H.264 decoder: каталог до подписки, эпоха, показ и teardown. */
#include "../src/streamplayer_window.h"
#ifdef CHATGUI_POSE
#include "../pose/receiver.h"
#include "../pose/window.h"
#include "../src/camera_controls_dialog.h"
#include "../db/db_manager.h"
#include <QSpinBox>
#endif
#include "frameless_drag_fixture.h"
#include "../src/gui_theme.h"
#include "../src/stream_frame_graph_window.h"
#include "../src/stream_video_clock.h"
#include "../src/stream_live_startup.h"
#include "../src/stream_sources.h"
#include "../src/stream_latency_report.h"
#include "../src/live_video_encoder.h"
#include "../src/streamgrid_window.h"
#include "../src/videoplayer_window.h"
#include "../src/sound_manager.h"
#include "../transport/stream_bridge.h"
#include "../transport/stream_audio_device.h"
#include "../../../src/stream/stream_video_output_meter.h"
#include <QtTest>
#include <QJsonDocument>
#include <QJsonArray>
#include <QJsonObject>
#include <QPointer>
#include <QCursor>
#include <QLabel>
#include <QCheckBox>
#include <QComboBox>
#include <QLocale>
#include <QSlider>
#include <QScrollArea>
#include <QScrollBar>
#include <QPushButton>
#include <QPlainTextEdit>
#include <QToolButton>
#include <QScrollBar>
#include <QTranslator>
#include <QPainter>
#include <QWheelEvent>
#include <QWindow>
#include <QVBoxLayout>
#include <QScopeGuard>
#if defined(HAVE_STREAM_GPU_OUTPUT) && !defined(_WIN32)
#include "../src/stream_gpu_output.h"
#include <xcb/xcb.h>
#endif
#ifdef HAVE_STREAM_CAPTURE
#include "../src/camera_latency_panel.h"
#include "../src/stream_publish_engine.h"
#include "../src/video_capture.h"
#include "stream_capture_fixture.h"
#include "stream_usb_capture_fixture.h"
#ifdef TEST_USB_GPU_VIDEO
#include "usb_publish_camera_fixture.h"
#endif
#include <QVideoWidget>
#include <QVideoSink>
#include <QVideoFrame>
#include <QVideoFrameFormat>
#endif
#include <atomic>
#include <cmath>
#include <chrono>
#include <deque>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>

#ifdef TEST_NULL_AUDIO
static std::atomic<bool> testWaitingLive{false};
static std::atomic<int> startupPartsFixture{-1}; // -1 — настоящий статус, иначе число осушившихся выдач.
static std::atomic<bool> holdStartupEdge{false}; // Индекс продвинется после выбора первого кадра, до готовности PCM.
enum class TelemetryFixture { disabled, current, stale };
static TelemetryFixture telemetryFixture = TelemetryFixture::disabled; // Только GUI-поток.
#endif

extern "C" {
#include "utun_instance.h"
#include "chat/chat_core.h"
#include "chat/chat_event.h"
#include "chat/chat_sync.h"
#include "chat/invite_build.h"
#include "stream/stream.h"
#include "stream/stream_frame_meter.h"
#include "stream/stream_latency.h"
#include "stream/stream_priv.h"
#include "stream/stream_member.h"
#include "stream/stream_viewer.h"
#include "debug_config.h"
#include "mem.h"
#include "sqlite3.h"
#include "opus_codec.h"
#ifdef HAVE_FFMPEG
#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
#endif
}

#ifdef TEST_NULL_AUDIO
extern "C" int __real_stream_viewer_status(stream_viewers*, uint64_t, stream_media_status*);
extern "C" int __wrap_stream_viewer_status(stream_viewers* viewers, uint64_t id, stream_media_status* status) {
    const int result = __real_stream_viewer_status(viewers, id, status);
    const int drained = startupPartsFixture.load();
    if (!result && drained >= 0) {
        status->local_source = 0;
        status->startup = {{}, drained == 8 ? get_time_tb() / 10 : 0, 8, 8, unsigned(drained)};
    }
    if (!result && holdStartupEdge) {
        status->video_us = std::min<int64_t>(status->video_us, 30001);
        status->audio_us = std::min<int64_t>(status->audio_us, 120001);
        status->ready_us = std::min(status->video_us, status->audio_us);
    }
    return result;
}

extern "C" int __real_stream_selection_get_info(const STREAM_HANDLE*, stream_selection_info*);
extern "C" int __wrap_stream_selection_get_info(const STREAM_HANDLE* handle, stream_selection_info* info) {
    int result = __real_stream_selection_get_info(handle, info);
    if (result == STREAM_OK && testWaitingLive) {
        info->live_lag_ms = 12300; info->live_lag_valid = info->live_waiting_key = 1;
    }
    return result;
}

extern "C" int __real_stream_viewer_get_telemetry(stream_viewers*, uint64_t, stream_viewer_telemetry*);
extern "C" int __wrap_stream_viewer_get_telemetry(stream_viewers* viewers, uint64_t id, stream_viewer_telemetry* info) {
    const int result = __real_stream_viewer_get_telemetry(viewers, id, info);
    if (result || telemetryFixture == TelemetryFixture::disabled) return result;
    info->chain.count = 2;
    std::strcpy(info->names[0], "Source node");
    std::strcpy(info->names[1], "Relay node");
    std::strcpy(info->names[2], "Viewer node");
    auto& source = info->chain.rows[0];
    source = {}; source.node.ed[0] = 1; source.buffered_us = 20000; source.rtt_min_us = 6850; source.rtt_max_us = 11100;
    source.flags = STREAM_TELEMETRY_KNOWN | STREAM_TELEMETRY_JITTER | STREAM_TELEMETRY_ORDER_KNOWN | STREAM_TELEMETRY_ORDERED;
    auto& relay = info->chain.rows[1];
    relay = {}; relay.node.ed[0] = 2; relay.buffered_us = 25000; relay.rtt_min_us = relay.rtt_max_us = 9300;
    relay.jitter_us = 1550; relay.loss_permille = 14;
    relay.flags = STREAM_TELEMETRY_KNOWN | STREAM_TELEMETRY_JITTER | STREAM_TELEMETRY_ORDER_KNOWN | STREAM_TELEMETRY_LOSS;
    if (telemetryFixture == TelemetryFixture::stale) relay.flags |= STREAM_TELEMETRY_STALE;
    return result;
}
#endif

static QList<QByteArray> snapshots;
static std::atomic<unsigned> latencySummary{0}, latencyUnderrun{0}, latencyRepeat{0}, latencyRecovery{0};
static std::atomic<unsigned> latencyGap{0}, latencyStreamRecovery{0};
static std::atomic<unsigned> latencyPathSummary{0};
static std::atomic<unsigned> videoGaps{0}, videoPrevious{0}, videoCurrent{0};
static std::atomic<unsigned> mediaVersionErrors{0};
static void observeLatencyLog(int, const char*, const char* message) {
    if (std::strstr(message, "video plan gap") && std::strstr(message, "forced_us=17876 ")) ++videoGaps;
    if (std::strstr(message, "video pipeline") && std::strstr(message, "prev frame=36928 ")) ++videoPrevious;
    if (std::strstr(message, "video path") && std::strstr(message, "curr frame=36929 stripe=4/4 seq=18..23")) ++videoCurrent;
    if (std::strstr(message, "stream latency summary")) ++latencySummary;
    if (std::strstr(message, "event=underrun at_us=")) ++latencyUnderrun;
    if (std::strstr(message, "event=underrun repeats=4")) ++latencyRepeat;
    if (std::strstr(message, "event=audio_recovered at_us=")) ++latencyRecovery;
    if (std::strstr(message, "event=gap at_us=")) ++latencyGap;
    if (std::strstr(message, "event=stream_recovered at_us=")) ++latencyStreamRecovery;
    if (std::strstr(message, "01000000>02000000=3..7/1/1/14")) ++latencyPathSummary;
    if (std::strstr(message, "media version unsupported") && std::strstr(message, "received=uAV4 expected=" STREAM_MEDIA_MAGIC)) ++mediaVersionErrors;
}

#ifdef HAVE_STREAM_CAPTURE
static std::atomic<unsigned> previewPresents{0}, previewQtRoutes{0}, previewClosed{0}, previewCoalesced{0};
static std::atomic<unsigned> previewPrepared{0}, previewUnavailable{0};
static void observePreviewLog(int, const char*, const char* message) {
    if (std::strstr(message, "stream preview surface ready") && std::strstr(message, "waiting_for_frame=1")) ++previewPrepared;
    if (std::strstr(message, "stream preview fallback") || std::strstr(message, "stream preview could not start")) ++previewUnavailable;
    if (std::strstr(message, "stream preview first present")) ++previewPresents;
    if (std::strstr(message, "stream preview route") && std::strstr(message, "backend=qt")) ++previewQtRoutes;
    if (std::strstr(message, "stream preview surface closed") && std::strstr(message, "reason=hidden")) ++previewClosed;
    if (const char* skipped = std::strstr(message, "skipped="))
        if (std::strstr(message, "stream preview ")) previewCoalesced += std::strtoul(skipped + 8, nullptr, 10);
}
#endif

/* Проверяем изображение на выходе QWidget, включая физические пиксели при QT_SCALE_FACTOR=2. */
static QImage renderedVideo(VideoRenderWidget& view, QWidget::RenderFlags flags = QWidget::DrawWindowBackground | QWidget::DrawChildren) {
    QImage image(QSize(qRound(view.width() * view.devicePixelRatioF()), qRound(view.height() * view.devicePixelRatioF())),
                 QImage::Format_RGB32);
    image.setDevicePixelRatio(view.devicePixelRatioF()); view.render(&image, {}, {}, flags); return image;
}

static void verifyFittedFrame(VideoRenderWidget& view, QSize frame, QRgb color) {
    const auto image = renderedVideo(view, QWidget::DrawWindowBackground); // Без контролов поверх кадра.
    const auto fitted = frame.scaled(image.size(), Qt::KeepAspectRatio);
    QVERIFY(fitted.width() > frame.width() && fitted.height() > frame.height());
    for (bool horizontal : {true, false}) {
        const int area = horizontal ? image.width() : image.height();
        const int span = horizontal ? fitted.width() : fitted.height();
        const auto center = image.rect().center();
        for (int i = 0; i < area; ++i) {
            const auto pixel = horizontal ? image.pixel(i, center.y()) : image.pixel(center.x(), i);
            const int distance = std::abs(2 * i + 1 - area);
            if (span == area || distance < span - 2) QCOMPARE(pixel, color);
            else if (distance > span + 2) QCOMPARE(pixel, qRgb(0, 0, 0));
        }
    }
}

static QImage coordinateFrame() {
    QImage image(1200, 900, QImage::Format_RGB32);
    for (int y = 0; y < image.height(); y++) {
        auto* row = reinterpret_cast<QRgb*>(image.scanLine(y));
        for (int x = 0; x < image.width(); x++) row[x] = qRgb(1 + x % 251, 1 + y % 251, 1 + x / 251 + 16 * (y / 251));
    }
    return image;
}

static void zoomVideo(VideoRenderWidget& view, int delta, QPoint position, bool pixels = false) {
    QWheelEvent event(position, view.mapToGlobal(position), pixels ? QPoint(0, delta) : QPoint(),
                      pixels ? QPoint() : QPoint(0, delta), Qt::NoButton, Qt::NoModifier, Qt::NoScrollPhase, false);
    QApplication::sendEvent(&view, &event);
}

static void moveVideo(VideoRenderWidget& view, QPoint position, Qt::MouseButtons buttons = Qt::LeftButton) {
    QMouseEvent event(QEvent::MouseMove, position, view.mapToGlobal(position), Qt::NoButton, buttons, Qt::NoModifier);
    QApplication::sendEvent(&view, &event);
}

static void dragVideo(VideoRenderWidget& view, QPoint from, QPoint to) {
    QTest::mousePress(&view, Qt::LeftButton, Qt::NoModifier, from); moveVideo(view, to);
    QTest::mouseRelease(&view, Qt::LeftButton, Qt::NoModifier, to);
}

static QImage nativeCrop(const QImage& frame, const VideoRenderWidget& view, QPoint origin) {
    QImage image = frame.copy(QRect(origin, QSize(qRound(view.width() * view.devicePixelRatioF()),
                                                qRound(view.height() * view.devicePixelRatioF()))));
    image.setDevicePixelRatio(view.devicePixelRatioF()); return image;
}
static int graphColorRow(QWidget* canvas, QRgb color, int start = 0) {
    const auto pixels = canvas->grab().toImage();
    for (int y = qRound(start * pixels.devicePixelRatio()); y < pixels.height(); ++y)
        for (int x = pixels.width() * 3 / 4; x < pixels.width(); ++x) if (pixels.pixel(x, y) == color) return y;
    return -1;
}
static bool hasOutputFrameMark(QWidget* canvas, QRgb color) {
    auto* advanced = canvas->findChild<QToolButton*>(QStringLiteral("streamFrameGraphsAdvanced"));
    return advanced && graphColorRow(canvas, color, advanced->y() * 2 / 3) >= 0; // Ниже полоски сборки, даже при раскрытом блоке.
}
#ifdef HAVE_STREAM_GPU_OUTPUT
static std::atomic<unsigned> gpuSubmissions{0};
static std::atomic<unsigned> gpuStarts{0}, gpuGlitchesSubmissions{0};
static std::atomic<bool> gpuFallback{false}, gpuSoftwareRejected{false};
static std::atomic<uint64_t> outputViewerId{0};
static void observeGpuOutput(int, const char*, const char* message) {
    constexpr char viewerPrefix[] = "desktop viewer requested id=";
    if (const char* start = std::strstr(message, viewerPrefix)) outputViewerId = std::strtoull(start + sizeof(viewerPrefix) - 1, nullptr, 10);
    if (std::strstr(message, "stream GPU submitted id=")) {
        ++gpuSubmissions;
        if (std::strstr(message, "mode=low_glitches")) ++gpuGlitchesSubmissions;
    }
    if (std::strstr(message, "stream output id=")) {
        if (std::strstr(message, "backend=qt")) gpuFallback = true;
        if (std::strstr(message, "backend=d3d11") || std::strstr(message, "backend=egl_xcb")) ++gpuStarts;
    }
    if (std::strstr(message, "stream EGL software renderer rejected")) gpuSoftwareRejected = true;
}
#endif
#if defined(TEST_NULL_AUDIO) && defined(HAVE_FFMPEG)
static std::atomic<bool> delayedDecoder{false};
static std::atomic<bool> countDecoderOutput{false};
static std::atomic<unsigned> decoderOutputs{0};
static std::atomic<bool> observeStreamDecoder{false}, denyDecodeDevice{false}, failGpuFrame{false};
static std::atomic<unsigned> decodeDevices{0}, decodedGpuFrames{0}, decodedCpuFrames{0}, failedGpuFrames{0};
static std::atomic<int> testedVideoTempo{1000};
static std::atomic<int> testedAudioTempo{1000};
static void observeAudioTempo(int, const char*, const char* message) {
    if (std::strstr(message, "direct audio catchup mode=") || std::strstr(message, "live audio catchup mode="))
        if (const char* tempo = std::strstr(message, " applied_tempo="))
            testedAudioTempo = std::max(testedAudioTempo.load(), std::atoi(tempo + sizeof(" applied_tempo=") - 1));
}
static void observeVideoTempo(int, const char*, const char* message) {
    if (!std::strstr(message, "desktop video slots")) return;
    const char* tempo = std::strstr(message, " tempo=");
    if (tempo) testedVideoTempo = std::max(testedVideoTempo.load(), std::atoi(tempo + 7));
}
static std::atomic<unsigned> videoPauseMs{0}, videoPauses{0};
static std::atomic<unsigned> stripeDecodeMs{0};
static std::atomic<unsigned> startupDecodeMs{0};


static AVCodecContext* delayedContext = nullptr;
static std::deque<AVFrame*> delayedFrames;
static bool delayedDraining = false;
extern "C" int __real_av_hwdevice_ctx_create(AVBufferRef**, AVHWDeviceType, const char*, AVDictionary*, int);
extern "C" int __wrap_av_hwdevice_ctx_create(AVBufferRef** context, AVHWDeviceType type, const char* name, AVDictionary* options, int flags) {
    if (observeStreamDecoder) {
        ++decodeDevices;
        if (denyDecodeDevice) return AVERROR(ENODEV);
    }
    return __real_av_hwdevice_ctx_create(context, type, name, options, flags);
}
extern "C" int __real_avcodec_open2(AVCodecContext*, const AVCodec*, AVDictionary**);
extern "C" int __wrap_avcodec_open2(AVCodecContext* context, const AVCodec* codec, AVDictionary** options) {
    int result = __real_avcodec_open2(context, codec, options);
    if (!result && delayedDecoder && codec && av_codec_is_decoder(codec)) {
        delayedContext = context; delayedDraining = false;
        DEBUG_INFO(DEBUG_CATEGORY_STREAM, "fixture decoder name=%s holds four real decoded frames before output", codec->name);
    }
    return result;
}
extern "C" int __real_avcodec_receive_frame(AVCodecContext*, AVFrame*);
extern "C" int __wrap_avcodec_receive_frame(AVCodecContext* context, AVFrame* frame) {
    if (unsigned pause = videoPauseMs.exchange(0)) {
        ++videoPauses;
        DEBUG_INFO(DEBUG_CATEGORY_STREAM, "fixture video decoder stall=%ums; audio worker must continue", pause);
#ifdef STREAM_CATCHUP_TEST
        catchup_test::decoderStart = stream_latency_now();
#endif
        std::this_thread::sleep_for(std::chrono::milliseconds(pause));
#ifdef STREAM_CATCHUP_TEST
        catchup_test::decoderEnd = stream_latency_now();
#endif
    }
    int result = __real_avcodec_receive_frame(context, frame);
    if (!result && context->codec_id == AV_CODEC_ID_H264) {
        if (const auto delay = startupDecodeMs.load()) std::this_thread::sleep_for(std::chrono::milliseconds(delay));
    }
    if (!result && context->codec_id == AV_CODEC_ID_HEVC) {
        if (const auto delay = stripeDecodeMs.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(delay));
        }
    }
    if (!result && observeStreamDecoder) {
        if (!frame->hw_frames_ctx) {
            ++decodedCpuFrames;
        } else if (failGpuFrame.exchange(false)) {
            ++failedGpuFrames; av_frame_unref(frame);
            DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "fixture failed next hardware frame after real GPU decode");
            return AVERROR(EIO);
        } else {
            ++decodedGpuFrames;
        }
    }
    if (context != delayedContext) {
        if (!result && countDecoderOutput) ++decoderOutputs;
        return result;
    }
    if (!result) {
        AVFrame* held = av_frame_clone(frame); if (!held) return AVERROR(ENOMEM);
        delayedFrames.push_back(held); av_frame_unref(frame);
    } else if (result == AVERROR_EOF) delayedDraining = true;
    else if (result != AVERROR(EAGAIN)) return result;
    if ((delayedDraining || delayedFrames.size() >= 4) && !delayedFrames.empty()) {
        AVFrame* held = delayedFrames.front(); delayedFrames.pop_front(); av_frame_move_ref(frame, held); av_frame_free(&held); return 0;
    }
    return delayedDraining ? AVERROR_EOF : AVERROR(EAGAIN);
}
extern "C" void __real_avcodec_free_context(AVCodecContext**);
extern "C" void __wrap_avcodec_free_context(AVCodecContext** context) {
    if (context && *context == delayedContext) {
        for (auto* frame : delayedFrames) av_frame_free(&frame);
        delayedFrames.clear(); delayedContext = nullptr; delayedDraining = false;
    }
    __real_avcodec_free_context(context);
}
#endif
#if defined(TEST_NULL_AUDIO) || defined(TEST_OFFSCREEN_AUDIO)
extern "C" ma_result __real_ma_context_init(const ma_backend*, ma_uint32, const ma_context_config*, ma_context*);
extern "C" ma_result __wrap_ma_context_init(const ma_backend* backends, ma_uint32 count, const ma_context_config* config, ma_context* context) {
#ifdef TEST_OFFSCREEN_AUDIO
    // Оконные проверки на Windows могут идти с настоящим выводом, offscreen не занимает звуковую карту.
    if (qgetenv("QT_QPA_PLATFORM") != "offscreen") return __real_ma_context_init(backends, count, config, context);
#else
    (void)backends; (void)count;
#endif
    const ma_backend backend = ma_backend_null;
    return __real_ma_context_init(&backend, 1, config, context);
}
#endif
#ifdef TEST_NULL_AUDIO
static std::atomic<ma_device_data_proc> originalAudioCallback{nullptr};
static std::atomic<ma_device_data_proc> originalCaptureCallback{nullptr};
static bool injectLc3Capture = false; // Только GUI в ma_device_init.
extern "C" int __real_audio_linux_system_capture_available(const ma_context*);
extern "C" int __wrap_audio_linux_system_capture_available(const ma_context* context) {
    return injectLc3Capture || __real_audio_linux_system_capture_available(context);
}
static std::atomic<uint64_t> nonzeroSamples{0};
static std::atomic<uint64_t> silenceGaps{0}, mixedFrames{0};
static std::atomic<bool> audioDiagnostics{false};
static std::atomic<int64_t> audioSupplyAtUs{0}, audioSupplyPtsUs{0};
static int64_t fixtureNowUs() {
    return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
static unsigned silentRun = 0; // Только callback; счётчик промежутков >=1мс между тестовыми тонами.
static std::atomic<uint64_t> leftEnergy{0}, rightEnergy{0};
static std::atomic<uint64_t> directSamples{0};
static std::atomic<int64_t> startupVideoPts{-1}, startupAudioPts{-1}, firstShownPts{-1};
static std::atomic<int64_t> startupReanchorPts{-1}, startupReadyPcm{-1}, startupVideoReserve{-1};
static std::atomic<bool> startupTimedOut{false};
static std::atomic<unsigned> decoderOpens{0}, deltaTurns{0};
static void observeStartupPts(int, const char*, const char* message) {
    if (std::strstr(message, "desktop startup anchor id=")) holdStartupEdge = false;
    if (std::strstr(message, "stream decoder opened id=")) ++decoderOpens;
    if (std::strstr(message, "desktop video rotation id=") && std::strstr(message, "angle=0->90 stripes=4 key=0")) ++deltaTurns;
    if (std::strstr(message, "desktop startup armed id=")) {
        const char* video = std::strstr(message, "video_pts="), *audio = std::strstr(message, "audio_pts=");
        if (video && audio) { startupVideoPts = std::strtoll(video + 10, nullptr, 10); startupAudioPts = std::strtoll(audio + 10, nullptr, 10); }
        if (const char* pcm = std::strstr(message, "pcm_frames=")) startupReadyPcm = std::strtoll(pcm + 11, nullptr, 10);
        if (const char* reserve = std::strstr(message, "video_reserve_us=")) startupVideoReserve = std::strtoll(reserve + 17, nullptr, 10);
    }
    if (std::strstr(message, "desktop startup audio timeout id=")) startupTimedOut = true;
    if (std::strstr(message, "desktop startup audio reanchor id="))
        if (const char* first = std::strstr(message, "first_packet_pts=")) startupReanchorPts = std::strtoll(first + 17, nullptr, 10);
    if (std::strstr(message, "desktop first frame id=")) {
        if (const char* pts = std::strstr(message, " pts=")) firstShownPts = std::strtoll(pts + 5, nullptr, 10);
    }
}
static std::atomic<unsigned> alsaAttempts{0};
static std::atomic<bool> alsaSelectedOutput{false};
static std::atomic<int> alsaOpenError{-EBUSY};
extern "C" struct stream_audio_device* __wrap_stream_audio_device_open_alsa_deadline(ma_backend, const ma_device_id* selected, intptr_t, int* error) {
    if (error) *error = alsaOpenError;
    alsaSelectedOutput = selected != nullptr;
    ++alsaAttempts;
    return nullptr; // Тесты выбирают причину отказа. Плеер должен продолжить через прежний backend.
}
extern "C" int __real_stream_audio_device_write(struct stream_audio_device*, const int16_t*, unsigned);
extern "C" int __wrap_stream_audio_device_write(struct stream_audio_device* device, const int16_t* pcm, unsigned frames) {
    int accepted = __real_stream_audio_device_write(device, pcm, frames);
    uint64_t left = 0, right = 0, nonzero = 0;
    for (int i = 0; i < accepted; i++) {
        int64_t l = pcm[2 * i], r = pcm[2 * i + 1];
        left += l * l; right += r * r; nonzero += (l != 0) + (r != 0);
    }
    leftEnergy.fetch_add(left); rightEnergy.fetch_add(right);
    nonzeroSamples.fetch_add(nonzero); directSamples.fetch_add(nonzero);
    return accepted;
}
static std::atomic<int64_t> playbackDelayUs{0};
static std::atomic<bool> inspectMixedOutput{false};
static std::atomic<float> mixedMean{0}, mixedPeak{0};
extern "C" int64_t __real_audio_stream_frame_time(ma_device*, unsigned int, int*);
extern "C" int64_t __wrap_audio_stream_frame_time(ma_device* device, unsigned int frames, int* valid) {
    if (!playbackDelayUs) return __real_audio_stream_frame_time(device, frames, valid);
    *valid = 1;
    return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count()
        + playbackDelayUs.load();
}
extern "C" ma_result __real_ma_device_init(ma_context*, const ma_device_config*, ma_device*);
static void observeAudio(ma_device* device, void* out, const void* in, ma_uint32 frames) {
    int64_t now = fixtureNowUs(); static int64_t previous = 0;
    int64_t interval = previous ? now - previous : 0; previous = now;
    originalAudioCallback.load()(device, out, in, frames);
    const auto* pcm = static_cast<const float*>(out);
    uint64_t left = 0, right = 0, nonzero = 0;
    bool gap = false;
    for (unsigned i = 0; i < frames; i++) {
        int64_t l = std::lround(pcm[2 * i] * 32768), r = std::lround(pcm[2 * i + 1] * 32768);
        left += l * l; right += r * r;
        nonzero += pcm[2 * i] != 0; nonzero += pcm[2 * i + 1] != 0;
        if (pcm[2 * i] || pcm[2 * i + 1]) silentRun = 0;
        else if (++silentRun == 48) { silenceGaps.fetch_add(1); gap = true; }
    }
    leftEnergy.fetch_add(left); rightEnergy.fetch_add(right); nonzeroSamples.fetch_add(nonzero); mixedFrames += frames;
    if (gap && audioDiagnostics) {
        int64_t supplied = audioSupplyAtUs.load();
        DEBUG_INFO(DEBUG_CATEGORY_STREAM,
            "fixture AUDIO silence t_us=%lld callback_dt_us=%lld frames=%u supply_age_us=%lld supplied_end_pts=%lld gaps=%llu",
            (long long)now, (long long)interval, frames, (long long)(supplied ? now - supplied : -1),
            (long long)audioSupplyPtsUs.load(), (unsigned long long)silenceGaps.load());
    }
    if (inspectMixedOutput) {
        float mean = 0, peak = 0;
        for (unsigned i = 0; i < frames * 2; ++i) { mean += pcm[i]; peak = std::max(peak, std::abs(pcm[i])); }
        mixedMean = mean / (frames * 2); mixedPeak = peak;
    }
}
static void injectLc3Audio(ma_device* device, void* out, const void*, ma_uint32 frames) {
    static uint64_t cursor = 0;
    std::vector<int16_t> pcm(frames * device->capture.channels);
    for (unsigned i = 0; i < frames; ++i, ++cursor) {
        for (unsigned ch = 0; ch < device->capture.channels; ++ch)
            pcm[i * device->capture.channels + ch] = (int16_t)((ch ? 6000 : 12000) * std::sin(cursor * (ch ? 0.071 : 0.131)));
    }
    originalCaptureCallback.load()(device, out, pcm.data(), frames);
}
extern "C" ma_result __wrap_ma_device_init(ma_context* context, const ma_device_config* config, ma_device* device) {
    ma_device_config copy = *config;
    if (copy.deviceType == ma_device_type_playback && copy.playback.format == ma_format_f32 && copy.playback.channels == 2) {
        originalAudioCallback = copy.dataCallback; copy.dataCallback = observeAudio;
    }
    if (injectLc3Capture && copy.deviceType == ma_device_type_capture) {
        originalCaptureCallback = copy.dataCallback; copy.dataCallback = injectLc3Audio;
    }
    return __real_ma_device_init(context, &copy, device);
}
#endif
#ifdef STREAM_CATCHUP_TEST
#include "stream_catchup_endpoints.h"
#endif
static QByteArray testPeerKey(const UTUN_INSTANCE* instance, unsigned variant = 0) {
    QByteArray key(reinterpret_cast<const char*>(instance->my_ed25519_pubkey), 32);
    key[0] = char(key[0] ^ variant);
    return key;
}

static QByteArray networkChannel;
static std::atomic<unsigned> networkFrames{0};
static void sourceEvent(UTUN_INSTANCE*, int type, const uint8_t* data, int size) {
    if (type == CHAT_EVT_CONNECT_RESULT && size == CHAT_CONNECT_RESULT_SIZE) {
        int result;
        std::memcpy(&result, data + CHAT_CONNECT_RESULT_CODE_OFF, sizeof(result));
        if (result) DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "USB network test JOIN failed result=%d", result);
        else networkChannel = QByteArray(reinterpret_cast<const char*>(data + CHAT_CONNECT_RESULT_GROUP_OFF), 32).toHex();
    }
    if (type == CHAT_EVT_STREAM_SOURCES) snapshots.push_back(QByteArray(reinterpret_cast<const char*>(data), size));
}

class StreamViewTest : public QObject {
    Q_OBJECT
    UASYNC* ua = nullptr;
    UTUN_INSTANCE* inst = nullptr;
    STREAM_HANDLE* publisher = nullptr;
    QString channel;
    uint64_t group = 0, epoch = 0, frameId = 0, mediaPts = 0;
    QTimer poll;
    size_t allocations = 0;
    uint32_t revision = 1;
    uint16_t rotation = 90;

    bool receive(uint64_t id, StreamRecord& record, int64_t position = -1) {
        QElapsedTimer elapsed; elapsed.start();
        while (elapsed.elapsed() < 1000) {
            if (gui_stream_pull(id, record, position)) return true;
            QTest::qWait(1);
        }
        DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "desktop test missing record id=%llu", (unsigned long long)id); return false;
    }

    void publish(const QByteArray& video, const QList<QByteArray>& audio = {}, unsigned videoFrames = 1) {
        stream_media_block media{}; media.format = {160, 90, rotation, STREAM_MEDIA_H264, STREAM_MEDIA_OPUS_STEREO, revision};
        mediaPts += 100000;
        media.first_frame_offset = 0; media.video_count = videoFrames;
        for (unsigned i = 0; i < videoFrames; i++) media.video[i] = {++frameId, mediaPts + i * 100000 / videoFrames,
            static_cast<uint32_t>(video.size()), 0, static_cast<uint32_t>(video.size()), STREAM_MEDIA_KEY,
            reinterpret_cast<const uint8_t*>(video.constData())};
        if (!audio.isEmpty()) {
            media.audio_count = audio.size();
            for (unsigned i = 0; i < media.audio_count; i++) media.audio[i] = {mediaPts + i * 20000,
                static_cast<uint32_t>(audio[i].size()), 960, reinterpret_cast<const uint8_t*>(audio[i].constData())};
        }
        uint8_t wire[7080]; size_t length = 0;
        QCOMPARE(stream_media_encode(&media, wire, sizeof(wire), &length), STREAM_OK);
        QCOMPARE(stream_publish_block(publisher, wire, length), STREAM_OK);
    }

private slots:
    void startupDecoderLoad() {
        StreamStartupDecode d;
        StreamStartupDecode::Sample sample{};
        int64_t now = 0, pts = 0;
        auto window = [&](int64_t busy, int64_t advance, int64_t lag) {
            for (int i = 0; i < 20; ++i) {
                now += 50000; pts += advance; d.frame(busy);
                QCOMPARE(d.observe(now, pts, pts + lag, sample), i == 19);
            }
        };
        d.frame(50000);
        QVERIFY(!d.observe(now, pts, 300000, sample));
        window(49000, 33000, 600000); QCOMPARE(d.slowWindows, 1u);
        window(10000, 33000, 900000); QCOMPARE(d.slowWindows, 0u); // Ожидание сети.
        window(49000, 55000, 950000); QCOMPARE(d.slowWindows, 0u); // Быстро разбираем историю.
        window(49000, 50000, 750000); QCOMPARE(d.slowWindows, 0u); // Догоняем.
        window(49000, 33000, 900000); window(49000, 33000, 1100000);
        QCOMPARE(d.slowWindows, 2u); QCOMPARE(sample.count, 20u);
        QVERIFY(!d.observe(now, pts, pts + 100000, sample)); QCOMPARE(d.slowWindows, 0u);
        stream_media_format f{}; f.width = 1920; f.height = 1080; f.video_codec = STREAM_MEDIA_H264;
        const auto h264 = StreamStartupLoad::from(f, 2);
        f.video_codec = STREAM_MEDIA_H265;
        const auto hevc = StreamStartupLoad::from(f, 2);
        QVERIFY(hevc.heavierThan(h264));
        QVERIFY(hevc.heavierThan(StreamStartupLoad::from(f, 1)));
        f.width *= 2; f.height *= 2; f.video_codec = STREAM_MEDIA_H264;
        QVERIFY(StreamStartupLoad::from(f, 2).heavierThan(hevc));
        QVERIFY(h264.heavierThan(StreamStartupLoad::from(f, 0)));
    }

    void startupQueueLatchAndCutoff() {
        StreamLiveStartup gate;
        gate.sinceMs = 100;
        stream_startup_queue sample{};
        sample.handle = 3; sample.peer_epoch = 1; sample.local_epoch = 2;
        sample.peer.ed[0] = 4;
        sample.known = 1; sample.sampled_ms = 99; sample.frames = 4;
        QVERIFY(!gate.observe(sample));
        sample.sampled_ms = 110; sample.known = 0; sample.frames = 0;
        QVERIFY(!gate.observe(sample));
        sample.known = 1; sample.frames = 5;
        QVERIFY(!gate.observe(sample));
        sample.frames = 4;
        QVERIFY(gate.observe(sample));
        sample.frames = 16; sample.known = 0;
        QVERIFY(gate.observe(sample));
        ++sample.handle;
        QVERIFY(!gate.observe(sample));
        sample.known = 1; sample.frames = 3; sample.sampled_ms = 120;
        QVERIFY(gate.observe(sample));

        gate = {}; gate.sinceMs = 100;
        stream_startup_delivery delivery{{}, 0, 8, 8, 7};
        QVERIFY(!gate.observe(delivery));
        delivery.drained = 8; delivery.drained_ms = 99;
        QVERIFY(!gate.observe(delivery));
        delivery.drained_ms = 110;
        QVERIFY(gate.observe(delivery));

        QVERIFY(!StreamLiveStartup::atCutoff(8000, 9000, 10000, 8500, false));
        QVERIFY(!StreamLiveStartup::atCutoff(8000, 9000, 10000, 9500, true));
        QVERIFY(StreamLiveStartup::atCutoff(8000, 9000, 10000, 9500, false));
        QVERIFY(StreamLiveStartup::atCutoff(10000, 10000, 10000, -1, false));
        QVERIFY(!gate.audioTimedOut(1000000, false));
        QVERIFY(!gate.audioTimedOut(2000000, true));
        QVERIFY(!gate.audioTimedOut(2499999, true));
        QVERIFY(gate.audioTimedOut(2500000, true));
        QCOMPARE(gate.audioDeadline, 2500000);
    }

    void lowLatencyVideoClock() {
        QCOMPARE(stream_catchup::tempo(-1), 1000);
        QCOMPARE(stream_catchup::tempo(0), 1000);
        QCOMPARE(stream_catchup::tempo(1), 1200);
        QCOMPARE(stream_catchup::tempo(30000), 1200);
        QCOMPARE(stream_catchup::tempo(30000, true), 1000);
        QCOMPARE(stream_catchup::tempo(30001, true), 1200);
        QCOMPARE(stream_catchup::tempo(90000, true), 1400);
        QCOMPARE(stream_catchup::tempo(150000), 1600);
        QCOMPARE(stream_catchup::tempo(500000), 1600);
        StreamVideoClock clock;
        const int64_t base = 1000000, threshold = 200000;
        clock.observe(base, 200000, threshold); clock.start(base, 0);
        for (int64_t i = 0; i < 6; ++i) {
            const auto pts = i * 1000000 / 60;
            QCOMPARE(clock.position(base + pts), pts);
            QCOMPARE(clock.delay(base + pts, pts + 16667), int64_t(16667));
            QCOMPARE(clock.tempo(base + pts), 1000);
        }
        QCOMPARE(clock.reserve(base + 100000), int64_t(100000));
        clock.observe(base + 100000, 300000, threshold); // RS отдал ещё шесть кадров.
        QCOMPARE(clock.position(base + 100000), int64_t(100000));
        QCOMPARE(clock.tempo(base + 100000), 1000);
        clock.hold(base + 300000, 300000);
        clock.observe(base + 650000, 366666, threshold);
        QCOMPARE(clock.position(base + 650000), int64_t(300000));
        clock.start(base + 650000, 316666); // Первый кадр после фриза, запас ещё далеко не 200 мс.
        QCOMPARE(clock.delay(base + 650000, 333333), int64_t(16667));
        QCOMPARE(clock.tempo(base + 650000), 1000);
        clock.observe(base + 660000, 616666, threshold);
        const auto before = clock.position(base + 660000);
        QCOMPARE(clock.tempo(base + 660000), 1400);
        QCOMPARE(before, int64_t(326666));
        clock.observe(base + 660000, 1000000, threshold);
        QCOMPARE(clock.tempo(base + 660000), StreamVideoClock::maximum);
        QCOMPARE(clock.position(base + 680000) - before, int64_t(32000));
        QCOMPARE(clock.tempo(base + 1200000), 1000);
        QCOMPARE(StreamVideoClock::submitDelay(base + 5000, base, 16667), int64_t(5417));
        QCOMPARE(StreamVideoClock::sharedDelay(100000, 116667, 1000), int64_t(5000));
        QCOMPARE(StreamVideoClock::sharedDelay(116000, 116667, 1100), int64_t(607));
        QCOMPARE(StreamVideoClock::sharedDelay(116667, 116667, 1100), int64_t(0));
        clock.observe(base + 1200000, 2000000, 0);
        QCOMPARE(clock.tempo(base + 1200000), StreamVideoClock::maximum);
    }

    void lowLatencyVideoLag() {
        QVERIFY(StreamVideoLag::enabled(19999));
        QVERIFY(!StreamVideoLag::enabled(20000));
        auto correction = [](std::array<int64_t, 4> offsets) {
            StreamVideoLag lag;
            for (unsigned i = 0; i < 3; ++i) if (lag.update(i + 1, offsets[i])) return int64_t(-1);
            return lag.update(4, offsets[3]);
        };
        QCOMPARE(correction({-5000, -5000, -5000, 15000}), int64_t(0));
        QCOMPARE(correction({-4000, -2000, 3000, 7000}), int64_t(1000));
        QCOMPARE(correction({0, 0, 0, 12000}), int64_t(3000));
        QCOMPARE(correction({4000, 6000, 8000, 10000}), int64_t(7000));
        QCOMPARE(correction({15000, 15000, 15000, 15000}), int64_t(15000));
        StreamVideoLag lag;
        for (int i = 1; i <= 3; ++i) QCOMPARE(lag.update(i, 0), int64_t(0));
        QCOMPARE(lag.update(4, 12000), int64_t(3000));
        QCOMPARE(lag.update(5, -3000), int64_t(0)); // Тот же пик в окне, следующий RGB готов по старому графику.
        QCOMPARE(lag.update(6, 1000), int64_t(1000));
        QCOMPARE(lag.update(8, 9000), int64_t(0));
        QCOMPARE(lag.count, 1u);
        QCOMPARE(lag.update(9, 15001), int64_t(15001));
        QCOMPARE(lag.count, 0u);
    }

    void lowLatencyVideoResume() {
        constexpr int64_t base = 1000000, pts = 20000, deadline = base + pts;
        StreamVideoClock clock;
        clock.observe(base, 0, 0); clock.start(base, 0);
        const auto original = clock;
        clock.hold(base + 10000, 10000); // Прогноз ошибся на 10 мс.
        clock.observe(deadline + 9000, 40000, 0);
        for (int64_t overhead : {0, 4000}) {
            auto resumed = clock;
            const auto now = deadline + 9000 + overhead;
            QCOMPARE(now + original.deadlineOffset(now, pts), deadline);
            resumed.accept(now, original, pts, deadline, 0);
            QVERIFY(!resumed.waiting());
            QCOMPARE(resumed.tempo(now), 1000);
            QCOMPARE(resumed.reserve(now), base + 40000 - now);
            QCOMPARE(now + resumed.delay(now, 40000), base + 40000);
            resumed = clock;
            resumed.accept(now, original, pts, deadline, 3000);
            QCOMPARE(now + resumed.delay(now, 40000), base + 43000);
        }
        clock.accept(deadline + 20000, original, pts, deadline, 16000);
        QCOMPARE(clock.position(deadline + 20000), pts + 4000);
        clock.observe(deadline + 20000, 300000, 0);
        QCOMPARE(clock.tempo(deadline + 20000), StreamVideoClock::maximum);

        auto ahead = original;
        ahead.accept(deadline, ahead, pts, deadline, 5000);
        ahead.observe(deadline + 1000, 40000, 0);
        QCOMPARE(ahead.delay(deadline + 1000, 40000), int64_t(24000));
        QCOMPARE(ahead.position(deadline + 25000), int64_t(40000));
    }

    void lowLatencyVideoCatchupCooldown() {
        constexpr int64_t now = 1000000, target = 20000;
        StreamVideoClock recent, healthy;
        recent.observe(now, target, target); recent.start(now, 0);
        recent.observe(now, target + 150000, target);
        healthy.observe(now, target + 150000, target); healthy.start(now, 0);
        QCOMPARE(recent.tempo(now), 1600);
        QCOMPARE(recent.floorAge(now), int64_t(0));
        QCOMPARE(healthy.floorAge(now), int64_t(-1));
        const auto middle = now + recent.delay(now, 60000);
        QCOMPARE(recent.tempo(middle), 1400);
        const auto at30 = now + recent.delay(now, 120000);
        QCOMPARE(at30 - now, int64_t(86305));
        QCOMPARE(recent.tempo(at30), 1000);
        QCOMPARE(healthy.tempo(at30), 1200);
        QCOMPARE(recent.delay(at30, 130000), int64_t(10000));
        QCOMPARE(healthy.delay(at30, 130000), int64_t(8333));
        QCOMPARE(recent.position(at30 + 10000), int64_t(130000));
        QCOMPARE(healthy.tempo(now + 150000), 1000);

        // Адаптивный запас останавливает догон без скачка PTS и не сбрасывает историю просадки.
        StreamVideoClock protectedClock;
        protectedClock.observe(now, target + 4000, target);
        protectedClock.start(now, 0);
        QCOMPARE(protectedClock.tempo(now), 1200);
        protectedClock.observe(now, target + 4000, target, 4000);
        QCOMPARE(protectedClock.tempo(now), 1000);
        protectedClock.observe(now + 1000, target + 5000, target, 0);
        QCOMPARE(protectedClock.position(now + 1000), int64_t(1000));
        QCOMPARE(protectedClock.tempo(now + 1000), 1000);

        StreamVideoClock paused;
        paused.observe(now, target, target); paused.hold(now, 0);
        paused.observe(now, target + 30000, target);
        paused.start(now + 499999, 0);
        QCOMPARE(paused.tempo(now + 499999), 1000);
        QCOMPARE(paused.tempo(now + 500000), 1200);
        QCOMPARE(paused.delay(now + 499999, 12001), int64_t(10001));
        paused.observe(now + 500001, target + 30000, target + 5000); // Смена цели очищает предыдущую историю.
        QCOMPARE(paused.floorAge(now + 500001), int64_t(-1));
    }

    void frameGraphSampleClockAndMeter() {
        StreamFrameGraph::Schedule clock{1000000};
        QCOMPARE(clock.deadline(), uint64_t(1008333));
        QCOMPARE(clock.advance(1008333), uint64_t(0));
        QCOMPARE(clock.deadline(), uint64_t(1016666));
        QCOMPARE(clock.advance(1051000), uint64_t(4)); // После задержки ни одного искусственного отсчёта.
        QCOMPARE(clock.deadline(), uint64_t(1058333));
        for (unsigned i = 7; i < 120; ++i) QCOMPARE(clock.advance(clock.deadline()), uint64_t(0));
        QCOMPARE(clock.deadline(), uint64_t(2000000));

        auto* a = stream_frame_meter_create(); auto* b = stream_frame_meter_create();
        auto release = qScopeGuard([&] { stream_frame_meter_release(a); stream_frame_meter_release(b); });
        QVERIFY(a && b);
        stream_frame_meter_rx(a, 1000); QCOMPARE(stream_frame_meter_bytes(a), uint64_t(0));
        stream_frame_meter_retain(a); stream_frame_meter_retain(b);
        auto readers = qScopeGuard([&] { stream_frame_meter_release(a); stream_frame_meter_release(b); });
        stream_frame_meter_rx(a, 310); stream_frame_meter_rx(a, 70); stream_frame_meter_rx(b, 23);
        QCOMPARE(stream_frame_meter_bytes(a), uint64_t(380)); QCOMPARE(stream_frame_meter_bytes(b), uint64_t(23));
        stream_frame_meter_mark(a, 33333, 1, 7, STREAM_FRAME_KEY); stream_frame_meter_mark(a, 0, 0, 8, STREAM_FRAME_DELTA);
        stream_frame_mark marks[2]; uint64_t cursor = 0, lost = 0;
        QCOMPARE(stream_frame_meter_read(a, &cursor, 0, marks, 2, &lost), size_t(0));
        QCOMPARE(stream_frame_meter_read(b, &cursor, UINT64_MAX, marks, 2, &lost), size_t(0));
        QCOMPARE(stream_frame_meter_read(a, &cursor, UINT64_MAX, marks, 2, &lost), size_t(2));
        QCOMPARE(marks[0].pts, uint64_t(33333)); QCOMPARE(marks[0].id, uint64_t(1)); QCOMPARE(marks[1].id, uint64_t(0));
        QCOMPARE(marks[0].kind, STREAM_FRAME_KEY);
        QCOMPARE(lost, uint64_t(0));
    }

    void receiverSamplerKeepsRunningWithoutGui() {
        QWidget parent;
        StreamFrameGraph::LocalMarks local;
        std::atomic<int> samples{0};
        const auto pause = [&](int n) {
            std::this_thread::sleep_for(std::chrono::milliseconds(n));
        };
        auto* graph = new StreamFrameGraphWindow(&parent, UINT64_MAX, QStringLiteral("Fixture"), local, [&] {
            if (++samples == 1) pause(60); // Задержка измерителя не порождает серию догоняющих отсчётов.
            return StreamFrameGraphBuffers{};
        });
        auto close = qScopeGuard([&] { delete graph; });
        graph->show();
        QTRY_VERIFY(samples.load() > 2);
        const int before = samples.load();
        pause(150); // Намеренно блокируем GUI, sampler по-прежнему должен снимать точки.
        QVERIFY(samples.load() >= before + 5);
        graph->finish(); QVERIFY(!local.enabled.load());
        const int finished = samples.load();
        pause(40); QCOMPARE(samples.load(), finished);
    }

    void receiverLossDeltas() {
        auto* meter = stream_frame_meter_create(); QVERIFY(meter);
        auto owner = qScopeGuard([&] { stream_frame_meter_release(meter); });
        QVERIFY(!stream_frame_meter_loss_begin(meter, 50));
        stream_frame_meter_retain(meter);
        auto reader = qScopeGuard([&] { stream_frame_meter_release(meter); });
        const auto poll = [&](uint64_t at, std::initializer_list<std::array<uint64_t, 3>> connections) {
            QVERIFY(stream_frame_meter_loss_begin(meter, at));
            for (const auto& c : connections) stream_frame_meter_loss_observe(meter, c[0], c[1], c[2]);
            stream_frame_meter_loss_end(meter);
        };
        poll(100, {{1, 100, 50}, {2, 1, 8}});
        poll(200, {{1, 103, 55}, {1, 103, 55}, {2, 4, 8}});
        poll(300, {{2, 4, 8}, {3, 500, 300}}); // Старое соединение ушло, новое не добавляет накопленные потери.
        poll(400, {{3, 501, 301}});
        poll(500, {{3, 0, 0}}); // Регрессия счётчиков не превращается в огромную дельту.
        poll(600, {});
        poll(700, {{3, 23, 45}}); // Возврат того же объекта после пропуска требует новой базы.
        stream_frame_loss rows[8]; uint64_t cursor = 0, dropped = 0;
        QCOMPARE(stream_frame_meter_loss_read(meter, &cursor, 199, rows, 8, &dropped), size_t(1));
        QCOMPARE(rows[0].previous, uint64_t(0)); QCOMPARE(rows[0].measured, 0u); QCOMPARE(rows[0].connections, 2u);
        QCOMPARE(stream_frame_meter_loss_read(meter, &cursor, UINT64_MAX, rows, 8, &dropped), size_t(6));
        QCOMPARE(rows[0].previous, uint64_t(100)); QCOMPARE(rows[0].at, uint64_t(200));
        QCOMPARE(rows[0].connections, 2u); QCOMPARE(rows[0].measured, 2u);
        QCOMPARE(rows[0].repaired, uint64_t(6)); QCOMPARE(rows[0].unrepaired, uint64_t(5));
        QCOMPARE(rows[1].connections, 2u); QCOMPARE(rows[1].measured, 1u);
        QCOMPARE(rows[1].repaired, uint64_t(0)); QCOMPARE(rows[1].unrepaired, uint64_t(0));
        QCOMPARE(rows[2].repaired, uint64_t(1)); QCOMPARE(rows[2].unrepaired, uint64_t(1));
        QCOMPARE(rows[3].measured, 0u); QCOMPARE(rows[4].connections, 0u); QCOMPARE(rows[5].measured, 0u);
        QCOMPARE(dropped, uint64_t(0));
    }

    void receiverGraphTranslations_data() {
        QTest::addColumn<QString>("language");
        QTest::addColumn<QString>("disclosure");
        QTest::addColumn<QString>("missingLoss");
        QTest::newRow("en") << QStringLiteral("en") << QStringLiteral("Additional graphs") << QStringLiteral("RX losses · No measurement");
        QTest::newRow("ru") << QStringLiteral("ru") << QStringLiteral("Дополнительные графики") << QStringLiteral("Потери при приёме · Нет замера");
    }

    void receiverGraphTranslations() {
        QFETCH(QString, language); QFETCH(QString, disclosure); QFETCH(QString, missingLoss);
        QTranslator translator;
        QVERIFY(translator.load(QStringLiteral(":/translations/chatgui_%1.qm").arg(language)));
        QVERIFY(qApp->installTranslator(&translator));
        auto translation = qScopeGuard([&] { qApp->removeTranslator(&translator); });
        StreamFrameGraph::LocalMarks marks;
        StreamFrameGraphWindow graph(nullptr, UINT64_MAX, QStringLiteral("Fixture"), marks, [] { return StreamFrameGraphBuffers{}; });
        graph.resize(graph.minimumWidth(), 830); graph.show();
        auto* canvas = graph.findChild<QWidget*>(QStringLiteral("streamFrameGraphsCanvas")); QVERIFY(canvas);
        auto* advanced = graph.findChild<QToolButton*>(QStringLiteral("streamFrameGraphsAdvanced")); QVERIFY(advanced);
        auto* values = graph.findChild<QPlainTextEdit*>(QStringLiteral("streamFrameGraphValues")); QVERIFY(values);
        auto* pause = graph.findChild<QPushButton*>(QStringLiteral("streamFrameGraphsPause")); QVERIFY(pause);
        auto* range = graph.findChild<QComboBox*>(QStringLiteral("streamFrameGraphsRange")); QVERIFY(range);
        QCOMPARE(advanced->text(), disclosure); QVERIFY(!advanced->isChecked());
        range->setCurrentIndex(range->findData(30));
        const auto inspect = [&] {
            const QPoint cursor(canvas->width() - 70, 30);
            QMouseEvent move(QEvent::MouseMove, cursor, canvas->mapToGlobal(cursor), Qt::NoButton, Qt::NoButton, Qt::NoModifier);
            QApplication::sendEvent(canvas, &move); return values->toPlainText();
        };
        QTRY_VERIFY(inspect().contains(missingLoss));
        pause->click();
        const int row = advanced->y(), height = canvas->height();
        advanced->click();
        QTRY_VERIFY(canvas->height() > height); QCOMPARE(advanced->y(), row); QVERIFY(pause->isChecked());
        QCOMPARE(range->currentData().toInt(), 30);
        QVERIFY(inspect().contains(missingLoss));
        advanced->click();
        QTRY_COMPARE(canvas->height(), height); QCOMPARE(advanced->y(), row); QVERIFY(pause->isChecked());
    }

    void readyRgbUsesThreeMarkerRows() {
        QWidget parent;
        StreamFrameGraph::LocalMarks marks;
        std::atomic<int> frames{-1};
        std::atomic<unsigned> samples{0};
        auto* graph = new StreamFrameGraphWindow(&parent, UINT64_MAX, QStringLiteral("Fixture"), marks, [&] {
            StreamFrameGraphBuffers sample;
            sample.readyFrames = frames.load();
            ++samples;
            return sample;
        });
        auto close = qScopeGuard([&] { delete graph; });
        graph->show();
        auto* canvas = graph->findChild<QWidget*>(QStringLiteral("streamFrameGraphsCanvas")); QVERIFY(canvas);
        const auto markerRows = [&] {
            const auto image = canvas->grab().toImage();
            QList<int> rows;
            bool previous = false;
            for (int y = 0; y < image.height(); ++y) {
                unsigned hits = 0;
                for (int x = image.width() / 2; x < image.width(); ++x) {
                    if (image.pixel(x, y) == qRgb(192, 87, 190) && ++hits == 3) break;
                }
                if (hits == 3 && !previous) rows.append(y);
                previous = hits == 3;
            }
            return rows;
        };
        QTRY_VERIFY(samples.load() >= 3);
        QVERIFY(markerRows().isEmpty()); // Неизвестный размер очереди не рисуется как ноль.
        frames = 0;
        QTRY_COMPARE(markerRows().size(), 1);
        const auto emptyRow = markerRows().front();
        frames = 2;
        QTRY_COMPARE(markerRows().size(), 2); // Переход 0 -> 2 не рисует отметку в ряду 1.
        const auto fullRow = markerRows().front();
        QVERIFY(fullRow < emptyRow);
        frames = 1;
        QTRY_COMPARE(markerRows().size(), 3);
        const auto rows = markerRows();
        QCOMPARE(rows.front(), fullRow);
        QCOMPARE(rows.back(), emptyRow);
        QVERIFY(std::abs((rows[1] - fullRow) - (emptyRow - rows[1])) <= 1);
    }

    void paintedFrameKindsOnOutputStrip_data() {
        QTest::addColumn<int>("output");
        QTest::addColumn<int>("stage");
        QTest::addColumn<QString>("backlogLabel");
        QTest::newRow("qt") << int(StreamVideoOutput::QtPaint) << int(StreamFrameGraph::Painted) << QStringLiteral("Until paint");
        QTest::newRow("dxgi") << int(StreamVideoOutput::DxgiSubmit) << int(StreamFrameGraph::DxgiSubmitted) << QStringLiteral("Until DXGI submit");
        QTest::newRow("egl") << int(StreamVideoOutput::EglSwap) << int(StreamFrameGraph::EglSwapped) << QStringLiteral("Until EGL swap");
    }

    void paintedFrameKindsOnOutputStrip() {
        QFETCH(int, output); QFETCH(int, stage); QFETCH(QString, backlogLabel);
        QWidget parent;
        StreamFrameGraph::LocalMarks marks;
        auto* graph = new StreamFrameGraphWindow(&parent, UINT64_MAX, QStringLiteral("Fixture"), marks, [output] {
            StreamFrameGraphBuffers sample;
            sample.videoUs = 0; sample.decodeBacklogUs = 525000; sample.paintBacklogUs = 570000;
            sample.pcmUs = 12000;
            sample.output = StreamVideoOutput(output);
            return sample;
        });
        auto close = qScopeGuard([&] { delete graph; });
        graph->show();
        auto* canvas = graph->findChild<QWidget*>(QStringLiteral("streamFrameGraphsCanvas")); QVERIFY(canvas);
        const auto plain = qRgb(105, 160, 185), key = qRgb(224, 180, 34), partial = qRgb(222, 117, 41);
        const auto skipped = qRgb(208, 38, 64);
        marks.add(StreamFrameGraph::Decoded, 100000, 1, {1, STREAM_FRAME_KEY});
        QTest::qWait(110); QVERIFY(graphColorRow(canvas, key) < 0);
        QVERIFY(graphColorRow(canvas, skipped) < 0);
        marks.add(StreamFrameGraph::DecoderSkipped, 100000, 1);
        marks.add(StreamFrameGraph::LocalStage(stage), 116667, 1, {2, STREAM_FRAME_DELTA});
        QTest::qWait(50);
        marks.add(StreamFrameGraph::LocalStage(stage), 133333, 1, {3, STREAM_FRAME_STRIPE_KEY});
        QTest::qWait(50);
        marks.add(StreamFrameGraph::LocalStage(stage), 150000, 1, {4, STREAM_FRAME_KEY});
        QTRY_VERIFY(graphColorRow(canvas, plain) >= 0 && graphColorRow(canvas, partial) >= 0 && graphColorRow(canvas, key) >= 0);
        QTRY_VERIFY(graphColorRow(canvas, skipped) >= 0);
        QVERIFY(graphColorRow(canvas, skipped) < graphColorRow(canvas, key));
        QVERIFY(graphColorRow(canvas, qRgb(210, 105, 47)) < graphColorRow(canvas, skipped)); // Video buffers выше.
        QVERIFY(graphColorRow(canvas, qRgb(37, 163, 126)) > graphColorRow(canvas, key)); // Audio buffers ниже.
        auto* values = graph->findChild<QPlainTextEdit*>(QStringLiteral("streamFrameGraphValues")); QVERIFY(values);
        const auto windowSize = graph->size();
        const auto plotGeometry = canvas->geometry();
        const auto valuesGeometry = values->geometry();
        const QPoint hover(canvas->width() - 70, 30);
        QMouseEvent move(QEvent::MouseMove, hover, canvas->mapToGlobal(hover), Qt::NoButton, Qt::NoButton, Qt::NoModifier);
        QApplication::sendEvent(canvas, &move); // Каждая строка теста проверяет свой график в одной и той же точке.
        QTRY_VERIFY(values->toPlainText().contains(QStringLiteral("Before decode %1").arg(QLocale().toString(525.0, 'f', 2))));
        const auto inspected = values->toPlainText();
        QVERIFY(inspected.contains(backlogLabel + QLatin1Char(' ') + QLocale().toString(570.0, 'f', 2)));
        QEvent leave(QEvent::Leave); QApplication::sendEvent(canvas, &leave);
        QCOMPARE(values->toPlainText(), inspected);
        // И дополнительная строка кадра, и длинные перенесённые значения остаются в собственной области.
        values->setPlainText(inspected + QLatin1Char('\n') + QString(1024, QLatin1Char('W')));
        QTRY_VERIFY(values->verticalScrollBar()->maximum() > 0);
        QApplication::processEvents();
        QCOMPARE(graph->size(), windowSize);
        QCOMPARE(canvas->geometry(), plotGeometry);
        QCOMPARE(values->geometry(), valuesGeometry);
    }

    void videoPlanGap() {
        StreamVideoTrace a, b;
        StreamVideoGap g;
        a.generation = b.generation = 1;
        a.pts = 615752345; a.end = 100000; a.begin = 99478; a.ready = 99000;
        a.frame = 36928; b.frame = 36929;
        b.previousPts = a.pts; b.pts = a.pts + 20051;
        b.count = 4; b.stripes[3].first = 18; b.stripes[3].last = 23; b.stripes[3].index = 135924;
        b.predicted = a.pts + 9953; b.hold = 109953;
        StreamVideoClock clock;
        clock.start(a.end, a.pts);
        const auto original = clock;
        clock.hold(b.hold, b.predicted);
        b.ready = 137927; b.selected = 138000; b.upload = 138214; b.begin = 138345; b.end = 138927;
        b.deadline = b.selected + original.deadlineOffset(b.selected, b.pts);
        QCOMPARE(b.deadline, 120051);
        QVERIFY(g.measure(a, b));
        QCOMPARE(g.index, 15873); QCOMPARE(g.decode, 2003); QCOMPARE(g.forced(), 17876); QCOMPARE(g.dispatch, 204);
        const auto old = g_debug_config.category_levels[DEBUG_CATEGORY_VIDEO];
        debug_set_category_level(DEBUG_CATEGORY_VIDEO, DEBUG_LEVEL_DEBUG);
        videoGaps = videoPrevious = videoCurrent = 0;
        debug_set_log_hook(observeLatencyLog);
        auto restore = qScopeGuard([&] { debug_set_log_hook(nullptr); debug_set_category_level(DEBUG_CATEGORY_VIDEO, old); });
        StreamLatencyReport report;
        report.start(9002, 123);
        report.video(StreamLatencyReport::Gpu, a); report.video(StreamLatencyReport::Gpu, b);
        report.stop();
        QCOMPARE(videoGaps.load(), 1u); QCOMPARE(videoPrevious.load(), 1u); QCOMPARE(videoCurrent.load(), 1u);

        // Ранний прогноз и длительное ожидание готового RGB не сдвинули реальный срок.
        b.stripes[3].index = 108000; b.ready = 110000; b.selected = b.deadline;
        b.upload = b.begin = b.deadline + 200;
        QVERIFY(g.measure(a, b)); QCOMPARE(g.forced(), 0); QCOMPARE(g.dispatch, 0);
        // Блокировки до +5 и +8 мс перекрываются. Минимальный интервал продлевает ожидание до +12 мс.
        a.end = b.deadline + 8000; b.minimum = b.deadline + 12000; b.ready = b.deadline + 5000;
        b.selected = b.minimum + 2000; b.upload = b.selected + 200; b.begin = b.upload + 1000;
        b.gpuWait = 3000; b.retries = 1;
        QVERIFY(g.measure(a, b)); QCOMPARE(g.previous, 8000); QCOMPARE(g.minimum, 4000);
        QCOMPARE(g.decode, 0); QCOMPARE(g.gpu, 3000); QCOMPARE(g.forced(), 15000);
        ++b.generation; QVERIFY(!g.measure(a, b));
        --b.generation; b.previousPts = -1; QVERIFY(!g.measure(a, b));
    }

    void latencyReport() {
        using R = StreamLatencyReport;
        auto level = g_debug_config.category_levels[DEBUG_CATEGORY_STREAM];
        debug_set_category_level(DEBUG_CATEGORY_STREAM, DEBUG_LEVEL_DEBUG);
        debug_set_log_hook(observeLatencyLog);
        auto restoreLog = qScopeGuard([&] { debug_set_log_hook(nullptr); debug_set_category_level(DEBUG_CATEGORY_STREAM, level); });
        R report;
        report.start(9001, 123);
        const uint64_t now = stream_latency_now();
        stream_latency_sample data{};
        data.generation = 1; data.pts = 1000000; data.source = {100000, 700, 500, 300, 400, 60, 1};
        data.ready_mono = now - 2400; data.ready_unix = 101000;
        data.decode_begin = now - 1900; data.decoded = now - 1700; data.prepared = now - 1400; data.written = now - 1000; data.output = now;
        report.sample(R::AudioDevice, data);
        report.sample(R::Renderer, data);
        stream_telemetry route{};
        route.count = 1; route.rows[0].node.ed[0] = 1;
        route.rows[0].rtt_min_us = 3100; route.rows[0].rtt_max_us = 7400; route.rows[0].jitter_us = 600;
        route.rows[0].flags = STREAM_TELEMETRY_JITTER | STREAM_TELEMETRY_ORDER_KNOWN | STREAM_TELEMETRY_ORDERED | STREAM_TELEMETRY_LOSS;
        route.rows[0].loss_permille = 14;
        stream_address viewer{}; viewer.ed[0] = 2;
        report.path(route, viewer);
        for (unsigned i = 0; i < 5; ++i) report.event(R::AudioDevice, {STREAM_LATENCY_UNDERRUN, now + i, 0, 0, 0, 0, 2});
        report.event(R::AudioDevice, {STREAM_LATENCY_AUDIO_RECOVERED, now + 5, 4000, now, now + 4, 192, 2});
        report.event(R::Decoder, {STREAM_LATENCY_GAP, now, 0, 0, 0, 0, STREAM_GAP});
        report.event(R::Renderer, {STREAM_LATENCY_STREAM_RECOVERED, now + 10, 10, 0, 0, 0, 0});
        QTRY_COMPARE(report.snapshot(R::Audio, stream_latency_now()).us[R::Total], 5300);
        QCOMPARE(report.snapshot(R::Audio, stream_latency_now()).us[R::DecodeWait], 500);
        stream_latency_sample local{};
        local.generation = 1; local.ready_mono = now - 9000; local.written = now - 2000; local.output = now + 100;
        local.output_estimated = 1;
        report.sample(R::AudioDevice, local);
        auto unknown = local; unknown.written = now + 200; unknown.output = 0;
        report.sample(R::AudioDevice, unknown);
        auto trace = report.audioTrace(now);
        QCOMPARE(trace.points.size(), size_t(1)); // Будущий выход не рисуется.
        QTRY_COMPARE(report.audioTrace(now + 300).points.size(), size_t(3));
        trace = report.audioTrace(now + 300);
        QCOMPARE(trace.points[0].delayUs, 2400);
        QCOMPARE(trace.points[1].delayUs, 9100); QVERIFY(trace.points[1].estimated);
        QCOMPARE(trace.points[2].delayUs, -1);
        QCOMPARE(trace.gaps.size(), size_t(5)); // Сетевой GAP не означает недобор на аудиовыходе.
        QCOMPARE(report.snapshot(R::Audio, stream_latency_now()).us[R::Total], 5300); // Локальные метки не затирают сквозной замер.
        QTRY_COMPARE(latencyUnderrun.load(), 1u);
        QTRY_COMPARE(latencyRecovery.load(), 1u);
        QTRY_COMPARE(latencyGap.load(), 1u);
        QTRY_COMPARE(latencyStreamRecovery.load(), 1u);
        QCOMPARE(latencySummary.load(), 0u);
        report.path(route, viewer);
        report.stop();
        QCOMPARE(latencyRepeat.load(), 1u);
        QCOMPARE(latencySummary.load(), 1u);
        QCOMPARE(latencyPathSummary.load(), 1u);
        report.reset(R::Audio, 2);
        QCOMPARE(report.audioTrace(now + 300).gaps.size(), size_t(5));
        QVERIFY(report.audioTrace(now + R::AudioTraceUs + 301).points.empty());
        QCOMPARE(report.snapshot(R::Audio, stream_latency_now()).us[R::Total], -1);
        QCOMPARE(report.snapshot(R::Video, stream_latency_now()).us[R::Total], 5300);
    }

    void audioDelayCurrentBeforeFirstOutput() {
        using R = StreamLatencyReport;
        R report; report.start(9002, 1);
        const auto now = stream_latency_now();
        stream_latency_sample earlier{};
        earlier.generation = 1; earlier.ready_mono = now - 10000; earlier.written = now; earlier.output = now + 30000;
        earlier.output_estimated = 1;
        auto later = earlier; later.output = now + 90000;
        report.sample(R::AudioDevice, later); report.sample(R::AudioDevice, earlier);
        report.stop(); // Оба замера доставлены. Проецируем снимок на разные моменты выхода.

        const auto startup = report.audioTrace(now);
        QVERIFY(startup.points.empty());
        QCOMPARE(startup.current.delayUs, 40000); QCOMPARE(startup.current.at, earlier.output); QVERIFY(startup.current.estimated);
        const auto playing = report.audioTrace(later.output);
        QCOMPARE(playing.points.size(), size_t(2)); QCOMPARE(playing.current.delayUs, 100000);
        const auto stale = report.audioTrace(now + 3000000);
        QCOMPARE(stale.points.size(), size_t(2)); QCOMPARE(stale.current.delayUs, -1);
        report.reset(R::Audio, 2);
        QCOMPARE(report.audioTrace(now).current.delayUs, -1);
        QCOMPARE(report.audioTrace(later.output).current.delayUs, -1);
    }

    void mixedPcmTargetFollowsActualOutput() {
        using O = SoundManager::StreamOutput;
        using R = SoundManager::StreamRender;
        QCOMPARE(R::pcmTarget(O::Unknown, 0, 0, 60), 0u);
        QCOMPARE(R::pcmTarget(O::WaveRt, 48, 0, 60), 60u);
        QCOMPARE(R::pcmTarget(O::Alsa, 48, 480, 60), 480u);
        QCOMPARE(R::pcmTarget(O::WaveRt, 96, 0, 60), 120u);
        for (auto selected : {1920u, 480u, 0u, 480u, 1920u}) {
            QCOMPARE(R::pcmTarget(O::Wasapi, 480, selected, 60), 0u);
            QCOMPARE(R::pcmTarget(O::System, 480, selected, 60), 0u);
        }
    }

    void sharedPlaybackSwitch() {
        using Preference = StreamPlaybackPreference;
        QWidget parent;
        auto* reserve = streamPlaybackReserveBox(&parent); auto* otherReserve = streamPlaybackReserveBox(&parent);
        auto* audioReserve = streamPlaybackReserveBox(&parent, true); auto* otherAudioReserve = streamPlaybackReserveBox(&parent, true);
        auto* first = streamPlaybackSwitch(&parent, reserve, audioReserve);
        auto* second = streamPlaybackSwitch(&parent, otherReserve, otherAudioReserve);
        streamPlaybackModeChanged(Preference::Automatic, false); QVERIFY(!first->isChecked() && !second->isChecked());
        QVERIFY(!reserve->isEnabled() && !otherReserve->isEnabled() && !audioReserve->isEnabled() && !otherAudioReserve->isEnabled());
        QCOMPARE(audioReserve->currentData().toUInt(), 0u);
        QCOMPARE(streamPlaybackAudioTargetMs(), 0u);
        auto saved = Preference::Automatic;
        streamModeSave = [&](Preference mode) { saved = mode; return true; };
        auto restore = qScopeGuard([&] {
            reserve->setCurrentIndex(0); audioReserve->setCurrentIndex(audioReserve->findData(streamPlaybackDefaultAudioExtraMs));
            streamModeSave = {}; streamPlaybackModeChanged(Preference::Automatic, false);
        });
        const std::array<unsigned, 9> presets{0, 5, 10, 25, 50, 100, 200, 400, 800};
        QCOMPARE(reserve->count(), int(presets.size()));
        for (int i = 0; i < reserve->count(); ++i) QCOMPARE(reserve->itemData(i).toUInt(), presets[i]);
        const QImage off = second->grab().toImage();
        second->setSourceDefault(true);
        QVERIFY(!first->isChecked() && second->isChecked());
        QVERIFY(!reserve->isEnabled() && otherReserve->isEnabled() && !audioReserve->isEnabled() && otherAudioReserve->isEnabled());
        QCOMPARE(saved, Preference::Automatic);
        QVERIFY(!streamPlaybackLowLatency(false) && streamPlaybackLowLatency(true));
        QTest::keyClick(second, Qt::Key_Space); QVERIFY(!first->isChecked() && !second->isChecked());
        QCOMPARE(saved, Preference::LowGlitches); QVERIFY(!streamPlaybackLowLatency(true));
        QTest::mouseClick(first, Qt::LeftButton, Qt::NoModifier, QPoint(first->width() - 2, first->height() / 2));
        QCOMPARE(saved, Preference::LowLatency);
        QVERIFY(streamPlaybackLowLatency(false) && first->isChecked() && second->isChecked());
        QVERIFY(reserve->isEnabled() && otherReserve->isEnabled());
        for (auto ms : presets) {
            reserve->setCurrentIndex(reserve->findData(ms));
            QCOMPARE(streamPlaybackExtraMs.load(), ms); QCOMPARE(otherReserve->currentData().toUInt(), ms);
        }
        const std::array<unsigned, 5> audioPresets{0, 10, 20, 40, 80};
        QCOMPARE(audioReserve->count(), int(audioPresets.size()));
        for (unsigned ms : audioPresets) {
            audioReserve->setCurrentIndex(audioReserve->findData(ms));
            QCOMPARE(otherAudioReserve->currentData().toUInt(), ms);
            QCOMPARE(streamPlaybackAudioTargetMs(), 800u + ms);
            QCOMPARE(reserve->currentData().toUInt(), 800u);
        }
        QVERIFY(second->grab().toImage() != off);
    }
#ifdef TEST_NULL_AUDIO
    void cleanup() { testWaitingLive = false; }
#endif
    void initTestCase() {
        debug_config_init(); debug_set_level(DEBUG_LEVEL_WARN); debug_set_category_level(DEBUG_CATEGORY_STREAM, DEBUG_LEVEL_INFO);
        if (qEnvironmentVariableIsSet("UTUN_TEST_DEBUG")) {
            debug_set_category_level(DEBUG_CATEGORY_DEBUG, DEBUG_LEVEL_DEBUG);
            debug_set_category_level(DEBUG_CATEGORY_STREAM, DEBUG_LEVEL_TRACE);
            debug_set_category_level(DEBUG_CATEGORY_VIDEO, DEBUG_LEVEL_TRACE);
        }
        if (qEnvironmentVariableIsSet("UTUN_TEST_ETCP")) debug_set_category_level(DEBUG_CATEGORY_ETCP, DEBUG_LEVEL_DEBUG);
        debug_set_category_level(DEBUG_CATEGORY_SYS, DEBUG_LEVEL_ERROR);
        allocations = u_get_allocated_count(); ua = uasync_create(); QVERIFY(ua);
        // Окна плеера подключают звук при создании. В приложении микшер заранее запускает MainWindow.
        QVERIFY(SoundManager::instance()->init());
        QByteArray config = "[global]\nauto_sockets=no\n[chatserver]\nstorage_autoload=0\nmember_files_enabled=0\n";
        const auto address = qgetenv("UTUN_TEST_STREAM_BIND");
        if (address.isEmpty()) config += "group_autoconnect=0\n";
        else {
            config += "group_autoconnect=1\n[ntp]\nenabled=no\n[allowed_keys]\nallow_all=1\n[server:direct]\naddr=";
            config += address + ":0\ntype=public\ntransport=udp\n";
        }
        inst = utun_instance_create_from_str(ua, config.constData());
        QVERIFY(inst); QCOMPARE(utun_core_start(inst), 0); QCOMPARE(chat_service_start(inst), 0);
        chat_event_set_handler(inst, sourceEvent);
        connect(&poll, &QTimer::timeout, this, [this, network = !address.isEmpty()] { uasync_poll(ua, network ? 1 : 0); });
        poll.start(address.isEmpty() ? 1 : 0);
        if (!address.isEmpty() && qEnvironmentVariableIsSet("UTUN_TEST_STREAM_JOIN")) {
            uasync_mark_running(ua);
            QFile invite(qEnvironmentVariable("UTUN_TEST_STREAM_JOIN"));
            QVERIFY(invite.open(QIODevice::ReadOnly));
            const auto link = invite.readAll().trimmed(); invite.close();
            QCOMPARE(chat_sync_join_link(inst, 1, link.constData(), link.size()), 0);
            QTRY_VERIFY_WITH_TIMEOUT(!networkChannel.isEmpty(), 20000);
            channel = QString::fromLatin1(networkChannel);
            group = topo_groups_channel_slot(inst->topo_groups, networkChannel.constData());
            QVERIFY(group); QVERIFY(gui_stream_watch(channel)); QVERIFY(gui_stream_attach(inst));
            return;
        }
        chat_core_create_channel_auto(inst, "Stream test");
        sqlite3_stmt* statement = nullptr;
        QCOMPARE(sqlite3_prepare_v2(chat_core_get_db(inst), "SELECT channel_id FROM channels LIMIT 1", -1, &statement, nullptr), SQLITE_OK);
        QCOMPARE(sqlite3_step(statement), SQLITE_ROW);
        channel = QString::fromUtf8(reinterpret_cast<const char*>(sqlite3_column_text(statement, 0)));
        group = topo_groups_channel_slot(inst->topo_groups, qPrintable(channel));
        sqlite3_finalize(statement); QVERIFY(group);
        QVERIFY(gui_stream_watch(channel));
        QVERIFY(gui_stream_attach(inst)); uasync_mark_running(ua);
    }

    void phoneStopsViewerAsynchronously() {
        StreamPlayerWindow viewer(channel, testPeerKey(inst), 1, "Phone release");
        viewer.show();
        viewer.stopAsync(); viewer.stopAsync();
        QVERIFY(!viewer.isVisible());
        QTRY_VERIFY_WITH_TIMEOUT(viewer.released(), 3000);
        viewer.stop(); // Повтор после join-worker безопасен; деструктор больше не ждёт decoder.
    }

    void nativeEglResizeKeepsFrame() {
#if defined(HAVE_STREAM_GPU_OUTPUT) && !defined(_WIN32)
        if (QGuiApplication::platformName() != QStringLiteral("xcb")) QSKIP("Native X11 EGL required");
        std::unique_ptr<xcb_connection_t, decltype(&xcb_disconnect)> x(xcb_connect(nullptr, nullptr), &xcb_disconnect);
        QVERIFY(x && !xcb_connection_has_error(x.get()));
        const auto* screen = xcb_setup_roots_iterator(xcb_get_setup(x.get())).data;
        const auto host = xcb_generate_id(x.get());
        const uint32_t attrs[]{screen->black_pixel, 1};
        const auto check = [&](xcb_void_cookie_t cookie) {
            std::unique_ptr<xcb_generic_error_t, decltype(&std::free)> error(xcb_request_check(x.get(), cookie), &std::free);
            return !error && !xcb_connection_has_error(x.get());
        };
        StreamGpuViewport view{host, 150, 100, true, 0, 0, 0, true};
        QVERIFY(check(xcb_create_window_checked(x.get(), screen->root_depth, host, screen->root, 10, 10, view.width, view.height, 0,
            XCB_WINDOW_CLASS_INPUT_OUTPUT, screen->root_visual, XCB_CW_BACK_PIXEL | XCB_CW_OVERRIDE_REDIRECT, attrs)));
        QVERIFY(check(xcb_map_window_checked(x.get(), host)));
        StreamGpuOutput gpu(0);
        const auto surface = gpu.configure(view);
        if (surface == StreamGpuOutput::Surface::Error && qEnvironmentVariableIsEmpty("UTUN_REQUIRE_GPU_OUTPUT"))
            QSKIP("No usable hardware EGL output");
        QCOMPARE(surface, StreamGpuOutput::Surface::Ready);
        std::unique_ptr<xcb_query_tree_reply_t, decltype(&std::free)> tree(
            xcb_query_tree_reply(x.get(), xcb_query_tree(x.get(), host), nullptr), &std::free);
        QVERIFY(tree); QCOMPARE(xcb_query_tree_children_length(tree.get()), 1);
        const auto child = xcb_query_tree_children(tree.get())[0];
        const auto childRect = [&] {
            std::unique_ptr<xcb_get_geometry_reply_t, decltype(&std::free)> rect(
                xcb_get_geometry_reply(x.get(), xcb_get_geometry(x.get(), child), nullptr), &std::free);
            return rect ? QRect(rect->x, rect->y, rect->width, rect->height) : QRect();
        };
        const auto centerPixel = [&] {
            const auto request = xcb_get_image(x.get(), XCB_IMAGE_FORMAT_Z_PIXMAP, child, view.width / 2, view.height / 2, 1, 1, UINT32_MAX);
            std::unique_ptr<xcb_get_image_reply_t, decltype(&std::free)> image(xcb_get_image_reply(x.get(), request, nullptr), &std::free);
            if (!image || xcb_get_image_data_length(image.get()) < 3) return QColor();
            const auto* bgr = xcb_get_image_data(image.get());
            return QColor(bgr[2], bgr[1], bgr[0]);
        };
        const QColor visible(192, 192, 192);
        const std::vector<uint32_t> bgra(view.width * view.height, visible.rgb());
        QVERIFY(gpu.upload(reinterpret_cast<const uint8_t*>(bgra.data()), view.width, view.height, view.width * 4, 0));
        QCOMPARE(gpu.present(view, true), StreamGpuOutput::Result::Submitted);
        QTRY_COMPARE_WITH_TIMEOUT(centerPixel(), visible, 1000);
        for (const auto& size : {QSize(230, 160), QSize(106, 80), QSize(172, 132)}) {
            auto requested = view; requested.width = size.width(); requested.height = size.height();
            // Снимок GUI может прийти и раньше, и позже фактического ConfigureNotify.
            QCOMPARE(gpu.configure(requested), StreamGpuOutput::Surface::Ready);
            QCOMPARE(childRect(), QRect(0, 0, view.width, view.height));
            const uint32_t dimensions[]{uint32_t(size.width()), uint32_t(size.height())};
            QVERIFY(check(xcb_configure_window_checked(x.get(), host, XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT, dimensions)));
            const auto updateNative = [&] { return gpu.configure(view) == StreamGpuOutput::Surface::Ready ? childRect() : QRect(); };
            QTRY_COMPARE_WITH_TIMEOUT(updateNative(), QRect(QPoint(), size), 1000);
            view = requested;
            QCOMPARE(centerPixel(), visible); // Намеренно до Present для нового размера.
            QVERIFY(gpu.needsRedraw()); QTRY_VERIFY_WITH_TIMEOUT(gpu.ready(), 1000);
            QCOMPARE(gpu.present(view, false), StreamGpuOutput::Result::Submitted);
            QTRY_COMPARE_WITH_TIMEOUT(centerPixel(), visible, 1000);
        }
#else
        QSKIP("EGL backend not built");
#endif
    }

    void nativeGpuCadence_data() {
        QTest::addColumn<bool>("low");
        QTest::addColumn<bool>("striped");
        QTest::newRow("low-latency") << true << false;
        QTest::newRow("low-glitches") << false << false;
        QTest::newRow("four-stripes-and-mode-switch") << true << true;
    }

    void nativeGpuCadence() {
#ifdef HAVE_STREAM_GPU_OUTPUT
        const bool expectQt = qEnvironmentVariableIntValue("UTUN_EXPECT_QT_OUTPUT");
#ifdef _WIN32
        const bool nativePlatform = QGuiApplication::platformName() == QStringLiteral("windows");
#else
        const bool nativePlatform = QGuiApplication::platformName() == QStringLiteral("xcb");
#endif
        if (!nativePlatform && !expectQt) QSKIP("Interactive native GPU desktop required");
        QFETCH(bool, low); QFETCH(bool, striped);
        const auto previousMode = streamPlaybackPreference.load();
        const auto previousReserve = streamPlaybackExtraMs.exchange(0);
        streamPlaybackModeChanged(low ? StreamPlaybackPreference::LowLatency : StreamPlaybackPreference::LowGlitches, false);
        const auto level = g_debug_config.category_levels[DEBUG_CATEGORY_VIDEO];
        debug_set_category_level(DEBUG_CATEGORY_VIDEO, DEBUG_LEVEL_TRACE);
        gpuSubmissions = 0; gpuGlitchesSubmissions = 0; gpuStarts = 0; gpuFallback = false; gpuSoftwareRejected = false; outputViewerId = 0;
        debug_set_log_hook(observeGpuOutput);
        auto restore = qScopeGuard([&] {
            debug_set_log_hook(nullptr); debug_set_category_level(DEBUG_CATEGORY_VIDEO, level);
            streamPlaybackExtraMs = previousReserve; streamPlaybackModeChanged(previousMode, false);
        });
        const auto* codec = avcodec_find_encoder_by_name("libx264"); QVERIFY(codec);
        AVCodecContext* encoder = avcodec_alloc_context3(codec);
        AVFrame* raw = av_frame_alloc(); AVPacket* packet = av_packet_alloc();
        auto freeCodec = qScopeGuard([&] { avcodec_free_context(&encoder); av_frame_free(&raw); av_packet_free(&packet); });
        QVERIFY(encoder && raw && packet);
        encoder->width = 160; encoder->height = striped ? 32 : 90; encoder->pix_fmt = AV_PIX_FMT_YUV420P;
        encoder->time_base = {1, 60}; encoder->max_b_frames = 0;
        AVDictionary* options = nullptr; av_dict_set(&options, "preset", "ultrafast", 0); av_dict_set(&options, "tune", "zerolatency", 0);
        const int opened = avcodec_open2(encoder, codec, &options); av_dict_free(&options); QCOMPARE(opened, 0);
        raw->width = encoder->width; raw->height = encoder->height; raw->format = encoder->pix_fmt; QCOMPARE(av_frame_get_buffer(raw, 32), 0);
        for (int p = 0; p < 3; ++p) for (int y = 0; y < (p ? raw->height / 2 : raw->height); ++y)
            std::memset(raw->data[p] + y * raw->linesize[p], p ? 128 : 110, p ? 80 : 160);
        raw->pts = 0; QCOMPARE(avcodec_send_frame(encoder, raw), 0); QCOMPARE(avcodec_receive_packet(encoder, packet), 0);
        QByteArray video(4, '\0'); video.append(reinterpret_cast<const char*>(packet->data), packet->size);
        if (publisher) { QCOMPARE(stream_publish_finish(publisher), STREAM_OK); stream_close(publisher); publisher = nullptr; }
        stream_parameters direct{}; direct.n = 1; direct.block_size = STREAM_DIRECT_SIZE;
        QCOMPARE(stream_publish_open(inst, group, striped ? &direct : nullptr, &publisher), STREAM_OK);
        QCOMPARE(stream_publish_set_audio_enabled(publisher, 0), STREAM_OK);
        stream_info info{}; QCOMPARE(stream_get_info(publisher, &info), STREAM_OK);
        StreamPlayerWindow window(channel, testPeerKey(inst), info.descriptor.source_epoch, "Native cadence");
        auto stopViewer = qScopeGuard([&] { window.stopAsync(); QTest::qWait(20); });
        QSignalSpy painted(&window, &StreamPlayerWindow::framePresented);
        window.show();
        auto publishBatch = [&] {
            if (!striped) { publish(video, {}, 6); return; }
            mediaPts += 100000;
            for (unsigned i = 0; i < 6; ++i) {
                stream_media_block media{};
                media.format = {160, 128, 90, STREAM_MEDIA_H264, 0, 1, 4, {32, 64, 96}};
                media.video_count = 4;
                ++frameId;
                const auto size = uint32_t(video.size());
                for (unsigned s = 0; s < 4; ++s) media.video[s] = {frameId, mediaPts + i * 100000 / 6, size, 0, size,
                    STREAM_MEDIA_KEY, reinterpret_cast<const uint8_t*>(video.constData()), uint8_t(s)};
                std::array<uint8_t, STREAM_DIRECT_SIZE> wire{}; size_t length = 0;
                QCOMPARE(stream_media_encode(&media, wire.data(), wire.size(), &length), STREAM_OK);
                QCOMPARE(stream_publish_block(publisher, wire.data(), length), STREAM_OK);
            }
        };
        for (int i = 0; i < 20; ++i) { publishBatch(); QTest::qWait(10); }
        if (striped) {
            // Первые пачки имитируют догоняемую историю: после старта должна появляться и новая DATA.
            QTRY_VERIFY_WITH_TIMEOUT(gpuSubmissions.load() || painted.count() || (!expectQt && gpuFallback.load()), 5000);
            if (expectQt || !gpuFallback) for (int i = 0; i < 6; ++i) { publishBatch(); QTest::qWait(10); }
        }
        QTRY_VERIFY_WITH_TIMEOUT(gpuSubmissions.load() >= 5 || gpuFallback.load(), 3500);
        std::unique_ptr<stream_video_output_meter, decltype(&stream_video_output_meter_release)>
            output(gui_stream_video_output_meter(outputViewerId.load()), &stream_video_output_meter_release);
        if (expectQt) {
            QVERIFY(gpuFallback);
#ifndef _WIN32
            QCOMPARE(gpuSoftwareRejected.load(), nativePlatform);
#endif
            QTRY_VERIFY_WITH_TIMEOUT(painted.count() >= 3, 3000);
            QCOMPARE(gpuSubmissions.load(), 0u);
            QVERIFY(output);
            QTRY_VERIFY_WITH_TIMEOUT(stream_video_output_meter_collect(output.get(), stream_latency_now(), 1).pts_us >= 0, 1000);
            window.hide();
            QCOMPARE(stream_video_output_meter_collect(output.get(), stream_latency_now(), 1).pts_us, int64_t(-1));
            window.stopAsync(); QTRY_VERIFY_WITH_TIMEOUT(window.released(), 3000);
            return;
        }
        if (gpuFallback && qEnvironmentVariableIsEmpty("UTUN_REQUIRE_GPU_OUTPUT")) QSKIP("No usable hardware GPU output");
        QVERIFY2(!gpuFallback, "The hardware output fell back to Qt");
        QVERIFY(output);
        QVERIFY(stream_video_output_meter_collect(output.get(), stream_latency_now(), 1).pts_us >= 0);
#ifndef _WIN32
        auto* render = window.findChild<VideoRenderWidget*>(); QVERIFY(render);
        std::unique_ptr<xcb_connection_t, decltype(&xcb_disconnect)> x(xcb_connect(nullptr, nullptr), &xcb_disconnect);
        QVERIFY(x && !xcb_connection_has_error(x.get()));
        // Qt может снимать корень XWayland вместо окна. Читаем пиксель видеоповерхности из X11 напрямую.
        const auto hasVideoAt = [&](QPoint position) {
            const auto pt = position * render->devicePixelRatioF();
            const auto request = xcb_get_image(x.get(), XCB_IMAGE_FORMAT_Z_PIXMAP, xcb_drawable_t(render->winId()),
                pt.x(), pt.y(), 1, 1, UINT32_MAX);
            std::unique_ptr<xcb_get_image_reply_t, decltype(&std::free)> reply(xcb_get_image_reply(x.get(), request, nullptr), &std::free);
            if (!reply || xcb_get_image_data_length(reply.get()) < 3) return false;
            const auto* rgb = xcb_get_image_data(reply.get());
            return std::all_of(rgb, rgb + 3, [](uint8_t v) { return v > 95 && v < 125; });
        };
        const auto hasVideo = [&] { return hasVideoAt(render->rect().center()); };
        QTRY_VERIFY_WITH_TIMEOUT(hasVideo(), 2500);
        const QSize initial = window.size();
        for (int step : {12, 24, 36, 24, 12, 0}) {
            window.resize(initial + QSize(step, step)); QTest::qWait(16);
            QVERIFY(hasVideo());
        }
#endif
        auto* stats = window.findChild<QPushButton*>(QStringLiteral("streamStatisticsToggle")); QVERIFY(stats);
        stats->setChecked(true); window.resize(980, 560);
        QTest::qWait(60);
        poll.stop(); // Protocol callbacks continue on another thread while only the GUI is stalled.
        std::atomic<bool> polling{true};
        std::thread core([&] { while (polling) uasync_poll(ua, 10); });
        const auto before = gpuSubmissions.load();
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        const auto during = gpuSubmissions.load() - before;
        polling = false; core.join(); poll.start(1);
        qInfo("Native GPU mode=%s submissions during 100 ms GUI stall=%u", low ? "low_latency" : "low_glitches", during);
        QVERIFY(during >= 3);
        if (striped) {
            streamPlaybackModeChanged(StreamPlaybackPreference::LowGlitches, false);
            for (int i = 0; i < 9; ++i) { publishBatch(); QTest::qWait(10); }
            QTRY_VERIFY_WITH_TIMEOUT(gpuGlitchesSubmissions.load() >= 3, 3000);
            QCOMPARE(gpuStarts.load(), 1u); QVERIFY(!gpuFallback);
        }
#ifndef _WIN32
        stats->setChecked(false);
        auto* fullscreen = window.findChild<QPushButton*>(QStringLiteral("streamFullscreen")); QVERIFY(fullscreen);
        const auto surfaceId = render->winId();
        const QSize oriented = striped ? QSize(128, 160) : rotation == 90 || rotation == 270 ? QSize(90, 160) : QSize(160, 90);
        const auto area = render->physicalViewportSize();
        const double matchWidth = double(area.width()) / oriented.width(), matchHeight = double(area.height()) / oriented.height();
        const auto center = render->rect().center();
        zoomVideo(*render, 12000, center);
        QVERIFY(std::abs(render->physicalZoom() - std::min(matchWidth, matchHeight)) < 1e-8);
        const QPoint fittedEdge = matchWidth < matchHeight ? QPoint(2, center.y()) : QPoint(center.x(), 2);
        QTRY_VERIFY_WITH_TIMEOUT(hasVideoAt(fittedEdge), 2500);
        fullscreen->click();
        QTRY_VERIFY_WITH_TIMEOUT(window.isFullScreen() && hasVideo(), 2500);
        QTRY_COMPARE(render->geometry(), window.rect());
        QCOMPARE(render->winId(), surfaceId);
        QVERIFY(render->upscaleToFit());
        const auto fullArea = render->size();
        const bool fullWidth = double(fullArea.width()) / oriented.width() < double(fullArea.height()) / oriented.height();
        const QPoint fullEdge = fullWidth ? QPoint(2, fullArea.height() / 2) : QPoint(fullArea.width() / 2, 2);
        QTRY_VERIFY_WITH_TIMEOUT(hasVideoAt(fullEdge), 2500);
        zoomVideo(*render, 12000, render->rect().center());
        QTRY_VERIFY_WITH_TIMEOUT(hasVideoAt(QPoint(2, 2)), 2500);
        if (low && !striped) {
            auto* panel = window.findChild<QWidget*>(QStringLiteral("streamPlayerControlsArea")); QVERIFY(panel);
            auto* idle = window.findChild<QTimer*>(QStringLiteral("streamFullscreenIdle")); QVERIFY(idle);
            idle->setInterval(400);
            const auto fullCenter = render->rect().center();
            auto* input = render->windowHandle(); QVERIFY(input);
            QTest::mouseMove(input, fullCenter);
            QTRY_VERIFY(panel->isHidden()); QCOMPARE(render->cursor().shape(), Qt::BlankCursor);
            QTest::mouseClick(input, Qt::LeftButton, Qt::NoModifier, fullCenter);
            QTRY_VERIFY(panel->isVisible()); QVERIFY(window.isFullScreen());
            QTest::mouseClick(input, Qt::LeftButton, Qt::NoModifier, fullCenter);
        } else fullscreen->click();
        QTRY_VERIFY_WITH_TIMEOUT(!window.isFullScreen() && !render->upscaleToFit(), 2500);
        QTest::qWait(80); // Resize и перерисовка нативной поверхности приходят отдельно от смены оконного режима.
        QTRY_VERIFY_WITH_TIMEOUT(hasVideo(), 2500);
        QCOMPARE(render->winId(), surfaceId);
        QVERIFY(std::abs(render->physicalZoom() - std::min(matchWidth, matchHeight)) < 1e-8);
        QVERIFY(!gpuFallback);
#endif
        window.hide();
        QCOMPARE(stream_video_output_meter_collect(output.get(), stream_latency_now(), 1).pts_us, int64_t(-1));
        window.stopAsync(); QTRY_VERIFY_WITH_TIMEOUT(window.released(), 3000);
#else
        QSKIP("Native GPU backend not built");
#endif
    }

    void zoomNativeAndFrameUpdates() {
        VideoRenderWidget view(nullptr, true); view.resize(200, 150); view.show();
        QImage frame = coordinateFrame(); view.setFrame(frame);
        QPoint center(100, 75);
        zoomVideo(view, 12000, center);
        QSize physical = renderedVideo(view).size();
        QPoint origin((frame.width() - physical.width()) / 2, (frame.height() - physical.height()) / 2);
        QCOMPARE(renderedVideo(view), nativeCrop(frame, view, origin));
        zoomVideo(view, 12000, center); // Верхняя граница достигается точно и не превышается.
        QCOMPARE(renderedVideo(view), nativeCrop(frame, view, origin));
        dragVideo(view, center, QPoint(5000, 5000));
        QCOMPARE(renderedVideo(view), nativeCrop(frame, view, QPoint()));
        frame.invertPixels(); view.setFrame(frame); // Следующий кадр сохраняет масштаб и рассматриваемый участок.
        QCOMPARE(renderedVideo(view), nativeCrop(frame, view, QPoint()));
        dragVideo(view, center, QPoint(-5000, -5000));
        origin = QPoint(frame.width() - physical.width(), frame.height() - physical.height());
        QCOMPARE(renderedVideo(view), nativeCrop(frame, view, origin));
        view.resize(240, 180); QApplication::processEvents();
        physical = renderedVideo(view).size(); origin = QPoint(frame.width() - physical.width(), frame.height() - physical.height());
        QCOMPARE(renderedVideo(view), nativeCrop(frame, view, origin));
        view.resize(1400, 1000); QApplication::processEvents(); // При 1:1 весь кадр временно помещается в большое окно.
        view.resize(200, 150); QApplication::processEvents();
        physical = renderedVideo(view).size(); origin = QPoint((frame.width() - physical.width()) / 2, (frame.height() - physical.height()) / 2);
        QCOMPARE(renderedVideo(view), nativeCrop(frame, view, origin));
        view.clearFrame();
        QImage black = renderedVideo(view); black.fill(Qt::black); QCOMPARE(renderedVideo(view), black);
    }

    void zoomAnchorAndFineWheel() {
        VideoRenderWidget view(nullptr, true); view.resize(200, 150); view.show();
        QImage frame(1200, 900, QImage::Format_RGB32); frame.fill(Qt::red);
        // Маркер находится под курсором (120, 80) в исходном вписанном кадре.
        { QPainter painter(&frame); painter.fillRect(QRect(700, 460, 40, 40), Qt::green); }
        view.setFrame(frame); QPoint anchor(120, 80);
        zoomVideo(view, 60, anchor); zoomVideo(view, 60, anchor);
        zoomVideo(view, 30, anchor, true); // Устройство, присылающее только pixelDelta.
        zoomVideo(view, 12000, anchor);
        QImage actual = renderedVideo(view);
        QPoint pixel(qRound(anchor.x() * view.devicePixelRatioF()), qRound(anchor.y() * view.devicePixelRatioF()));
        QCOMPARE(actual.pixelColor(pixel), QColor(Qt::green));
        QCOMPARE(actual.pixelColor(pixel + QPoint(25, 0)), QColor(Qt::red)); // Маркер при 1:1 имеет исходный размер.
        QCOMPARE(actual.pixelColor(pixel - QPoint(25, 0)), QColor(Qt::red));
    }

    void zoomLetterboxAndReset_data() {
        QTest::addColumn<QSize>("frameSize");
        QTest::newRow("landscape") << QSize(1200, 300);
        QTest::newRow("portrait") << QSize(300, 1200);
    }

    void zoomLetterboxAndReset() {
        QFETCH(QSize, frameSize);
        VideoRenderWidget view(nullptr, true); view.resize(200, 150); view.show();
        QImage frame(frameSize, QImage::Format_RGB32); frame.fill(Qt::red); view.setFrame(frame);
        QPoint center(100, 75); zoomVideo(view, 120, center);
        QImage before = renderedVideo(view);
        dragVideo(view, center, QPoint(5000, 5000));
        QCOMPARE(renderedVideo(view), before); // Помещающаяся ось остаётся по центру, вторая полностью покрыта однотонным кадром.
        QCOMPARE(before.pixelColor(0, 0), QColor(Qt::black));
        QCOMPARE(before.pixelColor(before.width() / 2, before.height() / 2), QColor(Qt::red));
        zoomVideo(view, -12000, center); QImage fitted = renderedVideo(view);
        zoomVideo(view, -12000, center); QCOMPARE(renderedVideo(view), fitted);
        dragVideo(view, center, QPoint(-5000, -5000)); QCOMPARE(renderedVideo(view), fitted);
        zoomVideo(view, 12000, center);
        QImage small(100, 80, QImage::Format_RGB32); small.fill(Qt::green); view.setFrame(small);
        QImage expected = renderedVideo(view); expected.fill(Qt::black);
        qreal dpr = view.devicePixelRatioF();
        { QPainter painter(&expected); painter.drawImage(QRectF((view.width() - 100 / dpr) / 2,
            (view.height() - 80 / dpr) / 2, 100 / dpr, 80 / dpr), small, QRectF(small.rect())); }
        QCOMPARE(renderedVideo(view), expected); // Смена размера сбрасывает zoom; маленький кадр остаётся в 1:1.
        zoomVideo(view, 12000, center);
        const auto first = renderedVideo(view);
        QCOMPARE(first.pixelColor(0, 0), QColor(Qt::black)); // Первый шаг ровно до совпадения меньшей оси.
        zoomVideo(view, 12000, center);
        QCOMPARE(renderedVideo(view).pixelColor(0, 0), QColor(Qt::green));
    }

    void zoomWheelStopsAtAxes_data() {
        QTest::addColumn<QSize>("frameSize");
        QTest::addColumn<unsigned>("rotation");
        QTest::newRow("width-first") << QSize(128, 64) << 0u;
        QTest::newRow("height-first") << QSize(64, 128) << 0u;
        QTest::newRow("rotated") << QSize(128, 64) << 90u;
    }

    void zoomWheelStopsAtAxes() {
        QFETCH(QSize, frameSize); QFETCH(unsigned, rotation);
        VideoRenderWidget view(nullptr, true); view.resize(320, 220); view.show();
        QImage frame(frameSize, QImage::Format_RGB32); frame.fill(Qt::green); view.setFrame(frame, false, rotation);
        const QSize area = renderedVideo(view).size();
        const QSize oriented = rotation ? frameSize.transposed() : frameSize;
        const double width = double(area.width()) / oriented.width(), height = double(area.height()) / oriented.height();
        const double fit = std::min(width, height), cover = std::max(width, height);
        const QPoint center = view.rect().center();
        const auto equal = [&](double scale) { return std::abs(view.physicalZoom() - scale) < 1e-8; };
        for (int step = 0; step < 64 && (view.physicalZoom() == 0 || view.physicalZoom() < fit / 1.15); ++step) zoomVideo(view, 120, center);
        QVERIFY(view.physicalZoom() < fit);
        zoomVideo(view, 120, center); QVERIFY(equal(fit));
        const auto fitted = renderedVideo(view);
        QCOMPARE(fitted.pixelColor(0, 0), QColor(Qt::black));
        QCOMPARE(fitted.pixelColor(width < height ? QPoint(0, area.height() / 2) : QPoint(area.width() / 2, 0)), QColor(Qt::green));
        zoomVideo(view, 120, center); QVERIFY(equal(fit * 1.15));
        zoomVideo(view, 12000, center); QVERIFY(equal(cover));
        const auto filled = renderedVideo(view);
        QCOMPARE(filled.pixelColor(0, 0), QColor(Qt::green));
        QCOMPARE(filled.pixelColor(area.width() - 1, area.height() - 1), QColor(Qt::green));
        dragVideo(view, center, center + QPoint(1000, 1000));
        QVERIFY(width < height ? view.pan().y() == 0 && view.pan().x() > 0 : view.pan().x() == 0 && view.pan().y() > 0);
        zoomVideo(view, -12000, center); QVERIFY(equal(fit));
        zoomVideo(view, -12000, center); QCOMPARE(view.physicalZoom(), 0.0);
        zoomVideo(view, 12000, center, true); QVERIFY(equal(cover)); // У pixelDelta нет остановки между границами.

        view.setUpscaleToFit(true);
        QCOMPARE(view.physicalZoom(), 0.0); QCOMPARE(renderedVideo(view), fitted);
        view.setUpscaleToFit(false); QVERIFY(equal(cover));
        QImage mixed(area.width() + 100, area.height() / 2, QImage::Format_RGB32); mixed.fill(Qt::green); view.setFrame(mixed);
        zoomVideo(view, 12000, center); QVERIFY(equal(1));
    }

    void mirrorPerStream() {
        StreamPlayerWindow one(channel, testPeerKey(inst), UINT64_MAX, "First mirror");
        StreamPlayerWindow two(channel, testPeerKey(inst, 1), UINT64_MAX, "Second mirror");
        auto* first = one.findChild<VideoRenderWidget*>(); QVERIFY(first);
        auto* second = two.findChild<VideoRenderWidget*>(); QVERIFY(second);
        auto* mirror = one.findChild<QCheckBox*>(QStringLiteral("streamPlaybackMirror")); QVERIFY(mirror && !mirror->isChecked());
        auto* other = two.findChild<QCheckBox*>(QStringLiteral("streamPlaybackMirror")); QVERIFY(other && !other->isChecked());
        QImage pattern(96, 96, QImage::Format_RGB32); pattern.fill(Qt::red);
        { QPainter painter(&pattern); painter.fillRect(QRect(0, 0, 48, 48), Qt::green); painter.fillRect(QRect(48, 48, 48, 48), Qt::blue); }
        // Первый render скрытого QWidget активирует компоновку предков. Замеры только после этого.
        renderedVideo(*first); renderedVideo(*second);
        second->setFrame(pattern);
        const auto unmirrored = renderedVideo(*second);
        for (const unsigned rotation : {0, 90, 180, 270}) {
            first->setFrame(pattern, false, rotation);
            const auto before = renderedVideo(*first);
            const auto flipped = before.transformed(QTransform().scale(-1, 1));
            QVERIFY(before != flipped);
            mirror->click();
            QVERIFY(first->mirrored() && !second->mirrored() && !other->isChecked());
            QCOMPARE(renderedVideo(*first), flipped);
            QCOMPARE(renderedVideo(*second), unmirrored);
            mirror->click(); QCOMPARE(renderedVideo(*first), before);
        }
    }

    void framelessViewerWindow() {
        StreamPlayerWindow window(channel, testPeerKey(inst), UINT64_MAX, "Frameless viewer"); window.show();
        QVERIFY(window.windowFlags().testFlag(Qt::FramelessWindowHint));
        auto* close = window.findChild<QPushButton*>(QStringLiteral("streamClose")); QVERIFY(close && close->isVisible());
        auto* video = window.findChild<VideoRenderWidget*>(); QVERIFY(video);
        auto* panel = window.findChild<QWidget*>(QStringLiteral("streamPlayerControlsArea")); QVERIFY(panel);
        auto* volume = window.findChild<QSlider*>(QStringLiteral("streamVolume")); QVERIFY(volume);
        auto* grip = window.findChild<QWidget*>(QStringLiteral("framelessResizeGrip")); QVERIFY(grip && grip->isVisible());
        const auto platform = QGuiApplication::platformName();
        if (platform == QStringLiteral("offscreen") || platform == QStringLiteral("xcb")) {
            const auto gap = panel->mapTo(&window, QPoint(panel->width() / 2, 3));
            QCOMPARE(window.childAt(gap), panel);
            const QPoint delta(40, 35);
            const auto before = window.pos(); const auto cursor = QCursor::pos();
            dragFramelessFixture(window, video->mapTo(&window, video->rect().center()), delta); QCOMPARE(window.pos(), before);
            dragFramelessFixture(window, volume->mapTo(&window, volume->rect().center()), delta); QCOMPARE(window.pos(), before);
            dragFramelessFixture(window, gap, delta); QTRY_COMPARE(window.pos(), before + delta);
            QCOMPARE(QCursor::pos(), cursor);
        }
        close->click(); QVERIFY(!window.isVisible());
    }

    void audioDelayGraphStaysInline() {
        const auto check = [](const StreamPlayerWindow& viewer) {
            auto* bar = viewer.findChild<QWidget*>(QStringLiteral("streamPlayerControls")); QVERIFY(bar);
            auto* group = bar->findChild<QWidget*>(QStringLiteral("streamInlineTelemetry")); QVERIFY(group);
            auto* graph = group->findChild<QWidget*>(QStringLiteral("streamAudioDelayGraph")); QVERIFY(graph);
            auto* telemetry = group->findChild<QScrollArea*>(QStringLiteral("streamTelemetryScroll")); QVERIFY(telemetry);
            QVERIFY(graph->isVisible() && graph->width() > 0);
            QVERIFY(telemetry->isVisible() && telemetry->width() > 0);
            QVERIFY(group->rect().contains(graph->geometry()));
            QVERIFY(telemetry->geometry().right() < graph->geometry().left());
            const QRect graphInBar(graph->mapTo(bar, QPoint()), graph->size());
            for (const auto* name : {"streamVolume", "streamStatisticsToggle", "streamFrameGraphsButton", "streamFullscreen", "streamClose"}) {
                auto* widget = bar->findChild<QWidget*>(QString::fromLatin1(name)); QVERIFY(widget);
                if (!widget->isVisible()) continue;
                const QRect control(widget->mapTo(bar, QPoint()), widget->size());
                QVERIFY(bar->rect().contains(control) && !control.intersects(graphInBar));
            }
        };

        StreamPlayerWindow window(channel, testPeerKey(inst), UINT64_MAX, "Inline audio delay");
        window.resize(1100, 560); window.show();
        auto* maximum = window.findChild<QLabel*>(QStringLiteral("streamAudioDelayMaximum")); QVERIFY(maximum);
        auto* current = window.findChild<QLabel*>(QStringLiteral("streamAudioDelayCurrent")); QVERIFY(current);
        QTRY_VERIFY(maximum->isVisible() && current->isVisible()); check(window);
        QVERIFY(maximum->geometry().bottom() < current->geometry().top());
        QVERIFY(current->parentWidget()->rect().contains(current->geometry()));
        QCOMPARE(current->text(), QStringLiteral("—"));
        auto* panel = window.findChild<QWidget*>(QStringLiteral("streamPlayerControlsArea")); QVERIFY(panel);
        auto* render = window.findChild<VideoRenderWidget*>(); QVERIFY(render);
        window.showFullScreen(); QTRY_VERIFY(window.isFullScreen() && panel->parentWidget() == render); check(window);
        window.showNormal(); QTRY_VERIFY(!window.isFullScreen() && panel->parentWidget() == &window); check(window);

        QWidget host; host.resize(245, 180);
        StreamPlayerWindow tile(channel, testPeerKey(inst, 1), UINT64_MAX, "Narrow inline audio delay", &host, true);
        tile.resize(host.size()); host.show(); tile.show();
        auto* chart = tile.findChild<QWidget*>(QStringLiteral("streamAudioDelayGraph")); QVERIFY(chart);
        auto* compactMaximum = chart->findChild<QLabel*>(QStringLiteral("streamAudioDelayMaximum")); QVERIFY(compactMaximum);
        auto* compactCurrent = chart->findChild<QLabel*>(QStringLiteral("streamAudioDelayCurrent")); QVERIFY(compactCurrent);
        QTRY_VERIFY(compactMaximum->isHidden() && compactCurrent->isHidden());
        QVERIFY(chart->toolTip().contains(QStringLiteral("Maximum delay · —")));
        QVERIFY(chart->toolTip().contains(QStringLiteral("Current delay · —")));
        QCOMPARE(tile.width(), 245); check(tile);
    }

    void expandedStreamFitsSmallFrame() {
        StreamPlayerWindow window(channel, testPeerKey(inst), UINT64_MAX, "Fit small frame");
        window.resize(640, 400); window.show();
        auto* render = window.findChild<VideoRenderWidget*>(); QVERIFY(render);
        auto* panel = window.findChild<QWidget*>(QStringLiteral("streamPlayerControlsArea")); QVERIFY(panel);
        for (const auto size : {QSize(120, 40), QSize(40, 120)}) {
            QImage frame(size, QImage::Format_RGB32); frame.fill(Qt::green); render->setFrame(frame);
            zoomVideo(*render, 120, render->rect().center());
            const auto windowedZoom = render->physicalZoom();
            QVERIFY(windowedZoom > 1);
            window.showMaximized();
            QTRY_VERIFY(window.isMaximized() && render->upscaleToFit());
            QCOMPARE(panel->parentWidget(), &window);
            verifyFittedFrame(*render, size, qRgb(0, 255, 0));
            window.showFullScreen();
            QTRY_VERIFY(window.isFullScreen() && render->upscaleToFit());
            QTRY_COMPARE(render->geometry(), window.rect());
            verifyFittedFrame(*render, size, qRgb(0, 255, 0));
            window.showNormal();
            QTRY_VERIFY(!window.isFullScreen() && !window.isMaximized() && !render->upscaleToFit());
            QCOMPARE(render->physicalZoom(), windowedZoom);
        }
    }

    void fullscreenStreamControlsOverlay() {
        StreamPlayerWindow window(channel, testPeerKey(inst), UINT64_MAX, "Fullscreen controls");
        window.show();
        auto* render = window.findChild<VideoRenderWidget*>(); QVERIFY(render);
        auto* videoFrame = window.findChild<QWidget*>(QStringLiteral("streamViewFrame")); QVERIFY(videoFrame);
        auto* panel = window.findChild<QWidget*>(QStringLiteral("streamPlayerControlsArea")); QVERIFY(panel);
        auto* button = window.findChild<QPushButton*>(QStringLiteral("streamFullscreen")); QVERIFY(button);
        auto* idle = window.findChild<QTimer*>(QStringLiteral("streamFullscreenIdle")); QVERIFY(idle);
        QCOMPARE(idle->interval(), 2500); idle->setInterval(450);
        auto* volume = window.findChild<QSlider*>(QStringLiteral("streamVolume")); QVERIFY(volume);
        auto* title = window.findChild<QLabel*>(QStringLiteral("streamSourceName")); QVERIFY(title);
        auto* grip = window.findChild<QWidget*>(QStringLiteral("framelessResizeGrip")); QVERIFY(grip && grip->isVisible());
        const auto oldPalette = qApp->palette(); const auto oldStyle = qApp->styleSheet();
        const auto restoreTheme = qScopeGuard([&] { qApp->setPalette(oldPalette); qApp->setStyleSheet(oldStyle); });
        for (const auto& theme : {QStringLiteral("light"), QStringLiteral("dark")}) {
            applyGuiTheme(theme);
            const auto palette = guiThemePalette(theme);
            const auto card = panel->grab();
            QCOMPARE(card.toImage().pixelColor(QPoint(panel->width() / 2, 4) * card.devicePixelRatio()), palette.button().color());
            QCOMPARE(title->palette().windowText().color(), palette.windowText().color());
            QCOMPARE(button->palette().button().color(), palette.button().color());
        }
        QCOMPARE(render->parentWidget(), videoFrame);
        QVERIFY(render->geometry().left() > 0);
        const auto settled = [&] { return panel->isVisible() && panel->geometry().bottom() == render->height() - 1; };
        QImage frame(160, 64, QImage::Format_RGB32); frame.fill(Qt::green); render->setFrame(frame);
        zoomVideo(*render, 120, render->rect().center());
        const auto windowZoom = render->physicalZoom();
        const auto windowedSize = window.size();
        const auto windowedArea = render->geometry();
        button->click();
        QTRY_VERIFY(window.isFullScreen() && render->upscaleToFit());
        QVERIFY(grip->isHidden());
        QTRY_COMPARE(render->geometry(), window.rect());
        QTRY_COMPARE(render->mapTo(&window, QPoint()), QPoint());
        QCOMPARE(panel->parentWidget(), render); QVERIFY(panel->isVisible());
        QTRY_VERIFY(settled());
        QCOMPARE(render->physicalZoom(), 0.0);
        const QPoint center = render->rect().center();
        zoomVideo(*render, 12000, center);
        const auto cover = render->physicalZoom();
        QVERIFY(cover > 1);
        QTest::mouseMove(render, center);
        moveVideo(*render, center + QPoint(1, 0), Qt::NoButton);
        for (int i = 2; i < 7; ++i) {
            QTest::qWait(110); moveVideo(*render, center + QPoint(i, 0), Qt::NoButton);
            QVERIFY(settled()); // Панель не уезжает, пока движения приходят чаще таймера.
        }
        QTRY_VERIFY_WITH_TIMEOUT(panel->isVisible() && panel->geometry().bottom() >= render->height() &&
            panel->y() < render->height(), 1300);
        const int descendingY = panel->y();
        moveVideo(*render, center + QPoint(10, 0), Qt::NoButton);
        QCOMPARE(panel->y(), descendingY); // Смена направления не перескакивает на границу.
        QTRY_VERIFY(settled());
        QTRY_VERIFY(panel->isHidden());
        QCOMPARE(render->geometry(), window.rect()); QCOMPARE(render->physicalZoom(), cover);
        QCOMPARE(render->cursor().shape(), Qt::BlankCursor);
        QCOMPARE(renderedVideo(*render).pixelColor(0, 0), QColor(Qt::green));
        zoomVideo(*render, -120, center);
        QCOMPARE(render->cursor().shape(), Qt::BlankCursor); QVERIFY(panel->isHidden());
        zoomVideo(*render, 12000, center);
        moveVideo(*render, center + QPoint(-10, 0), Qt::NoButton);
        QVERIFY(panel->isVisible()); QCOMPARE(render->cursor().shape(), Qt::OpenHandCursor);
        QTRY_VERIFY(settled());
        auto* reserve = window.findChild<QComboBox*>(QStringLiteral("streamExtraReserve")); QVERIFY(reserve);
        reserve->show(); reserve->showPopup();
        QTRY_VERIFY(QApplication::activePopupWidget());
        QTest::qWait(idle->interval() + 220);
        QVERIFY(settled()); // Открытое меню удерживает панель даже без движения.
        reserve->hidePopup();
        QTest::mouseClick(volume, Qt::LeftButton, Qt::NoModifier, QPoint(2, volume->height() / 2));
        QVERIFY(window.isFullScreen()); QVERIFY(volume->value() < 100);
        dragVideo(*render, center, center + QPoint(40, 0));
        QCoreApplication::processEvents(); QVERIFY(window.isFullScreen());
        QTRY_VERIFY(panel->isHidden());
        QCOMPARE(render->cursor().shape(), Qt::BlankCursor);
        QTest::mousePress(render, Qt::LeftButton, Qt::NoModifier, center);
        QCOMPARE(render->cursor().shape(), Qt::ClosedHandCursor); QVERIFY(panel->isHidden());
        QTest::mouseRelease(render, Qt::LeftButton, Qt::NoModifier, center);
        QCoreApplication::processEvents(); QVERIFY(window.isFullScreen()); QVERIFY(panel->isVisible());
        QTest::mouseClick(render, Qt::LeftButton, Qt::NoModifier, center);
        QTRY_VERIFY(!window.isFullScreen()); QVERIFY(!render->upscaleToFit());
        QVERIFY(render->cursor().shape() != Qt::BlankCursor);
        button->click(); QTRY_VERIFY(window.isFullScreen());
        QTRY_VERIFY(panel->isHidden());
        QTest::keyClick(render, Qt::Key_Tab); QVERIFY(panel->isVisible());
        QTest::keyClick(render, Qt::Key_Escape);
        QTRY_VERIFY(!window.isFullScreen()); QVERIFY(!render->upscaleToFit());
        QCOMPARE(panel->parentWidget(), &window); QVERIFY(panel->isVisible());
        QVERIFY(grip->isVisible());
        QTRY_VERIFY(panel->geometry().top() > videoFrame->geometry().bottom());
        QVERIFY(render->geometry().left() > 0);
        if (window.size() == windowedSize) QCOMPARE(render->geometry(), windowedArea);
        QCOMPARE(render->physicalZoom(), windowZoom);
    }

    void zoomDragCancellationAndFullscreen() {
        VideoRenderWidget view(nullptr, true); view.resize(200, 150); view.show();
        QImage frame = coordinateFrame(); view.setFrame(frame); QPoint center(100, 75);
        zoomVideo(view, 12000, center);
        for (QEvent::Type type : {QEvent::UngrabMouse, QEvent::WindowDeactivate, QEvent::Hide}) {
            QTest::mousePress(&view, Qt::LeftButton, Qt::NoModifier, center);
            QEvent cancelled(type); QApplication::sendEvent(&view, &cancelled);
            QImage before = renderedVideo(view); moveVideo(view, center + QPoint(20, 10));
            QCOMPARE(renderedVideo(view), before);
            QTest::mouseRelease(&view, Qt::LeftButton, Qt::NoModifier, center);
        }
        QImage before = renderedVideo(view);
        QTest::mousePress(&view, Qt::LeftButton, Qt::NoModifier, center); moveVideo(view, center, Qt::NoButton);
        moveVideo(view, center + QPoint(20, 10)); QCOMPARE(renderedVideo(view), before);
        QTest::mouseRelease(&view, Qt::LeftButton, Qt::NoModifier, center);
        view.showFullScreen(); QApplication::processEvents();
        view.showNormal(); QApplication::processEvents(); QCOMPARE(renderedVideo(view), before);
        VideoRenderWidget ordinary; ordinary.resize(200, 150); ordinary.show(); ordinary.setFrame(frame);
        before = renderedVideo(ordinary); zoomVideo(ordinary, 12000, center);
        dragVideo(ordinary, center, QPoint(5000, 5000)); QCOMPARE(renderedVideo(ordinary), before);
    }

    void catalogueWithoutViewer() {
        QTRY_COMPARE(snapshots.size(), 1);
        QCOMPARE(snapshots.last().mid(33), QByteArray("[]")); QVERIFY(!stream_service_needs_activity(inst));
        QCOMPARE(stream_publish_open(inst, group, nullptr, &publisher), STREAM_OK);
        stream_info info{}; QCOMPARE(stream_get_info(publisher, &info), STREAM_OK); epoch = info.descriptor.source_epoch;
        QTRY_COMPARE(snapshots.size(), 2);
        auto sources = QJsonDocument::fromJson(snapshots.last().mid(33)).array(); QCOMPARE(sources.size(), 1);
        QCOMPARE(snapshots.last().left(32).toHex(), channel.toLatin1());
        QCOMPARE(stream_get_info(publisher, &info), STREAM_OK); QCOMPARE(info.owners, 1u);
    }

    void staleSelectionAndCancellation() {
        QVERIFY(gui_stream_open(100, channel, inst->my_ed25519_pubkey, epoch ^ 1));
        StreamRecord event;
        QVERIFY(receive(100, event)); QCOMPARE(event.kind, StreamRecordKind::Closed);
        QCOMPARE(event.reason, STREAM_CLOSE_SOURCE_CHANGED);
        QVERIFY(gui_stream_open(101, channel, inst->my_ed25519_pubkey, epoch)); gui_stream_stop(101); QTest::qWait(20);
        stream_info info{}; QCOMPARE(stream_get_info(publisher, &info), STREAM_OK); QCOMPARE(info.owners, 1u);
    }

    void mediaAndPressure() {
        QVERIFY(gui_stream_open(102, channel, inst->my_ed25519_pubkey, epoch)); StreamRecord event;
        QVERIFY(receive(102, event)); QCOMPARE(event.kind, StreamRecordKind::Opened);
        const QByteArray frame(1500, 'k'); const QByteArray audio("opus"); publish(frame, {audio});
        QVERIFY(receive(102, event)); QCOMPARE(event.kind, StreamRecordKind::Video); QCOMPARE(event.data, frame);
        QCOMPARE(event.format.rotation, uint16_t(90));
        QVERIFY(receive(102, event)); QCOMPARE(event.kind, StreamRecordKind::Audio); QCOMPARE(event.data, audio);
        for (int i = 0; i < 270; i++) { publish(frame); uasync_poll(ua, 0); }
        unsigned records = 0;
        QElapsedTimer held; held.start();
        while (held.elapsed() < 30) {
            if (gui_stream_pull(102, event, 100000, false, 0)) { QVERIFY(event.kind != StreamRecordKind::Gap); records++; }
            QTest::qWait(1);
        }
        QVERIFY(records <= 2); /* Накопленные 27 секунд остаются в RS, а не в очереди frontend. */
        QVERIFY(receive(102, event, 200000)); QCOMPARE(event.kind, StreamRecordKind::Video);
        QCOMPARE(event.pts, uint64_t(200000)); QCOMPARE(event.data, frame);
        gui_stream_stop(102); QTest::qWait(20);
        stream_info info{}; QCOMPARE(stream_get_info(publisher, &info), STREAM_OK); QCOMPARE(info.owners, 1u);
    }

    void receiverLossHistogram() {
        STREAM_HANDLE* temporary = nullptr;
        auto source = qScopeGuard([&] { if (temporary) stream_close(temporary); });
        if (!publisher) QCOMPARE(stream_publish_open(inst, group, nullptr, &temporary), STREAM_OK);
        stream_info info{}; QCOMPARE(stream_get_info(publisher ? publisher : temporary, &info), STREAM_OK);
        constexpr uint64_t viewer = 1070;
        QVERIFY(gui_stream_open(viewer, channel, inst->my_ed25519_pubkey, info.descriptor.source_epoch));
        auto stopViewer = qScopeGuard([&] { gui_stream_stop(viewer); QTest::qWait(20); });
        StreamRecord event; QVERIFY(receive(viewer, event)); QCOMPARE(event.kind, StreamRecordKind::Opened);

        StreamFrameGraph::LocalMarks marks;
        StreamFrameGraphWindow graph(nullptr, viewer, QStringLiteral("Fixture"), marks, [] {
            StreamFrameGraphBuffers buffers; buffers.decodeBacklogUs = 15'000; return buffers;
        });
        graph.show();
        auto* status = graph.findChild<QLabel*>(QStringLiteral("streamFrameGraphsStatus")); QVERIFY(status);
        QTRY_VERIFY(status->text().startsWith(QStringLiteral("Target")) && !status->text().contains(QStringLiteral("Waiting for stream RX")));
        auto* meter = gui_stream_frame_meter(viewer); QVERIFY(meter);
        auto release = qScopeGuard([&] { stream_frame_meter_release(meter); });
        auto* canvas = graph.findChild<QWidget*>(QStringLiteral("streamFrameGraphsCanvas")); QVERIFY(canvas);

        // Ядро fixture работает в GUI-потоке. Между этими замерами его таймер не вызывается.
        QVERIFY(stream_frame_meter_loss_begin(meter, stream_latency_now()));
        stream_frame_meter_loss_observe(meter, 1, 200, 150); stream_frame_meter_loss_end(meter);
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        stream_frame_meter_rx(meter, 1024);
        QVERIFY(stream_frame_meter_loss_begin(meter, stream_latency_now()));
        stream_frame_meter_loss_observe(meter, 1, 202, 151); stream_frame_meter_loss_end(meter);
        stream_frame_meter_mark(meter, 16667, 1, 1, STREAM_FRAME_KEY);

        const auto red = qRgb(220, 82, 88), green = qRgb(44, 163, 107), key = qRgb(224, 180, 34);
        QTRY_VERIFY(graphColorRow(canvas, red) >= 0 && graphColorRow(canvas, green) >= 0 && graphColorRow(canvas, key) >= 0);
        QVERIFY(graphColorRow(canvas, red) < graphColorRow(canvas, green));
        QVERIFY(graphColorRow(canvas, green) < graphColorRow(canvas, key));
        QVERIFY(graphColorRow(canvas, key) < graphColorRow(canvas, qRgb(210, 105, 47)));
    }

    void sharedOutputMixesWithoutRenormalizing() {
#ifdef TEST_NULL_AUDIO
        auto* sound = SoundManager::instance(); QVERIFY(sound->init());
        std::atomic<unsigned> firstFrames{0}, secondFrames{0};
        struct Cleanup {
            SoundManager* sound;
            ~Cleanup() {
                sound->detachStream(90001); sound->detachStream(90002); sound->detachStream(90003);
                inspectMixedOutput = false;
            }
        } cleanup{sound};
        inspectMixedOutput = true;
        QVERIFY(sound->attachStream(90001, [&](float* out, unsigned frames, int64_t, uint64_t) {
            for (unsigned i = 0; i < frames * 2; ++i) out[i] += 0.125f;
            firstFrames += frames;
        }));
        QTRY_VERIFY(std::abs(mixedMean.load() - 0.125f) < 0.001f);
        QVERIFY(sound->attachStream(90002, [&](float* out, unsigned frames, int64_t, uint64_t) {
            for (unsigned i = 0; i < frames * 2; ++i) out[i] += 0.25f;
            secondFrames += frames;
        }));
        QTRY_VERIFY(std::abs(mixedMean.load() - 0.375f) < 0.001f);
        QVERIFY(sound->attachStream(90003, [](float*, unsigned, int64_t, uint64_t) {}));
        QTest::qWait(30); QVERIFY(std::abs(mixedMean.load() - 0.375f) < 0.001f);
        sound->detachStream(90001);
        unsigned stopped = firstFrames, continuing = secondFrames;
        QTRY_VERIFY(std::abs(mixedMean.load() - 0.25f) < 0.001f);
        QTRY_VERIFY(secondFrames.load() > continuing); QCOMPARE(firstFrames.load(), stopped);
        sound->detachStream(90003);
        QVERIFY(sound->attachStream(90003, [](float* out, unsigned frames, int64_t, uint64_t) {
            for (unsigned i = 0; i < frames * 2; ++i) out[i] += 0.9f;
        }));
        QTRY_VERIFY(mixedMean.load() > 0.95f); QVERIFY(mixedPeak.load() <= 1.0f);
        sound->detachStream(90003);
        QTRY_VERIFY(std::abs(mixedMean.load() - 0.25f) < 0.001f);
        sound->detachStream(90002);
        QTRY_VERIFY(!sound->outputAvailable());
#else
        QSKIP("Shared output fixture requires null audio");
#endif
    }

    void independentReaders() {
        QVERIFY(gui_stream_open(201, channel, inst->my_ed25519_pubkey, epoch));
        QVERIFY(gui_stream_open(202, channel, inst->my_ed25519_pubkey, epoch));
        StreamRecord a, b;
        QVERIFY(receive(201, a)); QCOMPARE(a.kind, StreamRecordKind::Opened);
        QVERIFY(receive(202, b)); QCOMPARE(b.kind, StreamRecordKind::Opened);
        stream_info info{}; QCOMPARE(stream_get_info(publisher, &info), STREAM_OK); QCOMPARE(info.owners, 3u);
        QVERIFY(receive(201, a)); QCOMPARE(a.kind, StreamRecordKind::Video);
        QTest::qWait(30); // Reader 202 ещё не запросил media и не тормозит 201.
        QVERIFY(receive(202, b)); QCOMPARE(b.kind, StreamRecordKind::Video);
        QCOMPARE(a.pts, b.pts); QCOMPARE(a.data, b.data);
        stream_media_status before{}, after{};
        QVERIFY(gui_stream_status(202, before));
        QVERIFY(gui_stream_resync(201)); QTest::qWait(20);
        QVERIFY(gui_stream_status(202, after));
        QCOMPARE(after.generation, before.generation); QCOMPARE(after.start_us, before.start_us);
        gui_stream_stop(201); QTest::qWait(20);
        QCOMPARE(stream_get_info(publisher, &info), STREAM_OK); QCOMPARE(info.owners, 2u);
        const QByteArray nextFrame(1500, 'm'); publish(nextFrame);
        QVERIFY(receive(202, b)); QCOMPARE(b.kind, StreamRecordKind::Video); QCOMPARE(b.data, nextFrame);
        gui_stream_stop(202); QTest::qWait(20);
        QCOMPARE(stream_get_info(publisher, &info), STREAM_OK); QCOMPARE(info.owners, 1u);
    }

    void independentCatalogueOwners() {
        int before = snapshots.size();
        QVERIFY(gui_stream_watch(channel, 77));
        QTRY_VERIFY(snapshots.size() > before);
        QVERIFY(gui_stream_watch({})); QTest::qWait(20); // Основной чат перестал наблюдать, окно осталось.
        before = snapshots.size();
        QCOMPARE(stream_publish_finish(publisher), STREAM_OK);
        QTRY_VERIFY(snapshots.size() > before);
        QCOMPARE(snapshots.last().mid(33), QByteArray("[]")); QCOMPARE(snapshots.last().at(32), char(1));
        stream_close(publisher); publisher = nullptr;
        QCOMPARE(stream_publish_open(inst, group, nullptr, &publisher), STREAM_OK);
        stream_info info{}; QCOMPARE(stream_get_info(publisher, &info), STREAM_OK); epoch = info.descriptor.source_epoch;
        QTRY_VERIFY(snapshots.last().mid(33) != QByteArray("[]"));
        QVERIFY(gui_stream_watch({}, 77)); QVERIFY(gui_stream_watch(channel)); QTest::qWait(20);
    }

    void speakerSelectionDeadlines() {
        constexpr uint64_t end = 20000000;
        std::vector<StreamSpeakerCandidate> candidates{{1, {end, 400000, 0}}, {2, {end, 500000, 1}}, {3, {end, 700000, 1}}};
        QCOMPARE(streamChooseSpeaker(candidates, 1, end + 1999999, end), 1);
        QCOMPARE(streamChooseSpeaker(candidates, 1, end + 2000000, end), 3);
        candidates[1].speech.duration_us = 700000;
        QCOMPARE(streamChooseSpeaker(candidates, 1, end + 2000000, end), 2);
        candidates[0].speech.active = 1;
        QCOMPARE(streamChooseSpeaker(candidates, 1, end + 2000000, end), 1);
        for (auto& c : candidates) c.speech.active = 0;
        QCOMPARE(streamChooseSpeaker(candidates, 1, end + 14999999, end), 1);
        QCOMPARE(streamChooseSpeaker(candidates, 1, end + 15000000, end), 0);
        QCOMPARE(streamChooseSpeaker(candidates, 0, end + 100, end - 500), 2);
    }

    void speakerPinFromRemoteAndMouse() {
#if defined(TEST_NULL_AUDIO) && defined(HAVE_STREAM_CAPTURE)
        if (!publisher) QCOMPARE(stream_publish_open(inst, group, nullptr, &publisher), STREAM_OK);
        stream_info info{}; QCOMPARE(stream_get_info(publisher, &info), STREAM_OK); epoch = info.descriptor.source_epoch;
        QVERIFY(SoundManager::instance()->init());
        StreamGridWindow grid(channel, nullptr, true);
        grid.localSpeech = [](uint64_t, uint64_t now) { return stream_speech_activity{now, 500000, 1}; };
        grid.setSpeakerLayout(true, 200); grid.show();
        const auto key = QString::fromLatin1(testPeerKey(inst).toHex());
        const auto self = QString::fromLatin1(testPeerKey(inst, 1).toHex());
        QJsonArray sources{QJsonObject{{"id", key}, {"epoch", QString::number(epoch, 16)}, {"name", "Remote"}},
                           QJsonObject{{"id", self}, {"epoch", "2"}, {"name", "Local"}, {"self", 1}}};
        auto submit = [&] {
            auto bytes = QByteArray::fromHex(channel.toLatin1()) + char(1) + QJsonDocument(sources).toJson(QJsonDocument::Compact);
            grid.onSources(reinterpret_cast<const uint8_t*>(bytes.constData()), bytes.size());
        };
        submit();
        QTRY_COMPARE(grid.remoteSpeakers({}).value("active").toInt(), 2);
        auto* player = grid.findChild<StreamPlayerWindow*>(); QVERIFY(player);
        auto* video = player->findChild<VideoRenderWidget*>(); QVERIFY(video);
        QPointer<QWidget> panel = player->findChild<QWidget*>("streamPlayerControlsArea"); QVERIFY(panel);
        QTRY_VERIFY(stream_get_info(publisher, &info) == STREAM_OK && info.owners == 2);
        QTRY_VERIFY(video->width() < grid.width() / 3);
        QJsonObject pin = grid.remoteSpeakers({}); pin["pin"] = 1;
        QCOMPARE(grid.remoteSpeakers(pin).value("pin").toInt(), 1);
        QTRY_VERIFY(video->width() > grid.width() / 2);
        QVERIFY(!player->isAncestorOf(panel)); QVERIFY(panel->isVisible());
        auto* slot = grid.findChild<QPushButton*>("speakerSlot1"); QVERIFY(slot && slot->isVisible());
        QCOMPARE(slot->text(), QString("Remote"));
        QTest::mouseClick(slot, Qt::LeftButton);
        QCOMPARE(grid.remoteSpeakers({}).value("active").toInt(), 2);
        QCOMPARE(grid.remoteSpeakers(pin).value("pin").toInt(), 0); // Запоздалый пакет от пульта.
        QTest::mouseClick(video, Qt::LeftButton);
        QTRY_COMPARE(grid.remoteSpeakers({}).value("pin").toInt(), 1);
        QTest::mouseClick(video, Qt::LeftButton);
        QTRY_COMPARE(grid.remoteSpeakers({}).value("pin").toInt(), 0);
        auto* own = grid.findChild<VideoRenderWidget*>(QStringLiteral("streamGridLocalPreview"));
        QVERIFY(own);
        QImage frame(160, 90, QImage::Format_RGB32); frame.fill(QColor(48, 150, 78));
        grid.setLocalPreview(channel, frame);
        auto* caption = own->findChild<QWidget*>("streamSpeakerCaption"); QVERIFY(caption);
        QTRY_COMPARE(caption->size(), own->size());
        QVERIFY(!caption->mask().contains(caption->rect().center()));
        auto* number = slot->findChild<QWidget*>("streamSpeakerCaption"); QVERIFY(number);
        QVERIFY(number->mask().boundingRect().left() >= 2 && number->mask().boundingRect().left() <= 5);
        QVERIFY(number->mask().boundingRect().top() >= 2 && number->mask().boundingRect().top() <= 5);
#if defined(HAVE_STREAM_GPU_OUTPUT) && !defined(_WIN32)
        if (QGuiApplication::platformName() == QStringLiteral("xcb")) {
            QTRY_VERIFY(own->internalWinId()); QTRY_VERIFY(caption->internalWinId());
        }
#endif
        QTest::mouseClick(own, Qt::LeftButton);
        QTRY_COMPARE(grid.remoteSpeakers({}).value("pin").toInt(), 2);
        auto renamed = sources[1].toObject(); renamed["name"] = "New name"; sources[1] = renamed; submit();
        QCOMPARE(grid.findChild<QPushButton*>("speakerSlot2")->text(), QString("New name"));
        grid.showFullScreen(); QTRY_VERIFY(grid.isFullScreen());
        QCOMPARE(grid.remoteSpeakers({}).value("pin").toInt(), 2);
        grid.showNormal();
        renamed["epoch"] = "3"; sources[1] = renamed; submit();
        QCOMPARE(grid.remoteSpeakers({}).value("pin").toInt(), 0);
        grid.resize(920, 420); grid.setSpeakerLayout(true, 650);
        auto* scroll = grid.findChild<QScrollBar*>("streamSpeakerScroll"); QVERIFY(scroll);
        QTRY_VERIFY(scroll->maximum() > 0 && scroll->isVisible());
        zoomVideo(*video, -120, QPoint(10, 10)); QVERIFY(scroll->value() > 0);
        grid.findChild<QCheckBox*>("streamGridShowSelf")->click();
        QCOMPARE(grid.remoteSpeakers({}).value("active").toInt(), 0);
        grid.setSpeakerLayout(false, 200); QVERIFY(grid.remoteSpeakers({}).isEmpty());
        QVERIFY(player->isAncestorOf(panel)); QVERIFY(panel->isVisible());
        QCOMPARE(grid.findChild<StreamPlayerWindow*>(), player);
        QCOMPARE(stream_get_info(publisher, &info), STREAM_OK); QCOMPARE(info.owners, 2u);
        grid.close(); QTRY_VERIFY(stream_get_info(publisher, &info) == STREAM_OK && info.owners == 1);
#else
        QSKIP("Speaker integration fixture requires desktop viewer and preview");
#endif
    }

    void gridKeepsPlayersAndWaitsForSources() {
#if defined(TEST_NULL_AUDIO) && defined(HAVE_FFMPEG)
        QVERIFY(SoundManager::instance()->init());
        if (!publisher) {
            QCOMPARE(stream_publish_open(inst, group, nullptr, &publisher), STREAM_OK);
            stream_info info{}; QCOMPARE(stream_get_info(publisher, &info), STREAM_OK); epoch = info.descriptor.source_epoch;
        }
        StreamGridWindow grid(channel); grid.show();
        QVERIFY(grid.windowFlags().testFlag(Qt::FramelessWindowHint));
        auto snapshot = [&](int count, bool valid = true) {
            QJsonArray sources;
            for (int i = 0; i < count; ++i) sources.append(QJsonObject{
                {"id", QString::fromLatin1(testPeerKey(inst, unsigned(i)).toHex())},
                {"epoch", QString::number(epoch, 16)}, {"name", QStringLiteral("Source %1").arg(i)}, {"self", 0}});
            QByteArray bytes = QByteArray::fromHex(channel.toLatin1()); bytes.append(char(valid));
            bytes += QJsonDocument(sources).toJson(QJsonDocument::Compact);
            grid.onSources(reinterpret_cast<const uint8_t*>(bytes.constData()), bytes.size());
        };
        snapshot(0);
        auto* header = grid.findChild<QWidget*>(QStringLiteral("streamGridControls")); QVERIFY(header);
        auto* status = header->findChild<QLabel*>(); QVERIFY(status);
        auto* close = header->findChild<QPushButton*>(QStringLiteral("streamGridClose")); QVERIFY(close);
        QCOMPARE(status->text(), QStringLiteral("Waiting for active streams…"));
        QVERIFY(header->geometry().bottom() < grid.rect().center().y());
        const auto buttons = header->findChildren<QPushButton*>(); QCOMPARE(buttons.size(), 2);
        for (auto* button : buttons) {
            QVERIFY(button->text().isEmpty()); QVERIFY(!button->icon().isNull());
            QVERIFY(!button->toolTip().isEmpty()); QCOMPARE(button->accessibleName(), button->toolTip());
        }
        snapshot(1);
        QPointer<StreamPlayerWindow> first = grid.findChild<StreamPlayerWindow*>(QStringLiteral("streamPlayer_%1").arg(QString::fromLatin1(testPeerKey(inst).toHex())));
        QVERIFY(first);
        QTRY_VERIFY(header->geometry().bottom() < first->mapTo(&grid, QPoint()).y());
        if (QGuiApplication::platformName() == QStringLiteral("offscreen")) {
            auto* video = first->findChild<VideoRenderWidget*>(); QVERIFY(video);
            const auto before = grid.pos(); const QPoint delta(40, 35);
            dragFramelessFixture(grid, video->mapTo(&grid, video->rect().center()), delta); QCOMPARE(grid.pos(), before);
            const auto gap = header->mapTo(&grid, header->rect().center()); QCOMPARE(grid.childAt(gap), header);
            dragFramelessFixture(grid, gap, delta); QCOMPARE(grid.pos(), before + delta);
        }
        for (int count : {2, 4, 5, 9, 10, 16}) {
            snapshot(count); QCOMPARE(grid.tileCount(), count);
            QCOMPARE(grid.gridSide(), static_cast<int>(std::ceil(std::sqrt(count))));
            QVERIFY(first); QCOMPARE(grid.findChild<StreamPlayerWindow*>(first->objectName()), first.data());
        }
        snapshot(0, false); QCOMPARE(grid.tileCount(), 16); // Недоступность каталога не снимает readers.
        snapshot(1); QTRY_COMPARE_WITH_TIMEOUT(grid.tileCount(), 1, 3000);
        QCOMPARE(grid.gridSide(), 1); QVERIFY(first);
        QCOMPARE(stream_publish_finish(publisher), STREAM_OK); stream_close(publisher); publisher = nullptr;
        QCOMPARE(stream_publish_open(inst, group, nullptr, &publisher), STREAM_OK);
        stream_info info{}; QCOMPARE(stream_get_info(publisher, &info), STREAM_OK); epoch = info.descriptor.source_epoch;
        QTest::mouseClick(first->findChild<VideoRenderWidget*>(), Qt::LeftButton);
        QTRY_COMPARE(grid.focusedSource(), testPeerKey(inst));
        snapshot(1); QVERIFY(first.isNull()); QCOMPARE(grid.tileCount(), 1);
        QCOMPARE(grid.focusedSource(), QByteArray()); QVERIFY(!grid.isFullScreen());
        QPointer<StreamPlayerWindow> waiting = grid.findChild<StreamPlayerWindow*>(); QVERIFY(waiting);
        snapshot(0); QTest::qWait(2200); // Прежний drain=2с не должен закрывать ожидающий viewer.
        QCOMPARE(grid.tileCount(), 1); QVERIFY(waiting); QVERIFY(!waiting->finished());
        snapshot(1); QCOMPARE(grid.findChild<StreamPlayerWindow*>(), waiting.data());
        QCOMPARE(stream_publish_finish(publisher), STREAM_OK);
        snapshot(0); QTRY_COMPARE_WITH_TIMEOUT(grid.tileCount(), 0, 3000);
        QVERIFY(grid.isVisible()); QCOMPARE(grid.gridSide(), 0);
        stream_close(publisher); publisher = nullptr;
        QCOMPARE(stream_publish_open(inst, group, nullptr, &publisher), STREAM_OK);
        QCOMPARE(stream_get_info(publisher, &info), STREAM_OK); epoch = info.descriptor.source_epoch;
        snapshot(1); QCOMPARE(grid.tileCount(), 1);
        close->click(); QTRY_VERIFY(!grid.isVisible());
        QTRY_VERIFY(stream_get_info(publisher, &info) == STREAM_OK && info.owners == 1);
#else
        QSKIP("Grid lifetime fixture requires null audio and FFmpeg");
#endif
    }

    void gridDropsOfflineSourceWithoutWaitingForDrain() {
#if defined(TEST_NULL_AUDIO) && defined(HAVE_FFMPEG)
        QVERIFY(SoundManager::instance()->init());
        StreamGridWindow grid(channel); grid.show();
        const auto offline = testPeerKey(inst, 1);
        QVERIFY(!stream_member_online(inst, group, stream_address_read(reinterpret_cast<const uint8_t*>(offline.constData()))));
        auto snapshot = [&](bool includeOffline) {
            QJsonArray sources{QJsonObject{{"id", QString::fromLatin1(testPeerKey(inst).toHex())}, {"epoch", QString::number(epoch, 16)},
                {"name", "Live fixture"}, {"self", 0}}};
            if (includeOffline) sources.append(QJsonObject{{"id", QString::fromLatin1(offline.toHex())}, {"epoch", QString::number(epoch, 16)},
                {"name", "Offline fixture"}, {"self", 0}});
            QByteArray bytes = QByteArray::fromHex(channel.toLatin1()); bytes.append(char(1));
            bytes += QJsonDocument(sources).toJson(QJsonDocument::Compact);
            grid.onSources(reinterpret_cast<const uint8_t*>(bytes.constData()), bytes.size());
        };
        snapshot(true); QCOMPARE(grid.tileCount(), 2);
        QPointer<StreamPlayerWindow> live = grid.findChild<StreamPlayerWindow*>(QStringLiteral("streamPlayer_%1").arg(QString::fromLatin1(testPeerKey(inst).toHex())));
        QPointer<StreamPlayerWindow> stale = grid.findChild<StreamPlayerWindow*>(QStringLiteral("streamPlayer_%1").arg(QString::fromLatin1(offline.toHex())));
        QVERIFY(live && stale);
        // CLOSED до каталога: завершённый offline-player удаляется сразу.
        QTRY_VERIFY(stale->finished()); QVERIFY(stale->failed());
        snapshot(false); QCOMPARE(grid.tileCount(), 1); QVERIFY(stale.isNull()); QVERIFY(live);
        // Каталог до CLOSED: причина offline завершает ожидание раньше минимального drain=2s.
        snapshot(true); QCOMPARE(grid.tileCount(), 2);
        snapshot(false); QTRY_COMPARE_WITH_TIMEOUT(grid.tileCount(), 1, 1500);
        QCOMPARE(grid.findChild<StreamPlayerWindow*>(live->objectName()), live.data());
        grid.close();
#else
        QSKIP("Grid lifetime fixture requires null audio and FFmpeg");
#endif
    }

    void gridLocalPreviewAndTileNavigation() {
#if defined(TEST_NULL_AUDIO) && defined(HAVE_STREAM_CAPTURE)
        if (!publisher) QCOMPARE(stream_publish_open(inst, group, nullptr, &publisher), STREAM_OK);
        stream_info info{}; QCOMPARE(stream_get_info(publisher, &info), STREAM_OK); epoch = info.descriptor.source_epoch;
        QVERIFY(SoundManager::instance()->init());
        StreamGridWindow grid(channel); grid.show(); grid.activateWindow();
        const auto own = testPeerKey(inst, 1);
        auto snapshot = [&](bool remote) {
            QJsonArray sources{QJsonObject{{"id", QString::fromLatin1(own.toHex())}, {"epoch", QString::number(epoch, 16)},
                {"name", "Own preview"}, {"self", 1}}};
            if (remote) sources.append(QJsonObject{{"id", QString::fromLatin1(testPeerKey(inst).toHex())}, {"epoch", QString::number(epoch, 16)},
                {"name", "Remote fixture"}, {"self", 0}});
            QByteArray bytes = QByteArray::fromHex(channel.toLatin1()); bytes.append(char(1));
            bytes += QJsonDocument(sources).toJson(QJsonDocument::Compact);
            grid.onSources(reinterpret_cast<const uint8_t*>(bytes.constData()), bytes.size());
        };
        snapshot(false);
        auto* showSelf = grid.findChild<QCheckBox*>(QStringLiteral("streamGridShowSelf")); QVERIFY(showSelf);
        auto* ownTile = grid.findChild<QWidget*>(QStringLiteral("streamPreview_%1").arg(own)); QVERIFY(ownTile);
        auto* preview = ownTile->findChild<VideoRenderWidget*>(); QVERIFY(preview);
        QVERIFY(!showSelf->isChecked()); QVERIFY(ownTile->isHidden());
        QCOMPARE(grid.tileCount(), 0); QCOMPARE(grid.gridSide(), 0);
        QVERIFY(grid.findChildren<StreamPlayerWindow*>().isEmpty()); QVERIFY(ownTile->findChildren<QSlider*>().isEmpty());
        QTest::qWait(30);
        QCOMPARE(stream_get_info(publisher, &info), STREAM_OK); QCOMPARE(info.owners, 1u);
        QImage frame(16, 16, QImage::Format_RGB32); frame.fill(Qt::white);
        QSignalSpy preference(&grid, &StreamGridWindow::showSelfChanged);
        grid.setLocalPreview(channel, QVariant::fromValue(frame));
        showSelf->click(); QCOMPARE(preference.count(), 1); QCOMPARE(preference.at(0).at(0).toBool(), true);
        QVERIFY(ownTile->isVisible()); QCOMPARE(grid.tileCount(), 1); QCOMPARE(grid.gridSide(), 1);
        QCOMPARE(preview->grab().toImage().pixelColor(preview->rect().center()), QColor(Qt::white));
        grid.setLocalPreview(QString(64, 'd'), QVariant()); QCOMPARE(preview->grab().toImage().pixelColor(preview->rect().center()), QColor(Qt::white));
        grid.setLocalPreview(channel, QVariant()); QCOMPARE(preview->grab().toImage().pixelColor(preview->rect().center()), QColor(Qt::black));
        grid.setLocalPreview(channel, QVariant::fromValue(frame));
        QSignalSpy manage(&grid, &StreamGridWindow::publishRequested);
        QTest::mouseClick(preview, Qt::LeftButton); QTRY_COMPARE(manage.count(), 1);
        QCOMPARE(manage.at(0).at(0).toString(), channel); QCOMPARE(grid.focusedSource(), QByteArray());
        QVERIFY(grid.windowHandle());
        QTest::mouseClick(grid.windowHandle(), Qt::LeftButton, Qt::NoModifier, preview->mapTo(&grid, preview->rect().center()));
        QTRY_COMPARE(manage.count(), 2); // Доставка через нативное окно, включая внутренний QWidget поверхности Qt.
        snapshot(true);
        QPointer<StreamPlayerWindow> remote = grid.findChild<StreamPlayerWindow*>();
        QVERIFY(remote); auto* video = remote->findChild<VideoRenderWidget*>(); QVERIFY(video);
        QTRY_VERIFY(stream_get_info(publisher, &info) == STREAM_OK && info.owners == 2);
        QCOMPARE(grid.tileCount(), 2); QCOMPARE(grid.gridSide(), 2);
        showSelf->click(); QCOMPARE(preference.count(), 2); QCOMPARE(preference.at(1).at(0).toBool(), false);
        QVERIFY(ownTile->isHidden()); QCOMPARE(grid.tileCount(), 1); QCOMPARE(grid.gridSide(), 1);
        QCOMPARE(grid.findChild<StreamPlayerWindow*>(), remote.data());
        QCOMPARE(stream_get_info(publisher, &info), STREAM_OK); QCOMPARE(info.owners, 2u);
        grid.setLocalPreview(channel, QVariant::fromValue(frame));
        showSelf->click(); QVERIFY(ownTile->isVisible()); QCOMPARE(grid.gridSide(), 2);
        QImage small(40, 80, QImage::Format_RGB32); small.fill(Qt::green); video->setFrame(small);
        QVERIFY(!video->upscaleToFit());
        auto* gridFullscreen = grid.findChild<QPushButton*>(QStringLiteral("streamGridFullscreen")); QVERIFY(gridFullscreen);
        grid.showMaximized();
        QTRY_VERIFY(grid.isMaximized() && video->upscaleToFit());
        verifyFittedFrame(*video, small.size(), qRgb(0, 255, 0));
        gridFullscreen->click();
        QTRY_VERIFY(grid.isFullScreen() && video->upscaleToFit());
        QVERIFY(grid.focusedSource().isEmpty()); QVERIFY(ownTile->isVisible());
        verifyFittedFrame(*video, small.size(), qRgb(0, 255, 0));
        verifyFittedFrame(*preview, frame.size(), qRgb(255, 255, 255));
        gridFullscreen->click();
        QTRY_VERIFY(!grid.isFullScreen() && !video->upscaleToFit());
        QTest::mouseClick(video, Qt::LeftButton);
        QTRY_COMPARE(grid.focusedSource(), testPeerKey(inst)); QVERIFY(grid.isFullScreen()); QVERIFY(ownTile->isHidden());
        QTRY_COMPARE(QRect(video->mapTo(&grid, QPoint()), video->size()), grid.rect());
        QVERIFY(video->upscaleToFit());
        verifyFittedFrame(*video, small.size(), qRgb(0, 255, 0));
        auto* fullscreen = remote->findChild<QPushButton*>(QStringLiteral("streamFullscreen"));
        auto* close = remote->findChild<QPushButton*>(QStringLiteral("streamClose"));
        auto* panel = remote->findChild<QWidget*>(QStringLiteral("streamPlayerControlsArea")); QVERIFY(panel);
        auto* idle = remote->findChild<QTimer*>(QStringLiteral("streamFullscreenIdle")); QVERIFY(idle);
        idle->setInterval(400);
        QVERIFY(fullscreen && fullscreen->isVisible()); QVERIFY(close && close->isVisible());
        QVERIFY(grid.findChild<QWidget*>(QStringLiteral("streamGridControls"))->isHidden());
        QTest::mouseClick(fullscreen, Qt::LeftButton); QTRY_VERIFY(!grid.isFullScreen());
        QTest::mouseClick(fullscreen, Qt::LeftButton); QTRY_VERIFY(grid.isFullScreen());
        const auto center = video->rect().center();
        QTest::mouseMove(video, center);
        QTRY_VERIFY(panel->isHidden()); QCOMPARE(video->cursor().shape(), Qt::BlankCursor);
        QTest::mouseClick(video, Qt::LeftButton, Qt::NoModifier, center);
        QCoreApplication::processEvents(); QVERIFY(panel->isVisible()); QVERIFY(grid.isFullScreen());
        QCOMPARE(grid.focusedSource(), testPeerKey(inst));
        QTest::mouseClick(video, Qt::LeftButton, Qt::NoModifier, center);
        QTRY_COMPARE(grid.focusedSource(), QByteArray()); QVERIFY(!grid.isFullScreen());
        QCOMPARE(grid.findChild<StreamPlayerWindow*>(), remote.data());
        QVERIFY(video->cursor().shape() != Qt::BlankCursor);
        QTest::mouseClick(video, Qt::LeftButton); QTRY_COMPARE(grid.focusedSource(), testPeerKey(inst));
        auto* volume = remote->findChild<QSlider*>(); QVERIFY(volume); volume->setFocus();
        QTest::keyClick(volume, Qt::Key_Escape);
        QTRY_COMPARE(grid.focusedSource(), QByteArray());
        QVERIFY(!grid.isFullScreen()); QVERIFY(remote->isVisible()); QVERIFY(ownTile->isVisible());
        QVERIFY(!video->upscaleToFit());
        QCOMPARE(grid.findChild<StreamPlayerWindow*>(), remote.data());
        QCOMPARE(stream_get_info(publisher, &info), STREAM_OK); QCOMPARE(info.owners, 2u);
        QTest::mouseClick(video, Qt::LeftButton); QTRY_COMPARE(grid.focusedSource(), testPeerKey(inst));
        QTest::mouseClick(close, Qt::LeftButton); QTRY_COMPARE(grid.focusedSource(), QByteArray());
        QCOMPARE(grid.findChild<StreamPlayerWindow*>(), remote.data());
        video->setFrame(coordinateFrame()); zoomVideo(*video, 12000, video->rect().center());
        dragVideo(*video, video->rect().center(), video->rect().center() + QPoint(40, 20));
        QTest::qWait(20); QCOMPARE(grid.focusedSource(), QByteArray()); // Pan не считается кликом.
        grid.close(); QVERIFY(remote.isNull());
        QTRY_VERIFY(stream_get_info(publisher, &info) == STREAM_OK && info.owners == 1);
        DEBUG_INFO(DEBUG_CATEGORY_STREAM, "fixture multiview local preview: reader=0 audio=0; click/Esc/drag preserved remote owner");
#else
        QSKIP("Direct preview fixture requires Qt Multimedia and null audio");
#endif
    }

    void localPreviewOutput() {
#ifdef HAVE_STREAM_CAPTURE
        bool native = false;
#ifdef HAVE_STREAM_GPU_OUTPUT
#ifdef _WIN32
        native = QGuiApplication::platformName() == QStringLiteral("windows");
#else
        native = QGuiApplication::platformName() == QStringLiteral("xcb");
#endif
#endif
        const bool expectQt = !native || qEnvironmentVariableIntValue("UTUN_EXPECT_QT_OUTPUT");
        const auto level = g_debug_config.category_levels[DEBUG_CATEGORY_VIDEO];
        debug_set_category_level(DEBUG_CATEGORY_VIDEO, DEBUG_LEVEL_TRACE);
        previewPresents = 0; previewQtRoutes = 0; previewClosed = 0; previewCoalesced = 0;
        previewPrepared = 0; previewUnavailable = 0;
        debug_set_log_hook(observePreviewLog);
        const auto restore = qScopeGuard([&] { debug_set_log_hook(nullptr); debug_set_category_level(DEBUG_CATEGORY_VIDEO, level); });
        QWidget host; host.resize(640, 760);
        auto* layout = new QVBoxLayout(&host);
        CameraLatencyPanel camera(&host); layout->addWidget(&camera, 1);
        StreamGridWindow grid(channel, &host); layout->addWidget(&grid, 1);
        host.show();
        auto* publisherView = camera.findChild<VideoRenderWidget*>(QStringLiteral("streamCameraPreview")); QVERIFY(publisherView);
        const auto own = testPeerKey(inst, 1);
        const QJsonArray sources{QJsonObject{{"id", QString::fromLatin1(own.toHex())}, {"epoch", QStringLiteral("1")},
            {"name", "Preview"}, {"self", 1}}};
        QByteArray bytes = QByteArray::fromHex(channel.toLatin1()); bytes.append(char(1));
        bytes += QJsonDocument(sources).toJson(QJsonDocument::Compact);
        grid.onSources(reinterpret_cast<const uint8_t*>(bytes.constData()), bytes.size());
        auto* tileView = grid.findChild<VideoRenderWidget*>(QStringLiteral("streamGridLocalPreview")); QVERIFY(tileView);
        auto* showSelf = grid.findChild<QCheckBox*>(QStringLiteral("streamGridShowSelf")); QVERIFY(showSelf);
        QImage green(64, 64, QImage::Format_RGB32); green.fill(Qt::green);
        QImage red(64, 64, QImage::Format_RGBA8888); red.fill(Qt::red);
        QImage blue(64, 64, QImage::Format_RGBA8888); blue.fill(Qt::blue);
        if (native) QTRY_COMPARE_WITH_TIMEOUT(previewPrepared.load() + previewUnavailable.load(), 1u, 2500);
        QCOMPARE(previewPresents.load() + previewQtRoutes.load() + previewClosed.load(), 0u);
        camera.receive(green); grid.setLocalPreview(channel, QVariant::fromValue(red));
        QTRY_COMPARE_WITH_TIMEOUT(previewPresents.load() + previewQtRoutes.load(), 1u, 2500);
        QCOMPARE(previewClosed.load(), 0u);
        QVERIFY(!tileView->isVisible());
        grid.setLocalPreview(channel, QVariant::fromValue(blue));
        showSelf->click(); QVERIFY(tileView->isVisible());
        QTRY_COMPARE_WITH_TIMEOUT(previewPresents.load() + previewQtRoutes.load(), 2u, 2500);
        if (!expectQt && previewQtRoutes && qEnvironmentVariableIsEmpty("UTUN_REQUIRE_GPU_OUTPUT")) QSKIP("No usable hardware preview GPU");
        QCOMPARE(previewPresents.load(), expectQt ? 0u : 2u);
        QCOMPARE(previewQtRoutes.load(), expectQt ? 2u : 0u);

#if defined(HAVE_STREAM_GPU_OUTPUT) && !defined(_WIN32)
        std::unique_ptr<xcb_connection_t, decltype(&xcb_disconnect)> x(native && !expectQt ? xcb_connect(nullptr, nullptr) : nullptr, &xcb_disconnect);
        if (native && !expectQt) QVERIFY(x && !xcb_connection_has_error(x.get()));
#endif
        const auto pixel = [&](VideoRenderWidget* view, QPoint pos) -> QColor {
#if defined(HAVE_STREAM_GPU_OUTPUT) && !defined(_WIN32)
            if (x) {
                const auto pt = pos * view->devicePixelRatioF();
                const auto request = xcb_get_image(x.get(), XCB_IMAGE_FORMAT_Z_PIXMAP, xcb_drawable_t(view->winId()),
                    pt.x(), pt.y(), 1, 1, UINT32_MAX);
                std::unique_ptr<xcb_get_image_reply_t, decltype(&std::free)> reply(xcb_get_image_reply(x.get(), request, nullptr), &std::free);
                if (!reply || xcb_get_image_data_length(reply.get()) < 3) return {};
                const auto* bgr = xcb_get_image_data(reply.get());
                return QColor(bgr[2], bgr[1], bgr[0]);
            }
#endif
            return view->grab().toImage().pixelColor(pos * view->devicePixelRatioF());
        };
        bool readPixels = true;
#ifdef _WIN32
        readPixels = expectQt; // Нативный HWND композитора проверяем по фактическому Present.
#endif
        if (readPixels) {
            QTRY_COMPARE(pixel(publisherView, publisherView->rect().center()), QColor(Qt::green));
            QTRY_COMPARE(pixel(tileView, tileView->rect().center()), QColor(Qt::blue));
            // Квадратный кадр в широкой плитке вписывается целиком, с чёрными полями.
            QVERIFY(tileView->width() > tileView->height() + 10);
            QTRY_COMPARE(pixel(tileView, QPoint(2, tileView->height() / 2)), QColor(Qt::black));
        }
        if (native && !expectQt && readPixels) {
            const QSize initial = host.size();
            for (int step : {12, 24, 36, 24, 12, 0}) {
                host.resize(initial + QSize(step, step)); camera.receive(green.copy()); QTest::qWait(16);
                QCOMPARE(pixel(publisherView, publisherView->rect().center()), QColor(Qt::green));
                QCOMPARE(pixel(tileView, tileView->rect().center()), QColor(Qt::blue));
            }
        }
        QSignalSpy manage(&grid, &StreamGridWindow::publishRequested);
        QTest::mouseClick(tileView, Qt::LeftButton); QTRY_COMPARE(manage.count(), 1);

        for (int i = 0; i < 250; ++i) grid.setLocalPreview(channel, QVariant::fromValue(i % 2 ? red : blue));
        if (readPixels) QTRY_COMPARE(pixel(tileView, tileView->rect().center()), QColor(Qt::red));
        if (!expectQt) QTRY_VERIFY(previewCoalesced.load() > 0);
        showSelf->click(); QVERIFY(!tileView->isVisible());
        if (!expectQt) QTRY_COMPARE(previewClosed.load(), 1u);
        grid.setLocalPreview(channel, QVariant::fromValue(green));
        camera.receive(red);
        if (readPixels) QTRY_COMPARE(pixel(publisherView, publisherView->rect().center()), QColor(Qt::red));
        if (!expectQt) QCOMPARE(previewPresents.load(), 2u);
        showSelf->click();
        if (!expectQt) QTRY_COMPARE(previewPresents.load(), 3u);
        if (readPixels) QTRY_COMPARE(pixel(tileView, tileView->rect().center()), QColor(Qt::green));
        grid.setLocalPreview(channel, {});
        if (!expectQt) QTRY_COMPARE(previewClosed.load(), 2u);
        if (readPixels) QTRY_COMPARE(pixel(tileView, tileView->rect().center()), QColor(Qt::black));
        grid.setLocalPreview(channel, QVariant::fromValue(red));
        if (!expectQt) QTRY_COMPARE(previewPresents.load(), 4u);
        if (readPixels) QTRY_COMPARE(pixel(tileView, tileView->rect().center()), QColor(Qt::red));

        QImage pattern = green.copy();
        { QPainter painter(&pattern); painter.fillRect(QRect(32, 0, 32, 64), Qt::blue); }
        camera.receive(pattern); grid.setLocalPreview(channel, QVariant::fromValue(pattern));
        const auto left = [](VideoRenderWidget* v) { return v->rect().center() - QPoint(std::min(v->width(), v->height()) / 4, 0); };
        if (readPixels) QTRY_COMPARE(pixel(publisherView, left(publisherView)), QColor(Qt::green));
        camera.setPreviewMirrored(true);
        QVERIFY(publisherView->mirrored() && !tileView->mirrored());
        if (readPixels) {
            QTRY_COMPARE(pixel(publisherView, left(publisherView)), QColor(Qt::blue));
            QTRY_COMPARE(pixel(tileView, left(tileView)), QColor(Qt::green));
        }
        camera.setPreviewMirrored(false);
        if (readPixels) QTRY_COMPARE(pixel(publisherView, left(publisherView)), QColor(Qt::green));
        camera.receive({});
        if (!expectQt) {
            QTRY_COMPARE(previewClosed.load(), 3u);
            QTRY_COMPARE(previewPrepared.load(), 2u);
            QCOMPARE(previewPresents.load(), 4u);
        }
        if (readPixels) QTRY_COMPARE(pixel(publisherView, publisherView->rect().center()), QColor(Qt::black));
        QSignalSpy rate(&camera, &CameraLatencyPanel::previewRateChanged);
        camera.receive(green);
        if (!expectQt) QTRY_COMPARE(previewPresents.load(), 5u);
        if (readPixels) QTRY_COMPARE(pixel(publisherView, publisherView->rect().center()), QColor(Qt::green));
        for (int i = 0; i < 10; ++i) { camera.receive(green); camera.setPreviewMirrored(i % 2); }
        QTRY_VERIFY_WITH_TIMEOUT(rate.size() >= 2, 3000);
        const auto first = rate.at(0).at(0).toDouble();
        QVERIFY(first > 0 && first < 1.2); // Один кадр, перерисовки и повторная отправка того же QImage не учитываются.
        QCOMPARE(rate.at(1).at(0).toDouble(), 0.0);
        camera.receive(red, 1000, 7);
        QCOMPARE(rate.last().at(0).toDouble(), -1.0);
        rate.clear(); camera.receive({});
        QCOMPARE(rate.size(), 1); QCOMPARE(rate.last().at(0).toDouble(), -1.0);
#else
        QSKIP("Direct preview fixture requires Qt Multimedia");
#endif
    }

    void gridRenamesPreservePlayback_data() {
        QTest::addColumn<QString>("name");
        QTest::newRow("ordinary") << QString("Renamed source");
        QTest::newRow("unicode") << QString::fromUtf8("Новое имя 👩‍💻 «Источник»");
        QTest::newRow("empty-name") << QString();
    }

    void gridRenamesPreservePlayback() {
#if defined(TEST_NULL_AUDIO) && defined(HAVE_FFMPEG) && defined(HAVE_STREAM_CAPTURE)
        QFETCH(QString, name);
        if (publisher) { QCOMPARE(stream_publish_finish(publisher), STREAM_OK); stream_close(publisher); publisher = nullptr; }
        QCOMPARE(stream_publish_open(inst, group, nullptr, &publisher), STREAM_OK);
        stream_info info{}; QCOMPARE(stream_get_info(publisher, &info), STREAM_OK); epoch = info.descriptor.source_epoch;
        QVERIFY(SoundManager::instance()->init());
        StreamGridWindow grid(channel, nullptr, true); grid.show();
        QVERIFY(grid.findChild<QCheckBox*>(QStringLiteral("streamGridShowSelf"))->isChecked());
        const auto own = testPeerKey(inst, 1);
        QString ownName = "Own original", remoteName = "Remote original";
        auto snapshot = [&](bool valid = true, const QString& eventGroup = {}) {
            QJsonArray sources{
                QJsonObject{{"id", QString::fromLatin1(own.toHex())}, {"epoch", QString::number(epoch, 16)}, {"name", ownName}, {"self", 1}},
                QJsonObject{{"id", QString::fromLatin1(testPeerKey(inst).toHex())}, {"epoch", QString::number(epoch, 16)}, {"name", remoteName}, {"self", 0}}};
            QByteArray bytes = QByteArray::fromHex((eventGroup.isEmpty() ? channel : eventGroup).toLatin1());
            bytes.append(char(valid)); bytes += QJsonDocument(sources).toJson(QJsonDocument::Compact);
            grid.onSources(reinterpret_cast<const uint8_t*>(bytes.constData()), bytes.size());
        };
        snapshot();
        QPointer<QWidget> local = grid.findChild<QWidget*>(QStringLiteral("streamPreview_%1").arg(own)); QVERIFY(local);
        QPointer<StreamPlayerWindow> remote = grid.findChild<StreamPlayerWindow*>(); QVERIFY(remote);
        QPointer<QLabel> localTitle, remoteTitle;
        for (auto* label : local->findChildren<QLabel*>()) if (label->text() == ownName) localTitle = label;
        for (auto* label : remote->findChildren<QLabel*>()) if (label->text() == remoteName) remoteTitle = label;
        QVERIFY(localTitle); QVERIFY(remoteTitle);
        QPointer<VideoRenderWidget> preview = local->findChild<VideoRenderWidget*>(); QVERIFY(preview);
        QImage frame(16, 16, QImage::Format_RGB32); frame.fill(Qt::white);
        grid.setLocalPreview(channel, QVariant::fromValue(frame));
        QPointer<VideoRenderWidget> video = remote->findChild<VideoRenderWidget*>(); QVERIFY(video);
        auto* volume = remote->findChild<QSlider*>(); QVERIFY(volume); volume->setValue(37);
        QTRY_VERIFY(stream_get_info(publisher, &info) == STREAM_OK && info.owners == 2);
        QTest::mouseClick(video, Qt::LeftButton); QTRY_COMPARE(grid.focusedSource(), testPeerKey(inst));
        QVERIFY(grid.isFullScreen()); QVERIFY(local->isHidden());
        QSignalSpy titles(remote, &QWidget::windowTitleChanged);
        ownName = name.isEmpty() ? QString() : name + " / local";
        remoteName = name.isEmpty() ? QString() : name + " / remote";
        const QString expectedLocal = name.isEmpty() ? QString::fromLatin1(own.toHex()) : ownName;
        const QString expectedRemote = name.isEmpty() ? QString::fromLatin1(testPeerKey(inst).toHex()) : remoteName;
        snapshot(false); snapshot(true, QString(64, 'd'));
        QCOMPARE(localTitle->text(), QString("Own original")); QCOMPARE(remoteTitle->text(), QString("Remote original"));
        snapshot();
        QCOMPARE(localTitle->text(), expectedLocal); QCOMPARE(localTitle->toolTip(), expectedLocal);
        QCOMPARE(remoteTitle->text(), expectedRemote); QCOMPARE(remoteTitle->toolTip(), expectedRemote);
        QCOMPARE(remote->windowTitle(), QString("Live stream: %1").arg(expectedRemote)); QCOMPARE(titles.count(), 1);
        snapshot(); QCOMPARE(titles.count(), 1);
        QVERIFY(local); QVERIFY(remote); QVERIFY(preview); QVERIFY(video);
        QCOMPARE(grid.findChild<StreamPlayerWindow*>(), remote.data()); QCOMPARE(remote->findChild<VideoRenderWidget*>(), video.data());
        QCOMPARE(preview->grab().toImage().pixelColor(preview->rect().center()), QColor(Qt::white)); QCOMPARE(volume->value(), 37);
        QCOMPARE(grid.focusedSource(), testPeerKey(inst)); QVERIFY(grid.isFullScreen()); QVERIFY(local->isHidden());
        QCOMPARE(stream_get_info(publisher, &info), STREAM_OK); QCOMPARE(info.owners, 2u); QCOMPARE(info.descriptor.source_epoch, epoch);
        // Неудачный reader должен повторно открыться с последним именем, без сброса соседнего preview.
        gui_stream_detach(inst); QTRY_VERIFY(remote->failed());
        remoteName = QString::fromUtf8("После переподключения 🧑‍💻"); snapshot();
        QCOMPARE(remoteTitle->text(), remoteName); QVERIFY(gui_stream_attach(inst));
        QTRY_VERIFY_WITH_TIMEOUT(remote.isNull(), 2500);
        auto* retried = grid.findChild<StreamPlayerWindow*>(); QVERIFY(retried);
        QCOMPARE(retried->windowTitle(), QString("Live stream: %1").arg(remoteName));
        bool currentCaption = false;
        for (auto* label : retried->findChildren<QLabel*>())
            currentCaption |= label->text() == remoteName && label->toolTip() == remoteName;
        QVERIFY(currentCaption); QVERIFY(local); QVERIFY(preview);
        QCOMPARE(preview->grab().toImage().pixelColor(preview->rect().center()), QColor(Qt::white));
        QTRY_VERIFY(stream_get_info(publisher, &info) == STREAM_OK && info.owners == 2);
        grid.close(); QTRY_VERIFY(stream_get_info(publisher, &info) == STREAM_OK && info.owners == 1);
#else
        QSKIP("Rename fixture requires null audio, FFmpeg and Qt Multimedia");
#endif
    }

    void boundedBatchesAndNotifications() {
        QCOMPARE(stream_publish_finish(publisher), STREAM_OK); stream_close(publisher); publisher = nullptr;
        QCOMPARE(stream_publish_open(inst, group, nullptr, &publisher), STREAM_OK);
        stream_info info{}; QCOMPARE(stream_get_info(publisher, &info), STREAM_OK); epoch = info.descriptor.source_epoch;
        mediaPts = frameId = 0; revision = 1;
        unsigned notifications = 0;
        struct Readers { ~Readers() { gui_stream_stop(301); gui_stream_stop(302); } } readers;
        QVERIFY(gui_stream_open(301, channel, inst->my_ed25519_pubkey, epoch, [](void* arg) { ++*static_cast<unsigned*>(arg); }, &notifications));
        QVERIFY(gui_stream_open(302, channel, inst->my_ed25519_pubkey, epoch));
        StreamRecord opened;
        QVERIFY(receive(301, opened)); QCOMPARE(opened.kind, StreamRecordKind::Opened);
        QVERIFY(receive(302, opened)); QCOMPARE(opened.kind, StreamRecordKind::Opened);
        const QByteArray frame(1500, 'k'); const QList<QByteArray> audio(5, QByteArray("opus"));
        publish(frame, audio, 1); // Начальный KEY единственный: оба cursor фиксируют PTS=100000.
        stream_media_status status{};
        QTRY_VERIFY(gui_stream_status(301, status) && status.initialized);
        QTRY_VERIFY(gui_stream_status(302, status) && status.initialized);
        for (unsigned i = 1; i < 10; i++) { publish(frame, audio, 3); uasync_poll(ua, 0); }
        auto batch = [&](uint64_t id, unsigned video, int64_t ahead, std::deque<StreamRecord>& out) {
            QElapsedTimer elapsed; elapsed.start();
            while (elapsed.elapsed() < 1000) {
                if (gui_stream_pull_batch(id, out, 100000, video, ahead)) return true;
                QTest::qWait(1);
            }
            return false;
        };
        std::deque<StreamRecord> records;
        QVERIFY(batch(301, 2, 1000000, records));
        QVERIFY(records.size() > 2); QVERIFY(records.size() <= STREAM_VIEWER_BATCH_RECORDS);
        unsigned videos = 0, audios = 0, batches = 1;
        uint64_t lastVideo = 0, lastAudio = 0;
        auto consume = [&] {
            for (const auto& record : records) {
                if (record.kind == StreamRecordKind::Video) {
                    uint64_t expected = videos ? 200000 + (videos - 1) / 3 * 100000 + (videos - 1) % 3 * 100000 / 3 : 100000;
                    QCOMPARE(record.pts, expected);
                    QCOMPARE(record.data, frame); lastVideo = record.pts; videos++;
                } else if (record.kind == StreamRecordKind::Audio) {
                    QCOMPARE(record.pts, uint64_t(100000 + audios * 20000)); lastAudio = record.pts; audios++;
                }
            }
            records.clear();
        };
        consume(); QCOMPARE(videos, 2u); QVERIFY(audios > 0);
        unsigned before = notifications; QTest::qWait(20); QCOMPARE(notifications, before);
        // Видео приостановлено потребителем: звук продолжается, video cursor остаётся на третьем кадре.
        QVERIFY(batch(301, 0, 1000000, records)); batches++;
        for (const auto& record : records) QCOMPARE(record.kind, StreamRecordKind::Audio);
        consume(); QCOMPARE(videos, 2u);
        QVERIFY(batch(301, 2, -1, records)); batches++;
        for (const auto& record : records) QCOMPARE(record.kind, StreamRecordKind::Video);
        consume(); QCOMPARE(videos, 4u);
        QVERIFY(batch(302, 2, -1, records)); QCOMPARE(records.front().pts, uint64_t(100000)); records.clear();
        QCOMPARE(stream_publish_finish(publisher), STREAM_OK);
        bool ended = false;
        for (unsigned i = 0; i < 50 && !ended; i++) {
            QVERIFY(batch(301, 2, 1000000, records)); batches++;
            QVERIFY(records.size() <= STREAM_VIEWER_BATCH_RECORDS);
            for (const auto& record : records) {
                QVERIFY(record.kind != StreamRecordKind::Closed && record.kind != StreamRecordKind::Gap);
                if (record.kind == StreamRecordKind::End) { QCOMPARE(&record, &records.back()); ended = true; }
            }
            consume();
        }
        QVERIFY(ended); QCOMPARE(videos, 28u); QCOMPARE(audios, 50u); QVERIFY(batches < 28);
        gui_stream_stop(301); before = notifications; QTest::qWait(20); QCOMPARE(notifications, before);
        DEBUG_INFO(DEBUG_CATEGORY_STREAM,
            "fixture batches: video=%u audio=%u batches=%u last_video=%llu last_audio=%llu signals=%u independent_readers=1",
            videos, audios, batches, (unsigned long long)lastVideo, (unsigned long long)lastAudio, notifications);
    }

#ifdef CHATGUI_POSE
    void poseCameras() {
        qputenv("UTUN_STREAM_CAPTURE_FIXTURE", "camera");
        auto restore = qScopeGuard([] { qunsetenv("UTUN_STREAM_CAPTURE_FIXTURE"); });
        StreamPublishEngine engine;
        MotionWindow window({}, {}, &engine, nullptr);
        window.show();
        auto* list = window.findChild<QComboBox*>("poseSource");
        auto* add = window.findChild<QPushButton*>("poseAdd");
        auto* spread = window.findChild<QSpinBox*>("poseSpread");
        QVERIFY(list && add && spread);
        QCOMPARE(spread->value(), 300);
        QTRY_COMPARE_WITH_TIMEOUT(list->count(), 3, 5000);
        list->setCurrentIndex(0); add->click();
        list->setCurrentIndex(1); add->click();
        auto* first = window.findChild<QWidget*>("poseView1");
        auto* second = window.findChild<QWidget*>("poseView2");
        QVERIFY(first && second);
        QTRY_VERIFY_WITH_TIMEOUT(first->property("stamp").toLongLong() > 0 && second->property("stamp").toLongLong() > 0, 5000);
        const auto color = [](QWidget* view) { return view->grab().toImage().pixelColor(view->rect().center()); };
        QVERIFY(color(first).red() > 200);
        QVERIFY(color(second).blue() > 200);
        auto* options = window.findChild<QToolButton*>("poseCameraSettings2");
        QVERIFY(options && options->isVisible());
        QVERIFY(window.findChild<QToolButton*>("poseCameraSettings3")->isHidden());
        auto* delay = window.findChild<QSpinBox*>("poseDelay2");
        QVERIFY(delay);
        QSignalSpy settings(&window, &MotionWindow::settingsChanged);
        delay->setValue(120); spread->setValue(400);
        QCOMPARE(settings.count(), 2);
        QCOMPARE(QJsonDocument::fromJson(settings.last()[0].toString().toUtf8()).object()["spread"].toInt(), 400);
        options->click();
        QPointer<QWidget> panel = window.findChild<QWidget*>("poseCameraDialog2");
        QVERIFY(panel && panel->isVisible());
        auto* size = panel->findChild<QComboBox*>("poseResolution");
        auto* fps = panel->findChild<QComboBox*>("poseFps");
        auto* apply = panel->findChild<QPushButton*>("poseApplyMode");
        QVERIFY(size && fps && apply && !apply->isEnabled());
        QCOMPARE(size->currentData().toSize(), QSize(640, 360));
        QCOMPARE(fps->currentData().toInt(), 30);
        QCOMPARE(fps->count(), 2);
        fps->setCurrentIndex(fps->findData(60));
        QVERIFY(apply->isEnabled());
        size->setCurrentIndex(size->findData(QSize(320, 180)));
        QCOMPARE(fps->count(), 1);
        QCOMPARE(fps->currentData().toInt(), 15);
        const auto firstPts = first->property("stamp").toLongLong();
        apply->click();
        QTRY_COMPARE(settings.count(), 3);
        QCOMPARE(delay->value(), 120);
        QCOMPARE(spread->value(), 400);
        QTRY_VERIFY(first->property("stamp").toLongLong() > firstPts);
        QVERIFY(!apply->isEnabled());
        auto focus = [&] { return panel->findChild<QSlider*>("cameraControl_2"); };
        auto automatic = [&] { return panel->findChild<QCheckBox*>("cameraControl_1"); };
        QTRY_VERIFY(automatic() && automatic()->isEnabled() && automatic()->isChecked());
        QVERIFY(focus() && !focus()->isEnabled());
        automatic()->click();
        QTRY_VERIFY(focus() && focus()->isEnabled());
        focus()->setValue(8);
        QTRY_VERIFY(color(second).green() > 200);
        QVERIFY(color(first).red() > 200);
        auto* remove = window.findChild<QPushButton*>("poseRemove2");
        QVERIFY(remove);
        remove->click();
        QTRY_VERIFY(!panel);
        QVERIFY(options->isHidden());
        list->setCurrentIndex(1); add->click();
        options->click();
        panel = window.findChild<QWidget*>("poseCameraDialog2");
        QVERIFY(panel);
        QCOMPARE(panel->findChild<QComboBox*>("poseResolution")->currentData().toSize(), QSize(320, 180));
        QCOMPARE(panel->findChild<QComboBox*>("poseFps")->currentData().toInt(), 15);
        QCOMPARE(delay->value(), 120);
        QTRY_VERIFY(color(second).blue() > 200);
        if (qEnvironmentVariableIsSet("UTUN_TEST_POSE_INFERENCE")) {
            auto* start = window.findChild<QPushButton*>("poseStart");
            auto* mode = window.findChild<QLabel*>("poseMode");
            QVERIFY(start && mode);
            auto before = mode->text();
            start->click();
            QTRY_VERIFY_WITH_TIMEOUT(mode->text() != before, 90000);
            start->click();
        }
    }

    void poseSharedCameraSettings() {
        qputenv("UTUN_STREAM_CAPTURE_FIXTURE", "camera");
        auto restore = qScopeGuard([] { qunsetenv("UTUN_STREAM_CAPTURE_FIXTURE"); });
        StreamPublishEngine engine;
        QTRY_COMPARE(engine.sources().size(), 4);
        StreamPublishConfig cfg;
        cfg.source = engine.sources().first();
        cfg.video.width = 640; cfg.video.height = 360; cfg.video.fps = 30;
        engine.setPreview(true, cfg);
        QTRY_VERIFY(engine.cameraControlsAvailable(cfg.source.id));
        MotionWindow window({}, {}, &engine, nullptr);
        window.show();
        window.findChild<QPushButton*>("poseAdd")->click();
        auto* options = window.findChild<QToolButton*>("poseCameraSettings1");
        QVERIFY(options && options->isVisible() && options->isEnabled());
        options->click();
        QPointer<QWidget> panel = window.findChild<QWidget*>("poseCameraDialog1");
        QVERIFY(panel && !panel->findChild<QComboBox*>("poseResolution"));
        // Второй запрос чтения заменяет первый в IPC. Оба окна должны увидеть один снимок.
        auto* broadcast = new CameraControlsDialog(engine, cfg.source.id, cfg.source.name, &window);
        broadcast->show();
        QTRY_VERIFY(broadcast->findChild<QCheckBox*>("cameraControl_1"));
        QTRY_VERIFY(panel->findChild<QCheckBox*>("cameraControl_1"));
        panel->findChild<QCheckBox*>("cameraControl_1")->click();
        QTRY_VERIFY(panel->findChild<QSlider*>("cameraControl_2")->isEnabled());
        QTRY_VERIFY(broadcast->findChild<QSlider*>("cameraControl_2")->isEnabled());
        QCOMPARE(engine.cameraMode().size, QSize(640, 360));
        broadcast->close();
        engine.setPreview(false, cfg);
        QTRY_VERIFY(!panel && !options->isEnabled());
    }

    void poseVideoOnly() {
        if (!LiveVideoEncoder::hasEncoder("libx264")) QSKIP("libx264 unavailable");
        if (publisher) { QCOMPARE(stream_publish_finish(publisher), STREAM_OK); stream_close(publisher); publisher = nullptr; }
        QCOMPARE(stream_publish_open(inst, group, nullptr, &publisher), STREAM_OK);
        stream_info info{};
        QCOMPARE(stream_get_info(publisher, &info), STREAM_OK);
        LiveVideoConfig config;
        config.width = 160; config.height = 90; config.backend = QStringLiteral("libx264");
        LiveVideoEncoder codec;
        QVERIFY2(codec.open(config, LiveVideoEncoder::Backend::SoftwareOnly), qPrintable(codec.error()));
        QImage image(160, 90, QImage::Format_RGB32);
        image.fill(Qt::green);
        // cv::COLOR_YUV2BGR_NV12 ожидает BT.601 limited. При BT.709 у зелёного Y=173.
        Pose::Frame input;
        QVERIFY(Pose::pack(input, image));
        QVERIFY(std::abs(int(uchar(input.pixels[0])) - 145) <= 1);
        QList<LiveEncodedFrame> encoded;
        QVERIFY(codec.encode(image, 100000, true, encoded));
        QCOMPARE(encoded.size(), 1);
        {
            Pose::Receiver receiver(channel, testPeerKey(inst), info.descriptor.source_epoch);
            QTRY_VERIFY_WITH_TIMEOUT(stream_get_info(publisher, &info) == STREAM_OK && info.owners == 2, 4000);
            mediaPts = frameId = 0;
            revision = 1; rotation = 90;
            publish(encoded.front().data);
            std::deque<Pose::Frame> frames;
            QTRY_VERIFY_WITH_TIMEOUT(!frames.empty() || !(frames = receiver.drain()).empty(), 4000);
            QCOMPARE(frames.front().size, QSize(90, 160));
            QVERIFY(frames.front().time > 0);
            LiveVideoRgbConverter converter;
            auto view = Pose::preview(frames.front(), converter);
            QCOMPARE(view.size(), frames.front().size);
            QVERIFY(view.pixelColor(32, 32).green() > 200);
        }
        QTRY_VERIFY_WITH_TIMEOUT(stream_get_info(publisher, &info) == STREAM_OK && info.owners == 1, 4000);
    }
#endif

    void ordinaryPlaybackStartup_data() {
        QTest::addColumn<bool>("low");
        QTest::newRow("low-latency") << true;
        QTest::newRow("low-glitches") << false;
    }

    void ordinaryPlaybackStartup() {
#if defined(TEST_NULL_AUDIO) && defined(HAVE_FFMPEG)
        QFETCH(bool, low);
        if (!LiveVideoEncoder::hasEncoder("libx264")) QSKIP("libx264 unavailable");
        auto* sound = SoundManager::instance(); QVERIFY(sound->init());
        const auto output = sound->playbackDevice(), capture = sound->captureDevice();
        const auto oldRoute = sound->directAlsa();
        const auto oldMode = streamPlaybackPreference.load();
        const auto oldVideo = streamPlaybackExtraMs.exchange(0), oldAudio = streamPlaybackAudioExtraMs.exchange(40);
        const auto oldAlsaError = alsaOpenError.exchange(-ENODEV);
        const auto cleanup = qScopeGuard([&] {
            debug_set_log_hook(nullptr); startupPartsFixture = -1; countDecoderOutput = false;
            alsaOpenError = oldAlsaError; sound->setLinuxAudioRouting(output, capture, oldRoute);
            streamPlaybackExtraMs = oldVideo; streamPlaybackAudioExtraMs = oldAudio; streamPlaybackModeChanged(oldMode, false);
        });
        sound->setLinuxAudioRouting({}, capture, true);
        constexpr uint64_t warmupOutput = UINT64_MAX;
        QVERIFY(sound->attachTimedStream(warmupOutput, [](float*, unsigned, const SoundManager::StreamRender&) {}));
        const auto detach = qScopeGuard([&] { sound->detachStream(warmupOutput); });
        QTRY_VERIFY_WITH_TIMEOUT(sound->outputAvailable(), 1200);
        streamPlaybackModeChanged(low ? StreamPlaybackPreference::LowLatency : StreamPlaybackPreference::LowGlitches, false);
        startupVideoPts = startupAudioPts = firstShownPts = -1; startupReadyPcm = startupVideoReserve = -1;
        decoderOutputs = 0; countDecoderOutput = true; nonzeroSamples = 0; startupPartsFixture = 7;
        debug_set_log_hook(observeStartupPts);

        LiveVideoConfig config; config.width = config.height = 64; config.backend = QStringLiteral("libx264"); config.manualKeyframes = true;
        LiveVideoEncoder codec; QVERIFY2(codec.open(config, LiveVideoEncoder::Backend::SoftwareOnly), qPrintable(codec.error()));
        auto opus = std::unique_ptr<opus_codec_encoder_t, decltype(&opus_codec_encoder_destroy)>(
            opus_codec_encoder_create(48000, 2), opus_codec_encoder_destroy);
        QVERIFY(opus);
        if (publisher) { QCOMPARE(stream_publish_finish(publisher), STREAM_OK); stream_close(publisher); publisher = nullptr; }
        QCOMPARE(stream_publish_open(inst, group, nullptr, &publisher), STREAM_OK);
        QCOMPARE(stream_publish_set_audio_enabled(publisher, 1), STREAM_OK);
        stream_info info{}; QCOMPARE(stream_get_info(publisher, &info), STREAM_OK);
        StreamPlayerWindow window(channel, testPeerKey(inst), info.descriptor.source_epoch, "Ordinary startup");
        QSignalSpy shown(&window, &StreamPlayerWindow::framePresented); window.show();
        QImage image(config.width, config.height, QImage::Format_RGB32); image.fill(Qt::green);
        const auto send = [&](unsigned i) {
            const uint64_t pts = 1 + uint64_t(i) * 20000;
            QList<LiveEncodedFrame> encoded; QVERIFY(codec.encode(image, pts, i == 0, encoded));
            QCOMPARE(encoded.size(), 1); QCOMPARE(encoded.front().key, i == 0);
            const auto& data = encoded.front().data;
            int16_t pcm[1920];
            for (unsigned j = 0; j < 960; ++j) pcm[2 * j] = pcm[2 * j + 1] = int16_t(7000 * std::sin((i * 960 + j) * 0.075));
            uint8_t bytes[1275]; const int length = opus_codec_encode(opus.get(), pcm, 960, bytes, sizeof(bytes)); QVERIFY(length > 0);
            stream_media_block block{}; block.format = {64, 64, 0, STREAM_MEDIA_H264, STREAM_MEDIA_OPUS_STEREO, 1};
            block.video_count = block.audio_count = 1;
            block.video[0] = {i + 1, pts, uint32_t(data.size()), 0, uint32_t(data.size()), uint8_t(i == 0 ? STREAM_MEDIA_KEY : 0),
                              reinterpret_cast<const uint8_t*>(data.constData())};
            block.audio[0] = {pts, uint32_t(length), 960, bytes};
            uint8_t wire[7080]; size_t size = 0;
            QCOMPARE(stream_media_encode(&block, wire, sizeof(wire), &size), STREAM_OK);
            QCOMPARE(stream_publish_block(publisher, wire, size), STREAM_OK);
        };
        send(0);
        QTRY_VERIFY_WITH_TIMEOUT(decoderOutputs.load() >= 1, 1200);
        for (unsigned i = 1; i <= 62; ++i) send(i);
        QTRY_VERIFY_WITH_TIMEOUT(decoderOutputs.load() >= (low ? 60u : 34u), 2200);
        QVERIFY(shown.isEmpty());
        QCOMPARE(nonzeroSamples.load(), uint64_t(0));
        // Фиксируем границу истории, чтобы измерить выбранный запас, а не кадры, пришедшие во время подготовки PCM.
        startupPartsFixture = 8;
        QTRY_VERIFY_WITH_TIMEOUT(!shown.isEmpty(), 1800);
        QCOMPARE(firstShownPts.load(), startupVideoPts.load());
        QCOMPARE(startupVideoPts.load(), startupAudioPts.load());
        QVERIFY(startupVideoPts.load() >= (low ? 1200001 : 660001));
        QVERIFY(startupVideoReserve.load() <= (low ? 40000 : 580000));
        for (unsigned i = 63; i <= 68; ++i) { send(i); QTest::qWait(10); }
        QTRY_VERIFY_WITH_TIMEOUT(nonzeroSamples.load() > 0, 1200);
        QVERIFY(!window.failed()); window.stop();
#else
        QSKIP("Ordinary startup fixture requires FFmpeg and null audio");
#endif
    }

    void startupDecoderRetry_data() { ordinaryPlaybackStartup_data(); }

    void startupDecoderRetry() {
#if defined(TEST_NULL_AUDIO) && defined(HAVE_FFMPEG)
        QFETCH(bool, low);
        if (!LiveVideoEncoder::hasEncoder("libx264")) QSKIP("libx264 unavailable");
        QVERIFY(SoundManager::instance()->init());
        const auto oldMode = streamPlaybackPreference.load();
        const auto cleanup = qScopeGuard([&] {
            startupDecodeMs = 0; startupPartsFixture = -1; streamPlaybackModeChanged(oldMode, false);
        });
        streamPlaybackModeChanged(low ? StreamPlaybackPreference::LowLatency : StreamPlaybackPreference::LowGlitches, false);
        if (publisher) { QCOMPARE(stream_publish_finish(publisher), STREAM_OK); stream_close(publisher); publisher = nullptr; }
        QCOMPARE(stream_publish_open(inst, group, nullptr, &publisher), STREAM_OK);
        QCOMPARE(stream_publish_set_audio_enabled(publisher, 0), STREAM_OK);
        stream_info info{}; QCOMPARE(stream_get_info(publisher, &info), STREAM_OK); epoch = info.descriptor.source_epoch;
        LiveVideoConfig config; config.width = 160; config.height = 90; config.backend = QStringLiteral("libx264");
        LiveVideoEncoder codec; QVERIFY2(codec.open(config, LiveVideoEncoder::Backend::SoftwareOnly), qPrintable(codec.error()));
        QImage image(config.width, config.height, QImage::Format_RGB32); image.fill(Qt::green);
        QList<LiveEncodedFrame> encoded; QVERIFY(codec.encode(image, 1, true, encoded));
        QCOMPARE(encoded.size(), 1);
        const auto key = encoded.front().data;
        startupPartsFixture = 7; startupDecodeMs = 65;
        StreamGridWindow grid(channel); grid.show();
        QJsonArray sources{QJsonObject{{"id", QString::fromLatin1(testPeerKey(inst).toHex())}, {"epoch", QString::number(epoch, 16)},
            {"name", "Slow decoder"}, {"self", 0}}};
        QByteArray bytes = QByteArray::fromHex(channel.toLatin1()); bytes.append(char(1));
        bytes += QJsonDocument(sources).toJson(QJsonDocument::Compact);
        grid.onSources(reinterpret_cast<const uint8_t*>(bytes.constData()), bytes.size());
        QPointer<StreamPlayerWindow> player = grid.findChild<StreamPlayerWindow*>(); QVERIFY(player);
        QSignalSpy initial(player, &StreamPlayerWindow::framePresented);
        QTimer sender;
        connect(&sender, &QTimer::timeout, this, [&] { publish(key, {}, 3); });
        sender.start(100); QTest::qWait(low ? 550 : 1100); startupPartsFixture = 8;
        QTRY_VERIFY_WITH_TIMEOUT(player && player->finished(), 5500);
        QVERIFY(!player->failed()); QVERIFY(initial.isEmpty());
        QTest::qWait(900); QVERIFY(player); QCOMPARE(grid.tileCount(), 1);
        const auto released = [&] { auto* current = player.data(); return current && current->released(); };
        QTRY_VERIFY(released());
        auto* retry = player->findChild<QPushButton*>("streamDecoderRetry");
        QVERIFY(retry && retry->isVisible() && !retry->icon().isNull());
        startupDecodeMs = 0;
        QTest::mouseClick(retry, Qt::LeftButton);
        QTRY_VERIFY(player.isNull());
        auto* fresh = grid.findChild<StreamPlayerWindow*>(); QVERIFY(fresh);
        QSignalSpy shown(fresh, &StreamPlayerWindow::framePresented);
        QTRY_VERIFY_WITH_TIMEOUT(!shown.isEmpty(), 2200);
        QCOMPARE(grid.tileCount(), 1); grid.close();
#else
        QSKIP("Slow decoder fixture requires FFmpeg and null audio");
#endif
    }

    void stripedAudioStartup_data() {
        QTest::addColumn<QString>("scenario"); QTest::addColumn<bool>("mixed");
        QTest::newRow("seek-dedicated") << QStringLiteral("seek") << false;
        QTest::newRow("seek-mixed") << QStringLiteral("seek") << true;
        QTest::newRow("missing-mixed") << QStringLiteral("missing") << true;
        QTest::newRow("gap-mixed") << QStringLiteral("gap") << true;
        QTest::newRow("warmup-mixed") << QStringLiteral("warmup") << true;
        QTest::newRow("warmup-dedicated") << QStringLiteral("warmup") << false;
    }

    void stripedAudioStartup() {
#if defined(TEST_NULL_AUDIO) && defined(HAVE_FFMPEG)
        QFETCH(QString, scenario); QFETCH(bool, mixed);
        if (!LiveVideoEncoder::hasEncoder("libx264")) QSKIP("libx264 unavailable");
        auto* sound = SoundManager::instance(); QVERIFY(sound->init());
        const auto output = sound->playbackDevice(), capture = sound->captureDevice();
        const auto oldRoute = sound->directAlsa();
        const auto previousMode = streamPlaybackPreference.load();
        const auto videoReserve = streamPlaybackExtraMs.exchange(20), audioExtra = streamPlaybackAudioExtraMs.exchange(40);
        const auto oldAlsaError = alsaOpenError.exchange(-ENODEV);
        const auto cleanup = qScopeGuard([&] {
            debug_set_log_hook(nullptr); alsaOpenError = oldAlsaError; sound->setLinuxAudioRouting(output, capture, oldRoute);
            holdStartupEdge = false;
            streamPlaybackExtraMs = videoReserve; streamPlaybackAudioExtraMs = audioExtra;
            streamPlaybackModeChanged(previousMode, false);
        });
        sound->setLinuxAudioRouting({}, capture, mixed);
        // Тестовый ALSA без hw-устройства отдаёт общий выход в Null без ожидания занятого устройства.
        constexpr uint64_t warmupOutput = UINT64_MAX;
        const auto detachWarmup = qScopeGuard([&] { if (mixed) sound->detachStream(warmupOutput); });
        if (mixed) {
            QVERIFY(sound->attachTimedStream(warmupOutput, [](float*, unsigned, const SoundManager::StreamRender&) {}));
            QTRY_VERIFY_WITH_TIMEOUT(sound->outputAvailable(), 1200);
        }
        streamPlaybackModeChanged(StreamPlaybackPreference::LowLatency, false);
        startupVideoPts = -1; startupAudioPts = -1; firstShownPts = -1;
        startupReanchorPts = -1; startupReadyPcm = -1; startupVideoReserve = -1; startupTimedOut = false;
        nonzeroSamples = 0; directSamples = 0;
        const auto level = g_debug_config.category_levels[DEBUG_CATEGORY_VIDEO];
        auto restoreVideo = qScopeGuard([&] { debug_set_category_level(DEBUG_CATEGORY_VIDEO, level); });
        debug_set_category_level(DEBUG_CATEGORY_VIDEO, DEBUG_LEVEL_INFO);
        decoderOpens = 0; deltaTurns = 0;
        debug_set_log_hook(observeStartupPts);

        LiveVideoConfig config; config.width = 64; config.height = 32; config.backend = QStringLiteral("libx264");
        LiveVideoEncoder codec; QVERIFY2(codec.open(config, LiveVideoEncoder::Backend::SoftwareOnly), qPrintable(codec.error()));
        QImage stripe(config.width, config.height, QImage::Format_RGB32); stripe.fill(Qt::green);
        QList<LiveEncodedFrame> encoded; QVERIFY(codec.encode(stripe, 1, true, encoded));
        QCOMPARE(encoded.size(), 1); QVERIFY(encoded.front().key);
        const auto key = encoded.front().data;
        const auto configSize = stream_read_be(reinterpret_cast<const uint8_t*>(key.constData()), 4);
        const auto accessUnit = key.mid(4 + qsizetype(configSize)); QVERIFY(!accessUnit.isEmpty());
        std::unique_ptr<opus_codec_encoder_t, decltype(&opus_codec_encoder_destroy)> opus(opus_codec_encoder_create(48000, 2), opus_codec_encoder_destroy);
        QVERIFY(opus); int16_t pcm[1920];
        for (unsigned i = 0; i < 960; ++i) pcm[2 * i] = pcm[2 * i + 1] = int16_t(7000 * std::sin(i * 0.075));
        uint8_t bytes[1275]; const int length = opus_codec_encode(opus.get(), pcm, 960, bytes, sizeof(bytes)); QVERIFY(length > 0);

        if (publisher) { QCOMPARE(stream_publish_finish(publisher), STREAM_OK); stream_close(publisher); publisher = nullptr; }
        stream_parameters direct{}; direct.n = 1; direct.block_size = STREAM_DIRECT_SIZE;
        QCOMPARE(stream_publish_open(inst, group, &direct, &publisher), STREAM_OK);
        QCOMPARE(stream_publish_set_audio_enabled(publisher, 1), STREAM_OK);
        stream_info info{}; QCOMPARE(stream_get_info(publisher, &info), STREAM_OK);
        const auto publishBlock = [this](const stream_media_block& block) {
            uint8_t wire[STREAM_DIRECT_SIZE]; size_t size = 0;
            QCOMPARE(stream_media_encode(&block, wire, sizeof(wire), &size), STREAM_OK);
            QCOMPARE(stream_publish_block(publisher, wire, size), STREAM_OK);
        };
        stream_media_format format{64, 128, 0, STREAM_MEDIA_H264, STREAM_MEDIA_OPUS_STEREO, 1, 4, {32, 64, 96}};
        uint64_t frame = 0;
        const auto video = [&](uint64_t pts) {
            stream_media_block block{}; block.format = format; block.video_count = format.stripes; ++frame;
            const auto& data = frame == 1 ? key : accessUnit;
            const auto size = uint32_t(data.size());
            for (unsigned s = 0; s < format.stripes; ++s) block.video[s] = {frame, pts, size, 0, size, uint8_t(frame == 1 ? STREAM_MEDIA_KEY : 0),
                reinterpret_cast<const uint8_t*>(data.constData()), uint8_t(s)};
            publishBlock(block);
        };
        const auto audio = [&](uint64_t pts, unsigned count) {
            stream_media_block block{}; block.format = format; block.audio_count = count;
            for (unsigned i = 0; i < count; ++i) block.audio[i] = {pts + i * 20000, uint32_t(length), 960, bytes};
            publishBlock(block);
        };
        if (scenario == "warmup") {
            holdStartupEdge = true;
            audio(1, 12); audio(240001, 6);
            for (unsigned i = 0; i <= 10; ++i) video(1 + i * 30000);
        }
        StreamPlayerWindow window(channel, testPeerKey(inst), info.descriptor.source_epoch, "Striped audio startup");
        QSignalSpy shown(&window, &StreamPlayerWindow::framePresented); window.show();
        if (scenario == "seek") audio(300097, 12);
        if (scenario == "gap") { audio(1, 1); audio(80001, 12); }
        if (scenario != "warmup") { video(1); video(30001); }
        if (scenario == "warmup") {
            QTRY_VERIFY_WITH_TIMEOUT(!shown.isEmpty(), 1800);
            QVERIFY(!holdStartupEdge.load());
            QCOMPARE(startupVideoPts.load(), startupAudioPts.load());
            QCOMPARE(startupVideoPts.load(), 270001);
            QCOMPARE(startupVideoReserve.load(), 30000);
            QVERIFY(startupReadyPcm.load() >= 2880 && !startupTimedOut.load());
            QTRY_VERIFY_WITH_TIMEOUT((mixed ? nonzeroSamples.load() : directSamples.load()) > 0, 1500);
        } else if (scenario == "missing") {
            QTRY_VERIFY_WITH_TIMEOUT(startupTimedOut.load() && !shown.isEmpty(), 1800);
            QCOMPARE(startupAudioPts.load(), -1); QVERIFY(startupVideoReserve.load() >= 20000);
            QCOMPARE(nonzeroSamples.load(), uint64_t(0));
            audio(300097, 12); video(340001); video(380001);
            QTRY_VERIFY_WITH_TIMEOUT(nonzeroSamples.load() > 0, 1500);
        } else {
            const int64_t first = scenario == "seek" ? 300097 : 80001;
            QTRY_COMPARE_WITH_TIMEOUT(startupReanchorPts.load(), first, 1200);
            QVERIFY(shown.isEmpty());
            video(uint64_t(first) + 20000); video(uint64_t(first) + 60000);
            QTRY_VERIFY_WITH_TIMEOUT(!shown.isEmpty(), 1200);
            QCOMPARE(startupVideoPts.load(), startupAudioPts.load());
            QVERIFY(startupVideoPts.load() >= first && startupReadyPcm.load() >= 2880);
            QVERIFY(startupVideoReserve.load() >= 20000 && !startupTimedOut.load());
            QTRY_VERIFY_WITH_TIMEOUT((mixed ? nonzeroSamples.load() : directSamples.load()) > 0, 1500);
        }
        if (scenario == "seek") {
            const int before = shown.count();
            const auto samples = mixed ? nonzeroSamples.load() : directSamples.load();
            format.rotation = 90;
            for (unsigned i = 0; i < 10; ++i) {
                video(400097 + i * 40000);
                audio(540097 + i * 40000, 2);
                QTest::qWait(35);
            }
            QTRY_COMPARE_WITH_TIMEOUT(deltaTurns.load(), 1u, 1200);
            QTRY_VERIFY_WITH_TIMEOUT(shown.count() >= before + 5, 1200);
            QCOMPARE(decoderOpens.load(), 4u);
            QVERIFY((mixed ? nonzeroSamples.load() : directSamples.load()) > samples);
        }
        QVERIFY(!window.failed()); window.stop();
#else
        QSKIP("Striped startup fixture requires FFmpeg and null audio");
#endif
    }

    void realH264RenderingAndClose() {
#ifdef HAVE_FFMPEG
        /* Фикстура протокола выше содержит фиктивный H264; реальный decoder получает отдельную эпоху. */
        if (publisher) { QCOMPARE(stream_publish_finish(publisher), STREAM_OK); stream_close(publisher); publisher = nullptr; }
        QCOMPARE(stream_publish_open(inst, group, nullptr, &publisher), STREAM_OK);
        QCOMPARE(stream_publish_set_audio_enabled(publisher, 1), STREAM_OK);
        stream_info fresh{}; QCOMPARE(stream_get_info(publisher, &fresh), STREAM_OK); epoch = fresh.descriptor.source_epoch;
        mediaPts = 0; frameId = 0; revision = 1;
        const AVCodec* encoder = avcodec_find_encoder(AV_CODEC_ID_H264);
        if (!encoder) QSKIP("H264 encoder is unavailable for the decoder fixture");
        AVCodecContext* context = avcodec_alloc_context3(encoder); QVERIFY(context);
        context->width = 160; context->height = 90; context->pix_fmt = AV_PIX_FMT_YUV420P;
        context->time_base = {1, 10}; context->framerate = {10, 1}; context->max_b_frames = 0;
        AVDictionary* options = nullptr; av_dict_set(&options, "preset", "ultrafast", 0); av_dict_set(&options, "tune", "zerolatency", 0);
        QCOMPARE(avcodec_open2(context, encoder, &options), 0); av_dict_free(&options);
        AVFrame* frame = av_frame_alloc(); QVERIFY(frame); frame->width = 160; frame->height = 90; frame->format = context->pix_fmt;
        QCOMPARE(av_frame_get_buffer(frame, 32), 0);
        for (int plane = 0; plane < 3; plane++) for (int y = 0; y < (plane ? 45 : 90); y++)
            memset(frame->data[plane] + y * frame->linesize[plane], plane ? 128 : 80, plane ? 80 : 160);
        frame->pts = 0; QCOMPARE(avcodec_send_frame(context, frame), 0);
        AVPacket* packet = av_packet_alloc(); QVERIFY(packet); QCOMPARE(avcodec_receive_packet(context, packet), 0);
        QByteArray video(4, '\0'); video.append(reinterpret_cast<const char*>(packet->data), packet->size);
        av_packet_free(&packet); av_frame_free(&frame); avcodec_free_context(&context);
        std::unique_ptr<opus_codec_encoder_t, decltype(&opus_codec_encoder_destroy)> opus(nullptr, opus_codec_encoder_destroy);
        uint64_t sampleFrame = 0;
#ifdef TEST_NULL_AUDIO
        QVERIFY(SoundManager::instance()->init());
        opus.reset(opus_codec_encoder_create(48000, 2)); QVERIFY(opus);
        QCOMPARE(opus_codec_encoder_application_set(opus.get(), OPUS_CODEC_APP_AUDIO), 0);
        QCOMPARE(opus_codec_encoder_bitrate_set(opus.get(), 128000), 0);
        nonzeroSamples = 0; leftEnergy = rightEnergy = 0; playbackDelayUs = 200000;
        audioDiagnostics = qEnvironmentVariableIsSet("UTUN_TEST_AUDIO_DIAG"); audioSupplyAtUs = 0; audioSupplyPtsUs = 0;
        struct AudioDiagnosticsScope { ~AudioDiagnosticsScope() { audioDiagnostics = false; } } diagnosticsScope;
#endif
        StreamPlayerWindow window(channel, testPeerKey(inst), epoch, "Source");
        QSignalSpy shown(&window, &StreamPlayerWindow::framePresented); window.show();
        auto* audioGraph = window.findChild<QWidget*>(QStringLiteral("streamAudioDelayGraph")); QVERIFY(audioGraph && audioGraph->isVisible());
        auto* audioMaximum = audioGraph->findChild<QLabel*>(QStringLiteral("streamAudioDelayMaximum")); QVERIFY(audioMaximum);
        auto* audioCurrent = audioGraph->findChild<QLabel*>(QStringLiteral("streamAudioDelayCurrent")); QVERIFY(audioCurrent);
        const auto hasAudioGap = [&] {
            const auto pixels = audioGraph->grab().toImage();
            for (int x = 0; x < pixels.width(); ++x) if (pixels.pixel(x, pixels.height() / 2) == qRgb(220, 82, 88)) return true;
            return false;
        };
        QVERIFY(!window.findChild<QLabel*>(QStringLiteral("streamLatency")));
        auto audioPackets = [&opus, &sampleFrame] {
            QList<QByteArray> packets;
            if (opus) for (unsigned frame = 0; frame < 5; frame++) {
                int16_t pcm[1920]; uint8_t encoded[1275];
                for (unsigned i = 0; i < 960; i++) {
                    pcm[2 * i] = static_cast<int16_t>(6000 * std::sin((sampleFrame + i) * 0.05));
                    pcm[2 * i + 1] = static_cast<int16_t>(1500 * std::sin((sampleFrame + i) * 0.13));
                }
                sampleFrame += 960;
                int length = opus_codec_encode(opus.get(), pcm, 960, encoded, sizeof(encoded));
                if (length <= 0) {
                    DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "desktop startup fixture Opus encode failed result=%d", length);
                    return QList<QByteArray>{};
                }
                packets.append(QByteArray(reinterpret_cast<const char*>(encoded), length));
            }
            return packets;
        };
#ifdef TEST_NULL_AUDIO
        QTest::qWait(20);
        for (unsigned batch = 0; batch < 8; batch++) { publish({}, audioPackets(), 0); uasync_poll(ua, 0); }
        QTest::qWait(200);
        QCOMPARE(shown.count(), 0);
        QCOMPARE(nonzeroSamples.load(), uint64_t(0));
        QCOMPARE(audioMaximum->text(), QStringLiteral("—"));
        QCOMPARE(audioCurrent->text(), QStringLiteral("—"));
        QVERIFY(!hasAudioGap());
#endif
        QTimer sender; bool audioEnabled = true, videoEnabled = true; unsigned videoBatches = 0;
        connect(&sender, &QTimer::timeout, this, [&, this, video] {
            if (videoEnabled) videoBatches++;
#ifdef TEST_NULL_AUDIO
            int64_t began = fixtureNowUs(); auto audio = audioEnabled ? audioPackets() : QList<QByteArray>(); int64_t encoded = fixtureNowUs();
            publish(video, audio, videoEnabled ? 3 : 0); int64_t published = fixtureNowUs();
            int64_t previous = audioSupplyAtUs.exchange(published); audioSupplyPtsUs = mediaPts + audio.size() * 20000;
            if (audioDiagnostics) DEBUG_INFO(DEBUG_CATEGORY_STREAM,
                "fixture AUDIO supply t_us=%lld dt_us=%lld encode_us=%lld publish_us=%lld first_pts=%llu end_pts=%lld packets=%d timer=%d",
                (long long)published, (long long)(previous ? published - previous : 0), (long long)(encoded - began),
                (long long)(published - encoded), (unsigned long long)mediaPts, (long long)audioSupplyPtsUs.load(),
                (int)audio.size(), (int)sender.timerType());
#else
            publish(video, audioEnabled ? audioPackets() : QList<QByteArray>(), videoEnabled ? 3 : 0);
#endif
        });
        sender.start(100);
        QTRY_VERIFY_WITH_TIMEOUT(shown.count() > 0, 5000);
        QTest::qWait(400); // Пройти старт декодера и физическую задержку тестового устройства.
#ifdef TEST_NULL_AUDIO
        QTRY_VERIFY(audioMaximum->text().startsWith(QStringLiteral("≈")));
        QVERIFY(audioMaximum->text().section(QLatin1Char(' '), 0, 0).mid(1).toInt() >= 200);
        QVERIFY(audioGraph->toolTip().contains(QStringLiteral("Maximum delay · ≈")));
        QTRY_VERIFY(audioCurrent->text().startsWith(QStringLiteral("≈")));
        QVERIFY(audioGraph->toolTip().contains(QStringLiteral("Current delay · ≈")));
#endif
        auto* telemetry = window.findChild<QLabel*>(QStringLiteral("streamTelemetry"));
        QVERIFY(telemetry); QVERIFY(telemetry->text().contains(QStringLiteral("<table")));
        QVERIFY(telemetry->text().contains(QStringLiteral("S</td>")) || telemetry->text().contains(QStringLiteral("S</")));
        auto* statsToggle = window.findChild<QPushButton*>(QStringLiteral("streamStatisticsToggle")); QVERIFY(statsToggle);
        auto* overlay = window.findChild<QScrollArea*>(QStringLiteral("streamStatisticsOverlay")); QVERIFY(overlay);
        auto* stats = window.findChild<QLabel*>(QStringLiteral("streamStatisticsText")); QVERIFY(stats);
        QVERIFY(telemetry->toolTip().isEmpty() && overlay->isHidden() && !statsToggle->isChecked());
        QTest::mouseClick(statsToggle, Qt::LeftButton);
        QVERIFY(overlay->isVisible() && stats->text().contains(QStringLiteral("Reserve")));
        QVERIFY(!stats->text().contains(QStringLiteral("Latency stage")));
        QTest::mouseClick(statsToggle, Qt::LeftButton);
        QVERIFY(overlay->isHidden());
        auto* graphButton = window.findChild<QPushButton*>(QStringLiteral("streamFrameGraphsButton")); QVERIFY(graphButton);
        QTest::mouseClick(graphButton, Qt::LeftButton);
        QPointer<QWidget> graph = window.findChild<QWidget*>(QStringLiteral("streamFrameGraphs"));
        QVERIFY(graph && graph->isWindow() && graph->isVisible());
        auto* graphRate = graph->findChild<QLabel*>(QStringLiteral("streamFrameGraphsStatus")); QVERIFY(graphRate);
        QTRY_VERIFY_WITH_TIMEOUT(graphRate->text().contains(QStringLiteral("60 samples/s")), 3500); // 30 кадров/с у фикстуры.
        auto* graphCanvas = graph->findChild<QWidget*>(QStringLiteral("streamFrameGraphsCanvas")); QVERIFY(graphCanvas);
        QTRY_VERIFY(hasOutputFrameMark(graphCanvas, qRgb(224, 180, 34))); // Реальная отрисовка H.264 с KEY источника.
        {
            constexpr uint64_t meterViewer = 9001;
            QVERIFY(gui_stream_open(meterViewer, channel, inst->my_ed25519_pubkey, epoch));
            auto stopReader = qScopeGuard([&] { gui_stream_stop(meterViewer); });
            QVERIFY(gui_stream_frame_meter_enable(meterViewer, true));
            stream_frame_meter* shared = nullptr;
            const auto acquireMeter = [&] { if (!shared) shared = gui_stream_frame_meter(meterViewer); return shared != nullptr; };
            QTRY_VERIFY_WITH_TIMEOUT(acquireMeter(), 1000);
            auto release = qScopeGuard([&] { stream_frame_meter_release(shared); });
            const auto initialRx = stream_frame_meter_bytes(shared);
            auto other = fresh.descriptor; ++other.source_epoch; stream_stats_add(inst, &other, ST_RX, 700);
            other = fresh.descriptor; ++other.group_id; stream_stats_add(inst, &other, ST_RX, 900);
            QCOMPARE(stream_frame_meter_bytes(shared), initialRx);
            stream_stats_add(inst, &fresh.descriptor, ST_RX, 111);
            QCOMPARE(stream_frame_meter_bytes(shared), initialRx + 111);
        }
        auto* graphPause = graph->findChild<QPushButton*>(QStringLiteral("streamFrameGraphsPause")); QVERIFY(graphPause);
        QTest::mouseClick(graphPause, Qt::LeftButton); QVERIFY(graphPause->isChecked());
        const auto graphBefore = graphRate->text(); QTest::qWait(150); QCOMPARE(graphRate->text(), graphBefore);
        graph->close(); QTRY_VERIFY(graph.isNull());
#ifdef TEST_NULL_AUDIO
        auto* warning = window.findChild<QLabel*>(QStringLiteral("streamDeliveryWarning")); QVERIFY(warning);
        QVERIFY(warning->isHidden());
        testWaitingLive = true;
        QTRY_VERIFY_WITH_TIMEOUT(!warning->isHidden() && warning->text().contains(QStringLiteral("12.3")), 2000);
        int framesBeforeWarning = shown.count();
        QTRY_VERIFY_WITH_TIMEOUT(shown.count() >= framesBeforeWarning + 3, 2000);
        testWaitingLive = false;
        QTRY_VERIFY_WITH_TIMEOUT(warning->isHidden(), 2000);
#endif
        auto* bar = window.findChild<QWidget*>(QStringLiteral("streamPlayerControls")); QVERIFY(bar);
        auto* videoSurface = window.findChild<VideoRenderWidget*>(); QVERIFY(videoSurface);
        QVERIFY(bar->mapTo(&window, QPoint()).y() > videoSurface->mapTo(&window, videoSurface->rect().bottomLeft()).y());
        auto* caption = window.findChild<QLabel*>(QStringLiteral("streamSourceName")); QVERIFY(caption);
        auto* status = window.findChild<QLabel*>(QStringLiteral("streamPlaybackStatus")); QVERIFY(status);
        QVERIFY(caption->mapTo(&window, QPoint()).y() >= bar->geometry().top());
        QVERIFY(status->isHidden());
        auto* scale = window.findChild<QSlider*>(QStringLiteral("streamVolume")); QVERIFY(scale);
        auto* volumeLabel = bar->findChild<QLabel*>(QStringLiteral("streamVolumeLabel"));
        QVERIFY(volumeLabel && volumeLabel->isVisible());
        QTest::mouseClick(scale, Qt::LeftButton, {}, QPoint(scale->width() / 2, 5)); QCOMPARE(scale->value(), 50);
        QCOMPARE(scale->toolTip(), QStringLiteral("-30.0 dB"));
        const QString screenshot = qEnvironmentVariable("UTUN_TEST_STREAM_VIEW_SCREENSHOT");
        if (!screenshot.isEmpty()) {
            const auto palette = qApp->palette(); const auto style = qApp->styleSheet();
            const auto restoreTheme = qScopeGuard([&] { qApp->setPalette(palette); qApp->setStyleSheet(style); });
            applyGuiTheme(QStringLiteral("dark"));
            QVERIFY(window.grab().save(screenshot));
        }
        scale->setValue(100);
#ifdef TEST_NULL_AUDIO
        uint64_t gapsBefore = silenceGaps.load();
#endif
        int beforeSteady = shown.count();
        QPointer<VideoRenderWidget> render = window.findChild<VideoRenderWidget*>(); QVERIFY(render);
        const QString renamed = QString::fromUtf8("Переименован во время эфира 🎬");
        window.setSourceName(renamed);
        QCOMPARE(window.windowTitle(), QString("Live stream: %1").arg(renamed));
        bool renamedCaption = false;
        for (auto* label : window.findChildren<QLabel*>()) renamedCaption |= label->text() == renamed && label->toolTip() == renamed;
        QVERIFY(renamedCaption);
        QTest::qWait(1500);
        QVERIFY(render); QCOMPARE(window.findChild<VideoRenderWidget*>(), render.data());
        stream_info renamedInfo{}; QCOMPARE(stream_get_info(publisher, &renamedInfo), STREAM_OK);
        QCOMPARE(renamedInfo.owners, 2u); QCOMPARE(renamedInfo.descriptor.source_epoch, epoch);
        QVERIFY2(shown.count() >= beforeSteady + 30, "30fps video must keep advancing with 200ms physical audio latency");
#ifdef TEST_NULL_AUDIO
        QCOMPARE(silenceGaps.load(), gapsBefore);
        uint64_t beforePause = nonzeroSamples.load(); unsigned pausesBefore = videoPauses.load();
        videoPauseMs = 500;
        QTest::qWait(650);
        QCOMPARE(videoPauses.load(), pausesBefore + 1);
        QCOMPARE(silenceGaps.load(), gapsBefore);
        QVERIFY(nonzeroSamples.load() > beforePause + 40000);
        DEBUG_INFO(DEBUG_CATEGORY_STREAM, "[PASS] video stalled 500ms: audio continued samples=%llu new_gaps=0",
            (unsigned long long)(nonzeroSamples.load() - beforePause));
#endif
        {
            StreamPlayerWindow second(channel, testPeerKey(inst), epoch, "Second reader"); second.show();
            QSignalSpy secondShown(&second, &StreamPlayerWindow::framePresented);
            int beforeSecond = shown.count();
            QTRY_VERIFY_WITH_TIMEOUT(secondShown.count() > 3 && shown.count() > beforeSecond + 3, 5000);
            stream_info together{}; QCOMPARE(stream_get_info(publisher, &together), STREAM_OK); QCOMPARE(together.owners, 3u);
            second.close();
            QTRY_VERIFY(stream_get_info(publisher, &together) == STREAM_OK && together.owners == 2);
            beforeSecond = shown.count(); QTRY_VERIFY(shown.count() > beforeSecond + 3);
        }
        int beforeSwitch = shown.count(); revision++; rotation = 270;
        QTRY_VERIFY_WITH_TIMEOUT(shown.count() > beforeSwitch + 2, 5000);
        stream_info switched{}; QCOMPARE(stream_get_info(publisher, &switched), STREAM_OK);
        QCOMPARE(switched.descriptor.source_epoch, epoch); QCOMPARE(switched.owners, 2u);
#ifdef TEST_NULL_AUDIO
        QTRY_VERIFY_WITH_TIMEOUT(nonzeroSamples.load() > 0, 5000);
        QVERIFY(rightEnergy.load() > 0);
        qInfo("Stereo playback energies: left=%llu right=%llu ratio=%.3f",
              (unsigned long long)leftEnergy.load(), (unsigned long long)rightEnergy.load(),
              static_cast<double>(leftEnergy.load()) / rightEnergy.load());
        QVERIFY2(leftEnergy.load() > rightEnergy.load() * 8 && leftEnergy.load() < rightEnergy.load() * 25,
                 "Independent stereo channels must reach the playback device without downmix");
        auto* volume = window.findChild<QSlider*>(); QVERIFY(volume);
        leftEnergy = 0; QTest::qWait(200); const auto fullVolumeEnergy = leftEnergy.load();
        volume->setValue(50); QTest::qWait(50); leftEnergy = 0; QTest::qWait(200);
        const auto halfScaleEnergy = leftEnergy.load();
        QVERIFY(fullVolumeEnergy > 0 && halfScaleEnergy > 0);
        QVERIFY(halfScaleEnergy * 300 < fullVolumeEnergy && halfScaleEnergy * 3000 > fullVolumeEnergy);
        DEBUG_INFO(DEBUG_CATEGORY_STREAM, "fixture logarithmic volume full_energy=%llu half_scale_energy=%llu gain_db=-30",
            (unsigned long long)fullVolumeEnergy, (unsigned long long)halfScaleEnergy);
        volume->setValue(0);
        QTest::qWait(50); uint64_t played = nonzeroSamples.load(); QTest::qWait(100); QCOMPARE(nonzeroSamples.load(), played);
        volume->setValue(100);
#endif
        audioEnabled = false; QCOMPARE(stream_publish_set_audio_enabled(publisher, 0), STREAM_OK);
        QTest::qWait(800); // Дать доиграть уже подготовленному PCM до проверки продвижения без аудиопакетов.
        const int beforeSilent = shown.count(); const unsigned batchesBeforeSilent = videoBatches;
        QTest::qWait(500);
        DEBUG_INFO(DEBUG_CATEGORY_STREAM, "fixture no audio video_batches=%u displayed_frames=%d audio_packets=0 epoch=%llx",
            videoBatches - batchesBeforeSilent, shown.count() - beforeSilent, (unsigned long long)epoch);
        QVERIFY2(shown.count() > beforeSilent + 5, "Video must continue when the source stops sending audio");
        {
            StreamPlayerWindow silent(channel, testPeerKey(inst), epoch, "Initially without audio"); silent.show();
            QSignalSpy silentShown(&silent, &StreamPlayerWindow::framePresented);
            QTRY_VERIFY_WITH_TIMEOUT(silentShown.count() > 3, 3000); QVERIFY(!silent.failed());
        }
        audioEnabled = true; QCOMPARE(stream_publish_set_audio_enabled(publisher, 1), STREAM_OK);
#ifdef TEST_NULL_AUDIO
        const uint64_t beforeAudio = nonzeroSamples.load();
        QTRY_VERIFY_WITH_TIMEOUT(nonzeroSamples.load() > beforeAudio, 3000);
#endif
        const int beforeResumed = shown.count(); QTRY_VERIFY_WITH_TIMEOUT(shown.count() > beforeResumed + 5, 3000);
        stream_info continued{}; QCOMPARE(stream_get_info(publisher, &continued), STREAM_OK);
        QCOMPARE(continued.descriptor.source_epoch, epoch); QVERIFY(!window.failed());
#ifdef TEST_NULL_AUDIO
        const auto previousMode = streamPlaybackPreference.load();
        const auto restoreMode = qScopeGuard([&] { streamPlaybackModeChanged(previousMode, false); });
        const uint64_t directBefore = directSamples.load();
        streamPlaybackModeChanged(StreamPlaybackPreference::LowLatency, false);
        QTRY_VERIFY_WITH_TIMEOUT(directSamples.load() > directBefore + 4000, 3000);
        auto* reserve = window.findChild<QComboBox*>(QStringLiteral("streamExtraReserve"));
        auto* audioReserve = window.findChild<QComboBox*>(QStringLiteral("streamAudioExtraReserve"));
        QVERIFY(reserve && reserve->isEnabled() && audioReserve && audioReserve->isEnabled());
        const auto audioDefault = audioReserve->findData(streamPlaybackDefaultAudioExtraMs);
        auto restoreReserve = qScopeGuard([&] { reserve->setCurrentIndex(0); audioReserve->setCurrentIndex(audioDefault); });
        reserve->setCurrentIndex(reserve->findData(800u));
        QTest::qWait(200);
        const uint64_t afterDrain = directSamples.load(); const int duringFill = shown.count();
        QTest::qWait(250);
        QCOMPARE(directSamples.load(), afterDrain);
        QCOMPARE(shown.count(), duringFill);
        QTRY_VERIFY_WITH_TIMEOUT(directSamples.load() > afterDrain + 4000 && shown.count() > duringFill + 2, 3000);
        reserve->setCurrentIndex(0);
        audioReserve->setCurrentIndex(audioReserve->findData(80u));
        const auto beforeAudioRefill = shown.count();
        QTRY_VERIFY_WITH_TIMEOUT(shown.count() > beforeAudioRefill + 4, 1500);
        audioReserve->setCurrentIndex(audioDefault);
        {
            const auto level = g_debug_config.category_levels[DEBUG_CATEGORY_STREAM];
            debug_set_category_level(DEBUG_CATEGORY_STREAM, DEBUG_LEVEL_DEBUG);
            testedAudioTempo = 1000; debug_set_log_hook(observeAudioTempo);
            auto restoreLog = qScopeGuard([&] { debug_set_log_hook(nullptr); debug_set_category_level(DEBUG_CATEGORY_STREAM, level); });
            videoEnabled = false;
            QTest::qWait(1000); // Доиграли весь запас после понижения цели видео с 800 мс.
            const auto frozen = shown.count();
            const auto beforeBurst = directSamples.load();
            for (int i = 0; i < 6; ++i) publish({}, audioPackets(), 0);
            QTRY_VERIFY_WITH_TIMEOUT(testedAudioTempo > 1000 && directSamples.load() > beforeBurst + 12000, 2000);
            QCOMPARE(shown.count(), frozen);
        }
        videoEnabled = true;
        audioEnabled = false;
        const auto beforeVideoOnly = shown.count();
        QTRY_VERIFY_WITH_TIMEOUT(shown.count() > beforeVideoOnly + 4, 1500);
        audioEnabled = true;
        auto* sound = SoundManager::instance();
        sound->contextAboutToReset();
        const int withoutDevice = shown.count();
        QTRY_VERIFY_WITH_TIMEOUT(shown.count() > withoutDevice + 3, 1500);
        const auto beforeReopen = directSamples.load();
        sound->contextRestored();
        QTRY_VERIFY_WITH_TIMEOUT(directSamples.load() > beforeReopen + 4000, 3000);
        QVERIFY(!window.failed());
        {
            // Реальный callback SoundManager. Существующий trace вызывается worker под Playback::lock.
            const auto oldTarget = streamPlaybackAudioExtraMs.exchange(400);
            const auto oldCommon = sound->directAlsa();
            const auto level = g_debug_config.category_levels[DEBUG_CATEGORY_VIDEO];
            auto restore = qScopeGuard([&] {
                debug_set_log_hook(nullptr); debug_set_category_level(DEBUG_CATEGORY_VIDEO, level);
                streamPlaybackAudioExtraMs = oldTarget; sound->setDirectAlsa(oldCommon);
            });
            sound->setDirectAlsa(true);
            const auto first = nonzeroSamples.load();
            // Синтетический ALSA остаётся занят: общий микшер запустится после перехода на fallback.
            QTRY_VERIFY_WITH_TIMEOUT(nonzeroSamples.load() > first + 12000, AlsaHandoff::TimeoutMs + 3000);
            static std::atomic<int> checked{0};
            checked = 0;
            debug_set_category_level(DEBUG_CATEGORY_VIDEO, DEBUG_LEVEL_TRACE);
            debug_set_log_hook([](int, const char*, const char* message) {
                if (checked.load() || !std::strstr(message, "desktop viewer work id=")) return;
                const char* available = std::strstr(message, "PCM_frames=");
                if (!available || std::atoi(available + 11) < 5760) return;
                const auto frames = mixedFrames.load(), samples = nonzeroSamples.load(), gaps = silenceGaps.load();
                const auto until = fixtureNowUs() + 250000;
                while (mixedFrames.load() - frames < 2400 && fixtureNowUs() < until)
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                checked = mixedFrames.load() - frames >= 2400 && nonzeroSamples.load() - samples >= 4400 && silenceGaps == gaps ? 1 : -1;
            });
            QTRY_VERIFY_WITH_TIMEOUT(checked.load() != 0, 5000);
            QCOMPARE(checked.load(), 1);
        }
        streamPlaybackModeChanged(StreamPlaybackPreference::LowGlitches, false);
        QTest::qWait(50);
        const uint64_t directAfter = directSamples.load(), mixedBefore = nonzeroSamples.load();
        QTRY_VERIFY_WITH_TIMEOUT(nonzeroSamples.load() > mixedBefore + 4000, 3000);
        QCOMPARE(directSamples.load(), directAfter);
#endif
        sender.stop();
#ifdef TEST_NULL_AUDIO
        QTRY_VERIFY_WITH_TIMEOUT(hasAudioGap(), 3000); // Эфир не закончен, но PCM перестал поступать.
#endif
        window.close(); QTest::qWait(20);
#ifdef TEST_NULL_AUDIO
        playbackDelayUs = 0;
#endif
        stream_info info{}; QCOMPARE(stream_get_info(publisher, &info), STREAM_OK); QCOMPARE(info.owners, 1u);
#else
        QSKIP("FFmpeg is disabled");
#endif
    }

    void modernCodecPlayback() {
#ifdef HAVE_FFMPEG
        debug_set_category_level(DEBUG_CATEGORY_STREAM, DEBUG_LEVEL_DEBUG);
        struct Fixture { uint8_t type; const char* encoder; };
        const Fixture fixtures[] = {{STREAM_MEDIA_H265, "libx265"}, {STREAM_MEDIA_VP9, "libvpx-vp9"}, {STREAM_MEDIA_AV1, "libaom-av1"}};
        for (const auto& fixture : fixtures) {
            const AVCodec* encoder = avcodec_find_encoder_by_name(fixture.encoder); QVERIFY2(encoder, fixture.encoder);
            AVCodecContext* context = avcodec_alloc_context3(encoder); QVERIFY(context);
            context->width = 160; context->height = 90; context->pix_fmt = AV_PIX_FMT_YUV420P; context->bit_rate = 200000;
            context->time_base = {1, 30}; context->framerate = {30, 1}; context->max_b_frames = 0; context->thread_count = 1; context->gop_size = 1;
            context->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
            AVDictionary* options = nullptr;
            if (fixture.type == STREAM_MEDIA_H265) {
                av_dict_set(&options, "preset", "ultrafast", 0); av_dict_set(&options, "tune", "zerolatency", 0);
                av_dict_set(&options, "x265-params", "pools=none:frame-threads=1:log-level=error:bframes=0:repeat-headers=1", 0);
            } else {
                av_dict_set(&options, "lag-in-frames", "0", 0); av_dict_set(&options, "cpu-used", "8", 0);
                av_dict_set(&options, fixture.type == STREAM_MEDIA_VP9 ? "deadline" : "usage", "realtime", 0);
            }
            QCOMPARE(avcodec_open2(context, encoder, &options), 0); av_dict_free(&options);
            AVFrame* frame = av_frame_alloc(); QVERIFY(frame); frame->width = 160; frame->height = 90; frame->format = context->pix_fmt;
            QCOMPARE(av_frame_get_buffer(frame, 32), 0);
            for (int plane = 0; plane < 3; plane++) for (int y = 0; y < (plane ? 45 : 90); y++)
                memset(frame->data[plane] + y * frame->linesize[plane], plane ? 128 : 80, plane ? 80 : 160);
            frame->pts = 0; QCOMPARE(avcodec_send_frame(context, frame), 0);
            AVPacket* packet = av_packet_alloc(); QVERIFY(packet);
            int received = avcodec_receive_packet(context, packet);
            if (received == AVERROR(EAGAIN)) { QCOMPARE(avcodec_send_frame(context, nullptr), 0); received = avcodec_receive_packet(context, packet); }
            QCOMPARE(received, 0); QVERIFY(packet->flags & AV_PKT_FLAG_KEY);
            QByteArray video(4, '\0');
            stream_write_be(reinterpret_cast<uint8_t*>(video.data()), context->extradata_size, 4);
            if (context->extradata_size) video.append(reinterpret_cast<const char*>(context->extradata), context->extradata_size);
            video.append(reinterpret_cast<const char*>(packet->data), packet->size);
            av_packet_free(&packet); av_frame_free(&frame); avcodec_free_context(&context);
            if (publisher) { QCOMPARE(stream_publish_finish(publisher), STREAM_OK); stream_close(publisher); publisher = nullptr; }
            QCOMPARE(stream_publish_open(inst, group, nullptr, &publisher), STREAM_OK);
            stream_info info{}; QCOMPARE(stream_get_info(publisher, &info), STREAM_OK); epoch = info.descriptor.source_epoch;
            StreamPlayerWindow window(channel, testPeerKey(inst), epoch, fixture.encoder); QSignalSpy shown(&window, &StreamPlayerWindow::framePresented);
            window.show();
            stream_media_block media{}; media.format = {160, 90, 0, fixture.type, 0, 1}; media.video_count = 1;
            media.video[0] = {1, 0, (uint32_t)video.size(), 0, (uint32_t)video.size(), STREAM_MEDIA_KEY,
                reinterpret_cast<const uint8_t*>(video.constData())};
            uint8_t wire[7345]; size_t length = 0;
            QCOMPARE(stream_media_encode(&media, wire, sizeof(wire), &length), STREAM_OK);
            QCOMPARE(stream_publish_block(publisher, wire, length), STREAM_OK);
            QTRY_VERIFY_WITH_TIMEOUT(shown.count() > 0, 2000);
            QCOMPARE(stream_publish_finish(publisher), STREAM_OK);
            QTRY_VERIFY_WITH_TIMEOUT(stream_get_info(publisher, &info) == STREAM_OK && info.owners == 1, 2000);
            window.close(); QTest::qWait(20);
            stream_close(publisher); publisher = nullptr;
        }
        debug_set_category_level(DEBUG_CATEGORY_STREAM, DEBUG_LEVEL_INFO);
#endif
    }

    void delayedDecoderAndShortStreamDrain() {
#if defined(TEST_NULL_AUDIO) && defined(HAVE_FFMPEG)
        const AVCodec* encoder = avcodec_find_encoder_by_name("libx264"); QVERIFY(encoder);
        AVCodecContext* context = avcodec_alloc_context3(encoder); QVERIFY(context);
        context->width = 160; context->height = 90; context->pix_fmt = AV_PIX_FMT_YUV420P;
        context->time_base = {1, 25}; context->max_b_frames = 0;
        AVDictionary* options = nullptr; av_dict_set(&options, "preset", "ultrafast", 0); av_dict_set(&options, "tune", "zerolatency", 0);
        QCOMPARE(avcodec_open2(context, encoder, &options), 0); av_dict_free(&options);
        AVFrame* frame = av_frame_alloc(); QVERIFY(frame); frame->width = 160; frame->height = 90; frame->format = context->pix_fmt;
        QCOMPARE(av_frame_get_buffer(frame, 32), 0);
        for (int plane = 0; plane < 3; plane++) for (int y = 0; y < (plane ? 45 : 90); y++)
            memset(frame->data[plane] + y * frame->linesize[plane], plane ? 128 : 80, plane ? 80 : 160);
        frame->pts = 0; QCOMPARE(avcodec_send_frame(context, frame), 0);
        AVPacket* packet = av_packet_alloc(); QVERIFY(packet); QCOMPARE(avcodec_receive_packet(context, packet), 0);
        QByteArray access(reinterpret_cast<const char*>(packet->data), packet->size);
        av_packet_free(&packet); av_frame_free(&frame); avcodec_free_context(&context);
        QVERIFY(SoundManager::instance()->init());
        std::unique_ptr<opus_codec_encoder_t, decltype(&opus_codec_encoder_destroy)>
            opus(opus_codec_encoder_create(48000, 2), opus_codec_encoder_destroy);
        QVERIFY(opus);
        int16_t pcm[1920] = {}; uint8_t encoded[1275];
        int audioSize = opus_codec_encode(opus.get(), pcm, 960, encoded, sizeof(encoded)); QVERIFY(audioSize > 0);
        struct Delay { Delay() { delayedDecoder = true; } ~Delay() { delayedDecoder = false; } } delay;
        struct Scenario { unsigned video, audio; };
        for (auto scenario : {Scenario{3, 0}, Scenario{8, 0}, Scenario{3, 6}, Scenario{8, 16}, Scenario{8, 4}, Scenario{3, 16}}) {
            unsigned count = scenario.video;
            bool audio = scenario.audio != 0;
            DEBUG_INFO(DEBUG_CATEGORY_STREAM, "fixture delayed decoder frames=%u audio_packets=%u", count, scenario.audio);
            if (publisher) { QCOMPARE(stream_publish_finish(publisher), STREAM_OK); stream_close(publisher); publisher = nullptr; }
            QCOMPARE(stream_publish_open(inst, group, nullptr, &publisher), STREAM_OK);
            QCOMPARE(stream_publish_set_audio_enabled(publisher, audio), STREAM_OK);
            stream_info info{}; QCOMPARE(stream_get_info(publisher, &info), STREAM_OK); epoch = info.descriptor.source_epoch;
            StreamPlayerWindow window(channel, testPeerKey(inst), epoch, "Delayed decoder"); window.show();
            QSignalSpy shown(&window, &StreamPlayerWindow::framePresented);
            for (unsigned i = 0; i < std::max(count, scenario.audio / 2); i++) {
                QByteArray data = i ? access : QByteArray(4, '\0') + access;
                stream_media_block media{};
                media.format = {160, 90, 0, STREAM_MEDIA_H264, (uint8_t)(audio ? STREAM_MEDIA_OPUS_STEREO : 0), 1};
                media.video_count = i < count ? 1 : 0;
                media.video[0] = {i + 1, i * 40000u, (uint32_t)data.size(), 0, (uint32_t)data.size(),
                    (uint8_t)(i ? 0 : STREAM_MEDIA_KEY), reinterpret_cast<const uint8_t*>(data.constData())};
                if (i * 2 < scenario.audio) {
                    media.audio_count = 2;
                    for (unsigned j = 0; j < 2; j++) media.audio[j] = {i * 40000u + j * 20000u, (uint32_t)audioSize, 960, encoded};
                }
                uint8_t wire[7345]; size_t length = 0;
                QCOMPARE(stream_media_encode(&media, wire, sizeof(wire), &length), STREAM_OK);
                QCOMPARE(stream_publish_block(publisher, wire, length), STREAM_OK); QTest::qWait(i ? 1 : 30);
            }
            QTest::qWait(100);
            if (count == 3) QCOMPARE(shown.count(), 0);
            else QTRY_VERIFY_WITH_TIMEOUT(shown.count() > 0, 1500);
            QCOMPARE(stream_publish_finish(publisher), STREAM_OK);
            QTRY_COMPARE_WITH_TIMEOUT(shown.count(), (int)count, 2000);
            QTRY_VERIFY_WITH_TIMEOUT(window.finished(), 2000);
            QTRY_VERIFY_WITH_TIMEOUT(stream_get_info(publisher, &info) == STREAM_OK && info.owners == 1, 2000);
            window.close(); QTest::qWait(10);
        }
#else
        QSKIP("Delayed FFmpeg decoder fixture requires Linux and FFmpeg");
#endif
    }

    void usbPlaybackSkipsInterruptedFrame_data() {
        QTest::addColumn<bool>("hevc");
        QTest::newRow("h264-delta") << false;
        QTest::newRow("hevc") << true;
    }
    void usbPlaybackSkipsInterruptedFrame() {
#if defined(HAVE_STREAM_CAPTURE) && defined(HAVE_FFMPEG)
        QFETCH(bool, hevc);
        if (!LiveVideoEncoder::hasEncoder(hevc ? "libx265" : "libx264")) QSKIP("Software encoder unavailable");
        static std::atomic<bool> interrupted, skipped, gap;
        interrupted = skipped = gap = false;
        debug_set_log_hook([](int, const char*, const char* message) {
            if (std::strstr(message, "USB encoder capture abort")) interrupted = true;
            if (std::strstr(message, "desktop skipping incomplete frame=")) skipped = true;
            if (std::strstr(message, "media index incomplete frame=")) gap = true;
        });
        const auto previousMode = streamPlaybackPreference.load();
        streamPlaybackModeChanged(StreamPlaybackPreference::Automatic, false);
        qputenv("UTUN_STREAM_CAPTURE_FIXTURE", "usb-direct-recover");
        auto restore = qScopeGuard([&] {
            qunsetenv("UTUN_STREAM_CAPTURE_FIXTURE"); debug_set_log_hook(nullptr); streamPlaybackModeChanged(previousMode, false);
        });
        if (publisher) { QCOMPARE(stream_publish_finish(publisher), STREAM_OK); stream_close(publisher); publisher = nullptr; }
        StreamPublishEngine engine; QTRY_COMPARE_WITH_TIMEOUT(engine.sources().size(), 1, 4000);
        connect(&engine, &StreamPublishEngine::softwareEncodingRequested, &engine,
            [&engine](uint64_t generation) { engine.answerSoftwareEncoding(generation, true); });
        StreamPublishConfig config; config.source = engine.sources().front(); config.stripes = 4;
        config.video.width = 160; config.video.height = 96; config.video.fps = 30; config.video.bitrate = 500000;
        config.video.codec = hevc ? STREAM_MEDIA_H265 : STREAM_MEDIA_H264; config.audioInput = StreamAudioInput::None;
        QVERIFY(engine.start(channel, config)); QTRY_VERIFY(engine.epoch() != 0);
        const auto epoch = engine.epoch();
        StreamPlayerWindow window(channel, testPeerKey(inst), epoch, "USB interrupted frame");
        QSignalSpy shown(&window, &StreamPlayerWindow::framePresented);
        window.show();
        QTRY_VERIFY_WITH_TIMEOUT(shown.count() >= 5, 4000); QVERIFY(!interrupted);
        QTRY_VERIFY_WITH_TIMEOUT(interrupted && skipped, 6500);
        const auto before = shown.count();
        QTRY_VERIFY_WITH_TIMEOUT(shown.count() > before + 5, 2500);
        QVERIFY(!gap); QVERIFY(!window.failed()); QCOMPARE(engine.epoch(), epoch);
        window.close(); engine.stop(); QTRY_VERIFY_WITH_TIMEOUT(!engine.active(), 4000);
#else
        QSKIP("Desktop capture/FFmpeg unavailable");
#endif
    }

#ifdef STREAM_CATCHUP_TEST
    void networkCatchupPublisher() {
        if (!qEnvironmentVariableIsSet("UTUN_CATCHUP_FD")) QSKIP("Run stream_catchup.py");
        catchup_test::publish(channel);
    }
#endif

    // Зритель создаёт временную группу. Передать файл приглашения по защищённому каналу второму тесту.
    void networkViewer() {
        if (qgetenv("UTUN_TEST_STREAM_BIND").isEmpty() || qgetenv("UTUN_TEST_STREAM_INVITE").isEmpty())
            QSKIP("Set UTUN_TEST_STREAM_BIND and UTUN_TEST_STREAM_INVITE for a two-host test");
        struct Invitation { QByteArray link; bool done = false; } invitation;
        auto* request = chat_invite_build_link(inst, group, inst->my_ed25519_pubkey, [](void* arg, int result, const char* link) {
            auto& out = *static_cast<Invitation*>(arg);
            if (!result && link) out.link = link;
            else DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "USB network test invite failed result=%d", result);
            out.done = true;
        }, &invitation);
        QVERIFY(request);
        auto cancel = qScopeGuard([&] { if (!invitation.done) chat_invite_build_cancel(request); });
        QTRY_VERIFY_WITH_TIMEOUT(invitation.done, 8000);
        QVERIFY(!invitation.link.isEmpty());
        QFile file(qEnvironmentVariable("UTUN_TEST_STREAM_INVITE"));
        QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::NewOnly));
        auto remove = qScopeGuard([&] { file.remove(); });
        QCOMPARE(file.write(invitation.link), invitation.link.size()); file.close();
        StreamSourceSnapshot catalogue;
        auto ready = [&] {
            if (snapshots.empty()) return false;
            const auto& data = snapshots.last();
            return parseStreamSources(reinterpret_cast<const uint8_t*>(data.constData()), data.size(), catalogue)
                && catalogue.valid && catalogue.group == channel && catalogue.sources.size() == 1 && !catalogue.sources.first().self;
        };
        QTRY_VERIFY_WITH_TIMEOUT(ready(), 45000);
        const auto source = catalogue.sources.first();
#ifdef STREAM_CATCHUP_TEST
        if (qEnvironmentVariableIsSet("UTUN_CATCHUP_FD")) {
            catchup_test::watch(channel, source);
            return;
        }
#endif
        // На нативном GPU framePresented сигнализирует только о первом кадре.
        const auto level = g_debug_config.category_levels[DEBUG_CATEGORY_VIDEO];
        debug_set_category_level(DEBUG_CATEGORY_VIDEO, DEBUG_LEVEL_TRACE);
        networkFrames = 0;
        debug_set_log_hook([](int, const char*, const char* message) {
            if (std::strstr(message, "stream GPU submitted id=") || std::strstr(message, "desktop striped frame display_submit frame="))
                ++networkFrames;
        });
        auto restore = qScopeGuard([&] { debug_set_log_hook(nullptr); debug_set_category_level(DEBUG_CATEGORY_VIDEO, level); });
        StreamPlayerWindow window(channel, source.id, source.epoch, "USB network playback");
        window.show();
        QTRY_VERIFY_WITH_TIMEOUT(networkFrames.load() >= 10, 12000);
        const auto start = networkFrames.load();
        const int seconds = std::clamp(qEnvironmentVariableIntValue("UTUN_TEST_GPU_PLAYBACK_SECONDS"), 1, 3600);
        QElapsedTimer time; time.start();
        QEventLoop sustained;
        QTimer::singleShot(1000 * seconds, Qt::PreciseTimer, &sustained, &QEventLoop::quit);
        sustained.exec();
        qInfo("USB_NETWORK_PLAYBACK duration_ms=%lld presented=%u", (long long)time.elapsed(), networkFrames.load() - start);
        QVERIFY(!window.failed()); QVERIFY(networkFrames.load() > start);
        window.close();
    }

    void ultraLowLatencyCamera_data() {
        QTest::addColumn<unsigned>("stripes");
        QTest::addColumn<int>("codec");
        for (unsigned count : {1u, 2u, 3u, 4u}) {
            QTest::newRow(qPrintable(QStringLiteral("%1-stripes").arg(count))) << count << STREAM_MEDIA_H264;
            QTest::newRow(qPrintable(QStringLiteral("hevc-%1-stripes").arg(count))) << count << STREAM_MEDIA_H265;
            QTest::newRow(qPrintable(QStringLiteral("vp9-%1-stripes").arg(count))) << count << STREAM_MEDIA_VP9;
            QTest::newRow(qPrintable(QStringLiteral("av1-%1-stripes").arg(count))) << count << STREAM_MEDIA_AV1;
        }
    }

    void ultraLowLatencyCamera() {
#if defined(HAVE_STREAM_CAPTURE) && defined(HAVE_FFMPEG)
        QFETCH(unsigned, stripes); QFETCH(int, codec);
        const bool hevc = codec == STREAM_MEDIA_H265;
        const bool avc = codec == STREAM_MEDIA_H264;
        QVERIFY(StreamPublishEngine::stripedCodecs().contains(codec));
        const int gpuSeconds = std::clamp(qEnvironmentVariableIntValue("UTUN_TEST_GPU_PLAYBACK_SECONDS"), 0, 3600);
#ifndef TEST_USB_GPU_VIDEO
        if (gpuSeconds) QSKIP("Direct USB GPU fixture unavailable");
#endif
        const auto physical = gpuSeconds ? qgetenv("UTUN_TEST_USB_SOURCE") : QByteArray{};
        const QByteArray directDevice = gpuSeconds ? QByteArray("1") : qgetenv("UTUN_TEST_USB_DIRECT");
        const bool direct = !directDevice.isEmpty();
        const bool live = direct || qEnvironmentVariableIsSet("UTUN_TEST_USB_CAMERA");
        const auto streamDebug = g_debug_config.category_levels[DEBUG_CATEGORY_STREAM];
        if (gpuSeconds) {
            if (physical.isEmpty()) qputenv("UTUN_STREAM_CAPTURE_FIXTURE", "gpu-mjpeg");
            debug_set_category_level(DEBUG_CATEGORY_STREAM, DEBUG_LEVEL_DEBUG);
        }
        if (!live) qputenv("UTUN_STREAM_CAPTURE_FIXTURE", "camera");
        const auto previousMode = streamPlaybackPreference.load();
        streamPlaybackModeChanged(StreamPlaybackPreference::Automatic, false);
#ifdef TEST_NULL_AUDIO
        decoderOutputs = 0; countDecoderOutput = true;
#endif
        auto restore = qScopeGuard([&] {
#ifdef TEST_NULL_AUDIO
            countDecoderOutput = false;
#endif
            streamPlaybackModeChanged(previousMode, false);
            if (!live || gpuSeconds) qunsetenv("UTUN_STREAM_CAPTURE_FIXTURE");
            if (gpuSeconds) debug_set_category_level(DEBUG_CATEGORY_STREAM, streamDebug);
        });
        if (publisher) { QCOMPARE(stream_publish_finish(publisher), STREAM_OK); stream_close(publisher); publisher = nullptr; }
        StreamPublishEngine engine;
        QTRY_VERIFY_WITH_TIMEOUT(!engine.sources().isEmpty(), 4000);
        StreamPublishConfig config; config.audioInput = StreamAudioInput::None; config.stripes = stripes; config.video.codec = codec;
        connect(&engine, &StreamPublishEngine::softwareEncodingRequested, &engine,
            [&engine](uint64_t generation) { engine.answerSoftwareEncoding(generation, true); });
#ifdef TEST_NULL_AUDIO
        const bool withLc3 = avc && !live && stripes == 2 && qEnvironmentVariableIsSet("UTUN_LC3PLUS_LIBRARY");
        auto restoreCapture = qScopeGuard([] { injectLc3Capture = false; });
        auto* sound = SoundManager::instance();
        const bool previousDirectAlsa = sound->directAlsa();
        const auto outputDevice = sound->playbackDevice(), captureDevice = sound->captureDevice();
        auto restoreDirectAlsa = qScopeGuard([&] {
            if (withLc3) { debug_set_log_hook(nullptr); sound->setLinuxAudioRouting(outputDevice, captureDevice, previousDirectAlsa); }
            else sound->setDirectAlsa(previousDirectAlsa);
        });
        if (withLc3) {
            QVERIFY(sound->init());
            sound->setLinuxAudioRouting({}, {}, false); // Синтетический микрофон идёт через null, не через строгий hw: capture.
            nonzeroSamples = 0; directSamples = 0; leftEnergy = 0; rightEnergy = 0;
            startupVideoPts = -1; startupAudioPts = -1; firstShownPts = -1;
            debug_set_log_hook(observeStartupPts);
            injectLc3Capture = true; config.audioInput = StreamAudioInput::Microphone;
        }
#endif
        config.video.width = live ? 1280 : 640; config.video.height = live ? 720 : 360; config.video.fps = 30;
        if (avc && !live && stripes == 4) config.setInputFps(60);
        const auto directPrefix = !physical.isEmpty() ? physical
            : QByteArray("uvc-usb:") + (directDevice == "1" ? QByteArray() : directDevice + ':');
        // При явном запросе ждём именно указанную USB-камеру, даже если другие источники уже появились.
        auto hasDirectSource = [&] {
            const auto sources = engine.sources();
            return std::any_of(sources.cbegin(), sources.cend(), [&](const auto& item) { return item.id.startsWith(directPrefix); });
        };
        if (direct) QTRY_VERIFY_WITH_TIMEOUT(hasDirectSource(), 4000);
        const auto available = engine.sources();
        const auto source = std::find_if(available.cbegin(), available.cend(), [&](const auto& item) {
            return item.kind == StreamVideoSource::Camera && (!live
                || (direct ? item.id.startsWith(directPrefix) : item.id == "/dev/video0"));
        });
        if (source == available.cend() && live && !direct) QSKIP("Requested live USB camera unavailable");
        QVERIFY(source != available.cend()); config.source = *source;
        if (direct) {
            QVERIFY(!source->modes.isEmpty());
            const auto preferred = std::find_if(source->modes.cbegin(), source->modes.cend(), [&](const auto& mode) {
                if (gpuSeconds) return mode.size == QSize(1920, 1080) && mode.fps == 60;
                return mode.size == QSize(1280, 720) && mode.fps == 30;
            });
            if (gpuSeconds) QVERIFY(preferred != source->modes.cend());
            const auto& mode = preferred != source->modes.cend() ? *preferred : source->modes.front();
            config.video.width = mode.size.width(); config.video.height = mode.size.height(); config.setInputFps(mode.fps);
        }
        QSignalSpy errors(&engine, &StreamPublishEngine::errorOccurred);
        if (gpuSeconds) {
            config.video.bitrate = 12000000;
            config.automaticBitrate = false;
            config.usbHardwareJpeg = qEnvironmentVariableIntValue("UTUN_USB_CPU_JPEG") != 1;
        }
        const auto previewSize = config.usbHardwareJpeg ? QSize(960, 540) : QSize(config.video.width, config.video.height);
        QSignalSpy cpuEncoder(&engine, &StreamPublishEngine::softwareEncodingRequested);
#ifdef TEST_USB_GPU_VIDEO
        auto releaseCapture = qScopeGuard([&] {
            if (!physical.isEmpty() && QTest::currentTestFailed()) UsbPublishCameraFixture::releaseAfterFailure(engine);
        });
#endif
        if (direct && stripes == 2) {
            engine.setPreview(true, config);
            QTRY_COMPARE_WITH_TIMEOUT(engine.previewFrame().value<QImage>().size(), QSize(config.video.width, config.video.height), 5000);
        }
        QVERIFY(engine.start(channel, config));
        QTRY_VERIFY_WITH_TIMEOUT(engine.epoch() && errors.isEmpty(), 5000);
        stream_member_state member{};
        const auto sourceKey = stream_address_read(inst->my_ed25519_pubkey);
        QCOMPARE(stream_member_load(inst, group, sourceKey, &member, nullptr), STREAM_OK);
        QCOMPARE(member.source.n, 1); QCOMPARE(member.source.r, 0); QCOMPARE(member.source.block_size, STREAM_DIRECT_SIZE);
        if (gpuSeconds && !physical.isEmpty() && qEnvironmentVariableIsSet("UTUN_TEST_STREAM_JOIN")) {
            engine.setPreview(true, config);
            QTRY_COMPARE_WITH_TIMEOUT(engine.previewFrame().value<QImage>().size(), previewSize, 5000);
            qInfo("USB_NETWORK_JPEG cpu_requested=%d preview=%dx%d", !config.usbHardwareJpeg, previewSize.width(), previewSize.height());
            const auto before = engine.videoDropCounts();
            QEventLoop sustained;
            QTimer::singleShot(1000 * gpuSeconds, Qt::PreciseTimer, &sustained, &QEventLoop::quit);
            // Как в клиенте, обработка RGB в GUI не должна задерживать ETCP. Счётчик CPU принадлежит потоку.
            const auto resetThreadLoad = [this] {
                ua->load_state = 0; ua->load_head = ua->load_count = 0; ua->load = {};
            };
            const bool separate = !qEnvironmentVariableIsSet("UTUN_TEST_GUI_POLL");
            qInfo("USB_NETWORK_POLL thread=%s", separate ? "dedicated" : "gui");
            std::atomic<bool> polling{separate};
            std::thread core;
            if (separate) {
                poll.stop(); resetThreadLoad();
                core = std::thread([&] { while (polling) uasync_poll(ua, 10); });
            }
            sustained.exec();
            if (separate) {
                polling = false; core.join();
                resetThreadLoad(); poll.start(0);
            }
            const auto after = engine.videoDropCounts();
            qInfo("USB_NETWORK_PUBLISH codec=%d stripes=%u seconds=%d usb_errors=%llu other_drops=%llu", codec, stripes, gpuSeconds,
                  (unsigned long long)(after.usbErrors - before.usbErrors), (unsigned long long)(after.otherDrops - before.otherDrops));
            QVERIFY(errors.isEmpty()); QVERIFY(engine.running());
            QVERIFY2(cpuEncoder.isEmpty(), "USB JPEG benchmark requires hardware video encoding");
            engine.setPreview(false);
            engine.stop(); QTRY_VERIFY_WITH_TIMEOUT(!engine.active(), 4000);
            QTRY_VERIFY_WITH_TIMEOUT(engine.captureReleased(), 4000);
            return;
        }
        const bool checkKeys = !live && stripes == 4;
        constexpr uint64_t keyViewer = 401;
        auto stopKeyViewer = qScopeGuard([&] { if (checkKeys) gui_stream_stop(keyViewer); });
        if (checkKeys) QVERIFY(gui_stream_open(keyViewer, channel, inst->my_ed25519_pubkey, engine.epoch()));
#ifdef TEST_NULL_AUDIO
        const bool checkDirectStartup = !withLc3 && avc && !live && stripes == 2;
        if (checkDirectStartup) {
            QVERIFY(sound->init());
            QTRY_VERIFY_WITH_TIMEOUT(!sound->outputAvailable(), 2000);
            sound->setDirectAlsa(true);
            alsaAttempts = 0;
        }
#endif
        StreamPlayerWindow window(channel, testPeerKey(inst), engine.epoch(), "Ultra-low latency");
#ifdef TEST_NULL_AUDIO
        if (checkDirectStartup) QVERIFY(!sound->outputAvailable()); // Формат ещё неизвестен, mixer не должен занять PCM.
#endif
        auto* render = window.findChild<VideoRenderWidget*>(); QVERIFY(render);
        auto* mode = window.findChild<QCheckBox*>("streamLowLatency"); QVERIFY(mode);
        QSignalSpy shown(&window, &StreamPlayerWindow::framePresented);
        QEventLoop frames;
        const int minimumFrames = live ? 25 : 8;
        connect(&window, &StreamPlayerWindow::framePresented, &frames, [&] { if (shown.count() >= minimumFrames) frames.quit(); });
        QTimer stopWaiting; stopWaiting.setSingleShot(true);
        connect(&stopWaiting, &QTimer::timeout, &frames, &QEventLoop::quit);
        window.show();
        QPointer<QWidget> stripeGraph;
        if (checkKeys) {
            auto* button = window.findChild<QPushButton*>(QStringLiteral("streamFrameGraphsButton")); QVERIFY(button);
            QTest::mouseClick(button, Qt::LeftButton);
            stripeGraph = window.findChild<QWidget*>(QStringLiteral("streamFrameGraphs")); QVERIFY(stripeGraph);
        }
        stopWaiting.start(5000); frames.exec();
        QVERIFY(shown.count() >= minimumFrames);
        if (gpuSeconds) {
            if (stripes != 2) engine.setPreview(true, config);
            // Уменьшенная копия появляется только в аппаратной сессии. Плеер получает исходное видео.
            QTRY_COMPARE_WITH_TIMEOUT(engine.previewFrame().value<QImage>().size(), previewSize, 5000);
            const auto before = shown.count();
            QElapsedTimer measured; measured.start();
            QEventLoop sustained;
            QTimer::singleShot(gpuSeconds*1000, Qt::PreciseTimer, &sustained, &QEventLoop::quit);
            sustained.exec();
            qInfo("USB_GPU_PLAYBACK codec=%d stripes=%u duration_ms=%lld presented=%d physical=%d", codec, stripes,
                (long long)measured.elapsed(), int(shown.count()-before), !physical.isEmpty());
            QVERIFY2(cpuEncoder.isEmpty(), "USB JPEG benchmark requires hardware video encoding");
            QVERIFY(shown.count() > before);
        }
        QVERIFY(errors.isEmpty()); QVERIFY(!window.failed());
#ifdef TEST_NULL_AUDIO
        if (checkDirectStartup) {
            QVERIFY(alsaAttempts > 0);
            // Занятый hw сохраняет общий маршрут и открывает fallback после ожидания освобождения.
            QTRY_VERIFY_WITH_TIMEOUT(sound->outputAvailable() && !sound->exclusiveOutput() && !sound->outputWarning().isEmpty(),
                                     AlsaHandoff::TimeoutMs + 1200);
        }
        if (withLc3) {
            QTRY_VERIFY_WITH_TIMEOUT(directSamples.load() > 4000, 3000);
            QVERIFY(leftEnergy > rightEnergy && rightEnergy > 0);
            QVERIFY(startupVideoPts.load() >= 0);
            QCOMPARE(startupAudioPts.load(), startupVideoPts.load());
            QCOMPARE(firstShownPts.load(), startupVideoPts.load());
        }
#endif
        QTRY_VERIFY(mode->isChecked());
        QCOMPARE(streamPlaybackPreference.load(), StreamPlaybackPreference::Automatic);
#ifdef TEST_NULL_AUDIO
        QVERIFY(decoderOutputs >= unsigned(shown.count()) * stripes);
#endif
        if (avc && !live && stripes == 4) {
            const int before = shown.count();
            QEventLoop sustained;
            QTimer::singleShot(1250, &sustained, &QEventLoop::quit);
            sustained.exec();
            DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "fixture 60 FPS four stripes shown=%d interval_ms=1250", shown.count() - before);
            QVERIFY2(shown.count() - before >= 60, "Four stripes at 60 FPS must not fall behind the live source");
        }
        if (checkKeys) {
            QList<unsigned> masks;
            QList<uint64_t> keyPts;
            unsigned mask = 0;
            QElapsedTimer deadline; deadline.start();
            while (masks.size() < 6 && deadline.elapsed() < 4000) {
                std::deque<StreamRecord> records;
                if (!gui_stream_pull_batch(keyViewer, records, -1, STREAM_VIEWER_BATCH_RECORDS, -1)) { QTest::qWait(5); continue; }
                for (const auto& record : records) {
                    if (record.kind == StreamRecordKind::Opened) continue;
                    QCOMPARE(record.kind, StreamRecordKind::Video);
                    if (record.flags & STREAM_MEDIA_KEY) mask |= 1u << record.stripe;
                    if (record.stripe + 1 == stripes && mask) { masks.append(mask); keyPts.append(record.pts); mask = 0; }
                }
            }
            const QList<unsigned> expected{15, 1, 2, 4, 8, 1};
            QCOMPARE(masks.mid(0, expected.size()), expected);
            for (int i = 1; i < expected.size(); i++) {
                QVERIFY(keyPts[i] - keyPts[i - 1] >= 250000);
                QVERIFY(keyPts[i] - keyPts[i - 1] <= 400000);
            }
            auto* graphCanvas = stripeGraph->findChild<QWidget*>(QStringLiteral("streamFrameGraphsCanvas")); QVERIFY(graphCanvas);
            QTRY_VERIFY(hasOutputFrameMark(graphCanvas, qRgb(222, 117, 41))); // Qt отрисовал кадр с KEY только одной полосы.
            stripeGraph->close(); QTRY_VERIFY(stripeGraph.isNull());

            StreamPlayerWindow late(channel, testPeerKey(inst), engine.epoch(), "Join after staggered keys");
            QSignalSpy lateShown(&late, &StreamPlayerWindow::framePresented);
            late.show();
            QTRY_VERIFY_WITH_TIMEOUT(lateShown.count() >= 5, 2500);
            QVERIFY(!late.failed());
            const auto pixels = renderedVideo(*late.findChild<VideoRenderWidget*>());
            for (int i = 0; i < 4; i++) {
                const auto sample = pixels.pixelColor(pixels.width() / 2, (2 * i + 1) * pixels.height() / 8);
                QVERIFY(sample.red() > 180 && sample.blue() < 50 && sample.green() < 50);
            }
        }
        if (direct && stripes == 2) {
            const auto before = shown.count();
            // Пауза GUI заполняет оба слота USB. После ACK свежие кадры должны продолжить показ.
            QThread::msleep(130);
            QTRY_VERIFY_WITH_TIMEOUT(shown.count() > before + 3, 5000);
            QVERIFY(errors.isEmpty()); QVERIFY(!window.failed());
            engine.setPreview(false);
        }
#ifdef TEST_NULL_AUDIO
        if (!live && hevc && stripes == 4) {
            // Перегрузка не должна лишать декодер опорных кадров и давать чёрные полосы.
            auto restoreDelay = qScopeGuard([] { stripeDecodeMs = 0; });
            const auto before = shown.count();
            stripeDecodeMs = 14;
            QTRY_VERIFY_WITH_TIMEOUT(shown.count() >= before + 5, 3500);
            stripeDecodeMs = 0;
            QTRY_VERIFY_WITH_TIMEOUT(shown.count() >= before + 10, 3500);
            const auto pixels = renderedVideo(*render);
            for (int i = 0; i < 4; ++i) QVERIFY(pixels.pixelColor(pixels.width()/2, (2*i+1)*pixels.height()/8).red() > 180);
            QVERIFY(!window.failed() && errors.isEmpty());
        }
#endif
        if (!live) {
            const auto pixels = renderedVideo(*render);
            for (int y : {pixels.height() / 3, pixels.height() * 2 / 3}) {
                const auto sample = pixels.pixelColor(pixels.width() / 2, y);
                QVERIFY(sample.red() > 180 && sample.blue() < 50 && sample.green() < 50);
            }
            QTest::keyClick(mode, Qt::Key_Space);
            QVERIFY(!mode->isChecked());
            QCOMPARE(streamPlaybackPreference.load(), StreamPlaybackPreference::LowGlitches);
            const auto before = shown.count();
            QTRY_VERIFY_WITH_TIMEOUT(shown.count() > before + 3, 3000);
            QVERIFY(!mode->isChecked() && !window.failed());
        }
        if (gpuSeconds) engine.setPreview(false);
        window.close(); engine.stop(); QTRY_VERIFY_WITH_TIMEOUT(!engine.active(), 5000);
        if (gpuSeconds) QTRY_VERIFY_WITH_TIMEOUT(engine.captureReleased(), 4000);
#else
        QSKIP("Camera and FFmpeg fixture unavailable");
#endif
    }

    void lowLatencyKeepsCommonAudioRoute() {
#if defined(TEST_NULL_AUDIO) || defined(_WIN32)
        auto* sound = SoundManager::instance(); QVERIFY(sound->init());
#ifdef _WIN32
        const auto setCommon = [sound](bool enabled) { sound->setWaveRt(enabled); };
#else
        const auto setCommon = [sound](bool enabled) { sound->setDirectAlsa(enabled); };
#endif
        const auto previousCommon = sound->useCommonOutputForDirectStream();
        const auto previousMode = streamPlaybackPreference.load();
        const auto previousReserve = streamPlaybackAudioExtraMs.load();
        auto restoreState = qScopeGuard([&] {
            setCommon(previousCommon);
            streamPlaybackModeChanged(previousMode, false);
            streamPlaybackAudioExtraMs = previousReserve;
        });
        setCommon(true);
        streamPlaybackModeChanged(StreamPlaybackPreference::LowLatency, false);
        if (publisher) { QCOMPARE(stream_publish_finish(publisher), STREAM_OK); stream_close(publisher); publisher = nullptr; }
        QCOMPARE(stream_publish_open(inst, group, nullptr, &publisher), STREAM_OK);
        stream_info info{}; QCOMPARE(stream_get_info(publisher, &info), STREAM_OK); epoch = info.descriptor.source_epoch;
        static std::atomic<unsigned> attachments{0}, dedicatedRoutes{0};
        attachments = dedicatedRoutes = 0;
        debug_set_log_hook([](int, const char*, const char* message) {
            if (std::strstr(message, "audio stream attached id=")) ++attachments;
            if (std::strstr(message, "desktop audio route selected") && std::strstr(message, "consumer=dedicated")) ++dedicatedRoutes;
        });
        auto restoreLog = qScopeGuard([] { debug_set_log_hook(nullptr); });
        StreamPlayerWindow window(channel, testPeerKey(inst), epoch, "Common audio route");
        QCOMPARE(attachments.load(), 1u);
        for (auto reserve : {40u, 10u, 0u}) {
            streamPlaybackAudioExtraMs = reserve;
            QTest::qWait(100); // Несколько проходов GUI tick не должны пересоздавать callback.
            QCOMPARE(attachments.load(), 1u);
        }
        QCOMPARE(dedicatedRoutes.load(), 0u);
#ifdef _WIN32
        if (qEnvironmentVariableIsSet("UTUN_TEST_REQUIRE_WAVERT_OUTPUT")) QTRY_VERIFY(sound->exclusiveOutput());
#endif
        setCommon(false);
        QTRY_COMPARE(dedicatedRoutes.load(), 1u);
        setCommon(true);
        QTRY_COMPARE(attachments.load(), 2u);
        QTest::qWait(100);
        QCOMPARE(attachments.load(), 2u);
        QCOMPARE(dedicatedRoutes.load(), 1u);
        window.stop();
#else
        QSKIP("Test requires the Linux null output or Windows");
#endif
    }

    void lowLatencyTelemetry() {
#if defined(TEST_NULL_AUDIO) && defined(HAVE_FFMPEG)
        auto* sound = SoundManager::instance(); QVERIFY(sound->init());
        const auto output = sound->playbackDevice(), input = sound->captureDevice();
        const bool previousDirectAlsa = sound->directAlsa();
        const auto previousMode = streamPlaybackPreference.load();
        const auto previousCapacity = qgetenv("UTUN_STREAM_OUTPUT_MS");
        auto restore = qScopeGuard([&] {
            if (previousCapacity.isNull()) qunsetenv("UTUN_STREAM_OUTPUT_MS");
            else qputenv("UTUN_STREAM_OUTPUT_MS", previousCapacity);
            sound->setDirectAlsa(previousDirectAlsa);
            sound->setDevices(output, input);
            streamPlaybackModeChanged(previousMode, false);
            telemetryFixture = TelemetryFixture::disabled;
        });
        sound->setDirectAlsa(false);
        sound->setDevices({}, input);
        alsaAttempts = 0; alsaSelectedOutput = false;
        qputenv("UTUN_STREAM_OUTPUT_MS", "32");
        streamPlaybackModeChanged(StreamPlaybackPreference::LowLatency, false);
        telemetryFixture = TelemetryFixture::current;
        if (publisher) { QCOMPARE(stream_publish_finish(publisher), STREAM_OK); stream_close(publisher); publisher = nullptr; }
        QCOMPARE(stream_publish_open(inst, group, nullptr, &publisher), STREAM_OK);
        stream_info info{}; QCOMPARE(stream_get_info(publisher, &info), STREAM_OK); epoch = info.descriptor.source_epoch;
        StreamPlayerWindow window(channel, testPeerKey(inst), epoch, "Narrow tile", nullptr, true);
        window.setPlaybackSwitchVisible(false); window.setWindowControlsVisible(false);
        window.resize(245, 180); window.show();
        auto* delayGraph = window.findChild<QWidget*>(QStringLiteral("streamAudioDelayGraph")); QVERIFY(delayGraph && delayGraph->isVisible());
        auto* maximum = delayGraph->findChild<QLabel*>(QStringLiteral("streamAudioDelayMaximum")); QVERIFY(maximum);
        QVERIFY(!window.findChild<QLabel*>(QStringLiteral("streamLatency")));
        auto* telemetry = window.findChild<QLabel*>(QStringLiteral("streamTelemetry")); QVERIFY(telemetry);
        auto* scroll = window.findChild<QScrollArea*>(QStringLiteral("streamTelemetryScroll")); QVERIFY(scroll);
        auto* render = window.findChild<VideoRenderWidget*>(); QVERIFY(render);
        auto* statsToggle = window.findChild<QPushButton*>(QStringLiteral("streamStatisticsToggle")); QVERIFY(statsToggle);
        auto* overlay = render->findChild<QScrollArea*>(QStringLiteral("streamStatisticsOverlay")); QVERIFY(overlay);
        auto* stats = overlay->findChild<QLabel*>(QStringLiteral("streamStatisticsText")); QVERIFY(stats);
        QCOMPARE(maximum->text(), QStringLiteral("—"));
        QVERIFY(delayGraph->width() <= delayGraph->parentWidget()->width());
        QCOMPARE(alsaAttempts.load(), 0u);
        QTRY_VERIFY(telemetry->text().contains(QStringLiteral("2 ms&nbsp;↕")));
        const auto rows = telemetry->text().split(QStringLiteral("</tr>"));
        QCOMPARE(rows.size(), 3);
        QVERIFY(rows[0].contains(QStringLiteral("→&nbsp;7–11 ms")) && rows[0].contains(QStringLiteral("→&nbsp;9 ms")));
        QVERIFY(rows[1].contains(QStringLiteral("0 ms&nbsp;✓")) && rows[1].contains(QStringLiteral("2 ms&nbsp;↕")));
        QTRY_VERIFY(scroll->horizontalScrollBar()->maximum() > 0);
        QVERIFY(telemetry->height() <= scroll->viewport()->height());
        const auto videoGeometry = render->geometry();
        QTest::mouseClick(statsToggle, Qt::LeftButton);
        QVERIFY(overlay->isVisible() && !overlay->isWindow() && render->rect().contains(overlay->geometry()));
        QCOMPARE(render->geometry(), videoGeometry);
        QVERIFY(stats->text().contains(QStringLiteral("Relay node")) && stats->text().contains(QStringLiteral("ETCP&nbsp;loss")));
        const auto capacityCell = QStringLiteral("▤ Output capacity&nbsp;</td><td align='right'>&nbsp;");
        const auto relayLoss = QLocale().toString(1.4, 'f', 1) + QLatin1Char('%');
        QVERIFY(stats->text().contains(capacityCell + QStringLiteral("32&nbsp;ms")) && stats->text().contains(relayLoss));
        QTRY_VERIFY(overlay->verticalScrollBar()->maximum() > 0);
        const QString screenshot = qEnvironmentVariable("UTUN_TEST_STREAM_STATS_SCREENSHOT");
        if (!screenshot.isEmpty()) {
            window.resize(800, 545);
            QCoreApplication::processEvents();
            QVERIFY(window.grab().save(screenshot));
            window.resize(245, 180);
        }

        telemetryFixture = TelemetryFixture::stale;
        QTRY_VERIFY(telemetry->text().contains(QStringLiteral("—&nbsp;—")));
        QVERIFY(!telemetry->text().contains(QStringLiteral("2 ms&nbsp;↕")));
        QVERIFY(telemetry->text().contains(QStringLiteral("0 ms&nbsp;✓")));
        QVERIFY(!stats->text().contains(relayLoss));

        const auto devices = SoundManager::enumeratePlaybackDevices(); QVERIFY(!devices.isEmpty());
        qputenv("UTUN_STREAM_OUTPUT_MS", "25");
        sound->setDevices(devices.front().id, input);
        QTRY_VERIFY(stats->text().contains(capacityCell + QStringLiteral("25&nbsp;ms")));
        QCOMPARE(alsaAttempts.load(), 0u);
        QVERIFY(stats->text().contains(capacityCell + QStringLiteral("25&nbsp;ms")));

        sound->setDirectAlsa(true);
        QVERIFY(sound->outputWarning().isEmpty());
        QTRY_VERIFY(stats->text().contains(capacityCell + QStringLiteral("—")));
        QVERIFY(alsaSelectedOutput);
        QTRY_VERIFY_WITH_TIMEOUT(sound->outputWarning().contains(QStringLiteral("busy")) &&
                                 sound->outputWarning().contains(QStringLiteral("Using system audio")), AlsaHandoff::TimeoutMs + 1200);
        const auto attempts = alsaAttempts.load();
        QVERIFY(attempts > 1);
        sound->setDirectAlsa(true);
        QCOMPARE(alsaAttempts.load(), attempts);
        QVERIFY(!stats->text().contains(capacityCell + QStringLiteral("25&nbsp;ms")));
        sound->setDirectAlsa(false);
        QVERIFY(sound->outputWarning().isEmpty());
        QTRY_VERIFY(stats->text().contains(capacityCell + QStringLiteral("25&nbsp;ms")));
        window.stop();
        QVERIFY(stats->text().contains(capacityCell + QStringLiteral("—")));
#else
        QSKIP("Telemetry fixture requires FFmpeg and the Linux null output");
#endif
    }

    void lowLatencyTripleBuffer() {
#if defined(TEST_NULL_AUDIO) && defined(HAVE_FFMPEG)
        const auto previousMode = streamPlaybackPreference.load();
        streamPlaybackModeChanged(StreamPlaybackPreference::LowLatency, false); decoderOutputs = 0; countDecoderOutput = true;
        auto restore = qScopeGuard([&] { countDecoderOutput = false; streamPlaybackModeChanged(previousMode, false); });
        const AVCodec* encoder = avcodec_find_encoder_by_name("libx264"); QVERIFY(encoder);
        AVCodecContext* context = avcodec_alloc_context3(encoder); QVERIFY(context);
        AVFrame* raw = av_frame_alloc(); AVPacket* packet = av_packet_alloc();
        auto freeCodec = qScopeGuard([&] { av_packet_free(&packet); av_frame_free(&raw); avcodec_free_context(&context); });
        QVERIFY(raw && packet);
        context->width = 160; context->height = 90; context->pix_fmt = AV_PIX_FMT_YUV420P;
        context->time_base = {1, 30}; context->max_b_frames = 0;
        AVDictionary* options = nullptr; av_dict_set(&options, "preset", "ultrafast", 0); av_dict_set(&options, "tune", "zerolatency", 0);
        int opened = avcodec_open2(context, encoder, &options); av_dict_free(&options); QCOMPARE(opened, 0);
        raw->width = 160; raw->height = 90; raw->format = context->pix_fmt; QCOMPARE(av_frame_get_buffer(raw, 32), 0);
        if (publisher) { QCOMPARE(stream_publish_finish(publisher), STREAM_OK); stream_close(publisher); publisher = nullptr; }
        QCOMPARE(stream_publish_open(inst, group, nullptr, &publisher), STREAM_OK);
        QVERIFY(SoundManager::instance()->init());
        QCOMPARE(stream_publish_set_audio_enabled(publisher, 1), STREAM_OK); // Звук ещё ждёт PCM, видео должно показываться.
        stream_info info{}; QCOMPARE(stream_get_info(publisher, &info), STREAM_OK); epoch = info.descriptor.source_epoch;
        StreamPlayerWindow window(channel, testPeerKey(inst), epoch, "Three video buffers"); window.show();
        auto* render = window.findChild<VideoRenderWidget*>(); QVERIFY(render);
        QSignalSpy shown(&window, &StreamPlayerWindow::framePresented);
        auto publishFrame = [&](unsigned index, int luma) {
            QCOMPARE(av_frame_make_writable(raw), 0);
            for (int plane = 0; plane < 3; ++plane) for (int y = 0; y < (plane ? 45 : 90); ++y)
                memset(raw->data[plane] + y * raw->linesize[plane], plane ? 128 : luma, plane ? 80 : 160);
            raw->pts = index; QCOMPARE(avcodec_send_frame(context, raw), 0); QCOMPARE(avcodec_receive_packet(context, packet), 0);
            QByteArray data = index ? QByteArray() : QByteArray(4, '\0');
            data.append(reinterpret_cast<const char*>(packet->data), packet->size); av_packet_unref(packet);
            stream_media_block media{}; media.format = {160, 90, 0, STREAM_MEDIA_H264, STREAM_MEDIA_OPUS_STEREO, 1}; media.video_count = 1;
            media.video[0] = {index + 1, index * 33333u, (uint32_t)data.size(), 0, (uint32_t)data.size(),
                (uint8_t)(index ? 0 : STREAM_MEDIA_KEY), reinterpret_cast<const uint8_t*>(data.constData())};
            media.video[0].timing = {0, 1500, 500, 300, 400, 0, 1};
            uint8_t wire[7345]; size_t length = 0;
            QCOMPARE(stream_media_encode(&media, wire, sizeof(wire), &length), STREAM_OK);
            QCOMPARE(stream_publish_block(publisher, wire, length), STREAM_OK);
        };
        publishFrame(0, 45); QTRY_COMPARE(shown.count(), 1);
        auto* delayGraph = window.findChild<QWidget*>(QStringLiteral("streamAudioDelayGraph")); QVERIFY(delayGraph);
        auto* statsToggle = window.findChild<QPushButton*>(QStringLiteral("streamStatisticsToggle")); QVERIFY(statsToggle);
        auto* stats = window.findChild<QLabel*>(QStringLiteral("streamStatisticsText")); QVERIFY(stats);
        QTest::mouseClick(statsToggle, Qt::LeftButton);
        QTRY_VERIFY(delayGraph->isVisible() && stats->text().contains(QStringLiteral(
            "Capture&nbsp;</td><td align='right'>&nbsp;—&nbsp;</td><td align='right'>&nbsp;2&nbsp;ms&nbsp;</td>")));
        QTest::mouseClick(statsToggle, Qt::LeftButton);
        auto* graphButton = window.findChild<QPushButton*>(QStringLiteral("streamFrameGraphsButton")); QVERIFY(graphButton);
        QTest::mouseClick(graphButton, Qt::LeftButton);
        QPointer<QWidget> graph = window.findChild<QWidget*>(QStringLiteral("streamFrameGraphs")); QVERIFY(graph);
        auto* canvas = graph->findChild<QWidget*>(QStringLiteral("streamFrameGraphsCanvas")); QVERIFY(canvas);
        struct HoldPaint : QObject {
            QWidget* render = nullptr;
            int intercepted = 0;
            bool hold = true;
            bool eventFilter(QObject* target, QEvent* event) override {
                if (hold && target == render && event->type() == QEvent::Paint) { ++intercepted; return true; }
                return false;
            }
        } updates;
        updates.render = render;
        QSignalSpy painted(render, &VideoRenderWidget::framePainted);
        qApp->installEventFilter(&updates);
        publishFrame(1, 100); publishFrame(2, 180);
        QTRY_VERIFY(updates.intercepted > 0); QTRY_COMPARE(decoderOutputs.load(), 3u);
        QTRY_COMPARE(shown.count(), 3); QCOMPARE(painted.count(), 0);
        QTRY_VERIFY(hasOutputFrameMark(canvas, qRgb(208, 38, 64))); // Qt заменил кадр до Paint.
        graph->close(); QTRY_VERIFY(graph.isNull());
        updates.hold = false; render->update(); QTRY_COMPARE(painted.count(), 1);
        const QImage resumed = renderedVideo(*render);
        QVERIFY(resumed.pixelColor(resumed.rect().center()).red() > 150);
        publishFrame(3, 225);
        QTRY_VERIFY(renderedVideo(*render).pixelColor(resumed.rect().center()).red() > 200);

        auto* reserve = window.findChild<QComboBox*>(QStringLiteral("streamExtraReserve"));
        QVERIFY(reserve);
        auto restoreReserve = qScopeGuard([&] { reserve->setCurrentIndex(0); });
        reserve->setCurrentIndex(reserve->findData(200u));
        QTest::qWait(35);
        const auto beforeBuffered = shown.count();
        for (unsigned index = 4; index <= 11; ++index) publishFrame(index, 100);
        QTRY_COMPARE_WITH_TIMEOUT(shown.count(), beforeBuffered + 8, 1500); // Запас можно проиграть до нуля, не ожидая новых пачек.
        QTest::qWait(150);
        publishFrame(12, 210);
        QTRY_COMPARE_WITH_TIMEOUT(shown.count(), beforeBuffered + 9, 500); // Один кадр, 200 мс ещё не накопятся.
        reserve->setCurrentIndex(0);

        // Сеть возвращает задержанный материал сразу и затем продолжает с частотой источника.
        QTest::qWait(550);
        auto level = g_debug_config.category_levels[DEBUG_CATEGORY_VIDEO];
        debug_set_category_level(DEBUG_CATEGORY_VIDEO, DEBUG_LEVEL_TRACE);
        testedVideoTempo = 1000; debug_set_log_hook(observeVideoTempo);
        auto restoreLog = qScopeGuard([&] { debug_set_log_hook(nullptr); debug_set_category_level(DEBUG_CATEGORY_VIDEO, level); });
        unsigned index = 13;
        for (; index < 30; ++index) publishFrame(index, 110);
        QTimer source;
        source.setTimerType(Qt::PreciseTimer);
        connect(&source, &QTimer::timeout, this, [&] { publishFrame(index++, 110); });
        source.start(33);
        QTRY_VERIFY_WITH_TIMEOUT(testedVideoTempo > 1000 && shown.count() > beforeBuffered + 12, 2500);
        QVERIFY(testedVideoTempo <= StreamVideoClock::maximum);
        source.stop();
        QCOMPARE(stream_publish_finish(publisher), STREAM_OK); QTRY_VERIFY(window.finished()); QVERIFY(!window.failed());
#else
        QSKIP("Triple buffer fixture requires FFmpeg and the Linux decoder wrapper");
#endif
    }

    void streamDecoderFallback_data() {
        QTest::addColumn<bool>("missingDevice");
        QTest::addColumn<bool>("low");
        QTest::addColumn<bool>("striped");
        QTest::newRow("no-device") << true << true << false;
        QTest::newRow("vaapi-live") << false << true << false;
        QTest::newRow("vaapi-buffered") << false << false << false;
        QTest::newRow("vaapi-stripes") << false << true << true;
    }

    void streamDecoderFallback() {
#if defined(TEST_NULL_AUDIO) && defined(HAVE_FFMPEG)
        QFETCH(bool, missingDevice);
        QFETCH(bool, low);
        QFETCH(bool, striped);
        if (!missingDevice && !qEnvironmentVariableIsSet("UTUN_REQUIRE_STREAM_HW_DECODE")) QSKIP("Requires a VAAPI render device");
        if (!LiveVideoEncoder::hasEncoder("libx265")) QSKIP("HEVC test encoder unavailable");
        const auto previousMode = streamPlaybackPreference.load();
        const auto previousReserve = streamPlaybackExtraMs.exchange(0);
        streamPlaybackModeChanged(low ? StreamPlaybackPreference::LowLatency : StreamPlaybackPreference::LowGlitches, false);
        auto restore = qScopeGuard([&] {
            observeStreamDecoder = denyDecodeDevice = failGpuFrame = false;
            stripeDecodeMs = 0;
            streamPlaybackExtraMs = previousReserve; streamPlaybackModeChanged(previousMode, false);
        });

        LiveVideoConfig config; config.width = 160; config.height = 96; config.codec = STREAM_MEDIA_H265;
        config.backend = QStringLiteral("libx265"); // keyint=1 выбирает REXT у x265, а в тесте нужен аппаратно поддерживаемый Main.
        LiveVideoEncoder encoder;
        QVERIFY2(encoder.open(config, LiveVideoEncoder::Backend::SoftwareOnly), qPrintable(encoder.error()));
        QImage raw(config.width, config.height, QImage::Format_RGB32); raw.fill(Qt::green);
        QList<LiveEncodedFrame> encoded; QVERIFY(encoder.encode(raw, 0, true, encoded));
        QCOMPARE(encoded.size(), 1); QVERIFY(encoded.front().key);
        const auto key = encoded.front().data;
        encoder.close();

        if (publisher) { QCOMPARE(stream_publish_finish(publisher), STREAM_OK); stream_close(publisher); publisher = nullptr; }
        stream_parameters direct{}; direct.n = 1; direct.block_size = STREAM_DIRECT_SIZE;
        QCOMPARE(stream_publish_open(inst, group, striped ? &direct : nullptr, &publisher), STREAM_OK);
        QCOMPARE(stream_publish_set_audio_enabled(publisher, 0), STREAM_OK);
        stream_info info{}; QCOMPARE(stream_get_info(publisher, &info), STREAM_OK); epoch = info.descriptor.source_epoch;
        uint64_t frame = 0;
        bool abortPrevious = false;
        const auto publishFrame = [&](bool partial = false) {
            stream_media_block block{};
            block.format = {160, uint16_t(striped ? 192 : 96), 0, STREAM_MEDIA_H265, 0, 1, uint8_t(striped ? 2 : 0),
                {uint16_t(striped ? 96 : 0)}};
            block.video_count = striped && !partial ? 2 : 1;
            ++frame; const auto pts = frame * 33333; const auto size = uint32_t(key.size());
            for (unsigned i = 0; i < block.video_count; ++i) block.video[i] = {frame, pts, size, 0, size, STREAM_MEDIA_KEY,
                reinterpret_cast<const uint8_t*>(key.constData()), uint8_t(i)};
            if (abortPrevious) block.video[0].flags |= STREAM_MEDIA_ABORT_PREVIOUS;
            abortPrevious = partial;
            std::array<uint8_t, STREAM_DIRECT_SIZE> wire{}; size_t length = 0;
            QCOMPARE(stream_media_encode(&block, wire.data(), wire.size(), &length), STREAM_OK);
            QCOMPARE(stream_publish_block(publisher, wire.data(), length), STREAM_OK);
        };
        decodeDevices = decodedGpuFrames = decodedCpuFrames = failedGpuFrames = 0;
        denyDecodeDevice = missingDevice; observeStreamDecoder = true;
        StreamPlayerWindow window(channel, testPeerKey(inst), epoch, "HEVC decode fallback");
        auto stopViewer = qScopeGuard([&] { window.stop(); });
        auto* warning = window.findChild<QLabel*>(QStringLiteral("streamDecoderWarning")); QVERIFY(warning);
        QSignalSpy shown(&window, &StreamPlayerWindow::framePresented);
        window.show();
        for (int i = 0; i < 80 && (shown.count() < 3 || (!missingDevice && !decodedGpuFrames)); ++i) {
            publishFrame(); QTest::qWait(33);
        }
        QVERIFY(shown.count() >= 3); QCOMPARE(decodeDevices.load(), 1u);
        if (missingDevice) {
            QCOMPARE(decodedGpuFrames.load(), 0u); QVERIFY(decodedCpuFrames > 0);
        } else {
            QVERIFY(decodedGpuFrames > 0); QCOMPARE(decodedCpuFrames.load(), 0u);
            QVERIFY(warning->isHidden());
            const auto before = shown.count();
            failGpuFrame = true;
            for (int i = 0; i < 80 && (shown.count() < before + 3 || !decodedCpuFrames); ++i) {
                publishFrame(); QTest::qWait(33);
            }
            QCOMPARE(failedGpuFrames.load(), 1u); QVERIFY(decodedCpuFrames > 0);
            QVERIFY(shown.count() >= before + 3); QVERIFY(!window.failed());
            QCOMPARE(decodeDevices.load(), 1u);
        }
        QTRY_VERIFY(warning->isVisible() && warning->text().contains(QStringLiteral("CPU")));
        if (striped) QVERIFY(warning->text().contains(QLatin1Char('1')) && warning->text().contains(QLatin1Char('2')));
        window.stopAsync(); QTRY_VERIFY(window.released());
#else
        QSKIP("Requires the Linux FFmpeg decoder fixture");
#endif
    }

    void finishAndDetachPendingOwner() {
        QCOMPARE(stream_publish_finish(publisher), STREAM_OK); QTRY_COMPARE(snapshots.last().mid(33), QByteArray("[]"));
        stream_close(publisher); publisher = nullptr;
        QCOMPARE(stream_publish_open(inst, group, nullptr, &publisher), STREAM_OK);
        stream_info info{}; QCOMPARE(stream_get_info(publisher, &info), STREAM_OK); QVERIFY(info.descriptor.source_epoch != epoch);
        QVERIFY(gui_stream_open(103, channel, inst->my_ed25519_pubkey, epoch)); StreamRecord event;
        QVERIFY(receive(103, event)); QCOMPARE(event.reason, STREAM_CLOSE_SOURCE_CHANGED);
        QVERIFY(gui_stream_open(104, channel, inst->my_ed25519_pubkey, info.descriptor.source_epoch));
        gui_stream_detach(inst); QVERIFY(!gui_stream_ready()); QTest::qWait(20);
        QCOMPARE(stream_get_info(publisher, &info), STREAM_OK); QCOMPARE(info.owners, 1u);
    }

    void incompatibleMediaStopsRetry() {
#ifdef HAVE_FFMPEG
        const bool attach = !gui_stream_ready();
        if (attach) QVERIFY(gui_stream_attach(inst));
        auto detach = qScopeGuard([&] { if (attach) gui_stream_detach(inst); });
        if (publisher) { QCOMPARE(stream_publish_finish(publisher), STREAM_OK); stream_close(publisher); publisher = nullptr; }
        stream_parameters direct{}; direct.n = 1; direct.block_size = STREAM_DIRECT_SIZE;
        QCOMPARE(stream_publish_open(inst, group, &direct, &publisher), STREAM_OK);
        stream_info info{};
        QCOMPARE(stream_get_info(publisher, &info), STREAM_OK);
        const uint8_t accessUnit[] = {0, 0, 0, 0, 0x65};
        stream_media_block media{};
        media.format = {160, 90, 0, STREAM_MEDIA_H264, 0, 1, 2, {44}};
        media.video[0] = {1, 0, sizeof(accessUnit), 0, sizeof(accessUnit), STREAM_MEDIA_KEY, accessUnit, 0};
        media.video[1] = {1, 0, sizeof(accessUnit), 0, sizeof(accessUnit), STREAM_MEDIA_KEY, accessUnit, 1};
        media.video_count = 2;
        uint8_t legacy[128]; size_t length = 0;
        QCOMPARE(stream_media_encode(&media, legacy, sizeof(legacy), &length), STREAM_OK);
        legacy[3] = '4'; // У блока без аудио layout не изменился, но версия старая.
        QCOMPARE(stream_publish_block(publisher, legacy, length), STREAM_OK);
        const auto oldEpoch = info.descriptor.source_epoch;
        StreamGridWindow grid(channel); grid.show();
        const auto announce = [&](uint64_t current) {
            QJsonArray sources{QJsonObject{{"id", QString::fromLatin1(testPeerKey(inst).toHex())},
                {"epoch", QString::number(current, 16)}, {"name", QStringLiteral("Remote source")}, {"self", 0}}};
            QByteArray bytes = QByteArray::fromHex(channel.toLatin1()); bytes.append(char(1));
            bytes += QJsonDocument(sources).toJson(QJsonDocument::Compact);
            grid.onSources(reinterpret_cast<const uint8_t*>(bytes.constData()), bytes.size());
        };
        mediaVersionErrors = 0; debug_set_log_hook(observeLatencyLog);
        auto restoreLog = qScopeGuard([] { debug_set_log_hook(nullptr); });
        announce(oldEpoch);
        QPointer<StreamPlayerWindow> player = grid.findChild<StreamPlayerWindow*>();
        QVERIFY(player);
        QPointer<QLabel> status = player->findChild<QLabel*>(QStringLiteral("streamPlaybackStatus"));
        QVERIFY(status);
        QTRY_VERIFY(status && status->text() == QStringLiteral("Incompatible stream version. Update the broadcaster and player."));
        QVERIFY(player->finished() && !player->failed());
        QTest::qWait(750);
        QVERIFY(player);
        QCOMPARE(mediaVersionErrors.load(), 1u);
        QVERIFY(grid.close());
        QCOMPARE(stream_publish_finish(publisher), STREAM_OK); stream_close(publisher); publisher = nullptr;
        QCOMPARE(stream_publish_open(inst, group, nullptr, &publisher), STREAM_OK);
        QCOMPARE(stream_get_info(publisher, &info), STREAM_OK);
        epoch = info.descriptor.source_epoch; QVERIFY(epoch != oldEpoch);
        publish(QByteArray::fromHex("0000000065"));
        constexpr uint64_t viewerId = 9002;
        QVERIFY(gui_stream_open(viewerId, channel, inst->my_ed25519_pubkey, epoch));
        auto close = qScopeGuard([&] { gui_stream_stop(viewerId); });
        StreamRecord record;
        QVERIFY(receive(viewerId, record)); QCOMPARE(record.kind, StreamRecordKind::Opened);
        QVERIFY(receive(viewerId, record)); QCOMPARE(record.kind, StreamRecordKind::Video);
        QCOMPARE(record.data, QByteArray::fromHex("0000000065"));
#else
        QSKIP("FFmpeg playback unavailable");
#endif
    }

    void channelClosureNotifiesViewer() {
        // Предыдущая проверка оставляет синтетический NAL. Его ошибка декодирования может опередить закрытие канала.
        if (publisher) { QCOMPARE(stream_publish_finish(publisher), STREAM_OK); stream_close(publisher); publisher = nullptr; }
        QCOMPARE(stream_publish_open(inst, group, nullptr, &publisher), STREAM_OK);
        if (!gui_stream_ready()) QVERIFY(gui_stream_attach(inst));
        QVERIFY(gui_stream_watch(channel));
        stream_info info{}; QCOMPARE(stream_get_info(publisher, &info), STREAM_OK);
        QVERIFY(gui_stream_open(105, channel, inst->my_ed25519_pubkey, info.descriptor.source_epoch));
        StreamRecord event; QVERIFY(receive(105, event)); QCOMPARE(event.kind, StreamRecordKind::Opened);
#ifdef HAVE_FFMPEG
        StreamPlayerWindow window(channel, testPeerKey(inst), info.descriptor.source_epoch, "Closing channel");
        QTRY_VERIFY(stream_get_info(publisher, &info) == STREAM_OK && info.owners == 3);
#endif
        chat_core_delete_channel(inst, qPrintable(channel));
        QVERIFY(receive(105, event)); QCOMPARE(event.kind, StreamRecordKind::Closed); QCOMPARE(event.reason, STREAM_CLOSE_GROUP);
#ifdef HAVE_FFMPEG
        QTRY_VERIFY(window.finished()); QVERIFY(!window.failed()); // Закрытый канал не запускает бесконечный retry.
#endif
        QTRY_COMPARE(snapshots.last().mid(33), QByteArray("[]"));
        QVERIFY(!stream_handle_active(publisher)); QCOMPARE(stream_handle_reason(publisher), STREAM_CLOSE_GROUP);
    }

    void cleanupTestCase() {
        poll.stop(); gui_stream_detach(inst); stream_close(publisher); uasync_mark_stopped(ua);
        SoundManager::instance()->shutdown();
        utun_instance_destroy(inst); uasync_destroy(ua, 0);
        QCOMPARE(u_get_allocated_count(), allocations);
    }
};
int main(int argc, char** argv) {
#ifdef HAVE_STREAM_CAPTURE
    if (argc >= 3 && QByteArray(argv[1]) == "--video-capture-worker") {
        const auto fixture = qgetenv("UTUN_STREAM_CAPTURE_FIXTURE");
        if (!fixture.isEmpty()) {
            QGuiApplication app(argc, argv); debug_config_init(); debug_set_level(DEBUG_LEVEL_INFO);
#ifdef TEST_USB_GPU_VIDEO
            if (fixture == "gpu-mjpeg")
                return video_capture_worker_run(QString::fromLocal8Bit(argv[2]), std::make_unique<UsbPublishCameraFixture>(), VideoCapture::Usage::Stream, true);
#endif
            if (fixture == "usb-direct-recover") return StreamUsbCaptureFixture::run(QString::fromLocal8Bit(argv[2]), 60);
            return video_capture_worker_run(QString::fromLocal8Bit(argv[2]), std::make_unique<StreamCaptureFixture>(fixture),
                VideoCapture::Usage::Stream);
        }
        return video_capture_worker_main(argc, argv);
    }
#endif
    QApplication app(argc, argv); StreamViewTest test; return QTest::qExec(&test, argc, argv);
}
#include "test_stream_view.moc"
