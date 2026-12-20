#include "mp3_player_window.h"
#include "frameless_window_chrome.h"
#include "../../cgathui_common/mp3/mp3_audio_curve.h"
#include "mp3_duck_controls.h"
#include "mp3_mouse_slider.h"
#include "mp3_spectrum.h"
#include "chat/chat_mp3.h"
#include "debug_config.h"
#include "outline_icon.h"
#include "sound_manager.h"
#include <QApplication>
#include <QFileDialog>
#include <QFileInfo>
#include <QFontDatabase>
#include <QFrame>
#include <QHBoxLayout>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QListWidget>
#include <QPainter>
#include <QScrollBar>
#include <QSet>
#include <QSignalBlocker>
#include <QStyledItemDelegate>
#include <QToolButton>
#include <QVBoxLayout>
#include <QWheelEvent>
#include <algorithm>
#include <random>
#include <vector>

namespace {
constexpr int PositionMax = 10000;
constexpr int RemoteScrubTimeoutMs = 1100;
constexpr int TrackDurationRole = Qt::UserRole + 1;
constexpr int VolumeKeyStep = 5;
constexpr int SeekWheelSeconds = 2;
constexpr auto ConsoleAccent = "#79d7ea";
constexpr auto ConsoleText = "#e2ecf5";
enum class Glyph { Single, RepeatTrack, RepeatList, ShuffleList, Play, Pause, Next, Add, AddFolder, Remove, Power, Close };

QIcon playerIcon(Glyph glyph, const QColor& color = QColor(ConsoleText)) {
    QPainterPath path;
    switch (glyph) {
    case Glyph::Single:
        path.addEllipse(QRectF(3, 3, 18, 18)); path.addRect(9, 9, 6, 6);
        break;
    case Glyph::RepeatTrack:
    case Glyph::RepeatList:
        path.moveTo(4, 12); path.lineTo(4, 7); path.quadTo(4, 5, 6, 5); path.lineTo(20, 5);
        path.moveTo(17, 2); path.lineTo(20, 5); path.lineTo(17, 8);
        path.moveTo(20, 12); path.lineTo(20, 17); path.quadTo(20, 19, 18, 19); path.lineTo(4, 19);
        path.moveTo(7, 16); path.lineTo(4, 19); path.lineTo(7, 22);
        if (glyph == Glyph::RepeatTrack) { path.moveTo(10, 11); path.lineTo(12, 9); path.lineTo(12, 15); }
        break;
    case Glyph::ShuffleList:
        path.moveTo(3, 6); path.lineTo(6, 6); path.lineTo(16, 18); path.lineTo(21, 18);
        path.moveTo(18, 15); path.lineTo(21, 18); path.lineTo(18, 21);
        path.moveTo(3, 18); path.lineTo(6, 18); path.lineTo(9, 14);
        path.moveTo(14, 9); path.lineTo(16, 6); path.lineTo(21, 6);
        path.moveTo(18, 3); path.lineTo(21, 6); path.lineTo(18, 9);
        break;
    case Glyph::Play:
        path.moveTo(7, 5); path.lineTo(18, 12); path.lineTo(7, 19); path.closeSubpath();
        break;
    case Glyph::Pause:
        path.addRect(6, 5, 3, 14); path.addRect(15, 5, 3, 14);
        break;
    case Glyph::Next:
        path.moveTo(19, 6); path.lineTo(19, 18);
        path.moveTo(6, 5); path.lineTo(16, 12); path.lineTo(6, 19); path.closeSubpath();
        break;
    case Glyph::Add:
        path.moveTo(5, 12); path.lineTo(19, 12); path.moveTo(12, 5); path.lineTo(12, 19);
        break;
    case Glyph::AddFolder:
        path.moveTo(3, 7); path.lineTo(3, 4); path.lineTo(10, 4); path.lineTo(13, 7);
        path.lineTo(21, 7); path.lineTo(21, 20); path.lineTo(3, 20); path.closeSubpath();
        path.moveTo(8, 13); path.lineTo(16, 13); path.moveTo(12, 9); path.lineTo(12, 17);
        break;
    case Glyph::Remove:
        path.moveTo(6, 12); path.lineTo(18, 12);
        break;
    case Glyph::Power:
        path.arcMoveTo(QRectF(5, 5, 14, 14), 125);
        path.arcTo(QRectF(5, 5, 14, 14), 125, 290);
        path.moveTo(12, 4); path.lineTo(12, 12);
        break;
    case Glyph::Close:
        path.moveTo(6, 6); path.lineTo(18, 18); path.moveTo(6, 18); path.lineTo(18, 6);
        break;
    }
    return outlineIcon(path, color, 19);
}

QString clockText(qint64 frames, int rate) {
    const qint64 seconds = rate > 0 ? frames / rate : 0;
    return QStringLiteral("%1:%2").arg(seconds / 60, 2, 10, QLatin1Char('0')).arg(seconds % 60, 2, 10, QLatin1Char('0'));
}

// Ширина строки ограничена видимой областью, и вся строка принимает нажатия и перетаскивание.
class Mp3PlaylistDelegate final : public QStyledItemDelegate {
public:
    explicit Mp3PlaylistDelegate(QListWidget* list) : QStyledItemDelegate(list), m_list(list) {}
    QSize sizeHint(const QStyleOptionViewItem& option, const QModelIndex& index) const override {
        return {m_list->viewport()->width(), QStyledItemDelegate::sizeHint(option, index).height()};
    }

    void paint(QPainter* painter, const QStyleOptionViewItem& option, const QModelIndex& index) const override {
        QStyleOptionViewItem row(option);
        initStyleOption(&row, index);
        const auto duration = index.data(TrackDurationRole).toString();
        const auto* style = row.widget ? row.widget->style() : QApplication::style();
        const int timeWidth = row.fontMetrics.horizontalAdvance(duration);
        const int right = row.rect.right() - 8;
        const QRect timeRect(right - timeWidth + 1, row.rect.y(), timeWidth, row.rect.height());
        const int nameLeft = style->subElementRect(QStyle::SE_ItemViewItemText, &row, row.widget).left();
        if (!duration.isEmpty()) row.text = row.fontMetrics.elidedText(row.text, row.textElideMode, std::max(0, timeRect.left() - nameLeft - 12));
        style->drawControl(QStyle::CE_ItemViewItem, &row, painter, row.widget);
        painter->save();
        painter->setFont(row.font);
        const auto role = row.state.testFlag(QStyle::State_Selected) ? QPalette::HighlightedText : QPalette::Text;
        style->drawItemText(painter, timeRect, Qt::AlignRight | Qt::AlignVCenter | Qt::TextSingleLine,
                            row.palette, row.state.testFlag(QStyle::State_Enabled), duration, role);
        painter->restore();
    }

private:
    const QListWidget* m_list;
};
}

class Mp3PlaylistView final : public QListWidget {
public:
    explicit Mp3PlaylistView(QWidget* parent) : QListWidget(parent) {
        m_dragScroll.setInterval(45);
        connect(&m_dragScroll, &QTimer::timeout, this, [this] {
            const int direction = dragScrollDirection();
            if (!direction) { m_dragScroll.stop(); return; }
            verticalScrollBar()->triggerAction(direction < 0 ? QAbstractSlider::SliderSingleStepSub : QAbstractSlider::SliderSingleStepAdd);
            viewport()->update();
        });
    }

    std::function<void(const QStringList&, int)> moveRows;
    std::function<void()> removeRows, playRow;

    QStringList selectedIds() const {
        QStringList ids;
        for (const auto* item : selectedItems()) ids.append(item->data(Qt::UserRole).toString());
        return ids;
    }

    void setPlayingRow(int row) {
        for (int i = 0; i < count(); ++i) {
            auto* track = item(i);
            const auto& icon = i == row ? m_playingIcon : m_idleIcon;
            if (track->icon().cacheKey() != icon.cacheKey()) track->setIcon(icon);
        }
    }

    void scrollMovedRows(int first, int last, int direction) {
        // Учитываем целый смежный блок, даже если его край до движения был упёрт в границу списка.
        while (first > 0 && item(first - 1)->isSelected()) --first;
        while (last + 1 < count() && item(last + 1)->isSelected()) ++last;
        const auto* above = item(std::max(0, first - 1));
        const auto* below = item(std::min(count() - 1, last + 1));
        executeDelayedItemsLayout();
        const int span = visualItemRect(below).bottom() - visualItemRect(above).top() + 1;
        if (span <= viewport()->height()) {
            scrollToItem(above); scrollToItem(below);
        } else if (direction < 0) scrollToItem(above, PositionAtTop);
        else scrollToItem(below, PositionAtBottom);
    }

    void cancelDrag() {
        if (m_dragIds.isEmpty()) return;
        m_dragIds.clear(); m_dragScroll.stop(); setState(NoState);
        viewport()->unsetCursor(); viewport()->update();
    }

protected:
    bool event(QEvent* event) override {
        if (event->type() == QEvent::Hide || event->type() == QEvent::WindowDeactivate) cancelDrag();
        return QListWidget::event(event);
    }

    void keyPressEvent(QKeyEvent* event) override {
        if ((event->modifiers() & ~Qt::KeypadModifier) == Qt::NoModifier) {
            if (!m_dragIds.isEmpty() && event->key() == Qt::Key_Escape) { cancelDrag(); event->accept(); return; }
            if (event->key() == Qt::Key_Delete) { event->accept(); if (!event->isAutoRepeat()) removeRows(); return; }
            if (event->key() == Qt::Key_Return || event->key() == Qt::Key_Enter) {
                event->accept(); if (!event->isAutoRepeat()) playRow(); return;
            }
        }
        QListWidget::keyPressEvent(event);
    }

    void startDrag(Qt::DropActions) override {
        // Остаёмся в обычном цикле событий окна, чтобы системный drag не перехватывал колесо.
        m_dragIds = selectedIds();
        if (m_dragIds.isEmpty()) return;
        viewport()->setCursor(Qt::ClosedHandCursor);
        updateDrag();
        DEBUG_TRACE(DEBUG_CATEGORY_MEDIA, "MP3 player: playlist drag started rows=%lld", (long long)m_dragIds.size());
    }

    void mouseMoveEvent(QMouseEvent* event) override {
        m_dragPoint = event->pos();
        if (!(event->buttons() & Qt::LeftButton)) cancelDrag();
        if (m_dragIds.isEmpty()) { QListWidget::mouseMoveEvent(event); return; }
        updateDrag();
        event->accept();
    }

    void mouseReleaseEvent(QMouseEvent* event) override {
        if (m_dragIds.isEmpty() || event->button() != Qt::LeftButton) { QListWidget::mouseReleaseEvent(event); return; }
        const int before = dropRow(event->pos());
        const auto ids = m_dragIds;
        cancelDrag();
        if (before >= 0) moveRows(ids, before);
        DEBUG_TRACE(DEBUG_CATEGORY_MEDIA, "MP3 player: playlist drag finished before=%d", before);
        event->accept();
    }

    void wheelEvent(QWheelEvent* event) override {
        QListWidget::wheelEvent(event);
        if (m_dragIds.isEmpty()) return;
        m_dragPoint = event->position().toPoint();
        updateDrag();
    }

    void paintEvent(QPaintEvent* event) override {
        QListWidget::paintEvent(event);
        if (m_dragIds.isEmpty()) return;
        const int before = dropRow(m_dragPoint);
        if (before < 0 || !count()) return;
        const int edge = before == count() ? visualItemRect(item(count() - 1)).bottom() + 1 : visualItemRect(item(before)).top();
        const int y = std::clamp(edge, 1, std::max(1, viewport()->height() - 1));
        QPainter painter(viewport());
        painter.setPen(QPen(QColor(ConsoleAccent), 2));
        painter.drawLine(1, y, viewport()->width() - 2, y);
    }

private:
    int dropRow(QPoint point) const {
        if (!viewport()->rect().contains(point)) return -1;
        const auto* target = itemAt(point);
        return target ? row(target) + int(point.y() > visualItemRect(target).center().y()) : count();
    }

    int dragScrollDirection() const {
        if (m_dragIds.isEmpty() || !viewport()->rect().contains(m_dragPoint)) return 0;
        constexpr int Margin = 18;
        if (m_dragPoint.y() < Margin) return -1;
        if (m_dragPoint.y() >= viewport()->height() - Margin) return 1;
        return 0;
    }

    void updateDrag() {
        if (!dragScrollDirection()) m_dragScroll.stop();
        else if (!m_dragScroll.isActive()) m_dragScroll.start();
        viewport()->update();
    }

    QStringList m_dragIds;
    QPoint m_dragPoint;
    QTimer m_dragScroll;
    // Пустой значок занимает столько же места, поэтому строки не меняют геометрию при переключении.
    const QIcon m_playingIcon = playerIcon(Glyph::Play, QColor(ConsoleAccent));
    const QIcon m_idleIcon = playerIcon(Glyph::Play, Qt::transparent);
};

Mp3HostDuckSettings Mp3HostDuckSettings::restore(const QString& saved, const QString& capture, bool* migrated) {
    using namespace Mp3NetworkAudio;
    if (migrated) *migrated = false;
    Mp3HostDuckSettings result{0, DefaultDuckHoldMs};
    if (!saved.isEmpty()) {
        const auto doc = QJsonDocument::fromJson(saved.toUtf8());
        const int db = doc.object().value("db").toInt(-1), hold = doc.object().value("hold_ms").toInt(-1);
        if (db < 0 || db > MaxDuckDb || hold < 0 || hold > MaxDuckHoldMs)
            DEBUG_WARN(DEBUG_CATEGORY_VAD, "MP3 host: invalid saved VAD duck depth_db=%d hold_ms=%d", db, hold);
        if (db >= 0 && db <= MaxDuckDb) result.depthDb = db;
        if (hold >= 0 && hold <= MaxDuckHoldMs) result.holdMs = Mp3DuckControls::holdStep(hold) * Mp3DuckControls::HoldStepMs;
        return result;
    }
    if (capture.isEmpty()) return result;
    const auto doc = QJsonDocument::fromJson(capture.toUtf8());
    if (!doc.isObject()) {
        DEBUG_WARN(DEBUG_CATEGORY_VAD, "MP3 host: cannot read old VAD duck depth from invalid capture settings"); return result;
    }
    const auto old = doc.object().value("mixer_duck_db");
    if (old.isUndefined()) return result;
    const int db = old.toInt(-1);
    if (db < 0 || db > MaxDuckDb) {
        DEBUG_WARN(DEBUG_CATEGORY_VAD, "MP3 host: invalid old VAD duck depth_db=%d", db); return result;
    }
    result.depthDb = db;
    if (migrated) *migrated = true;
    return result;
}

QString Mp3HostDuckSettings::serialize() const {
    return QString::fromUtf8(QJsonDocument(QJsonObject{{"db", depthDb}, {"hold_ms", holdMs}}).toJson(QJsonDocument::Compact));
}

Mp3PlayerWindow::Mp3PlayerWindow(QWidget* parent) : Mp3PlayerWindow(parent, {0, Mp3NetworkAudio::DefaultDuckHoldMs}) {}

Mp3PlayerWindow::Mp3PlayerWindow(QWidget* parent, Mp3HostDuckSettings duck) : QWidget(parent, Qt::Window | Qt::FramelessWindowHint) {
    setObjectName("mp3PlayerWindow");
    setAttribute(Qt::WA_StyledBackground);
    setStyleSheet(R"(
        QWidget#mp3PlayerWindow { background: #16212e; color: #e2ecf5; }
        QLabel { color: #e2ecf5; }
        QFrame#mp3Display, QFrame#mp3Transport, QFrame#mp3ListFrame { background: #101923; border: 1px solid #3a526a; border-radius: 6px; }
        QFrame#mp3Transport { background: #16212e; }
        QLabel#mp3Track { color: #79d7ea; }
        QLabel#mp3Time, QLabel#mp3ListHeading, QLabel#mp3VolumeLabel { color: #a8bacc; }
        QLabel#mp3Track, QLabel#mp3Time, QLabel#mp3ListHeading, QLabel#mp3VolumeLabel { background: transparent; border: none; }
        QLabel#mp3ListenerCount { background: #79d7ea; color: #101923; border-radius: 9px; padding: 0 4px; font-size: 11px; font-weight: bold; }
        QListWidget#mp3Playlist { background: #101923; color: #e2ecf5; border: none;
            selection-background-color: #183541; selection-color: #b6ecf6; }
        QListWidget#mp3Playlist::item { padding: 4px; border-bottom: 1px solid #202c3b; }
        QToolButton { background: #202c3b; border: 1px solid #3a526a; border-radius: 5px; padding: 4px; }
        QToolButton#mp3Analyzer { color: #b6ecf6; }
        QToolButton#mp3Play:enabled, QToolButton#mp3Power:checked { background: #183541; border-color: #51839b; }
        QToolButton:hover, QToolButton:focus, QToolButton#mp3Play:hover, QToolButton#mp3Power:checked:hover { background: #25485c; border-color: #79d7ea; }
        QToolButton:pressed, QToolButton#mp3Play:pressed, QToolButton#mp3Power:pressed { background: #101923; }
        QToolButton:disabled { background: #16212e; border-color: #283a4a; }
        QSlider::groove:horizontal { height: 4px; background: #283a4a; border-radius: 2px; }
        QSlider::sub-page:horizontal:enabled { background: #51839b; border-radius: 2px; }
        QSlider::handle:horizontal { width: 10px; margin: -3px 0; background: #79d7ea; border-radius: 3px; }
        QSlider::handle:horizontal:focus { background: #e2ecf5; }
        QSlider::handle:horizontal:disabled { background: #536a7c; }
    )");
    auto makeButton = [this](const char* name, const QString& caption, Glyph glyph) {
        auto* button = new QToolButton(this); button->setObjectName(QLatin1String(name));
        button->setIcon(playerIcon(glyph)); button->setIconSize(QSize(19, 19)); button->setFocusPolicy(Qt::NoFocus);
        button->setAccessibleName(caption); button->setToolTip(caption); return button;
    };
    auto* layout = new QVBoxLayout(this);
    layout->setSpacing(8);
    auto* header = new QHBoxLayout;
    auto* readout = new QVBoxLayout; readout->setSpacing(7);
    header->addLayout(readout, 1);
    auto* panel = new QFrame(this); panel->setObjectName("mp3Display");
    auto* deck = new QVBoxLayout(panel); deck->setContentsMargins(10, 7, 10, 7); deck->setSpacing(3);
    readout->addWidget(panel);
    auto* sound = SoundManager::instance();
    auto* spectrumColumn = new QVBoxLayout; spectrumColumn->setSpacing(4);
    auto* closeButton = makeButton("mp3Close", tr("Close"), Glyph::Close); closeButton->setFixedSize(24, 24);
    auto* analyzer = new QToolButton(this);
    analyzer->setText(tr("Analyzer")); analyzer->setObjectName("mp3Analyzer");
    connect(analyzer, &QToolButton::clicked, this, &Mp3PlayerWindow::analyzerRequested);
    auto* top = new QHBoxLayout;
    top->addStretch(); top->addWidget(analyzer); top->addWidget(closeButton);
    spectrumColumn->addLayout(top);
    connect(closeButton, &QToolButton::clicked, this, &QWidget::close);
    spectrumColumn->addWidget(new Mp3SpectrumWidget(sound->musicSpectrum(), [sound](int64_t now, Mp3SpectrumTap::Window& window) {
        return sound->readMusicSpectrum(now, window);
    }, this));
    header->addLayout(spectrumColumn);
    layout->addLayout(header);
    auto* display = new QHBoxLayout;
    const auto fixedFont = QFontDatabase::systemFont(QFontDatabase::FixedFont);
    m_trackLabel = new QLabel(panel); m_trackLabel->setObjectName("mp3Track");
    m_trackLabel->setTextFormat(Qt::PlainText); m_trackLabel->setFont(fixedFont);
    m_trackLabel->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    m_time = new QLabel(panel); m_time->setObjectName("mp3Time"); m_time->setFont(fixedFont);
    display->addWidget(m_trackLabel, 1); display->addWidget(m_time); deck->addLayout(display);

    auto* positionSlider = new Mp3MouseSlider(panel);
    m_position = positionSlider; m_position->setObjectName("mp3Position");
    m_position->setFocusPolicy(Qt::NoFocus);
    m_position->setRange(0, PositionMax); m_position->setAccessibleName(tr("Playback position"));
    deck->addWidget(m_position);

    auto* transport = new QFrame(this); transport->setObjectName("mp3Transport");
    auto* controls = new QHBoxLayout(transport); controls->setContentsMargins(7, 6, 9, 6); controls->setSpacing(5);
    m_mode = makeButton("mp3Mode", tr("Play one track"), Glyph::Single);
    m_play = makeButton("mp3Play", tr("Play"), Glyph::Play);
    m_play->setIcon(playerIcon(Glyph::Play, QColor(ConsoleAccent)));
    m_play->setFixedSize(46, 31);
    m_next = makeButton("mp3Next", tr("Next track"), Glyph::Next);
    controls->addWidget(m_mode); controls->addWidget(m_play); controls->addWidget(m_next); controls->addStretch();
    auto* volume = new QLabel(tr("Volume"), transport); volume->setObjectName("mp3VolumeLabel");
    m_volume = new Mp3MouseSlider(transport); m_volume->setObjectName("mp3Volume");
    m_volume->setFocusPolicy(Qt::NoFocus);
    m_volume->setRange(0, 100); m_volume->setValue(70); m_volume->setAccessibleName(volume->text());
    m_volume->setMinimumHeight(Mp3VolumeHitHeight); m_volume->setMaximumWidth(125);
    controls->addWidget(volume); controls->addWidget(m_volume, 1); readout->addWidget(transport);

    auto* listFrame = new QFrame(this); listFrame->setObjectName("mp3ListFrame");
    auto* listLayout = new QVBoxLayout(listFrame); listLayout->setContentsMargins(6, 5, 6, 5); listLayout->setSpacing(2);
    auto* heading = new QLabel(tr("Playlist"), listFrame); heading->setObjectName("mp3ListHeading"); heading->setFont(fixedFont);
    listLayout->addWidget(heading);
    m_list = new Mp3PlaylistView(listFrame); m_list->setObjectName("mp3Playlist"); m_list->setAccessibleName(tr("Playlist"));
    // Все мышиные команды оставляют клавиатуру плейлисту, в том числе после возврата в окно.
    setFocusProxy(m_list);
    m_list->setTabKeyNavigation(false);
    m_list->setFont(fixedFont); m_list->setSelectionMode(QAbstractItemView::ExtendedSelection);
    m_list->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_list->setTextElideMode(Qt::ElideRight); m_list->setResizeMode(QListView::Adjust);
    m_list->setItemDelegate(new Mp3PlaylistDelegate(m_list));
    m_list->setDragDropMode(QAbstractItemView::DragOnly);
    listLayout->addWidget(m_list, 1); layout->addWidget(listFrame, 1);
    auto* footer = new QHBoxLayout;
    m_add = makeButton("mp3Add", tr("Add MP3 files"), Glyph::Add);
    m_addFolder = makeButton("mp3AddFolder", tr("Add MP3 folder"), Glyph::AddFolder);
    m_delete = makeButton("mp3Delete", tr("Remove selected tracks"), Glyph::Remove);
    m_power = makeButton("mp3Power", tr("Turn player on"), Glyph::Power); m_power->setCheckable(true);
    m_listenerCount = new QLabel(QStringLiteral("0"), this); m_listenerCount->setObjectName("mp3ListenerCount");
    m_listenerCount->setAlignment(Qt::AlignCenter); m_listenerCount->setFixedHeight(18); m_listenerCount->setMinimumWidth(18);
    m_listenerCount->setToolTip(tr("Connected listeners")); m_listenerCount->hide();
    setListenerCount(0);
    footer->addWidget(m_add); footer->addWidget(m_addFolder); footer->addWidget(m_delete); footer->addStretch();
    footer->addWidget(m_listenerCount, 0, Qt::AlignVCenter);
    footer->addWidget(m_power); layout->addLayout(footer);
    sound->setMusicVadDuck(duck.depthDb, duck.holdMs);
    m_duckControls = new Mp3DuckControls(this, QStringLiteral("mp3HostVadDuck"), duck.depthDb, duck.holdMs,
        [sound](int db, int holdMs) { sound->setMusicVadDuck(db, holdMs); },
        [this](int db, int holdMs) { emit hostDuckChanged(db, holdMs); });
    layout->addWidget(m_duckControls);
    const int duckHeight = m_duckControls->sizeHint().height() + layout->spacing(); // Не сокращать плейлист из-за новых регуляторов.
    setMinimumSize(440, 300 + duckHeight); resize(480, 420 + duckHeight);
    m_status = new QLabel(this); m_status->setObjectName("mp3Status"); m_status->setWordWrap(true);
    m_status->setTextFormat(Qt::PlainText); m_status->hide(); layout->addWidget(m_status);

    m_list->moveRows = [this](const QStringList& ids, int before) { moveSelected(ids, before); };
    m_list->removeRows = [this] { deleteSelected(); };
    m_list->playRow = [this] { playTrack(m_list->currentRow()); };
    connect(m_list, &QListWidget::itemDoubleClicked, this, [this](QListWidgetItem* item) { playTrack(m_list->row(item)); });
    connect(m_list, &QListWidget::itemSelectionChanged, this, &Mp3PlayerWindow::updateControls);
    connect(m_mode, &QToolButton::clicked, this, [this] {
        const auto next = m_state.mode == Mp3PlaybackMode::ShuffleList ? 0 : int(m_state.mode) + 1;
        setPlaybackMode(Mp3PlaybackMode(next));
    });
    connect(m_next, &QToolButton::clicked, this, &Mp3PlayerWindow::nextTrack);
    connect(m_play, &QToolButton::clicked, this, [this] { togglePause(); });
    connect(m_power, &QToolButton::clicked, this, &Mp3PlayerWindow::setPowered);
    connect(m_delete, &QToolButton::clicked, this, &Mp3PlayerWindow::deleteSelected);
    connect(m_add, &QToolButton::clicked, this, [this] {
        importFiles(QFileDialog::getOpenFileNames(this, tr("Add MP3 files"), {}, tr("MP3 files (*.mp3 *.MP3)")));
    });
    connect(m_addFolder, &QToolButton::clicked, this, [this] {
        const auto folder = QFileDialog::getExistingDirectory(this, tr("Add MP3 folder"));
        if (!folder.isEmpty()) importFiles({folder});
    });
    connect(m_volume, &QSlider::valueChanged, this, [](int value) { SoundManager::instance()->setMusicVolume(mp3VolumeGain(value)); });
    connect(m_volume, &QSlider::sliderReleased, this, [this] {
        DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "MP3 player: volume set by mouse percent=%d", m_volume->value());
    });
    connect(sound, &SoundManager::musicStarted, this, [this] {
        if (m_publishSeek && !m_paused && !scrubbing()) publishPlayback();
    });
    connect(sound, &SoundManager::musicPrerollCancelled, this, [this](bool rearm) {
        const int row = activeRow();
        if (row < 0 || m_paused) return;
        const auto& track = m_tracks[row];
        emit networkPlayback(m_group, m_store->path(track), track.title, 0, track.frames, track.rate, false, 0);
        if (rearm) m_publishSeek = true;
    });
    connect(m_position, &QSlider::sliderPressed, this, [this] {
        m_remoteScrubTimer.stop(); m_remoteScrubValue = -1; m_scrubTrack = m_active;
    });
    positionSlider->scrubTo = [this](int value) {
        if (!m_scrubTrack.isEmpty() && m_scrubTrack == m_active) seekFromSlider(value);
    };
    positionSlider->wheelSteps = [this](int clicks) {
        m_remoteScrubTimer.stop(); m_remoteScrubValue = -1;
        seekRelative(clicks * SeekWheelSeconds);
    };
    connect(m_position, &QSlider::valueChanged, this, [this](int value) {
        if (!scrubbing()) seekFromSlider(value);
    });
    connect(m_position, &QSlider::sliderReleased, this, [this] {
        const bool sameTrack = !m_scrubTrack.isEmpty() && m_scrubTrack == m_active;
        m_scrubTrack.clear();
        if (sameTrack) finishScrub("mouse");
    });
    m_remoteScrubTimer.setSingleShot(true);
    m_remoteScrubTimer.setInterval(RemoteScrubTimeoutMs);
    connect(&m_remoteScrubTimer, &QTimer::timeout, this, [this] {
        m_remoteScrubValue = -1;
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "MP3 remote: finishing scrub after timeout track=%s", qPrintable(m_active));
        finishScrub("remote timeout");
    });
    installEventFilter(this);
    for (auto* child : findChildren<QWidget*>()) child->installEventFilter(this);
    new FramelessWindowChrome(*this, {panel, transport, listFrame});
    m_importPool.setMaxThreadCount(1);
    m_playbackTimer.setInterval(100);
    connect(&m_playbackTimer, &QTimer::timeout, this, &Mp3PlayerWindow::tick);
    stopTrack();
}

Mp3PlayerWindow::~Mp3PlayerWindow() {
    m_cancelImport.store(true);
    setPowered(false);
    m_importPool.waitForDone();
}

void Mp3PlayerWindow::showGroup(const QString& base, const QString& group, const QString& name) {
    Mp3PlaylistStore store(base, group);
    if (!m_store || m_store->directory() != store.directory() || !m_writable) {
        setPowered(false);
        m_store = std::move(store);
        m_group = group;
        m_shufflePlayed.clear();
        QString error;
        auto tracks = m_store->load(error);
        m_writable = tracks.has_value();
        m_tracks = tracks ? std::move(*tracks) : Mp3Tracks{};
        QString stateError;
        m_state = m_writable ? m_store->loadState(stateError) : Mp3PlayerState{};
        m_stateDirty = false;
        auto& resume = m_state.resume;
        const int row = trackRow(resume.trackId);
        if (!resume.trackId.isEmpty() && (row < 0 || resume.frame >= m_tracks[row].frames)) {
            DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "MP3 player: ignoring obsolete resume group=%s track=%s frame=%lld",
                       qPrintable(m_group), qPrintable(resume.trackId), (long long)resume.frame);
            resume = {};
        }
        { const QSignalBlocker block(m_list); m_list->clear(); }
        rebuildList(resume.trackId);
        showIdleTrack();
        updateModeButton();
        m_status->setText(!m_writable ? tr("Could not read the playlist. %1").arg(error) :
                          stateError.isEmpty() ? QString() : tr("Could not read the saved player state. %1").arg(stateError));
        m_status->setVisible(!m_status->text().isEmpty());
        DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "MP3 player: opened group=%s tracks=%lld readable=%d mode=%d",
                   qPrintable(m_group), (long long)m_tracks.size(), m_writable, int(m_state.mode));
    }
    setWindowTitle(tr("MP3 Player — %1").arg(name.isEmpty() ? group.left(8) : name));
    show();
    if (isMinimized()) showNormal();
    raise(); activateWindow(); setFocus();
}

bool Mp3PlayerWindow::eventFilter(QObject* watched, QEvent* event) {
    if (event->type() != QEvent::ShortcutOverride && event->type() != QEvent::KeyPress)
        return QWidget::eventFilter(watched, event);
    auto* key = static_cast<QKeyEvent*>(event);
    const int code = key->key();
    if (m_duckControls->isSlider(watched) && (code == Qt::Key_Left || code == Qt::Key_Right))
        return QWidget::eventFilter(watched, event);
    const auto mods = key->modifiers() & ~Qt::KeypadModifier;
    const bool volumeUp = code == Qt::Key_Plus && (mods == Qt::NoModifier || mods == Qt::ShiftModifier);
    const bool volumeDown = code == Qt::Key_Minus && mods == Qt::NoModifier;
    if (volumeUp || volumeDown) {
        key->accept();
        if (event->type() == QEvent::KeyPress) m_volume->setValue(m_volume->value() + (volumeUp ? VolumeKeyStep : -VolumeKeyStep));
        return true;
    }
    if (mods == Qt::NoModifier && code >= Qt::Key_1 && code <= Qt::Key_4 && m_mode->isEnabled()) {
        key->accept();
        if (event->type() == QEvent::KeyPress && !key->isAutoRepeat()) setPlaybackMode(Mp3PlaybackMode(code - Qt::Key_1));
        return true;
    }
    if (watched == m_list && mods == Qt::ControlModifier && (code == Qt::Key_Up || code == Qt::Key_Down)) {
        key->accept();
        if (event->type() == QEvent::KeyPress) shiftSelected(code == Qt::Key_Up ? -1 : 1);
        return true;
    }
    if (watched == m_list && mods == Qt::NoModifier && code == Qt::Key_Insert) {
        key->accept();
        if (event->type() == QEvent::KeyPress && !key->isAutoRepeat()) m_add->click();
        return true;
    }
    if (mods != Qt::NoModifier ||
        (code != Qt::Key_Space && code != Qt::Key_Left && code != Qt::Key_Right)) return QWidget::eventFilter(watched, event);
    key->accept();
    if (event->type() == QEvent::KeyPress) {
        if (code != Qt::Key_Space) seekRelative(code == Qt::Key_Left ? -10 : 10);
        else if (!key->isAutoRepeat()) togglePause();
    }
    return true;
}

void Mp3PlayerWindow::rebuildList(const QString& fallback) {
    m_list->cancelDrag();
    ++m_playlistRevision;
    const auto currentId = m_list->currentItem() ? m_list->currentItem()->data(Qt::UserRole).toString() : QString();
    const auto selected = m_list->selectedIds();
    const int scroll = m_list->verticalScrollBar()->value();
    {
        const QSignalBlocker block(m_list);
        m_list->clear();
        int focused = -1, alternative = -1;
        for (const auto& track : m_tracks) {
            auto* item = new QListWidgetItem(track.title, m_list);
            item->setData(Qt::UserRole, track.id);
            item->setData(TrackDurationRole, clockText(track.frames, track.rate));
            item->setToolTip(QStringLiteral("<qt>%1</qt>").arg(track.title.toHtmlEscaped()));
            item->setFlags(item->flags() & ~Qt::ItemIsDropEnabled);
            if (track.id == currentId) focused = m_list->count() - 1;
            if (track.id == fallback) alternative = m_list->count() - 1;
            if (selected.contains(track.id)) item->setSelected(true);
        }
        if (!m_tracks.isEmpty()) m_list->setCurrentRow(focused >= 0 ? focused : std::max(0, alternative),
            m_list->selectedItems().isEmpty() ? QItemSelectionModel::ClearAndSelect : QItemSelectionModel::NoUpdate);
        m_list->verticalScrollBar()->setValue(scroll);
    }
    updateControls();
}

int Mp3PlayerWindow::trackRow(const QString& id) const {
    if (id.isEmpty()) return -1;
    for (int i = 0; i < m_tracks.size(); ++i) if (m_tracks[i].id == id) return i;
    return -1;
}

void Mp3PlayerWindow::updateControls() {
    const int playing = activeRow();
    const bool running = playing >= 0 && !m_paused;
    m_play->setEnabled(!m_tracks.isEmpty()); m_position->setEnabled(playing >= 0);
    m_power->setEnabled(m_writable); m_power->setChecked(m_powered);
    const QString power = m_powered ? tr("Turn player off") : tr("Turn player on");
    if (m_power->accessibleName() != power) {
        m_power->setIcon(playerIcon(Glyph::Power, QColor(m_powered ? ConsoleAccent : ConsoleText)));
        m_power->setAccessibleName(power); m_power->setToolTip(power);
    }
    const QString label = running ? tr("Pause") : tr("Play");
    if (m_play->accessibleName() != label) {
        m_play->setIcon(playerIcon(running ? Glyph::Pause : Glyph::Play, QColor(ConsoleAccent)));
        m_play->setToolTip(label); m_play->setAccessibleName(label);
    }
    m_mode->setEnabled(m_writable);
    const bool loopsList = m_state.mode == Mp3PlaybackMode::RepeatList || m_state.mode == Mp3PlaybackMode::ShuffleList;
    m_next->setEnabled(playing >= 0 && (playing + 1 < m_tracks.size() || (loopsList && m_tracks.size() > 1)));
    m_list->setDragEnabled(m_writable); m_add->setEnabled(m_writable && !m_importing); m_addFolder->setEnabled(m_writable && !m_importing);
    m_delete->setEnabled(m_writable && !m_list->selectedItems().isEmpty());
    m_list->setPlayingRow(playing);
}

void Mp3PlayerWindow::showPosition(qint64 frame, qint64 total, int rate, bool moveSlider) {
    if (moveSlider) {
        const QSignalBlocker block(m_position);
        m_position->setValue(total ? qRound(double(frame) / double(total) * PositionMax) : 0);
    }
    m_time->setText(clockText(frame, rate) + QStringLiteral(" / ") + clockText(total, rate));
}

void Mp3PlayerWindow::showIdleTrack() {
    const int row = trackRow(m_state.resume.trackId);
    if (row < 0) {
        m_trackLabel->setText(tr("No track playing")); m_trackLabel->setToolTip({});
        showPosition(0, 0, 0, true);
        return;
    }
    const auto& track = m_tracks[row];
    m_trackLabel->setText(track.title); m_trackLabel->setToolTip(track.title);
    showPosition(m_state.resume.frame, track.frames, track.rate, true);
}

void Mp3PlayerWindow::setPowered(bool powered) {
    if (powered == m_powered) {
        if (!powered && m_stateDirty) saveState();
        return;
    }
    if (powered && !m_writable) return;
    m_powered = powered;
    m_listenerCount->setVisible(powered);
    if (!powered) {
        rememberCurrentPosition();
        if (m_stateDirty) saveState();
        stopTrack();
        const int row = trackRow(m_state.resume.trackId);
        if (row >= 0) m_list->setCurrentRow(row, QItemSelectionModel::ClearAndSelect);
    } else updateControls();
    DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "MP3 player: power group=%s enabled=%d", qPrintable(m_group), powered);
    emit networkPower(powered ? m_group : QString());
}

void Mp3PlayerWindow::setListenerCount(int count) {
    m_listenerCount->setText(QString::number(count));
    m_listenerCount->setAccessibleName(tr("Connected listeners: %1").arg(count));
}

void Mp3PlayerWindow::setListenerCheck(std::function<bool(const QString&)> check) {
    m_hasListeners = std::move(check);
}

void Mp3PlayerWindow::saveResume(Mp3Resume resume) {
    if (!m_writable || (resume == m_state.resume && !m_stateDirty)) return;
    m_state.resume = std::move(resume);
    saveState();
}

void Mp3PlayerWindow::saveState() {
    QString error;
    m_stateDirty = !m_store->saveState(m_state, error);
    if (m_stateDirty) {
        m_status->setText(tr("Could not save the player state. %1").arg(error)); m_status->show();
    }
}

void Mp3PlayerWindow::rememberPosition(qint64 frame) {
    const int row = activeRow();
    if (row >= 0) saveResume({m_active, frame >= m_tracks[row].frames ? 0 : frame});
}

void Mp3PlayerWindow::rememberCurrentPosition() {
    const int row = activeRow();
    if (row < 0) return;
    SoundManager::MusicPosition position;
    if (SoundManager::instance()->musicPosition(position)) {
        const auto frame = position.seekPending ? position.frame : position.playingFrame;
        rememberPosition(qint64(std::min(frame, uint64_t(m_tracks[row].frames))));
    }
}

void Mp3PlayerWindow::stopTrack() {
    const bool hadTrack = !m_active.isEmpty();
    if (!m_active.isEmpty()) {
        SoundManager::instance()->stopMusic();
        DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "MP3 player: stopped group=%s track=%s", qPrintable(m_group), qPrintable(m_active));
    }
    m_active.clear(); m_scrubTrack.clear(); m_paused = m_publishSeek = m_saveAfterPause = false; m_position->setSliderDown(false);
    m_remoteScrubTimer.stop(); m_remoteScrubValue = -1;
    m_playbackTimer.stop();
    showIdleTrack(); updateControls();
    if (hadTrack) publishPlayback();
}

void Mp3PlayerWindow::reportPlaybackError(const QString& track, const char* operation) {
    DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "MP3 player: %s failed group=%s track=%s", operation, qPrintable(m_group), qPrintable(track));
    m_status->setText(tr("Could not play %1.").arg(track)); m_status->show();
}

bool Mp3PlayerWindow::playTrack(int row, PlayMode mode) {
    if (row < 0 || row >= m_tracks.size()) return false;
    if (mode != PlayMode::KeepStatus && !m_importing) m_status->hide();
    const auto& track = m_tracks[row];
    const auto frame = m_active.isEmpty() && mode != PlayMode::KeepStatus && m_state.resume.trackId == track.id ? m_state.resume.frame : 0;
    const bool fade = mode == PlayMode::PlayButton && frame > 0;
    stopTrack();
    if (!SoundManager::instance()->playMusic(m_store->path(track), uint64_t(track.frames), track.rate,
                                           mp3VolumeGain(m_volume->value()), fade, uint64_t(frame),
                                           [check = m_hasListeners, group = m_group] { return check && check(group); })) {
        reportPlaybackError(track.title, "open");
        return false;
    }
    setPowered(true);
    m_active = track.id;
    if (m_state.mode == Mp3PlaybackMode::ShuffleList) m_shufflePlayed.insert(m_active);
    if (m_list->currentRow() != row) m_list->setCurrentRow(row, QItemSelectionModel::ClearAndSelect);
    m_trackLabel->setText(track.title); m_trackLabel->setToolTip(track.title);
    showPosition(frame, track.frames, track.rate, true); updateControls();
    m_playbackTimer.start();
    DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "MP3 player: play requested group=%s track=%s name=%s frame=%lld total=%lld rate=%d volume=%d",
               qPrintable(m_group), qPrintable(track.id), qPrintable(track.title), (long long)frame, (long long)track.frames, track.rate, m_volume->value());
    publishPlayback();
    return true;
}

void Mp3PlayerWindow::setPlaybackMode(Mp3PlaybackMode mode) {
    if (mode == m_state.mode) return;
    m_state.mode = mode;
    m_shufflePlayed.clear();
    if (mode == Mp3PlaybackMode::ShuffleList && !m_active.isEmpty()) m_shufflePlayed.insert(m_active);
    updateModeButton(); updateControls();
    saveState();
    DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "MP3 player: mode group=%s mode=%d saved=%d", qPrintable(m_group), int(mode), !m_stateDirty);
}

void Mp3PlayerWindow::updateModeButton() {
    const auto mode = m_state.mode;
    QString label;
    Glyph icon = Glyph::Single;
    switch (mode) {
    case Mp3PlaybackMode::Single: label = tr("Play one track"); break;
    case Mp3PlaybackMode::RepeatTrack: label = tr("Repeat track"); icon = Glyph::RepeatTrack; break;
    case Mp3PlaybackMode::RepeatList: label = tr("Repeat playlist"); icon = Glyph::RepeatList; break;
    case Mp3PlaybackMode::ShuffleList: label = tr("Shuffle playlist on repeat"); icon = Glyph::ShuffleList; break;
    }
    m_mode->setAccessibleName(label); m_mode->setToolTip(label);
    m_mode->setIcon(playerIcon(icon, QColor(mode == Mp3PlaybackMode::Single ? ConsoleText : ConsoleAccent)));
}

void Mp3PlayerWindow::playFrom(int row, bool wrap) {
    m_status->hide();
    const int count = int(m_tracks.size());
    if (row >= 0 && count > 0) {
        const int candidates = wrap ? count : count - row;
        for (int offset = 0; offset < candidates; ++offset) if (playTrack((row + offset) % count, PlayMode::KeepStatus)) return;
    }
    finishPlaylist();
}

void Mp3PlayerWindow::playShuffled(int row) {
    m_status->hide();
    std::vector<int> remaining, played;
    for (int i = 0; i < m_tracks.size(); ++i) (m_shufflePlayed.contains(m_tracks[i].id) ? played : remaining).push_back(i);
    static thread_local std::mt19937 random{std::random_device{}()};
    std::shuffle(remaining.begin(), remaining.end(), random);
    for (int next : remaining) if (playTrack(next, PlayMode::KeepStatus)) return;

    m_shufflePlayed.clear();
    std::shuffle(played.begin(), played.end(), random);
    if (const auto last = std::find(played.begin(), played.end(), row); last != played.end()) std::iter_swap(last, played.end() - 1);
    DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "MP3 player: shuffle started next round group=%s candidates=%zu", qPrintable(m_group), played.size());
    for (int next : played) if (playTrack(next, PlayMode::KeepStatus)) return;
    finishPlaylist();
}

void Mp3PlayerWindow::nextTrack() {
    const int row = activeRow();
    if (row < 0) return;
    if (m_state.mode == Mp3PlaybackMode::ShuffleList) playShuffled(row);
    else playFrom(row + 1, m_state.mode == Mp3PlaybackMode::RepeatList);
}

void Mp3PlayerWindow::trackEnded(int row) {
    DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "MP3 player: track ended group=%s track=%s mode=%d", qPrintable(m_group), qPrintable(m_active), int(m_state.mode));
    if (m_state.mode == Mp3PlaybackMode::Single) { saveResume({m_active, 0}); stopTrack(); }
    // На EOF старый звук уже закончился. Fade-in приглушил бы начало очередного повтора.
    else if (m_state.mode == Mp3PlaybackMode::RepeatTrack) playTrack(row, PlayMode::Normal);
    else nextTrack();
}

void Mp3PlayerWindow::finishPlaylist() {
    saveResume({});
    stopTrack();
}

void Mp3PlayerWindow::togglePause() {
    if (activeRow() < 0) { playTrack(std::max(0, m_list->currentRow()), PlayMode::PlayButton); return; }
    setPlaybackPaused(!m_paused, true);
}

bool Mp3PlayerWindow::setPlaybackPaused(bool paused, bool fadeByButton) {
    const int row = activeRow();
    if (row < 0) return paused;
    if (paused == m_paused) return true;
    auto* sound = SoundManager::instance();
    SoundManager::MusicPosition position;
    const bool fade = fadeByButton && (paused || (sound->musicPosition(position) && position.frame > 0));
    if (!sound->setMusicPaused(paused, fade)) {
        reportPlaybackError(m_tracks[row].title, "pause"); stopTrack(); return false;
    }
    m_paused = paused;
    m_saveAfterPause = paused;
    if (paused) rememberCurrentPosition();
    DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "MP3 player: group=%s track=%s paused=%d", qPrintable(m_group), qPrintable(m_active), m_paused);
    updateControls(); tick();
    publishPlayback();
    return true;
}

void Mp3PlayerWindow::tick() {
    const int row = activeRow();
    if (row < 0) return;
    SoundManager::MusicPosition position;
    if (!SoundManager::instance()->musicPosition(position)) {
        reportPlaybackError(m_tracks[row].title, "read cursor"); stopTrack(); return;
    }
    const bool holding = scrubbing();
    if (position.ended && !m_paused && !holding) { trackEnded(row); return; }
    const bool pending = position.seekPending || position.startPending;
    if (m_publishSeek && !holding && !pending) publishPlayback();
    const auto& track = m_tracks[row];
    if (m_saveAfterPause && !position.pauseFading && !position.seekPending && !holding) {
        rememberPosition(qint64(std::min(position.playingFrame, uint64_t(track.frames))));
        m_saveAfterPause = false;
    }
    if (!m_paused && !holding && !pending)
        emit networkClock(m_group, qint64(std::min(position.playingFrame, uint64_t(track.frames))), track.rate, position.presentationUs);
    showPosition(qint64(std::min(position.frame, uint64_t(track.frames))), track.frames, track.rate, !holding);
}

bool Mp3PlayerWindow::scrubbing() const { return m_position->isSliderDown() || m_remoteScrubTimer.isActive(); }

void Mp3PlayerWindow::seekFromSlider(int value) {
    const int row = activeRow();
    if (row >= 0) seek(qRound64(double(m_tracks[row].frames) * value / PositionMax));
}

void Mp3PlayerWindow::finishScrub(const char* source) {
    const int row = activeRow();
    if (row < 0) return;
    const auto& track = m_tracks[row];
    SoundManager::MusicPosition position;
    if (!SoundManager::instance()->musicPosition(position)) { reportPlaybackError(track.title, "finish scrub"); stopTrack(); return; }
    if (position.ended && !m_paused) { trackEnded(row); return; }
    const qint64 frame = qint64(std::min(position.frame, uint64_t(track.frames)));
    showPosition(frame, track.frames, track.rate, true);
    if (m_paused) { rememberPosition(frame); m_saveAfterPause = true; }
    DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "MP3 player: scrub committed source=%s group=%s track=%s frame=%lld rate=%d", source,
                qPrintable(m_group), qPrintable(track.id), (long long)frame, track.rate);
    emit seekCommitted(m_group, track.id, frame, track.rate);
    m_publishSeek = true; publishPlayback();
}

void Mp3PlayerWindow::seek(qint64 frame) {
    const int row = activeRow();
    if (row < 0) return;
    const auto& track = m_tracks[row];
    frame = std::clamp(frame, qint64(0), track.frames);
    if (!SoundManager::instance()->seekMusic(uint64_t(frame))) { reportPlaybackError(track.title, "seek"); return; }
    const bool holding = scrubbing();
    showPosition(frame, track.frames, track.rate, !holding);
    if (holding) return;
    if (m_paused) { rememberPosition(frame); m_saveAfterPause = true; }
    DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "MP3 player: seek group=%s track=%s frame=%lld total=%lld paused=%d",
                qPrintable(m_group), qPrintable(track.id), (long long)frame, (long long)track.frames, m_paused);
    emit seekCommitted(m_group, track.id, frame, track.rate);
    m_publishSeek = true; publishPlayback();
}

void Mp3PlayerWindow::publishPlayback() {
    const int row = activeRow();
    if (row < 0) { emit networkPlayback(m_group, {}, {}, 0, 0, 0, false, 0); return; }
    SoundManager::MusicPosition position;
    if (!SoundManager::instance()->musicPosition(position)) return;
    if (!m_paused && (position.seekPending || (position.startPending && !position.scheduledUs))) { m_publishSeek = true; return; }
    m_publishSeek = false;
    const auto& track = m_tracks[row];
    const auto scheduledUs = m_paused ? 0 : position.scheduledUs;
    const auto frame = scheduledUs ? 0 : qint64(std::min(position.frame, uint64_t(track.frames)));
    emit networkPlayback(m_group, m_store->path(track), track.title, frame, track.frames, track.rate, !m_paused, scheduledUs);
}

QJsonObject Mp3PlayerWindow::remoteState(int first) const {
    constexpr int PageSize = 3;
    const int count = int(m_tracks.size()); first = std::clamp(first, 0, count);
    const auto row = activeRow();
    SoundManager::MusicPosition position;
    const bool playing = row >= 0 && !m_paused && SoundManager::instance()->musicPosition(position) && !position.startPending;
    const int last = std::min(first + PageSize, count);
    QJsonArray page;
    for (auto i = first; i < last; ++i) page.append(QJsonObject{{"id", m_tracks[i].id}, {"name", m_tracks[i].title.left(72)}});
    return {{"revision", QString::number(m_playlistRevision)}, {"first", first}, {"count", count}, {"tracks", page},
            {"playing", playing}, {"active", m_active}, {"selected", m_list->currentRow()},
            {"paused", m_paused}, {"canNext", m_next->isEnabled()}, {"activeTitle", row >= 0 ? m_tracks[row].title.left(72) : QString()},
            {"position", m_position->value()}, {"volume", m_volume->value()}, {"mode", int(m_state.mode)},
            {"duration", row >= 0 ? double(m_tracks[row].frames) / m_tracks[row].rate : 0.0}};
}

QByteArray Mp3PlayerWindow::remoteStatePacket(int first, const QString& session) const {
    auto state = remoteState(first);
    state.insert("session", session); state.insert("v", 1); state.insert("type", "state");
    auto payload = QJsonDocument(state).toJson(QJsonDocument::Compact);
    if (payload.size() <= CHAT_MP3_MAX_PAYLOAD) return payload;
    auto page = state.value("tracks").toArray();
    const auto original = page.size();
    while (page.size() > 1 && payload.size() > CHAT_MP3_MAX_PAYLOAD) {
        page.removeLast(); state.insert("tracks", page);
        payload = QJsonDocument(state).toJson(QJsonDocument::Compact);
    }
    if (payload.size() > CHAT_MP3_MAX_PAYLOAD) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "MP3 remote: state exceeds payload limit session=%s bytes=%d", qPrintable(session), int(payload.size()));
        return {};
    }
    DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "MP3 remote: trimmed state page session=%s first=%d rows=%d/%d",
                qPrintable(session), first, int(page.size()), int(original));
    return payload;
}

bool Mp3PlayerWindow::remoteCommand(const QJsonObject& request) {
    const auto command = request.value("op").toString();
    const auto id = request.value("id").toString();
    const auto track = std::find_if(m_tracks.cbegin(), m_tracks.cend(), [&](const auto& t) { return !id.isEmpty() && t.id == id; });
    const int row = track == m_tracks.cend() ? -1 : int(track - m_tracks.cbegin());
    if (command == "play") {
        if (!id.isEmpty()) return row >= 0 && (id == m_active ? setPlaybackPaused(false, false) : playTrack(row));
        if (activeRow() < 0) return playTrack(std::max(0, m_list->currentRow()), PlayMode::PlayButton);
        return setPlaybackPaused(false, true);
    }
    else if (command == "pause") return setPlaybackPaused(true, true);
    else if (command == "toggle" && !m_tracks.isEmpty()) {
        if (m_active.isEmpty() && !id.isEmpty()) return row >= 0 && playTrack(row, PlayMode::PlayButton);
        togglePause();
    }
    else if (command == "next" && m_next->isEnabled()) m_next->click();
    else if (command == "mode") {
        const int mode = request.value("value").toInt(-1);
        if (!m_mode->isEnabled() || !isMp3PlaybackMode(mode)) {
            DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "MP3 remote: invalid playback mode group=%s value=%d enabled=%d",
                       qPrintable(m_group), mode, m_mode->isEnabled());
            return false;
        }
        setPlaybackMode(Mp3PlaybackMode(mode));
    }
    else if ((command == "seek" || command == "seekPreview") && m_position->isEnabled() && request.value("value").isDouble()) {
        const auto value = request.value("value").toInt(-1);
        if (value < 0 || value > PositionMax || id != m_active || m_position->isSliderDown()) return false;
        const bool changed = m_remoteScrubValue != value;
        m_remoteScrubTimer.start();
        if (changed) {
            m_remoteScrubValue = value;
            { const QSignalBlocker block(m_position); m_position->setValue(value); }
            seekFromSlider(value);
        }
        if (command == "seek") {
            m_remoteScrubTimer.stop(); m_remoteScrubValue = -1;
            finishScrub("remote");
        }
    } else if (command == "adjustVolume") {
        const auto direction = request.value("value").toInt();
        if (direction != -1 && direction != 1) return false;
        m_volume->setValue(std::clamp(m_volume->value() + direction * VolumeKeyStep, 0, 100));
    } else if ((command == "volume" || command == "volumePreview") && request.value("value").isDouble()) {
        const auto value = request.value("value").toInt(-1);
        if (value < 0 || value > 100) return false;
        m_volume->setValue(value);
    } else if (command == "move") {
        const auto revision = request.value("revision").toString();
        const auto refused = [&](const char* reason) {
            DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "MP3 remote: move refused group=%s requested_revision=%s current_revision=%llu reason=%s",
                       qPrintable(m_group), qPrintable(revision), (unsigned long long)m_playlistRevision, reason);
            return false;
        };
        if (!m_writable) return refused("read-only playlist");
        if (revision != QString::number(m_playlistRevision)) return refused("stale playlist");
        if (!request.value("before").isString()) return refused("missing insertion point");

        QStringList ids;
        if (request.contains("ids")) {
            const auto group = request.value("ids").toArray();
            if (request.contains("id") || group.isEmpty() || group.size() > m_tracks.size()) return refused("invalid track list");
            QSet<QString> unique;
            for (const auto& value : group) {
                const auto selected = value.toString();
                if (selected.isEmpty() || unique.contains(selected)) return refused("empty or duplicate track ID");
                unique.insert(selected); ids.append(selected);
            }
            for (const auto& entry : m_tracks) unique.remove(entry.id);
            if (!unique.isEmpty()) return refused("unknown track ID");
        } else {
            if (row < 0) return refused("unknown track ID");
            ids.append(id);
        }
        const auto beforeId = request.value("before").toString();
        const auto before = std::find_if(m_tracks.cbegin(), m_tracks.cend(), [&](const auto& t) { return t.id == beforeId; });
        if (!beforeId.isEmpty() && before == m_tracks.cend()) return refused("unknown insertion point");
        return moveSelected(ids, int(before - m_tracks.cbegin()));
    } else return false;
    return true;
}

void Mp3PlayerWindow::seekRelative(int seconds) {
    const int row = activeRow();
    if (row < 0) return;
    const auto& track = m_tracks[row];
    SoundManager::MusicPosition position;
    if (!SoundManager::instance()->musicPosition(position)) {
        reportPlaybackError(track.title, "read cursor"); stopTrack(); return;
    }
    seek(qint64(std::min(position.frame, uint64_t(track.frames))) + qint64(track.rate) * seconds);
}

void Mp3PlayerWindow::deleteSelected() {
    const auto ids = m_list->selectedIds();
    if (!m_writable || ids.isEmpty()) return;
    Mp3Tracks kept, removed;
    QString next;
    int active = activeRow();
    for (int i = 0; i < m_tracks.size(); ++i) {
        const auto& track = m_tracks[i];
        if (ids.contains(track.id)) removed.append(track);
        else {
            if (i > active && next.isEmpty()) next = track.id;
            kept.append(track);
        }
    }
    QString error;
    if (!m_store->save(kept, error)) { m_status->setText(tr("Could not save the playlist. %1").arg(error)); m_status->show(); return; }
    const bool removedActive = ids.contains(m_active);
    const bool wasPlaying = removedActive && !m_paused;
    if (ids.contains(m_state.resume.trackId)) saveResume({});
    if (removedActive) stopTrack();
    m_tracks = std::move(kept);
    rebuildList(next);
    if (m_active.isEmpty()) showIdleTrack();
    if (wasPlaying && !m_tracks.isEmpty()) {
        if (m_state.mode == Mp3PlaybackMode::ShuffleList) playShuffled(-1);
        else if (const int row = trackRow(next); row >= 0) playFrom(row, m_state.mode == Mp3PlaybackMode::RepeatList);
        else if (m_state.mode == Mp3PlaybackMode::RepeatList) playFrom(0, true);
    }
    for (const auto& track : removed) {
        m_shufflePlayed.remove(track.id);
        if (!m_store->removeCopy(track, error)) {
            m_status->setText(tr("Could not remove the cached copy of %1. %2").arg(track.title, error));
            m_status->show();
        }
    }
    DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "MP3 player: removed group=%s count=%lld active_removed=%d remaining=%lld",
               qPrintable(m_group), (long long)removed.size(), removedActive, (long long)m_tracks.size());
}

bool Mp3PlayerWindow::moveSelected(const QStringList& ids, int before) {
    if (!m_writable || ids.isEmpty()) return false;
    auto reordered = moveMp3Tracks(m_tracks, ids, before);
    if (std::equal(m_tracks.cbegin(), m_tracks.cend(), reordered.cbegin(), [](const auto& a, const auto& b) { return a.id == b.id; })) return true;
    if (!saveOrder(std::move(reordered))) return false;
    DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "MP3 player: reordered group=%s selected=%lld drop_before=%d revision=%llu",
               qPrintable(m_group), (long long)ids.size(), before, (unsigned long long)m_playlistRevision);
    return true;
}

void Mp3PlayerWindow::shiftSelected(int direction) {
    if (!m_writable || m_tracks.size() < 2) return;
    const auto ids = m_list->selectedIds();
    if (ids.isEmpty()) return;
    const QSet<QString> selected(ids.cbegin(), ids.cend());
    auto reordered = m_tracks;
    const int count = int(reordered.size());
    int firstMoved = count, lastMoved = -1;
    // Вверх идём от начала, вниз — от конца. Каждый выделенный блок проходит одну невыделенную строку.
    for (int i = direction < 0 ? 1 : count - 2; i >= 0 && i < count; i -= direction) {
        const int neighbor = i + direction;
        if (selected.contains(reordered[i].id) && !selected.contains(reordered[neighbor].id)) {
            std::swap(reordered[i], reordered[neighbor]);
            firstMoved = std::min(firstMoved, neighbor); lastMoved = std::max(lastMoved, neighbor);
        }
    }
    if (lastMoved < 0 || !saveOrder(std::move(reordered))) return;
    m_list->scrollMovedRows(firstMoved, lastMoved, direction);
    DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "MP3 player: keyboard reorder group=%s selected=%lld direction=%d",
               qPrintable(m_group), (long long)ids.size(), direction);
}

bool Mp3PlayerWindow::saveOrder(Mp3Tracks reordered) {
    QString error;
    if (!m_store->save(reordered, error)) { m_status->setText(tr("Could not save the playlist. %1").arg(error)); m_status->show(); return false; }
    m_tracks = std::move(reordered);
    rebuildList();
    return true;
}

void Mp3PlayerWindow::importFiles(const QStringList& paths) {
    if (paths.isEmpty() || !m_store || !m_writable || m_importing) return;
    m_importing = true; updateControls();
    m_status->setText(tr("Importing MP3 files…")); m_status->show();
    const auto target = *m_store;
    DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "MP3 player: import started group=%s selected_paths=%lld", qPrintable(m_group), (long long)paths.size());
    m_importPool.start([this, target, paths] {
        const auto batch = target.import(paths, m_cancelImport);
        QMetaObject::invokeMethod(this, [this, target, batch] { importFinished(target, batch); }, Qt::QueuedConnection);
    });
}

void Mp3PlayerWindow::importFinished(const Mp3PlaylistStore& target, const std::shared_ptr<Mp3PlaylistStore::ImportBatch>& batch) {
    m_importing = false;
    const bool current = m_store && target.directory() == m_store->directory();
    QString error;
    if (!batch->tracks.isEmpty() || !batch->upgradedHashes.isEmpty()) {
        auto tracks = target.load(error);
        if (tracks) {
            for (auto& track : *tracks) if (track.sha256.isEmpty()) track.sha256 = batch->upgradedHashes.value(track.id);
            *tracks += batch->tracks;
            batch->saved = target.save(*tracks, error);
            if (batch->saved && current) { m_tracks = std::move(*tracks); rebuildList(); }
        }
    }
    QStringList errors = batch->errors;
    if (!batch->loadError.isEmpty()) errors.prepend(tr("Could not read the playlist. %1").arg(batch->loadError));
    if (!error.isEmpty()) errors.prepend(tr("Could not save the playlist. %1").arg(error));
    QStringList summary = errors.mid(0, 3);
    if (errors.size() > summary.size()) summary.append(tr("More errors: %1").arg(errors.size() - summary.size()));
    if (current && batch->duplicates) summary.append(tr("Identical files skipped: %1").arg(batch->duplicates));
    if (current && summary.isEmpty() && batch->tracks.isEmpty()) summary.append(tr("No MP3 files found."));
    if (!current && !summary.isEmpty())
        summary.prepend(tr("Import into another group failed for some files."));
    if (current || !summary.isEmpty()) {
        m_status->setText(summary.join(QLatin1Char('\n'))); m_status->setToolTip(errors.join(QLatin1Char('\n')));
        m_status->setVisible(!summary.isEmpty());
    }
    updateControls();
    DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "MP3 player: import finished group=%s added=%lld duplicates=%d upgraded=%lld errors=%lld visible_group=%d",
               qPrintable(QFileInfo(target.directory()).fileName()), batch->saved ? (long long)batch->tracks.size() : 0LL,
               batch->duplicates, batch->saved ? (long long)batch->upgradedHashes.size() : 0LL, (long long)errors.size(), current);
}
