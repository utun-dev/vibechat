#ifdef STREAM_CATCHUP_TEST
#include "../tests/stream_catchup_probe.h"
#endif
#include "streamplayer_window.h"
#include "frameless_window_chrome.h"
#include "stream_window_style.h"
#include "stream_view_button.h"
#include "stream_playback_preferences.h"
#include "videoplayer_window.h"
#include "video_frame_image.h"
#include "live_video_pixels.h"
#include "sound_manager.h"
#include "stream_audio_output.h"
#include "stream_mixed_audio.h"
#include "stream_video_clock.h"
#include "stream_live_startup.h"
#include "stream_latency_report.h"
#include "stream_frame_graph_window.h"
#include "../../../src/stream/stream_video_output_meter.h"
#include "stream_gpu_output.h"
#include "capture_controls.h"
#include <QLocale>
#include <QApplication>
#include "../transport/stream_bridge.h"
#include <QVBoxLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QScrollArea>
#include <QScrollBar>
#include <QStyle>
#include <QPushButton>
#include <QSlider>
#include <QCloseEvent>
#include <QCursor>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QPainter>
#include <QResizeEvent>
#include <QStyleOptionFocusRect>
#include <QEasingCurve>
#include <atomic>
#include <array>
#include <thread>
#include <mutex>
#include <optional>
#include <condition_variable>
#include <deque>
#include <chrono>
#include <algorithm>
#include <cstring>
#include <cerrno>
#include <climits>
#include <cmath>
#include <initializer_list>
#include "stream_lc3plus.h"

extern "C" {
#include "../../../lib/debug_config.h"
#include "../../../lib/u_async.h"
#include "../../../src/stream/stream.h"
#include "../../../src/stream/stream_playback_clock.h"
#include "../../../src/stream/stream_playback_audio.h"
#include "../../../src/stream/stream_live_policy.h"
#ifdef HAVE_FFMPEG
#include "../../../src/video/video.h"
#include <libavutil/hwcontext.h>
#include <libavutil/pixdesc.h>
#endif
}

#ifdef HAVE_FFMPEG
#include "stream_video_decoder.h"
#endif

namespace {
int64_t nowUs() {
    return int64_t(stream_latency_now());
}
QString text(const char* value) { return QCoreApplication::translate("ChatGui", value); }

stream_latency_sample latencySample(const StreamRecord& record, uint64_t generation) {
    stream_latency_sample sample{};
    sample.source = record.timing; sample.generation = generation; sample.pts = record.pts;
    sample.ready_mono = record.readyMono; sample.ready_unix = record.readyUnix;
    return sample;
}

StreamVideoTrace::Stripe stripeTrace(const StreamRecord& r) {
    return {r.timing, r.firstSeq, r.lastSeq, r.readyUnix, int64_t(r.receivedMono), int64_t(r.readyMono),
            int64_t(r.requestedMono), int64_t(r.preparedMono), int64_t(r.pulled)};
}

QString latencyTime(int64_t us, bool estimate = false) {
    if (us < 0) return QStringLiteral("—");
    return (estimate ? QStringLiteral("≈") : QString()) + text("%1 ms").arg((us + 500) / 1000);
}

const QString statisticsTable = QStringLiteral("<table border='0' cellspacing='1' cellpadding='1'>");

QString statisticsRow(std::initializer_list<QString> cells, bool header = false, const QString& color = {}) {
    QString row = QStringLiteral("<tr>");
    bool first = true;
    for (const auto& cell : cells) {
        row += first ? QStringLiteral("<td align='left'") : QStringLiteral("<td align='right'");
        if (header) row += QStringLiteral(" bgcolor='#263646'><b>");
        else if (!color.isEmpty()) row += QStringLiteral(" style='color:%1'>").arg(color);
        else row += QLatin1Char('>');
        QString value = cell.toHtmlEscaped();
        if (!first) value.replace(QLatin1Char(' '), QStringLiteral("&nbsp;"));
        row += QStringLiteral("&nbsp;") + value + QStringLiteral("&nbsp;");
        row += header ? QStringLiteral("</b></td>") : QStringLiteral("</td>");
        first = false;
    }
    return row + QStringLiteral("</tr>");
}

/* Обычный QSlider по клавишам/доступности: ползунок над треугольной шкалой, слева от него залит выбранный уровень. */
class StreamVolumeSlider : public QSlider {
public:
    explicit StreamVolumeSlider(QWidget* parent) : QSlider(Qt::Horizontal, parent) {
        setRange(0, 100); setValue(100); setFixedSize(100, 26); setFocusPolicy(Qt::StrongFocus);
    }
protected:
    void paintEvent(QPaintEvent*) override {
        QPainter painter(this); painter.setRenderHint(QPainter::Antialiasing);
        const QRectF area(4, 12, width() - 8, height() - 14);
        const qreal position = area.left() + area.width() * (value() - minimum()) / std::max(1, maximum() - minimum());
        QPolygonF triangle; triangle << area.bottomLeft() << area.topRight() << area.bottomRight();
        QColor outline = palette().color(QPalette::WindowText); outline.setAlpha(100);
        QColor empty = outline; empty.setAlpha(35);
        painter.setPen(Qt::NoPen); painter.setBrush(empty); painter.drawPolygon(triangle);
        painter.save(); painter.setClipRect(QRectF(area.left(), area.top(), position - area.left(), area.height()));
        painter.setBrush(palette().highlight()); painter.drawPolygon(triangle); painter.restore();
        painter.setPen(QPen(outline, 1)); painter.setBrush(Qt::NoBrush); painter.drawPolygon(triangle);
        painter.drawLine(QPointF(area.left(), 5), QPointF(area.right(), 5));
        painter.setPen(Qt::NoPen); painter.setBrush(palette().highlight());
        painter.drawRoundedRect(QRectF(position - 3, 0, 6, 10), 2, 2);
        if (hasFocus()) {
            QStyleOptionFocusRect focus; focus.initFrom(this); focus.rect = rect();
            style()->drawPrimitive(QStyle::PE_FrameFocusRect, &focus, &painter, this);
        }
    }
    void mousePressEvent(QMouseEvent* event) override {
        if (event->button() != Qt::LeftButton) { QSlider::mousePressEvent(event); return; }
        setSliderDown(true); selectPosition(event); event->accept();
    }
    void mouseMoveEvent(QMouseEvent* event) override {
        if (!isSliderDown()) { QSlider::mouseMoveEvent(event); return; }
        selectPosition(event); event->accept();
    }
    void mouseReleaseEvent(QMouseEvent* event) override {
        if (event->button() != Qt::LeftButton || !isSliderDown()) { QSlider::mouseReleaseEvent(event); return; }
        selectPosition(event); setSliderDown(false); event->accept();
    }
private:
    void selectPosition(QMouseEvent* event) {
        setSliderPosition(QStyle::sliderValueFromPosition(minimum(), maximum(), event->pos().x() - 4, width() - 8));
    }
};

/* Ровно восемь Unicode code points и один компактный знак многоточия; HTML имён экранируется. */
QString shortNodeName(const char* name) {
    QString value = QString::fromUtf8(name); int end = 0, count = 0;
    while (end < value.size() && count < 8) {
        if (value.at(end).isHighSurrogate() && end + 1 < value.size() && value.at(end + 1).isLowSurrogate()) end++;
        end++; count++;
    }
    return (value.left(end) + (end < value.size() ? QStringLiteral("…") : QString())).toHtmlEscaped();
}

QString bufferTime(int64_t us) {
    if (us < 0) return QStringLiteral("?");
    QString value = QString::number(us / 1000000.0, 'f', 1);
    if (value.endsWith(QStringLiteral(".0"))) value.chop(2);
    return value + QStringLiteral("S");
}

bool usesDedicatedStreamOutput(bool lowLatency) {
#if defined(__linux__) || defined(_WIN32)
    return lowLatency && !SoundManager::instance()->useCommonOutputForDirectStream();
#else
    (void)lowLatency;
    return false;
#endif
}

void reportMixedTiming(StreamLatencyReport& report, const stream_playback_audio_render& pcm, const StreamMixTiming& device,
                       unsigned missing, uint64_t missedBefore) {
    if (!stream_latency_sample_present(&pcm.timing) && !missing && !missedBefore) return;
    const auto now = stream_latency_now();
    const auto steady = nowUs();
    if (!now) return;
    const int64_t predicted = device.outputUs > 0 ? int64_t(now) + device.outputUs - steady : 0;
    const auto offsetUs = [](uint64_t frames) { return int64_t(frames * 1000 / 48); };
    if (stream_latency_sample_present(&pcm.timing)) {
        auto timing = pcm.timing;
        timing.written = now;
        const auto output = predicted + offsetUs(pcm.timing_offset);
        if (predicted > 0 && output >= int64_t(now)) { timing.output = output; timing.output_estimated = 1; }
        report.sample(StreamLatencyReport::AudioDevice, timing);
    }
    if (missedBefore) {
        const auto at = std::max<int64_t>(1, (predicted > 0 ? predicted : int64_t(now)) - offsetUs(missedBefore));
        report.event(StreamLatencyReport::AudioDevice, {STREAM_LATENCY_UNDERRUN, uint64_t(at), 0, 0, 0,
                                                        unsigned(std::min<uint64_t>(UINT_MAX, missedBefore)), 2});
    }
    if (missing) {
        const auto at = predicted > 0 ? predicted + offsetUs(pcm.lead + pcm.media) : int64_t(now);
        report.event(StreamLatencyReport::AudioDevice, {STREAM_LATENCY_UNDERRUN, uint64_t(at), 0, 0, 0, missing, 3});
    }
}
}

/* GUI: максимум и текущая задержка справа, разрывы на оси выхода, первая оценка — контуром у правого края. */
class StreamAudioDelayGraph final : public QWidget {
public:
    StreamAudioDelayGraph(uint64_t id, QWidget* parent)
        : QWidget(parent), m_id(id), m_maximum(new QLabel(QStringLiteral("—"), this)), m_current(new QLabel(QStringLiteral("—"), this)) {
        setObjectName(QStringLiteral("streamAudioDelayGraph")); setFixedHeight(GraphHeight);
        setAccessibleName(text("Local audio delay"));
        m_maximum->setObjectName(QStringLiteral("streamAudioDelayMaximum"));
        m_current->setObjectName(QStringLiteral("streamAudioDelayCurrent"));
        auto font = m_maximum->font(); font.setPixelSize(10); m_maximum->setFont(font);
        m_current->setFont(font);
        m_maximum->resize(m_maximum->fontMetrics().horizontalAdvance(QStringLiteral("≈60000 ms")) + 3, m_maximum->sizeHint().height());
        m_maximum->move(PlotWidth + LabelGap, 0);
        m_current->resize(m_maximum->size()); m_current->move(PlotWidth + LabelGap, m_maximum->height());
        setDelayToolTip(-1, false, m_trace.current);
    }

    QSize sizeHint() const override { return {PlotWidth + LabelGap + m_maximum->width(), GraphHeight}; }

    void setTrace(StreamLatencyReport::AudioTrace trace, uint64_t now) {
        const auto maximum = std::max_element(trace.points.cbegin(), trace.points.cend(), [](const auto& a, const auto& b) {
            return a.delayUs != b.delayUs ? a.delayUs < b.delayUs : a.estimated < b.estimated;
        });
        const int64_t maxUs = maximum != trace.points.cend() ? maximum->delayUs : -1;
        const int64_t ceiling = maxUs >= 0 ? (maxUs + 999) / 1000 * 1000 : -1;
        const bool estimated = maxUs >= 0 && maximum->estimated;
        m_maximum->setText(latencyTime(ceiling, estimated));
        m_current->setText(latencyTime(trace.current.delayUs, trace.current.estimated));
        setDelayToolTip(maxUs, estimated, trace.current);
        m_preview = maxUs < 0 && trace.current.at > now;
        m_scaleUs = std::max<int64_t>(1, ceiling);
        if ((trace.current.delayUs >= 0) != (m_trace.current.delayUs >= 0))
            DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "stream audio delay graph id=%llu current_us=%lld estimated=%d pending_output=%d refresh_us=%lld",
                (unsigned long long)m_id, (long long)trace.current.delayUs, trace.current.estimated, trace.current.at > now,
                (long long)StreamLatencyReport::AudioGraphPeriodUs);
        m_trace = std::move(trace); m_now = now; update();
    }

private:
    static constexpr int PlotWidth = 84, GraphHeight = 32, LabelGap = 4;
    const uint64_t m_id;
    QLabel* const m_maximum;
    QLabel* const m_current;
    StreamLatencyReport::AudioTrace m_trace;
    uint64_t m_now = 0;
    int64_t m_scaleUs = 1;
    bool m_preview = false;

    void setDelayToolTip(int64_t maximum, bool estimated, const StreamLatencyReport::AudioPoint& current) {
        const auto exact = [](int64_t us, bool approx) {
            if (us < 0) return QStringLiteral("—");
            return (approx ? QStringLiteral("≈") : QString()) + text("%1 ms").arg(QLocale().toString(us / 1000.0, 'f', 3));
        };
        const auto tip = text("Local audio delay from block readiness to output. Last 10 seconds. Red marks audio dropouts.") +
            QLatin1Char('\n') + text("Maximum delay · %1").arg(exact(maximum, estimated)) +
            QLatin1Char('\n') + text("Current delay · %1").arg(exact(current.delayUs, current.estimated));
        if (toolTip() != tip) { setToolTip(tip); m_maximum->setToolTip(tip); m_current->setToolTip(tip); }
    }

    void resizeEvent(QResizeEvent*) override {
        const bool labelsFit = width() >= sizeHint().width();
        m_maximum->setVisible(labelsFit); m_current->setVisible(labelsFit);
    }

    void paintEvent(QPaintEvent*) override {
        if (!width()) return;
        QPainter painter(this);
        const int plotWidth = width() >= sizeHint().width() ? PlotWidth : width();
        const QRectF plot(0, 0, plotWidth, height());
        auto background = palette().color(QPalette::WindowText); background.setAlpha(30);
        painter.fillRect(plot, background);
        const auto bounds = plot.adjusted(0, 1, -1, -1);
        const auto x = [&](uint64_t at) {
            return bounds.right() - bounds.width() * (m_now - at) / StreamLatencyReport::AudioTraceUs;
        };
        painter.setClipRect(plot);
        painter.setPen(palette().color(QPalette::Mid));
        painter.drawLine(bounds.topLeft(), bounds.topRight());
        painter.setRenderHint(QPainter::Antialiasing);
        const QColor delayColor(50, 173, 129);
        painter.setPen(delayColor);
        if (m_preview) painter.drawEllipse(QPointF(bounds.right() - 2, bounds.top() + 2), 1.5, 1.5);
        QPointF previous;
        uint64_t previousAt = 0, generation = 0;
        auto gap = m_trace.gaps.cbegin();
        for (const auto& point : m_trace.points) {
            while (gap != m_trace.gaps.cend() && *gap <= point.at) {
                if (*gap >= previousAt) previousAt = 0;
                ++gap;
            }
            if (point.delayUs < 0) { previousAt = 0; continue; }
            const QPointF coordinate(x(point.at), bounds.bottom() - bounds.height() * point.delayUs / m_scaleUs);
            if (previousAt && generation == point.generation && point.at - previousAt <= 350000) painter.drawLine(previous, coordinate);
            else {
                painter.setBrush(delayColor); painter.drawEllipse(coordinate, 1, 1); painter.setBrush(Qt::NoBrush);
            }
            previous = coordinate; previousAt = point.at; generation = point.generation;
        }
        painter.setRenderHint(QPainter::Antialiasing, false);
        painter.setPen(QColor("#dc5258"));
        for (auto at : m_trace.gaps) {
            const int column = qRound(x(at));
            painter.drawLine(column, plot.top(), column, plot.bottom() - 1);
        }
    }
};

/* Одна гибкая ячейка строки. Телеметрия остаётся доступна через прокрутку; миниграфик сжимается, не задевая кнопки. */
class StreamTelemetryRow final : public QWidget {
public:
    StreamTelemetryRow(QLabel* label, uint64_t id, QWidget* parent)
        : QWidget(parent), m_scroll(new QScrollArea(this)), m_graph(new StreamAudioDelayGraph(id, this)), m_id(id) {
        setObjectName(QStringLiteral("streamInlineTelemetry"));
        setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
        setFixedHeight(std::max(m_graph->height(), fontMetrics().height() * 2 + style()->pixelMetric(QStyle::PM_ScrollBarExtent) + 4));
        m_scroll->setObjectName(QStringLiteral("streamTelemetryScroll")); m_scroll->setFrameShape(QFrame::NoFrame);
        m_scroll->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff); m_scroll->setAlignment(Qt::AlignLeft | Qt::AlignVCenter);
        m_scroll->setWidget(label);
    }

    StreamAudioDelayGraph* graph() const { return m_graph; }

protected:
    void resizeEvent(QResizeEvent*) override {
        const int gap = width() >= 24 ? 4 : 0;
        const int available = width() - gap;
        const int preferred = m_graph->sizeHint().width();
        const int graphWidth = std::min(preferred, available - std::min(56, available / 3));
        m_scroll->setGeometry(0, 0, available - graphWidth, height());
        m_graph->setGeometry(width() - graphWidth, (height() - m_graph->height()) / 2, graphWidth, m_graph->height());
        const int compact = graphWidth < preferred;
        if (m_compact != compact) {
            m_compact = compact;
            DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "stream audio delay graph id=%llu inline=1 compact=%d graph_width=%d telemetry_width=%d",
                (unsigned long long)m_id, compact, graphWidth, m_scroll->width());
        }
    }

private:
    QScrollArea* const m_scroll;
    StreamAudioDelayGraph* const m_graph;
    const uint64_t m_id;
    int m_compact = -1;
};

struct StreamPlayerWindow::Playback {
    struct DecoderStatus {
        unsigned total = 0, visible = 0, cpu = 0; // Полос всего, в изображении и на CPU среди видимых. Целый кадр считаем за одну.
        bool operator==(const DecoderStatus&) const = default;
    };
    unsigned shownRotation = 0;
    DecoderStatus shownDecoder, reportedDecoder; // Показанный кадр под lock и последняя индикация GUI.
    struct Video {
        QImage image; // Память слота принадлежит video worker до публикации готового кадра.
        int64_t pts = -1, readyAt = 0;
        StreamFrameGraph::FrameTag tag; // Общий ID и тип KEY полного кадра.
        stream_latency_sample latency{};
        StreamVideoTrace trace;
        uint64_t generation = 0;
        uint32_t revision = 0;
        unsigned rotation = 0;
        DecoderStatus decoder;
    };
    struct AudioGap {
        uint64_t count = 0, missingFrames = 0, episodes = 0, session = 0, device = 0;
        int64_t at = 0;
        unsigned requested = 0, received = 0;
        unsigned pcmBefore = 0, pcmAfter = 0;
        int tempo = 1000;
        int64_t reserve = 0, feedAge = -1, workerAge = -1, audioPts = -1;
        int64_t deviceLead = 0, guard = 0, minimum = 0, callbackGap = 0, pendingGain = 0;
        int64_t edge = -1, played = -1, target = 0;
        unsigned pcmGoal = 0;
        size_t videoQueue = 0;
    } audioGap;
    uint64_t id = gui_stream_next_id(), epoch = 0;
    QString group;
    QByteArray source;
    int64_t createdAt = nowUs(), firstInputAt = 0;
    std::atomic<bool> running{true}, audioAvailable{false};
    std::atomic<bool> directAudio{false}, directFault{false};
    std::atomic<uint64_t> audioRouteGeneration{0};
    std::atomic<bool> complete{false}, failed{false};
    std::atomic<float> volume{1.0f};
    float outputVolume = 0.0f;
    uint64_t audioGeneration = 0;
    std::atomic<uint64_t> audioTimingGeneration{1};
    SoundManager::StreamOutput mixOutput = SoundManager::StreamOutput::Unknown;
    StreamMixedAudio mixed;
    StreamMixedAudio::Status mixStatus{};
    bool commonLive = false, initialMixRefill = false, mixRefilling = false;
    uint64_t mixSession = 0, mixDevice = 0, mixRoute = 0; // Привязка текущего decoder, под lock.
    unsigned mixSafetyFrames = 0;
    unsigned mixQuantum = 0, pcmGoal = 0; // 48 кГц. Доступ под lock.
    int64_t mixDeviceLead = -1; // Диагностическая оценка отдельно от часов воспроизведения.

    unsigned directGaps = 0;
    unsigned directDeviceFrames = 0, directPrepareLimit = 0;
    stream_mix_reserve::Preparation mixPreparation;
    unsigned directUnplayedFrames = 0;
    int64_t directPlayedPts = -1, directFloorAgeUs = -1;
    bool directCanCatchup = false, directNotifyPending = false;
    enum class AudioStart { Ready, WaitingForFormat, FormatReady, Opening };
    std::atomic<AudioStart> audioStart{AudioStart::Ready}; // В автоматическом режиме ALSA сначала определяем формат потока.
    unsigned extraReserveMs = 0; // Рабочее значение Low Latency, под lock.
    unsigned audioTargetMs = streamPlaybackAudioTargetMs(); // Суммарная цель аудио Low Latency, под lock.
    uint64_t directSilence = 0;
    PcmUnderrun::Stats fill{}; // Последний снимок активного источника, под lock.
    std::thread worker, videoWorker;
#ifdef HAVE_STREAM_GPU_OUTPUT
    std::thread gpuWorker;
    std::unique_ptr<StreamGpuWake> gpuWake; // Неизменен после старта. Закрывается после join.
    StreamGpuViewport gpuView; // GUI публикует под lock.
    std::atomic<bool> gpuActive{false};
    bool gpuPending = false; // Загружается или ждёт Present; под lock.
#endif
    StreamLatencyReport latency;
    StreamAudioOutput audioOutput;
    std::deque<StreamRecord> videoInput; // Reader -> video worker; в Low Latency не более одного кадра или его полос.
    uint64_t videoGeneration = 1;
    uint32_t videoRevision = 0; // Ревизия, которую сейчас декодируем. Сбрасывает уже загруженный, но ещё не показанный кадр.
    std::atomic<uint64_t> resumeGeneration{0};
    std::atomic<uint64_t> gapStarted{0};
    stream_latency_sample pendingPaint{}; // Только GUI, заменяется при каждой выдаче кадра виджету.
    int64_t pendingVideoPaint = -1; // PTS отправленного в Qt изображения, пока paintEvent не подтвердил его.
    uint64_t pendingVideoPaintGeneration = 0;
    StreamVideoTrace paintTrace; // Только GUI, пока виджет не подтвердил paint.
    StreamFrameGraph::LocalMarks graphMarks;
    struct GraphPaint {
        int64_t pts = -1; // GUI: последний кадр, ещё не подтверждённый framePainted.
        uint64_t generation = 0;
        StreamFrameGraph::FrameTag tag;
    } graphPaint;
    bool videoBusy = false, videoInputEnded = false;
    bool warmupOutputPending = false; // FFmpeg принял пакет, но ещё не отдал весь готовый вывод.
    std::mutex lock;
    std::mutex wakeLock;
    std::condition_variable wake;
    uint64_t wakeVersion = 0, dataSignals = 0;
    std::array<Video, 3> videoSlots; // Отображаемый, готовый и заполняемый кадры могут жить одновременно.
    std::deque<int> videos; // Индексы готовых слотов в порядке выхода FFmpeg; под lock.
    int displayed = -1, replacing = -1, converting = -1; // Слоты, временно исключённые из выдачи video worker.
    std::atomic<bool> displayWake{false}, ultraLowLatency{false};
    bool lowLatency() const { return streamPlaybackLowLatency(ultraLowLatency); }
    bool nativeOutput() const {
#ifdef HAVE_STREAM_GPU_OUTPUT
        return gpuActive.load(std::memory_order_acquire);
#else
        return false;
#endif
    }
    StreamVideoOutput outputStage() const {
#ifdef HAVE_STREAM_GPU_OUTPUT
        if (nativeOutput()) return StreamGpuOutput::stage();
#endif
        return StreamVideoOutput::QtPaint;
    }
    bool outputPending() const {
#ifdef HAVE_STREAM_GPU_OUTPUT
        return gpuPending;
#else
        return false;
#endif
    }
    void wakeOutput() {
#ifdef HAVE_STREAM_GPU_OUTPUT
        if (nativeOutput()) gpuWake->signal();
#endif
    }
    unsigned smallPcmGoal() const {
        if (directAudio || !mixQuantum) return 0;
        const bool lc3 = media.audio_codec == STREAM_MEDIA_LC3PLUS_STEREO;
        const unsigned packet = lc3 ? STREAM_MEDIA_LC3PLUS_SAMPLES : 960;
        if (!lowLatency()) return std::max({1920u, 2 * mixQuantum, packet});
        return stream_mix_reserve::liveFloor(mixOutput, mixQuantum, packet, mixSafetyFrames);
    }
    static unsigned prefill(int mode, bool lc3) {
        return lc3 && mode == STREAM_PLAYBACK_LOW_LATENCY ? 32 : 40;
    }
    unsigned startupPcmGoal() const {
        if (directAudio) return std::max(audioOutput.initialReserve(), audioOutput.effectiveTargetFrames(audioTargetMs * 48));
        const auto goal = smallPcmGoal();
        const auto floor = goal ? goal : prefill(STREAM_PLAYBACK_LOW_LATENCY, media.audio_codec == STREAM_MEDIA_LC3PLUS_STEREO) * 48;
        return stream_mix_reserve::pcmFrames(audioTargetMs, floor, 0);
    }
    unsigned mixedPcmDemand() const {
        const auto floor = smallPcmGoal();
        if (liveWarmup) return startupPcmGoal();
        // Пока выводим локальную тишину, очередь устройства не содержит будущих кадров трансляции.
        return stream_mix_reserve::pcmFrames(audioTargetMs, floor, mixRefilling ? 0 : std::max(deviceLead, mixDeviceLead));
    }
    unsigned mixedPrepareLimit() const {
        return std::max(mixPreparation.held, stream_mix_reserve::prepareLimit(mixedPcmDemand()));
    }
    int64_t displayWaitMax = 0; // Максимум RGB ready → передача виджету за отчётный период.
    stream_playback_audio* sound = nullptr;
    stream_playback_clock adaptation{};
    stream_playback_state timing{};
    StreamVideoClock videoTime, beforeHold;
    StreamVideoLag videoLag;
    stream_reserve audioReserve{}, videoReserve{}; // Владельцем истории является worker, выбор читается под lock.
    int64_t deliveryUs = 0, previousDeliveryUs = 0; // Оценка пути по меткам отправителя, без очереди плеера.
#ifdef STREAM_CATCHUP_TEST
    int64_t reserveTraceAt = 0;
#endif
    struct LagReport {
        int64_t since = 0, shift = 0; // Начало отчёта и суммарный перенос в мкс.
        unsigned ignored = 0, averaged = 0, large = 0;
    } lagReport;
    int64_t heldAt = 0, predictedPts = -1; // Исходная шкала до вынужденной остановки часов.
    bool traceContinuous = false;
    int videoCatchupBand = -1; // Диагностируется переход между режимами, а не каждый PTS.
    int64_t videoPresentAt = -1, lastPaintPts = -1, lastSubmitAt = 0;
    bool videoPrefill = true;
    bool liveWarmup = false; // Готовим декодеры, но Qt, GPU и аудио ещё не играют.
    bool warmupFirstLogged = false;
    int warmupState = 0; // 0 KEY, 1 очередь хопа, 2 декодеры/запас.
    int64_t warmupCutoff = -1;
    uint64_t warmupMediaGeneration = 0;
    StreamLiveStartup liveStartup;
    stream_media_format warmupFormat{};
    DecoderStatus warmupDecoder;
    // Под lock. Не смешиваем интервалы с разным числом полос или с разными декодерами.
    void resetDecodeWindow(const char* reason) {
        auto& d = liveStartup.decode;
        if (d.since >= 0) DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO,
            "desktop startup decoder reset id=%llu reason=%s frames=%u slow_windows=%u",
            (unsigned long long)id, reason, d.frames, d.slowWindows);
        d = {};
    }
    void warmupFrame(const stream_media_format& format, DecoderStatus decoder, int64_t workUs) {
        if (!liveWarmup || shown) return;
        if (format.revision != warmupFormat.revision || decoder != warmupDecoder) resetDecodeWindow("decoder_changed");
        warmupFormat = format; warmupDecoder = decoder;
        liveStartup.decode.frame(workUs);
    }
    // Проверяем только продвижение полного кадра к фактической границе старта (включая запас зрителя).
    void measureStartupDecoder() {
        const auto& v = videoSlots[videos.back()];
        if (liveStartup.decode.observe(v.readyAt, v.pts, warmupCutoff, startupSample)) reportStartupDecoder(false);
    }
    void reportStartupDecoder(bool stop) const {
        const auto& sample = startupSample;
        const auto windows = liveStartup.decode.slowWindows;
        const auto level = stop ? DEBUG_LEVEL_ERROR : DEBUG_LEVEL_DEBUG;
        if (debug_should_output(level, DEBUG_CATEGORY_VIDEO)) {
            debug_output(level, DEBUG_CATEGORY_VIDEO, __func__, __FILE__, __LINE__,
                "desktop startup decoder id=%llu state=%s slow_windows=%u codec=%s size=%ux%u input_fps=%.2f decoded_fps=%.2f "
                "work_us=%lld interval_us=%lld busy_pct=%.1f lag_us=%lld->%lld visible=%u/%u gpu=%u cpu=%u",
                (unsigned long long)id, stop ? "stopped" : windows ? "behind" : "monitoring", windows,
                startupCodec(),
                warmupFormat.width, warmupFormat.height, 1e6 * sample.count / sample.ptsAdvance, 1e6 * sample.count / sample.elapsed,
                (long long)sample.busy, (long long)sample.elapsed, 100.0 * sample.busy / sample.elapsed,
                (long long)sample.lagBefore, (long long)sample.lag, warmupDecoder.visible, warmupDecoder.total,
                warmupDecoder.visible - warmupDecoder.cpu, warmupDecoder.cpu);
        }
    }
    StreamStartupDecode::Sample startupSample{}; // Последний отчёт для ERROR, даже когда debug выключен.
    const char* startupCodec() const {
        switch (warmupFormat.video_codec) {
            case STREAM_MEDIA_H264: return "H264";
            case STREAM_MEDIA_H265: return "HEVC";
            case STREAM_MEDIA_VP9: return "VP9";
            case STREAM_MEDIA_AV1: return "AV1";
            case STREAM_MEDIA_H266: return "H266";
            default: return "unknown";
        }
    }
    StreamStartupLoad startupLoad() const {
        const auto& d = liveStartup.decode;
        if (!running || complete || shown || !liveWarmup || videoSeeking || media.finished || !d.slowWindows
            || nowUs() - d.since > 1500000) return {};
        return StreamStartupLoad::from(warmupFormat, d.slowWindows);
    }
    stream_media_status media{};
    int64_t position = -1, presentAt = -1, clockAt = 0, ready = -1, audioDacAt = 0, deviceLead = 0, lastShownPts = -1;
    int64_t decoderLead = 0, framePeriod = 33333, lastInputPts = -1, lastDecodedPts = -1;
    uint64_t audioFrameStart = 0, audioPlayLimit = UINT64_MAX, shown = 0, discarded = 0, underruns = 0, endFrames = UINT64_MAX;
    bool started = false, presenting = false, videoReady = false, ended = false, videoEnded = false;
    bool activeAudio = false, pushAudio = false, audioEnded = false, resync = false, audioUnderrunning = false;
    bool audioResync = false, audioSeeking = false, videoSeeking = false, audioFailed = false;
    int64_t audioPresentAt = -1, videoResyncAfter = -2; // -2 — нет запроса, -1 — любой пригодный KEY.
    int64_t audioFedAt = 0, audioFedPts = -1, workerAt = 0, guiAt = 0, guiGapMax = 0, audioCallbackAt = 0;
    std::mutex videoMeterSetup; // Сериализует получение ссылки из reader и видимость из GUI.
    std::atomic<stream_video_output_meter*> videoOutputMeter{nullptr}; // Ссылка Playback живёт до join всех потоков.
    bool videoObserved = false;
    void observeVideo(bool active) {
        {
            std::lock_guard guard(videoMeterSetup);
            if (videoObserved == active) return;
            videoObserved = active;
            stream_video_output_meter_active(videoOutputMeter.load(std::memory_order_relaxed), active);
        }
        DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "desktop video statistics observation id=%llu active=%d", (unsigned long long)id, active);
    }
    void attachVideoOutputMeter(stream_video_output_meter* meter) {
        std::lock_guard guard(videoMeterSetup);
        if (videoOutputMeter.load(std::memory_order_relaxed)) { stream_video_output_meter_release(meter); return; }
        stream_video_output_meter_active(meter, videoObserved);
        videoOutputMeter.store(meter, std::memory_order_release);
    }
    void reportVideoOutput(int64_t pts, uint64_t when) {
        stream_video_output_meter_frame(videoOutputMeter.load(std::memory_order_acquire), when, pts);
    }
    ~Playback() {
        stream_video_output_meter_release(videoOutputMeter.load(std::memory_order_relaxed));
        stream_playback_audio_destroy(sound);
    }

    // Отдельный lock: уведомление из ядра не ждёт codec/PCM lock и не вызывает bridge.
    bool notify(bool data = false, bool tryOnly = false) {
        {
            std::unique_lock<std::mutex> guard(wakeLock, std::defer_lock);
            if (!tryOnly) guard.lock();
            else if (!guard.try_lock()) return false;
            wakeVersion++; if (data) dataSignals++;
        }
        wake.notify_all();
        return true;
    }

    int freeVideoSlot() const {
        if (videos.size() >= 2) return -1;
        for (int slot = 0; slot < (int)videoSlots.size(); ++slot)
            if (slot != displayed && slot != replacing && slot != converting && std::find(videos.begin(), videos.end(), slot) == videos.end())
                return slot;
        return -1;
    }

    bool canRecycleVideo(int64_t now) const {
        // Если вывод пропустил оба дедлайна, оставляем новейший готовый кадр.
        if (videos.size() != 2) return false;
        if (lowLatency()) return !videoTime.waiting() && videoSlots[videos.back()].pts <= videoTime.position(now);
        return nativeOutput() && videoSlots[videos.back()].pts <= readClock(now);
    }

    int takeVideoSlot(int64_t now) {
        int slot = freeVideoSlot();
        if (slot < 0 && canRecycleVideo(now)) {
            slot = videos.front(); videos.pop_front(); ++discarded;
            graphMarks.add(StreamFrameGraph::DecoderSkipped, videoSlots[slot].pts, videoSlots[slot].generation);
            DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "desktop video recycle overdue id=%llu pts=%lld latest_rgb=%lld clock=%lld",
                (unsigned long long)id, (long long)videoSlots[slot].pts, (long long)videoSlots[videos.front()].pts,
                (long long)(lowLatency() ? videoTime.position(now) : readClock(now)));
        }
        return slot;
    }

    // Под lock после подачи на GPU или в Qt. Сравниваем интервалы по часам зрителя и по PTS источника.
    void recordSubmission(int64_t now, int64_t pts, unsigned rotation, StreamFrameGraph::FrameTag tag, DecoderStatus decoder) {
        if (lastShownPts >= 0 && rotation != shownRotation) {
            DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "desktop video rotation id=%llu revision=%u frame=%llu pts=%lld angle=%u->%u stripes=%u key=%d "
                "submit_step_us=%lld pts_step_us=%lld video_tempo=%d audio_tempo=%d audio_pts=%lld",
                (unsigned long long)id, videoRevision, (unsigned long long)tag.id, (long long)pts, shownRotation, rotation, decoder.total,
                int(tag.kind), (long long)(now - lastSubmitAt), (long long)(pts - lastShownPts),
                lowLatency() ? videoTime.tempo(now) : adaptation.tempo_milli, stream_playback_audio_tempo(sound),
                (long long)(sound ? audioPosition(now) : -1));
        }
        lastShownPts = pts; lastSubmitAt = now; shownRotation = rotation; shownDecoder = decoder;
    }

    int64_t videoTarget() const { return int64_t(extraReserveMs) * 1000; }
    // Обычная периодичность кадров и уже оплаченный запас не считаются разрывами.
    // Наблюдаем индекс до декодирования. Сам догон и подмена PCM не сдвигают эту границу.
    void updateLiveReserve(int64_t now) {
        if (!started || liveWarmup || !media.initialized || media.finished) {
            audioReserve = {}; videoReserve = {};
            return;
        }
        const int64_t videoCover = framePeriod + std::max(videoTarget(), StreamVideoLag::limit);
        stream_reserve_observe(&videoReserve, now, videoSeeking || videoInputEnded ? -1 : media.video_us,
                               videoCover, deliveryUs + framePeriod + videoTarget(), 0, id, "video");
        if (sound && activeAudio && !audioSeeking && !audioEnded && media.audio_enabled) {
            const int64_t lead = directAudio ? deviceLead : std::max<int64_t>({0, deviceLead, mixDeviceLead});
            const int64_t target = directAudio ? int64_t(startupPcmGoal()) * 1000 / 48
                : std::max(int64_t(audioTargetMs) * 1000, lead + int64_t(pcmGoal) * 1000 / 48);
            const int64_t quantum = directAudio ? 0 : int64_t(mixQuantum) * 1000 / 48;
            const auto cover = std::max<int64_t>(stream_media_audio_duration_us(media.audio_codec), target - lead - quantum);
            stream_reserve_observe(&audioReserve, now, media.audio_us, cover, deliveryUs + target, 0, id, "audio");
        } else audioReserve = {};
#ifdef STREAM_CATCHUP_TEST
        if (catchup_test::enabled.load(std::memory_order_relaxed) && now - reserveTraceAt >= 50000) {
            reserveTraceAt = now;
            catchup_test::reserves.put({now, deliveryUs, audioReserve.target_us, videoReserve.target_us,
                                        audioReserve.history, videoReserve.history});
        }
#endif
    }

    void reportVideoCatchup(int64_t now) {
        if (!debug_should_output(DEBUG_LEVEL_DEBUG, DEBUG_CATEGORY_VIDEO)) return;
        const auto level = videoTime.reserve(now), age = videoTime.floorAge(now), excess = level - videoTarget() - videoReserve.target_us;
        const auto tempo = videoTime.tempo(now);
        const int band = videoTime.waiting() ? 0 : excess <= 0 ? 1 : tempo == StreamVideoClock::normal ? 2 :
            tempo == StreamVideoClock::maximum ? 5 : excess <= stream_catchup::small_us ? 3 : 4;
        if (band == videoCatchupBand) return;
        videoCatchupBand = band;
        const char* reasons[] = {"waiting", "target", "recent_floor", "small_excess", "ramp", "maximum"};
        DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "desktop video catchup id=%llu generation=%llu excess_us=%lld floor_age_us=%lld "
                    "requested_tempo=%d applied_tempo=%d reason=%s", (unsigned long long)id, (unsigned long long)videoGeneration,
                    (long long)excess, (long long)age, stream_catchup::tempo(excess), tempo, reasons[band]);
    }
    bool waitingForVideoReserve(int64_t nextPts) const {
        return videoPrefill && !media.finished && !videoInputEnded && media.video_us - nextPts < videoTarget();
    }

    int64_t videoSubmitDelay(int64_t now, int64_t nextPts) const {
        if (lastShownPts < 0 || nextPts <= lastShownPts) return 0;
        // Пропуск уже просроченного кадра не замедляет часы: интервал ограничивает частоту показа, а не величину пропущенного PTS.
        return StreamVideoClock::submitDelay(now, lastSubmitAt, std::min(nextPts - lastShownPts, framePeriod));
    }

#ifdef STREAM_CATCHUP_TEST
    void traceClock(int64_t now, int kind, const StreamVideoTrace* frame = nullptr, int64_t offset = 0, int64_t shift = 0) {
        if (!catchup_test::enabled.load(std::memory_order_relaxed)) return;
        catchup_test::video.put({now, frame ? frame->pts : lastShownPts, media.video_us, videoTime.position(now),
            videoTime.reserve(now), videoTarget() + videoReserve.target_us, videoTime.floorAge(now), offset, shift, frame ? frame->frame : 0,
            unsigned(videos.size()), videoTime.tempo(now), videoTime.waiting(), media.video_us <= lastShownPts, kind});
    }
#endif

    void holdVideo(int64_t now, int64_t pts, bool prefill) {
        beforeHold = videoTime; heldAt = now; predictedPts = pts;
        if (prefill) { traceContinuous = false; videoLag = {}; }
        videoTime.hold(now, pts); videoPrefill = prefill;
#ifdef STREAM_CATCHUP_TEST
        traceClock(now, 2);
#endif
        const char* reason = prefill ? "target" : media.video_us <= lastShownPts ? "indexed_input" : "decoder";
        DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO,
            "desktop video wait id=%llu generation=%llu reason=%s pts=%lld edge=%lld target_us=%lld input=%zu busy=%d",
            (unsigned long long)id, (unsigned long long)videoGeneration, reason, (long long)pts, (long long)media.video_us,
            (long long)videoTarget(), videoInput.size(), videoBusy);
    }

    // Под lock, до замены якоря. Проверяем настоящий PTS даже при раннем прогнозе по предыдущему шагу.
    void planVideo(Video& frame, int64_t now, int64_t lead = 0) const {
        auto& f = frame.trace;
        f.generation = frame.generation; f.revision = frame.revision; f.frame = frame.tag.id;
        f.pts = frame.pts; f.ready = frame.readyAt; f.selected = now;
        f.previousPts = traceContinuous ? lastPaintPts : -1;
        f.queued = unsigned(videos.size()); f.reserve = videoTime.reserve(now); f.target = videoTarget();
        const bool held = videoTime.waiting() && !videoPrefill;
        const auto& clock = held ? beforeHold : videoTime;
        f.tempo = clock.tempo(held ? heldAt : now);
        if (held) { f.hold = heldAt; f.predicted = predictedPts; }
        if (lastShownPts >= 0 && frame.pts > lastShownPts) f.minimum = lastSubmitAt + videoSubmitDelay(lastSubmitAt, frame.pts);
        if (!clock.waiting()) {
            f.deadline = now + clock.deadlineOffset(now, frame.pts);
            // Опережение возможно только в свободной части интервала. Догон на пределе 1.6× её исчерпывает.
            f.lead = std::clamp<int64_t>(f.deadline - std::max(f.ready, f.minimum), 0, lead);
            f.deadline -= f.lead;
        }
    }

    // Под lock, один раз после выбора Qt или успешного Present. Срок PTS не включает опережение композитора.
    void acceptVideo(const StreamVideoTrace& f, int64_t now) {
        const bool waiting = videoTime.waiting();
        if (!StreamVideoLag::enabled(videoTarget()) || videoPrefill || !f.deadline || f.target != videoTarget()) {
            videoLag = {};
            if (waiting) videoTime.start(now, f.pts);
#ifdef STREAM_CATCHUP_TEST
            traceClock(now, 1, &f);
#endif
        } else {
            const auto deadline = f.deadline + f.lead;
            const auto offset = f.ready - deadline;
            const auto shift = videoLag.update(f.frame, offset);
            videoTime.accept(now, waiting ? beforeHold : videoTime, f.pts, deadline, shift);
#ifdef STREAM_CATCHUP_TEST
            traceClock(now, 1, &f, offset, shift);
#endif
            const auto large = offset > StreamVideoLag::limit;
            const auto sample = [&](unsigned i) { return (long long)(videoLag.samples[i] + (large ? 0 : shift)); };
            DEBUG_TRACE(DEBUG_CATEGORY_VIDEO,
                "desktop video lag id=%llu frame=%llu pts=%lld target_us=%lld deadline_us=%lld ready_us=%lld offset_us=%lld "
                "count=%u window_us=[%lld,%lld,%lld,%lld] mean_us=%lld shift_us=%lld reason=%s",
                (unsigned long long)id, (unsigned long long)f.frame, (long long)f.pts, (long long)f.target,
                (long long)deadline, (long long)f.ready, (long long)offset, videoLag.count,
                sample(0), sample(1), sample(2), sample(3),
                (long long)(videoLag.count == 4 ? videoLag.mean() + shift : 0), (long long)shift,
                large ? "large" : shift ? "average" : videoLag.count < 4 ? "collect" : "keep");
            auto& report = lagReport;
            if (!report.since) report.since = now;
            if (large) ++report.large;
            else if (shift) ++report.averaged;
            else if (offset > 0) ++report.ignored;
            report.shift += shift;
            if (now - report.since >= 1000000) {
                DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "desktop video lag summary id=%llu ignored=%u averaged=%u large=%u shift_us=%lld",
                    (unsigned long long)id, report.ignored, report.averaged, report.large, (long long)report.shift);
                report = {now};
            }
        }
        videoPrefill = false;
        if (waiting) DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "desktop video resume id=%llu generation=%llu pts=%lld reserve_us=%lld target_us=%lld tempo=%d",
            (unsigned long long)id, (unsigned long long)videoGeneration, (long long)f.pts,
            (long long)videoTime.reserve(now), (long long)videoTarget(), videoTime.tempo(now));
    }

    // Оба метода вызываются под lock. Доступ GUI к PCM ограничен атомарной статистикой и этим снимком.
    void publishMixed() {
        if (!commonLive || !mixSession || mixRoute != audioRouteGeneration) return;
        mixed.publish({sound, mixSession, mixDevice, mixRoute, media.audio_us, audioFedPts, audioTargetMs, pcmGoal,
                       started && !liveWarmup && !resync && !audioResync && !audioSeeking && audioAvailable,
                       initialMixRefill, audioEnded, bool(media.finished), audioReserve.target_us});
    }

    void readMixed() {
        StreamMixedAudio::Status s;
        if (!commonLive || !mixed.read(s) || s.route != audioRouteGeneration) return;
        const auto output = s.device.output;
        const bool restored = !audioAvailable.exchange(true);
        if (audioGeneration != s.device.generation || mixOutput != output || restored) {
            if (sound && started) audioResync = true;
            mixQuantum = mixSafetyFrames = 0;
        }
        audioGeneration = s.device.generation; mixOutput = output;
        mixQuantum = std::max(mixQuantum, s.device.quantum);
        deviceLead = s.lead; mixDeviceLead = s.device.queueUs;
        if (!mixSession || s.session != mixSession || s.device.generation != mixDevice) return;
        if (s.resync && !mixStatus.resync) {
            DEBUG_WARN(DEBUG_CATEGORY_STREAM, "desktop mixed audio resync id=%llu session=%llu device=%llu played_pts=%lld",
                       (unsigned long long)id, (unsigned long long)mixSession, (unsigned long long)mixDevice, (long long)s.pts);
            audioResync = true;
        }
        if (s.dropped != mixStatus.dropped || s.missed != mixStatus.missed) {
            DEBUG_WARN(DEBUG_CATEGORY_STREAM, "desktop mixed output discontinuity id=%llu session=%llu device=%llu dac_us=%lld "
                       "missed_frames=%llu dropped_frames=%u total=%u",
                       (unsigned long long)id, (unsigned long long)mixSession, (unsigned long long)mixDevice,
                       (long long)s.dacAt, (unsigned long long)(s.missed - mixStatus.missed), s.dropped - mixStatus.dropped, s.dropped);
        }
        fill = s.gap.fill;
        audioGap.missingFrames += s.gap.missing - mixStatus.gap.missing;
        if (s.gap.count != mixStatus.gap.count) {
            const auto& g = s.gap;
            const auto delta = g.count - mixStatus.gap.count;
            underruns += delta; audioGap.count += delta; audioGap.episodes += delta;
            audioGap.session = s.session; audioGap.device = s.device.generation;
            audioGap.at = g.at; audioGap.requested = g.request; audioGap.received = g.media;
            audioGap.edge = g.edge; audioGap.played = g.pts; audioGap.target = g.targetUs; audioGap.pcmGoal = g.demand;
            audioGap.reserve = g.edge - g.pts; audioGap.videoQueue = videos.size();
            audioGap.feedAge = audioFedAt ? std::max<int64_t>(0, g.at - audioFedAt) : -1;
            audioGap.workerAge = workerAt ? std::max<int64_t>(0, g.at - workerAt) : -1; audioGap.audioPts = audioFedPts;
            audioGap.pcmBefore = g.before; audioGap.pcmAfter = g.after; audioGap.tempo = stream_playback_audio_tempo(sound);
            audioGap.deviceLead = s.lead; audioGap.callbackGap = g.callbackUs;
            audioGap.minimum = g.minimumFrames * 1000 / 48; audioGap.guard = int64_t(g.protectedFrames) * 1000 / 48;
        }
        mixStatus = s; mixRefilling = s.refill; mixSafetyFrames = s.safety;
        audioDacAt = s.dacAt; endFrames = s.end;
    }

    uint64_t played(int64_t now) const {
        if (mixSession) return mixStatus.played;
        if (!sound || !audioDacAt) return 0;
        long double frames = (long double)audioFrameStart + (long double)(now - audioDacAt) * 48000 / 1000000;
        uint64_t count = frames <= 0 ? 0 : (uint64_t)frames;
        return std::min({count, audioPlayLimit, stream_playback_audio_written(sound)});
    }
    bool clockFollowsAudio(int64_t now) const {
        return activeAudio && sound && audioAvailable && !(audioEnded && endFrames != UINT64_MAX && played(now) >= endFrames);
    }

    int64_t audioPosition(int64_t now) const {
        // Карта прямого выхода продвигается только по подтверждённым кадрам, без экстраполяции поверх снимка устройства.
        if (mixSession) return std::max(position, mixStatus.pts);
        return std::max(position, pushAudio ? directPlayedPts : stream_playback_audio_position(sound, played(now)));
    }

    int64_t readClock(int64_t now) const {
        if (!started) return 0;
        if (!presenting) return position;
        if (clockFollowsAudio(now))
            return audioPosition(now);
        if (adaptation.prefilling) return position;
        const int64_t proposed = position + (now - clockAt) * adaptation.tempo_milli / 1000;
        return std::max(position, std::min(ready, proposed));
    }

    int64_t clock(int64_t now) {
        if (started && presenting && adaptation.prefilling && !clockFollowsAudio(now)) {
            stream_playback_clock_can_present(&adaptation, ready - position, framePeriod, ended || media.finished); clockAt = now;
            return position;
        }
        return readClock(now);
    }

    StreamFrameGraphBuffers graphBuffers() {
        std::unique_lock guard(lock, std::try_to_lock);
        if (!guard.owns_lock()) return {};
        const bool low = lowLatency();
        const auto now = nowUs();
        StreamFrameGraphBuffers out;
        out.generation = videoGeneration; out.mode = low; out.readyFrames = int(videos.size());
        out.output = outputStage();
        if (started && media.video_us >= 0) {
            const auto head = low ? videoTime.position(now) : readClock(now);
            if (head >= 0) out.videoUs = std::max<int64_t>(0, media.video_us - head);
            const auto decoded = lastDecodedPts >= 0 ? lastDecodedPts : media.start_us;
            if (decoded >= 0) out.decodeBacklogUs = std::max<int64_t>(0, media.video_us - decoded);
            if (lastPaintPts >= 0) out.paintBacklogUs = std::max<int64_t>(0, media.video_us - lastPaintPts);
            if (low) out.videoTargetUs = videoTarget();
        }
        if (activeAudio && sound) out.pcmUs = int64_t(stream_playback_audio_buffered(sound)) * 1000 / StreamAudioOutput::framesPerMs;
        if (activeAudio && sound && audioAvailable && audioDacAt) out.deviceUs = deviceLead;
        return out;
    }
};

StreamPlayerWindow::StreamPlayerWindow(const QString& group, const QByteArray& source, uint64_t epoch, const QString& name, QWidget* parent, bool embedded)
    : QWidget(parent, embedded ? Qt::WindowFlags() : Qt::Window | Qt::FramelessWindowHint),
      m_playback(std::make_unique<Playback>()), m_embedded(embedded) {
    m_playback->group = group; m_playback->source = source; m_playback->epoch = epoch;
    if (m_playback->lowLatency()) m_playback->extraReserveMs = streamPlaybackExtraMs;
    DEBUG_INFO(DEBUG_CATEGORY_STREAM, "desktop viewer requested id=%llu source=%s epoch=%llx",
        (unsigned long long)m_playback->id, source.toHex().constData(), (unsigned long long)epoch);
    resize(embedded ? QSize(800, 500) : QSize(960, 540));
    setObjectName(QStringLiteral("streamPlayer_%1").arg(QString::fromLatin1(source.toHex())));
    auto* layout = new QVBoxLayout(this);
    if (embedded) {
        m_render = new VideoRenderWidget(this, true); layout->addWidget(m_render, 1);
    } else {
        layout->setContentsMargins(14, 12, 14, 14); layout->setSpacing(10);
        m_videoFrame = new StreamWindowStyle::Card(this, QPalette::Window);
        m_videoFrame->setObjectName(QStringLiteral("streamViewFrame"));
        auto* videoLayout = new QVBoxLayout(m_videoFrame);
        const int inset = StreamWindowStyle::Inset;
        videoLayout->setContentsMargins(inset, inset, inset, inset);
        m_render = new VideoRenderWidget(m_videoFrame, true); videoLayout->addWidget(m_render);
        layout->addWidget(m_videoFrame, 1);
    }
    m_controlsPanel = new StreamWindowStyle::Card(this);
    m_controlsPanel->setObjectName(QStringLiteral("streamPlayerControlsArea"));
    auto* panelLayout = new QVBoxLayout(m_controlsPanel);
    panelLayout->setContentsMargins(0, 0, 0, 0);
    panelLayout->setSpacing(embedded ? 2 : layout->spacing());
    m_statisticsOverlay = new QScrollArea(m_render); m_statisticsOverlay->setObjectName(QStringLiteral("streamStatisticsOverlay"));
    m_statisticsOverlay->viewport()->setAutoFillBackground(false);
    m_statisticsText = new QLabel; m_statisticsText->setObjectName(QStringLiteral("streamStatisticsText"));
    m_statisticsText->setTextFormat(Qt::RichText); m_statisticsText->setMargin(5);
    m_statisticsOverlay->setWidget(m_statisticsText); m_statisticsOverlay->hide();
    const auto warning = [&](const QString& name) {
        auto* label = new QLabel(m_controlsPanel); label->setObjectName(name);
        label->setTextFormat(Qt::PlainText); label->setWordWrap(true); label->setStyleSheet(QStringLiteral("color: #b7791f"));
        panelLayout->addWidget(label); label->hide();
        return label;
    };
    m_deliveryWarning = warning(QStringLiteral("streamDeliveryWarning"));
    m_decoderWarning = warning(QStringLiteral("streamDecoderWarning"));
    auto* bar = new QWidget(m_controlsPanel); bar->setObjectName(QStringLiteral("streamPlayerControls"));
    auto* controls = new QHBoxLayout(bar); controls->setContentsMargins(0, 0, 0, 0); controls->setSpacing(8);
    auto* identity = new QWidget(bar); auto* captions = new QVBoxLayout(identity);
    captions->setContentsMargins(0, 0, 0, 0); captions->setSpacing(0);
    m_title = new QLabel(identity); m_title->setObjectName(QStringLiteral("streamSourceName")); captions->addWidget(m_title);
    m_title->setTextFormat(Qt::PlainText); setSourceName(name);
    m_status = new QLabel(text("Connecting…"), identity); m_status->setObjectName(QStringLiteral("streamPlaybackStatus"));
    captions->addWidget(m_status); controls->addWidget(identity, 1);
    m_title->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    m_status->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    identity->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    m_decoderMode = new QLabel(bar);
    m_decoderMode->setObjectName(QStringLiteral("streamDecoderMode"));
    m_decoderMode->setAlignment(Qt::AlignCenter);
    m_decoderMode->hide();
    controls->addWidget(m_decoderMode);
    m_telemetry = new QLabel(bar); m_telemetry->setObjectName(QStringLiteral("streamTelemetry"));
    m_telemetry->setTextFormat(Qt::RichText); m_telemetry->setAlignment(Qt::AlignLeft | Qt::AlignVCenter);
    auto* telemetry = new StreamTelemetryRow(m_telemetry, m_playback->id, bar);
    m_audioDelayGraph = telemetry->graph(); controls->addWidget(telemetry, 3);
    m_extraReserve = streamPlaybackReserveBox(bar);
#if defined(__linux__) || defined(_WIN32)
    m_audioExtraReserve = streamPlaybackReserveBox(bar, true);
#endif
    m_playbackSwitch = streamPlaybackSwitch(bar, m_extraReserve, m_audioExtraReserve); controls->addWidget(m_playbackSwitch, 0, Qt::AlignVCenter);
    controls->addWidget(m_extraReserve, 0, Qt::AlignVCenter);
    if (m_audioExtraReserve) controls->addWidget(m_audioExtraReserve, 0, Qt::AlignVCenter);
    m_mirror = new QCheckBox(text("Mirror"), bar); m_mirror->setObjectName(QStringLiteral("streamPlaybackMirror"));
    m_mirror->setToolTip(text("Mirror video in this window only"));
    controls->addWidget(m_mirror, 0, Qt::AlignVCenter);
    connect(m_mirror, &QCheckBox::toggled, m_render, &VideoRenderWidget::setMirrored);
    auto* volumeBox = new QWidget(bar);
    auto* volumeLayout = new QVBoxLayout(volumeBox); volumeLayout->setContentsMargins(0, 0, 0, 0); volumeLayout->setSpacing(0);
    m_volumeCaption = new QLabel(text("Volume"), volumeBox); m_volumeCaption->setObjectName(QStringLiteral("streamVolumeLabel"));
    m_volumeCaption->setForegroundRole(QPalette::PlaceholderText);
    auto* volume = new StreamVolumeSlider(volumeBox); volume->setObjectName(QStringLiteral("streamVolume"));
    volume->setAccessibleName(text("Stream volume")); volume->setToolTip(QStringLiteral("0 dB"));
    volumeLayout->addWidget(m_volumeCaption); volumeLayout->addWidget(volume); controls->addWidget(volumeBox, 0, Qt::AlignVCenter);
    m_statisticsToggle = streamViewButton(bar, text("Show statistics"), QStyle::SP_FileDialogDetailedView);
    m_statisticsToggle->setObjectName(QStringLiteral("streamStatisticsToggle")); m_statisticsToggle->setCheckable(true);
    controls->addWidget(m_statisticsToggle);
    connect(m_statisticsToggle, &QPushButton::toggled, this, [this](bool shown) {
        const auto label = text(shown ? "Hide statistics" : "Show statistics");
        m_statisticsToggle->setToolTip(label); m_statisticsToggle->setAccessibleName(label);
        updateStatistics();
        DEBUG_DEBUG(DEBUG_CATEGORY_STREAM, "desktop viewer statistics id=%llu enabled=%d",
                    (unsigned long long)m_playback->id, shown);
    });
    auto* graphs = streamViewButton(bar, text("Receiver graphs"), QStyle::SP_ComputerIcon, QStringLiteral("utilities-system-monitor"));
    graphs->setObjectName(QStringLiteral("streamFrameGraphsButton"));
    controls->addWidget(graphs);
    connect(graphs, &QPushButton::clicked, this, &StreamPlayerWindow::showFrameGraphs);
    m_render->installEventFilter(this);
    m_fullscreen = streamViewButton(bar, text("Fullscreen"), QStyle::SP_TitleBarMaxButton, QStringLiteral("view-fullscreen"));
    m_fullscreen->setObjectName(QStringLiteral("streamFullscreen"));
    controls->addWidget(m_fullscreen);
    m_close = embedded ? streamViewButton(bar, text("All active streams"), QStyle::SP_ArrowBack)
                       : streamViewButton(bar, text("Close player"), QStyle::SP_TitleBarCloseButton);
    m_close->setObjectName(QStringLiteral("streamClose")); controls->addWidget(m_close);
    panelLayout->addWidget(bar);
    layout->addWidget(m_controlsPanel);
    if (embedded) {
        setWindowControlsVisible(false); layout->setContentsMargins(3, 3, 3, 3); layout->setSpacing(2); setMinimumSize(0, 0);
    } else new FramelessWindowChrome(*this, {m_controlsPanel, bar, identity});
    m_windowedMargins = layout->contentsMargins();
    updateWindowStyle();
    for (auto* overlay : std::array<QWidget*, 2>{m_controlsPanel, m_statisticsOverlay}) {
        overlay->setMouseTracking(true); overlay->installEventFilter(this);
        for (auto* child : overlay->findChildren<QWidget*>()) {
            child->setMouseTracking(true); child->installEventFilter(this);
        }
    }
    m_controlsIdle.setParent(this); m_controlsIdle.setObjectName(QStringLiteral("streamFullscreenIdle"));
    m_controlsIdle.setSingleShot(true); m_controlsIdle.setInterval(2500);
    connect(&m_controlsIdle, &QTimer::timeout, this, &StreamPlayerWindow::hideIdleFullscreenControls);
    m_controlsSlide.setStartValue(0.0); m_controlsSlide.setEndValue(1.0); m_controlsSlide.setDuration(180);
    m_controlsSlide.setEasingCurve(QEasingCurve::InOutCubic);
    connect(&m_controlsSlide, &QVariantAnimation::valueChanged, this, [this] { if (m_fullscreenVideo) resizeFullscreenControls(); });
    connect(&m_controlsSlide, &QVariantAnimation::finished, this, [this] {
        if (!m_fullscreenVideo || m_controlsShown) return;
        m_controlsPanel->hide();
        if (!QApplication::mouseButtons()) m_render->setIdleCursorHidden(true);
        DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "desktop fullscreen controls hidden id=%llu", (unsigned long long)m_playback->id);
    });
    connect(volume, &QSlider::valueChanged, this, [this, volume](int value) {
        const float decibels = (value - 100) * 0.6f;
        const float gain = value ? std::pow(10.0f, decibels / 20.0f) : 0.0f;
        m_playback->volume = gain;
        volume->setToolTip(value ? QStringLiteral("%1 dB").arg(decibels, 0, 'f', 1) : QStringLiteral("−∞ dB"));
        DEBUG_DEBUG(DEBUG_CATEGORY_STREAM, "desktop viewer volume id=%llu position=%d gain=%.6f",
            (unsigned long long)m_playback->id, value, gain);
    });
    connect(m_fullscreen, &QPushButton::clicked, this, [this, embedded] {
        if (embedded) emit fullscreenRequested(); else if (isFullScreen()) showNormal(); else showFullScreen();
    });
    connect(m_close, &QPushButton::clicked, this, [this, embedded] { if (embedded) emit closeRequested(); else close(); });
    connect(this, &StreamPlayerWindow::statusChanged, this, &StreamPlayerWindow::showStatus, Qt::QueuedConnection);
    connect(m_render, &VideoRenderWidget::framePainted, this, [this] {
        auto& p = *m_playback;
        int64_t paintedPts = -1;
        if (p.pendingVideoPaint >= 0) {
            std::lock_guard guard(p.lock);
            if (p.pendingVideoPaintGeneration == p.videoGeneration) paintedPts = p.lastPaintPts = p.pendingVideoPaint;
            p.pendingVideoPaint = -1;
        }
        const auto paint = std::exchange(p.graphPaint, {});
        p.graphMarks.add(StreamFrameGraph::Painted, paint.pts, paint.generation, paint.tag);
        const uint64_t now = stream_latency_now();
        if (paintedPts >= 0) {
            p.reportVideoOutput(paintedPts, now);
            if (p.paintTrace.pts == paintedPts) {
                p.paintTrace.end = now;
                p.latency.video(StreamLatencyReport::Renderer, p.paintTrace);
            }
        }
        p.paintTrace = {};
        auto sample = std::exchange(p.pendingPaint, {});
        if (sample.source.present && p.lowLatency()) { sample.output = now; p.latency.sample(StreamLatencyReport::Renderer, sample); }
        uint64_t generation = sample.generation;
        if (generation && p.lowLatency() && p.resumeGeneration.load(std::memory_order_acquire) == generation) {
            const uint64_t started = p.gapStarted.load(std::memory_order_relaxed);
            if (p.resumeGeneration.compare_exchange_strong(generation, 0)) {
                uint64_t duration = started && now >= started ? now - started : 0;
                p.latency.event(StreamLatencyReport::Renderer, {STREAM_LATENCY_STREAM_RECOVERED, now, duration, 0, 0, 0, 0});
            }
        }
    });
    const auto platform = QGuiApplication::platformName();
#ifdef HAVE_STREAM_GPU_OUTPUT
#ifdef _WIN32
    if (platform == QStringLiteral("windows")) startGpuOutput();
#else
    if (QSysInfo::ByteOrder == QSysInfo::LittleEndian && platform == QStringLiteral("xcb")) startGpuOutput();
#endif
    else
#endif
        DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "stream output id=%llu backend=qt platform=%s reason=no native GPU backend",
            (unsigned long long)m_playback->id, qPrintable(platform));
    m_videoDeadline.setSingleShot(true); m_videoDeadline.setTimerType(Qt::PreciseTimer);
    connect(&m_videoDeadline, &QTimer::timeout, this, &StreamPlayerWindow::requestVideoUpdate);
    auto* sound = SoundManager::instance();
    connect(sound, &SoundManager::devicesChanged, this, [this, sound] {
#ifdef __linux__
        if (m_linuxAudioChanging) return;
#endif
        if (m_playback->directAudio && m_directDeviceKey != sound->playbackDevice()) attachAudio();
    });
#ifdef __linux__
    connect(sound, &SoundManager::linuxAudioModeAboutToChange, this, [this](bool, bool outputChanged) {
        if (!outputChanged) return;
        m_linuxAudioChanging = true;
        if (m_playback->directAudio) detachAudio();
    });
    connect(sound, &SoundManager::linuxAudioModeChanged, this, [this] {
        if (!m_linuxAudioChanging) return;
        m_linuxAudioChanging = false;
        const bool direct = usesDedicatedStreamOutput(m_playback->lowLatency());
        if (m_playback->directAudio || direct || m_playback->audioStart != Playback::AudioStart::Ready) attachAudio();
    });
#endif
#ifdef _WIN32
    connect(sound, &SoundManager::waveRtChanged, this, [this] {
        if (m_playback->directAudio != usesDedicatedStreamOutput(m_playback->lowLatency())) attachAudio();
    });
#endif
    // У прямого выхода свой контекст/COM-устройство, он не заимствует контекст SoundManager.
    connect(sound, &SoundManager::contextAboutToReset, this, [this] { if (m_playback->directAudio) detachAudio(true); });
    connect(sound, &SoundManager::contextRestored, this, [this] { if (m_playback->directAudio) attachAudio(); });
    m_playback->latency.start(m_playback->id, m_playback->epoch);
    bool waitForFormat = false;
#ifdef __linux__
    waitForFormat = sound->directAlsa() && streamPlaybackPreference == StreamPlaybackPreference::Automatic;
#endif
    if (waitForFormat) {
        m_playback->audioStart = Playback::AudioStart::WaitingForFormat;
        DEBUG_DEBUG(DEBUG_CATEGORY_STREAM, "desktop viewer delaying audio route until stream format id=%llu", (unsigned long long)m_playback->id);
    } else attachAudio();
    connect(&m_timer, &QTimer::timeout, this, &StreamPlayerWindow::tick); m_timer.start(15);
    m_playback->videoWorker = std::thread(&StreamPlayerWindow::decodeVideo, this);
    m_playback->worker = std::thread(&StreamPlayerWindow::decode, this);
    DEBUG_DEBUG(DEBUG_CATEGORY_STREAM, "desktop viewer bottom bar id=%llu embedded=%d volume_scale=triangle slider_above=1",
        (unsigned long long)m_playback->id, embedded);
}

StreamPlayerWindow::~StreamPlayerWindow() { stop(); }

void StreamPlayerWindow::showStatus(const QString& status) {
    if (m_decoderError) return;
    m_status->setText(status); m_status->show();
}

void StreamPlayerWindow::showDecoderError() {
    if (m_retired || m_decoderError) return;
    m_status->hide(); m_decoderWarning->hide(); m_deliveryWarning->hide();
    m_statisticsToggle->setChecked(false);
    auto* panel = m_decoderError = new QWidget(m_render);
    panel->setObjectName(QStringLiteral("streamDecoderError"));
    panel->setAutoFillBackground(true);
    if (m_render->testAttribute(Qt::WA_NativeWindow)) panel->setAttribute(Qt::WA_NativeWindow);
    auto* layout = new QVBoxLayout(panel);
    layout->setSizeConstraint(QLayout::SetNoConstraint);
    layout->setContentsMargins(5, 5, 5, 5);
    auto* area = new QScrollArea(panel);
    area->setFrameShape(QFrame::NoFrame); area->setWidgetResizable(true);
    area->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    auto* message = new QLabel;
    message->setObjectName(QStringLiteral("streamDecoderErrorText"));
    message->setTextFormat(Qt::PlainText);
    message->setText(text("Unable to start playback") + QStringLiteral("\n\n") +
        text("The video decoder cannot keep up with the live stream. Close other apps that use the GPU or ask the broadcaster to lower the resolution or frame rate."));
    message->setWordWrap(true); message->setAlignment(Qt::AlignCenter);
    area->setWidget(message); layout->addWidget(area, 1);
    auto* retry = new QPushButton(style()->standardIcon(QStyle::SP_MessageBoxCritical), text("Retry"), panel);
    retry->setToolTip(message->text());
    retry->setCursor(Qt::PointingHandCursor);
    retry->setObjectName(QStringLiteral("streamDecoderRetry"));
    layout->addWidget(retry, 0, Qt::AlignHCenter);
    connect(retry, &QPushButton::clicked, this, [this] {
        DEBUG_INFO(DEBUG_CATEGORY_STREAM, "desktop viewer manual retry id=%llu", (unsigned long long)m_playback->id);
        emit retryRequested();
    });
    panel->setGeometry(m_render->rect()); panel->show(); panel->raise();
}

void StreamPlayerWindow::setPlaybackSwitchVisible(bool visible) {
    m_playbackSwitch->setVisible(visible);
    m_extraReserve->setVisible(visible);
    if (m_audioExtraReserve) m_audioExtraReserve->setVisible(visible);
}

stream_speech_activity StreamPlayerWindow::speechActivity(uint64_t now) const {
    std::lock_guard guard(m_playback->lock);
    return stream_playback_audio_speech(m_playback->sound, now);
}

bool StreamPlayerWindow::ultraLowLatencySource() const { return m_playback->ultraLowLatency; }

void StreamPlayerWindow::setSpeakerControls(bool speakerMode, QWidget* host) {
    auto* parent = host ? host : this;
    if (m_controlsPanel->parentWidget() != parent) {
        m_controlsPanel->setParent(parent);
        parent->layout()->addWidget(m_controlsPanel);
    }
    m_controlsPanel->setVisible(!speakerMode || host);
    if (speakerMode) {
        m_mirror->setVisible(host);
        m_fullscreen->hide(); m_close->hide();
        setPlaybackSwitchVisible(false);
    }
}

void StreamPlayerWindow::setWindowControlsVisible(bool visible) {
    m_fullscreen->setVisible(visible); m_close->setVisible(visible);
    m_mirror->setVisible(visible);
    setPlaybackSwitchVisible(visible);
}

void StreamPlayerWindow::updateWindowStyle() {
    const bool decorated = !m_embedded || m_fullscreenVideo;
    m_controlsPanel->setDecorated(decorated);
    m_controlsPanel->layout()->setContentsMargins(decorated ? QMargins(10, 7, 10, 7) : QMargins());
    m_volumeCaption->setVisible(decorated);
    if (decorated) StreamWindowStyle::heading(m_title, font());
    else m_title->setFont(font());
    m_status->setForegroundRole(decorated ? QPalette::PlaceholderText : QPalette::WindowText);
    if (auto* scroll = m_controlsPanel->findChild<QScrollArea*>(QStringLiteral("streamTelemetryScroll"))) {
        scroll->viewport()->setAutoFillBackground(!decorated);
        m_telemetry->setAutoFillBackground(!decorated);
    }

    const QString border = StreamWindowStyle::edge(palette()).name();
    const QString controlsStyle = decorated ? QStringLiteral(
        "QPushButton, QComboBox { background: palette(button); color: palette(button-text); border: 1px solid %1; border-radius: 4px; }"
        "QPushButton:hover, QComboBox:hover { background: palette(light); }"
        "QPushButton:focus, QComboBox:focus { border-color: palette(highlight); }"
        "QPushButton:pressed, QPushButton:checked { background: palette(midlight); }"
        "QComboBox { padding: 3px 4px; min-height: 22px; }"
        "QComboBox:disabled { color: %2; }"
        "QScrollArea#streamTelemetryScroll { background: transparent; border: 0; }")
        .arg(border, palette().color(QPalette::Disabled, QPalette::ButtonText).name()) : QString();
    if (m_controlsPanel->styleSheet() != controlsStyle) m_controlsPanel->setStyleSheet(controlsStyle);

    const QString statisticsStyle = QStringLiteral(
        "QScrollArea#streamStatisticsOverlay { background: palette(button); border: 1px solid %1; border-radius: 6px; }"
        "QLabel#streamStatisticsText { color: palette(window-text); background: transparent; }"
        "QScrollBar { background: palette(base); }"
        "QScrollBar:vertical { width: 9px; }"
        "QScrollBar:horizontal { height: 9px; }"
        "QScrollBar::handle { background: palette(mid); border-radius: 4px; min-height: 18px; min-width: 18px; }"
        "QScrollBar::add-line, QScrollBar::sub-line { width: 0; height: 0; }"
        "QScrollBar::add-page, QScrollBar::sub-page { background: none; }").arg(border);
    if (m_statisticsOverlay->styleSheet() != statisticsStyle) m_statisticsOverlay->setStyleSheet(statisticsStyle);
    m_statisticsToggle->setIcon(CaptureControls::controlIcon(palette(), QStringLiteral("statistics")));
    if (!m_embedded) {
        m_fullscreen->setIcon(CaptureControls::controlIcon(palette(), QStringLiteral("fullscreen")));
        m_close->setIcon(CaptureControls::controlIcon(palette(), QStringLiteral("close")));
    }
    if (m_statisticsToggle->isChecked()) resizeStatistics();
    DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "desktop viewer chrome id=%llu decorated=%d fullscreen=%d window=%s card=%s border=%s",
        (unsigned long long)m_playback->id, decorated, m_fullscreenVideo, qPrintable(palette().window().color().name()),
        qPrintable(palette().button().color().name()), qPrintable(border));
}

void StreamPlayerWindow::setVideoPresentation(bool fullscreen, bool upscaleToFit) {
    if (!m_controlsPanel) return;
    m_render->setUpscaleToFit(upscaleToFit);
    if (m_fullscreenVideo == fullscreen) return;
    m_controlsPanel->hide();
    m_fullscreenVideo = fullscreen;
    resetFullscreenInteraction();
    auto* playerLayout = static_cast<QVBoxLayout*>(layout());
    if (m_videoFrame) {
        const int inset = fullscreen ? 0 : StreamWindowStyle::Inset;
        m_videoFrame->setDecorated(!fullscreen);
        m_videoFrame->layout()->setContentsMargins(inset, inset, inset, inset);
    }
    updateWindowStyle();
    m_controlsPanel->setAutoFillBackground(fullscreen);
    if (fullscreen) {
        playerLayout->removeWidget(m_controlsPanel);
        m_controlsPanel->setParent(m_render);
        if (m_playback->nativeOutput()) {
            m_controlsPanel->setAttribute(Qt::WA_DontCreateNativeAncestors);
            m_controlsPanel->setAttribute(Qt::WA_NativeWindow);
        }
        playerLayout->setContentsMargins(0, 0, 0, 0);
        m_render->setFocusPolicy(Qt::StrongFocus); m_render->setFocus(Qt::OtherFocusReason);
        showFullscreenControls();
    } else {
        m_controlsPanel->setParent(this);
        playerLayout->setContentsMargins(m_windowedMargins);
        playerLayout->addWidget(m_controlsPanel);
        m_controlsPanel->show();
        m_render->setFocusPolicy(Qt::NoFocus);
    }
    DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "desktop fullscreen presentation id=%llu enabled=%d size=%dx%d native=%d",
                (unsigned long long)m_playback->id, fullscreen, width(), height(), m_playback->nativeOutput());
}

void StreamPlayerWindow::resizeFullscreenControls() {
    const int width = m_render->width(), height = m_render->height();
    auto* controlsLayout = m_controlsPanel->layout();
    const int desired = controlsLayout->hasHeightForWidth() ? controlsLayout->totalHeightForWidth(width) : m_controlsPanel->sizeHint().height();
    const int panelHeight = std::clamp(desired, 0, height);
    const int exposed = qRound(panelHeight * m_controlsSlide.currentValue().toReal());
    m_controlsPanel->setGeometry(0, height - exposed, width, panelHeight);
}

void StreamPlayerWindow::resetFullscreenInteraction() {
    ++m_fullscreenRevision;
    m_fullscreenClick = FullscreenClick::None;
    m_fullscreenPointer = QCursor::pos();
    m_controlsIdle.stop();
    m_controlsShown = false;
    m_controlsSlide.stop();
    m_controlsSlide.setDirection(QAbstractAnimation::Forward);
    m_controlsSlide.setCurrentTime(0);
    m_render->setIdleCursorHidden(false);
}

void StreamPlayerWindow::animateFullscreenControls(bool shown) {
    if (m_controlsShown == shown) return;
    m_controlsShown = shown;
    if (shown && m_controlsPanel->isHidden()) {
        resizeFullscreenControls();
        m_controlsPanel->show(); m_controlsPanel->raise();
    }
    m_controlsSlide.setDirection(shown ? QAbstractAnimation::Forward : QAbstractAnimation::Backward);
    if (m_controlsSlide.state() != QAbstractAnimation::Running) m_controlsSlide.start();
    DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "desktop fullscreen controls slide id=%llu show=%d elapsed_ms=%d",
        (unsigned long long)m_playback->id, shown, m_controlsSlide.currentTime());
}

void StreamPlayerWindow::showFullscreenControls() {
    m_render->setIdleCursorHidden(false);
    animateFullscreenControls(true);
    m_controlsIdle.start();
}

void StreamPlayerWindow::hideIdleFullscreenControls() {
    if (!m_fullscreenVideo || !m_render->isVisible()) return;
    // У popup своя оконная граница. По цепочке владельцев его всё равно содержит нижняя панель.
    bool panelPopup = false;
    for (const QWidget* popup = QApplication::activePopupWidget(); popup; popup = popup->parentWidget()) {
        if (popup == m_controlsPanel) { panelPopup = true; break; }
    }
    const bool mouseHeld = bool(QApplication::mouseButtons()), hover = m_controlsPanel->underMouse();
    if (mouseHeld || hover || panelPopup) {
        DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "desktop fullscreen controls held id=%llu mouse=%d hover=%d popup=%d",
            (unsigned long long)m_playback->id, mouseHeld, hover, panelPopup);
        m_controlsIdle.start(); return;
    }
    if (!m_controlsShown) {
        if (m_controlsPanel->isHidden()) m_render->setIdleCursorHidden(true);
        return;
    }
    const auto* focused = QApplication::focusWidget();
    if (focused && m_controlsPanel->isAncestorOf(focused)) m_render->setFocus(Qt::OtherFocusReason);
    animateFullscreenControls(false);
}

bool StreamPlayerWindow::focusNextPrevChild(bool next) {
    if (m_fullscreenVideo && !m_controlsShown) {
        showFullscreenControls();
        (next ? m_fullscreen : m_close)->setFocus(next ? Qt::TabFocusReason : Qt::BacktabFocusReason);
        return true;
    }
    return QWidget::focusNextPrevChild(next);
}

/* Имя относится к представлению, а не идентичности media-сессии. */
void StreamPlayerWindow::setSourceName(const QString& name) {
    m_title->setText(name); m_title->setToolTip(name);
    setWindowTitle(text("Live stream: %1").arg(name));
    DEBUG_DEBUG(DEBUG_CATEGORY_STREAM, "desktop viewer name id=%llu source=%s epoch=%llx name=%s",
        (unsigned long long)m_playback->id, m_playback->source.toHex().constData(),
        (unsigned long long)m_playback->epoch, qPrintable(name));
}

void StreamPlayerWindow::showFrameGraphs() {
    if (!m_frameGraphs && (!m_playback->running || m_playback->complete || m_playback->failed)) {
        DEBUG_WARN(DEBUG_CATEGORY_STREAM, "frame graphs unavailable: viewer stopped id=%llu", (unsigned long long)m_playback->id);
        return;
    }
    if (!m_frameGraphs) {
        auto* playback = m_playback.get();
        m_frameGraphs = new StreamFrameGraphWindow(this, playback->id, m_title->text(), playback->graphMarks,
                                                    [playback] { return playback->graphBuffers(); });
    }
    m_frameGraphs->show(); m_frameGraphs->raise(); m_frameGraphs->activateWindow();
}

bool StreamPlayerWindow::finished() const { return m_playback->complete; }
bool StreamPlayerWindow::failed() const { return !m_decoderError && m_playback->failed; }
StreamStartupLoad StreamPlayerWindow::startupLoad() const {
    std::lock_guard guard(m_playback->lock);
    return m_playback->startupLoad();
}

void StreamPlayerWindow::resetStartupLoad() {
    std::lock_guard guard(m_playback->lock);
    if (m_playback->liveWarmup) m_playback->resetDecodeWindow("another_viewer_stopped");
}

bool StreamPlayerWindow::stopOverloadedDecoder() {
    auto& p = *m_playback;
    {
        std::lock_guard guard(p.lock);
        if (p.startupLoad().windows < 2) return false;
        p.reportStartupDecoder(true);
        // failed() включает автоматический повтор сетки. Здесь повтор только по кнопке.
        p.running = false; p.complete = true;
    }
    showDecoderError();
    finishAsync();
    return true;
}

int StreamPlayerWindow::drainTimeoutMs() const {
    auto& p = *m_playback; std::lock_guard<std::mutex> guard(p.lock);
    if (p.complete) return 0;
    const int64_t now = nowUs();
    int64_t reserve;
    if (p.lowLatency()) {
        const auto audio = p.sound ? p.media.audio_us - p.audioPosition(now) : 0;
        reserve = std::max(audio, p.videoTime.reserve(now));
    } else reserve = p.ready - p.clock(now);
    return static_cast<int>(std::clamp<int64_t>(reserve / 1000 + 2000, 2000, 30000));
}

void StreamPlayerWindow::detachAudio(bool suspend) {
    auto& p = *m_playback;
    ++p.audioRouteGeneration;
    if (m_audioAttached) SoundManager::instance()->detachStream(p.id);
    m_audioAttached = false;
    {
        std::lock_guard guard(p.lock);
        if (p.commonLive) p.mixed.retire();
        p.commonLive = false;
    }
    p.audioAvailable = false;
    if (suspend) p.audioOutput.suspend();
    else p.audioOutput.stop();
    p.notify();
    if (m_lowLatencyGui) { updateLatency(); updateStatistics(); }
}

/* Выбирается ровно один consumer PCM на всё время поколения плеера. */
void StreamPlayerWindow::attachAudio() {
    auto& playback = *m_playback;
    if (!playback.running || playback.complete) return;
    auto* manager = SoundManager::instance();
    const bool low = playback.lowLatency();
    const bool direct = usesDedicatedStreamOutput(low);
    DEBUG_INFO(DEBUG_CATEGORY_STREAM, "desktop audio route selected id=%llu consumer=%s low_latency=%d exclusive_mixer=%d",
               (unsigned long long)playback.id, direct ? "dedicated" : "common", low, manager->useCommonOutputForDirectStream());
    detachAudio(direct);
    if (direct || playback.audioStart != Playback::AudioStart::Ready) playback.audioStart = Playback::AudioStart::Opening;
    {
        std::lock_guard<std::mutex> guard(playback.lock);
        if (playback.started) {
            if (low) playback.audioResync = true;
            else playback.resync = true;
        }
        playback.directAudio = direct; playback.commonLive = low && !direct;
        playback.directFault = false;
        playback.audioGeneration = 0;
        playback.mixOutput = SoundManager::StreamOutput::Unknown; playback.mixQuantum = 0; playback.mixDeviceLead = -1;
        playback.latency.reset(StreamLatencyReport::Audio, ++playback.audioTimingGeneration);
        playback.directGaps = 0;
        playback.directDeviceFrames = playback.directPrepareLimit = 0;
        playback.directUnplayedFrames = 0; playback.directPlayedPts = playback.directFloorAgeUs = -1;
        playback.directCanCatchup = playback.directNotifyPending = false;
        playback.directSilence = 0; playback.fill = {}; playback.mixPreparation = {};
    }
    if (direct) {
        m_directDeviceKey = manager->playbackDevice();
        auto* context = manager->context();
        if (!context) { playback.audioStart = Playback::AudioStart::Ready; playback.notify(); return; }
        ma_device_id id;
        const bool selected = SoundManager::deviceId(m_directDeviceKey, &id);
        const QString defaultRoute = manager->playbackRoute({});
        const QString selectedRoute = selected ? manager->playbackRoute(m_directDeviceKey) : defaultRoute;
#ifdef __linux__
        const bool preferAlsa = manager->directAlsa();
#else
        const bool preferAlsa = false;
#endif
        const auto routeGeneration = playback.audioRouteGeneration.load();
        const bool launched = playback.audioOutput.start(playback.id, context->backend, selected ? &id : nullptr,
            [this, routeGeneration](StreamAudioOutput& output) {
                auto& p = *m_playback;
                std::unique_lock<std::mutex> guard(p.lock, std::defer_lock);
                if (!guard.try_lock()) { output.deferDeadline(); return; }
                if (p.audioRouteGeneration != routeGeneration) return;
                if (!p.lowLatency() || !p.sound || !p.pushAudio || !p.started || p.liveWarmup || !p.audioAvailable || p.resync ||
                    p.audioResync || p.audioSeeking) return;
                const auto written = stream_playback_audio_written(p.sound);
                const unsigned ready = stream_playback_audio_buffered(p.sound);
                const bool needed = ready + p.directDeviceFrames < p.directPrepareLimit;
                int64_t now = nowUs();
                const int64_t livePts = p.media.finished || p.media.audio_ended ? -1 : p.media.audio_us;
                const auto position = output.render(p.sound, now, true, p.audioEnded, p.volume, livePts,
                                                    p.audioTargetMs * StreamAudioOutput::framesPerMs, p.audioReserve.target_us);
                const auto writtenAfter = stream_playback_audio_written(p.sound);
                const unsigned prepareLimit = position.prepareLimit();
                const bool controlChanged = p.directPrepareLimit != prepareLimit || p.directCanCatchup != position.catchup ||
                    stream_catchup::recently_low(p.directFloorAgeUs) != stream_catchup::recently_low(position.floorAgeUs);
                p.directCanCatchup = position.catchup;
                p.directDeviceFrames = position.mediaDeviceFrames;
                p.directPrepareLimit = prepareLimit;
                p.directUnplayedFrames = (unsigned)std::min<uint64_t>(UINT_MAX, writtenAfter - std::min(writtenAfter, position.frames));
                p.directPlayedPts = position.playedPts; p.directFloorAgeUs = position.floorAgeUs;
                p.audioFrameStart = position.frames; p.audioPlayLimit = position.playLimit; p.audioDacAt = now;
                p.deviceLead = (int64_t)position.deviceFrames * 1000 / 48;
                if (position.gaps > p.directGaps) p.underruns += position.gaps - p.directGaps;
                if (position.silence > p.directSilence) p.audioGap.missingFrames += position.silence - p.directSilence;
                if (position.fill.episodes > p.fill.episodes) p.underruns += position.fill.episodes - p.fill.episodes;
                if (position.fill.missing() > p.fill.missing()) p.audioGap.missingFrames += position.fill.missing() - p.fill.missing();
                p.fill = position.fill;
                p.directGaps = position.gaps;
                p.directSilence = position.silence;
                if (p.audioEnded && p.endFrames == UINT64_MAX && !position.draining && stream_playback_audio_empty(p.sound))
                    p.endFrames = stream_playback_audio_written(p.sound);
                if (p.directNotifyPending || controlChanged || (!needed && ready + position.mediaDeviceFrames < prepareLimit)
                    || written != writtenAfter) {
                    p.directNotifyPending = !p.notify(false, true);
                    if (p.directNotifyPending) output.deferDeadline();
                }
            }, [this, routeGeneration](bool available) {
                QMetaObject::invokeMethod(this, [this, routeGeneration, available] {
                    auto& p = *m_playback;
                    if (p.audioRouteGeneration != routeGeneration) return;
                    const bool changed = p.audioAvailable.exchange(available) != available;
                    if (changed && !available) p.directFault = true;
                    const bool opening = p.audioStart.exchange(Playback::AudioStart::Ready) == Playback::AudioStart::Opening;
                    if (changed || opening) p.notify();
                }, Qt::QueuedConnection);
            }, [this, routeGeneration, manager, selectedRoute, defaultRoute]
                    (bool selectedDevice, const int16_t* pcm, unsigned frames, int64_t firstTimeUs, bool hardware) {
                if (m_playback->audioRouteGeneration != routeGeneration) return;
                const auto& route = selectedDevice ? selectedRoute : defaultRoute;
                manager->referenceStream(route, pcm, frames, firstTimeUs);
                if (hardware && !route.isEmpty()) manager->hardwareReference(route, pcm, frames, firstTimeUs, uint64_t(qHash(route)) | 1);
            }, [this, routeGeneration](const stream_latency_sample& data) {
                if (m_playback->audioRouteGeneration == routeGeneration) m_playback->latency.sample(StreamLatencyReport::AudioDevice, data);
            }, [this, routeGeneration](const stream_latency_event& event) {
                if (m_playback->audioRouteGeneration == routeGeneration) m_playback->latency.event(StreamLatencyReport::AudioDevice, event);
            }, preferAlsa);
        if (!launched) playback.audioStart = Playback::AudioStart::Ready;
        playback.notify(); return;
    }
    // Только callback фактически открытого устройства разрешает старт декодера и даёт рабочий квант.
    m_audioAttached = manager->attachTimedStream(playback.id,
        [this, low, route = playback.audioRouteGeneration.load()](float* output, unsigned frames, const SoundManager::StreamRender& render) {
        auto& p = *m_playback;
        const auto now = nowUs();
        if (low) {
            const auto mixed = p.mixed.render(output, frames, render, route, now, p.volume.load());
            const unsigned missing = mixed.gapAfterMedia ? frames - mixed.lead - mixed.media : 0;
            reportMixedTiming(p.latency, mixed, render, missing, mixed.missedBefore);
            p.notify(false, true);
            return;
        }
        std::lock_guard guard(p.lock);
        p.notify();
        int64_t callbackGap = p.audioCallbackAt ? now - p.audioCallbackAt : 0; p.audioCallbackAt = now;
        const bool restored = !p.audioAvailable.exchange(true);
        if (p.audioGeneration != render.generation || p.mixOutput != render.output || restored) {
            if (p.sound && p.started) p.resync = true;
            p.mixQuantum = 0;
        }
        p.audioGeneration = render.generation; p.mixOutput = render.output;
        p.mixQuantum = std::max(p.mixQuantum, render.quantum);
        p.mixDeviceLead = render.queueUs; p.deviceLead = std::max<int64_t>(0, render.firstUs - now);
        if (!p.sound || p.mixSession || p.pushAudio || !p.started || p.liveWarmup || p.resync || p.audioResync || p.audioSeeking) return;
        p.audioFrameStart = stream_playback_audio_written(p.sound); p.audioDacAt = render.firstUs;
        unsigned pcmBefore = stream_playback_audio_buffered(p.sound);
        bool presentAudio = p.presenting;
        if (presentAudio && p.adaptation.prefilling) {
            const int64_t outputGuard = std::max<int64_t>(40000, p.deviceLead + 20000);
            presentAudio = stream_playback_clock_can_present(&p.adaptation, p.ready - p.position, outputGuard, p.ended || p.media.finished);
        }
        stream_playback_audio_render rendered{};
        int16_t pcm[960 * 2];
        if (!presentAudio) {
            p.mixed.resetGap();
            stream_playback_audio_silence(p.sound, frames);
        } else {
            if (render.missedFrames) p.mixed.resetGap();
            if (p.mixed.buffered(p.sound, pcm, frames, !p.audioEnded, rendered) < 0) { p.resync = true; return; }
        }
        const unsigned count = rendered.media + rendered.lead + rendered.tail;
        const unsigned missing = rendered.underrun ? frames - rendered.lead - rendered.media : 0;
        const auto missed = presentAudio && !p.audioEnded && stream_playback_audio_last_media_frame(p.sound) ? render.missedFrames : 0;
        reportMixedTiming(p.latency, rendered, render, missing, missed);
        p.fill = p.mixed.bufferedStats();
        p.audioGap.missingFrames += missing;
        if (rendered.underrun && (rendered.media || !p.audioUnderrunning)) {
            p.underruns++; p.audioGap.count++; p.audioGap.episodes++; p.audioUnderrunning = true;
            p.audioGap.session = p.audioTimingGeneration.load(); p.audioGap.device = render.generation;
            p.audioGap.at = now;
            p.audioGap.requested = frames; p.audioGap.received = rendered.media;
            p.audioGap.reserve = p.ready - p.position; p.audioGap.videoQueue = p.videos.size();
            p.audioGap.feedAge = p.audioFedAt ? now - p.audioFedAt : -1; p.audioGap.audioPts = p.audioFedPts;
            p.audioGap.workerAge = p.workerAt ? now - p.workerAt : -1;
            p.audioGap.pcmBefore = pcmBefore; p.audioGap.pcmAfter = stream_playback_audio_buffered(p.sound);
            p.audioGap.tempo = stream_playback_audio_tempo(p.sound); p.audioGap.deviceLead = p.deviceLead;
            p.audioGap.guard = p.timing.guard_us; p.audioGap.minimum = p.timing.minimum_us;
            p.audioGap.callbackGap = callbackGap; p.audioGap.pendingGain = p.timing.pending_gain_us;
        } else if (rendered.media || rendered.lead || p.audioEnded) p.audioUnderrunning = false;
        float volume = p.volume.load();
        for (unsigned i = 0; i < count; i++) {
            p.outputVolume += std::clamp(volume - p.outputVolume, -1.0f / 480, 1.0f / 480);
            output[2 * i] += pcm[2 * i] * (p.outputVolume / 32768.0f);
            output[2 * i + 1] += pcm[2 * i + 1] * (p.outputVolume / 32768.0f);
        }
        if (p.audioEnded && p.endFrames == UINT64_MAX && stream_playback_audio_empty(p.sound))
            p.endFrames = stream_playback_audio_last_media_frame(p.sound);
    }, low ? 0u : StreamMixBuffer::DefaultReserve); // В low уже есть очередь готового PCM с собственным запасом.
    if (!m_audioAttached) {
        DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "desktop stream audio attach failed id=%llu", (unsigned long long)m_playback->id);
        m_playback->audioAvailable = false;
    }
    if (playback.audioStart.exchange(Playback::AudioStart::Ready) == Playback::AudioStart::Opening) playback.notify();
}

void StreamPlayerWindow::queueVideoUpdate() {
    auto& p = *m_playback;
    if (p.nativeOutput()) { p.wakeOutput(); return; }
    if (!p.lowLatency() || p.displayWake.exchange(true)) return;
    QMetaObject::invokeMethod(this, [this] {
        m_playback->displayWake = false;
        requestVideoUpdate();
    }, Qt::QueuedConnection);
}

void StreamPlayerWindow::requestVideoUpdate() {
    auto& p = *m_playback;
    m_videoDeadline.stop();
    if (p.nativeOutput() || !p.lowLatency() || !p.running || p.failed) return;
    {
        std::lock_guard<std::mutex> guard(p.lock);
        if (!p.started || p.videoSeeking || p.liveWarmup) return;
        const auto now = nowUs();
        if (p.videos.empty()) {
            if (p.videoTime.waiting() || p.videoInputEnded || p.lastShownPts < 0) return;
            const auto deadlinePts = p.lastShownPts + p.framePeriod;
            const auto waitUs = p.videoTime.delay(now, deadlinePts);
            if (waitUs) m_videoDeadline.start(int(std::min<int64_t>(1000, (waitUs + 999) / 1000)));
            else p.holdVideo(now, deadlinePts, false);
            return;
        }
        const int64_t nextPts = p.videoSlots[p.videos.front()].pts;
        if (p.videoTime.waiting() && p.waitingForVideoReserve(nextPts)) return;
        const auto waitUs = std::max(p.videoSubmitDelay(now, nextPts), p.videoTime.waiting() ? 0 : p.videoTime.delay(now, nextPts));
        if (waitUs > 0) {
            m_videoDeadline.start(int(std::min<int64_t>(1000, (waitUs + 999) / 1000)));
            return;
        }
    }
    // Дедлайн уже наступил. setFrame сам запросит перерисовку QWidget, второй UpdateRequest у окна здесь только добавляет задержку.
    presentVideo(true);
}

void StreamPlayerWindow::showEvent(QShowEvent* event) {
    QWidget::showEvent(event);
    syncVideoObservation();
#ifdef HAVE_STREAM_GPU_OUTPUT
    syncGpuView();
#endif
    queueVideoUpdate();
}

void StreamPlayerWindow::changeEvent(QEvent* event) {
    QWidget::changeEvent(event);
    if (event->type() == QEvent::WindowStateChange) {
        if (isWindow()) setVideoPresentation(isFullScreen(), isFullScreen() || isMaximized());
        syncVideoObservation();
    } else if (event->type() == QEvent::PaletteChange && m_statisticsToggle) updateWindowStyle();
}

void StreamPlayerWindow::syncVideoObservation() {
    auto& p = *m_playback;
    p.observeVideo(m_render && m_render->isVisible() && !window()->isMinimized() && p.running && !p.complete);
}

#ifdef HAVE_STREAM_GPU_OUTPUT
void StreamPlayerWindow::startGpuOutput() {
    auto& p = *m_playback;
    p.gpuWake = std::make_unique<StreamGpuWake>();
    if (!p.gpuWake->valid()) {
        DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "stream output id=%llu backend=qt reason=GPU wait unavailable", (unsigned long long)p.id);
        return;
    }
    // Нативный оверлей остаётся выше отдельной поверхности видео.
    m_render->setAttribute(Qt::WA_DontCreateNativeAncestors);
    m_render->setAttribute(Qt::WA_NativeWindow);
    if (!m_render->winId()) {
        DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "stream output id=%llu backend=qt reason=no native viewport", (unsigned long long)p.id);
        return;
    }
    m_statisticsOverlay->setAttribute(Qt::WA_NativeWindow);
    connect(m_render, &VideoRenderWidget::viewChanged, this, &StreamPlayerWindow::syncGpuView);
    connect(m_extraReserve, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this] { m_playback->wakeOutput(); });
    connect(m_playbackSwitch, &QCheckBox::toggled, this, [this] { m_playback->notify(); m_playback->wakeOutput(); });
    p.gpuActive = true;
    syncGpuView();
    try { p.gpuWorker = std::thread(&StreamPlayerWindow::renderGpu, this); m_hasGpuWorker = true; }
    catch (const std::system_error& e) {
        p.gpuActive = false;
        DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "stream output id=%llu backend=qt reason=renderer thread: %s", (unsigned long long)p.id, e.what());
    }
}

void StreamPlayerWindow::syncGpuView() {
    auto& p = *m_playback;
    if (!p.nativeOutput()) return;
    const auto size = m_render->physicalViewportSize();
    const auto pan = m_render->pan();
    const StreamGpuViewport view{uintptr_t(m_render->internalWinId()), size.width(), size.height(), m_render->isVisible() && !window()->isMinimized(),
        m_render->physicalZoom(), pan.x(), pan.y(), m_render->upscaleToFit(), m_render->mirrored()};
    {
        std::lock_guard guard(p.lock);
        if (p.gpuView == view) return;
        p.gpuView = view;
    }
    p.wakeOutput();
}

void StreamPlayerWindow::renderGpu() {
    auto& p = *m_playback;
    const auto* backend = StreamGpuOutput::name();
    const auto outputMark = StreamGpuOutput::stage() == StreamVideoOutput::EglSwap ? StreamFrameGraph::EglSwapped : StreamFrameGraph::DxgiSubmitted;
    // После upload остаются только метаданные. Занятый GPU не удерживает ни CPU-слот, ни lock.
    struct Pending {
        int64_t pts = -1, readyAt = 0, uploadedAt = 0;
        uint64_t generation = 0;
        uint32_t revision = 0;
        StreamFrameGraph::FrameTag tag;
        stream_latency_sample latency{};
        StreamVideoTrace trace;
        QSize orientedSize;
        Playback::DecoderStatus decoder;
        unsigned rotation = 0;
    } pending;
    int64_t dueAt = 0, blockedAt = 0, gpuWait = 0, retryAt = 0, gpuProbeAt = 0;
    int64_t alarmPts = -1, alarm = 0, woke = 0;
    uint64_t clockGeneration = 0;
    StreamGpuViewport lastView;
    QSize lastSize;
    bool announced = false;
    int64_t displayLead = 0;
#ifdef _WIN32
    const bool early = qEnvironmentVariableIntValue("UTUN_STREAM_DXGI_EARLY") == 1;
    DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "stream DXGI scheduling id=%llu vsync=1 composed_lead_frames=%d", (unsigned long long)p.id, early);
#endif
    auto run = [&] {
        StreamGpuOutput gpu(p.id);
        while (p.running) {
            StreamGpuViewport view;
            {
                std::lock_guard guard(p.lock);
                view = p.gpuView;
            }
            const bool mapped = view.visible && view.window && view.width > 0 && view.height > 0;
            const auto surface = mapped ? gpu.configure(view) : StreamGpuOutput::Surface::Pending;
            if (surface == StreamGpuOutput::Surface::Error) return false;
            const bool visible = surface == StreamGpuOutput::Surface::Ready;
            if (!visible) lastView = {};
            if (visible && !announced) {
                announced = true;
                DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "stream output id=%llu backend=%s clock=renderer cpu_upload=bgra",
                    (unsigned long long)p.id, backend);
            }
            const auto now = nowUs();
            const bool retry = now < retryAt;
            const bool ready = visible && !retry && gpu.ready();
            int selected = -1;
            int64_t timedPts = -1;
            bool due = false, draw = false, low = false, newFrame = false;
            int64_t waitUs = mapped && !visible ? 10000 : -1;
            auto discard = [&](int64_t pts, uint64_t generation, const char* reason) {
                ++p.discarded;
                p.graphMarks.add(StreamFrameGraph::GpuSkipped, pts, generation);
                DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "stream GPU skipped id=%llu backend=%s pts=%lld generation=%llu reason=%s",
                    (unsigned long long)p.id, backend, (long long)pts, (unsigned long long)generation, reason);
            };
            {
                std::lock_guard guard(p.lock);
                low = p.lowLatency();
                if (clockGeneration != p.videoGeneration) {
                    clockGeneration = p.videoGeneration; p.videoTime = {}; p.videoPrefill = true;
                    dueAt = blockedAt = gpuWait = 0; alarmPts = -1; p.traceContinuous = false;
                }
                if (pending.pts >= 0 && (pending.generation != p.videoGeneration || pending.revision != p.videoRevision)) {
                    discard(pending.pts, pending.generation, "generation_or_format"); pending = {}; p.gpuPending = false;
                }
                const bool playing = p.running && p.started && !p.failed && !p.videoSeeking && !p.liveWarmup
                    && p.adaptation.mode == (low ? STREAM_PLAYBACK_LOW_LATENCY : STREAM_PLAYBACK_LOW_GLITCHES);
                if (playing && low) {
                    unsigned extra = streamPlaybackExtraMs.load();
                    const bool raised = extra > p.extraReserveMs;
                    if (extra != p.extraReserveMs) { p.videoReserve = {}; p.videoLag = {}; p.lagReport = {}; }
                    p.extraReserveMs = extra;
                    if (p.videoTime.position(now) < 0 && p.videoPresentAt >= 0) p.videoTime.hold(now, p.videoPresentAt);
                    p.videoTime.observe(now, p.media.video_us, p.videoTarget(), p.videoReserve.target_us);
                    if (raised && !p.media.finished && !p.videoInputEnded && p.videoTime.position(now) >= 0
                        && p.videoTime.reserve(now) < p.videoTarget()) p.holdVideo(now, p.videoTime.position(now), true);
                    p.reportVideoCatchup(now);
                }
                if (!visible || !playing || !low) { p.traceContinuous = false; p.videoLag = {}; displayLead = 0; }
                const bool starting = low && p.videoTime.waiting();
                const auto position = low ? p.videoTime.position(now) : p.readClock(now);
                auto delay = [&](int64_t pts) -> int64_t {
                    if (pts <= p.lastShownPts) return 0;
                    if (starting && p.waitingForVideoReserve(pts)) return -1;
                    if (low) {
                        // Уже готовый кадр передаём композитору заранее. Опережение не вытесняет кадр, срок которого наступил.
                        const auto lead = due ? 0 : displayLead;
                        return std::max(p.videoSubmitDelay(now, pts), starting ? 0 : p.videoTime.delay(now, pts) - lead);
                    }
                    return StreamVideoClock::sharedDelay(position, pts, p.adaptation.tempo_milli);
                };
                if (playing && visible) {
                    if (pending.pts >= 0) { waitUs = delay(pending.pts); due = waitUs == 0; }
                    while (!p.videos.empty()) {
                        const int slot = p.videos.front();
                        const auto& frame = p.videoSlots[slot];
                        if (frame.pts <= p.lastShownPts) {
                            discard(frame.pts, frame.generation, "already_submitted"); p.videos.pop_front(); p.notify(); continue;
                        }
                        const auto frameDelay = delay(frame.pts);
                        if (frameDelay != 0) {
                            if (pending.pts < 0 && !due) {
                                waitUs = frameDelay;
                                if (low && waitUs > 0) timedPts = frame.pts;
                            }
                            break;
                        }
                        due = true;
                        if (!ready) break;
                        p.videos.pop_front();
                        if (selected >= 0) {
                            const auto& prev = p.videoSlots[selected];
                            discard(prev.pts, prev.generation, "superseded");
                        }
                        selected = slot;
                        if (starting) break;
                    }
                    if (selected >= 0) {
                        if (pending.pts >= 0) discard(pending.pts, pending.generation, "superseded_after_gpu_wait");
                        p.replacing = selected; p.gpuPending = true;
                        if (low) {
                            auto& frame = p.videoSlots[selected];
                            p.planVideo(frame, now, starting ? 0 : displayLead);
                            if (frame.pts == alarmPts) { frame.trace.alarm = alarm; frame.trace.woke = woke; }
                        }
                        alarmPts = -1;
                    }
                    if (low && !starting && !due && pending.pts < 0 && p.videos.empty() && p.lastShownPts >= 0 && !p.videoInputEnded) {
                        const auto deadlinePts = p.lastShownPts + p.framePeriod;
                        waitUs = p.videoTime.delay(now, deadlinePts);
                        if (!waitUs) { p.holdVideo(now, deadlinePts, false); waitUs = -1; }
                    }
                } else if (playing && !visible) {
                    // При скрытой плитке не задерживаем аудио и не накапливаем очередь RGB.
                    while (p.videos.size() > 1 || ((p.videoEnded || p.ended) && !p.videos.empty())) {
                        p.videos.pop_front(); p.notify();
                    }
                    if (pending.pts >= 0 && (p.videoEnded || p.ended)) { pending = {}; p.gpuPending = false; }
                }
                newFrame = playing && due;
                draw = newFrame || (visible && gpu.hasImage() && (gpu.needsRedraw() || !(lastView == view)));
                if (newFrame && !dueAt) dueAt = now;
                if (draw && !ready && !blockedAt) blockedAt = now;
                if (draw && ready && blockedAt) { gpuWait += now - blockedAt; blockedAt = 0; }
            }
            if (selected >= 0) {
                const auto& frame = p.videoSlots[selected];
                const auto before = nowUs();
                const bool uploaded = gpu.upload(frame.image.constBits(), frame.image.width(), frame.image.height(),
                    frame.image.bytesPerLine(), frame.rotation);
                const auto size = frame.rotation == 90 || frame.rotation == 270 ? frame.image.size().transposed() : frame.image.size();
                pending = {frame.pts, frame.readyAt, nowUs(), frame.generation, frame.revision, frame.tag, frame.latency,
                           frame.trace, size, frame.decoder, frame.rotation};
                pending.trace.selected = before; pending.trace.upload = pending.uploadedAt;
                DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "stream GPU upload id=%llu backend=%s pts=%lld upload_us=%lld",
                    (unsigned long long)p.id, backend, (long long)frame.pts, (long long)(pending.uploadedAt - before));
                {
                    std::lock_guard guard(p.lock);
                    p.replacing = -1;
                }
                p.notify();
                if (!uploaded) return false;
            }
            if (draw && ready) {
                int64_t deadline = dueAt;
                {
                    std::lock_guard guard(p.lock);
                    if (!p.running) return true;
                    if (!(p.gpuView == view) || (newFrame && (pending.generation != p.videoGeneration
                        || pending.revision != p.videoRevision || p.videoSeeking || p.failed || low != p.lowLatency()))) continue;
                    if (newFrame) {
                        const auto t = nowUs();
                        if (low && !p.videoTime.waiting()) {
                            deadline = t + p.videoTime.deadlineOffset(t, pending.pts) - pending.trace.lead;
                            if (p.lastShownPts >= 0) {
                                const auto period = std::min(pending.pts - p.lastShownPts, p.framePeriod);
                                deadline = std::max(deadline, p.lastSubmitAt + StreamVideoClock::submitDelay(p.lastSubmitAt, p.lastSubmitAt, period));
                            }
                        } else if (!low) {
                            const auto position = p.readClock(t);
                            if (position < pending.pts) continue; // После upload мог измениться якорь аудиочасов.
                            deadline = t - (position - pending.pts) * 1000 / p.adaptation.tempo_milli;
                        }
                    }
                }
                auto targetView = view;
                if (newFrame && pending.orientedSize != lastSize) targetView.zoom = targetView.panX = targetView.panY = 0;
                if (newFrame && pending.latency.source.present) pending.latency.written = stream_latency_now();
                const auto before = nowUs();
                const auto result = gpu.present(targetView, newFrame);
                const auto at = nowUs();
                if (result == StreamGpuOutput::Result::Error) return false;
                if (result == StreamGpuOutput::Result::Busy) {
                    if (newFrame) ++pending.trace.retries;
                    retryAt = at + 1000; blockedAt = before;
                    DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "stream GPU busy id=%llu backend=%s pts=%lld call_us=%lld",
                        (unsigned long long)p.id, backend, (long long)pending.pts, (long long)(at - before));
                    continue;
                }
                lastView = view; retryAt = 0;
                if (!newFrame) { blockedAt = gpuWait = 0; continue; }
                const auto submitted = stream_latency_now();
                const auto late = deadline ? std::max<int64_t>(0, before - deadline) : 0;
                bool first = false, accepted = false;
                {
                    std::lock_guard guard(p.lock);
                    if (pending.generation == p.videoGeneration && pending.revision == p.videoRevision) {
                        if (low) p.acceptVideo(pending.trace, at);
                        p.recordSubmission(at, pending.pts, pending.rotation, pending.tag, pending.decoder);
                        p.lastPaintPts = pending.pts; p.traceContinuous = low;
                        p.displayWaitMax = std::max(p.displayWaitMax, at - pending.readyAt);
                        first = p.shown++ == 0; accepted = true;
                    }
                    p.gpuPending = false;
                }
                if (accepted) {
                    if (first) DEBUG_INFO(DEBUG_CATEGORY_STREAM, "desktop first frame id=%llu stage=%s pts=%lld elapsed_us=%lld",
                        (unsigned long long)p.id, backend, (long long)pending.pts, (long long)(at - p.createdAt));
                    p.reportVideoOutput(pending.pts, submitted);
                    p.graphMarks.add(outputMark, pending.pts, pending.generation, pending.tag, late, gpuWait);
                    if (low) {
                        pending.trace.begin = before; pending.trace.end = at; pending.trace.gpuWait = gpuWait;
                        p.latency.video(StreamLatencyReport::Gpu, pending.trace);
#ifdef _WIN32
                        if (early || debug_should_output(DEBUG_LEVEL_DEBUG, DEBUG_CATEGORY_VIDEO)) {
                            const auto period = gpu.observeDisplay(pending.tag.id, before);
                            displayLead = early ? period : 0;
                        }
#endif
                    }
                    if (pending.latency.source.present && low) {
                        pending.latency.output = submitted; p.latency.sample(StreamLatencyReport::Gpu, pending.latency);
                    }
                    auto resuming = pending.generation;
                    if (low && p.resumeGeneration.compare_exchange_strong(resuming, 0)) {
                        const auto started = p.gapStarted.load(std::memory_order_relaxed);
                        p.latency.event(StreamLatencyReport::Gpu,
                            {STREAM_LATENCY_STREAM_RECOVERED, submitted, started && submitted >= started ? submitted - started : 0, 0, 0, 0, 0});
                    }
                    DEBUG_TRACE(DEBUG_CATEGORY_VIDEO,
                        "stream GPU submitted id=%llu backend=%s frame=%llu pts=%lld generation=%llu mode=%s late_us=%lld gpu_wait_us=%lld present_us=%lld",
                        (unsigned long long)p.id, backend, (unsigned long long)pending.tag.id, (long long)pending.pts, (unsigned long long)pending.generation,
                        low ? "low_latency" : "low_glitches", (long long)late, (long long)gpuWait, (long long)(at - before));
                    if (first || pending.orientedSize != lastSize) {
                        QMetaObject::invokeMethod(this, [this, size = pending.orientedSize, first] {
                            if (!m_playback->nativeOutput() || !m_playback->running) return;
                            m_render->setExternalFrameSize(size);
                            if (!m_playback->complete) m_status->hide();
                            if (first) emit framePresented();
                        }, Qt::QueuedConnection);
                    }
                }
                if (accepted) lastSize = pending.orientedSize;
                pending = {}; dueAt = gpuWait = 0; p.notify();
                continue;
            }
            if (!due) dueAt = 0;
            if (draw && !ready) {
                constexpr int64_t HealthIntervalUs = 250000;
                if (!gpuProbeAt) gpuProbeAt = now + HealthIntervalUs;
                if (now >= gpuProbeAt) {
                    if (!gpu.healthy()) return false;
                    DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "stream GPU waiting id=%llu backend=%s blocked_us=%lld",
                        (unsigned long long)p.id, backend, (long long)(now - blockedAt));
                    gpuProbeAt = now + HealthIntervalUs;
                }
                waitUs = std::max<int64_t>(1, (retry ? std::min(retryAt, gpuProbeAt) : gpuProbeAt) - now);
            } else gpuProbeAt = 0;
            if (!draw && timedPts >= 0) {
                alarmPts = timedPts; alarm = now + waitUs;
                waitUs = std::max<int64_t>(0, alarm - nowUs()); // Планирование и ожидание lock уже потратили часть интервала.
            }
            if (!gpu.wait(*p.gpuWake, waitUs, draw && !ready && !retry)) return false;
            if (!draw && timedPts >= 0) woke = nowUs();
        }
        return true;
    };
    bool success = false;
    try { success = run(); }
    catch (const std::exception& e) {
        DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "stream GPU renderer exception id=%llu backend=%s reason=%s", (unsigned long long)p.id, backend, e.what());
    }
    {
        std::lock_guard guard(p.lock);
        p.replacing = -1; p.gpuPending = false;
        if (p.lowLatency() && p.videoPresentAt >= 0 && p.videoTime.position(nowUs()) < 0) {
            p.videoTime.hold(nowUs(), p.videoPresentAt); p.videoTime.observe(nowUs(), p.media.video_us, p.videoTarget(), p.videoReserve.target_us);
        }
        p.gpuActive = false;
    }
    p.notify();
    if (!success && p.running) {
        // Слоты BGRA пригодны для Qt, поэтому декодер и аудиочасы не требуется сбрасывать.
        DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "stream output id=%llu backend=qt reason=%s renderer failed", (unsigned long long)p.id, backend);
        queueVideoUpdate();
    }
}
#endif

void StreamPlayerWindow::fullscreenMouse(QObject* watched, QMouseEvent* mouse) {
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
    const auto position = mouse->globalPosition().toPoint();
#else
    const auto position = mouse->globalPos();
#endif
    const auto type = mouse->type();
    const bool moved = (position - m_fullscreenPress).manhattanLength() >= QApplication::startDragDistance();
    if (type == QEvent::MouseMove) {
        if (moved) m_fullscreenClick = FullscreenClick::None;
        if (m_fullscreenPointer != position) {
            m_fullscreenPointer = position;
            showFullscreenControls();
        }
        return;
    }
    m_fullscreenPointer = position;

    const auto local = m_render->mapFromGlobal(position);
    // Игнорируем события дочерних контролов, в том числе всплывшие до renderer.
    const bool onVideo = watched == m_render && m_render->rect().contains(local) && !m_render->childAt(local);
    if (type == QEvent::MouseButtonPress || type == QEvent::MouseButtonDblClick) {
        m_render->setIdleCursorHidden(false);
        m_controlsIdle.start();
        if (mouse->button() == Qt::LeftButton && onVideo) {
            m_fullscreenPress = position;
            m_fullscreenClick = m_controlsShown ? FullscreenClick::Exit : FullscreenClick::Reveal;
        } else m_fullscreenClick = FullscreenClick::None;
        return;
    }
    if (mouse->button() != Qt::LeftButton) return;
    const auto action = std::exchange(m_fullscreenClick, FullscreenClick::None);
    if (moved || !onVideo || action == FullscreenClick::None) return;
    DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "desktop fullscreen video click id=%llu action=%s",
        (unsigned long long)m_playback->id, action == FullscreenClick::Reveal ? "show_controls" : "exit");
    if (action == FullscreenClick::Reveal) { showFullscreenControls(); return; }
    // VideoRenderWidget должен получить release и снять захват до смены раскладки.
    QMetaObject::invokeMethod(this, [this, revision = m_fullscreenRevision] {
        if (!m_fullscreenVideo || m_fullscreenRevision != revision) return;
        if (isWindow()) showNormal();
        else emit closeRequested();
    }, Qt::QueuedConnection);
}

bool StreamPlayerWindow::eventFilter(QObject* watched, QEvent* event) {
    const auto type = event->type();
    if (watched == m_render) {
        if (type == QEvent::Resize && m_decoderError) m_decoderError->setGeometry(m_render->rect());
        if (type == QEvent::Hide) {
            m_playback->observeVideo(false);
            { std::lock_guard guard(m_playback->lock); m_playback->traceContinuous = false; m_playback->videoLag = {}; }
            if (m_fullscreenVideo) { m_controlsPanel->hide(); resetFullscreenInteraction(); }
        } else if (type == QEvent::Show) {
            syncVideoObservation();
            if (m_fullscreenVideo) showFullscreenControls();
        }
    }
    if (m_fullscreenVideo) {
        if ((watched == m_render && type == QEvent::Resize) ||
            (watched == m_controlsPanel && type == QEvent::LayoutRequest)) resizeFullscreenControls();
        if (type == QEvent::MouseMove || type == QEvent::MouseButtonPress || type == QEvent::MouseButtonRelease ||
            type == QEvent::MouseButtonDblClick) {
            fullscreenMouse(watched, static_cast<QMouseEvent*>(event));
        } else if (watched == m_render && (type == QEvent::UngrabMouse || type == QEvent::WindowDeactivate)) {
            m_fullscreenClick = FullscreenClick::None;
        } else if (watched != m_render && (type == QEvent::KeyPress || type == QEvent::Wheel || type == QEvent::FocusIn)) {
            m_controlsIdle.start();
        }
    }
    if (watched == m_render && type == QEvent::Resize && m_statisticsToggle->isChecked()) resizeStatistics();
#ifdef HAVE_STREAM_GPU_OUTPUT
    if (watched == m_render && m_playback->nativeOutput()) {
        switch (type) {
        case QEvent::Resize: case QEvent::Show: case QEvent::Hide: case QEvent::ParentChange:
        case QEvent::WinIdChange: case QEvent::ScreenChangeInternal:
#if QT_VERSION >= QT_VERSION_CHECK(6, 6, 0)
        case QEvent::DevicePixelRatioChange:
#endif
            QMetaObject::invokeMethod(this, [this] { syncGpuView(); }, Qt::QueuedConnection); break;
        default: break;
        }
    }
#endif
    return QWidget::eventFilter(watched, event);
}

/* Слот остаётся закреплён за GUI до передачи владения виджету; старый доступен worker только после замены. */
void StreamPlayerWindow::presentVideo(bool lowLatency) {
    auto& p = *m_playback;
    if (p.nativeOutput()) return;
    int selected = -1;
    bool first = false;
    int64_t shownPts = -1, readyPts = -1, mediaPosition = -1, deviceLead = 0;
    {
        std::lock_guard<std::mutex> guard(p.lock);
        if (p.replacing >= 0 || p.liveWarmup) return;
        const int64_t now = nowUs();
        if (p.guiAt) p.guiGapMax = std::max(p.guiGapMax, now - p.guiAt);
        p.guiAt = now;
        if (p.videoSeeking) return;
        const bool start = lowLatency && p.videoTime.waiting();
        if (!lowLatency || !isVisible()) p.traceContinuous = false;
        int64_t limit = lowLatency ? p.videoTime.position(now) : p.clock(now);
        while (p.started && !p.videos.empty()) {
            const auto pts = p.videoSlots[p.videos.front()].pts;
            if (pts > p.lastShownPts && (pts > limit && !start)) break;
            if (lowLatency && pts > p.lastShownPts) {
                if (p.videoSubmitDelay(now, pts) || (start && p.waitingForVideoReserve(pts))) break;
            }
            const int slot = p.videos.front(); p.videos.pop_front();
            if (p.videoSlots[slot].pts <= p.lastShownPts) {
                ++p.discarded;
                p.graphMarks.add(StreamFrameGraph::RendererSkipped, p.videoSlots[slot].pts, p.videoSlots[slot].generation);
                continue;
            }
            if (selected >= 0) {
                ++p.discarded;
                p.graphMarks.add(StreamFrameGraph::RendererSkipped, p.videoSlots[selected].pts, p.videoSlots[selected].generation);
                DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "desktop video missed presentation id=%llu pts=%lld now_pts=%lld ready_age_us=%lld",
                    (unsigned long long)p.id, (long long)p.videoSlots[selected].pts, (long long)limit, (long long)(now - p.videoSlots[selected].readyAt));
            }
            selected = slot;
            if (start) break;
        }
        if (selected >= 0) {
            p.replacing = selected;
            const auto& frame = p.videoSlots[selected];
            if (lowLatency) {
                p.planVideo(p.videoSlots[selected], now);
                p.acceptVideo(frame.trace, now);
                limit = p.videoTime.position(now);
            }
            p.traceContinuous = lowLatency && isVisible();
            p.recordSubmission(now, frame.pts, frame.rotation, frame.tag, frame.decoder);
            p.displayWaitMax = std::max(p.displayWaitMax, now - frame.readyAt);
            first = p.shown++ == 0;
            shownPts = frame.pts; readyPts = lowLatency ? p.media.video_us : p.ready;
            mediaPosition = limit; deviceLead = p.deviceLead;
        }
        if (lowLatency && p.started) p.reportVideoCatchup(now);
    }
    if (selected >= 0) {
        const auto& frame = p.videoSlots[selected];
        const QImage& image = frame.image;
        p.paintTrace = lowLatency ? frame.trace : StreamVideoTrace{};
        p.paintTrace.begin = nowUs();
        p.pendingPaint = lowLatency ? frame.latency : stream_latency_sample{};
        p.pendingPaint.generation = frame.generation;
        const bool trackPaint = lowLatency && (frame.latency.source.present || p.resumeGeneration.load() == frame.generation);
        if (trackPaint) p.pendingPaint.written = stream_latency_now();
        const bool trackGraph = p.graphMarks.enabled.load(std::memory_order_relaxed);
        p.graphPaint = {trackGraph ? frame.pts : -1, frame.generation, frame.tag};
        if (p.pendingVideoPaint >= 0 && p.pendingVideoPaintGeneration == frame.generation) {
            p.graphMarks.add(StreamFrameGraph::RendererSkipped, p.pendingVideoPaint, p.pendingVideoPaintGeneration);
            if (lowLatency) DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "desktop Qt coalesced frame id=%llu pending_pts=%lld next_pts=%lld",
                (unsigned long long)p.id, (long long)p.pendingVideoPaint, (long long)frame.pts);
        }
        const bool notifyPaint = lowLatency || trackGraph || p.videoOutputMeter.load(std::memory_order_acquire);
        p.pendingVideoPaint = notifyPaint ? frame.pts : -1; p.pendingVideoPaintGeneration = frame.generation;
        m_render->setFrame(image, notifyPaint, frame.rotation);
        if (p.ultraLowLatency) DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "desktop striped frame display_submit frame=%llu pts=%lld ready_wait_us=%lld",
            (unsigned long long)frame.tag.id, (long long)shownPts, (long long)(nowUs() - frame.readyAt));
        {
            std::lock_guard<std::mutex> guard(p.lock);
            p.displayed = selected; p.replacing = -1;
        }
        if (!p.complete) m_status->hide();
        if (first) DEBUG_INFO(DEBUG_CATEGORY_STREAM,
            "desktop first frame id=%llu source=%s epoch=%llx %dx%d RGB_stride=%lld stage=display_submit "
            "elapsed_us=%lld pts=%lld clock_us=%lld ready_us=%lld ready_ahead_us=%lld av_us=%lld device_lead_us=%lld",
            (unsigned long long)p.id, p.source.toHex().constData(), (unsigned long long)p.epoch,
            image.width(), image.height(), (long long)image.bytesPerLine(), (long long)(nowUs() - p.createdAt),
            (long long)shownPts, (long long)mediaPosition, (long long)readyPts, (long long)(readyPts - shownPts),
            (long long)(shownPts - mediaPosition), (long long)deviceLead);
    }
    p.notify();
    if (lowLatency) queueVideoUpdate();
    if (selected >= 0) emit framePresented();
}

void StreamPlayerWindow::updateLatency() {
    using R = StreamLatencyReport;
    auto& p = *m_playback;
    const uint64_t now = stream_latency_now();
    const auto audio = p.latency.snapshot(R::Audio, now).us, video = p.latency.snapshot(R::Video, now).us;
    int64_t buffered = -1, device = -1, behind = -1, target = -1;
    unsigned capacityFrames = 0, dmaTargetFrames = 0, selectedMs;
    int tempo = 0;
    QString route;
    {
        std::lock_guard guard(p.lock);
        selectedMs = p.audioTargetMs;
        if (p.sound) {
            buffered = (int64_t)stream_playback_audio_buffered(p.sound) * 1000 / StreamAudioOutput::framesPerMs;
            if (p.audioDacAt && p.media.audio_us >= 0) behind = std::max<int64_t>(0, p.media.audio_us - p.audioPosition(nowUs()));
            if (!p.directAudio) {
                target = int64_t(p.mixedPcmDemand()) * 1000 / 48;
                tempo = stream_playback_audio_tempo(p.sound);
            }
        }
        if (p.audioAvailable) {
            if (p.directAudio) {
                capacityFrames = p.audioOutput.capacityFrames();
                device = p.deviceLead;
                route = text("Separate output");
            } else {
                device = p.mixDeviceLead;
                using Output = SoundManager::StreamOutput;
                switch (p.mixOutput) {
                    case Output::WaveRt:
                        route = QStringLiteral("WaveRT");
                        capacityFrames = SoundManager::instance()->waveRtRingFrames();
                        dmaTargetFrames = SoundManager::instance()->waveRtTargetFrames();
                        break;
                    case Output::Alsa: route = QStringLiteral("ALSA hw"); break;
                    case Output::Wasapi: route = QStringLiteral("WASAPI"); break;
                    case Output::System: route = text("System output"); break;
                    case Output::Unknown: break;
                }
            }
        }
    }
    const auto capacity = latencyTime(capacityFrames ? int64_t(capacityFrames) * 1000 / StreamAudioOutput::framesPerMs : -1);
    const QString names[] = {text("End to end"), text("Capture"), text("Wait before encoding"), text("Encode"),
        text("Wait for media block"), text("Block to viewer"), text("Wait before decoding"), text("Decode"),
        text("Prepare PCM / image"), text("PCM wait / image submission"),
        text(p.outputStage() == StreamVideoOutput::EglSwap ? "Device / EGL swap"
            : p.outputStage() == StreamVideoOutput::DxgiSubmit ? "Device / DXGI submit" : "Device / Qt paint")};
    QString details = statisticsTable + statisticsRow({text("Latency stage"), text("Audio"), text("Video")}, true);
    for (unsigned i = 0; i < R::StageCount; ++i) {
        const bool estimate = i == R::Total || i == R::Delivery;
        details += statisticsRow({names[i], latencyTime(audio[i], estimate || i == R::Capture || i == R::Output),
                                  latencyTime(video[i], estimate)});
    }
    if (!route.isEmpty()) details += statisticsRow({text("Audio route"), route, {}});
    details += statisticsRow({text("Selected audio reserve"), latencyTime(int64_t(selectedMs) * 1000), {}});
    details += statisticsRow({text("PCM target"), latencyTime(target), {}});
    details += statisticsRow({text("PCM queue"), latencyTime(buffered), {}});
    details += statisticsRow({text("Device queue"), latencyTime(device, true), {}});
    if (dmaTargetFrames) details += statisticsRow({text("DMA write reserve"), latencyTime(int64_t(dmaTargetFrames) * 1000 / 48), {}});
    details += statisticsRow({text("Behind live audio"), latencyTime(behind), {}});
    if (tempo) details += statisticsRow({text("Audio tempo"), QString::number(tempo / 1000.0, 'f', 3) + QStringLiteral("×"), {}});
    details += statisticsRow({text("▤ Output capacity"), capacity, {}});
    m_latencyDetails = details + QStringLiteral("</table>");
}

void StreamPlayerWindow::updateStatistics() {
    if (!m_statisticsToggle->isChecked()) { m_statisticsOverlay->hide(); return; }
    QString details = m_lowLatencyGui ? m_latencyDetails : QString();
    if (!details.isEmpty() && !m_networkDetails.isEmpty()) details += QStringLiteral("<br>");
    details += m_networkDetails;
    if (details.isEmpty()) details = text("Waiting for statistics…").toHtmlEscaped();
    if (m_statisticsText->text() != details) {
        m_statisticsText->setText(details);
        m_statisticsText->resize(m_statisticsText->sizeHint());
    }
    resizeStatistics();
}

void StreamPlayerWindow::resizeStatistics() {
    const auto area = m_render->rect().adjusted(8, 8, -8, -8);
    if (area.isEmpty()) { m_statisticsOverlay->hide(); return; }
    const int frame = m_statisticsOverlay->frameWidth() * 2;
    const int verticalBar = m_statisticsOverlay->verticalScrollBar()->sizeHint().width();
    const int horizontalBar = m_statisticsOverlay->horizontalScrollBar()->sizeHint().height();
    auto size = m_statisticsText->size() + QSize(frame, frame);
    if (size.height() + (size.width() > area.width() ? horizontalBar : 0) > area.height()) size.rwidth() += verticalBar;
    if (size.width() > area.width()) size.rheight() += horizontalBar;
    m_statisticsOverlay->setGeometry(QRect(area.topLeft(), size.boundedTo(area.size())));
    m_statisticsOverlay->show();
}

void StreamPlayerWindow::tick() {
    auto& p = *m_playback;
    if (!m_embedded && !p.complete && stopOverloadedDecoder()) return;
    syncVideoObservation();
    if (!p.directAudio && !SoundManager::instance()->outputAvailable()) p.audioAvailable = false;
    const bool modeChanged = p.lowLatency() != m_lowLatencyGui;
    if (modeChanged) {
        m_lowLatencyGui = p.lowLatency();
        if (m_lowLatencyGui) requestVideoUpdate();
        else m_videoDeadline.stop();
    }
#if defined(__linux__) || defined(_WIN32)
    const auto audioStart = p.audioStart.load();
    const bool wantDedicated = usesDedicatedStreamOutput(m_lowLatencyGui);
    if (audioStart == Playback::AudioStart::FormatReady
        || (audioStart == Playback::AudioStart::WaitingForFormat && streamPlaybackPreference != StreamPlaybackPreference::Automatic)
        || (audioStart == Playback::AudioStart::Ready && (p.directAudio != wantDedicated || p.commonLive != (m_lowLatencyGui && !wantDedicated)))) attachAudio();
#else
    if (p.commonLive != m_lowLatencyGui) attachAudio();
#endif
    const unsigned extraMs = m_lowLatencyGui ? streamPlaybackExtraMs.load() : 0;
    bool reserveChanged, audioTargetChanged;
    {
        std::lock_guard<std::mutex> guard(p.lock);
        p.readMixed();
        reserveChanged = p.extraReserveMs != extraMs;
        const unsigned audioTarget = m_lowLatencyGui ? streamPlaybackAudioTargetMs() : 0;
        audioTargetChanged = p.audioTargetMs != audioTarget;
        if (audioTargetChanged &&
            p.audioOutput.effectiveTargetFrames(p.audioTargetMs * StreamAudioOutput::framesPerMs) !=
            p.audioOutput.effectiveTargetFrames(audioTarget * StreamAudioOutput::framesPerMs)) p.directFloorAgeUs = -1;
        p.audioTargetMs = audioTarget;
        if (audioTargetChanged) { p.audioReserve = {}; p.publishMixed(); }
        if (reserveChanged && !p.nativeOutput()) {
            const auto now = nowUs();
            const bool raised = extraMs > p.extraReserveMs;
            p.videoReserve = {}; p.videoLag = {}; p.lagReport = {}; p.extraReserveMs = extraMs;
            p.videoTime.observe(now, p.media.video_us, p.videoTarget(), p.videoReserve.target_us);
            if (raised && !p.media.finished && !p.videoInputEnded && p.videoTime.position(now) >= 0
                && p.videoTime.reserve(now) < p.videoTarget()) p.holdVideo(now, p.videoTime.position(now), true);
        }
    }
    if (reserveChanged) { p.notify(); queueVideoUpdate(); }
    if (audioTargetChanged) { if (p.directAudio) p.audioOutput.wake(); p.notify(); }
    if (!m_lowLatencyGui && !p.nativeOutput()) presentVideo(false);
    bool finished;
    Playback::DecoderStatus decoder;
    {
        std::lock_guard<std::mutex> guard(p.lock);
        bool audioDone = !p.activeAudio || !p.audioAvailable || (p.endFrames != UINT64_MAX && p.played(nowUs()) >= p.endFrames);
        finished = p.ended && p.videoEnded && p.videos.empty() && p.replacing < 0 && !p.outputPending() && audioDone;
        if (!finished && !p.failed && p.running) decoder = p.shownDecoder;
    }
    if (decoder != p.reportedDecoder) {
        p.reportedDecoder = decoder;
        if (decoder.total) {
            const QString count = decoder.visible == decoder.total ? QString::number(decoder.total)
                : QStringLiteral("%1/%2").arg(decoder.visible).arg(decoder.total);
            const QString backend = !decoder.cpu ? QStringLiteral("GPU") :
                decoder.cpu == decoder.visible ? QStringLiteral("CPU") : QStringLiteral("GPU+CPU");
            m_decoderMode->setText(text("Stripes: %1").arg(count) + QLatin1Char('\n') + backend);
        }
        m_decoderMode->setVisible(decoder.total != 0);
        QStringList warnings;
        if (decoder.cpu && decoder.cpu == decoder.visible)
            warnings << text("Hardware decoding is unavailable. The CPU is decoding the video.");
        else if (decoder.cpu)
            warnings << text("The GPU could not decode all stripes. The CPU is decoding %1 of %2.").arg(decoder.cpu).arg(decoder.visible);
        m_decoderWarning->setText(warnings.join(QLatin1Char('\n')));
        m_decoderWarning->setVisible(!warnings.isEmpty());
        DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "desktop decoder display id=%llu visible=%u/%u cpu=%u warning=%d",
            (unsigned long long)p.id, decoder.visible, decoder.total, decoder.cpu, !warnings.isEmpty());
    }
    const auto guiNow = nowUs();
    if (guiNow - m_audioDelayAt >= StreamLatencyReport::AudioGraphPeriodUs) {
        m_audioDelayAt = guiNow;
        const auto traceNow = stream_latency_now();
        m_audioDelayGraph->setTrace(p.latency.audioTrace(traceNow), traceNow);
    }
    if (guiNow - m_telemetryAt >= STREAM_TELEMETRY_PERIOD_MS * 1000) {
        m_telemetryAt = guiNow;
        if (m_lowLatencyGui) updateLatency();
        stream_viewer_telemetry t{};
        if (gui_stream_telemetry(p.id, t)) {
            if (m_lowLatencyGui) p.latency.path(t.chain, t.self);
            bool waiting = t.live_lag_valid && t.live_waiting_key && !finished;
            m_deliveryWarning->setVisible(waiting);
            if (waiting) m_deliveryWarning->setText(text("At least %1 s behind live. Waiting to catch up.")
                .arg(QString::number(t.live_lag_ms / 1000.0, 'f', 1)));
            int64_t reserve = -1; int tempo = 1000;
            {
                std::lock_guard<std::mutex> guard(p.lock);
                int64_t ready = !m_lowLatencyGui && p.activeAudio && !p.media.audio_ended ? p.media.ready_us : p.media.video_us;
                if (p.started && ready >= 0) {
                    const auto now = nowUs();
                    reserve = m_lowLatencyGui ? p.videoTime.reserve(now) : std::max<int64_t>(0, ready - p.readClock(now));
                }
                if (p.presenting && !finished && !p.failed) {
                    if (m_lowLatencyGui) tempo = p.videoTime.tempo(nowUs());
                    else if (!m_lowLatencyGui && !p.timing.waiting) tempo = p.adaptation.tempo_milli;
                }
            }
            QString times, names, path = statisticsTable;
            path += m_lowLatencyGui
                ? statisticsRow({text("Node"), text("Reserve"), text("RTT →"), text("Jitter"), text("Order"), text("ETCP loss")}, true)
                : statisticsRow({text("Node"), text("Reserve")}, true);
            for (unsigned i = 0; i <= t.chain.count; i++) {
                bool own = i == t.chain.count;
                uint8_t flags = own ? STREAM_TELEMETRY_KNOWN : t.chain.rows[i].flags;
                int64_t us = own ? reserve : (flags & STREAM_TELEMETRY_KNOWN) ? (int64_t)t.chain.rows[i].buffered_us : -1;
                const QString color = flags & STREAM_TELEMETRY_DOWN ? QStringLiteral("#c88888")
                    : flags & STREAM_TELEMETRY_STALE ? QStringLiteral("#888888") : QString();
                QString value = m_lowLatencyGui ? latencyTime(us) : bufferTime(us);
                if (flags & STREAM_TELEMETRY_DOWN) value += QStringLiteral(" ×");
                else if ((flags & STREAM_TELEMETRY_STALE) && us >= 0) value += QStringLiteral(" ?");
                const auto cell = color.isEmpty() ? QStringLiteral("<td align='center'>%1</td>")
                    : QStringLiteral("<td align='center' style='color:%1'>%2</td>").arg(color);
                times += cell.arg(value.toHtmlEscaped()); names += cell.arg(shortNodeName(t.names[i]));
                const auto node = QString::fromUtf8(t.names[i]);
                if (!m_lowLatencyGui) {
                    path += statisticsRow({node, value}, false, color);
                    if (own) break;
                    times += QStringLiteral("<td>&nbsp;→&nbsp;</td>"); names += QStringLiteral("<td></td>");
                    continue;
                }
                if (own) {
                    path += statisticsRow({node, value, {}, {}, {}, {}});
                    break;
                }
                const auto& row = t.chain.rows[i];
                const bool current = !(row.flags & (STREAM_TELEMETRY_STALE | STREAM_TELEMETRY_DOWN));
                const auto minMs = (uint64_t(row.rtt_min_us) + 500) / 1000, maxMs = (uint64_t(row.rtt_max_us) + 500) / 1000;
                const bool rttKnown = current && row.rtt_min_us;
                const auto rtt = rttKnown && minMs != maxMs ? text("%1–%2 ms").arg(minMs).arg(maxMs)
                    : latencyTime(rttKnown ? int64_t(row.rtt_min_us) : -1);
                const auto jitter = latencyTime(current && (row.flags & STREAM_TELEMETRY_JITTER) ? int64_t(row.jitter_us) : -1);
                const bool orderKnown = current && (row.flags & STREAM_TELEMETRY_ORDER_KNOWN);
                const bool ordered = row.flags & STREAM_TELEMETRY_ORDERED;
                const auto icon = orderKnown ? (ordered ? QStringLiteral("✓") : QStringLiteral("↕")) : QStringLiteral("—");
                const auto loss = current && (row.flags & STREAM_TELEMETRY_LOSS)
                    ? text("%1%").arg(QLocale().toString(row.loss_permille / 10.0, 'f', 1)) : QStringLiteral("—");
                times += QStringLiteral("<td align='center'>&nbsp;→&nbsp;%1&nbsp;</td>").arg(rtt.toHtmlEscaped());
                names += QStringLiteral("<td align='center'>%1&nbsp;%2</td>").arg(jitter.toHtmlEscaped(), icon);
                path += statisticsRow({node, value, rtt, jitter, icon, loss}, false, color);
            }
            m_networkDetails = path + QStringLiteral("</table>");
            if (m_lowLatencyGui && t.chain.count) {
                m_networkDetails += QStringLiteral("<small>%1</small>").arg(text("✓ in order · ↕ reordered · — unavailable").toHtmlEscaped());
            }
            QString rate = QStringLiteral("&nbsp;");
            if (tempo > 1000) {
                rate = QString::number(tempo / 1000.0, 'f', 2);
                if (rate.endsWith(QLatin1Char('0'))) rate.chop(1);
                rate = QStringLiteral("&nbsp; %1x").arg(rate);
            }
            const int rateWidth = m_telemetry->fontMetrics().horizontalAdvance(QStringLiteral(" 1.88x")) + 4;
            times += QStringLiteral("<td width='%1'>%2</td>").arg(rateWidth).arg(rate);
            names += QStringLiteral("<td width='%1'></td>").arg(rateWidth);
            m_telemetry->setText(QStringLiteral("<table cellspacing='0'><tr>%1</tr><tr>%2</tr></table>").arg(times, names));
            m_telemetry->adjustSize();
        }
        updateStatistics();
    }
    if (finished || p.failed || !p.running) {
        if (finished && !p.failed) showStatus(text("Stream ended"));
        p.complete = true; p.observeVideo(false);
        if (m_frameGraphs) m_frameGraphs->finish();
        detachAudio(); m_timer.stop(); m_videoDeadline.stop();
    }
}

/* Callback устройства прекращается до освобождения DSP; worker снимает только свой reader. */
void StreamPlayerWindow::stop() {
    if (m_frameGraphs) m_frameGraphs->close();
    if (m_joinThread.joinable()) m_joinThread.join();
    m_playback->observeVideo(false);
    if (!m_playback->running.exchange(false) && !m_playback->worker.joinable()) return;
    m_playback->notify(); m_playback->wakeOutput();
    m_timer.stop(); m_videoDeadline.stop(); gui_stream_stop(m_playback->id);
    detachAudio();
    if (m_playback->worker.joinable()) m_playback->worker.join();
    if (m_playback->videoWorker.joinable()) m_playback->videoWorker.join();
#ifdef HAVE_STREAM_GPU_OUTPUT
    if (m_playback->gpuWorker.joinable()) m_playback->gpuWorker.join();
#endif
    m_playback->latency.stop();
    DEBUG_INFO(DEBUG_CATEGORY_STREAM, "desktop player stopped id=%llu shown=%llu underruns=%llu",
               (unsigned long long)m_playback->id, (unsigned long long)m_playback->shown, (unsigned long long)m_playback->underruns);
}

void StreamPlayerWindow::stopAsync() {
    hide();
    finishAsync();
}

void StreamPlayerWindow::finishAsync() {
    if (m_frameGraphs) m_frameGraphs->close();
    if (m_joinThread.joinable() || m_joinDone.load()) return;
    m_playback->observeVideo(false); m_playback->running = false; m_playback->notify(); m_playback->wakeOutput();
    m_timer.stop(); m_videoDeadline.stop();
    gui_stream_stop(m_playback->id);
    detachAudio();
    try {
        m_joinThread = std::thread([this] {
            if (m_playback->worker.joinable()) m_playback->worker.join();
            if (m_playback->videoWorker.joinable()) m_playback->videoWorker.join();
#ifdef HAVE_STREAM_GPU_OUTPUT
            if (m_playback->gpuWorker.joinable()) m_playback->gpuWorker.join();
#endif
            m_playback->latency.stop();
            // Плитка с ошибкой может оставаться открытой до конца эфира.
            auto& p = *m_playback;
            stream_playback_audio* sound;
            {
                std::lock_guard guard(p.lock);
                p.videoInput.clear(); p.videos.clear(); p.videoSlots = {};
                sound = std::exchange(p.sound, nullptr);
            }
            stream_playback_audio_destroy(sound);
            DEBUG_DEBUG(DEBUG_CATEGORY_STREAM, "desktop viewer workers and buffers released id=%llu", (unsigned long long)p.id);
            m_joinDone = true;
            QMetaObject::invokeMethod(this, [this] { if (m_retired) deleteLater(); }, Qt::QueuedConnection);
        });
    } catch (const std::system_error& e) {
        DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "viewer async join failed id=%llu: %s", m_playback->id, e.what());
    }
}

void StreamPlayerWindow::retire() {
    if (m_retired) return;
    m_retired = true;
    if (asynchronousOutput()) {
        stopAsync();
        if (released()) deleteLater();
    } else { hide(); stop(); deleteLater(); }
}

void StreamPlayerWindow::closeEvent(QCloseEvent* event) {
    if (!asynchronousOutput()) { stop(); QWidget::closeEvent(event); return; }
    if (testAttribute(Qt::WA_DeleteOnClose)) { event->ignore(); retire(); }
    else { stopAsync(); QWidget::closeEvent(event); }
}
void StreamPlayerWindow::keyPressEvent(QKeyEvent* event) {
    if (event->key() == Qt::Key_Escape) { if (isFullScreen()) showNormal(); else close(); }
    else QWidget::keyPressEvent(event);
}

/* Один владелец reader и DSP. Видео никогда не блокирует получение/подготовку аудио. */
void StreamPlayerWindow::decode() {
    auto& p = *m_playback;
#ifndef HAVE_FFMPEG
    DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "desktop live decoder unavailable: FFmpeg disabled");
    p.failed = p.complete = true; emit statusChanged(text("Live video playback requires FFmpeg"));
#else
    std::deque<StreamRecord> records;
    uint64_t reportedGaps = 0, observedGaps = 0, reportedEpisodes = 0;
    int64_t reportAt = nowUs(), gapReportAt = 0;
    int64_t playReportAt = reportAt;
    uint64_t shownBase = 0, discardedBase = 0, underrunBase = 0, missingBase = 0, reportedMissing = 0;
    uint64_t audioPackets = 0, videoPackets = 0, batches = 0, batchMax = 0;
    int64_t feedMax = 0, pullMax = 0, workMax = 0;
    int64_t lastAudioTiming = -1;
    bool audioReposition = false;
    int64_t startupPts = -1; // Общий PTS первого кадра и PCM после преролла.
    bool startupAudioSeekSent = false;
    int64_t audioSeekPts = -2; // Запрошенная перемотка. -1 — к краю, -2 — нет ожидаемого ответа.
    int64_t startupAudioFloor = -1; // Первая реально доступная аудиометка, если до выбранной точки звука нет.
    int64_t startupAudioSkipBefore = -1; // После разрыва не декодировать предыдущий участок даже для преролла.
    bool startupAudioEof = false;
    uint64_t startupSinceMs = get_time_tb() / 10;
    auto fail = [&](const QString& reason, bool retry = true, bool report = true) {
        if (!p.running) return;
        p.failed = retry; p.complete = true; p.running = false;
        if (report) DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "desktop audio worker failed id=%llu retry=%d: %s",
            (unsigned long long)p.id, retry, qPrintable(reason));
        emit statusChanged(reason); p.notify();
    };
    auto resetAudio = [&](bool device) {
        lastAudioTiming = -1;
        records.erase(std::remove_if(records.begin(), records.end(), [](const StreamRecord& r) {
            return r.kind == StreamRecordKind::Audio || r.kind == StreamRecordKind::AudioEnd;
        }), records.end());
        stream_playback_audio* previous;
        {
            std::lock_guard guard(p.lock);
            p.audioReserve = {};
            previous = p.sound;
            if (device && p.pushAudio && p.directAudio && previous) p.audioOutput.reset();
            p.directGaps = 0;
            p.directDeviceFrames = p.directPrepareLimit = 0;
            p.mixPreparation = {};
            p.directUnplayedFrames = 0; p.directPlayedPts = p.directFloorAgeUs = -1;
            p.directCanCatchup = p.directNotifyPending = false;
            p.directSilence = 0; p.fill = {};
            p.audioEnded = p.activeAudio = p.pushAudio = false;
            if (p.mixSession) {
                p.mixed.retire(); p.readMixed(); p.mixSession = 0; p.mixStatus = {};
            }
            p.sound = nullptr; p.pcmGoal = p.mixSafetyFrames = 0; p.mixRefilling = false;
            p.latency.reset(StreamLatencyReport::Audio, ++p.audioTimingGeneration);
            p.audioPresentAt = -1; p.audioDacAt = 0; p.audioFrameStart = 0; p.audioPlayLimit = p.endFrames = UINT64_MAX;
            p.audioFedAt = 0; p.audioFedPts = -1; observedGaps = p.underruns; p.audioUnderrunning = false;
        }
        stream_playback_audio_destroy(previous); p.notify();
    };
    auto resetVideo = [&](uint64_t gap = 0, bool keepShown = false) {
        startupPts = -1; startupAudioSeekSent = false;
        startupAudioFloor = startupAudioSkipBefore = -1; startupAudioEof = false;
        records.erase(std::remove_if(records.begin(), records.end(), [](const StreamRecord& r) {
            return r.kind == StreamRecordKind::Video || r.kind == StreamRecordKind::VideoEnd;
        }), records.end());
        {
            std::lock_guard guard(p.lock);
            ++p.videoGeneration; p.latency.reset(StreamLatencyReport::Video, p.videoGeneration);
            p.videoReserve = {}; p.deliveryUs = p.previousDeliveryUs = 0;
            p.videoCatchupBand = -1; p.traceContinuous = false; p.videoLag = {}; p.lagReport = {};
            if (gap) {
                if (!p.resumeGeneration.load()) p.gapStarted = gap;
                p.resumeGeneration = p.videoGeneration;
            } else if (p.resumeGeneration.load()) p.resumeGeneration = p.videoGeneration;
            p.videoInput.clear(); p.videoInputEnded = p.videoBusy = false;
            p.videos.clear(); p.presenting = p.videoReady = p.videoEnded = false;
            if (!p.nativeOutput()) { p.videoTime = {}; p.videoPrefill = true; }
            p.videoPresentAt = p.lastPaintPts = -1; p.videoRevision = 0;
            p.liveWarmup = p.warmupFirstLogged = p.warmupOutputPending = false;
            p.warmupState = 0; p.warmupCutoff = -1; p.warmupMediaGeneration = 0;
            p.decoderLead = 0; p.framePeriod = 33333;
            p.lastInputPts = p.lastDecodedPts = -1;
            if (!keepShown) { p.lastShownPts = -1; p.shownDecoder = {}; }
            p.videoResyncAfter = -2;
        }
        p.notify(); queueVideoUpdate();
    };
    auto reset = [&](bool request, uint64_t gap = 0) {
        {
            std::lock_guard guard(p.lock);
            p.started = p.ended = p.resync = false;
            p.audioResync = p.audioSeeking = p.audioFailed = p.videoSeeking = false;
            p.position = p.presentAt = p.ready = -1;
        }
        audioReposition = false; audioSeekPts = -2;
        startupSinceMs = get_time_tb() / 10;
        records.clear(); resetAudio(true); resetVideo(gap);
        if (request && !gui_stream_resync(p.id)) DEBUG_WARN(DEBUG_CATEGORY_STREAM, "desktop playback resync refused id=%llu",
            (unsigned long long)p.id);
        emit statusChanged(text("Waiting for a key frame…"));
    };
    auto audioFailure = [&](const char* reason) {
        DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "desktop audio decoder stopped id=%llu reason=%s video_continues=1",
            (unsigned long long)p.id, reason);
        resetAudio(true); p.audioFailed = true;
    };
    auto seekAudio = [&](int64_t pts) {
        if (!gui_stream_seek_track(p.id, STREAM_MEDIA_TRACK_AUDIO, pts)) return false;
        audioSeekPts = pts;
        std::lock_guard guard(p.lock); p.audioSeeking = true;
        return true;
    };
    auto moveStartupAudio = [&](int64_t first, const char* reason, bool gap = false) {
        DEBUG_INFO(DEBUG_CATEGORY_STREAM, "desktop startup audio reanchor id=%llu anchor_pts=%lld first_packet_pts=%lld reason=%s",
                   (unsigned long long)p.id, (long long)startupPts, (long long)first, reason);
        startupAudioFloor = std::max(startupAudioFloor, first);
        if (gap) startupAudioSkipBefore = std::max(startupAudioSkipBefore, first);
        startupPts = -1; startupAudioSeekSent = false;
        resetAudio(false);
    };
    auto observe = [&] {
        stream_media_status status{};
        if (!gui_stream_status(p.id, status)) return;
        if (status.video_stripes && !p.ultraLowLatency.exchange(true)) {
            DEBUG_INFO(DEBUG_CATEGORY_STREAM, "desktop ultra-low latency id=%llu stripes=%u low_latency=%d",
                (unsigned long long)p.id, status.video_stripes, p.lowLatency());
            QMetaObject::invokeMethod(this, [this] { m_playbackSwitch->setSourceDefault(true); }, Qt::QueuedConnection);
        }
        const bool low = p.lowLatency();
        const int mode = low ? STREAM_PLAYBACK_LOW_LATENCY : STREAM_PLAYBACK_LOW_GLITCHES;
        const bool lc3 = status.audio_codec == STREAM_MEDIA_LC3PLUS_STEREO;
        auto audioStart = p.audioStart.load();
        bool startupAudio = false, dropStartupAudio = false;
        int64_t newerFrame = -1;
        if (p.started && p.adaptation.mode != mode) { reset(true); return; }
        const bool remoteWarmup = !status.local_source && !status.finished && !p.started;
        if (low || remoteWarmup || p.liveWarmup) {
            std::lock_guard guard(p.lock);
            const auto now = nowUs();
            const bool wakeVideo = p.media.video_us != status.video_us || p.media.finished != status.finished;
            const bool wakeAudio = p.pushAudio && p.media.audio_us != status.audio_us;
            p.media = status;
            if (status.initialized && !p.videoSeeking && p.videoPresentAt < 0) {
                const int64_t target = int64_t(streamPlaybackExtraMs.load()) * 1000;
                p.liveWarmup = remoteWarmup || (low && status.video_stripes && !status.finished && !p.activeAudio);
                p.liveStartup = {}; p.liveStartup.sinceMs = startupSinceMs;
                p.warmupMediaGeneration = status.generation;
                p.videoPresentAt = !p.liveWarmup && !status.finished && target
                    ? std::max(status.start_us, status.video_us - target) : status.start_us;
                if (low && !p.nativeOutput()) { p.extraReserveMs = unsigned(target / 1000); p.videoTime.hold(now, p.videoPresentAt); }
                p.started = true;
                stream_playback_clock_reset(&p.adaptation, p.id);
                stream_playback_clock_set_mode(&p.adaptation, mode);
                DEBUG_INFO(DEBUG_CATEGORY_STREAM, "desktop video cursor ready id=%llu generation=%llu key_pts=%lld edge=%lld target_us=%lld warmup=%d",
                    (unsigned long long)p.id, (unsigned long long)p.videoGeneration, (long long)status.start_us,
                    (long long)status.video_us, (long long)p.videoTarget(), p.liveWarmup);
            }
            if (p.liveWarmup) {
                const bool routeReady = p.audioAvailable && audioStart == Playback::AudioStart::Ready;
                const bool hasAudio = (low || routeReady) && status.audio_enabled && !startupAudioEof && !p.audioFailed && (!lc3 || streamLc3Available()) &&
                    (!status.finished || (status.audio_us > status.start_us && status.video_us >= startupAudioFloor));
                const int64_t videoGuard = hasAudio ? std::max<int64_t>(40000, p.deviceLead + 20000) : p.framePeriod;
                const int64_t reserve = status.finished ? 0 : low ? int64_t(streamPlaybackExtraMs.load()) * 1000
                    : videoGuard + STREAM_PLAYBACK_LOW_GLITCHES_EXTRA_US;
                const int64_t videoEdge = status.video_us - reserve;
                const auto& delivery = status.startup;
                const auto& queue = delivery.single;
                const bool seenBefore = p.liveStartup.seenSmall && (!queue.handle || p.liveStartup.sameHop(queue));
                const bool allowed = status.finished || status.local_source || p.liveStartup.observe(delivery);
                if (!status.finished && !status.local_source && allowed && !seenBefore)
                    DEBUG_INFO(DEBUG_CATEGORY_STREAM, "desktop startup last hop drained id=%llu parts=%u/%u sampled=%u max_sender_frames=%u",
                               (unsigned long long)p.id, delivery.drained, delivery.required, delivery.sampled, StreamLiveStartup::maxSenderFrames);
                const int nextState = allowed ? 2 : 1;
                if (p.warmupState != nextState) {
                    p.warmupState = nextState;
                    DEBUG_INFO(DEBUG_CATEGORY_STREAM, "desktop startup wait id=%llu stage=%s drained=%u/%u sampled=%u indexed_pts=%lld reserve_us=%lld",
                               (unsigned long long)p.id, allowed ? "decode" : "last_hop", delivery.drained, delivery.required, delivery.sampled,
                               (long long)status.video_us, (long long)reserve);
                    emit statusChanged(allowed ? text("Preparing live playback…") : text("Waiting for the sender queue…"));
                }
                const auto next = std::find_if(records.begin(), records.end(), [](const StreamRecord& r) {
                    return r.kind == StreamRecordKind::Video;
                });
                const auto nextPts = next != records.end() ? (int64_t)next->pts : -1;
                const auto candidate = p.videos.empty() ? -1 : p.videoSlots[p.videos.back()].pts;
                const bool videoReady = allowed && !p.videos.empty() && status.generation == p.warmupMediaGeneration &&
                    candidate >= status.start_us && candidate <= videoEdge;
                const auto pcmGoal = !hasAudio ? 0u : low ? p.startupPcmGoal() : std::max(p.smallPcmGoal(), Playback::prefill(mode, lc3) * 48);
                const int64_t pcmUs = (int64_t(pcmGoal) * 1000 + 47) / 48;
                const int64_t audioEdge = !routeReady ? -1 : status.audio_us - (status.finished ? 1 : std::max(pcmUs, low ? 0 : reserve));
                const auto pcm = stream_playback_audio_buffered(p.sound);
                const bool audioReady = hasAudio && routeReady && p.sound && !p.audioSeeking && p.audioPresentAt == startupPts &&
                    startupPts >= 0 && startupPts <= audioEdge && (pcm >= pcmGoal || (status.finished && p.audioEnded && pcm));
                const auto sharedEdge = std::min(videoEdge, audioEdge);
                const auto firstAudioPts = std::max(status.start_us, startupAudioFloor);
                const bool inDecode = p.videoBusy || p.warmupOutputPending || p.converting >= 0 || !p.videoInput.empty();
                const auto atEdge = [&](int64_t edge) { return StreamLiveStartup::atCutoff(candidate, edge, status.video_us, nextPts, inDecode); };
                const bool mayPrime = videoReady && (startupPts >= 0 || atEdge(videoEdge) || atEdge(sharedEdge));
                const bool deadline = low && hasAudio && p.liveStartup.audioTimedOut(now, mayPrime);
                const bool timedOut = deadline && !audioReady;
                startupAudio = hasAudio && !timedOut;
                const int64_t edge = startupAudio && sharedEdge >= firstAudioPts ? sharedEdge : videoEdge;
                // За выбранным кадром не декодируем, пока готовится его PCM.
                p.warmupCutoff = startupPts >= 0 ? startupPts : std::max(status.start_us, edge);
                if (!allowed || status.finished || status.video_ended || p.videoSeeking || status.generation != p.warmupMediaGeneration)
                    p.resetDecodeWindow("waiting_for_video");
                else if (startupPts >= 0 || mayPrime || (startupAudio && sharedEdge < firstAudioPts))
                    p.resetDecodeWindow("waiting_for_audio");
                else if (!p.shown && videoReady) p.measureStartupDecoder();
                if (p.liveStartup.reportAt < 0 || now - p.liveStartup.reportAt >= 1000000) {
                    p.liveStartup.reportAt = now;
                    DEBUG_DEBUG(DEBUG_CATEGORY_STREAM, "desktop startup progress id=%llu stage=%s network=%u/%u sampled=%u "
                        "indexed_pts=%lld decoded_pts=%lld cutoff_pts=%lld next_pts=%lld in_decode=%d audio_ready=%u/%u audio_edge=%lld",
                        (unsigned long long)p.id, !allowed ? "last_hop" : startupPts < 0 ? "decode" : "audio", delivery.drained, delivery.required,
                        delivery.sampled, (long long)status.video_us, (long long)candidate, (long long)p.warmupCutoff, (long long)nextPts,
                        inDecode, pcm, pcmGoal, (long long)audioEdge);
                }
                if (startupPts < 0 && videoReady && (!startupAudio || (candidate >= firstAudioPts && candidate <= audioEdge)) && atEdge(edge)) {
                    startupPts = p.warmupCutoff = candidate;
                    DEBUG_INFO(DEBUG_CATEGORY_STREAM, "desktop startup anchor id=%llu pts=%lld video_edge=%lld audio_edge=%lld pcm_goal=%u",
                               (unsigned long long)p.id, (long long)startupPts, (long long)status.video_us, (long long)status.audio_us, pcmGoal);
                }
                // За время seek и декодирования PCM весь стартовый запас мог устареть.
                // Продолжаем с готового следующего кадра, сохраняя исходный срок ожидания звука.
                if (low && audioReady && videoReady && !status.finished && !deadline && nextPts > startupPts &&
                    nextPts <= sharedEdge && sharedEdge - startupPts >= pcmUs) {
                    newerFrame = nextPts;
                    p.warmupCutoff = sharedEdge;
                } else if (videoReady && startupPts == candidate && (!startupAudio || audioReady)) {
                    if (!audioReady) {
                        audioReposition = !status.finished && status.audio_enabled && !p.audioFailed;
                        dropStartupAudio = p.sound || p.audioSeeking;
                        if (dropStartupAudio) p.audioSeeking = true; // Не отдаём пробный PCM до его освобождения вне lock.
                        if (timedOut) DEBUG_WARN(DEBUG_CATEGORY_STREAM,
                            "desktop startup audio timeout id=%llu video_pts=%lld audio_floor=%lld audio_edge=%lld pcm=%u/%u route_ready=%d seek=%d",
                            (unsigned long long)p.id, (long long)startupPts, (long long)startupAudioFloor, (long long)status.audio_us,
                            pcm, pcmGoal, routeReady, audioSeekPts != -2);
                    }
                    if (low) {
                        p.videoPresentAt = startupPts; p.extraReserveMs = unsigned(reserve / 1000);
                        p.videoTime.hold(now, startupPts); p.videoPrefill = true;
                    } else { p.position = p.presentAt = startupPts; p.clockAt = now; }
                    p.liveWarmup = false; p.presenting = true; p.warmupCutoff = -1;
                    DEBUG_INFO(DEBUG_CATEGORY_STREAM,
                               "desktop startup armed id=%llu generation=%llu video_pts=%lld audio_pts=%lld video_reserve_us=%lld pcm_frames=%u/%u route_ready=%d",
                               (unsigned long long)p.id, (unsigned long long)p.videoGeneration, (long long)startupPts,
                               (long long)(audioReady ? p.audioPresentAt : -1), (long long)(status.video_us - startupPts), pcm, pcmGoal, routeReady);
                    startupPts = -1; startupAudioSeekSent = false;
                    if (p.pushAudio) p.audioOutput.wake();
                    queueVideoUpdate();
                }
            }
            if (low) {
                p.updateLiveReserve(now);
                if (!p.nativeOutput()) p.videoTime.observe(now, status.video_us, p.videoTarget(), p.videoReserve.target_us);
#ifdef STREAM_CATCHUP_TEST
                if (!p.nativeOutput()) p.traceClock(now, 0);
#endif
                p.ready = status.audio_us;
                if (wakeVideo && (p.nativeOutput() || p.videoTime.waiting() || !p.videos.empty())) queueVideoUpdate();
                p.publishMixed();
            } else {
                p.ready = !p.activeAudio ? status.video_us : !status.audio_ended ? status.audio_us : std::max(status.audio_us, status.video_us);
                if (wakeVideo) p.wakeOutput();
            }
            if (wakeAudio) p.audioOutput.wake();
        }
        if (newerFrame >= 0) {
            moveStartupAudio(newerFrame, "live edge advanced while preparing PCM");
            return;
        }
        if (dropStartupAudio) {
            audioSeekPts = -2; resetAudio(false);
            std::lock_guard guard(p.lock); p.audioSeeking = false;
            return;
        }
        if (audioStart != Playback::AudioStart::Ready) {
            if (status.initialized && audioStart == Playback::AudioStart::WaitingForFormat)
                p.audioStart.compare_exchange_strong(audioStart, Playback::AudioStart::FormatReady);
            return;
        }
        if (p.liveWarmup && (startupPts < 0 || !startupAudio)) return;
        const bool direct = p.directAudio;
        const bool audio = status.audio_enabled && p.audioAvailable && (!(low || direct) || status.audio_us >= 0) && (!lc3 || streamLc3Available());
        if (status.initialized && p.started && !p.liveWarmup && p.activeAudio != audio && (!low || !audio)) {
            DEBUG_INFO(DEBUG_CATEGORY_STREAM, "desktop playback audio changed id=%llu previous=%d source_enabled=%d output=%d "
                "position_us=%lld video_us=%lld audio_us=%lld independent=%d",
                (unsigned long long)p.id, p.activeAudio, status.audio_enabled, int(p.audioAvailable.load()),
                (long long)p.position, (long long)status.video_us, (long long)status.audio_us, low);
            if (!low) { reset(true); return; }
            if (!audio) { resetAudio(false); audioReposition = true; }
        }
        const bool openAudio = audio && !p.activeAudio && !p.audioSeeking && !p.audioFailed;
        if (status.initialized && (low || p.liveWarmup ? openAudio : !p.started)) {
            const unsigned initialFrames = direct ? p.audioOutput.initialReserve() : 0;
            unsigned smallGoal;
            uint64_t openingGeneration, openingRoute;
            {
                std::lock_guard guard(p.lock);
                smallGoal = p.smallPcmGoal(); openingGeneration = p.audioGeneration; openingRoute = p.audioRouteGeneration;
            }
            const unsigned audioReadMs = direct ? std::max(1u, (initialFrames + 47) / 48)
                : smallGoal ? (smallGoal + 47) / 48 : Playback::prefill(mode, lc3);
            const int64_t livePts = low ? status.audio_us : std::min(status.audio_us, status.video_us);
            int64_t startPts = status.start_us;
            if (p.liveWarmup) {
                startPts = startupPts;
                if (!startupAudioSeekSent) {
                    if (seekAudio(startupPts)) { startupAudioSeekSent = true; return; }
                    audioFailure("startup seek");
                    return;
                }
            } else if (low) {
                const auto reserve = std::max(direct ? initialFrames : std::max(smallGoal, audioReadMs * 48),
                                              streamPlaybackAudioTargetMs() * 48);
                startPts = StreamAudioOutput::startPts(0, direct && status.finished ? -1 : livePts, reserve);
                if (audioReposition && !status.finished) {
                    if (seekAudio(startPts)) return;
                    DEBUG_WARN(DEBUG_CATEGORY_STREAM, "desktop audio track seek refused id=%llu pts=%lld",
                        (unsigned long long)p.id, (long long)startPts);
                }
                audioReposition = false;
            } else if (!status.finished && direct && audio) {
                startPts = StreamAudioOutput::startPts(startPts, livePts, initialFrames);
            }
            stream_playback_audio* sound = nullptr;
            if (audio && lc3) {
                auto* decoder = streamLc3Create(false);
                if (decoder) {
                    sound = stream_playback_audio_create_direct(startPts, audioReadMs, STREAM_MEDIA_LC3PLUS_SAMPLES,
                        decoder, streamLc3Decode, streamLc3Destroy);
                    if (!sound) streamLc3Destroy(decoder);
                }
            } else if (audio) sound = low ? stream_playback_audio_create_opus_direct(startPts, audioReadMs)
                                            : stream_playback_audio_create(startPts, audioReadMs);
            if (audio && !sound) {
                if (low) audioFailure("initialize");
                else fail(text("Stream audio decoder failed"));
                return;
            }
            if (sound && low) {
                stream_playback_audio_push_state control{};
                control.realtime = 1;
                control.policy = stream_live_policy::audio;
                control.input_limit_frames = std::max(1u, audioReadMs * StreamAudioOutput::framesPerMs);
                if (!direct) control.input_limit_frames = stream_mix_reserve::prepareLimit(control.input_limit_frames);
                if (stream_playback_audio_prepare_push(sound, &control) < 0) {
                    stream_playback_audio_destroy(sound); audioFailure("initialize live PCM"); return;
                }
            }
            if (sound) stream_playback_audio_set_meter(sound, gui_stream_audio_meter(p.id));
            std::lock_guard<std::mutex> guard(p.lock);
            if (audio && (openingRoute != p.audioRouteGeneration || direct != p.directAudio || (low && !direct) != p.commonLive
                || (!direct && openingGeneration != p.audioGeneration))) {
                stream_playback_audio_destroy(sound); p.notify(); return;
            }
            p.sound = sound; p.activeAudio = audio; p.pushAudio = audio && direct; p.position = p.audioPresentAt = startPts;
            p.mixRefilling = sound && low && !direct && !p.liveWarmup;
            if (sound && low && !direct) {
                p.mixSession = p.audioTimingGeneration.load(); p.mixDevice = openingGeneration; p.mixRoute = openingRoute;
                p.initialMixRefill = p.mixRefilling; p.mixStatus = {}; p.mixStatus.refill = p.mixRefilling;
                DEBUG_INFO(DEBUG_CATEGORY_STREAM,
                           "desktop mixed audio session id=%llu session=%llu device=%llu start_pts=%lld playout_ms=%u prepare_limit_frames=%u",
                           (unsigned long long)p.id, (unsigned long long)p.mixSession, (unsigned long long)p.mixDevice, (long long)startPts,
                           p.audioTargetMs, stream_mix_reserve::prepareLimit(p.mixedPcmDemand()));
            }
            p.pcmGoal = sound ? smallGoal : 0;
            if (sound && smallGoal) {
                stream_playback_audio_set_target_frames(sound, smallGoal);
                stream_playback_clock_reset(&p.adaptation, p.id);
                stream_playback_clock_set_mode(&p.adaptation, mode);
            }
            p.clockAt = nowUs();
            if (!low && !p.liveWarmup) {
                p.presentAt = startPts; p.started = true;
                stream_playback_clock_reset(&p.adaptation, p.id);
                stream_playback_clock_set_mode(&p.adaptation, mode);
            }
            DEBUG_INFO(DEBUG_CATEGORY_STREAM,
                "desktop playback starts id=%llu pts=%lld key_pts=%lld live_pts=%lld elapsed_us=%lld audio=%d codec=%u push=%d "
                "PCM_demand_ms=%u separate_video=1",
                (unsigned long long)p.id, (long long)startPts, (long long)status.start_us, (long long)livePts,
                (long long)(nowUs() - p.createdAt), audio, status.audio_codec, direct, audioReadMs);
            p.publishMixed();
            if (p.pushAudio) p.audioOutput.wake();
        }
        if (low) return;
        std::lock_guard<std::mutex> guard(p.lock);
        const bool audioAdvanced = p.pushAudio && status.audio_us > p.media.audio_us;
        const bool videoAdvanced = p.media.video_us != status.video_us || p.media.finished != status.finished;
        p.media = status;
        if (status.initialized)
            p.ready = !p.activeAudio ? status.video_us : !status.audio_ended ? status.audio_us : std::max(status.audio_us, status.video_us);
        if (audioAdvanced) p.audioOutput.wake(); // Актуализировать место для PCM, даже если предыдущий budget ещё заполнен.
        if (videoAdvanced) p.wakeOutput();
    };
    auto waitForInput = [&](uint64_t version) {
        const auto remaining = p.liveStartup.audioDeadline - nowUs();
        const auto waitUs = p.liveWarmup && remaining > 0 ? std::min<int64_t>(remaining, 50000) : 50000;
        std::unique_lock<std::mutex> guard(p.wakeLock);
        p.wake.wait_for(guard, std::chrono::microseconds(waitUs), [&] { return !p.running || p.failed || p.wakeVersion != version; });
    };
    if (!gui_stream_open(p.id, p.group, reinterpret_cast<const uint8_t*>(p.source.constData()), p.epoch,
        [](void* arg) { static_cast<Playback*>(arg)->notify(true); }, &p)) fail(text("Could not connect to the stream"));
    else while (p.running && !p.failed) {
        uint64_t version;
        { std::lock_guard<std::mutex> guard(p.wakeLock); version = p.wakeVersion; }
        int64_t began = nowUs();
        const bool low = p.lowLatency();
        bool resync, audioResync;
        int64_t videoResyncAfter, vadPts = -1;
        Playback::AudioGap gap;
        {
            std::lock_guard guard(p.lock);
            p.readMixed(); p.publishMixed();
            audioResync = p.directFault.exchange(false) || p.audioResync;
            p.audioResync = false; resync = p.resync || (!low && audioResync);
            videoResyncAfter = std::exchange(p.videoResyncAfter, -2);
            p.workerAt = began; gap = p.audioGap;
            // Локальный эфир уже сообщает VAD с захвата, без второго срабатывания по буферу собственного просмотра.
            if (!p.media.local_source && !resync && !audioResync && p.audioDacAt && p.played(began) && p.audioAvailable)
                vadPts = p.audioPosition(began);
        }
        stream_playback_audio_observe_vad(p.sound, vadPts, stream_latency_now());
        if (gap.episodes != reportedEpisodes || (gap.count != reportedGaps && began - gapReportAt >= 1000000)) {
            DEBUG_WARN(DEBUG_CATEGORY_STREAM,
                "desktop audio gap id=%llu session=%llu device=%llu count=%llu delta=%llu episodes=%llu event_us=%lld report_delay_us=%lld "
                "missing_frames=%llu got=%u/%u reserve_us=%lld "
                "feed_age_us=%lld worker_age_us=%lld audio_pts=%lld videoQ=%zu "
                "pcm_before=%u pcm_after=%u tempo=%d device_us=%lld guard_us=%lld minimum_us=%lld callback_gap_us=%lld pending_gain_us=%lld "
                "edge_pts=%lld played_pts=%lld target_us=%lld refill_pcm_frames=%u",
                (unsigned long long)p.id, (unsigned long long)gap.session, (unsigned long long)gap.device,
                (unsigned long long)gap.count, (unsigned long long)(gap.count - reportedGaps),
                (unsigned long long)gap.episodes, (long long)gap.at, (long long)(began - gap.at),
                (unsigned long long)gap.missingFrames, gap.received, gap.requested, (long long)gap.reserve,
                (long long)gap.feedAge, (long long)gap.workerAge, (long long)gap.audioPts, gap.videoQueue,
                gap.pcmBefore, gap.pcmAfter, gap.tempo, (long long)gap.deviceLead, (long long)gap.guard,
                (long long)gap.minimum, (long long)gap.callbackGap, (long long)gap.pendingGain,
                (long long)gap.edge, (long long)gap.played, (long long)gap.target, gap.pcmGoal);
            reportedGaps = gap.count; reportedEpisodes = gap.episodes; gapReportAt = began;
        }
        if (resync) reset(true);
        else {
            if (low && audioResync) {
                DEBUG_INFO(DEBUG_CATEGORY_STREAM, "desktop audio route reset id=%llu available=%d video_continues=1",
                    (unsigned long long)p.id, int(p.audioAvailable.load()));
                if (p.liveWarmup) {
                    startupAudioSeekSent = false; audioSeekPts = -2;
                    std::lock_guard guard(p.lock); p.audioSeeking = false;
                }
                resetAudio(false); p.audioFailed = false; audioReposition = true;
            }
            if (videoResyncAfter >= -1) {
                resetVideo(0, true);
                if (!gui_stream_seek_track(p.id, STREAM_MEDIA_TRACK_VIDEO, videoResyncAfter)) {
                    DEBUG_WARN(DEBUG_CATEGORY_STREAM, "desktop video track seek refused id=%llu pts=%lld",
                        (unsigned long long)p.id, (long long)videoResyncAfter);
                    std::lock_guard guard(p.lock); p.resync = true; p.videoSeeking = false;
                }
                else { std::lock_guard guard(p.lock); p.videoSeeking = true; }
            }
        }
        observe();
        if (!p.running) break;
        const bool independent = p.lowLatency();
        const auto audioStart = p.audioStart.load();
        if (!p.liveWarmup && !independent && (audioStart == Playback::AudioStart::FormatReady || audioStart == Playback::AudioStart::Opening)) {
            waitForInput(version);
            continue;
        }
        if (p.sound) {
            int result;
            if (independent) {
                stream_playback_audio_push_state control{};
                control.realtime = 1;
                {
                    std::lock_guard<std::mutex> guard(p.lock);
                    if (p.liveWarmup) {
                        const auto goal = p.startupPcmGoal();
                        control.input_limit_frames = p.pushAudio ? goal : stream_mix_reserve::prepareLimit(goal);
                    } else if (p.pushAudio) {
                        const unsigned target = p.audioOutput.effectiveTargetFrames(p.audioTargetMs * StreamAudioOutput::framesPerMs);
                        control.input_limit_frames = p.directPrepareLimit ? p.directPrepareLimit : std::max({1u, p.audioOutput.initialReserve(), target});
                        control.device_frames = p.directDeviceFrames;
                    } else {
                        const auto normal = stream_mix_reserve::prepareLimit(p.mixedPcmDemand());
                        const auto lag = p.mixStatus.pts >= 0 && !p.audioEnded && !p.media.finished ? p.media.audio_us - p.mixStatus.pts : -1;
                        control.input_limit_frames = p.mixPreparation.update(p.audioTargetMs * 48, normal, lag, std::max(p.deviceLead, p.mixDeviceLead));
                    }
                    control.live_pts_us = p.media.audio_us;
                }
                const unsigned before = stream_playback_audio_buffered(p.sound);
                result = stream_playback_audio_prepare_push(p.sound, &control);
                if (p.pushAudio && stream_playback_audio_buffered(p.sound) > before) p.audioOutput.wake();
            } else result = stream_playback_audio_prepare(p.sound);
            if (result < 0) {
                if (independent) audioFailure("prepare");
                else { fail(text("Stream audio decoder failed")); break; }
            }
        }
        int64_t position, audioAhead;
        unsigned videoBudget;
        int tempo = 1000;
        {
            std::lock_guard<std::mutex> guard(p.lock);
            if (independent && p.media.finished && p.videoInputEnded && !p.sound && !p.audioSeeking
                && (!p.audioAvailable || p.audioFailed || !p.media.audio_enabled || p.media.audio_us < 0 || p.media.audio_ended)) p.ended = true;
            if (p.ended && p.videoEnded && (!p.sound || stream_playback_audio_empty(p.sound))) break;
            int mode = p.lowLatency() ? STREAM_PLAYBACK_LOW_LATENCY : STREAM_PLAYBACK_LOW_GLITCHES;
            const bool directAudio = p.media.audio_codec == STREAM_MEDIA_LC3PLUS_STEREO;
            if (p.started && p.adaptation.mode != mode) {
                stream_playback_clock_set_mode(&p.adaptation, mode);
                if (p.sound && !p.mixSession && !p.directAudio && !p.smallPcmGoal()) stream_playback_audio_set_buffer_ms(p.sound, Playback::prefill(mode, directAudio));
                if (!p.activeAudio) p.clockAt = nowUs();
            }
            if (p.sound && !p.directAudio) {
                const auto goal = p.smallPcmGoal();
                if (p.pcmGoal != goal) {
                    const auto effective = goal ? goal : Playback::prefill(mode, directAudio) * StreamAudioOutput::framesPerMs;
                    DEBUG_INFO(DEBUG_CATEGORY_STREAM, "desktop PCM target id=%llu output=%d selected_ms=%u previous_frames=%u target_frames=%u quantum=%u",
                               (unsigned long long)p.id, int(p.mixOutput), p.audioTargetMs, p.pcmGoal, effective, p.mixQuantum);
                    stream_playback_audio_set_target_frames(p.sound, effective);
                    p.pcmGoal = goal;
                }
            }
            int64_t now = nowUs();
            const bool priming = p.liveWarmup && startupPts >= 0 && p.sound;
            position = priming ? startupPts : independent ? (p.sound ? p.audioPosition(now) : -1) : p.started ? p.clock(now) : -1;
            const int availableInput = independent || p.liveWarmup ? int(std::max(1u, p.media.video_stripes)) : 2 - (int)p.videos.size();
            videoBudget = p.videoInputEnded || p.videoSeeking ? 0 : (unsigned)std::max(0, availableInput - (int)p.videoInput.size() - (p.videoBusy ? 1 : 0));
            const int64_t ahead = priming && independent ? (int64_t(p.startupPcmGoal()) * 1000 + 47) / 48 + stream_media_audio_duration_us(p.media.audio_codec)
                : p.directAudio ? 60000000 // Кольцо ограничивает demand; дальний PTS должен дойти до распознавания разрыва.
                : independent ? int64_t(p.mixedPrepareLimit()) * 1000 / 48 + 20000
                              : stream_playback_ahead_us(p.adaptation.mode);
            bool needAudio = (!p.liveWarmup || priming) && (independent ? stream_playback_audio_push_needs_input(p.sound)
                : !p.audioEnded && (!p.sound || stream_playback_audio_needs_input(p.sound)));
#ifdef STREAM_CATCHUP_TEST
            if (now < catchup_test::pausePcmUntil.load(std::memory_order_relaxed)) needAudio = false;
#endif
            audioAhead = needAudio && (!independent || (p.sound && !p.audioSeeking))
                ? std::min<int64_t>(60000000, (priming ? 0 : p.deviceLead) + ahead) : -1;
            const bool usingClock = !p.liveWarmup && (independent ? p.activeAudio && p.audioDacAt : p.presenting);
            if (usingClock && p.ready >= 0 && independent) p.position = std::max(p.position, position);
            else if (!independent && !p.mixSession && usingClock && (p.pcmGoal ? p.media.audio_us : p.ready) >= 0) {
                uint64_t played = p.played(now);
                bool starved = p.underruns != observedGaps; observedGaps = p.underruns;
                if (p.sound && stream_playback_audio_buffering(p.sound)) starved = true;
                if (!p.activeAudio && !p.adaptation.prefilling && p.position + (now - p.clockAt) * p.adaptation.tempo_milli / 1000 > p.ready) starved = true;
                int64_t guardUs = p.activeAudio ? std::max<int64_t>(40000, p.deviceLead + 20000) : p.framePeriod;
                if (p.pcmGoal) guardUs = p.deviceLead + int64_t(p.pcmGoal) * 1000 / 48;
                if (p.sound) guardUs += stream_playback_audio_latency_us(p.sound);
                const auto readyPts = p.pcmGoal ? p.media.audio_us : p.ready;
                int64_t pending = p.sound ? stream_playback_audio_pending_gain(p.sound, played) : 0;
                if (stream_playback_clock_update(&p.adaptation, now, std::max(p.position, position), readyPts,
                                                 guardUs, pending, !p.ended && starved, &p.timing) < 0) {
                    if (independent) p.audioResync = true;
                    else p.resync = true;
                }
                else { p.position = std::max(p.position, position); p.clockAt = now; tempo = p.timing.tempo_milli; }
            }
            if (began - reportAt >= 1000000) {
                if (p.fill.episodes && p.audioGap.missingFrames != reportedMissing) {
                    const auto& f = p.fill;
                    DEBUG_DEBUG(DEBUG_CATEGORY_STREAM, "desktop PCM underrun id=%llu episodes=%llu mirror_frames=%llu "
                                "stretch_frames=%llu silence_frames=%llu worker_late=%llu",
                                (unsigned long long)p.id, (unsigned long long)f.episodes, (unsigned long long)f.mirror,
                                (unsigned long long)f.stretch, (unsigned long long)f.silence, (unsigned long long)f.late);
                    reportedMissing = p.audioGap.missingFrames;
                }
                DEBUG_TRACE(DEBUG_CATEGORY_VIDEO,
                    "desktop viewer work id=%llu interval_us=%lld audio=%llu video=%llu batches=%llu batch_max=%llu "
                    "feed_max_us=%lld pull_max_us=%lld work_max_us=%lld PCM_frames=%u mixed_prepare_limit=%u history_gain_frames=%u tempo=%d clock_us=%lld ready_us=%lld "
                    "reserve_us=%lld underruns=%llu missing_frames=%llu videoQ=%zu video_input=%zu video_busy=%d "
                    "gui_gap_max_us=%lld generation=%llu",
                    (unsigned long long)p.id, (long long)(began - reportAt), (unsigned long long)audioPackets,
                    (unsigned long long)videoPackets, (unsigned long long)batches, (unsigned long long)batchMax,
                    (long long)feedMax, (long long)pullMax, (long long)workMax, stream_playback_audio_buffered(p.sound),
                    p.commonLive ? p.mixedPrepareLimit() : 0, p.mixStatus.historyFrames, tempo,
                    (long long)p.position, (long long)p.ready, (long long)(p.ready - p.position),
                    (unsigned long long)p.underruns, (unsigned long long)p.audioGap.missingFrames, p.videos.size(),
                    p.videoInput.size(), p.videoBusy, (long long)p.guiGapMax, (unsigned long long)p.videoGeneration);
                reportAt = began; audioPackets = videoPackets = batches = batchMax = 0;
                feedMax = pullMax = workMax = 0; p.guiGapMax = 0;
            }
            if (began - playReportAt >= 500000) {
                const auto level = mode == STREAM_PLAYBACK_LOW_LATENCY ? DEBUG_LEVEL_TRACE : DEBUG_LEVEL_DEBUG;
                if (debug_should_output(level, DEBUG_CATEGORY_VIDEO)) {
                    auto ms = [](int64_t us, bool valid = true) {
                        return valid ? QByteArray::number(us / 1000.0, 'f', 1) : QByteArray("na");
                    };
                    bool timing = p.started && p.adaptation.initialized;
                    if (mode == STREAM_PLAYBACK_LOW_LATENCY) DEBUG_TRACE(DEBUG_CATEGORY_VIDEO,
                        "desktop video slots id=%llu displayed=%d ready=%zu converting=%d replacing=%d wait_max_us=%lld "
                        "position=%lld edge=%lld decode_backlog_us=%lld paint_backlog_us=%lld waiting=%d tempo=%d",
                        (unsigned long long)p.id, p.displayed, p.videos.size(), p.converting, p.replacing, (long long)p.displayWaitMax,
                        (long long)p.videoTime.position(now), (long long)p.media.video_us,
                        (long long)(p.lastDecodedPts >= 0 ? p.media.video_us - p.lastDecodedPts : -1),
                        (long long)(p.lastPaintPts >= 0 ? p.media.video_us - p.lastPaintPts : -1),
                        p.videoTime.waiting(), p.videoTime.tempo(now));
                    debug_output(level, DEBUG_CATEGORY_VIDEO, __func__, __FILE__, __LINE__,
                        "stream PLAY group=%s source=%s epoch=%llx id=%llu dt_ms=%lld generation=%llu "
                        "TIME{position_ms=%s ready_ms=%s reserve_ms=%s minimum_ms=%s guard_ms=%s tempo=%d reason=%s "
                        "correction_ms=%s pending_gain_ms=%s} "
                        "VIDEO{shown=%llu drop=%llu pts_ms=%s av_ms=%s queue=%zu input=%zu decoder_lead_ms=%s wait_key=%d} "
                        "AUDIO{enabled=%d pcm_ms=%.1f buffering=%d device_ms=%s underruns=%llu missing_frames=%llu} waiting=%d ended=%d",
                        qPrintable(p.group), p.source.toHex().constData(), (unsigned long long)p.epoch,
                        (unsigned long long)p.id, (long long)((began - playReportAt) / 1000), (unsigned long long)p.media.generation,
                        ms(p.position, p.started).constData(), ms(p.ready, p.ready >= 0).constData(),
                        ms(p.ready - p.position, p.started && p.ready >= 0).constData(), ms(p.timing.minimum_us, timing).constData(),
                        ms(p.timing.guard_us, timing).constData(), p.adaptation.tempo_milli ? p.adaptation.tempo_milli : 1000,
                        timing ? stream_playback_reason_name(p.timing.reason) : p.started ? "key" : "opening",
                        ms(p.timing.correction_us, timing).constData(), ms(p.timing.pending_gain_us, timing).constData(),
                        (unsigned long long)(p.shown - shownBase), (unsigned long long)(p.discarded - discardedBase),
                        ms(p.lastShownPts, p.lastShownPts >= 0).constData(),
                        ms(p.lastShownPts - position, p.lastShownPts >= 0 && position >= 0).constData(),
                        p.videos.size(), p.videoInput.size(), ms(p.decoderLead, p.videoReady).constData(), !p.videoReady,
                        p.activeAudio, p.sound ? stream_playback_audio_buffered(p.sound) / 48.0 : 0,
                        stream_playback_audio_buffering(p.sound),
                        ms(p.deviceLead, p.activeAudio && p.audioDacAt).constData(),
                        (unsigned long long)(p.underruns - underrunBase),
                        (unsigned long long)(p.audioGap.missingFrames - missingBase), timing && p.timing.waiting, p.ended);
                }
                playReportAt = began; shownBase = p.shown; discardedBase = p.discarded;
                p.displayWaitMax = 0;
                underrunBase = p.underruns; missingBase = p.audioGap.missingFrames;
            }
        }
        if (p.sound && !independent) stream_playback_audio_set_tempo(p.sound, tempo);
        auto urgent = std::find_if(records.begin(), records.end(), [](const StreamRecord& r) {
            return r.kind == StreamRecordKind::Gap || r.kind == StreamRecordKind::Closed;
        });
        if (urgent != records.end()) records.erase(records.begin(), urgent);
        else {
            auto trackReset = std::find_if(records.begin(), records.end(), [](const StreamRecord& r) {
                return r.kind == StreamRecordKind::VideoReset || r.kind == StreamRecordKind::AudioReset;
            });
            if (trackReset != records.end()) {
                const bool audio = trackReset->kind == StreamRecordKind::AudioReset;
                const auto seekPts = trackReset->seekPts, first = trackReset->firstAudioPts;
                records.erase(trackReset);
                if (audio) {
                    const bool requested = audioSeekPts != -2 && seekPts == audioSeekPts;
                    if (!requested && (seekPts >= 0 || audioSeekPts != -2)) {
                        DEBUG_DEBUG(DEBUG_CATEGORY_STREAM, "desktop ignored stale audio seek id=%llu pts=%lld expected=%lld",
                                    (unsigned long long)p.id, (long long)seekPts, (long long)audioSeekPts);
                        continue;
                    }
                    audioSeekPts = -2;
                    if (requested) audioReposition = false;
                    if (p.liveWarmup && first >= 0 && (!requested || first > startupPts))
                        moveStartupAudio(first, requested ? "seek begins later" : "seek expired");
                    else {
                        if (p.liveWarmup && first < 0) startupAudioEof = true;
                        resetAudio(!requested);
                    }
                    { std::lock_guard guard(p.lock); p.audioSeeking = false; }
                    DEBUG_DEBUG(DEBUG_CATEGORY_STREAM, "desktop audio seek ready id=%llu requested_pts=%lld first_packet_pts=%lld expected=%d",
                                (unsigned long long)p.id, (long long)seekPts, (long long)first, requested);
                } else {
                    if (!p.videoSeeking) {
                        {
                            std::lock_guard guard(p.lock);
                            DEBUG_INFO(DEBUG_CATEGORY_STREAM, "desktop video cursor moved id=%llu last_rgb=%lld last_paint=%lld indexed=%lld",
                                (unsigned long long)p.id, (long long)p.lastDecodedPts, (long long)p.lastPaintPts, (long long)p.media.video_us);
                        }
                        resetVideo();
                    }
                    std::lock_guard guard(p.lock); p.videoSeeking = false;
                }
                DEBUG_INFO(DEBUG_CATEGORY_STREAM, "desktop viewer track reset id=%llu track=%s other_continues=1",
                    (unsigned long long)p.id, audio ? "audio" : "video");
                continue;
            }
        }
        auto next = records.end();
        unsigned pendingVideo = 0, pendingAudio = 0; bool barrier = false;
        const auto cutoff = p.liveWarmup ? p.warmupCutoff : INT64_MAX;
        bool firstPendingVideo = true;
        for (auto it = records.begin(); it != records.end(); ++it) {
            bool video = it->kind == StreamRecordKind::Video, audio = it->kind == StreamRecordKind::Audio;
            pendingVideo += video; pendingAudio += audio;
            if (it->kind == StreamRecordKind::VideoEnd || it->kind == StreamRecordKind::AudioEnd) {
                if (next == records.end() && (it->kind == StreamRecordKind::VideoEnd ? !pendingVideo : !pendingAudio)) next = it;
                continue;
            }
            if (!video && !audio) { barrier = true; if (it == records.begin()) next = it; break; }
            if (next == records.end() && ((video && firstPendingVideo && videoBudget && (int64_t)it->pts <= cutoff)
                || (audio && audioAhead >= 0))) next = it;
            if (video) firstPendingVideo = false;
        }
        if (next == records.end()) {
            size_t previous = records.size(); int64_t at = nowUs();
            bool received = !p.ended && !barrier && gui_stream_pull_batch(p.id, records, position,
                videoBudget > pendingVideo ? videoBudget - pendingVideo : 0, pendingAudio ? -1 : audioAhead, independent);
            pullMax = std::max(pullMax, nowUs() - at); workMax = std::max(workMax, nowUs() - began);
            if (received) { ++batches; batchMax = std::max<uint64_t>(batchMax, records.size() - previous); continue; }
            if (!gui_stream_ready()) { fail(text("Chat service is stopped")); break; }
            /* Отсутствие DATA восстанавливает ядро через 5с; сборка большого KEY не является ошибкой соединения. */
            waitForInput(version);
            continue;
        }
        StreamRecord record = std::move(*next); records.erase(next);
        if (record.kind == StreamRecordKind::Opened) {
#if defined(Q_OS_LINUX) || defined(Q_OS_WIN)
            auto* meter = gui_stream_video_output_meter(p.id);
            if (meter) p.attachVideoOutputMeter(meter);
            else if (p.running) DEBUG_WARN(DEBUG_CATEGORY_STREAM, "desktop video output meter unavailable id=%llu", (unsigned long long)p.id);
#endif
            continue;
        }
        if (record.kind == StreamRecordKind::Gap) {
            const uint64_t at = p.lowLatency() ? stream_latency_now() : 0;
            if (at) p.latency.event(StreamLatencyReport::Decoder, {STREAM_LATENCY_GAP, at, 0, 0, 0, 0, record.reason});
            reset(false, at);
            continue;
        }
        if (record.kind == StreamRecordKind::Closed) {
            if (record.reason == STREAM_CLOSE_UNSUPPORTED) {
                fail(text("Incompatible stream version. Update the broadcaster and player."), false, false);
                break;
            }
            if (p.lowLatency())
                p.latency.event(StreamLatencyReport::Decoder, {STREAM_LATENCY_CLOSED, stream_latency_now(), 0, 0, 0, 0, record.reason});
            const char* reason = record.reason == STREAM_CLOSE_SOURCE_CHANGED ? "The stream restarted. Select a source again."
                : record.reason == STREAM_CLOSE_CAPACITY ? "This stream exceeds the supported number of required subblocks."
                : record.reason == STREAM_CLOSE_OFFLINE ? "The stream source is offline"
                : record.reason == STREAM_CLOSE_MEMBER ? "The source is no longer a group member"
                : record.reason == STREAM_CLOSE_SERVICE ? "Chat service is stopped"
                : record.reason == STREAM_CLOSE_GROUP ? "The group is closed" : "Could not continue the stream";
            // Grid повторяет подключение только пока источник присутствует в актуальном каталоге.
            fail(text(reason), record.reason == STREAM_CLOSE_FAILED || record.reason == STREAM_CLOSE_OFFLINE); break;
        }
        if (record.kind == StreamRecordKind::VideoEnd || record.kind == StreamRecordKind::AudioEnd || record.kind == StreamRecordKind::End) {
            if (record.kind != StreamRecordKind::VideoEnd && p.sound && !p.audioEnded) stream_playback_audio_finish(p.sound);
            {
                std::lock_guard<std::mutex> guard(p.lock);
                if (record.kind != StreamRecordKind::AudioEnd) p.videoInputEnded = true;
                if (record.kind != StreamRecordKind::VideoEnd) p.audioEnded = true;
                if (record.kind == StreamRecordKind::End) p.ended = true;
                p.publishMixed();
                DEBUG_INFO(DEBUG_CATEGORY_STREAM, "desktop track end id=%llu track=%s video_input_end=%d audio_input_end=%d pending=%zu",
                    (unsigned long long)p.id, record.kind == StreamRecordKind::VideoEnd ? "video"
                        : record.kind == StreamRecordKind::AudioEnd ? "audio" : "all", p.videoInputEnded, p.audioEnded, records.size());
            }
            p.audioOutput.wake(); p.notify(); continue;
        }
        const bool waitingForAudio = p.audioStart != Playback::AudioStart::Ready;
        // При прогреве нужна полная картина: текущая запись уже вынута из records и ещё не передана декодеру.
        if (!p.liveWarmup) observe();
        if (!independent && !p.started && waitingForAudio) {
            records.push_front(std::move(record));
            if (p.audioStart != Playback::AudioStart::Ready) waitForInput(version);
            continue;
        }
        if (!p.started) continue; // observe могло сменить поколение и очистить оставшийся батч.
        if (record.pts > INT64_MAX) { fail(text("Invalid stream timestamp")); break; }
        if (independent && record.timing.present) {
            // Один выброс в пути не должен поднимать потолок защиты. Без синхронизации известна только локальная часть.
            const auto packed = record.timing.packed_unix;
            const auto delay = packed && record.readyUnix >= packed ? std::min<uint64_t>(300000, record.readyUnix - packed) : 0;
            p.deliveryUs = std::min<int64_t>(p.previousDeliveryUs, delay);
            p.previousDeliveryUs = int64_t(delay);
        }
        if (record.kind == StreamRecordKind::Audio) {
            if ((independent || p.liveWarmup) && (!p.sound || p.audioSeeking)) continue;
            if (p.liveWarmup && (int64_t)record.pts < startupAudioSkipBefore) continue;
            if (p.pushAudio) {
                const auto codec = p.media.audio_codec;
                const int64_t prerollUs = codec == STREAM_MEDIA_LC3PLUS_STEREO ? STREAM_MEDIA_LC3PLUS_PREROLL_US : STREAM_MEDIA_PREROLL_US;
                const int64_t frameUs = stream_media_audio_duration_us(codec);
                if ((int64_t)record.pts <= p.audioPresentAt - prerollUs - frameUs) continue;
            }
            if (p.liveWarmup && p.audioFedPts < 0 && (int64_t)record.pts > startupPts) {
                // Нельзя воспроизвести поздний первый пакет под более ранним видеокадром.
                moveStartupAudio((int64_t)record.pts, "first packet begins later"); continue;
            }
            ++audioPackets; int64_t at = nowUs();
            int result = 0;
            auto sample = latencySample(record, p.audioTimingGeneration);
            const bool localTiming = sample.ready_mono &&
                (lastAudioTiming < 0 || int64_t(record.pts) - lastAudioTiming >= StreamLatencyReport::AudioGraphPeriodUs);
            const auto* timing = sample.source.present || localTiming ? &sample : nullptr;
            if (p.sound) {
                const auto* packet = reinterpret_cast<const uint8_t*>(record.data.constData());
                result = independent ? stream_playback_audio_feed_push_timed(p.sound, (int64_t)record.pts, packet, (size_t)record.data.size(),
                                                                            timing, record.vadActive)
                                     : stream_playback_audio_feed_timed(p.sound, (int64_t)record.pts, packet, (size_t)record.data.size(),
                                                                        timing, p.pcmGoal != 0, record.vadActive);
            }
            feedMax = std::max(feedMax, nowUs() - at);
            if (result == -2) {
                const uint64_t at = p.lowLatency() ? stream_latency_now() : 0;
                if (at) p.latency.event(StreamLatencyReport::Decoder, {STREAM_LATENCY_GAP, at, 0, 0, 0, 0, result});
                if (independent) {
                    DEBUG_WARN(DEBUG_CATEGORY_STREAM, "desktop audio timestamp gap id=%llu pts=%llu; resync audio only",
                        (unsigned long long)p.id, (unsigned long long)record.pts);
                    if (p.liveWarmup) moveStartupAudio((int64_t)record.pts, "timestamp gap", true);
                    else { resetAudio(true); audioReposition = true; }
                } else reset(true, at);
            }
            else if (result < 0) {
                if (independent) audioFailure("feed");
                else { fail(text("Stream audio decoder failed")); break; }
            }
            else if (result == STREAM_PLAYBACK_AUDIO_RETRY_PACKET) {
                --audioPackets;
                if (p.liveWarmup && stream_playback_audio_next_pts(p.sound) > startupPts) {
                    moveStartupAudio((int64_t)record.pts, "missing packet in PCM reserve", true); continue;
                }
                p.latency.event(StreamLatencyReport::Decoder, {STREAM_LATENCY_PLC, stream_latency_now(), 0, 0, 0,
                                stream_media_audio_samples(p.media.audio_codec), 0});
                records.push_front(std::move(record));
                p.audioOutput.wake();
            }
            else if (p.sound && result == 0) {
                if (timing) lastAudioTiming = (int64_t)record.pts;
                std::lock_guard<std::mutex> guard(p.lock); p.audioFedAt = nowUs(); p.audioFedPts = (int64_t)record.pts;
                if (p.directAudio) p.audioOutput.wake();
            }
        } else {
            ++videoPackets;
            { std::lock_guard<std::mutex> guard(p.lock); p.videoInput.push_back(std::move(record)); }
            p.notify();
        }
        workMax = std::max(workMax, nowUs() - began);
    }
#endif
    stream_playback_audio_observe_vad(p.sound, -1, stream_latency_now());
    gui_stream_stop(p.id); p.notify();
    DEBUG_INFO(DEBUG_CATEGORY_STREAM, "desktop audio worker released id=%llu", (unsigned long long)p.id);
}

/* Единственный владелец FFmpeg. Изображения/входы ограничены; generation отменяет результаты старого decode. */
void StreamPlayerWindow::decodeVideo() {
#ifdef HAVE_FFMPEG
    auto& p = *m_playback;
    StreamDecodeDevice device;
    StreamVideoDecoder decoder; AVFrame* frame = av_frame_alloc(); AVPacket* packet = av_packet_alloc();
    LiveVideoRgbConverter converter;
    std::array<StreamStripeDecoder, STREAM_MEDIA_STRIPES_MAX> stripes;
    uint64_t assemblingFrame = 0, assemblingPts = 0;
    int stripeSlot = -1;
    unsigned nextStripe = 0, readyStripes = 0, keyStripes = 0;
    Playback::DecoderStatus stripeStatus;
    stream_media_format format{};
    uint64_t generation = 0, decoded = 0, discarded = 0;
    uint32_t revision = 0;
    bool eosSent = false;
    struct PacketInfo { StreamFrameGraph::FrameTag tag; stream_latency_sample timing; StreamVideoTrace::Stripe trace; unsigned rotation; };
    PacketInfo packetInfo{};
    std::array<PacketInfo, 16> sentInfo{};
    unsigned infoSlot = 0;
    int64_t reportAt = nowUs(), codecTotal = 0, codecMax = 0, convertTotal = 0, convertMax = 0, progressAt = nowUs();
    auto fail = [&](const QString& reason) {
        if (!p.running) return;
        if (p.lowLatency() && frame && packet) {
            std::lock_guard guard(p.lock);
            if (generation != p.videoGeneration) return;
            p.videoResyncAfter = std::max(p.lastInputPts, p.videoPresentAt);
            p.videoSeeking = true; p.videoBusy = false; p.converting = -1;
            DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "desktop video decoder reset id=%llu generation=%llu after_pts=%lld audio_continues=1: %s",
                (unsigned long long)p.id, (unsigned long long)generation, (long long)p.videoResyncAfter, qPrintable(reason));
            p.notify(); return;
        }
        p.failed = p.complete = true;
        DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "desktop video worker failed id=%llu: %s", (unsigned long long)p.id, qPrintable(reason));
        emit statusChanged(reason); p.notify();
    };
    auto recoverGpu = [&](auto& codec, const char* stage, int error) {
        if (!codec.fallBack(stage, error)) return false;
        std::lock_guard guard(p.lock);
        if (generation != p.videoGeneration) return true;
        // Перечитываем доступный KEY для CPU, не переставляя аудиодорожку и не повторяя показанные кадры.
        p.videoResyncAfter = -1; p.videoSeeking = true; p.videoBusy = false; p.converting = -1;
        DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "stream decoder restarting video on CPU id=%llu generation=%llu last_shown_pts=%lld audio_continues=1",
            (unsigned long long)p.id, (unsigned long long)generation, (long long)p.lastShownPts);
        p.notify(); return true;
    };
    int64_t frameWork = 0;
    auto codecTime = [&](int64_t at) {
        int64_t elapsed = nowUs() - at; codecTotal += elapsed; codecMax = std::max(codecMax, elapsed);
        frameWork += elapsed;
        return elapsed;
    };
    if (!frame || !packet) fail(text("Stream decoder allocation failed"));
    while (p.running && !p.failed) {
        uint64_t version;
        { std::lock_guard<std::mutex> guard(p.wakeLock); version = p.wakeVersion; }
        uint64_t current; bool space, videoDone;
        {
            std::lock_guard<std::mutex> guard(p.lock);
            current = p.videoGeneration; space = p.freeVideoSlot() >= 0 || p.canRecycleVideo(nowUs()); videoDone = p.videoEnded || p.videoSeeking;
        }
        if (current != generation) {
            frameWork = 0;
            av_frame_unref(frame); decoder.reset(); converter.reset(); av_packet_unref(packet); revision = 0; eosSent = false;
            packetInfo = {}; sentInfo = {};
            for (auto& stripe : stripes) stripe.reset();
            if (stripeSlot >= 0) {
                DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "desktop dropped partial frame=%llu next_stripe=%u on reset",
                    (unsigned long long)assemblingFrame, nextStripe);
                std::lock_guard<std::mutex> guard(p.lock); p.converting = -1;
            }
            stripeSlot = -1; nextStripe = readyStripes = keyStripes = 0;
            generation = current; progressAt = nowUs();
            DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "desktop video generation id=%llu generation=%llu",
                (unsigned long long)p.id, (unsigned long long)generation);
        }
        if (videoDone) {
            std::unique_lock<std::mutex> guard(p.wakeLock);
            p.wake.wait_for(guard, std::chrono::milliseconds(50), [&] { return !p.running || p.failed || p.wakeVersion != version; });
            continue;
        }
        bool worked = false;
        if (decoder && space) {
            int64_t at = nowUs(); int result = decoder.receive(frame); codecTime(at);
            {
                std::lock_guard guard(p.lock);
                if (generation != p.videoGeneration) continue;
                if ((result == AVERROR(EAGAIN) || result == AVERROR_EOF) && std::exchange(p.warmupOutputPending, false)) p.notify();
            }
            if (result == AVERROR_EOF) {
                { std::lock_guard<std::mutex> guard(p.lock);
                  if (generation != p.videoGeneration) continue;
                  p.videoEnded = true; p.videoBusy = false; }
                DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "desktop decoder drained id=%llu decoded=%llu discarded=%llu",
                    (unsigned long long)p.id, (unsigned long long)decoded, (unsigned long long)discarded);
                p.notify(); continue;
            }
            if (result < 0 && result != AVERROR(EAGAIN)) {
                if (!recoverGpu(decoder, "receive", result)) {
                    DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "desktop decoder receive failed id=%llu revision=%u result=%d",
                        (unsigned long long)p.id, revision, result);
                    fail(text("Stream video decoder failed"));
                }
                continue;
            }
            if (result == 0) {
                ++decoded; progressAt = nowUs(); worked = true;
                if (frame->width <= 0 || frame->width > 4096 || frame->height <= 0 || frame->height > 4096) {
                    fail(text("Invalid stream video dimensions")); continue;
                }
                int64_t pts;
                stream_latency_sample timing{};
                StreamVideoTrace::Stripe single;
                unsigned rotation = format.rotation;
                StreamFrameGraph::FrameTag tag{0, frame->flags & AV_FRAME_FLAG_KEY ? STREAM_FRAME_KEY : STREAM_FRAME_DELTA};
                int slot;
                {
                    std::lock_guard<std::mutex> guard(p.lock);
                    if (generation != p.videoGeneration) continue;
                    pts = frame->best_effort_timestamp == AV_NOPTS_VALUE ? p.lastInputPts : frame->best_effort_timestamp;
                    if (frame->best_effort_timestamp != AV_NOPTS_VALUE) {
                        auto found = std::find_if(sentInfo.begin(), sentInfo.end(), [&](const PacketInfo& info) {
                            return info.tag.id && info.timing.pts == (uint64_t)pts;
                        });
                        if (found != sentInfo.end()) {
                            rotation = found->rotation;
                            tag = found->tag; timing = found->timing; timing.decoded = progressAt;
                            single = found->trace; single.begin = timing.decode_begin; single.decoded = progressAt;
                            *found = {};
                        }
                        else DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "desktop frame tag unavailable id=%llu pts=%lld; using decoder KEY flag",
                            (unsigned long long)p.id, (long long)pts);
                    }
                    p.decoderLead = std::max(p.decoderLead, p.lastInputPts - pts); p.lastDecodedPts = pts;
                    const bool low = p.lowLatency();
                    if ((low && pts < p.videoPresentAt) || (!low && p.pushAudio && pts < p.presentAt)) { ++discarded; ++p.discarded; continue; }
                    p.videoReady = true;
                    if (p.liveWarmup && !p.warmupFirstLogged) {
                        p.warmupFirstLogged = true;
                        DEBUG_INFO(DEBUG_CATEGORY_STREAM, "desktop startup first frame decoded id=%llu pts=%lld frame=%llu",
                                   (unsigned long long)p.id, (long long)pts, (unsigned long long)tag.id);
                    }
                    if (!p.presenting && !p.liveWarmup) {
                        p.presenting = true;
                        if (!low) p.clockAt = nowUs();
                        DEBUG_INFO(DEBUG_CATEGORY_VIDEO,
                            "desktop first decoded frame id=%llu pts=%lld elapsed_us=%lld decode_us=%lld",
                            (unsigned long long)p.id, (long long)pts, (long long)(nowUs() - p.createdAt),
                            (long long)(nowUs() - p.firstInputAt));
                    }
                    if (pts <= p.lastShownPts || (!low && pts < p.clock(nowUs()) - 100000)) {
                        ++discarded; ++p.discarded;
                        p.graphMarks.add(StreamFrameGraph::DecoderSkipped, pts, generation);
                        continue;
                    }
                    slot = p.takeVideoSlot(nowUs());
                    p.converting = slot;
                }
                if (slot < 0) {
                    // При смене порога во время receive ранее просроченный RGB мог снова понадобиться для показа.
                    std::lock_guard guard(p.lock);
                    ++discarded; ++p.discarded;
                    p.graphMarks.add(StreamFrameGraph::DecoderSkipped, pts, generation);
                    DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "desktop video decoded while RGB queue refills id=%llu pts=%lld",
                        (unsigned long long)p.id, (long long)pts);
                    continue;
                }
                int64_t convertAt = nowUs();
                if (const int downloaded = decoder.download(frame); downloaded < 0) {
                    if (!recoverGpu(decoder, "download", downloaded)) fail(text("Stream video conversion failed"));
                    continue;
                }
                QImage& image = p.videoSlots[slot].image;
                const QSize size(frame->width, frame->height);
                if (!image.isNull() && !image.isDetached()) {
                    DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "desktop video slot unexpectedly shared id=%llu slot=%d", (unsigned long long)p.id, slot);
                    image = {};
                }
                if (image.size() != size) image = video_frame_image(size.width(), size.height(), LiveVideoRgbConverter::useRgb32);
                if (image.isNull() || converter.convert(*frame, image) < 0) {
                    fail(text("Stream video conversion failed")); continue;
                }
                int64_t elapsed = nowUs() - convertAt; convertTotal += elapsed; convertMax = std::max(convertMax, elapsed);
                {
                    std::lock_guard<std::mutex> guard(p.lock);
                    p.converting = -1;
                    if (generation != p.videoGeneration) continue;
                    auto& ready = p.videoSlots[slot]; ready.pts = pts; ready.readyAt = nowUs();
                    ready.tag = tag; ready.generation = generation; ready.latency = timing;
                    ready.trace = {}; ready.trace.count = 1; single.done = ready.readyAt; ready.trace.stripes[0] = single;
                    ready.revision = revision; ready.rotation = rotation; // Qt и нативный вывод поворачивают при показе.
                    ready.decoder = {1, 1, decoder.hardware() ? 0u : 1u};
                    p.warmupFrame(format, ready.decoder, frameWork + elapsed);
                    frameWork = 0;
                    if (timing.source.present) ready.latency.prepared = stream_latency_now();
                    if (p.liveWarmup) {
                        discarded += p.videos.size(); p.discarded += p.videos.size(); p.videos.clear();
                    }
                    p.videos.push_back(slot);
                    p.graphMarks.add(StreamFrameGraph::Decoded, pts, generation);
                }
                p.notify(); queueVideoUpdate(); continue;
            }
        }
        StreamRecord input;
        bool haveInput = false, ending, canFeed, nextQueued = false;
        {
            std::lock_guard<std::mutex> guard(p.lock);
            if (generation != p.videoGeneration) continue;
            space = p.freeVideoSlot() >= 0 || p.canRecycleVideo(nowUs()); ending = p.videoInputEnded && p.videoInput.empty();
            canFeed = space || p.lowLatency();
            if (!packet->size && !p.videoInput.empty() && (space || stripeSlot >= 0
                || (!p.videoInput.front().format.stripes && canFeed && revision == p.videoInput.front().format.revision))) {
                input = std::move(p.videoInput.front()); p.videoInput.pop_front(); p.videoBusy = true; haveInput = true;
                nextQueued = !p.videoInput.empty() && p.videoInput.front().frameId == input.frameId &&
                    p.videoInput.front().stripe == input.stripe + 1;
            }
        }
        if (haveInput && input.format.stripes) {
            const auto& f = input.format;
            const auto at = nowUs();
            if (revision != f.revision) {
                decoder.reset(); converter.reset();
                for (auto& stripe : stripes) stripe.reset();
                revision = f.revision;
                std::lock_guard<std::mutex> guard(p.lock);
                if (generation != p.videoGeneration) continue;
                p.converting = -1; stripeSlot = -1; nextStripe = readyStripes = keyStripes = 0;
                p.videos.clear(); p.videoRevision = revision; p.videoLag = {};
                p.videoReady = false; p.framePeriod = 33333; p.lastInputPts = p.lastDecodedPts = -1;
            }
            if ((input.flags & STREAM_MEDIA_ABORT_PREVIOUS) && nextStripe) {
                for (auto& stripe : stripes) stripe.discard();
                DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "desktop skipping incomplete frame=%llu stripes=%u/%u restart=%llu pts=%llu",
                    (unsigned long long)assemblingFrame, nextStripe, f.stripes, (unsigned long long)input.frameId, (unsigned long long)input.pts);
                std::lock_guard guard(p.lock);
                if (generation != p.videoGeneration) continue;
                p.converting = stripeSlot = -1;
                // readyStripes сохраняется. Декодированные полосы остаются опорными даже без показа.
                nextStripe = keyStripes = 0;
            }
            if (input.stripe >= f.stripes || input.stripe != nextStripe
                || (nextStripe && (input.frameId != assemblingFrame || input.pts != assemblingPts))) {
                DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "desktop stripe order invalid frame=%llu expected_frame=%llu stripe=%u expected=%u",
                    (unsigned long long)input.frameId, (unsigned long long)assemblingFrame, input.stripe, nextStripe);
                if (p.lowLatency()) fail(text("Stream video stripe order invalid"));
                else {
                    std::lock_guard guard(p.lock);
                    if (generation == p.videoGeneration) { p.resync = true; p.videoBusy = false; }
                    p.notify();
                }
                continue;
            }
            if (!input.stripe) {
                frameWork = 0;
                std::lock_guard<std::mutex> guard(p.lock);
                if (generation != p.videoGeneration) continue;
                stripeSlot = p.takeVideoSlot(nowUs());
                if (stripeSlot >= 0) {
                    p.converting = stripeSlot; assemblingFrame = input.frameId; assemblingPts = input.pts; keyStripes = 0;
                    stripeStatus = {f.stripes, 0, 0};
                } else {
                    p.videoInput.push_front(std::move(input)); p.videoBusy = false;
                }
            }
            if (stripeSlot < 0) {
                std::unique_lock guard(p.wakeLock);
                p.wake.wait_for(guard, std::chrono::milliseconds(50), [&] { return !p.running || p.failed || p.wakeVersion != version; });
                continue;
            }

            auto& trace = p.videoSlots[stripeSlot].trace;
            if (!input.stripe) { trace = {}; trace.count = f.stripes; }
            auto& stripeMark = trace.stripes[input.stripe];
            stripeMark = stripeTrace(input);
            auto& image = p.videoSlots[stripeSlot].image;
            const QSize size(f.width, f.height);
            if (image.size() != size || !image.isDetached()) image = video_frame_image(size.width(), size.height(), LiveVideoRgbConverter::useRgb32);
            const int top = input.stripe ? f.stripe_y[input.stripe - 1] : 0;
            const bool last = stream_media_last_stripe(&f, input.stripe);
            auto timing = latencySample(input, generation);
            const int bottom = last ? f.height : f.stripe_y[input.stripe];
            const unsigned stripeBit = 1u << input.stripe;
            if (input.flags & STREAM_MEDIA_KEY) keyStripes |= stripeBit;
            const bool timed = last && timing.source.present && p.lowLatency();
            if (image.isNull()) { fail(text("Stream video conversion failed")); continue; }
            // Каждой полосе нужны все опоры вплоть до её следующего KEY. Пропускаем только показ готового кадра.
            const bool d3dBatch = StreamDecodeDevice::type == AV_HWDEVICE_TYPE_D3D11VA && f.video_codec == STREAM_MEDIA_H265 && f.stripes > 1;
            const bool vaBatch = StreamDecodeDevice::type == AV_HWDEVICE_TYPE_VAAPI;
            const bool more = nextQueued && !last;
            const bool defer = d3dBatch || (vaBatch && (more || (input.stripe && stripes[input.stripe - 1].deferred())));
            if ((readyStripes & stripeBit) || (input.flags & STREAM_MEDIA_KEY)) {
                const auto codecAt = nowUs();
                stripeMark.begin = codecAt; timing.decode_begin = codecAt;
                auto& stripe = stripes[input.stripe];
                const int result = stripe.decode(&device, p.id, input, packet, frame, image, top, bottom - top,
                    &timing.decoded, defer);
                stripeMark.decoded = timing.decoded; stripeMark.done = nowUs();
                codecTime(codecAt); // Включает загрузку в память CPU и конвертацию RGB.
                if (result < 0) {
                    DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "desktop stripe decode failed frame=%llu stripe=%u result=%d size=%dx%d",
                        (unsigned long long)input.frameId, input.stripe, result, f.width, bottom - top);
                    if (!recoverGpu(stripe, "stripe decode", result)) fail(text("Stream video decoder failed"));
                    continue;
                }
                ++stripeStatus.visible;
                if (stripe.usesCpu()) ++stripeStatus.cpu;
                if (!(readyStripes & stripeBit)) {
                    readyStripes |= stripeBit;
                    DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "desktop stripe decoder ready id=%llu revision=%u pts=%llu stripe=%u/%u mask=%#x",
                        (unsigned long long)p.id, f.revision, (unsigned long long)input.pts, input.stripe + 1, f.stripes, readyStripes);
                }
                DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "desktop stripe decoded frame=%llu pts=%llu stripe=%u/%u decode_us=%lld",
                    (unsigned long long)input.frameId, (unsigned long long)input.pts, input.stripe + 1, f.stripes, (long long)(nowUs() - at));
            }
            if ((d3dBatch && last) || (vaBatch && !more && input.stripe)) {
                const auto begin = nowUs();
                bool failed = false;
                for (unsigned i = 0; i <= input.stripe; ++i) {
                    if (!stripes[i].deferred()) continue;
                    const int rc = stripes[i].finish(p.id, packet, frame, image);
                    trace.stripes[i].done = nowUs();
                    if (rc < 0) {
                        DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "desktop stripe readback failed frame=%llu stripe=%u result=%d",
                            (unsigned long long)input.frameId, i, rc);
                        if (!recoverGpu(stripes[i], "stripe readback", rc)) fail(text("Stream video conversion failed"));
                        failed = true; break;
                    }
                    if (stripes[i].usesCpu()) ++stripeStatus.cpu;
                }
                if (failed) continue;
                codecTime(begin);
            }
            // Порядок полос проверен на входе. Учитываем только данные этого кадра, независимо от старых опор.
            const bool complete = last && stripeStatus.visible == f.stripes;
            const auto readyAt = nowUs();
            const int64_t pts = int64_t(input.pts);
            bool frameReady = false;
            {
                std::lock_guard<std::mutex> guard(p.lock);
                if (generation != p.videoGeneration) continue;
                p.videoBusy = false; nextStripe++;
                const bool low = p.lowLatency();
                if (complete && pts >= (low ? p.videoPresentAt : p.presentAt)) {
                    p.graphMarks.add(StreamFrameGraph::Decoded, pts, generation);
                    if (p.lastInputPts >= 0) p.framePeriod = std::clamp<int64_t>(pts - p.lastInputPts, 1, 1000000);
                    p.lastInputPts = p.lastDecodedPts = pts; p.videoReady = true;
                    if (p.liveWarmup) {
                        if (!p.warmupFirstLogged) {
                            p.warmupFirstLogged = true;
                            DEBUG_INFO(DEBUG_CATEGORY_STREAM, "desktop startup all stripes decoded id=%llu pts=%lld frame=%llu",
                                       (unsigned long long)p.id, (long long)pts, (unsigned long long)input.frameId);
                        }
                        for (const int stale : p.videos) {
                            ++discarded;
                            p.graphMarks.add(StreamFrameGraph::DecoderSkipped, p.videoSlots[stale].pts, generation);
                        }
                        p.videos.clear();
                    }
                    if (!p.presenting && !p.liveWarmup) {
                        p.presenting = true;
                        if (!low) p.clockAt = readyAt;
                    }
                    if (pts > p.lastShownPts) {
                        auto& ready = p.videoSlots[stripeSlot];
                        ready.pts = pts; ready.readyAt = readyAt;
                        ready.tag = {input.frameId, stream_frame_kind_from_keys(keyStripes, f.stripes)};
                        ready.generation = generation; ready.latency = timed ? timing : stream_latency_sample{};
                        ready.revision = revision; ready.rotation = f.rotation;
                        ready.decoder = stripeStatus;
                        p.warmupFrame(f, stripeStatus, frameWork);
                        if (timed) ready.latency.prepared = stream_latency_now();
                        p.videos.push_back(stripeSlot); ++decoded; frameReady = true;
                    } else {
                        ++discarded; ++p.discarded;
                        p.graphMarks.add(StreamFrameGraph::DecoderSkipped, pts, generation);
                    }
                }
                if (last) { p.converting = stripeSlot = -1; nextStripe = 0; }
            }
            p.notify(); if (frameReady) queueVideoUpdate();
            continue;
        }
        if (haveInput) {
            worked = true;
            if (revision != input.format.revision) {
                frameWork = 0;
                decoder.reset(); converter.reset(); revision = input.format.revision; eosSent = false; progressAt = nowUs();
                sentInfo = {};
                std::lock_guard<std::mutex> guard(p.lock);
                if (generation != p.videoGeneration) continue;
                p.videos.clear(); p.videoReady = false; p.videoRevision = revision; p.videoLag = {};
                p.decoderLead = 0; p.framePeriod = 33333; p.lastInputPts = p.lastDecodedPts = -1;
            }
            format = input.format;
            const uint8_t* data = reinterpret_cast<const uint8_t*>(input.data.constData());
            const uint8_t* configuration = nullptr; size_t size = (size_t)input.data.size(), configurationSize = 0;
            if ((input.flags & STREAM_MEDIA_KEY) &&
                stream_media_key_parse(data, size, &configuration, &configurationSize, &data, &size) != STREAM_OK) {
                fail(text("Stream video decoder failed")); continue;
            }
            if (!decoder) {
                if (!(input.flags & STREAM_MEDIA_KEY)) {
                    DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "desktop video waiting KEY id=%llu revision=%u pts=%llu",
                        (unsigned long long)p.id, revision, (unsigned long long)input.pts);
                    { std::lock_guard<std::mutex> guard(p.lock); p.videoBusy = false; }
                    p.notify(); continue;
                }
                int64_t openingAt = nowUs();
                const int result = decoder.open(&device, p.id, format, configuration, configurationSize);
                if (result < 0) {
                    DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "desktop decoder open id=%llu codec=%u result=%d",
                        (unsigned long long)p.id, format.video_codec, result);
                    fail(text("Stream video decoder failed")); continue;
                }
                p.firstInputAt = nowUs();
                DEBUG_INFO(DEBUG_CATEGORY_STREAM,
                    "desktop decoder id=%llu codec=%u config=%zu open_us=%lld key_pts=%llu",
                    (unsigned long long)p.id, format.video_codec, configurationSize,
                    (long long)(p.firstInputAt - openingAt), (unsigned long long)input.pts);
            }
            if (av_new_packet(packet, (int)size) < 0) { fail(text("Stream decoder allocation failed")); continue; }
            std::memcpy(packet->data, data, size); packet->pts = packet->dts = (int64_t)input.pts;
            packetInfo = {{input.frameId, input.flags & STREAM_MEDIA_KEY ? STREAM_FRAME_KEY : STREAM_FRAME_DELTA},
                          latencySample(input, generation), stripeTrace(input), format.rotation};
            if (!p.lowLatency()) packetInfo.timing.source = {};
        }
        if (canFeed && decoder && (packet->size || (ending && !eosSent))) {
            int64_t at = nowUs(); int result = decoder.send(packet->size ? packet : nullptr); codecTime(at);
            { std::lock_guard<std::mutex> guard(p.lock); if (generation != p.videoGeneration) continue; }
            if (result == 0) {
                worked = true;
                {
                    std::lock_guard<std::mutex> guard(p.lock);
                    if (generation != p.videoGeneration) continue;
                    if (packet->size) {
                        if (p.lastInputPts >= 0) p.framePeriod = std::clamp<int64_t>(packet->pts - p.lastInputPts, 1, 1000000);
                        p.lastInputPts = packet->pts;
                        packetInfo.timing.decode_begin = at;
                        sentInfo[infoSlot++ % sentInfo.size()] = packetInfo;
                        packetInfo = {};
                    } else eosSent = true;
                    p.warmupOutputPending = p.liveWarmup;
                    p.videoBusy = false;
                }
                av_packet_unref(packet); p.notify();
            } else if (result != AVERROR(EAGAIN)) {
                DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "desktop decoder input id=%llu result=%d bytes=%d",
                    (unsigned long long)p.id, result, packet->size);
                if (!recoverGpu(decoder, "send", result)) fail(text("Stream video decoder failed"));
                continue;
            }
        }
        if (ending && !decoder && !packet->size) {
            if (stripeSlot >= 0) DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "desktop discarded partial frame=%llu at END next_stripe=%u",
                (unsigned long long)assemblingFrame, nextStripe);
            { std::lock_guard<std::mutex> guard(p.lock); if (generation != p.videoGeneration) continue;
              p.videoEnded = true; p.converting = stripeSlot = -1; }
            p.notify(); continue;
        }
        int64_t now = nowUs();
        if (!space) progressAt = now;
        if (now - reportAt >= 1000000) {
            DEBUG_TRACE(DEBUG_CATEGORY_VIDEO,
                "desktop video worker id=%llu interval_us=%lld decoded=%llu discarded=%llu codec_us=%lld/%lld convert_us=%lld/%lld",
                (unsigned long long)p.id, (long long)(now - reportAt), (unsigned long long)decoded,
                (unsigned long long)discarded, (long long)codecTotal, (long long)codecMax, (long long)convertTotal, (long long)convertMax);
            reportAt = now; codecTotal = codecMax = convertTotal = convertMax = 0;
        }
        if (space && decoder && (packet->size || ending) && now - progressAt > 10000000) {
            if (!recoverGpu(decoder, "stall", AVERROR(ETIMEDOUT))) fail(text("Stream video decoder failed"));
            continue;
        }
        if (worked) continue;
        std::unique_lock<std::mutex> guard(p.wakeLock);
        p.wake.wait_for(guard, std::chrono::milliseconds(50), [&] { return !p.running || p.failed || p.wakeVersion != version; });
    }
    { std::lock_guard<std::mutex> guard(p.lock); p.converting = -1; }
    av_frame_free(&frame); av_packet_free(&packet);
    DEBUG_INFO(DEBUG_CATEGORY_STREAM, "desktop video worker released id=%llu", (unsigned long long)p.id);
#endif
}
