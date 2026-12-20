#include "video_controls.h"
#include "video_cache_policy.h"
#include "video_compressor.h"
#include "videoplayer_engine.h"
#include "video_preview.h"
#include "../../cgathui_common/mp3/mp3_audio_curve.h"
#include "chat_icons.h"
#include "debug_config.h"

#include <QApplication>
#include <QButtonGroup>
#include <QKeyEvent>
#include <QMenu>
#include <QMouseEvent>
#include <QPushButton>
#include <QPaintEvent>
#include <QScreen>
#include <QSlider>
#include <QSignalBlocker>
#include <QWheelEvent>
#include <cmath>
#include <utility>

namespace {
constexpr int ticksHeight = 23; // Риски кадров и секунд.
constexpr int rulerHeight = ticksHeight + 12; // Ниже рисок — отдельная дорожка меток джога.
constexpr int rateWidth = 714; // Полная ширина блока джога и регулятора скорости.
constexpr int rateHeight = rulerHeight + 26;
constexpr int bookmarkHeight = 16; // Зона двойного щелчка под основной шкалой.
constexpr int railOffset = bookmarkHeight + 4; // От оси перемотки до низа videoSeek.
constexpr int compactWidth = 750; // До этой ширины сохраняем компактные интервалы кнопок и подписи рядом с громкостью.
constexpr double framePitch = 8.; // Шаг рисок и расстояние перетаскивания на один оригинал.

QString label(const char* text) { return QCoreApplication::translate("ChatGui", text); }

int railPad(int width, bool mini, bool full) {
    return mini ? 13 : width <= 563 ? 15 : full ? qBound(24, qRound(width * .03), 60) : 25;
}

QColor brand(const QPalette& palette) {
    const auto link = palette.link().color();
    return link.green() > link.blue() ? QColor("#66e5c7") : QColor("#70adff");
}

QFont fontSize(QFont font, int pixels, QFont::Weight weight = QFont::Normal) {
    font.setPixelSize(pixels); font.setWeight(weight);
    return font;
}

// Резервируем место и под приблизительный номер, чтобы при уточнении кадра ползунок не менял размер.
int frameLabelWidth(const QFontMetrics& fm, int durationMs) {
    const int digits = QString::number(durationMs).size();
    return fm.horizontalAdvance(QStringLiteral("≈#") + QString(digits, QLatin1Char('0')));
}

void fade(QVariantAnimation& animation, bool show, int ms) {
    const auto end = show ? 1. : 0.;
    if (animation.endValue().isValid() && animation.endValue().toReal() == end) return;
    animation.stop();
    animation.setStartValue(animation.currentValue().toReal());
    animation.setEndValue(end);
    animation.setEasingCurve(QEasingCurve::InOutQuad);
    animation.setDuration(ms);
    animation.start();
}

void playIcon(QPainter& p, bool playing, QColor ink) {
    if (!playing) { VideoPreview::triangle(p, {}, 9., ink); return; }
    p.setPen(Qt::NoPen); p.setBrush(ink);
    for (int x : {-7, 2}) p.drawRoundedRect(QRectF(x, -8, 5, 16), 1.4, 1.4);
}
// QMenu сохраняет клавиатурную навигацию и захват мыши, для отрисовки берём его реальные области действий.
class PlayerMenu final : public QMenu {
public:
    explicit PlayerMenu(QWidget* parent) : QMenu(parent) {
        setAttribute(Qt::WA_TranslucentBackground);
        setStyleSheet("QMenu{background:transparent;border:none;padding:7px;min-width:136px;}"
                      "QMenu::item{padding:7px 34px 7px 11px;font-size:13px;}");
        m_appear.setStartValue(0.); m_appear.setEndValue(1.);
        m_appear.setDuration(150); m_appear.setEasingCurve(QEasingCurve::OutQuad);
        connect(&m_appear, &QVariantAnimation::valueChanged, this, [this] { update(); });
        connect(this, &QMenu::aboutToShow, this, [this] { m_appear.stop(); m_appear.start(); });
    }
protected:
    void paintEvent(QPaintEvent*) override {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        const auto phase = m_appear.currentValue().toReal();
        p.setOpacity(phase); p.translate(0, 5 * (1 - phase));
        p.setPen(QPen(QColor(255, 255, 255, 37), 1)); p.setBrush(QColor(16, 25, 40, 249));
        p.drawRoundedRect(QRectF(rect()).adjusted(.5, .5, -.5, -.5), 14, 14);
        for (auto* action : actions()) {
            auto box = actionGeometry(action);
            box.setLeft(7);
            box.setRight(width() - 8);
            p.setPen(Qt::NoPen);
            if (action == activeAction() || action->isChecked()) {
                p.setBrush(QColor(138, 170, 234, action == activeAction() ? 47 : 31));
                p.drawRoundedRect(box, 9, 9);
            }
            const auto ink = action->isChecked() ? brand(palette()) : action->isEnabled() ? QColor(Qt::white) : QColor("#a9bad1");
            if (action->isChecked()) ChatStyle::drawIcon(p, QRectF(box.right() - 26, box.center().y() - 8, 16, 16), ChatStyle::Check, ink);
            p.setPen(ink); p.setFont(fontSize(font(), action->isEnabled() ? 13 : 12));
            p.drawText(box.adjusted(11, 0, -6, 0), Qt::AlignLeft | Qt::AlignVCenter, action->text());
        }
    }
private:
    QVariantAnimation m_appear;
};
} // namespace

class VideoControls::Button final : public QPushButton {
public:
    explicit Button(VideoControls* owner) : QPushButton(owner) {
        setCursor(Qt::PointingHandCursor);
        setFocusPolicy(Qt::TabFocus); setMouseTracking(true);
        installEventFilter(owner);
        connect(&hover, &QVariantAnimation::valueChanged, this, [this, owner] { owner->refresh(geometry().adjusted(-2, -2, 2, 2)); });
    }
    QVariantAnimation hover;
    void describe(const QString& text, const QString& key = {}) {
        setAccessibleName(text);
        setToolTip(key.isEmpty() ? text : text + QStringLiteral(" · ") + key);
    }
    void paintEvent(QPaintEvent*) override {} // Кнопки рисуются вместе с градиентом родителя.
};

class VideoControls::Slider final : public QSlider {
public:
    explicit Slider(VideoControls* owner, int inset = 0) : QSlider(Qt::Horizontal, owner), inset(inset) {
        setCursor(Qt::PointingHandCursor); setFocusPolicy(Qt::TabFocus);
        setMouseTracking(true); installEventFilter(owner);
        connect(&hover, &QVariantAnimation::valueChanged, owner, [owner] { owner->refresh(); });
    }
    QVariantAnimation hover;
    const int inset;
    qreal pointer = 0; // Доля шкалы под мышью, включая наведение без нажатия.
    void paintEvent(QPaintEvent*) override {}
    void track(QMouseEvent* e) {
        pointer = qBound(0., double(e->pos().x() - inset) / qMax(1, width() - 1 - inset * 2), 1.);
        if (isSliderDown()) {
            int value = minimum() + qRound(pointer * (maximum() - minimum()));
            if (minimum() < 0) { // Притяжение только для мыши. Стрелки по-прежнему дают шаг 0,01×.
                for (int target : {0, 100}) {
                    if (qAbs(value - target) > 5) continue;
                    DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "Video rate: snap %.2fx to %.2fx", value / 100., target / 100.);
                    value = target;
                    break;
                }
            }
            setValue(value);
        }
        if (!inset) static_cast<VideoControls*>(parentWidget())->loadPreview(false);
        static_cast<VideoControls*>(parentWidget())->refresh();
    }
    void mousePressEvent(QMouseEvent* e) override {
        if (e->button() != Qt::LeftButton) return;
        setSliderDown(true);
        track(e);
        // Щелчок по прежнему значению тоже завершает выбег, хотя valueChanged не приходит.
        auto* owner = static_cast<VideoControls*>(parentWidget());
        if (this == owner->m_rate && owner->m_engine->speed() != value() / 100.f) owner->m_engine->setSlowRate(value() / 100.f);
    }
    void mouseMoveEvent(QMouseEvent* e) override {
        if (minimum() < 0) setCursor(!isSliderDown() && e->pos().y() < rulerHeight ? Qt::SizeHorCursor : Qt::PointingHandCursor);
        track(e);
    }
    void mouseReleaseEvent(QMouseEvent* e) override {
        if (isSliderDown() && e->button() == Qt::LeftButton) {
            track(e); setSliderDown(false);
            if (!underMouse()) fade(hover, false, 170);
        }
    }
};

VideoControls::VideoControls(VideoPlayerEngine* engine, QWidget* parent)
    : QWidget(parent), m_engine(engine), m_seek(new Slider(this)), m_volume(new Slider(this, 8)),
      m_rate(new Slider(this, 47)), m_menu(new PlayerMenu(this)), m_compressor(new PlayerMenu(m_menu)) {
    m_reserveTimer.setSingleShot(true);
    connect(&m_reserveTimer, &QTimer::timeout, this, [this] {
        if (!m_index || !m_rate->isVisible()) return;
        const bool idle = m_reserveTimer.interval() > 250;
        m_index->reserve(m_reserveAt, m_reserveAt, idle ? 30 : 5);
        if (!idle) m_reserveTimer.start(1250);
    });
    setObjectName("videoControls");
    setMouseTracking(true);
    const char* names[] = {"save", "close", "restore", "sound", "previous", "frameBack", "toggle", "frameForward", "next",
                           "slomo", "slowStretch", "slowScratch", "slowRepeat", "speed", "mini", "fullscreen", "dockControls", "playerSettings", "retryVideo", "skipVideo"};
    static_assert(sizeof(names) / sizeof(*names) == Count);
    for (int i = 0; i < Count; ++i) {
        auto* button = m_buttons[i] = new Button(this);
        button->setObjectName(QString::fromLatin1(names[i]));
        connect(button, &QPushButton::clicked, this, &VideoControls::activity);
        connect(button, &QPushButton::pressed, this, [this] { if (m_surface) refresh(); });
        connect(button, &QPushButton::released, this, [this] { if (m_surface) refresh(); });
    }
    m_buttons[Save]->describe(label("Save file"));
    m_buttons[Close]->describe(label("Close"), "Esc");
    m_buttons[Restore]->describe(label("Restore"), "P");
    m_buttons[Retry]->describe(label("Retry"));
    m_buttons[Skip]->describe(label("Skip"));
    connect(m_buttons[Retry], &QPushButton::clicked, this, &VideoControls::retryRequested);
    connect(m_buttons[Skip], &QPushButton::clicked, this, &VideoControls::skipRequested);
    m_buttons[Previous]->describe(label("Previous video"));
    m_buttons[Next]->describe(label("Next video"));
    m_buttons[FrameBack]->describe(label("Previous frame"), "Shift+←");
    m_buttons[FrameForward]->describe(label("Next frame"), "Shift+→");
    for (auto action : {FrameBack, FrameForward}) {
        auto* button = m_buttons[action];
        button->setAutoRepeat(true);
        button->setAutoRepeatDelay(320);
        button->setAutoRepeatInterval(40);
        connect(button, &QPushButton::clicked, this, [this, action] { m_engine->stepFrame(action == FrameBack ? -1 : 1); });
    }
    m_buttons[Slow]->describe(QStringLiteral("SloMo · −3× … +3×"));
    m_buttons[Slow]->setCheckable(true);
    m_buttons[Dock]->setCheckable(true);
    m_buttons[Dock]->describe(label("Show video above controls"));
    connect(m_buttons[Dock], &QPushButton::toggled, this, [this](bool dock) {
        m_buttons[Dock]->describe(dock ? label("Overlay controls on video") : label("Show video above controls"));
        layoutControls();
        refresh();
        DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "Video controls: placement=%s reserved=%dpx", dock ? "below" : "overlay", m_reservedHeight);
    });
    m_buttons[Speed]->describe(label("Playback speed"));
    m_buttons[Mini]->describe(label("Mini player"), "P");
    connect(m_buttons[Save], &QPushButton::clicked, this, &VideoControls::saveRequested);
    connect(m_buttons[Close], &QPushButton::clicked, this, &VideoControls::closeRequested);
    connect(m_buttons[Restore], &QPushButton::clicked, this, &VideoControls::miniRequested);
    connect(m_buttons[Mini], &QPushButton::clicked, this, &VideoControls::miniRequested);
    connect(m_buttons[Full], &QPushButton::clicked, this, &VideoControls::fullscreenRequested);
    connect(m_buttons[Sound], &QPushButton::clicked, this, &VideoControls::mute);
    connect(m_buttons[Toggle], &QPushButton::clicked, this, [this] { togglePlay(false); });
    m_notice.setSingleShot(true);
    connect(&m_notice, &QTimer::timeout, this, [this] { m_navigation.clear(); refresh(); });
    connect(m_buttons[Previous], &QPushButton::clicked, this, [this] { adjacentVideo(false); });
    connect(m_buttons[Next], &QPushButton::clicked, this, [this] { adjacentVideo(true); });
    m_rate->setObjectName("slowRate");
    m_rate->setAccessibleName(QStringLiteral("SloMo"));
    m_rate->setRange(-300, 300);
    m_rate->setPageStep(25);
    m_rate->hide();
    connect(m_buttons[Slow], &QPushButton::clicked, this, [this](bool on) {
        setPlaybackMode(on, false);
    });
    connect(m_rate, &QSlider::valueChanged, this, [this](int value) {
        m_engine->setSlowRate(value / 100.f);
        emit activity();
    });
    auto* modes = new QButtonGroup(this);
    const auto addMode = [this, modes](Action action, VideoAudioMode mode, const QString& title) {
        auto* button = m_buttons[action];
        button->describe(title);
        button->setCheckable(true);
        modes->addButton(button, int(mode));
        button->setChecked(m_engine->slowAudio() == mode);
        connect(button, &QPushButton::clicked, this, [this, mode] { m_engine->setSlowAudio(mode); });
    };
    addMode(Stretch, VideoAudioMode::Stretch, QStringLiteral("PaulStretch"));
    addMode(Scratch, VideoAudioMode::Scratch, QStringLiteral("DJ Scratch"));
    addMode(Repeat, VideoAudioMode::Repeat, label("Repeat fragment"));
    connect(engine, &VideoPlayerEngine::slowAudioChanged, this, [this, modes] {
        modes->button(int(m_engine->slowAudio()))->setChecked(true);
        refresh(m_buttons[Stretch]->geometry().united(m_buttons[Repeat]->geometry()));
    });
    m_buttons[Settings]->describe(label("Settings"));
    m_compressor->addAction(label("Maximum gain"))->setEnabled(false);
    for (const int db : VideoCompressor::Options) {
        auto* option = m_compressor->addAction(db ? label("%1 dB").arg(db) : label("Off"));
        option->setCheckable(true);
        option->setData(db);
        connect(option, &QAction::triggered, this, [engine, db] { engine->setCompressorDb(db); });
    }
    const auto showGain = [this](int db) {
        for (auto* option : m_compressor->actions()) {
            if (!option->isCheckable()) continue;
            option->setChecked(option->data().toInt() == db);
            if (option->isChecked()) m_compressor->setTitle(label("Audio compressor · %1").arg(option->text()) + QStringLiteral("  ›"));
        }
    };
    connect(engine, &VideoPlayerEngine::compressorChanged, this, showGain);
    connect(m_compressor, &QMenu::aboutToShow, this, [showGain, engine] { showGain(engine->compressorDb()); });
    showGain(engine->compressorDb());
    for (auto action : {Speed, Settings})
        connect(m_buttons[action], &QPushButton::clicked, this, [this, action] { showMenu(action); });
    connect(m_menu, &QMenu::aboutToHide, this, [this] { refresh(); emit activity(); });

    m_seek->setObjectName("videoSeek"); m_seek->setAccessibleName(label("Seek"));
    m_volume->setObjectName("videoVolume"); m_volume->setAccessibleName(label("Volume"));
    m_volume->setRange(0, 100);
    m_volume->setValue(qRound(100. * std::log1p(99. * m_engine->volume()) / Mp3GainLogRange));
    if (m_volume->value()) m_previousVolume = m_volume->value();
    connect(m_volume, &QSlider::actionTriggered, this, &VideoControls::activity);
    connect(m_volume, &QSlider::valueChanged, this, [this](int value) {
        if (value) m_previousVolume = value;
        const float gain = mp3VolumeGain(value);
        m_engine->setMix(gain, m_engine->speed());
        if (m_volume->isSliderDown()) DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "Video volume: dragging percent=%d gain=%.6f", value, gain);
        else DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "Video volume: percent=%d gain=%.6f", value, gain);
        syncButtons();
    });
    connect(m_volume, &QSlider::sliderReleased, this, [this] {
        DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "Video volume: mouse released percent=%d gain=%.6f", volumePercent(), m_engine->volume());
    });
    connect(engine, &VideoPlayerEngine::frameCacheChanged, this, [this] {
        if (isVisible()) refresh(m_seek->geometry());
        if (m_rate->isVisible()) updateRuler();
    });
    connect(engine, &VideoPlayerEngine::framePresented, this, [this] {
        if (m_jogPaint.isActive() || (m_engine->motion() == VideoPlayerEngine::Native && m_engine->state() == VideoPlayerEngine::Playing))
            syncPosition();
        const auto pts = m_engine->originalPts();
        if (pts != -1 && m_shownPts != pts) {
            m_shownPts = pts;
            if (isVisible()) refreshTime();
        }
        if (m_rate->isVisible() && (m_engine->state() == VideoPlayerEngine::Paused || m_engine->speed() == 0)) refresh(m_rate->geometry());
        if (!m_seek->isSliderDown()) m_scrubFrame = {};
    });
    connect(engine, &VideoPlayerEngine::previewReady, this, [this](qint64 pos, qint64 pts, const QImage& image) {
        if (!m_index || pos != qRound64(m_seek->pointer * m_seek->maximum())) return;
        if (image.isNull()) {
            m_cachedPreview = -1;
            m_index->request(pos);
            return;
        }
        m_cachedPreview = pos;
        showPreview(pos, pts, image, false, true);
    });
    connect(m_seek, &QSlider::sliderPressed, this, [this] {
        m_resume = m_engine->state() == VideoPlayerEngine::Playing;
        if (m_resume) m_engine->pause();
    });
    connect(m_seek, &QSlider::sliderReleased, this, [this] {
        if (m_seek->maximum()) m_engine->seekMs(m_seek->value());
        if (m_resume) m_engine->play();
        m_resume = false;
        emit activity();
    });
    connect(m_seek, &QSlider::actionTriggered, this, [this] {
        if (!m_seek->isSliderDown() && m_seek->maximum()) m_engine->seekMs(m_seek->sliderPosition());
    });
    connect(engine, &VideoPlayerEngine::opened, this, [this](int, int, qint64 duration, bool) {
        m_seek->setRange(0, int(qBound(qint64(0), duration, qint64(INT_MAX))));
    });
    connect(m_seek, &QSlider::rangeChanged, this, [this] { layoutVolume(); refreshTime(); });
    // Объединяем движения мыши с показом кадра. Если оригинал тот же или ещё декодируется,
    // через одну развёртку двигаем шкалу независимо от видео.
    m_jogPaint.setSingleShot(true);
    m_jogPaint.setTimerType(Qt::PreciseTimer);
    connect(&m_jogPaint, &QTimer::timeout, this, &VideoControls::syncPosition);
    connect(engine, &VideoPlayerEngine::positionChanged, this, [this] {
        // При обычном воспроизведении шкалу уже обновляет framePresented. На длинном кадре
        // оставляем обновление каждые 100 мс, при seek (PTS сброшен) показываем позицию сразу.
        if (m_engine->motion() == VideoPlayerEngine::Native && m_engine->state() == VideoPlayerEngine::Playing
            && m_engine->originalPts() != -1 && qAbs(m_engine->positionMs() - m_seek->value()) < 100) return;
        if (!m_engine->jogHeld()) syncPosition();
        else if (!m_jogPaint.isActive()) {
            const auto hz = screen()->refreshRate();
            m_jogPaint.start(qMax(1, qRound(1000. / (hz > 0 ? hz : 60.))));
        }
    });
    connect(engine, &VideoPlayerEngine::stateChanged, this, &VideoControls::syncButtons);
    connect(engine, &VideoPlayerEngine::speedChanged, this, [this] {
        if (!m_engine->jogHeld()) syncButtons();
    });
    connect(engine, &VideoPlayerEngine::error, this, [this](const QString& text) { m_error = text; refresh(); });
    connect(&m_flash, &QVariantAnimation::valueChanged, this, [this] { refresh(); });
    m_previewTimer.setSingleShot(true);
    connect(&m_previewTimer, &QTimer::timeout, this, [this] { loadPreview(true); });
    syncButtons();
}

void VideoControls::stopPreview() {
    m_previewTimer.stop();
    m_reserveTimer.stop();
    m_reserveAt = -1;
    delete m_index;
    m_index = nullptr;
    m_keys.clear();
    m_fps.clear();
    m_frames = {};
    m_rulerGap.invalidate();
    m_frameRequest = 0;
    m_frameErrorAt = -1;
    m_thumbnail = {}; m_scrubFrame = {};
    m_thumbnailPts = m_cachedPreview = -1;
    m_shownPts = m_scrubPts = VideoFrameMarks::None;
    m_hoverTime = -1;
    m_seekWheel = 0;
}

VideoFrameMarks::Number VideoControls::currentFrameNumber() const {
    if (!m_index) return {};
    return m_index->frameMarks()->frameNumber(m_scrubFrame.isNull() ? m_shownPts : m_scrubPts);
}

std::shared_ptr<VideoFrameMarks> VideoControls::reset(const QString& path, const VideoOrigin& source) {
    stopPreview();
    setBookmarks({});
    emit bookmarkFile(path);
    m_chatVideo = source && !source->messageKey.isEmpty();
    m_notice.stop(); m_navigation.clear(); m_target.reset(); m_downloadPercent = -1; m_failed = false;
    m_localJog = false;
    m_resume = false; m_error.clear(); m_menu->hide();
    const int width = parentWidget()->width();
    m_index = new VideoSeek(path, width - 2 * railPad(width, m_mini, parentWidget()->isFullScreen()), this);
    connect(m_index, &VideoSeek::sourceRate, this, [this, index = QPointer<VideoSeek>(m_index)](double fps) {
        if (!index || index != m_index) return;
        const auto hundredths = qRound64(fps * 100);
        const int digits = hundredths % 10 ? 2 : hundredths % 100 ? 1 : 0;
        m_fps = hundredths ? locale().toString(fps, 'f', digits) : "<" + locale().toString(0.01, 'f', 2);
        refresh();
    });
    connect(m_index, &VideoSeek::keyMapReady, this, [this, index = QPointer<VideoSeek>(m_index)](const QByteArray& map) {
        if (index && index == m_index) m_keys = map;
    });
    connect(m_index, &VideoSeek::indexed, this, [this] { refresh(); });
    connect(m_index, &VideoSeek::ready, this, [this, index = QPointer<VideoSeek>(m_index)](qint64 pos, qint64 pts, const QImage& image, bool exact) {
        if (!index || index != m_index) return;
        if (pos != m_cachedPreview) showPreview(pos, pts, image, exact, false);
    });
    connect(m_index, &VideoSeek::framesReady, this, [this, index = QPointer<VideoSeek>(m_index)](quint64 serial, const VideoFrameWindow& frames) {
        if (!index || index != m_index || serial != m_frameRequest) return;
        m_frameRequest = 0;
        if (frames.marks.isEmpty()) {
            m_frameErrorAt = m_frameTarget;
            DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "Video ruler: index unavailable target=%lldms shown=%.1fms",
                       (long long)m_frameTarget, m_engine->presentationMs());
            return;
        }
        m_frames = frames;
        m_frameErrorAt = -1;
        updateRuler();
    });
    m_index->start(QThread::LowPriority);
    m_author = source ? source->author : QString();
    m_avatar = source ? source->avatar : QPixmap();
    m_date = source ? source->date : QString();
    m_seek->setRange(0, 0);
    syncButtons();
    return m_index->frameMarks();
}

void VideoControls::syncPosition() {
    m_jogPaint.stop();
    if (m_engine->jogHeld()) refresh(m_buttons[Speed]->geometry());
    if (!m_seek->isSliderDown()) m_seek->setValue(int(qMin<qint64>(m_engine->positionMs(), INT_MAX)));
    if (m_rate->isVisible()) updateRuler();
    if (isVisible()) {
        refresh(QRect(0, m_seek->y() - 1, width(), m_seek->height() + 2));
        refreshTime();
    }
}

void VideoControls::refreshTime() {
    const int left = m_buttons[Sound]->geometry().right();
    const int right = (m_buttons[Previous]->isHidden() ? m_buttons[FrameBack] : m_buttons[Previous])->x();
    if (right > left) refresh(QRect(left, m_bar - 20, right - left, 40));
}

void VideoControls::syncButtons() {
    const bool slow = m_engine->motion() == VideoPlayerEngine::Slow;
    m_buttons[Slow]->setChecked(slow);
    if (slow) {
        const QSignalBlocker block(m_rate);
        m_rate->setValue(qRound(m_engine->sliderRate() * 100));
    }
    m_buttons[Toggle]->describe(m_engine->playRequested() ? label("Pause") : label("Play"), label("Space"));
    m_buttons[Full]->describe(m_full ? label("Exit full screen") : label("Full screen"), "F");
    m_buttons[Sound]->describe(m_volume->value() ? label("Mute") : label("Unmute"), "M");
    refresh();
}

void VideoControls::project(bool mini, bool full, qreal alpha, qreal slide, qreal radius, bool interactive, bool layer) {
    if (m_full != full) { m_full = full; syncButtons(); }
    m_mini = mini; m_alpha = alpha; m_slide = slide; m_radius = radius;
    setAttribute(Qt::WA_TransparentForMouseEvents, !interactive);
    // При движении панели на GPU достаточно геометрии, дочерние QWidget до конца перехода не принимают ввод.
    setVisible(alpha > 0 && !layer);
    if (!interactive && m_menu->isVisible()) m_menu->hide();
    if (!interactive && !m_seek->isSliderDown()) fade(m_seek->hover, false, 170);
    if (alpha > 0 || layer) layoutControls();
    if (alpha > 0) refresh();
}

void VideoControls::setIndexWidth(int width, bool mini, bool full) {
    if (m_index) m_index->setScaleWidth(width - 2 * railPad(width, mini, full));
}

void VideoControls::layoutControls() {
    const bool narrow = width() <= 563, compact = width() <= compactWidth;
    const bool low = height() < 230;
    const int size = m_mini ? 32 : narrow || low ? 33 : 38;
    m_pad = railPad(width(), m_mini, m_full);
    m_top = low ? 5 : m_mini ? 10 : compact ? 13 : m_full ? qMax(24, qRound(height() * .035)) : 21;
    const int padBottom = low ? 4 : m_mini || narrow ? 5 : 7;
    const bool slow = m_engine->motion() == VideoPlayerEngine::Slow;
    const int available = width() - 2 * m_pad;
    // Оставляем место громкости, времени, транспорту и правой группе кнопок.
    constexpr int rowGap = 17;
    const bool inlineJog = slow && !m_mini && available >= 840 + rowGap + rateWidth;
    if (m_inlineJog != inlineJog) {
        m_inlineJog = inlineJog;
        DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "Video controls: jog inline=%d available=%dpx", m_inlineJog, available);
    }
    const int barHeight = inlineJog ? rateHeight : m_mini ? 36 : narrow || low ? 40 : compact ? 46 : 52;
    const int railHeight = railOffset + (m_mini || narrow || low ? 8 : 12);
    const int railGap = compact || low ? 1 : 6;
    m_area = (m_mini ? 35 : narrow ? 42 : 73) + railHeight + railGap + barHeight + padBottom;
    const int shift = qRound(m_slide * m_area);
    m_bar = height() - padBottom - barHeight / 2 + shift;
    m_bottom = height() - m_area + shift;
    const int left = m_pad - (m_mini ? 4 : 6);
    auto place = [&](Action a, int x, int y, bool show = true, int w = 0, int h = 0) {
        m_buttons[a]->setVisible(show);
        if (show) m_buttons[a]->setGeometry(x, y, w ? w : size, h ? h : size);
    };
    // В 320 px оставляем место для FPS, четырёх верхних кнопок, SloMo и трёх режимов звука.
    const bool tight = slow && width() < 420;
    const int topGap = tight || width() < 350 ? 3 : 7;
    const int slowWidth = tight ? 52 : 62;
    constexpr int fpsSpace = 32 + 7, minCell = 26, maxCell = 40;
    const int topSpace = available - fpsSpace - slowWidth - 5 * topGap;
    const int topSize = tight ? qBound(minCell, (topSpace - 3 * minCell) / 4, size) : size;
    const int close = width() - (m_mini ? 10 : m_pad) - topSize;
    place(Close, close, m_top, true, topSize, topSize);
    place(Save, close - topSize - topGap, m_top, !m_mini, topSize, topSize);
    place(Restore, close - topSize - 4, m_top, m_mini, topSize, topSize);
    const int y = m_bar - size / 2;
    const int toggle = m_mini ? 35 : narrow || low ? 36 : compact ? 40 : 46;
    const int buttonWidth = inlineJog ? width() - rateWidth - rowGap : width();
    const int middle = buttonWidth / 2, gap = compact ? 5 : 17;
    const int right = width() - left - size;
    const bool skip = m_chatVideo && !m_mini && width() >= 380;
    place(Toggle, middle - toggle / 2, m_bar - toggle / 2, true, toggle, toggle);
    place(FrameBack, middle - toggle / 2 - size - gap, y);
    place(FrameForward, middle + (toggle + 1) / 2 + gap, y);
    place(Previous, m_buttons[FrameBack]->x() - size - gap, y, skip);
    place(Next, m_buttons[FrameForward]->x() + size + gap, y, skip);
    const int actionY = qMin(height() / 2 + 8, y - 36);
    place(Retry, width() / 2 - 115, actionY, m_failed, 110, 30);
    place(Skip, width() / 2 + 5, actionY, m_failed, 110, 30);
    place(Full, right, y);
    place(Mini, right - size - (compact ? 3 : 7), y, !m_mini && !narrow);
    const int sizeLeft = narrow || m_mini ? right : m_buttons[Mini]->x();
    const int jogWidth = qMin(rateWidth, available);
    const int jogLeft = inlineJog ? sizeLeft - rowGap - jogWidth : (width() - jogWidth) / 2;
    const int speedRight = inlineJog ? jogLeft - rowGap : sizeLeft - (compact ? 3 : 7);
    place(Speed, speedRight - 50, y, !m_mini || slow, 50);
    // Учитываем всю группу и до включения SloMo, чтобы кнопка не прыгала между рядами.
    const int cell = tight ? qBound(minCell, (topSpace - 4 * topSize) / 3, maxCell) : maxCell;
    const int audioLeft = m_buttons[Speed]->x() - slowWidth - 6 - 3 * cell - 7;
    const bool top = m_mini || !skip || audioLeft <= m_buttons[Next]->geometry().right() + 6;
    const auto* before = m_buttons[m_mini ? Restore : Save];
    const int rowY = top ? m_top : y, rowSize = top ? topSize : size;
    const int slowX = (top ? before->x() : m_buttons[Speed]->x()) - slowWidth - (tight ? topGap : 6);
    place(Slow, slowX, rowY, true, slowWidth, rowSize);
    const int h = qMin(cell, qMin(rowSize, compact || m_mini ? 32 : 36));
    const int modesLeft = slowX - 3 * cell - (top ? topGap : 7);
    for (auto action : {Stretch, Scratch, Repeat})
        place(action, modesLeft + (action - Stretch) * cell, rowY + (rowSize - h) / 2, slow, cell, h);
    const int settingsRight = top ? (slow ? modesLeft : slowX) : before->x();
    place(Settings, settingsRight - topSize - topGap, m_top, true, topSize, topSize);
    place(Dock, m_buttons[Settings]->x() - topSize - topGap, m_top, true, topSize, topSize);
    place(Sound, left, y);
    m_seek->setGeometry(m_pad, m_bar - barHeight / 2 - railGap - railHeight, width() - 2 * m_pad, railHeight);
    const int jogTop = inlineJog ? m_bar - rateHeight / 2 : m_seek->y() - rateHeight - 4;
    m_rate->setGeometry(jogLeft, jogTop, jogWidth, rateHeight);
    m_rate->setVisible(slow);
    if (slow) updateRuler();
    else if (m_index && m_reserveAt >= 0) {
        m_reserveTimer.stop();
        m_reserveAt = -1;
        m_rulerGap.invalidate();
        m_index->reserve(0, 0, 0);
        if (m_frameRequest) m_index->requestFrames(-1);
        m_frameRequest = 0;
    }
    layoutVolume();
    const int panelTop = slow && !inlineJog ? jogTop : m_seek->y();
    const int reserved = m_buttons[Dock]->isChecked() ? height() + shift - panelTop + 4 : 0;
    if (std::exchange(m_reservedHeight, reserved) != reserved) emit reservedHeightChanged();
}

void VideoControls::navigationStatus(const QString& text, bool waiting, VideoOrigin card, int percent, bool failed) {
    m_target = std::move(card);
    m_downloadPercent = percent;
    if (m_failed != failed) { m_failed = failed; layoutControls(); }
    m_notice.stop();
    m_navigation = text;
    if (waiting && m_engine->playRequested()) m_engine->pause();
    if (!waiting && !text.isEmpty()) m_notice.start(2200);
    refresh();
    emit activity();
}

void VideoControls::layoutVolume() {
    constexpr int minWidth = 48, preferredWidth = 91;
    const bool compact = width() <= compactWidth;
    const QFontMetrics fm(fontSize(font(), compact ? 11 : 13, QFont::Medium));
    const int duration = m_seek->maximum();
    const int textWidth = qMax(fm.horizontalAdvance(VideoPreview::preciseTime(duration)), frameLabelWidth(fm, duration));
    const int start = m_buttons[Sound]->geometry().right() + 1;
    const int limit = (m_buttons[Previous]->isHidden() ? m_buttons[FrameBack] : m_buttons[Previous])->x() - 3;
    const int room = limit - start - (compact ? 4 : 7) - textWidth;
    const int sliderWidth = room >= minWidth ? qMin(room, preferredWidth) : 0;
    if (m_volume->isHidden() != (sliderWidth == 0))
        DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "Video controls: volume visible=%d room=%dpx panel=%dpx", sliderWidth > 0, room, width());
    m_volume->setGeometry(start, m_bar - 18, sliderWidth, 36);
    m_volume->setVisible(sliderWidth > 0);
}

bool VideoControls::pinned() const {
    if (!m_navigation.isEmpty()) return true;
    if (m_dragTime >= 0 || m_engine->jogHeld() || m_menu->isVisible() || m_rate->isSliderDown() || m_seek->isSliderDown() || m_volume->isSliderDown()) return true;
    const auto* focus = focusWidget();
    if (focus && focus->hasFocus() && isAncestorOf(focus)) return true;
    return childAt(mapFromGlobal(QCursor::pos())) != nullptr;
}

void VideoControls::setBookmarks(QVector<qint64> times) {
    std::sort(times.begin(), times.end());
    times.erase(std::unique(times.begin(), times.end()), times.end());
    ++m_revision;
    m_bookmarks = std::move(times);
    if (!m_bookmarks.contains(m_selected)) {
        m_selected = m_bookmarks.isEmpty() ? -1 : m_bookmarks.front();
        m_selectedOnJog = false;
        m_dragTime = -1;
        m_dragging = false;
        if (m_selected >= 0) DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "Video bookmark: default selection=%lldms", (long long)m_selected);
    }
    refresh();
}

void VideoControls::editBookmark(qint64 from, qint64 to) {
    if (from == to) return;
    if (to >= 0 && m_bookmarks.contains(to)) {
        DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "Video bookmark: occupied position=%lldms", (long long)to);
        return;
    }
    if (from >= 0) m_bookmarks.removeOne(from);
    if (to >= 0) m_bookmarks.insert(std::lower_bound(m_bookmarks.begin(), m_bookmarks.end(), to), to);
    ++m_revision;
    m_selected = to;
    DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "Video bookmark: from=%lldms to=%lldms count=%d", (long long)from, (long long)to, int(m_bookmarks.size()));
    refresh();
    emit bookmarkEdited(from, to);
}

bool VideoControls::bookmarkKey(int key) {
    if (m_selected < 0 || m_dragTime >= 0) return false;
    if (key == Qt::Key_Return || key == Qt::Key_Enter) m_engine->playBookmark(m_selected);
    else if (key == Qt::Key_Delete && !m_selectedOnJog) editBookmark(m_selected, -1);
    else return false;
    emit activity();
    return true;
}

double VideoControls::bookmarkX(qint64 ms, bool jog) const {
    if (!jog) return double(ms) / qMax(1, m_seek->maximum()) * (m_seek->width() - 1);
    if (!m_frames.covers(m_engine->presentationMs()) || ms < m_frames.marks.front().ms || ms > m_frames.marks.back().ms) return -100.;
    const auto offset = m_frames.position(ms) - m_frames.position(m_engine->presentationMs());
    return (m_rate->width() - 1) * .5 + framePitch * offset;
}

void VideoControls::drawBookmarks(QPainter& p, bool jog) {
    if (!m_seek->maximum()) return;
    p.save();
    const auto width = jog ? m_rate->width() : m_seek->width();
    if (!jog) p.translate(m_seek->pos());
    const double y = jog ? (ticksHeight + rulerHeight) * .5 : m_seek->height() - bookmarkHeight * .5;
    const double inset = jog ? 12. : 0.;
    p.setPen(QPen(QColor(223, 235, 255, !jog && m_hoverTime >= 0 ? 85 : 38), 1.));
    p.drawLine(QPointF(inset, y), QPointF(width - inset, y));
    auto draw = [&](qint64 ms, bool selected, bool preview = false) {
        const double x = bookmarkX(ms, jog);
        if (x < (jog ? 9 : 0) || x > width - (jog ? 9 : 0)) return;
        p.setPen(QPen(preview ? QColor("#ffce69") : selected ? QColor(Qt::white) : QColor(17, 24, 35, 215), selected ? 1.5 : 1.));
        p.setBrush(preview ? QColor(255, 206, 105, 50) : selected ? QColor("#ffab38") : QColor("#ffce69"));
        const double r = selected ? 5. : 4.;
        p.drawPolygon(QPolygonF{{x, y - r}, {x + r, y}, {x, y + r}, {x - r, y}});
    };
    if (!jog && m_hoverTime >= 0 && m_dragTime < 0 && !m_bookmarks.contains(m_hoverTime)) draw(m_hoverTime, false, true);
    for (auto ms : m_bookmarks) if (ms != m_selected) draw(ms, false);
    if (m_selected >= 0) draw(m_dragTime >= 0 ? m_dragTime : m_selected, true);
    if (m_dragTime >= 0 && jog == m_selectedOnJog) {
        const auto text = VideoPreview::time(m_dragTime) + QStringLiteral(".%1").arg(m_dragTime % 1000, 3, 10, QChar('0'));
        p.setFont(fontSize(font(), 12, QFont::DemiBold));
        const double half = p.fontMetrics().horizontalAdvance(text) / 2. + 10.;
        const double x = std::clamp(bookmarkX(m_dragTime, jog), half, std::max(half, width - half));
        const double top = (m_rate->isHidden() || m_inlineJog) ? -25. : m_rate->y() - 25. - m_seek->y();
        const QRectF label(x - half, jog ? -25. : top, 2 * half, 22.);
        p.setPen(Qt::NoPen);
        p.setBrush(QColor(13, 22, 38, 235));
        p.drawRoundedRect(label, 7, 7);
        p.setPen(QColor("#ffce69"));
        p.drawText(label, Qt::AlignCenter, text);
    }
    p.restore();
}

bool VideoControls::bookmarkEvent(bool jog, QMouseEvent* mouse) {
    if (!m_seek->maximum() || m_engine->jogHeld() || m_seek->isSliderDown() || m_rate->isSliderDown()) return false;
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
    const auto point = mouse->position();
#else
    const auto point = mouse->localPos();
#endif
    const bool move = mouse->type() == QEvent::MouseMove;
    const bool release = mouse->type() == QEvent::MouseButtonRelease;
    if (!move && mouse->button() != Qt::LeftButton) return false;
    const auto timeAt = [&](double x) {
        const double ms = jog ? m_frames.shifted(m_engine->presentationMs(), (x - (m_rate->width() - 1) * .5) / framePitch)
                              : x * m_seek->maximum() / std::max(1, m_seek->width() - 1);
        return std::clamp<qint64>(qRound64(ms), 0, m_seek->maximum());
    };
    const bool band = jog ? point.y() >= ticksHeight && point.y() < rulerHeight : point.y() >= m_seek->height() - bookmarkHeight;
    if (m_dragTime >= 0 && (move || release)) {
        auto* slider = jog ? m_rate : m_seek;
        if (move && (mouse->buttons() & Qt::LeftButton)) m_dragging = true;
        if (m_dragging) m_dragTime = timeAt(point.x() - m_dragOffset);
        if (release) {
            const auto time = std::exchange(m_dragTime, -1);
            if (m_dragging) editBookmark(m_selected, time);
            m_dragging = false;
            slider->setCursor(band || (jog && point.y() < rulerHeight) ? Qt::SizeHorCursor : Qt::PointingHandCursor);
            m_hoverTime = !jog && band && slider->rect().contains(point.toPoint()) ? m_selected : -1;
        }
        refresh();
        return true;
    }
    if (release) return false;
    qint64 hit = -1;
    double nearest = 7.;
    if (band) for (auto time : m_bookmarks) {
        const auto d = qAbs(bookmarkX(time, jog) - point.x());
        if (d < nearest) { hit = time; nearest = d; }
    }
    if (!jog) m_hoverTime = band ? (hit >= 0 ? hit : timeAt(point.x())) : -1;
    if (move) {
        if (band && (!jog || hit >= 0)) {
            (jog ? m_rate : m_seek)->setCursor(hit >= 0 ? Qt::SizeHorCursor : Qt::CrossCursor);
            if (!jog) m_previewTimer.stop();
            emit activity();
            refresh();
            return true;
        }
        if (!jog) m_seek->setCursor(Qt::PointingHandCursor);
        return false;
    }
    // Перемотка и щелчки мимо меток не меняют цель Enter.
    if (hit >= 0) {
        m_selected = hit;
        m_selectedOnJog = jog;
        DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "Video bookmark: selected=%lldms on %s", (long long)hit, jog ? "jog" : "timeline");
    }
    if (mouse->type() == QEvent::MouseButtonDblClick)
        DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "Video bookmark: double click %s x=%.1f y=%.1f band=%d hit=%lldms target=%lldms",
                    jog ? "jog" : "timeline", point.x(), point.y(), band, (long long)hit, (long long)timeAt(point.x()));
    refresh();
    if (!band || (jog && hit < 0)) return false;
    emit activity();
    if (!jog && mouse->type() == QEvent::MouseButtonDblClick) {
        m_selectedOnJog = false;
        editBookmark(hit, hit < 0 ? timeAt(point.x()) : -1);
        m_seek->setCursor(hit < 0 ? Qt::SizeHorCursor : Qt::CrossCursor);
    } else if (hit >= 0) {
        m_dragTime = hit;
        m_dragOffset = point.x() - bookmarkX(hit, jog);
        m_dragging = false;
        (jog ? m_rate : m_seek)->setCursor(Qt::SizeHorCursor);
    }
    // Нижняя дорожка зарезервирована для меток. Первый клик из пары не должен перематывать видео.
    return true;
}

bool VideoControls::eventFilter(QObject* obj, QEvent* e) {
    if (e->type() == QEvent::MouseButtonPress || e->type() == QEvent::KeyPress || e->type() == QEvent::Wheel) emit localInput();
    if (e->type() == QEvent::KeyPress) {
        auto* key = static_cast<QKeyEvent*>(e);
        if (!key->modifiers() && !key->isAutoRepeat() && bookmarkKey(key->key())) return true;
        if ((key->key() == Qt::Key_Left || key->key() == Qt::Key_Right) && ((obj != m_volume && obj != m_rate) || key->modifiers() & Qt::ShiftModifier)) {
            key->ignore(); // Передать стрелки плееру, включая Tab-фокус на шкале и кнопках.
            return true;
        }
    }
    if (obj == m_seek && e->type() == QEvent::Wheel) {
        auto* wheel = static_cast<QWheelEvent*>(e);
        wheel->accept();
        if (m_seek->isSliderDown() || m_dragTime >= 0 || !m_seek->maximum()) return true;
        const auto delta = wheel->angleDelta();
        m_seekWheel += delta.y() ? delta.y() : delta.x();
        const int steps = m_seekWheel / 120;
        m_seekWheel %= 120;
        if (steps) m_engine->wheelTimeline(steps);
        emit activity();
        return true;
    }
    if (obj == m_rate && e->type() == QEvent::Wheel && static_cast<QWheelEvent*>(e)->position().y() < rulerHeight) {
        auto* wheel = static_cast<QWheelEvent*>(e);
        const auto delta = wheel->angleDelta();
        if (m_dragTime < 0) m_engine->wheelJog((delta.y() ? delta.y() : delta.x()) / 120.);
        wheel->accept();
        emit activity();
        return true;
    }
    if (obj == m_rate || obj == m_seek) {
        if (obj == m_seek && (e->type() == QEvent::Leave || e->type() == QEvent::Hide)) {
            m_hoverTime = -1;
            refresh();
        }
        if (e->type() == QEvent::MouseButtonPress || e->type() == QEvent::MouseButtonDblClick ||
            e->type() == QEvent::MouseButtonRelease || e->type() == QEvent::MouseMove) {
            if (bookmarkEvent(obj == m_rate, static_cast<QMouseEvent*>(e))) return true;
        } else if (m_dragTime >= 0 && (e->type() == QEvent::UngrabMouse || e->type() == QEvent::Hide)) {
            m_dragTime = -1;
            m_dragging = false;
            static_cast<QWidget*>(obj)->setCursor(Qt::PointingHandCursor);
            refresh();
        }
    }
    if (obj == m_rate && !m_rate->isSliderDown()) {
        const auto press = e->type() == QEvent::MouseButtonPress || e->type() == QEvent::MouseButtonDblClick;
        if (press || e->type() == QEvent::MouseMove || e->type() == QEvent::MouseButtonRelease) {
            auto* mouse = static_cast<QMouseEvent*>(e);
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
            const auto point = mouse->position();
#else
            const auto point = mouse->localPos();
#endif
            if (press && mouse->button() == Qt::LeftButton && point.y() < rulerHeight) {
                m_jogX = point.x();
                m_engine->beginJog();
                m_localJog = m_engine->jogHeld();
                m_rate->setCursor(Qt::ClosedHandCursor);
                emit activity();
                return true;
            }
            const bool release = e->type() == QEvent::MouseButtonRelease && mouse->button() == Qt::LeftButton;
            if (m_localJog && m_engine->jogHeld() && (release || e->type() == QEvent::MouseMove)) {
                const double frames = (m_jogX - point.x()) / framePitch;
                m_jogX = point.x();
                if (frames != 0.) m_engine->moveJog(m_frames.shifted(m_engine->jogInputMs(frames), frames));
                if (release) {
                    m_localJog = false;
                    m_engine->endJog();
                    m_rate->setCursor(point.y() < rulerHeight ? Qt::SizeHorCursor : Qt::PointingHandCursor);
                }
                emit activity();
                return true;
            }
        } else if (m_localJog && (e->type() == QEvent::UngrabMouse || e->type() == QEvent::Hide)) {
            m_localJog = false;
            if (m_engine->jogHeld()) m_engine->stopJog();
        }
    }
    if (e->type() == QEvent::Wheel && (obj == m_buttons[Sound] || obj == m_volume)) {
        const auto delta = static_cast<QWheelEvent*>(e)->angleDelta().y();
        if (delta) adjustVolume(delta > 0 ? 5 : -5);
        return true;
    }
    if (e->type() == QEvent::MouseMove || e->type() == QEvent::FocusIn || e->type() == QEvent::MouseButtonPress) {
        emit activity();
    }
    if (e->type() == QEvent::Enter || e->type() == QEvent::Leave || e->type() == QEvent::FocusIn || e->type() == QEvent::FocusOut) {
        auto* widget = static_cast<QWidget*>(obj);
        // Во время фильтрации Leave Qt ещё может держать WA_UnderMouse у предыдущего элемента.
        const bool over = e->type() == QEvent::Enter || (e->type() != QEvent::Leave && widget->underMouse());
        const bool focus = e->type() == QEvent::FocusIn || (e->type() != QEvent::FocusOut && widget->hasFocus());
        const bool entered = over || focus;
        DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "Video controls: %s event=%d hover=%d focus=%d",
                    qPrintable(widget->objectName()), int(e->type()), over, focus);
        if (obj == m_seek || obj == m_volume || obj == m_rate) {
            auto* slider = static_cast<Slider*>(obj);
            fade(slider->hover, (obj == m_seek ? over : entered) || slider->isSliderDown(), 170);
            if (obj == m_seek && !over && !slider->isSliderDown()) {
                m_previewTimer.stop();
                if (m_index) m_index->cancel();
            }
        } else fade(static_cast<Button*>(obj)->hover, entered, 180);
    }
    return QWidget::eventFilter(obj, e);
}

void VideoControls::loadPreview(bool exact) {
    if (!m_index || !isVisible() || !m_seek->maximum()) return;
    if (!m_seek->isSliderDown() && (m_mini || !m_seek->underMouse())) return;
    if (exact && m_seek->isSliderDown()) return;
    const auto pos = qRound64(m_seek->pointer * m_seek->maximum());
    if (exact) m_index->request(pos, true);
    else {
        m_previewTimer.stop();
        m_engine->previewFrame(pos);
    }
}

void VideoControls::showPreview(qint64 pos, qint64 pts, const QImage& image, bool exact, bool cached) {
    if (pos != qRound64(m_seek->pointer * m_seek->maximum())) return;
    m_thumbnail = image;
    m_thumbnailPts = pts;
    // Подменять видео можно только пока мышь удерживает шкалу. После отпускания ждём точный кадр движка.
    if (m_seek->isSliderDown() && !exact && m_scrubFrame.cacheKey() != image.cacheKey()) {
        m_scrubFrame = image;
        m_scrubPts = pts;
        emit scrubFrameChanged();
    }
    DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "Video seek: cursor=%lldms shown=%lldms source=%s drag=%d",
                (long long)pos, (long long)pts, cached ? "cache" : exact ? "exact" : "key", m_seek->isSliderDown());
    if (!cached && !exact && !m_seek->isSliderDown() && m_seek->underMouse()) m_previewTimer.start(140);
    refresh();
}

void VideoControls::drawButton(QPainter& p, Action a) {
    auto* button = m_buttons[a];
    if (button->isHidden()) return;
    const QRectF box(button->geometry());
    const auto hover = a == m_menuOwner && m_menu->isVisible() ? 1. : button->hover.currentValue().toReal();
    const auto ink = QColor("#fbfcff");
    p.save();
    p.translate(box.center());
    p.setPen(Qt::NoPen);
    const auto r = box.height() / 2;
    if (a == Retry || a == Skip) {
        const auto pill = box.translated(-box.center());
        p.setBrush(a == Retry ? brand(palette()).lighter(100 + qRound(hover * 15)) : QColor(255, 255, 255, 45 + qRound(hover * 40)));
        p.drawRoundedRect(pill, 15, 15);
        p.setFont(fontSize(font(), 13, QFont::DemiBold));
        p.setPen(a == Retry ? QColor("#111927") : ink);
        p.drawText(pill, Qt::AlignCenter, label(a == Retry ? "Retry" : "Skip"));
        p.restore(); return;
    }
    if (a == Toggle) {
        const auto scale = button->isDown() ? .94 : 1 + .05 * hover;
        p.scale(scale, scale);
        p.setBrush(ink); p.drawEllipse(QPointF(), r, r);
        p.scale(r / 23, r / 23);
        playIcon(p, m_engine->playRequested(), QColor("#111927"));
        p.restore(); return;
    }
    if (a == Stretch || a == Scratch || a == Repeat) {
        const auto selected = button->isChecked();
        const auto fill = selected ? brand(palette()).lighter(100 + qRound(hover * 10)) : QColor(242, 246, 255, qRound(50 * hover));
        const QRectF pill = box.translated(-box.center()).adjusted(3, 3, -3, -3);
        p.setBrush(fill);
        p.drawRoundedRect(pill, pill.height() / 2, pill.height() / 2);
        p.setBrush(selected ? QColor("#0f1b22") : QColor("#e6edf3"));
        const auto scale = qBound(16., r + 2, 20.) / 24. * (button->isDown() ? .92 : 1.);
        p.scale(scale, scale);
        if (a == Stretch) {
            for (int i = -2; i <= 2; ++i) {
                const int height = 20 - 8 * qAbs(i);
                p.drawRect(4 * i - 1, -height / 2, 2, height);
            }
        } else if (a == Scratch) {
            QPainterPath disc;
            disc.addEllipse(QPointF(), 10, 10);
            disc.addEllipse(QPointF(), 4, 4);
            disc.addEllipse(QPointF(), 1.5, 1.5);
            p.drawPath(disc);
        } else {
            QPainterPath arrow;
            arrow.moveTo(-7, -1); arrow.lineTo(-7, -7); arrow.lineTo(3, -7); arrow.lineTo(3, -10);
            arrow.lineTo(7, -6); arrow.lineTo(3, -2); arrow.lineTo(3, -5); arrow.lineTo(-5, -5); arrow.lineTo(-5, -1);
            arrow.closeSubpath();
            p.drawPath(arrow); p.rotate(180); p.drawPath(arrow);
        }
        p.restore(); return;
    }
    if (a == Close || a == Restore) {
        p.setBrush(QColor(9, 17, 36, m_mini ? 112 : 94));
        p.setPen(QPen(QColor(255, 255, 255, 22), 1));
        p.drawEllipse(QPointF(), r, r);
    }
    p.setPen(Qt::NoPen);
    p.setBrush(QColor(242, 246, 255, qRound((button->isDown() ? 68 : 40) * hover)));
    p.drawRoundedRect(box.translated(-box.center()), a == Speed ? 11 : r, a == Speed ? 11 : r);
    p.setPen(QPen(ink, 1.8, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
    p.setBrush(Qt::NoBrush);
    if (button->isDown()) p.scale(.93, .93);
    if (r < 18) p.scale(.87, .87);
    switch (a) {
    case Close: case Save: case Sound: {
        const auto icon = a == Close ? ChatStyle::Close : a == Save ? ChatStyle::Download
            : m_volume->value() ? ChatStyle::Sound : ChatStyle::Mute;
        p.translate(-11, -11); p.scale(22. / 24, 22. / 24);
        auto path = ChatStyle::outline(icon);
        if (a == Sound && m_volume->value() > 0 && m_volume->value() < 50)
            p.setClipRect(QRectF(0, 0, 18, 24), Qt::IntersectClip);
        p.drawPath(path);
        break;
    }
    case Settings:
        ChatStyle::drawIcon(p, QRectF(-11, -11, 22, 22), ChatStyle::Settings, ink);
        break;
    case Dock:
        if (button->isChecked()) p.setPen(QPen(brand(palette()), 1.8, Qt::SolidLine, Qt::RoundCap));
        p.drawRoundedRect(QRectF(-10, -8, 20, button->isChecked() ? 11 : 16), 2, 2);
        p.drawLine(-7, button->isChecked() ? 7 : 4, 7, button->isChecked() ? 7 : 4);
        break;
    case Mini:
        VideoPreview::pictureInPicture(p, {}, ink);
        break;
    case FrameBack: case FrameForward: {
        if (a == FrameBack) p.scale(-1, 1);
        QPainterPath triangle;
        triangle.moveTo(-7, -7); triangle.lineTo(3.5, 0); triangle.lineTo(-7, 7); triangle.closeSubpath();
        p.drawPath(triangle);
        p.drawLine(7, -7, 7, 7);
        break;
    }
    case Previous: case Next:
        if (a == Previous) p.scale(-1, 1);
        p.drawLine(10, -7, 10, 7);
        p.setPen(Qt::NoPen); p.setBrush(ink);
        for (int x : {-10, -1}) p.drawPolygon(QPolygon({QPoint(x, -8), QPoint(x + 10, 0), QPoint(x, 8)}));
        break;
    case Slow:
        if (button->isChecked()) p.setPen(brand(palette()));
        p.setFont(fontSize(font(), 13, QFont::DemiBold));
        p.drawText(QRectF(-31, -16, 62, 32), Qt::AlignCenter, QStringLiteral("SloMo"));
        break;
    case Speed: {
        const auto speed = m_engine->speed();
        const bool slow = m_engine->motion() == VideoPlayerEngine::Slow;
        if (m_engine->motion() != VideoPlayerEngine::Native) p.setPen(brand(palette()));
        QString text = locale().toString(speed, 'g', 3) + "×";
        if (slow && speed != 0) text = (speed > 0 ? "+" : "−") + locale().toString(qAbs(speed), 'f', qAbs(speed) >= 10 ? 1 : 2) + "×";
        p.setFont(fontSize(font(), slow ? 12 : 15, QFont::DemiBold));
        p.drawText(QRectF(-25, -16, 50, 32), Qt::AlignCenter, text);
        break;
    }
    case Restore:
        for (int i = 0; i < 2; ++i) {
            p.drawLine(2, -2, 8, -8); p.drawLine(8, -8, 2, -8); p.drawLine(8, -8, 8, -2);
            p.rotate(180);
        }
        break;
    case Full:
        for (int i = 0; i < 4; ++i) {
            QPainterPath corner;
            if (m_full) {
                corner.moveTo(-9, -4); corner.lineTo(-6, -4); corner.quadTo(-4, -4, -4, -6); corner.lineTo(-4, -9);
            } else {
                corner.moveTo(-9, -4); corner.lineTo(-9, -7); corner.quadTo(-9, -9, -7, -9); corner.lineTo(-4, -9);
            }
            p.drawPath(corner); p.rotate(90);
        }
        break;
    default: break;
    }
    p.restore();
}

void VideoControls::updateRuler() {
    if (!m_index || m_engine->motion() != VideoPlayerEngine::Slow) return;
    if (m_rate->isVisible()) refresh(m_rate->geometry());
    // На самой широкой ленте видно до 45 кадров с каждой стороны. Оставляем запас до края.
    const auto position = m_engine->presentationMs();
    const auto target = qRound64(position);
    if (target != m_reserveAt) {
        m_reserveAt = target;
        m_reserveTimer.start(250);
        // Ожидаемое перемещение до остановки при экспоненциальном выбеге равно скорости × 300 мс.
        if (m_engine->jogHeld() || (m_engine->state() == VideoPlayerEngine::Playing && m_engine->speed() != 0)) {
            const auto input = m_engine->jogHeld() ? m_engine->jogInputMs() : position;
            const auto forecast = qRound64(input + m_engine->speed() * 300.);
            m_index->reserve(target, std::clamp<qint64>(forecast, 0, m_engine->durationMs()), 5);
        }
    }
    if (!m_frames.covers(position, VideoFrameMarks::Margin)) {
        // Отображаем даже неполный связный участок из общего кеша уже в этой развёртке.
        VideoFrameWindow fresh;
        if (m_index->frameMarks()->lookup(target, fresh, 0)) m_frames = std::move(fresh);
    }
    const bool covered = m_frames.covers(position);
    if (!covered && !m_rulerGap.isValid()) {
        m_rulerGap.start();
        DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "Video ruler: missing at=%lldms input=%.2fms speed=%.2fx range=%lld..%lld request=%llu",
                    (long long)target, m_engine->jogInputMs(), m_engine->speed(),
                    m_frames.marks.isEmpty() ? -1LL : (long long)m_frames.marks.front().ms,
                    m_frames.marks.isEmpty() ? -1LL : (long long)m_frames.marks.back().ms, (unsigned long long)m_frameRequest);
    } else if (covered && m_rulerGap.isValid()) {
        DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "Video ruler: restored after=%lldms target=%lldms frames=%d",
                    (long long)m_rulerGap.elapsed(), (long long)target, int(m_frames.marks.size()));
        m_rulerGap.invalidate();
    }
    if (m_frames.covers(position, VideoFrameMarks::Margin)) {
        if (m_frameRequest) { m_index->requestFrames(-1); m_frameRequest = 0; }
        return;
    }
    // Дать индексатору завершить близкий запрос, даже когда указатель уже вышел за край.
    if (m_frameRequest && qAbs(target - m_frameTarget) < 100) return;
    if (m_frameErrorAt >= 0 && qAbs(position - m_frameErrorAt) < 1000.) return;
    m_frameTarget = target;
    m_frameRequest = m_index->requestFrames(target);
}

void VideoControls::drawRuler(QPainter& p, int width) {
    const double center = (width - 1) * .5;
    const auto ms = m_engine->presentationMs();
    if (!m_frames.covers(ms)) {
        // До получения PTS показываем только нейтральные риски без признаков ключа или готовности оригинала.
        for (double x = center - std::floor((center - 9.) / framePitch) * framePitch; x <= width - 9.; x += framePitch)
            p.fillRect(QRectF(x - .75, 11., 1.5, 6.), QColor(197, 208, 227, 120));
    } else {
        const auto position = m_frames.position(ms);
        const auto accent = brand(palette());
        const auto transform = p.deviceTransform();
        const double scale = transform.m11();
        p.save();
        // Покрытие каждой физической колонки вычисляем один раз. Не округляем ни фазу ленты,
        // ни координату риски, даже при дробном масштабе окна.
        p.setRenderHint(QPainter::Antialiasing, false);
        for (int i = 0; i < m_frames.marks.size(); ++i) {
            const double x = center + (i - position) * framePitch;
            const double edge = qMin(x, width - x);
            if (edge < 9.) continue;
            const auto& mark = m_frames.marks.at(i);
            const bool ready = m_engine->originalReady(mark.ms);
            QColor ink = ready ? accent : QColor("#c5d0e3");
            // Две физические колонки оставляют полностью покрытый пиксель при любой фазе.
            // На экранах 1× компенсируем расширение прозрачностью, сохраняя вес штриха.
            const double nominal = mark.key ? 2.5 : 1.6;
            const double stroke = qMax(nominal, 2. / scale);
            const double alpha = (ready ? 1. : .53) * qMin(1., (edge - 9.) / 20.) * nominal / stroke;
            const double height = mark.key ? 13. : 6.;
            const double left = transform.dx() + (x - stroke / 2.) * scale;
            const double right = left + stroke * scale;
            for (int px = int(std::floor(left)); px < right; ++px) {
                const double coverage = qMin(right, px + 1.) - qMax(left, double(px));
                ink.setAlphaF(alpha * coverage);
                p.fillRect(QRectF((px - transform.dx()) / scale, 17. - height, 1. / scale, height), ink);
            }
        }
        p.restore();
        // Секунда может оказаться между кадрами. Ставим штрих в её дробной координате на той же ленте.
        p.setPen(Qt::NoPen);
        const auto first = qMax<qint64>(0, (m_frames.marks.front().ms + 999) / 1000 * 1000);
        for (auto second = first; second <= m_frames.marks.back().ms; second += 1000) {
            const double x = center + (m_frames.position(second) - position) * framePitch;
            const double edge = qMin(x, width - x);
            if (edge < 9.) continue;
            QColor ink("#dfebff");
            ink.setAlphaF(.9 * qMin(1., (edge - 9.) / 20.));
            p.setBrush(ink);
            p.drawRoundedRect(QRectF(x - 2., 19.5, 4., 2.5), 1.25, 1.25);
        }
    }
    p.setPen(Qt::NoPen);
    p.setBrush(Qt::white);
    const QPointF pointer[] = {{center - 3.5, 3.5}, {center + 3.5, 3.5}, {center, 8.}};
    p.drawPolygon(pointer, 3);
    p.fillRect(QRectF(center - .75, 7., 1.5, 11.), Qt::white);
    drawBookmarks(p, true);
}

bool VideoControls::previewVisible() const {
    // После переноса панели между окнами WA_UnderMouse может остаться на старой шкале.
    // При перетаскивании ключ уже виден в самом плеере. Запрос кадра оставляем для него и серой метки.
    return !m_seek->isSliderDown() && !m_engine->jogHeld() && !m_mini && m_hoverTime < 0 && m_seek->hover.currentValue().toReal() > 0
        && !m_menu->isVisible() && m_dragTime < 0;
}

void VideoControls::drawSlowRate(QPainter& p) {
    if (m_rate->isHidden() || (!m_inlineJog && previewVisible())) return;
    p.save();
    p.translate(m_rate->pos());
    const int w = m_rate->width(), pad = m_rate->inset;
    const qreal middle = (w - 1) / 2., y = rulerHeight + 11;
    const int rate = m_rate->value();
    const qreal thumb = middle + (middle - pad) * rate / double(m_rate->maximum());
    const auto accent = brand(palette());
    p.setBrush(QColor(13, 22, 38, 229));
    p.setPen(QPen(QColor(255, 255, 255, 38), 1));
    p.drawRoundedRect(QRectF(.5, .5, w - 1, rateHeight - 1), 15, 15);
    drawRuler(p, w);
    p.setPen(QPen(QColor(223, 235, 255, 90), 3, Qt::SolidLine, Qt::RoundCap));
    p.drawLine(QPointF(pad, y), QPointF(w - 1 - pad, y));
    p.setPen(QPen(accent, 3, Qt::SolidLine, Qt::RoundCap));
    p.drawLine(QPointF(middle, y), QPointF(thumb, y));
    p.setPen(QPen(QColor(255, 255, 255, 165), 1.5));
    for (int i = -5; i <= 5; ++i) {
        const qreal x = middle + i * (middle - pad) / 6.;
        const qreal h = !i ? 7 : i % 2 ? 3 : 5;
        p.drawLine(QPointF(x, y - h), QPointF(x, y + h));
    }
    p.setPen(Qt::NoPen);
    p.setBrush(Qt::white);
    const qreal radius = 5.5 + 1.5 * m_rate->hover.currentValue().toReal();
    p.drawEllipse(QPointF(thumb, y), radius, radius);
    p.setPen(QColor("#c5d0e3"));
    p.setFont(fontSize(font(), 12, QFont::Medium));
    p.drawText(QRectF(0, y - 10, pad - 3, 20), Qt::AlignCenter, QStringLiteral("−3×"));
    p.drawText(QRectF(w - pad + 3, y - 10, pad - 3, 20), Qt::AlignCenter, QStringLiteral("+3×"));
    p.restore();
}

void VideoControls::drawTimeline(QPainter& p) {
    const auto accent = brand(palette());
    const auto hover = m_hoverTime >= 0 ? 0. : m_seek->hover.currentValue().toReal();
    const auto left = m_seek->x(), w = m_seek->width();
    const qreal y = m_seek->y() + m_seek->height() - railOffset;
    const auto ratio = double(m_seek->value()) / qMax(1, m_seek->maximum());
    const qreal x = left + ratio * w, over = left + m_seek->pointer * w;
    const qreal h = 3 + 2 * hover;
    const auto cacheOffset = [&](qint64 ms) { return w * qBound(0., double(ms) / qMax(1, m_seek->maximum()), 1.); };
    const qreal cacheStart = cacheOffset(m_engine->cachedStartMs()), cacheEnd = cacheOffset(m_engine->cachedEndMs());
    p.setPen(Qt::NoPen);
    auto rail = [&](qreal width, QColor color) {
        if (width <= 0) return;
        // Единая заливка сохраняет прозрачность при утолщении кешированного участка на 1 px с каждой стороны.
        QPainterPath path;
        path.setFillRule(Qt::WindingFill);
        path.addRoundedRect(QRectF(left, y - h / 2, width, h), h / 2, h / 2);
        const qreal cached = qMin(width, cacheEnd) - cacheStart;
        if (cached > 0) path.addRoundedRect(QRectF(left + cacheStart, y - h / 2 - 1, cached, h + 2), 2, 2);
        p.fillPath(path, color);
    };
    rail(w, QColor(223, 235, 255, 93));
    rail(over - left, QColor(255, 255, 255, qRound(51 * hover)));
    rail(x - left, accent);
    p.setBrush(QColor(138, 190, 255, qRound(61 * hover)));
    p.drawEllipse(QPointF(x, y), 12, 12);
    p.setBrush(QColor(0, 0, 0, 48));
    p.drawEllipse(QPointF(x, y + 1), 6.5 + 1.5 * hover, 6.5 + 1.5 * hover);
    p.setBrush(Qt::white);
    p.drawEllipse(QPointF(x, y), 5.5 + 1.5 * hover, 5.5 + 1.5 * hover);
    // Серый кружок следует за фактически показанным кадром, даже пока указатель уже движется дальше.
    const bool thumbnail = previewVisible() && !m_thumbnail.isNull();
    const auto shown = thumbnail ? m_thumbnailPts : m_seek->isSliderDown() && !m_scrubFrame.isNull() ? m_scrubPts : -1;
    if (shown >= 0 && m_seek->maximum() > 0) {
        const auto frameX = left + qBound(0., double(shown) / m_seek->maximum(), 1.) * w;
        const qreal radius = qAbs(frameX - x) < 8 ? 3.5 : 5.; // В совпавших точках оставляем белый ободок бегунка.
        p.setPen(QPen(QColor(15, 20, 28, 180), 1.));
        p.setBrush(QColor("#a1a1a1"));
        p.drawEllipse(QPointF(frameX, y), radius, radius);
        p.setPen(Qt::NoPen);
    }
    drawBookmarks(p, false);
    if (thumbnail) {
        const int rotation = m_engine->videoRotation();
        const QSizeF source(m_engine->videoWidth(), m_engine->videoHeight());
        const auto box = VideoPreview::seekRect(source, rotation, m_seek->geometry(), over, size()).translated(0, 4 * (1 - hover));
        p.save();
        p.setOpacity(p.opacity() * hover);
        QPainterPath path; path.addRoundedRect(box, 10, 10);
        p.setClipPath(path, Qt::IntersectClip);
        VideoPreview::frame(p, box, m_thumbnail, rotation);
        QLinearGradient shade(box.center(), QPointF(box.center().x(), box.bottom()));
        shade.setColorAt(0, Qt::transparent); shade.setColorAt(1, QColor(3, 11, 29, 180));
        p.fillRect(box, shade);
        p.setPen(Qt::white); p.setFont(fontSize(font(), 12, QFont::DemiBold));
        p.drawText(box.adjusted(0, 0, 0, -6), Qt::AlignBottom | Qt::AlignHCenter,
                   VideoPreview::preciseTime(m_thumbnailPts));
        p.setPen(QPen(QColor(255, 255, 255, 110), 2)); p.setBrush(Qt::NoBrush); p.drawPath(path);
        p.restore();
    }
    if (!m_volume->isHidden()) {
        p.save();
        const int start = m_volume->x() + m_volume->inset;
        const int length = m_volume->width() - 1 - 2 * m_volume->inset;
        const int end = start + qRound(length * m_volume->value() / 100.);
        p.setPen(QPen(QColor(255, 255, 255, 85), 3, Qt::SolidLine, Qt::RoundCap)); p.drawLine(start, m_bar, start + length, m_bar);
        p.setPen(QPen(Qt::white, 3, Qt::SolidLine, Qt::RoundCap)); p.drawLine(start, m_bar, end, m_bar);
        p.setPen(Qt::NoPen); p.drawEllipse(QPointF(end, m_bar), 5.5, 5.5);
        p.restore();
    }
    const bool compact = width() <= compactWidth;
    const int gap = compact ? 4 : 7;
    const int start = m_volume->x() + m_volume->width() + gap;
    const int limit = (m_buttons[Previous]->isHidden() ? m_buttons[FrameBack] : m_buttons[Previous])->x() - 3;
    const int room = limit - start;
    if (room <= 0) return;
    const auto current = VideoPreview::preciseTime(m_seek->value());
    const auto total = VideoPreview::preciseTime(m_seek->maximum());
    const auto frame = currentFrameNumber();
    const auto number = !frame.value ? QStringLiteral("#…") : (frame.exact ? QStringLiteral("#%1") : QStringLiteral("≈#%1")).arg(frame.value);
    p.setFont(fontSize(font(), compact ? 11 : 13, QFont::Medium));
    const auto fm = p.fontMetrics();
    // Резервируем ширину заранее, чтобы при переходе от #99 к #100 время не прыгало между строками.
    const int timeWidth = qMax(fm.horizontalAdvance(current), fm.horizontalAdvance(total));
    const int numberWidth = qMax(fm.horizontalAdvance(number), frameLabelWidth(fm, m_seek->maximum()));
    const auto separator = QStringLiteral(" / ");
    const int timesWidth = 2 * timeWidth + fm.horizontalAdvance(separator);
    const bool stacked = timeWidth + gap + numberWidth > room;
    const bool showTotal = timesWidth + (stacked ? 0 : gap + numberWidth) <= room;
    const auto line = [&](int x, int center, const QString& text, QColor color) {
        p.save();
        p.translate(x, center);
        const int length = fm.horizontalAdvance(text);
        if (length > limit - x) p.scale(double(limit - x) / length, 1.);
        p.setPen(color);
        p.drawText(QRect(0, -10, length + 2, 20), Qt::AlignVCenter | Qt::AlignLeft, text);
        p.restore();
    };
    const int timeY = stacked ? m_bar - 8 : m_bar;
    line(start, timeY, current, Qt::white);
    if (showTotal) line(start + timeWidth, timeY, separator + total, QColor(216, 223, 235, 207));
    const int offset = stacked ? 0 : (showTotal ? timesWidth : timeWidth) + gap;
    line(start + offset, stacked ? m_bar + 8 : m_bar, number, QColor("#abcfff"));
}

void VideoControls::setSurface(QWidget* surface) {
    if (surface == m_surface) return;
    m_surface = surface;
    m_dirty = rect();
    // Виджеты по-прежнему принимают события, но Qt не формирует вторую растровую копию панели.
    setUpdatesEnabled(!surface);
    DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "Video panel: drawing on %s", surface ? "video GPU surface" : "widget");
}

void VideoControls::refresh(const QRect& dirty) {
    if (m_surface) {
        if (m_surface == parentWidget()) {
            m_dirty += dirty.isEmpty() ? rect() : dirty.intersected(rect());
            if (isVisible()) emit panelChanged();
        } else if (isVisible()) m_surface->update();
    } else if (dirty.isEmpty()) update();
    else update(dirty);
}

const QImage& VideoControls::overlay(QRegion& pixels) {
    const auto scale = devicePixelRatioF();
    if (m_overlay.size() != size() * scale || m_overlay.devicePixelRatio() != scale) {
        m_overlay = QImage(size() * scale, QImage::Format_ARGB32_Premultiplied);
        if (m_overlay.isNull()) {
            DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "Video panel: cannot allocate %dx%d", width(), height());
            return m_overlay;
        }
        m_overlay.setDevicePixelRatio(scale);
        m_dirty = rect();
        m_drawn = {};
    }
    // Между градиентами почти всё окно пустое. Включаем прежнее покрытие, чтобы убрать исчезнувшие элементы.
    const auto visible = panelRegion();
    const auto dirty = std::exchange(m_dirty, QRegion()).intersected(m_drawn + visible);
    m_drawn = visible;
    if (dirty.isEmpty()) return m_overlay;
    QPainter painter(&m_overlay);
    painter.setClipRegion(dirty);
    painter.setCompositionMode(QPainter::CompositionMode_Source);
    painter.fillRect(dirty.boundingRect(), Qt::transparent);
    painter.setCompositionMode(QPainter::CompositionMode_SourceOver);
    drawPanel(painter, dirty.boundingRect());
    for (const auto& r : dirty) pixels += QRectF(r.topLeft() * scale, r.size() * scale).toAlignedRect().intersected(m_overlay.rect());
    return m_overlay;
}

QRegion VideoControls::panelRegion() const {
    if (!m_navigation.isEmpty() || !m_error.isEmpty() || previewVisible()) return rect();
    QRegion area(0, 0, width(), m_top + 100);
    int bottom = std::min(m_bottom, height() - m_reservedHeight);
    if (!m_rate->isHidden()) bottom = std::min(bottom, m_rate->y() - 3);
    area += QRect(0, bottom, width(), height() - bottom);
    if (m_flash.state() == QAbstractAnimation::Running) area += QRect(rect().center() - QPoint(60, 60), QSize(120, 120));
    return area.intersected(rect());
}

void VideoControls::paintEvent(QPaintEvent* event) {
    QPainter p(this);
    drawPanel(p, event->rect());
}

void VideoControls::drawPanel(QPainter& p, const QRect& dirty) {
    if (m_alpha <= 0) return;
    p.setRenderHints(QPainter::Antialiasing | QPainter::SmoothPixmapTransform);
    if (m_radius > 0 && !(m_surface && m_surface == parentWidget() && isHidden())) {
        QPainterPath clip; clip.addRoundedRect(QRectF(rect()), m_radius, m_radius);
        p.setClipPath(clip, Qt::IntersectClip);
    }
    p.setOpacity(m_alpha);
    const int topHeight = m_top + (m_mini ? 56 : width() <= 563 ? 67 : 100);
    QLinearGradient top(0, 0, 0, topHeight);
    top.setColorAt(0, QColor(2, 7, 17, 144)); top.setColorAt(.42, QColor(0, 8, 24, 74)); top.setColorAt(1, Qt::transparent);
    if (dirty.top() <= topHeight) p.fillRect(0, 0, width(), topHeight, top);
    const int bottomTop = m_reservedHeight ? height() - m_reservedHeight : m_bottom;
    QLinearGradient bottom(0, bottomTop, 0, m_bottom + m_area);
    bottom.setColorAt(0, Qt::transparent); bottom.setColorAt(.46, QColor(2, 7, 17, 120)); bottom.setColorAt(1, QColor(2, 7, 17, 227));
    if (dirty.bottom() >= bottomTop) p.fillRect(0, bottomTop, width(), height() - bottomTop, bottom);
    const int center = m_top + m_buttons[Close]->height() / 2;
    int captionEnd = m_buttons[Dock]->x() - 7;
    if (!m_fps.isEmpty() && dirty.top() <= topHeight && captionEnd - m_pad >= 32) {
        p.save();
        p.setFont(fontSize(font(), 13, QFont::DemiBold));
        const int length = p.fontMetrics().horizontalAdvance(m_fps);
        const int w = qMin(captionEnd - m_pad, qMax(36, length + 12));
        const QRect badge(captionEnd - w, center - 15, w, 30);
        p.setBrush(QColor(5, 14, 32, 175));
        p.setPen(QPen(QColor(196, 220, 255, 180), 1));
        p.drawRoundedRect(badge, 6, 6);
        p.translate(badge.x() + w * .5, center);
        p.setPen(Qt::white);
        p.save();
        if (length > w - 6) p.scale(double(w - 6) / length, 1.);
        p.drawText(QRect(-length / 2 - 2, -15, length + 4, 18), Qt::AlignCenter, m_fps);
        p.restore();
        p.setFont(fontSize(font(), 9, QFont::DemiBold));
        p.setPen(QColor("#abcfff"));
        p.drawText(QRect(-16, 1, 32, 13), Qt::AlignCenter, QStringLiteral("FPS"));
        p.restore();
        captionEnd = badge.left() - 7;
    }
    if (!m_mini && dirty.top() <= topHeight && captionEnd > m_pad) {
        int x = m_pad;
        if (!m_avatar.isNull() && captionEnd - x >= 41) {
            const int d = width() <= 563 ? 30 : 34;
            const QRectF face(x, center - d / 2, d, d);
            QPainterPath circle; circle.addEllipse(face);
            p.save(); p.setClipPath(circle, Qt::IntersectClip);
            p.drawPixmap(face, m_avatar, m_avatar.rect()); p.restore();
            p.setPen(QPen(QColor(255, 255, 255, 55), 1)); p.drawPath(circle);
            x += d + 11;
        }
        const int available = qMax(1, captionEnd - x);
        p.setPen(Qt::white); p.setFont(fontSize(font(), width() <= 563 ? 13 : 14, QFont::DemiBold));
        p.drawText(QRect(x, center - 19, available, 20), Qt::AlignVCenter, p.fontMetrics().elidedText(m_author, Qt::ElideRight, available));
        p.setPen(QColor(229, 234, 244, 217)); p.setFont(fontSize(font(), width() <= 563 ? 11 : 12));
        p.drawText(QRect(x, center + 2, available, 18), Qt::AlignVCenter, m_date);
    }
    const auto damage = m_surface == parentWidget() ? p.clipRegion() : QRegion(dirty);
    if (!m_buttons[Stretch]->isHidden()) {
        const QRectF modes = m_buttons[Stretch]->geometry().united(m_buttons[Repeat]->geometry());
        p.save();
        p.setPen(Qt::NoPen);
        p.setBrush(QColor(36, 50, 61, 77));
        p.drawRoundedRect(modes, modes.height() / 2, modes.height() / 2);
        p.restore();
    }
    for (int i = 0; i < Count; ++i) {
        if (i < Retry && damage.intersects(m_buttons[i]->geometry().adjusted(-2, -2, 2, 2))) drawButton(p, Action(i));
    }
    drawSlowRate(p);
    drawTimeline(p);
    if (!m_navigation.isEmpty()) {
        p.save();
        const int room = qMax(0, width() - 24);
        const bool picture = m_target && !m_target->poster.isNull() && room >= 340 && !m_failed;
        const int imageWidth = picture ? 106 : 0;
        const bool detail = m_target && !m_failed && height() >= 230;
        p.setFont(fontSize(font(), 14, QFont::DemiBold));
        const QFontMetrics fm(p.font());
        const int w = qMin(room, m_target || m_failed ? 430 : fm.horizontalAdvance(m_navigation) + 32);
        QRect box(0, 0, w, m_failed ? 86 : detail || picture ? 88 : 46);
        box.moveCenter(m_failed ? QPoint(width() / 2, m_buttons[Retry]->y() - 1) : rect().center());
        p.setPen(Qt::NoPen); p.setBrush(QColor(5, 14, 32, 235)); p.drawRoundedRect(box, 12, 12);
        if (picture) {
            QRect thumb(QPoint(), m_target->poster.size().scaled(96, 64, Qt::KeepAspectRatio));
            thumb.moveCenter(QPoint(box.left() + 60, box.center().y()));
            p.drawImage(thumb, m_target->poster);
        }
        auto line = box.adjusted(14 + imageWidth, 0, -14, 0);
        line.setHeight(m_failed ? 40 : box.height());
        const int offset = detail ? 12 : 0;
        p.setPen(Qt::white);
        p.drawText(line.translated(0, offset), Qt::AlignCenter, fm.elidedText(m_navigation, Qt::ElideRight, line.width()));
        if (detail) {
            auto title = m_target->author + QStringLiteral(" · ") + m_target->name;
            if (m_target->duration > 0) title += QStringLiteral(" · ") + VideoPreview::time(m_target->duration);
            p.setPen(QColor("#cddcf2"));
            p.drawText(line.translated(0, -15), Qt::AlignCenter, fm.elidedText(title, Qt::ElideMiddle, line.width()));
        }
        if (m_downloadPercent >= 0 && !m_failed) {
            QRect bar(line.left(), box.bottom() - 10, line.width(), 3);
            p.fillRect(bar, QColor(255, 255, 255, 60));
            bar.setWidth(bar.width() * qBound(0, m_downloadPercent, 100) / 100);
            p.fillRect(bar, brand(palette()));
        }
        p.restore();
        if (m_failed) { drawButton(p, Retry); drawButton(p, Skip); }
    } else if (!m_error.isEmpty()) {
        p.setPen(Qt::white); p.setFont(fontSize(font(), 14));
        p.drawText(rect().adjusted(20, 0, -20, 0), Qt::AlignCenter | Qt::TextWrapAnywhere, m_error);
    } else if (m_flash.state() == QAbstractAnimation::Running) {
        const qreal t = m_flash.currentValue().toReal();
        const qreal first = VideoPreview::smooth(0, .22, t), last = VideoPreview::smooth(.22, 1, t);
        const auto scale = .87 + .13 * first + .09 * last;
        p.setOpacity(m_alpha * first * (1 - last));
        p.translate(QRectF(rect()).center()); p.scale(scale, scale);
        p.setPen(Qt::NoPen); p.setBrush(QColor(5, 14, 32, 163)); p.drawEllipse(QPointF(), 32, 32);
        p.setPen(Qt::white);
        if (m_feedback.isEmpty()) playIcon(p, !m_engine->playRequested(), Qt::white);
        else {
            p.setFont(fontSize(font(), 15, QFont::DemiBold));
            p.drawText(QRect(-32, -25, 64, 50), Qt::AlignCenter, m_feedback);
        }
    }
}

void VideoControls::feedback(const QString& text) {
    m_feedback = text;
    m_flash.stop(); m_flash.setStartValue(0.); m_flash.setEndValue(1.);
    m_flash.setDuration(520); m_flash.start();
}

void VideoControls::togglePlay(bool showFeedback) {
    m_engine->togglePlayPause();
    if (showFeedback) feedback({});
    emit activity();
}

bool VideoControls::adjacentVideo(bool next) {
    if (!m_chatVideo) {
        DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "VideoControls: no chat history for adjacent video next=%d", next);
        return false;
    }
    DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "VideoControls: requesting %s video", next ? "next" : "previous");
    emit adjacentRequested(next);
    return true;
}

void VideoControls::jumpMs(qint64 offsetMs) {
    const auto duration = m_engine->durationMs(), from = m_engine->positionMs();
    if (duration <= 0 || !offsetMs) return;
    const auto target = qBound(qint64(0), from + offsetMs, duration - 1);
    DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "VideoControls: exact jump from=%lldms step=%lldms target=%lldms duration=%lldms",
                (long long)from, (long long)offsetMs, (long long)target, (long long)duration);
    if (target == from) return;
    m_engine->seekMs(target);
    feedback((offsetMs > 0 ? "+" : "") + locale().toString(offsetMs / 1000., 'g', 4));
    emit activity();
}

void VideoControls::mute() {
    m_volume->setValue(m_volume->value() ? 0 : m_previousVolume);
}

void VideoControls::adjustVolume(int step) {
    m_volume->setValue(m_volume->value() + step);
    emit activity();
    feedback(QString::number(m_volume->value()) + "%");
}

void VideoControls::showMenu(Action owner) {
    fade(m_seek->hover, false, 170);
    m_menuOwner = owner;
    m_menu->clear();
    if (owner == Settings) {
        auto* motion = m_menu->addAction(label("Video smoothing (RIFE)"));
        motion->setCheckable(true);
        motion->setChecked(m_engine->motionEnabled());
        motion->setEnabled(VideoPlayerEngine::motionAvailable());
        connect(motion, &QAction::triggered, m_engine, &VideoPlayerEngine::setMotionEnabled);
        m_menu->addMenu(m_compressor);
        addCacheLimits();
    }
    else addRates();
    const auto box = m_buttons[owner]->geometry();
    const auto menu = m_menu->sizeHint();
    const int x = qBound(0, box.right() - menu.width() + 1, qMax(0, width() - menu.width()));
    const int y = box.center().y() < height() / 2 ? box.bottom() + 10 : box.top() - menu.height() - 10;
    DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "Video controls: menu=%s entries=%d", qPrintable(m_buttons[owner]->objectName()), int(m_menu->actions().size()));
    m_menu->popup(mapToGlobal(QPoint(x, y)));
    refresh();
}

void VideoControls::addRates() {
    m_menu->addAction(label("Speed"))->setEnabled(false);
    if (VideoPlayerEngine::motionAvailable()) {
        auto* action = m_menu->addAction(QStringLiteral("Smooth Motion · 1×"));
        action->setCheckable(true);
        action->setEnabled(m_engine->motionEnabled());
        action->setChecked(m_engine->motion() == VideoPlayerEngine::Smooth);
        connect(action, &QAction::triggered, this, [this] {
            setPlaybackMode(false, true);
        });
    }
    for (float speed : {.25f, .5f, .75f, 1.f, 1.25f, 1.5f, 2.f, 2.5f, 3.f}) {
        auto* action = m_menu->addAction(speed == 1 ? label("Normal speed") : locale().toString(speed, 'g', 3) + "×");
        action->setCheckable(true); action->setChecked(m_engine->motion() == VideoPlayerEngine::Native && speed == m_engine->speed());
        connect(action, &QAction::triggered, this, [this, speed] {
            DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "Video controls: playback speed %.2fx", speed);
            setPlaybackMode(false, false, speed);
        });
    }
}

void VideoControls::addCacheLimits() {
    m_menu->addAction(label("Frame cache"))->setEnabled(false);
    const auto budget = [](int mb) { return mb >= 1000 ? label("%1 GB").arg(mb / 1000) : label("%1 MB").arg(mb); };
    const auto limit = m_engine->effectiveCacheMb();
    if (limit && m_engine->cacheCapacity()) {
        const auto seconds = locale().toString(m_engine->cacheSeconds(), 'f', std::fmod(m_engine->cacheSeconds(), 1.) == 0 ? 0 : 1);
        const auto info = QCoreApplication::translate("ChatGui", "%1 · %n frames · ≈%2 s", nullptr, m_engine->cacheCapacity())
                .arg(budget(limit), seconds);
        m_menu->addAction(info)->setEnabled(false);
    }
    for (int mb : VideoCachePolicy::Options) {
        auto* action = m_menu->addAction(mb ? budget(mb) : label("Auto"));
        action->setData(mb);
        action->setCheckable(true);
        action->setChecked(m_engine->cacheLimitMb() == mb);
        connect(action, &QAction::triggered, this, [this, mb] { m_engine->setCacheLimitMb(mb); });
    }
}

VideoFrameWindow VideoControls::remoteFrames(qint64 target) {
    if (!m_index || m_engine->motion() != VideoPlayerEngine::Slow) return {};
    updateRuler();
    VideoFrameWindow window;
    const auto position = qRound64(m_engine->presentationMs());
    const bool hit = m_index->frameMarks()->lookup(target, window, 0);
    if (!window.covers(target, VideoFrameMarks::Margin)) {
        // Не вытесняем запрос показанного кадра. За пределами кеша резервируем только окрестность прогноза.
        m_index->reserve(target, target, 5);
        if (!hit && m_frames.covers(target)) window = m_frames;
    }
    DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "Video remote: strip at=%lldms shown=%lldms cache=%d frames=%d range=%lld..%lld",
                (long long)target, (long long)position, hit, int(window.marks.size()),
                window.marks.isEmpty() ? -1LL : (long long)window.marks.front().ms,
                window.marks.isEmpty() ? -1LL : (long long)window.marks.back().ms);
    return window;
}

bool VideoControls::localDrag() const {
    return m_dragTime >= 0 || m_seek->isSliderDown() || m_rate->isSliderDown() || m_volume->isSliderDown();
}

int VideoControls::volumePercent() const {
    return m_volume->value();
}

void VideoControls::setVolumePercent(int value) {
    m_volume->setValue(value);
}

void VideoControls::setPlaybackMode(bool slow, bool smooth, float speed) {
    m_engine->setMotion(slow ? VideoPlayerEngine::Slow : smooth ? VideoPlayerEngine::Smooth : VideoPlayerEngine::Native);
    if (!slow && !smooth) m_engine->setMix(m_engine->volume(), speed);
    syncButtons();
    layoutControls();
    refresh();
}

bool VideoControls::changeBookmark(qint64 from, qint64 to) {
    if (from < -1 || to < -1 || from == to || to > m_engine->durationMs() || (from >= 0 && !m_bookmarks.contains(from))
        || (to >= 0 && m_bookmarks.contains(to)) || localDrag()) {
        DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "Video bookmark conflict from=%lld to=%lld", (long long)from, (long long)to);
        return false;
    }
    m_selectedOnJog = false;
    editBookmark(from, to);
    return true;
}

bool VideoControls::chooseBookmark(qint64 ms, bool play) {
    if (localDrag() || !m_bookmarks.contains(ms)) {
        DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "Video bookmark unavailable ms=%lld", (long long)ms);
        return false;
    }
    m_selected = ms;
    m_selectedOnJog = false;
    refresh();
    return !play || bookmarkKey(Qt::Key_Return);
}

bool VideoControls::adjacentBookmark(bool next) {
    const auto now = m_engine->positionMs();
    const auto begin = m_bookmarks.cbegin(), end = m_bookmarks.cend();
    auto it = std::upper_bound(begin, end, now);
    if (next ? it == end : (it == begin || now == *begin)) {
        DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "Video bookmark boundary next=%d at=%lld", next, (long long)now);
        return false;
    }
    if (!next) {
        --it;
        if (it != begin && now - *it < 4000) --it;
    }
    DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "Video bookmark: next=%d at=%lldms target=%lldms", next, (long long)now, (long long)*it);
    return chooseBookmark(*it, true);
}
