#include "streamgrid_window.h"
#include "capture_controls.h"
#include "frameless_window_chrome.h"
#include "stream_view_button.h"
#include "streamplayer_window.h"
#include "stream_live_startup.h"
#include "videoplayer_window.h"
#include "stream_preview_widget.h"
#include "stream_sources.h"
#include "../transport/stream_bridge.h"
#include <QVBoxLayout>
#include <QHBoxLayout>
#include <QGridLayout>
#include <QLabel>
#include <QCheckBox>
#include <QPushButton>
#include <QCloseEvent>
#include <QMouseEvent>
#include <QWheelEvent>
#include <QScrollBar>
#include <QApplication>
#include <QShortcut>
#include <QSplitter>
#include <QComboBox>
#include <QPropertyAnimation>
#include "stream_speaker_caption.h"
#include <atomic>
#include <algorithm>
#include <cmath>

namespace {
QString text(const char* value) { return QCoreApplication::translate("ChatGui", value); }
}

StreamGridWindow::StreamGridWindow(const QString& group, QWidget* parent, bool showSelf)
    : QWidget(parent, parent ? Qt::WindowFlags() : Qt::Window | Qt::FramelessWindowHint),
      m_group(group), m_owner(gui_stream_next_id()), m_showSelf(showSelf) {
    setObjectName(QStringLiteral("streamGridWindow"));
    setWindowTitle(text("All active streams")); resize(1100, 750); m_clock.start();
    auto* layout = new QVBoxLayout(this);
    m_windowedMargins = layout->contentsMargins();
    m_controls = new QWidget(this); m_controls->setObjectName(QStringLiteral("streamGridControls"));
    auto* controls = new QHBoxLayout(m_controls); controls->setContentsMargins(0, 0, 0, 0);
    m_status = new QLabel(text("Connecting…"), m_controls); controls->addWidget(m_status); controls->addStretch(1);
    auto* self = new QCheckBox(text("Show myself"), m_controls); self->setObjectName(QStringLiteral("streamGridShowSelf"));
    self->setChecked(m_showSelf); controls->addWidget(self);
    connect(self, &QCheckBox::toggled, this, [this](bool enabled) {
        m_showSelf = enabled;
        ++m_revision;
        if (!enabled) arrange(); // Сначала спрятать плитку, затем освободить её кадр.
        for (auto& tile : m_tiles) if (tile.self) updatePreview(tile);
        if (enabled) arrange(); // К первому show уже есть кадр.
        updateStatus();
        DEBUG_INFO(DEBUG_CATEGORY_STREAM, "desktop multiview show self group=%s enabled=%d tiles=%d", qPrintable(m_group), enabled, tileCount());
        emit showSelfChanged(enabled);
    });
    m_fullscreen = streamViewButton(m_controls, text("Fullscreen"), QStyle::SP_TitleBarMaxButton);
    m_fullscreen->setObjectName(QStringLiteral("streamGridFullscreen")); controls->addWidget(m_fullscreen);
    m_close = streamViewButton(m_controls, text("Close"), QStyle::SP_TitleBarCloseButton);
    m_close->setObjectName(QStringLiteral("streamGridClose")); controls->addWidget(m_close);
    updateControlIcons();
    connect(m_fullscreen, &QPushButton::clicked, this, [this] { if (isFullScreen()) showNormal(); else showFullScreen(); });
    connect(m_close, &QPushButton::clicked, this, &QWidget::close);
    auto* escape = new QShortcut(QKeySequence(Qt::Key_Escape), this); escape->setContext(Qt::WidgetWithChildrenShortcut);
    connect(escape, &QShortcut::activated, this, [this] {
        if (!m_focused.isEmpty()) restoreGrid();
        else if (isFullScreen()) showNormal();
        else close();
    });
    auto* tiles = new QWidget(this);
    m_grid = new QGridLayout(tiles); m_grid->setContentsMargins(0, 0, 0, 0); m_grid->setSpacing(4);
    layout->addWidget(m_controls);
    layout->addWidget(tiles, 1);
    setupSpeakerLayout();
    if (isWindow()) new FramelessWindowChrome(*this, {m_controls, tiles});
    m_watching = gui_stream_watch(m_group, m_owner);
    connect(&m_timer, &QTimer::timeout, this, &StreamGridWindow::tick); m_timer.start(250);
    DEBUG_INFO(DEBUG_CATEGORY_STREAM, "desktop multiview opened group=%s owner=%llu frameless=%d controls=top",
                qPrintable(m_group), (unsigned long long)m_owner, isWindow());
}

StreamGridWindow::~StreamGridWindow() { stop(); }

/* Self получает прямую поверхность издателя, без декодера, reader и входа микшера. */
void StreamGridWindow::createTile(Tile& tile) {
    if (!m_numbers.contains(tile.source)) m_numbers.insert(tile.source, m_numbers.size() + 1);
    tile.number = m_numbers.value(tile.source);
    ++m_revision;
    if (tile.self) {
        tile.widget = new QWidget(m_grid->parentWidget());
        tile.widget->setObjectName(QStringLiteral("streamPreview_%1").arg(tile.source));
        auto* layout = new QVBoxLayout(tile.widget); layout->setContentsMargins(3, 3, 3, 3); layout->setSpacing(2);
        tile.title = new QLabel(tile.name, tile.widget); tile.title->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
        tile.title->setTextFormat(Qt::PlainText); tile.title->setToolTip(tile.name);
        tile.status = new QLabel(text("Connecting…"), tile.widget);
#ifdef HAVE_STREAM_CAPTURE
        auto* preview = new StreamPreviewWidget(tile.widget); preview->setObjectName(QStringLiteral("streamGridLocalPreview"));
        tile.video = preview;
#else
        auto* unavailable = new QLabel(text("Video capture requires Qt Multimedia and FFmpeg"), tile.widget);
        unavailable->setAlignment(Qt::AlignLeft | Qt::AlignTop); unavailable->setWordWrap(true); tile.video = unavailable;
#endif
        tile.video->setToolTip(text("Manage stream")); layout->addWidget(tile.video, 1);
        layout->addWidget(tile.title); layout->addWidget(tile.status);
        updatePreview(tile);
        DEBUG_INFO(DEBUG_CATEGORY_STREAM, "desktop multiview local preview group=%s source=%s epoch=%llx decoder=0 audio=0",
            qPrintable(m_group), tile.source.toHex().constData(), (unsigned long long)tile.epoch);
    } else {
        tile.player = new StreamPlayerWindow(m_group, tile.source, tile.epoch, tile.name, m_grid->parentWidget(), true);
        tile.widget = tile.player; tile.video = tile.player->findChild<VideoRenderWidget*>();
        connect(tile.player, &StreamPlayerWindow::fullscreenRequested, this,
            [this] { if (isFullScreen()) showNormal(); else showFullScreen(); });
        connect(tile.player, &StreamPlayerWindow::closeRequested, this, &StreamGridWindow::restoreGrid);
        connect(tile.player, &StreamPlayerWindow::retryRequested, this, [this, player = QPointer<StreamPlayerWindow>(tile.player)] {
            if (m_closed || !player) return;
            for (auto& t : m_tiles) if (t.listed && t.player == player) {
                removeTile(t);
                t.retryAt = 0; t.failures = 0;
                createTile(t); arrange(); return;
            }
        }, Qt::QueuedConnection);
    }
    if (!tile.video) {
        DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "desktop multiview tile has no video source=%s", tile.source.toHex().constData()); return;
    }
    tile.video->installEventFilter(this);
    for (auto* child : tile.video->findChildren<QWidget*>()) child->installEventFilter(this);
}

/* QVariant хранит CPU QImage; очистка локального preview не затрагивает capture-процесс. */
void StreamGridWindow::setLocalPreview(const QString& group, const QVariant& frame) {
    if (m_closed || group != m_group) return;
    m_preview = frame;
    if (m_showSelf) for (auto& tile : m_tiles) if (tile.self) updatePreview(tile);
}

void StreamGridWindow::updatePreview(Tile& tile) {
#ifdef HAVE_STREAM_CAPTURE
    const auto frame = m_showSelf ? m_preview.value<QImage>() : QImage{};
    static_cast<StreamPreviewWidget*>(tile.video)->submitFrame(frame);
    tile.status->setVisible(!m_speaker && frame.isNull());
    if (!frame.isNull() && !tile.previewPresented)
        DEBUG_INFO(DEBUG_CATEGORY_STREAM, "desktop multiview first local frame source=%s size=%dx%d decoder=0 audio=0",
            tile.source.toHex().constData(), frame.width(), frame.height());
    tile.previewPresented = !frame.isNull();
#else
    Q_UNUSED(tile);
#endif
}

int StreamGridWindow::tileCount() const {
    return static_cast<int>(std::count_if(m_tiles.begin(), m_tiles.end(), [this](const auto& tile) { return !tile.self || m_showSelf; }));
}

void StreamGridWindow::updateStatus() {
    if (!m_catalogueReady) return;
    const int count = std::count_if(m_tiles.begin(), m_tiles.end(), [this](const auto& tile) { return tile.listed && (!tile.self || m_showSelf); });
    const bool ownHidden = !m_showSelf && std::any_of(m_tiles.begin(), m_tiles.end(), [](const auto& tile) { return tile.self && tile.listed; });
    m_status->setText(count ? text("Active streams: %1").arg(count) :
        ownHidden ? text("Your stream is hidden") : text("Waiting for active streams…"));
}

/* Изменяется лишь видимость/геометрия: все удалённые players и их аудиочасы продолжают работать. */
void StreamGridWindow::activateTile(const QByteArray& source) {
    auto tile = std::find_if(m_tiles.begin(), m_tiles.end(), [source](const auto& tile) { return tile.source == source; });
    if (m_closed || tile == m_tiles.end()) {
        DEBUG_WARN(DEBUG_CATEGORY_STREAM, "desktop multiview click on removed source=%s", source.toHex().constData()); return;
    }
    if (m_speaker) {
        if ((tile->self && !m_showSelf) || (tile->player && tile->player->finished())) return;
        setPinned(m_pinned == tile->number ? 0 : tile->number, "mouse");
    } else if (tile->self) {
        if (!m_showSelf || !m_focused.isEmpty()) return;
        DEBUG_INFO(DEBUG_CATEGORY_STREAM, "desktop multiview opens publisher group=%s source=%s",
            qPrintable(m_group), source.toHex().constData());
        emit publishRequested(m_group);
    } else if (m_focused == source) restoreGrid();
    else {
        if (m_focused.isEmpty()) m_gridWindowState = windowState();
        m_focused = source; arrange(); showFullScreen();
        DEBUG_INFO(DEBUG_CATEGORY_STREAM, "desktop multiview focus source=%s players_preserved=%zu",
            source.toHex().constData(), m_tiles.size());
    }
}

void StreamGridWindow::restoreGrid() {
    if (m_focused.isEmpty()) return;
    DEBUG_INFO(DEBUG_CATEGORY_STREAM, "desktop multiview returns to grid source=%s players_preserved=%zu",
        m_focused.toHex().constData(), m_tiles.size());
    m_focused.clear(); setWindowState(m_gridWindowState); arrange();
}

/* Не перехватываем drag/колесо zoom. Активация после release даёт VideoRenderWidget завершить drag. */
bool StreamGridWindow::eventFilter(QObject* watched, QEvent* event) {
    if (m_speaker && event->type() == QEvent::Wheel && m_scroll->isVisible()) {
        auto* wheel = static_cast<QWheelEvent*>(event);
#if QT_VERSION >= QT_VERSION_CHECK(5, 14, 0)
        const auto point = m_rail->mapFromGlobal(wheel->globalPosition().toPoint());
#else
        const auto point = m_rail->mapFromGlobal(wheel->globalPos());
#endif
        if (m_rail->rect().contains(point) && wheel->modifiers() == Qt::NoModifier) {
            const auto delta = wheel->pixelDelta().y() ? wheel->pixelDelta().y()
                : qRound(wheel->angleDelta().y() / 120.0 * m_scroll->singleStep() * QApplication::wheelScrollLines());
            m_scroll->setValue(m_scroll->value() - delta); wheel->accept(); return true;
        }
    }
    if (watched == m_rail) return false;
    if (m_grid && watched == m_grid->parentWidget()) {
        if (m_speaker && event->type() == QEvent::Resize) resizeSpeakerArea();
        return false; // Всплывшее на фон нажатие не меняет источник жеста.
    }
    if (isFullScreen() && !m_focused.isEmpty()) return QWidget::eventFilter(watched, event); // Жест обрабатывает развёрнутый player.
    if (event->type() != QEvent::MouseButtonPress && event->type() != QEvent::MouseMove && event->type() != QEvent::MouseButtonRelease)
        return QWidget::eventFilter(watched, event);
    auto* mouse = static_cast<QMouseEvent*>(event);
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
    const auto position = mouse->globalPosition().toPoint();
#else
    const auto position = mouse->globalPos();
#endif
    if (event->type() == QEvent::MouseButtonPress) {
        if (mouse->button() == Qt::LeftButton) { m_pressed = watched; m_pressPosition = position; m_dragged = false; }
    } else if (event->type() == QEvent::MouseMove && m_pressed == watched) {
        if ((position - m_pressPosition).manhattanLength() >= QApplication::startDragDistance()) m_dragged = true;
    } else if (event->type() == QEvent::MouseButtonRelease && m_pressed == watched) {
        m_pressed = nullptr;
        if (mouse->button() == Qt::LeftButton && !m_dragged &&
            (position - m_pressPosition).manhattanLength() < QApplication::startDragDistance()) {
            for (const auto& tile : m_tiles) if (tile.video && (tile.video == watched || tile.video->isAncestorOf(qobject_cast<QWidget*>(watched)))) {
                DEBUG_TRACE(DEBUG_CATEGORY_STREAM, "multiview click number=%d source=%s mode=%s", tile.number,
                            tile.source.toHex().constData(), m_speaker ? "speaker" : "tiles");
                QMetaObject::invokeMethod(this, [this, surface = QPointer<QWidget>(tile.video), source = tile.source] {
                    if (surface && std::any_of(m_tiles.begin(), m_tiles.end(), [&](const Tile& t) { return t.video == surface; }))
                        activateTile(source);
                }, Qt::QueuedConnection); break;
            }
        }
    }
    return QWidget::eventFilter(watched, event);
}

/* Сверяем идентичности, не трогая остальные players при добавлении, удалении или новой эпохе. */
void StreamGridWindow::onSources(const uint8_t* data, int length) {
    if (m_closed) return;
    StreamSourceSnapshot snapshot;
    if (!parseStreamSources(data, length, snapshot) || snapshot.group != m_group) return;
    m_catalogueReady = snapshot.valid;
    if (!m_catalogueReady) {
        m_status->setText(text("Stream list temporarily unavailable"));
        DEBUG_WARN(DEBUG_CATEGORY_STREAM, "desktop multiview preserves tiles: catalogue unavailable group=%s",
                    qPrintable(m_group)); return;
    }
    bool changed = false;
    for (auto& tile : m_tiles) {
        auto source = std::find_if(snapshot.sources.begin(), snapshot.sources.end(), [&](const auto& s) { return s.id == tile.source; });
        if (source == snapshot.sources.end()) {
            if (tile.listed) DEBUG_INFO(DEBUG_CATEGORY_STREAM, "desktop multiview source absent source=%s preserve_viewer=%d",
                tile.source.toHex().constData(), !tile.self);
            tile.listed = false;
            continue;
        }
        tile.listed = true;
        if (tile.epoch == source->epoch && tile.self == source->self) {
            if (tile.name != source->name) {
                const QString previous = tile.name; tile.name = source->name;
                if (tile.self) { tile.title->setText(tile.name); tile.title->setToolTip(tile.name); }
                else tile.player->setSourceName(tile.name);
                if (m_speaker) changed = true;
                DEBUG_INFO(DEBUG_CATEGORY_STREAM, "desktop multiview source renamed group=%s source=%s epoch=%llx self=%d old=%s new=%s",
                    qPrintable(m_group), tile.source.toHex().constData(), (unsigned long long)tile.epoch,
                    tile.self, qPrintable(previous), qPrintable(tile.name));
            }
            continue;
        }
        if (m_focused == tile.source) restoreGrid();
        removeTile(tile);
        tile = Tile{source->id, source->epoch, source->name, source->self}; createTile(tile);
        changed = true;
    }
    for (const auto& source : snapshot.sources) {
        if (std::any_of(m_tiles.begin(), m_tiles.end(), [&](const auto& tile) { return tile.source == source.id; })) continue;
        Tile tile{source.id, source.epoch, source.name, source.self}; createTile(tile);
        m_tiles.push_back(std::move(tile)); changed = true;
    }
    updateStatus();
    if (changed) arrange();
    tick();
}

/* Меняется только геометрия QWidget: decoder, media handle и audio clock остаются прежними. */
void StreamGridWindow::arrange() {
    while (auto* item = m_grid->takeAt(0)) delete item;
    for (int i = 0; i < m_side; ++i) { m_grid->setRowStretch(i, 0); m_grid->setColumnStretch(i, 0); }
    if (m_speaker) {
        m_side = 0; m_controls->show(); updateSpeaker(false); placeSpeakers(false); syncFullscreenVideo(); return;
    }
    const int count = tileCount();
    m_side = static_cast<int>(std::ceil(std::sqrt(static_cast<double>(count))));
    if (!m_focused.isEmpty() && std::none_of(m_tiles.begin(), m_tiles.end(), [this](const auto& tile) { return tile.source == m_focused; })) {
        DEBUG_INFO(DEBUG_CATEGORY_STREAM, "desktop multiview focused source removed source=%s", m_focused.toHex().constData());
        m_focused.clear(); setWindowState(m_gridWindowState);
    }
    const int rows = m_side ? (count + m_side - 1) / m_side : 0;
    for (int i = 0; i < rows; ++i) m_grid->setRowStretch(i, 1);
    for (int i = 0; i < m_side; ++i) m_grid->setColumnStretch(i, 1);
    StreamPlayerWindow* bottomPlayer = nullptr;
    for (const auto& tile : m_tiles) if (tile.player) bottomPlayer = tile.player;
    int cell = 0;
    for (auto& tile : m_tiles) {
        if (tile.player) {
            tile.player->setWindowControlsVisible(m_focused == tile.source);
            tile.player->setPlaybackSwitchVisible(!m_focused.isEmpty() ? m_focused == tile.source : tile.player == bottomPlayer);
        }
        if ((tile.self && !m_showSelf) || (!m_focused.isEmpty() && m_focused != tile.source)) { tile.widget->hide(); continue; }
        if (!m_focused.isEmpty()) m_grid->addWidget(tile.widget, 0, 0, rows, m_side);
        else { m_grid->addWidget(tile.widget, cell / m_side, cell % m_side); ++cell; }
        tile.widget->show();
    }
    m_controls->setVisible(m_focused.isEmpty());
    syncFullscreenVideo();
    DEBUG_INFO(DEBUG_CATEGORY_STREAM, "desktop multiview layout group=%s tiles=%d grid=%dx%d focused=%s mode_switch=bottom_telemetry_row",
                qPrintable(m_group), count, m_side, rows, m_focused.toHex().constData());
}

void StreamGridWindow::changeEvent(QEvent* event) {
    QWidget::changeEvent(event);
    if (event->type() == QEvent::WindowStateChange) syncFullscreenVideo();
    else if (event->type() == QEvent::PaletteChange && m_close) updateControlIcons();
}

void StreamGridWindow::updateControlIcons() {
    m_fullscreen->setIcon(CaptureControls::controlIcon(palette(), "fullscreen"));
    m_close->setIcon(CaptureControls::controlIcon(palette(), "close"));
}

void StreamGridWindow::syncFullscreenVideo() {
    if (!m_grid) return;
    const bool fullscreen = isFullScreen() && !m_focused.isEmpty();
    const bool upscaleToFit = isFullScreen() || isMaximized();
    if (fullscreen) m_pressed = nullptr;
    layout()->setContentsMargins(fullscreen ? QMargins() : m_windowedMargins);
    for (auto& tile : m_tiles) if (tile.player)
        tile.player->setVideoPresentation(fullscreen && m_focused == tile.source, upscaleToFit || (m_speaker && tile.number == m_displayed));
}

/* Сбой одного decoder повторяется с backoff, окончание и исчезновение не сбрасывают соседние плитки. */
void StreamGridWindow::tick() {
    if (m_closed) return;
    if (!m_watching) m_watching = gui_stream_watch(m_group, m_owner);
    bool changed = false;
    qint64 now = m_clock.elapsed();
    StreamStartupLoad heaviest;
    StreamPlayerWindow* candidate = nullptr;
    for (auto it = m_tiles.begin(); it != m_tiles.end();) {
        if (!it->listed) {
            if (it->self || it->player->finished()) {
                DEBUG_INFO(DEBUG_CATEGORY_STREAM, "desktop multiview absent source finished source=%s self=%d",
                    it->source.toHex().constData(), it->self);
                removeTile(*it); it = m_tiles.erase(it); changed = true; continue;
            }
        } else if (!it->self && it->player->failed()) {
            if (!it->retryAt) {
                it->retryAt = now + std::min(10000u, 500u << std::min(it->failures++, 5u));
                DEBUG_WARN(DEBUG_CATEGORY_STREAM, "desktop multiview retry source=%s attempt=%u delay_ms=%lld",
                            it->source.toHex().constData(), it->failures, (long long)(it->retryAt - now));
            } else if (now >= it->retryAt) {
                removeTile(*it); createTile(*it);
                it->retryAt = 0; changed = true;
            }
        }
        if (it->listed && it->player) {
            const auto load = it->player->startupLoad();
            if (load.heavierThan(heaviest)) { candidate = it->player; heaviest = load; }
        }
        ++it;
    }
    if (candidate && heaviest.windows >= 2 && candidate->stopOverloadedDecoder()) {
        DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "desktop multiview stopped overloaded viewer cost=%llu, rechecking remaining viewers",
            (unsigned long long)heaviest.cost);
        for (auto& tile : m_tiles) if (tile.player && tile.player != candidate) tile.player->resetStartupLoad();
    }
    if (changed) arrange();
    else if (m_speaker) updateSpeaker();
}

void StreamGridWindow::stop() {
    if (m_closed) return;
    m_closed = true; m_timer.stop(); gui_stream_watch({}, m_owner);
    for (auto& tile : m_tiles) { discardSpeaker(tile); delete tile.widget; }
    m_tiles.clear();
    m_preview.clear();
    DEBUG_INFO(DEBUG_CATEGORY_STREAM, "desktop multiview closed group=%s", qPrintable(m_group));
}
void StreamGridWindow::stopForPhone() {
    hide(); m_closed = true; m_timer.stop(); gui_stream_watch({}, m_owner);
    for (auto& tile : m_tiles) { discardSpeaker(tile); if (tile.player) tile.player->stopAsync(); }
    DEBUG_INFO(DEBUG_CATEGORY_STREAM, "multiview stopping for phone group=%s", qPrintable(m_group));
}
bool StreamGridWindow::released() const {
    for (const auto& tile : m_tiles) if (tile.player && !tile.player->released()) return false;
    for (const auto& player : m_retiredPlayers) if (player && !player->released()) return false;
    return true;
}

void StreamGridWindow::removeTile(Tile& tile) {
    discardSpeaker(tile);
    if (!tile.player || !tile.player->asynchronousOutput()) { delete tile.widget; return; }
    m_grid->removeWidget(tile.widget);
    m_retiredPlayers.erase(std::remove_if(m_retiredPlayers.begin(), m_retiredPlayers.end(),
                                         [](const auto& p) { return p.isNull(); }), m_retiredPlayers.end());
    m_retiredPlayers.emplace_back(tile.player);
    tile.player->retire();
}

bool StreamGridWindow::asynchronousOutput() const {
    for (const auto& tile : m_tiles) if (tile.player && tile.player->asynchronousOutput()) return true;
    for (const auto& player : m_retiredPlayers) if (player && !player->released()) return true;
    return false;
}

void StreamGridWindow::retire() {
    if (m_retiring) return;
    m_retiring = true;
    if (!asynchronousOutput()) { hide(); stop(); deleteLater(); return; }
    stopForPhone();
    auto* timer = new QTimer(this);
    connect(timer, &QTimer::timeout, this, [this, timer] {
        if (released()) { timer->stop(); deleteLater(); }
    });
    timer->start(15);
}

void StreamGridWindow::closeEvent(QCloseEvent* event) {
    if (!asynchronousOutput()) { stop(); QWidget::closeEvent(event); return; }
    if (testAttribute(Qt::WA_DeleteOnClose)) { event->ignore(); retire(); }
    else { stopForPhone(); QWidget::closeEvent(event); }
}
