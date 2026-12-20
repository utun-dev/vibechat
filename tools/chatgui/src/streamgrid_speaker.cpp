#include "streamgrid_window.h"
#include "stream_speaker_caption.h"
#include "stream_playback_preferences.h"
#include "streamplayer_window.h"
#include "videoplayer_window.h"
#include "debug_config.h"
#include <QApplication>
#include <QBoxLayout>
#include <QGridLayout>
#include <QJsonArray>
#include <QLabel>
#include <QMenu>
#include <QPropertyAnimation>
#include <QPushButton>
#include <QScrollBar>
#include <QSignalBlocker>
#include <QSplitter>
#include <QTabBar>
#include <QToolButton>
#include <QWidgetAction>
#include <algorithm>

namespace {
QString text(const char* s) { return QCoreApplication::translate("ChatGui", s); }
}

void StreamGridWindow::setupSpeakerLayout() {
    auto* canvas = m_grid->parentWidget();
    m_mode = new QTabBar(m_controls); m_mode->setObjectName("streamLayoutMode");
    m_mode->setDrawBase(false); m_mode->setExpanding(false);
    m_mode->addTab(text("Tiles")); m_mode->addTab(text("Speaker"));
    auto* bar = static_cast<QHBoxLayout*>(m_controls->layout());
    bar->insertWidget(0, m_mode);
    m_selection = new QLabel(m_controls); bar->insertWidget(1, m_selection); m_selection->hide();
    m_playbackSettings = new QToolButton(m_controls);
    m_playbackSettings->setIcon(style()->standardIcon(QStyle::SP_FileDialogDetailedView));
    m_playbackSettings->setToolTip(text("Shared playback settings")); m_playbackSettings->setAccessibleName(m_playbackSettings->toolTip());
    m_playbackSettings->setPopupMode(QToolButton::InstantPopup);
    auto* menu = new QMenu(m_playbackSettings);
    auto* settings = new QWidget(menu);
    auto* fields = new QGridLayout(settings);
    auto* videoReserve = streamPlaybackReserveBox(settings);
    QComboBox* audioReserve = nullptr;
#if defined(__linux__) || defined(_WIN32)
    audioReserve = streamPlaybackReserveBox(settings, true);
    fields->addWidget(new QLabel(audioReserve->accessibleName(), settings), 2, 0); fields->addWidget(audioReserve, 2, 1);
#endif
    auto* latency = streamPlaybackSwitch(settings, videoReserve, audioReserve);
    fields->addWidget(new QLabel(latency->accessibleName(), settings), 0, 0); fields->addWidget(latency, 0, 1);
    fields->addWidget(new QLabel(videoReserve->accessibleName(), settings), 1, 0); fields->addWidget(videoReserve, 1, 1);
    auto* action = new QWidgetAction(menu); action->setDefaultWidget(settings); menu->addAction(action);
    connect(menu, &QMenu::aboutToShow, this, [this, latency] {
        const auto tile = std::find_if(m_tiles.begin(), m_tiles.end(), [this](const Tile& t) { return t.number == m_displayed; });
        latency->setSourceDefault(tile != m_tiles.end() && tile->player && tile->player->ultraLowLatencySource());
    });
    m_playbackSettings->setMenu(menu); bar->insertWidget(bar->count() - 2, m_playbackSettings); m_playbackSettings->hide();
    m_activeControls = new QWidget(this);
    auto* active = new QHBoxLayout(m_activeControls); active->setContentsMargins(0, 0, 0, 0);
    m_activeNumber = new QLabel(m_activeControls); active->addWidget(m_activeNumber);
    m_manage = new QPushButton(text("Manage stream"), m_activeControls); active->addWidget(m_manage); m_manage->hide();
    connect(m_manage, &QPushButton::clicked, this, [this] { emit publishRequested(m_group); });
    static_cast<QVBoxLayout*>(layout())->addWidget(m_activeControls); m_activeControls->hide();

    m_split = new QSplitter(Qt::Horizontal, canvas); m_split->setObjectName("streamSpeakerSplitter");
    m_split->setChildrenCollapsible(false); m_rail = new QWidget(m_split);
    m_rail->setMinimumWidth(64);
    m_scroll = new QScrollBar(Qt::Vertical, m_rail); m_scroll->setObjectName("streamSpeakerScroll");
    m_stage = new QLabel(text("Waiting for speech…"), m_split);
    m_stage->setAlignment(Qt::AlignCenter); m_stage->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Ignored);
    m_stage->setMinimumWidth(64); m_stage->setStyleSheet(QStringLiteral("background:#15191c;color:white"));
    m_split->addWidget(m_rail); m_split->addWidget(m_stage); m_split->hide();
    canvas->installEventFilter(this); m_rail->installEventFilter(this);
    connect(m_mode, &QTabBar::currentChanged, this, [this](int index) {
        setSpeakerLayout(index == 1, m_widthPermille);
        emit speakerLayoutChanged(m_speaker, m_widthPermille);
    });
    connect(m_split, &QSplitter::splitterMoved, this, [this] {
        const auto sizes = m_split->sizes();
        if (!m_speaker || sizes.size() != 2 || sizes[0] + sizes[1] == 0) return;
        m_widthPermille = std::clamp(qRound(1000.0 * sizes[0] / (sizes[0] + sizes[1])), 1, 999);
        placeSpeakers(false); emit speakerLayoutChanged(true, m_widthPermille);
    });
    connect(m_scroll, &QScrollBar::valueChanged, this, [this] { if (m_speaker) placeSpeakers(false); });
}

void StreamGridWindow::setSpeakerLayout(bool enabled, int widthPermille) {
    m_widthPermille = std::clamp(widthPermille, 1, 999);
    if (enabled == m_speaker) { if (enabled) resizeSpeakerArea(); return; }
    if (!m_focused.isEmpty()) restoreGrid();
    const QSignalBlocker guard(m_mode); m_mode->setCurrentIndex(enabled ? 1 : 0);
    m_speaker = enabled; ++m_revision; m_pinned = m_displayed = m_automatic = 0; m_previousPoll = 0;
    auto* column = static_cast<QVBoxLayout*>(layout());
    column->removeWidget(m_controls);
    if (enabled) column->addWidget(m_controls); else column->insertWidget(0, m_controls);
    m_split->setVisible(enabled); m_selection->setVisible(enabled); m_playbackSettings->setVisible(enabled);
    if (enabled) { m_split->lower(); resizeSpeakerArea(); }
    else {
        m_activeControls->hide();
        for (auto& tile : m_tiles) {
            if (tile.move) tile.move->stop();
            if (tile.caption) tile.caption->hide();
            if (tile.player) tile.player->setSpeakerControls(false, nullptr);
            if (tile.self) { tile.title->show(); updatePreview(tile); }
        }
    }
    m_timer.setInterval(enabled ? 50 : 250);
    arrange();
    DEBUG_INFO(DEBUG_CATEGORY_STREAM, "multiview layout group=%s mode=%s rail_permille=%d",
               qPrintable(m_group), enabled ? "speaker" : "tiles", m_widthPermille);
}

void StreamGridWindow::resizeSpeakerArea() {
    m_split->setGeometry(m_grid->parentWidget()->rect());
    const int available = std::max(0, m_split->width() - m_split->handleWidth());
    const int rail = qRound(available * (m_widthPermille / 1000.0));
    m_split->setSizes({rail, available - rail});
    placeSpeakers(false);
}

void StreamGridWindow::setPinned(int number, const char* reason) {
    if (number == m_pinned) return;
    DEBUG_INFO(DEBUG_CATEGORY_STREAM, "multiview pin group=%s from=%d to=%d reason=%s",
               qPrintable(m_group), m_pinned, number, reason);
    m_pinned = number; ++m_revision; updateSpeaker();
}

void StreamGridWindow::updateSpeaker(bool animate) {
    const auto now = stream_latency_now();
    std::vector<StreamSpeakerCandidate> candidates;
    for (auto& t : m_tiles) {
        if ((t.self && !m_showSelf) || (t.player && t.player->finished())) continue;
        auto activity = t.player ? t.player->speechActivity(now) : localSpeech ? localSpeech(t.epoch, now) : stream_speech_activity{};
        t.lastSpeechUs = std::max(t.lastSpeechUs, activity.last_us);
        activity.last_us = t.lastSpeechUs;
        candidates.push_back({t.number, activity});
    }
    const int automatic = streamChooseSpeaker(candidates, m_automatic, now, m_previousPoll);
    if (m_automatic != automatic) {
        for (const auto& c : candidates) DEBUG_DEBUG(DEBUG_CATEGORY_STREAM,
            "speaker choice #%d active=%d speech_5s_us=%llu silence_us=%lld", c.number, c.speech.active,
            (unsigned long long)c.speech.duration_us, c.speech.last_us ? (long long)(now - std::min(now, c.speech.last_us)) : -1LL);
        m_automatic = automatic;
    }
    m_previousPoll = now;
    if (m_pinned && std::none_of(candidates.begin(), candidates.end(), [this](const auto& c) { return c.number == m_pinned; })) {
        DEBUG_INFO(DEBUG_CATEGORY_STREAM, "speaker pin released unavailable source=%d", m_pinned);
        m_pinned = 0; ++m_revision;
    }
    const int chosen = m_pinned ? m_pinned : m_automatic;
    m_selection->setText(m_pinned ? text("Pinned #%1").arg(m_pinned) : text("Auto"));
    if (m_displayed == chosen) return;
    DEBUG_INFO(DEBUG_CATEGORY_STREAM, "multiview speaker group=%s from=%d to=%d reason=%s",
               qPrintable(m_group), m_displayed, chosen, m_pinned ? "pin" : chosen ? "voice" : "silence or source ended");
    m_displayed = chosen; placeSpeakers(animate); syncFullscreenVideo();
}

void StreamGridWindow::placeSpeakers(bool animate) {
    if (!m_speaker || m_placing || m_closed) return;
    m_placing = true;
    auto* canvas = m_grid->parentWidget();
    const int railWidth = m_rail->width(), height = m_rail->height();
    const int cell = std::max(62, railWidth * 3 / 4);
    const int extent = std::max(0, tileCount() * cell - height);
    m_scroll->setRange(0, extent); m_scroll->setPageStep(height); m_scroll->setSingleStep(std::max(20, cell / 4));
    const int scrollWidth = extent ? m_scroll->sizeHint().width() : 0;
    m_scroll->setGeometry(railWidth - scrollWidth, 0, scrollWidth, height); m_scroll->setVisible(extent > 0);
    const QRect stage(m_stage->mapTo(canvas, QPoint()), m_stage->size());
    const QPoint railOrigin = m_rail->mapTo(canvas, QPoint());
    int y = -m_scroll->value();
    m_activeControls->setVisible(m_displayed != 0); m_manage->hide();
    for (auto& t : m_tiles) {
        const bool selected = t.number == m_displayed;
        if (t.player) t.player->setSpeakerControls(true, selected ? m_activeControls : nullptr);
        if (t.self) { t.title->hide(); t.status->hide(); }
        if (t.self && !m_showSelf) {
            t.widget->hide(); if (t.slot) t.slot->hide(); continue;
        }
        // Место остаётся в колонке при переносе видео на сцену.
        if (!t.slot) {
            t.slot = new QPushButton(m_rail); t.slot->setObjectName(QStringLiteral("speakerSlot%1").arg(t.number));
            t.slot->setStyleSheet(QStringLiteral("QPushButton { background:#15191c;color:white;border:2px solid #58cddd; }"));
            t.slotNumber = new StreamSpeakerCaption(t.slot);
            t.caption = new StreamSpeakerCaption(t.video);
            t.move = new QPropertyAnimation(t.widget, "geometry", t.widget);
            t.move->setDuration(180); t.move->setEasingCurve(QEasingCurve::OutCubic);
            connect(t.slot, &QPushButton::clicked, this, [this, source = t.source] { activateTile(source); });
        }
        const QRect slot(0, y, std::max(1, railWidth - scrollWidth - 2), cell - 3);
        y += cell;
        t.slot->setGeometry(slot); t.slot->setText(QString(t.name).replace('&', "&&")); t.slot->setVisible(selected);
        const auto number = QString::number(t.number);
        if (selected) {
            m_activeNumber->setText(t.self ? text("#%1 · %2").arg(t.number).arg(t.name) : QStringLiteral("#%1").arg(t.number));
            if (t.self) m_manage->show();
            t.slotNumber->setCaption(number, {}); t.slotNumber->show();
        }
        const QRect target = selected ? stage : slot.translated(railOrigin);
        if ((animate || t.move->state() == QAbstractAnimation::Running) && t.widget->isVisible() && t.widget->geometry() != target) {
            if (t.move->state() != QAbstractAnimation::Running || t.move->endValue().toRect() != target) {
                t.move->stop(); t.move->setStartValue(t.widget->geometry()); t.move->setEndValue(target); t.move->start();
            }
        } else { t.move->stop(); t.widget->setGeometry(target); }
        t.widget->show();
        t.caption->setCaption(selected ? QString() : number, t.name); t.caption->show();
    }
    for (const auto& t : m_tiles) if (t.number == m_displayed) t.widget->raise();
    m_placing = false;
}

void StreamGridWindow::discardSpeaker(Tile& tile) {
    ++m_revision;
    if (m_pinned == tile.number) {
        DEBUG_INFO(DEBUG_CATEGORY_STREAM, "speaker pin released on tile removal source=%d", m_pinned);
        m_pinned = 0;
    }
    if (m_automatic == tile.number) m_automatic = 0;
    if (tile.move) tile.move->stop();
    if (tile.player && m_speaker) tile.player->setSpeakerControls(true, nullptr);
    delete tile.slot; tile.slot = nullptr; tile.caption = tile.slotNumber = nullptr; tile.move = nullptr;
}

/* Пульт получает одну ограниченную страницу номеров. Версия меняется только при ручном
 * выборе или изменении состава; переключение VAD не аннулирует жест с телефона. */
QJsonObject StreamGridWindow::remoteSpeakers(const QJsonObject& request) {
    if (!m_speaker || m_closed) return {};
    const QString view = QString::number(m_owner), revision = QString::number(m_revision);
    const auto pin = request.value("pin");
    if (!pin.isUndefined()) {
        const int number = pin.toInt(-1);
        const bool known = number == 0 || std::any_of(m_tiles.begin(), m_tiles.end(), [&](const Tile& t) {
            return t.number == number && (t.self ? m_showSelf : !t.player->finished());
        });
        if (known && request.value("view").toString() == view && request.value("revision").toString() == revision)
            setPinned(number, "android");
        else DEBUG_WARN(DEBUG_CATEGORY_STREAM, "speaker remote stale or unknown pin=%d view=%s revision=%s",
                        number, qPrintable(view), qPrintable(revision));
    }
    QJsonArray page;
    const int first = std::max(0, request.value("first").toInt()); int count = 0;
    for (const auto& t : m_tiles) {
        if ((t.self && !m_showSelf) || (t.player && t.player->finished())) continue;
        if (count++ >= first && page.size() < 64) page.append(t.number);
    }
    return {{"view", view}, {"revision", QString::number(m_revision)}, {"first", std::min(first, count)}, {"count", count},
            {"numbers", page}, {"pin", m_pinned}, {"active", m_displayed}};
}
