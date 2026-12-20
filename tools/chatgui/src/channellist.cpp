#include <QCoreApplication>
#include "channellist.h"
#include "chat_style.h"
#include "group_menu.h"
#include <QLineEdit>
#include <QShortcut>
#include <QKeyEvent>
#include <memory>
#include "channeldelegate.h"
#include "clipboard_exchange.h"
#include "outline_icon.h"
#include "avatars/groupavatarmanager.h"
#include "../db/db_manager.h"
#include <QVBoxLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QPushButton>
#include <QPainter>
#include <QPainterPath>
#include <QTransform>
#include <QPixmap>
#include <QMouseEvent>
#include <QMenu>
#include <QStyle>
#include <QDropEvent>
#include <QMimeData>
#include <QUrl>
#include <QSignalBlocker>
#include <QToolTip>
#include <QToolButton>
#include <QScrollBar>

extern "C" {
#include "../../lib/debug_config.h"
#include "../../lib/mem.h"
#include "../../lib/db_async.h"
#include "../transport/gui_bridge.h"
#include "dm/dm_core.h"
}

// Статус профиля обновляется вместе с палитрой и не запекается в фотографию.
class ProfileImage final : public QLabel {
public:
    using QLabel::QLabel;
protected:
    void paintEvent(QPaintEvent* event) override {
        QLabel::paintEvent(event);
        if (!property("online").toBool()) return;
        QPainter painter(this);
        ChatStyle::drawPresence(painter, rect(), ChatStyle::live(palette()), parentWidget()->palette().window().color());
    }
};

/* Секундное среднее CPU: фиксированный градиент, заполнение по проценту. */
class CpuLoadIndicator : public QWidget {
public:
    explicit CpuLoadIndicator(QWidget* parent) : QWidget(parent) {
        setObjectName(QStringLiteral("cpuLoadIndicator"));
        setFixedSize(80, 24);
        setToolTip(QCoreApplication::translate("ChatGui", "Network core CPU load (1-second average)"));
        setAccessibleName(toolTip()); setAccessibleDescription(QStringLiteral("0%"));
    }
    void setValue(int percent) {
        percent = qBound(0, percent, 100);
        if (m_percent == percent) return;
        m_percent = percent; setAccessibleDescription(QString::number(percent) + '%'); update();
    }
protected:
    void paintEvent(QPaintEvent*) override {
        QPainter painter(this); painter.setRenderHint(QPainter::Antialiasing);
        const auto color = palette().color(QPalette::PlaceholderText);
        ChatStyle::drawIcon(painter, QRectF(0, 3, 17, 17), ChatStyle::Cpu, color);
        QLinearGradient gradient(0, 0, width(), 0);
        gradient.setColorAt(0, QColor("#66BB6A"));
        gradient.setColorAt(0.5, QColor("#FFCA28"));
        gradient.setColorAt(1, QColor("#EF5350"));
        painter.fillRect(QRectF(0, height() - 3, width() * m_percent / 100.0, 3), gradient);
        painter.setPen(color);
        QFont f = font(); f.setPixelSize(12); painter.setFont(f);
        painter.drawText(rect().adjusted(24, 0, 0, 0), Qt::AlignLeft | Qt::AlignVCenter, QStringLiteral("CPU %1%").arg(m_percent));
    }
private:
    int m_percent = 0;
};

/* Пустое место и заголовки секций не сбрасывают выбор канала. */
class ChannelListView : public QListView {
public:
    using QListView::QListView;

protected:
    void mousePressEvent(QMouseEvent* e) override {
        QModelIndex idx = indexAt(e->pos());
        if (!idx.isValid()) return;
        if (idx.data(ChannelIsSectionRole).toBool()) return;
        QListView::mousePressEvent(e);
    }
    QItemSelectionModel::SelectionFlags selectionCommand(const QModelIndex& idx, const QEvent* e) const override {
        if (idx.isValid() && idx.data(ChannelIsSectionRole).toBool())
            return QItemSelectionModel::NoUpdate;
        if (idx.isValid())
            return QItemSelectionModel::ClearAndSelect;
        return QItemSelectionModel::NoUpdate;
    }
    void selectionChanged(const QItemSelection& sel, const QItemSelection& desel) override {
        QListView::selectionChanged(sel, desel);
        if (selectionModel() && !selectionModel()->hasSelection() && currentIndex().isValid()
            && currentIndex().row() < model()->rowCount())
            selectionModel()->select(currentIndex(), QItemSelectionModel::ClearAndSelect);
    }

};

static QIcon makeChannelIcon(const QColor &color, const QString &letter, bool round = false) {
    QPixmap pix(82, 82);
    pix.fill(Qt::transparent);
    QPainter p(&pix);
    p.setRenderHint(QPainter::Antialiasing);
    p.setWindow(0, 0, 41, 41);
    QLinearGradient gradient(0, 0, 36, 41);
    gradient.setColorAt(0, color.lighter(115)); gradient.setColorAt(1, color.darker(118));
    p.setBrush(gradient);
    p.setPen(Qt::NoPen);
    if (round) p.drawEllipse(0, 0, 41, 41);
    else p.drawRoundedRect(0, 0, 41, 41, 11, 11);
    p.setPen(Qt::white);
    QFont f = p.font();
    f.setBold(true);
    f.setPixelSize(19);
    p.setFont(f);
    p.drawText(QRect(0, 0, 41, 41), Qt::AlignCenter, letter);
    p.end();
    return QIcon(pix);
}

void ChannelList::setActiveRadioChannel(const QString& channel) {
    if (m_activeRadioChannel == channel) return;
    releaseRadioPtt();
    m_activeRadioChannel = channel;
    for (int row = 0; row < m_model->rowCount(); ++row) {
        auto* item = m_model->item(row);
        const bool active = !channel.isEmpty() && item->data(ChannelChannelIdRole).toString() == channel;
        item->setData(active, ChannelRadioActiveRole);
        item->setData(active && m_radioTransmitting, ChannelRadioTransmittingRole);
    }
    updateRadioPttGeometry();
}

void ChannelList::releaseRadioPtt() {
    if (!m_radioPtt || !m_radioPtt->isDown()) return;
    m_radioPtt->setDown(false);
    DEBUG_DEBUG(DEBUG_CATEGORY_RADIO, "ChannelList PTT: release hidden hold channel=%s", qPrintable(m_activeRadioChannel));
    emit radioPttReleased();
}

void ChannelList::setRadioPttState(bool ready, bool transmitting, bool latched) {
    if (!ready) releaseRadioPtt();
    m_radioPtt->setEnabled(ready);
    m_radioPtt->setToolTip(latched ? QCoreApplication::translate("ChatGui", "PTT locked. Click to release.")
        : QCoreApplication::translate("ChatGui", "Hold to talk, or double-click to lock PTT. Click again to release. Global shortcuts also work."));
    m_radioPtt->setAccessibleName(latched ? QCoreApplication::translate("ChatGui", "PTT locked. Click to release.")
        : QCoreApplication::translate("ChatGui", "Hold to talk"));
    if (m_radioTransmitting == transmitting) return;
    m_radioTransmitting = transmitting;
    for (int row = 0; row < m_model->rowCount(); ++row) {
        auto* item = m_model->item(row);
        item->setData(item->data(ChannelRadioActiveRole).toBool() && transmitting, ChannelRadioTransmittingRole);
    }
}

void ChannelList::updateRadioPttGeometry() {
    if (!m_radioPtt) return;
    QRect target;
    for (int row = 0; row < m_model->rowCount(); ++row) {
        const auto index = m_model->index(row, 0);
        if (m_listView->isRowHidden(row) || !index.data(ChannelRadioActiveRole).toBool()) continue;
        QStyleOptionViewItem option; option.rect = m_listView->visualRect(index);
        const QRect image = ChannelDelegate::radioRect(option, index);
        if (!image.isEmpty()) target = QRect(image.left() - 3, option.rect.top(), 30, option.rect.height());
        break;
    }
    if (target.isEmpty() || !m_listView->viewport()->rect().contains(target)) {
        releaseRadioPtt(); m_radioPtt->hide(); return;
    }
    m_radioPtt->setGeometry(target); m_radioPtt->show(); m_radioPtt->raise();
}

ChannelList::ChannelList(DbManager* db, QWidget *parent)
    : QWidget(parent)
    , m_listView(new ChannelListView(this))
    , m_model(new QStandardItemModel(this))
    , m_db(db)
{
    if (auto* avatars = GroupAvatarManager::instance()) connect(avatars, &GroupAvatarManager::changed, this,
        [this, avatars](const QString& channel) {
            const QImage image = avatars->currentImage(channel); if (image.isNull()) return;
            const auto pixmap = ChatStyle::avatarPhoto(image, 41, ChatStyle::AvatarShape::Group);
            for (int row = 0; row < m_model->rowCount(); row++) if (m_model->item(row)->data(ChannelChannelIdRole).toString() == channel)
                m_model->item(row)->setData(QIcon(pixmap), ChannelIconRole);
        });
    m_dmPresenceTimer = new QTimer(this);
    m_dmPresenceTimer->setSingleShot(true);
    m_dmPresenceTimer->setInterval(50);
    connect(m_dmPresenceTimer, &QTimer::timeout, this, [this]() {
        auto* inst = gui_bridge_get_inst();
        if (!inst || !m_db || !gui_bridge_is_uasync_ready()) { clearDmPresence(); return; }
        int posted = 0;
        for (const auto& id : m_visibleDm) {
            const QByteArray conv = id.toUtf8();
            if (conv.isEmpty() || conv.size() >= 64 || conv.contains('\0')) {
                DEBUG_ERROR(DEBUG_CATEGORY_CALL, "PM presence: invalid conversation ID bytes=%d", int(conv.size())); continue;
            }
            auto* req = (struct dm_messages_req*)u_calloc(1, sizeof(struct dm_messages_req));
            if (!req) { DEBUG_ERROR(DEBUG_CATEGORY_CALL, "PM presence: allocation failed"); return; }
            req->inst = inst;
            memcpy(req->conv_id, conv.constData(), size_t(conv.size()));
            if (gui_bridge_post_uasync_owned_fn(dm_call_route_trampoline, req) < 0) {
                DEBUG_WARN(DEBUG_CATEGORY_CALL, "PM presence: request rejected conv=%s", conv.constData());
                u_free(req); clearDmPresence(); return;
            }
            posted++;
        }
        DEBUG_DEBUG(DEBUG_CATEGORY_CALL, "PM presence: queued route snapshots=%d", posted);
    });
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);

    auto *header = new QLabel(QStringLiteral("VibeChat"), this);
    header->setAccessibleName(header->text());
    m_header = header;
    header->setObjectName("channelTitle"); header->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    header->setAlignment(Qt::AlignLeft | Qt::AlignVCenter); header->setMargin(10);
    header->setMinimumHeight(72);
    header->setStyleSheet("QLabel#channelTitle { font-size: 21px; font-weight: 600; }"); header->installEventFilter(this);
    auto* headerRow = new QHBoxLayout;
    headerRow->setContentsMargins(0, 0, 8, 0);
    const QPixmap logo = QIcon(":/icons/app_icon.webp").pixmap(36, 36);
    if (!logo.isNull()) {
        auto* mark = new QLabel(this); mark->setPixmap(logo);
        headerRow->setContentsMargins(19, 0, 14, 0); headerRow->setSpacing(2); headerRow->addWidget(mark);
    }
    headerRow->addWidget(header, 1);
    m_clipboard = new ClipboardExchange(this); headerRow->addWidget(m_clipboard);
    m_clipboard->setNameResolver([this](const QString& group, const QByteArray& peer) {
        return m_db && m_db->isOpen() ? m_db->getDisplayName(peer, group) : QString();
    });
    connect(m_clipboard, &ClipboardExchange::memberClipboardChanged, this, [this](const QString& group, const QString& sender, int type) {
        for (int row = 0; row < m_model->rowCount(); ++row) {
            auto* item = m_model->item(row); if (item->data(ChannelChannelIdRole).toString() != group) continue;
            item->setData(sender, ChannelClipboardSenderRole);
            item->setData(type ? ClipboardExchange::contentIcon(type, QColor("#FFC107")) : QIcon(), ChannelClipboardIconRole);
        }
    });
#if defined(__linux__) || defined(_WIN32)
    m_audioWarning = new QToolButton(this);
    m_audioWarning->setObjectName(QStringLiteral("mainAudioWarning"));
    m_audioWarning->setAccessibleName(QCoreApplication::translate("ChatGui", "Retry opening audio devices"));
    m_audioWarning->setAutoRaise(true);
    m_audioWarning->setFocusPolicy(Qt::StrongFocus);
    m_audioWarning->setCursor(Qt::PointingHandCursor);
    QPainterPath warning;
    warning.moveTo(12, 2); warning.lineTo(22, 21); warning.lineTo(2, 21); warning.closeSubpath();
    warning.moveTo(12, 8); warning.lineTo(12, 14); warning.moveTo(12, 17); warning.lineTo(12, 17.25);
    m_audioWarning->setIcon(outlineIcon(warning, QColor("#d89b00"), 18));
    m_audioWarning->setIconSize(QSize(18, 18));
    connect(m_audioWarning, &QToolButton::clicked, this, &ChannelList::audioRetryRequested);
    m_audioWarning->setProperty("instantTooltip", true); m_audioWarning->installEventFilter(this);
    m_audioWarning->hide(); headerRow->addWidget(m_audioWarning);
#endif
    m_cpuLoad = new CpuLoadIndicator(this);
    m_cpuLoad->setProperty("instantTooltip", true); m_cpuLoad->installEventFilter(this);

    DEBUG_DEBUG(DEBUG_CATEGORY_CHAT, "CPU indicator initialized: tooltip=network-core-load average=1s tooltip_delay_ms=0");
    layout->addLayout(headerRow);
    auto* filterRow = new QHBoxLayout; filterRow->setContentsMargins(17, 2, 17, 6);
    m_filter = new QLineEdit(this); m_filter->setObjectName("channelFilter");
    m_filter->setPlaceholderText(QCoreApplication::translate("ChatGui", "Quick filter"));
    m_filter->setClearButtonEnabled(true); m_filter->setToolTip(QStringLiteral("Ctrl+K"));
    m_filter->setStyleSheet("QLineEdit { padding: 7px; border-radius: 10px; background: palette(button); border: 1px solid transparent; }"
                           "QLineEdit:focus { border-color: palette(link); }");
    m_searchIcon = m_filter->addAction(ChatStyle::icon(ChatStyle::Search, palette().color(QPalette::PlaceholderText)), QLineEdit::LeadingPosition);
    auto* hint = new QLabel(QStringLiteral("Ctrl K"), m_filter);
    hint->setObjectName("filterShortcut"); hint->setAttribute(Qt::WA_TransparentForMouseEvents);
    hint->setStyleSheet("color: palette(placeholder-text); font-size: 11px;");
    hint->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    auto* hintRow = new QHBoxLayout(m_filter); hintRow->setContentsMargins(0, 0, 12, 0); hintRow->addWidget(hint);
    filterRow->addWidget(m_filter); layout->addLayout(filterRow);
    connect(m_filter, &QLineEdit::textChanged, this, [this] { updateFilterHint(); });
    auto* shortcut = new QShortcut(QKeySequence(Qt::CTRL | Qt::Key_K), this);
    connect(shortcut, &QShortcut::activated, this, [this] { m_filter->setFocus(); m_filter->selectAll(); });
    m_filter->installEventFilter(this);
    connect(m_filter, &QLineEdit::textChanged, this, &ChannelList::filterChannels);
    connect(m_filter, &QLineEdit::returnPressed, this, [this] {
        for (int i = 0; i < m_model->rowCount(); ++i) {
            if (m_listView->isRowHidden(i) || m_model->item(i)->data(ChannelIsSectionRole).toBool()) continue;
            const auto idx = m_model->index(i, 0); m_listView->setCurrentIndex(idx); m_listView->setFocus(); return;
        }
    });
    m_groups = new QLabel(QCoreApplication::translate("ChatGui", "Groups and boards").toUpper(), this);
    m_groups->setStyleSheet("font-weight: 600; font-size: 11px; color: palette(placeholder-text); padding: 6px 21px; letter-spacing: 0.6px;");
    m_groups->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    m_empty = new QLabel(QCoreApplication::translate("ChatGui", "No matches"), this);
    m_empty->setAlignment(Qt::AlignCenter); m_empty->setMargin(12); m_empty->hide();
    layout->addWidget(m_groups); layout->addWidget(m_empty);

    m_listView->setModel(m_model);
    m_listView->setObjectName(QStringLiteral("channelItems"));
    m_listView->setStyleSheet("QListView#channelItems { border: none; background: palette(window);"
                             " border-bottom: 1px solid palette(mid); }");
    auto* delegate = new ChannelDelegate(this); m_listView->setItemDelegate(delegate);
    m_radioPtt = new QPushButton(m_listView->viewport());
    m_radioPtt->setObjectName("channelRadioPtt");
    m_radioPtt->setStyleSheet("QPushButton { background: transparent; border: none; }");
    m_radioPtt->setCursor(Qt::PointingHandCursor); m_radioPtt->setEnabled(false); m_radioPtt->hide();
    m_radioPtt->installEventFilter(this); m_listView->viewport()->installEventFilter(this);
    connect(m_radioPtt, &QPushButton::pressed, this, [this] {
        DEBUG_DEBUG(DEBUG_CATEGORY_RADIO, "ChannelList PTT: press channel=%s", qPrintable(m_activeRadioChannel));
        emit radioPttPressed();
    });
    connect(m_radioPtt, &QPushButton::released, this, &ChannelList::radioPttReleased);
    connect(m_listView->verticalScrollBar(), &QScrollBar::valueChanged, this, &ChannelList::updateRadioPttGeometry);
    connect(m_listView->horizontalScrollBar(), &QScrollBar::valueChanged, this, &ChannelList::updateRadioPttGeometry);
    connect(m_model, &QAbstractItemModel::modelReset, this, &ChannelList::updateRadioPttGeometry);
    DEBUG_DEBUG(DEBUG_CATEGORY_RADIO, "ChannelList PTT: right button, hold/double-click/unlock, grey idle / green TX");
    connect(delegate, &ChannelDelegate::clipboardClicked, this, [this](const QString& group) { m_clipboard->openMember(group); });
    m_listView->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_listView->setSelectionMode(QAbstractItemView::SingleSelection);
    m_listView->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_listView->setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
    m_listView->setMouseTracking(true);
    layout->addWidget(m_listView);

    auto *footer = new QWidget(this);
    m_footer = footer; m_footer->setObjectName("channelFooter");
    footer->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    auto *fl = new QHBoxLayout(footer);
    fl->setSizeConstraint(QLayout::SetNoConstraint);
    fl->setContentsMargins(20, 6, 14, 6);
    fl->setSpacing(0);
    footer->setStyleSheet("QWidget#channelFooter { border-bottom: 1px solid palette(mid); }");

    const QString actionStyle = QStringLiteral(
        "QPushButton { border: none; border-radius: 8px; background: transparent; }"
        "QPushButton:hover { background: palette(light); }");
    auto *gearBtn = new QPushButton(footer);
    gearBtn->setObjectName(QStringLiteral("settingsButton"));
    gearBtn->setIcon(ChatStyle::icon(ChatStyle::Settings, palette().color(QPalette::PlaceholderText), 21)); gearBtn->setIconSize(QSize(21, 21));
    gearBtn->setFixedSize(34, 34); gearBtn->setCursor(Qt::PointingHandCursor); gearBtn->setProperty("instantTooltip", true);
    gearBtn->setToolTip(QCoreApplication::translate("ChatGui", "Settings"));
    gearBtn->setAccessibleName(gearBtn->toolTip());
    gearBtn->setStyleSheet(actionStyle);
    DEBUG_DEBUG(DEBUG_CATEGORY_CHAT, "settings button initialized icon=gear icon_px=21 button=34x34 tooltip_delay_ms=0");
    fl->addWidget(m_cpuLoad); fl->addStretch();

    connect(gearBtn, &QPushButton::clicked, this, [this] { emit settingsRequested(); });

#ifdef CHATGUI_POSE
    auto* pose = new QPushButton(footer);
    pose->setObjectName("motionEstimationButton");
    pose->setToolTip(QStringLiteral("Motion Estimation"));
    pose->setAccessibleName(pose->toolTip());
    pose->setProperty("instantTooltip", true);
    pose->setCursor(Qt::PointingHandCursor);
    pose->setStyleSheet(actionStyle);
    pose->setFixedSize(34, 34);
    QPixmap figure(44, 44);
    figure.fill(Qt::transparent);
    QPainter painter(&figure);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.setPen(QPen(palette().color(QPalette::PlaceholderText), 3, Qt::SolidLine, Qt::RoundCap));
    painter.drawEllipse(QPoint(23, 7), 4, 4);
    painter.drawPolyline(QPolygon{QPoint(5, 23), QPoint(14, 14), QPoint(28, 17), QPoint(38, 9)});
    painter.drawLine(21, 16, 20, 26);
    painter.drawPolyline(QPolygon{QPoint(7, 37), QPoint(20, 26), QPoint(29, 29), QPoint(34, 40)});
    painter.end();
    pose->setIcon(QIcon(figure)); pose->setIconSize(QSize(22,22));
    fl->addWidget(pose);
    connect(pose, &QPushButton::clicked, this, &ChannelList::motionRequested);
#endif
    auto* music = new QPushButton(footer);
    music->setObjectName(QStringLiteral("musicAnalyzerButton"));
    music->setIcon(ChatStyle::icon(ChatStyle::Music, palette().color(QPalette::PlaceholderText), 18));
    music->setIconSize(QSize(18, 18)); music->setFixedSize(34, 34);
    music->setToolTip(QCoreApplication::translate("ChatGui", "Music analyzer"));
    music->setAccessibleName(music->toolTip()); music->setProperty("instantTooltip", true);
    music->setStyleSheet(actionStyle); music->setCursor(Qt::PointingHandCursor);
    fl->addWidget(music);
    connect(music, &QPushButton::clicked, this, &ChannelList::musicAnalyzerRequested);

    auto *monitorBtn = new QPushButton(footer);
    monitorBtn->setObjectName(QStringLiteral("connectionMonitorButton"));
    monitorBtn->setIcon(ChatStyle::icon(ChatStyle::Pulse, palette().color(QPalette::PlaceholderText), 18)); monitorBtn->setIconSize(QSize(18, 18));
    monitorBtn->setFixedSize(34, 34); monitorBtn->setCursor(Qt::PointingHandCursor); monitorBtn->setProperty("instantTooltip", true);
    monitorBtn->setToolTip(QCoreApplication::translate("ChatGui", "Connection Monitor"));
    monitorBtn->setAccessibleName(monitorBtn->toolTip());
    monitorBtn->setStyleSheet(actionStyle);
    fl->addWidget(monitorBtn);
    connect(monitorBtn, &QPushButton::clicked, this, [this] { emit connMonitorRequested(); });

    auto* trafficBtn = new QPushButton(footer);
    trafficBtn->setObjectName(QStringLiteral("networkTrafficButton"));
    trafficBtn->setIcon(ChatStyle::icon(ChatStyle::Chart, palette().color(QPalette::PlaceholderText), 18)); trafficBtn->setIconSize(QSize(18, 18));
    trafficBtn->setFixedSize(34, 34); trafficBtn->setCursor(Qt::PointingHandCursor); trafficBtn->setProperty("instantTooltip", true);
    trafficBtn->setToolTip(QCoreApplication::translate("ChatGui", "Network Traffic"));
    trafficBtn->setAccessibleName(trafficBtn->toolTip()); trafficBtn->setStyleSheet(actionStyle); fl->addWidget(trafficBtn);
    connect(trafficBtn, &QPushButton::clicked, this, &ChannelList::networkTrafficRequested);
    DEBUG_DEBUG(DEBUG_CATEGORY_CHAT, "network traffic button initialized icon=chart icon_px=18 button=34x34");

    const QString version = QCoreApplication::applicationVersion();
    auto* versionLabel = new QLabel(version.isEmpty() ? QString() : QStringLiteral("v%1").arg(version), footer);
    versionLabel->setObjectName("channelVersion");
    versionLabel->setStyleSheet("font-size: 10px; color: palette(placeholder-text);");
    fl->insertWidget(1, versionLabel);

    auto *createBtn = new QPushButton(this);
    createBtn->setObjectName(QStringLiteral("createGroupButton"));
    createBtn->setIcon(ChatStyle::icon(ChatStyle::Plus, palette().link().color(), 23)); createBtn->setIconSize(QSize(23, 23));
    createBtn->setFixedSize(34, 34); createBtn->setCursor(Qt::PointingHandCursor); createBtn->setProperty("instantTooltip", true);
    createBtn->setToolTip(QCoreApplication::translate("ChatGui", "Create group"));
    createBtn->setAccessibleName(createBtn->toolTip());
    createBtn->setStyleSheet(actionStyle);
    connect(createBtn, &QPushButton::clicked, this, [this] { emit createGroupRequested(); });
    createBtn->installEventFilter(this); gearBtn->installEventFilter(this);
    headerRow->addWidget(createBtn);

    auto *plusBtn = new QPushButton(footer);
    plusBtn->setObjectName(QStringLiteral("joinGroupButton"));
    plusBtn->setIcon(ChatStyle::icon(ChatStyle::Login, palette().color(QPalette::PlaceholderText), 18)); plusBtn->setIconSize(QSize(18, 18));
    plusBtn->setFixedSize(34, 34); plusBtn->setCursor(Qt::PointingHandCursor); plusBtn->setProperty("instantTooltip", true);
    plusBtn->setToolTip(QCoreApplication::translate("ChatGui", "Join"));
    plusBtn->setAccessibleName(plusBtn->toolTip());
    plusBtn->setStyleSheet(actionStyle);
    connect(plusBtn, &QPushButton::clicked, this, [this] { emit joinRequested(); });
    fl->addWidget(plusBtn);
    auto* linkBtn = new QPushButton(footer);
    linkBtn->setObjectName(QStringLiteral("openLinkButton"));
    linkBtn->setIcon(ChatStyle::icon(ChatStyle::Link, palette().color(QPalette::PlaceholderText), 18)); linkBtn->setIconSize(QSize(18, 18));
    linkBtn->setFixedSize(34, 34); linkBtn->setCursor(Qt::PointingHandCursor); linkBtn->setProperty("instantTooltip", true);
    linkBtn->setToolTip(QCoreApplication::translate("ChatGui", "Open link…"));
    linkBtn->setAccessibleName(linkBtn->toolTip()); linkBtn->setStyleSheet(actionStyle);
    connect(linkBtn, &QPushButton::clicked, this, &ChannelList::openLinkRequested);
    fl->addWidget(linkBtn);
    DEBUG_DEBUG(DEBUG_CATEGORY_CHAT, "open link button initialized location=channel-footer icon=link icon_px=18 button=34x34");
    DEBUG_DEBUG(DEBUG_CATEGORY_CHAT,
        "channel actions initialized icons=circle-plus/login icon_px=23/18 button=34x34 background=transparent tooltip_delay_ms=0");
    DEBUG_DEBUG(DEBUG_CATEGORY_CHAT, "connection monitor button initialized icon=activity icon_px=18 button=34x34 tooltip_delay_ms=0");

    m_footerOptional = {versionLabel, trafficBtn, monitorBtn, music};
    const auto margins = fl->contentsMargins();
    footer->setMinimumWidth(margins.left() + margins.right() + m_cpuLoad->width() +
                            plusBtn->width() + linkBtn->width() + 2 * fl->spacing());
    layout->addWidget(footer);
    auto* account = new QHBoxLayout; account->setContentsMargins(15, 10, 14, 10);
    auto* profile = new QPushButton(this); profile->setObjectName("profileButton");
    profile->setCursor(Qt::PointingHandCursor); profile->setStyleSheet(actionStyle);
    profile->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    profile->setAccessibleName(QCoreApplication::translate("ChatGui", "Profile"));
    auto* identity = new QHBoxLayout(profile); identity->setContentsMargins(5, 6, 5, 6); identity->setSpacing(12);
    m_profileImage = new ProfileImage(profile); m_profileImage->setFixedSize(38, 38); m_profileImage->setAlignment(Qt::AlignCenter);
    m_profileImage->setStyleSheet("background: palette(midlight); color: palette(link); font-size: 17px; border-radius: 19px;");
    m_profileImage->setTextFormat(Qt::PlainText); identity->addWidget(m_profileImage);
    auto* text = new QVBoxLayout; text->setSpacing(2);
    m_profileName = new QLabel(profile); m_profileName->setTextFormat(Qt::PlainText);
    m_profileName->setStyleSheet("font-weight: 600; font-size: 14px;");
    m_presence = new QLabel(profile);
    for (auto* label : {m_profileName, m_presence}) {
        label->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred); text->addWidget(label);
    }
    identity->addLayout(text, 1); profile->setMinimumHeight(50);
    connect(profile, &QPushButton::clicked, this, &ChannelList::profileRequested);
    account->addWidget(profile, 1); account->addWidget(gearBtn);
    layout->addLayout(account); setProfile({}, {}, false);
    auto targets = footer->findChildren<QWidget*>(); targets.append(footer);
    for (auto* target : targets) { target->setAcceptDrops(true); target->installEventFilter(this); }
    m_dropHint = new QLabel(footer); m_dropHint->setObjectName("ownFilesDropHint");
    m_dropHint->setAttribute(Qt::WA_TransparentForMouseEvents); m_dropHint->setAlignment(Qt::AlignCenter);
    m_dropHint->setStyleSheet("QLabel { border: 1px dashed palette(highlight); background: palette(window); color: palette(text); }");
    m_dropHint->hide();
    updateFooterVisibility();

    connect(m_listView->selectionModel(), &QItemSelectionModel::currentChanged,
            this, [this](const QModelIndex &current, const QModelIndex &) {
                if (current.isValid() && !current.data(ChannelIsSectionRole).toBool()) {
                    m_selectAfterLoad.clear();
                    QString cid = current.data(ChannelChannelIdRole).toString();
                    if (!cid.isEmpty()) emit channelSelected(cid);
                }
            });
    m_listView->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(m_listView, &QWidget::customContextMenuRequested, this, [this](const QPoint& point) {
        auto index = m_listView->indexAt(point);
        QString channel = index.data(ChannelChannelIdRole).toString();
        if (!index.isValid() || channel.isEmpty()) return;
        const bool dm = channel.startsWith(QStringLiteral("dm:"));
        const QString conv = channel.mid(3), name = index.data(ChannelNameRole).toString();
        const quint64 generation = index.data(ChannelDmGenerationRole).toULongLong();
        QPointer<ChannelList> guard(this);
        QMenu conversation;
        std::unique_ptr<GroupMenu> group;
        if (!dm) group = std::make_unique<GroupMenu>(name, index.data(ChannelIconRole).value<QIcon>());
        QMenu* menu = dm ? &conversation : group.get();
        connect(this, &QObject::destroyed, menu, &QMenu::close);
        if (m_db) connect(m_db, &QObject::destroyed, menu, &QMenu::close);
        if (dm) {
            auto* action = menu->addAction(ChatStyle::icon(ChatStyle::Trash, palette().brightText().color()),
                QCoreApplication::translate("ChatGui", "Delete conversation"));
            action->setObjectName(QStringLiteral("deleteDmAction"));
            action->setEnabled(generation && m_dmDeleting.value(conv) != generation);
        }
        auto* selected = menu->exec(m_listView->viewport()->mapToGlobal(point));
        if (!guard || !selected) return;
        for (int row = 0; row < m_model->rowCount(); row++) {
            auto* item = m_model->item(row);
            if (item->data(ChannelChannelIdRole).toString() != channel) continue;
            if (dm && (item->data(ChannelDmGenerationRole).toULongLong() != generation || m_dmDeleting.value(conv) == generation)) break;
            if (dm) emit dmDeleteRequested(conv, generation, name);
            else if (selected == group->settings) emit channelSettingsRequested(channel);
            else if (selected == group->share) emit shareInviteRequested(channel);
            else if (selected == group->blockchain) emit groupBlockchainRequested(channel);
            else if (selected == group->leave) emit leaveGroupRequested(channel);
            else if (selected == group->files) emit filesRequested(channel);
            return;
        }
        DEBUG_DEBUG(DEBUG_CATEGORY_CHAT, "ChannelList: stale menu action skipped channel=%s generation=%llu",
                    qPrintable(channel), (unsigned long long)generation);
    });
}

void ChannelList::setProfile(const QString& name, const QImage& image, bool online) {
    const QString title = name.isEmpty() ? QCoreApplication::translate("ChatGui", "My profile") : name;
    m_profileName->setText(title); m_profileName->setToolTip(title);
    m_presence->setText(QCoreApplication::translate("ChatGui", online ? "online" : "offline"));
    m_presence->setProperty("online", online);
    m_presence->setStyleSheet(online ? QStringLiteral("font-size: 12px; color: %1;").arg(ChatStyle::live(palette()).name()) :
                              QStringLiteral("font-size: 12px; color: palette(placeholder-text);"));
    m_profileImage->setProperty("online", online); m_profileImage->update();
    if (image.isNull()) m_profileImage->setText(title.left(1).toUpper());
    else m_profileImage->setPixmap(ChatStyle::avatarPhoto(image, 38, ChatStyle::AvatarShape::Person));
    DEBUG_DEBUG(DEBUG_CATEGORY_CHAT, "Navigation profile: online=%d avatar=%d named=%d", online, !image.isNull(), !name.isEmpty());
}

QIcon ChannelList::channelIcon(const QString& channel) const {
    for (int row = 0; row < m_model->rowCount(); ++row) {
        const auto* item = m_model->item(row);
        if (item->data(ChannelChannelIdRole).toString() == channel) return item->data(ChannelIconRole).value<QIcon>();
    }
    return {};
}

void ChannelList::filterChannels() {
    const QString text = m_filter->text().trimmed();
    int section = -1, groups = 0, conversations = 0;
    for (int row = 0; row < m_model->rowCount(); ++row) {
        const auto* item = m_model->item(row);
        if (item->data(ChannelIsSectionRole).toBool()) { section = row; continue; }
        const bool match = item->data(ChannelNameRole).toString().contains(text, Qt::CaseInsensitive);
        if (match) ++(section < 0 ? groups : conversations);
        if (m_listView->isRowHidden(row) == match) m_listView->setRowHidden(row, !match);
    }
    if (section >= 0) m_listView->setRowHidden(section, !conversations);
    m_groups->setVisible(groups || (text.isEmpty() && !conversations));
    m_empty->setVisible(!text.isEmpty() && !groups && !conversations);
    updateRadioPttGeometry();
    DEBUG_TRACE(DEBUG_CATEGORY_CHAT, "Quick filter: chars=%d groups=%d direct=%d", int(text.size()), groups, conversations);
}

void ChannelList::updateFooterVisibility() {
    if (m_footerOptional.isEmpty()) return;
    auto* row = static_cast<QHBoxLayout*>(m_footer->layout());
    const auto margins = row->contentsMargins();
    auto itemWidth = [](QWidget* widget) {
        return widget->sizeHint().expandedTo(widget->minimumSize()).boundedTo(widget->maximumSize()).width();
    };
    int needed = margins.left() + margins.right(), count = 0;
    for (int i = 0; i < row->count(); i++) if (auto* widget = row->itemAt(i)->widget()) { needed += itemWidth(widget); count++; }
    needed += qMax(0, count - 1) * row->spacing();
    for (auto* widget : m_footerOptional) {
        bool hide = needed > width();
        if (widget->isHidden() != hide) {
            widget->setVisible(!hide);
            DEBUG_DEBUG(DEBUG_CATEGORY_CHAT, "channel footer: width=%d item=%s visible=%d", width(), qPrintable(widget->objectName()), !hide);
        }
        if (hide) needed -= itemWidth(widget) + row->spacing();
    }
}

void ChannelList::updateFilterHint() {
    const int needed = m_filter->fontMetrics().horizontalAdvance(m_filter->placeholderText()) + 106;
    m_filter->findChild<QLabel*>("filterShortcut")->setVisible(m_filter->text().isEmpty() && m_filter->width() >= needed);
}

bool ChannelList::eventFilter(QObject* target, QEvent* event) {
    if (target == m_filter && event->type() == QEvent::Resize) updateFilterHint();
    if (target == m_filter && event->type() == QEvent::KeyPress && static_cast<QKeyEvent*>(event)->key() == Qt::Key_Escape) {
        m_filter->clear(); m_listView->setFocus(); return true;
    }
    if (target == m_radioPtt) {
        if (event->type() == QEvent::MouseButtonDblClick && m_radioPtt->isEnabled() &&
            static_cast<QMouseEvent*>(event)->button() == Qt::LeftButton) {
            DEBUG_DEBUG(DEBUG_CATEGORY_RADIO, "ChannelList PTT: double-click lock channel=%s", qPrintable(m_activeRadioChannel));
            emit radioPttLockRequested(); return true;
        }
        if (event->type() == QEvent::Hide || event->type() == QEvent::WindowDeactivate) releaseRadioPtt();
        return QWidget::eventFilter(target, event);
    }
    if (target == m_listView->viewport()) {
        if (event->type() == QEvent::Paint || event->type() == QEvent::Resize) updateRadioPttGeometry();
        return QWidget::eventFilter(target, event);
    }
    if (target == m_header && (event->type() == QEvent::Resize || event->type() == QEvent::FontChange)) {
        const auto title = m_header->accessibleName();
        m_header->setText(m_header->fontMetrics().horizontalAdvance(title) <= m_header->width() - 2 * m_header->margin() ? title : QString());
    }
    if (target == m_footer && (event->type() == QEvent::Resize || event->type() == QEvent::LayoutRequest)) updateFooterVisibility();
    if (target->property("instantTooltip").toBool()) {
        auto* button = static_cast<QWidget*>(target);
        if (event->type() == QEvent::Enter && button->isEnabled()) {
            QToolTip::showText(button->mapToGlobal(QPoint(button->width() / 2, button->height())), button->toolTip(), button);
            DEBUG_TRACE(DEBUG_CATEGORY_CHAT, "channel action tooltip shown button=%s", qPrintable(button->objectName()));
        } else if (event->type() == QEvent::Leave || event->type() == QEvent::MouseButtonPress || event->type() == QEvent::Hide) {
            QToolTip::hideText();
        }
    }
    if (event->type() == QEvent::DragLeave) { m_dropHint->hide(); return true; }
    if (event->type() != QEvent::DragEnter && event->type() != QEvent::DragMove && event->type() != QEvent::Drop)
        return QWidget::eventFilter(target, event);
    auto* drop = static_cast<QDropEvent*>(event);
    QString channel = m_listView->currentIndex().data(ChannelChannelIdRole).toString();
    QString reason;
    if (channel.size() != 64) reason = QCoreApplication::translate("ChatGui", "Select a group to upload files");
    else if (!m_db || !m_db->isOpen() || !gui_bridge_is_uasync_ready())
        reason = QCoreApplication::translate("ChatGui", "Upload unavailable");
    else if (!drop->mimeData()->hasUrls() || drop->mimeData()->urls().isEmpty() || !(drop->possibleActions() & Qt::CopyAction))
        reason = QCoreApplication::translate("ChatGui", "Drop local files to copy");
    QStringList paths;
    if (reason.isEmpty()) for (const auto& url : drop->mimeData()->urls()) {
        if (!url.isLocalFile() || url.toLocalFile().isEmpty()) {
            reason = QCoreApplication::translate("ChatGui", "Only local files can be uploaded"); break;
        }
        paths.append(url.toLocalFile());
    }
    if (event->type() == QEvent::Drop) m_dropHint->hide();
    else {
        m_dropHint->setGeometry(m_footer->rect());
        m_dropHint->setText(reason.isEmpty() ? QCoreApplication::translate("ChatGui", "Copy to my files") : reason);
        m_dropHint->show(); m_dropHint->raise();
    }
    if (!reason.isEmpty()) {
        if (event->type() != QEvent::DragMove)
            DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "file drop: rejected channel=%s reason=%s", qPrintable(channel), qPrintable(reason));
        drop->ignore();
        // После отклонённого DragEnter Qt не гарантирует DragLeave.
        m_dropHint->hide(); return true;
    }
    drop->setDropAction(Qt::CopyAction); drop->accept();
    if (event->type() == QEvent::Drop) {
        DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "file drop: accepted channel=%s files=%d", qPrintable(channel), int(paths.size()));
        QTimer::singleShot(0, this, [this, channel, paths] { emit ownFilesDropped(channel, paths); });
    }
    return true;
}

void ChannelList::setDmDeleting(const QString& convId, quint64 generation, bool deleting) {
    if (deleting) m_dmDeleting.insert(convId, generation);
    else if (m_dmDeleting.value(convId) == generation) m_dmDeleting.remove(convId);
}

void ChannelList::refreshDmPresence() {
    if (!m_dmPresenceTimer->isActive()) m_dmPresenceTimer->start();
}

void ChannelList::clearDmPresence() {
    m_dmPresenceTimer->stop();
    m_dmOnline.clear();
    for (int i = 0; i < m_model->rowCount(); i++) {
        auto* item = m_model->item(i);
        if (item->data(ChannelChannelIdRole).toString().startsWith(QStringLiteral("dm:")))
            item->setData(false, ChannelDmOnlineRole);
    }
}

void ChannelList::onDmCallRoute(const uint8_t* data, int len) {
    if (!data || len < 66 || !data[0] || len != 65 + data[0]) {
        DEBUG_WARN(DEBUG_CATEGORY_CALL, "PM presence snapshot: invalid size=%d", len); return;
    }
    QString conv = QString::fromUtf8((const char*)data + 1, data[0]);
    const QByteArray group(reinterpret_cast<const char*>(data + 33 + data[0]), 32);
    const QByteArray peer(reinterpret_cast<const char*>(data + 1 + data[0]), 32);
    const QByteArray empty(32, '\0');
    const bool online = group != empty && peer != empty;
    if (m_dmOnline.value(conv) != online)
        DEBUG_INFO(DEBUG_CATEGORY_CALL, "PM presence: conv=%s online=%d", conv.toUtf8().constData(), online);
    m_dmOnline.insert(conv, online);
    for (int i = 0; i < m_model->rowCount(); i++) {
        auto* item = m_model->item(i);
        if (item->data(ChannelChannelIdRole).toString() == QStringLiteral("dm:") + conv)
            item->setData(online, ChannelDmOnlineRole);
    }
}

void ChannelList::setCpuLoad(int percent) { m_cpuLoad->setValue(percent); }

#if defined(__linux__) || defined(_WIN32)
void ChannelList::setAudioWarning(const QString& warning) {
    const auto action = QCoreApplication::translate("ChatGui", "Click to retry opening the selected audio devices.");
    m_audioWarning->setToolTip(warning.isEmpty() ? QString() :
        QStringLiteral("<qt>%1<br><br>%2</qt>").arg(warning.toHtmlEscaped().replace('\n', "<br>"), action.toHtmlEscaped()));
    m_audioWarning->setAccessibleDescription(warning);
    m_audioWarning->setVisible(!warning.isEmpty());
}
#endif

void ChannelList::loadChannels() {
    if (!m_db || !m_db->isOpen()) {
        m_loadGeneration++; m_loadPending = m_reloadPending = false; m_selectAfterLoad.clear();
        clearDmPresence(); applyNavigation({}); return;
    }
    if (m_loadPending) { m_reloadPending = true; return; }
    if (!m_db->hasAsyncReader()) {
        const char* path = sqlite3_db_filename(m_db->m_db, "main");
        if (path && *path) { DEBUG_ERROR(DEBUG_CATEGORY_SYS, "channel list: file database requires asynchronous reader"); return; }
        DbReadView view(m_db->m_db, m_db->dbPath());
        const auto snapshot = view.getNavigation();
        if (view.sqlError() != SQLITE_OK) {
            DEBUG_ERROR(DEBUG_CATEGORY_SYS, "channel list: RAM snapshot failed rc=%d", view.sqlError()); return;
        }
        applyNavigation(snapshot); return;
    }
    m_loadPending = true; m_reloadPending = false; const auto generation = ++m_loadGeneration;
    DEBUG_DEBUG(DEBUG_CATEGORY_SYS, "channel list: READ queued generation=%llu", (unsigned long long)generation);
    const bool accepted = m_db->readAsync(this, [](DbReadView& view, QVariant* value) {
        *value = QVariant::fromValue(view.getNavigation()); return SQLITE_OK;
    }, [this, generation](const db_async_result& status, const QVariant& value) {
        if (generation != m_loadGeneration) return;
        if (!m_db || !m_db->isOpen()) { m_loadPending = false; loadChannels(); return; }
        if (status.status != DB_ASYNC_OK || !value.canConvert<NavigationSnapshot>()) {
            DEBUG_ERROR(DEBUG_CATEGORY_SYS, "channel list: READ failed generation=%llu status=%d rc=%d: %s",
                (unsigned long long)generation, status.status, status.sqlite_code, status.message);
            m_loadPending = false; if (m_reloadPending) loadChannels(); return;
        }
        const auto snapshot = value.value<NavigationSnapshot>();
        DEBUG_DEBUG(DEBUG_CATEGORY_SYS, "channel list: READ applied generation=%llu groups=%d conversations=%d",
            (unsigned long long)generation, int(snapshot.channels.size()), int(snapshot.conversations.size()));
        const bool reload = m_reloadPending; m_reloadPending = false;
        const QPointer<ChannelList> self(this); applyNavigation(snapshot, !reload);
        if (!self || generation != m_loadGeneration) return;
        m_loadPending = false; if (reload || m_reloadPending) loadChannels();
    });
    if (!accepted) {
        m_loadPending = false;
        DEBUG_ERROR(DEBUG_CATEGORY_SYS, "channel list: READ scheduling rejected generation=%llu", (unsigned long long)generation);
    }
}

/* Только готовые значения: отрисовка, декодирование JPEG и presence не обращаются к SQLite. */
void ChannelList::applyNavigation(const NavigationSnapshot& snapshot, bool settled) {
    m_visibleDm.clear();
    for (const auto& dm : snapshot.conversations) m_visibleDm.append(dm.convId);
    refreshDmPresence();
    const QString requested = m_selectAfterLoad;
    QHash<QString, int> peersOnline;
    for (int row = 0; row < m_model->rowCount(); row++) {
        auto* item = m_model->item(row);
        peersOnline.insert(item->data(ChannelChannelIdRole).toString(), item->data(ChannelPeersOnlineRole).toInt());
    }
    QString selectedCid;
    if (m_listView->currentIndex().isValid())
        selectedCid = m_listView->currentIndex().data(ChannelChannelIdRole).toString();

    auto* sel = m_listView->selectionModel();
    QSignalBlocker selectionSignals(sel);
    m_model->clear();
    {
        const auto& channels = snapshot.channels;
        static const QColor colors[] = {
            QColor(74,144,226), QColor(126,211,33), QColor(245,166,35),
            QColor(208,2,27),   QColor(144,19,254), QColor(0,184,148)
        };
        int ci = 0;

        for (const auto& ch : channels) {
            auto letter = ch.name.mid(0, 1).toUpper();
            if (letter.isEmpty()) letter = "#";
            auto *item = new QStandardItem();
            item->setData(ch.groupType == QStringLiteral("kanban") ? QStringLiteral("▦ ") + ch.name : ch.name, ChannelNameRole);
            item->setData(ch.channelId,   ChannelChannelIdRole);
            item->setData(ch.channelId == m_activeRadioChannel, ChannelRadioActiveRole);
            item->setData(ch.channelId == m_activeRadioChannel && m_radioTransmitting, ChannelRadioTransmittingRole);
            const int clipboardType = m_clipboard->memberType(ch.channelId);
            item->setData(m_clipboard->memberSender(ch.channelId), ChannelClipboardSenderRole);
            if (clipboardType) item->setData(ClipboardExchange::contentIcon(clipboardType, QColor("#FFC107")), ChannelClipboardIconRole);
            item->setData(snapshot.previews.value(ch.channelId), ChannelLastMessageRole);
            item->setData(ch.unreadCount, ChannelUnreadCountRole);
            item->setData(ch.lastMsgAt,   ChannelLastMsgAtRole);
            item->setData(peersOnline.value(ch.channelId), ChannelPeersOnlineRole);
            item->setData(m_autoConnectActive, ChannelAutoConnectActiveRole);
            item->setData(makeChannelIcon(colors[ci % 6], letter), ChannelIconRole);
            if (auto* avatars = GroupAvatarManager::instance()) {
                const QByteArray bytes = snapshot.avatars.value(ch.channelId);
                const QImage image = avatars->image(ch.channelId, ch.avatarVersion, ch.avatarHash, &bytes);
                if (!image.isNull()) item->setData(QIcon(ChatStyle::avatarPhoto(image, 41, ChatStyle::AvatarShape::Group)), ChannelIconRole);
            }
            m_model->appendRow(item);
            DEBUG_DEBUG(DEBUG_CATEGORY_CHAT, "ChannelList::loadChannels row=%d cid='%s' name='%s' unread=%d lastMsgAt=%lld",
                       m_model->rowCount()-1, qPrintable(ch.channelId), qPrintable(ch.name), ch.unreadCount,
                       (long long)ch.lastMsgAt);
            ci++;
        }

        /* ── секция «Личные» (DM-беседы) ── */
        const auto& dms = snapshot.conversations;
        if (!dms.isEmpty()) {
            auto *section = new QStandardItem();
            section->setData(QCoreApplication::translate("ChatGui", "Direct messages"), ChannelNameRole);
            section->setData(true, ChannelIsSectionRole);
            section->setFlags(Qt::NoItemFlags);
            m_model->appendRow(section);

            static const QColor dmColor(0x8E, 0x44, 0xAD);
            for (const auto& dm : dms) {
                QString name = dm.peerName;
                if (name.isEmpty()) name = QString::fromLatin1(dm.peerEd25519.toHex());
                auto letter = name.mid(0, 1).toUpper();
                if (letter.isEmpty()) letter = "@";
                auto *item = new QStandardItem();
                item->setData(name, ChannelNameRole);
                item->setData(QStringLiteral("dm:") + dm.convId, ChannelChannelIdRole);
                item->setData(QVariant::fromValue(dm.generation), ChannelDmGenerationRole);
                item->setData(m_dmOnline.value(dm.convId), ChannelDmOnlineRole);
                item->setData(QString(), ChannelLastMessageRole);
                item->setData(0, ChannelUnreadCountRole);
                item->setData(dm.lastTs, ChannelLastMsgAtRole);
                item->setData(makeChannelIcon(dmColor, letter, true), ChannelIconRole);
                m_model->appendRow(item);
                DEBUG_DEBUG(DEBUG_CATEGORY_DM, "ChannelList::loadChannels dm row=%d conv='%s' peer='%s'",
                           m_model->rowCount()-1, qPrintable(dm.convId), qPrintable(name));
            }
        }
    }
    auto select = [this, sel](const QString& id) {
        if (id.isEmpty()) return false;
        for (int row = 0; row < m_model->rowCount(); row++) {
            const auto index = m_model->index(row, 0);
            if (index.data(ChannelChannelIdRole).toString() != id) continue;
            sel->select(index, QItemSelectionModel::ClearAndSelect); sel->setCurrentIndex(index, QItemSelectionModel::NoUpdate); return true;
        }
        return false;
    };
    if (select(requested)) m_selectAfterLoad.clear();
    else if (settled && !requested.isEmpty()) {
        DEBUG_WARN(DEBUG_CATEGORY_CHAT, "channel list: requested row missing from final snapshot ch=%s", qPrintable(requested));
        m_selectAfterLoad.clear();
    }
    if (!m_listView->currentIndex().isValid()) select(selectedCid);
    if (!m_listView->currentIndex().isValid()) {
        for (int row = 0; row < m_model->rowCount(); ++row) {
            QModelIndex idx = m_model->index(row, 0);
            if (idx.data(ChannelIsSectionRole).toBool()) continue;
            sel->select(idx, QItemSelectionModel::ClearAndSelect);
            sel->setCurrentIndex(idx, QItemSelectionModel::NoUpdate);
            break;
        }
    }
    filterChannels();
    const QString chosen = m_listView->currentIndex().data(ChannelChannelIdRole).toString();
    selectionSignals.unblock();
    if (!chosen.isEmpty()) emit channelSelected(chosen);
}

void ChannelList::selectChannel(const QString& channelId) {
    if (channelId.isEmpty()) {
        DEBUG_WARN(DEBUG_CATEGORY_CHAT, "ChannelList: empty selection ID ignored"); return;
    }
    m_selectAfterLoad.clear();
    for (int row = 0; row < m_model->rowCount(); row++) {
        if (m_model->item(row)->data(ChannelChannelIdRole).toString() == channelId) {
            QModelIndex idx = m_model->index(row, 0);
            m_listView->selectionModel()->select(idx, QItemSelectionModel::ClearAndSelect);
            m_listView->selectionModel()->setCurrentIndex(idx, QItemSelectionModel::NoUpdate);
            return;
        }
    }
    if (m_loadPending) m_selectAfterLoad = channelId;
}

void ChannelList::setChannelPeersOnline(const QString& channelId, int count) {
    if (count < 0) {
        DEBUG_WARN(DEBUG_CATEGORY_CHAT, "ChannelList: invalid online count=%d channel=%s", count, qPrintable(channelId)); return;
    }
    int found = 0;
    for (int row = 0; row < m_model->rowCount(); row++) {
        QStandardItem* item = m_model->item(row);
        if (item) {
            QString itemCid = item->data(ChannelChannelIdRole).toString();
            int match = (itemCid == channelId) ? 1 : 0;
            if (match) {
                item->setData(count, ChannelPeersOnlineRole);
                item->setData(m_autoConnectActive ? 1 : 0, ChannelAutoConnectActiveRole);
                found = 1;
                break;
            }
        }
    }
    if (!found)
        DEBUG_DEBUG(DEBUG_CATEGORY_CHAT, "ChannelList: channel=%s not found in model", qPrintable(channelId));
}

void ChannelList::setAutoConnectActive(bool active) {
    m_autoConnectActive = active;
    for (int row = 0; row < m_model->rowCount(); row++) {
        QStandardItem* item = m_model->item(row);
        if (item && !item->data(ChannelIsSectionRole).toBool()
            && !item->data(ChannelChannelIdRole).toString().startsWith(QStringLiteral("dm:")))
            item->setData(active, ChannelAutoConnectActiveRole);
    }
}

void ChannelList::setChannelUnreadCount(const QString& channelId, int count) {
    if (count < 0) {
        DEBUG_WARN(DEBUG_CATEGORY_CHAT, "ChannelList: invalid unread count=%d channel=%s", count, qPrintable(channelId)); return;
    }
    for (int row = 0; row < m_model->rowCount(); row++) {
        QStandardItem* item = m_model->item(row);
        if (item && item->data(ChannelChannelIdRole).toString() == channelId) {
            int old = item->data(ChannelUnreadCountRole).toInt();
            DEBUG_DEBUG(DEBUG_CATEGORY_CHAT, "ChannelList::setChannelUnreadCount ch=%s %d->%d",
                       qPrintable(channelId), old, count);
            item->setData(count, ChannelUnreadCountRole);
            return;
        }
    }
    DEBUG_DEBUG(DEBUG_CATEGORY_CHAT, "ChannelList::setChannelUnreadCount ch=%s not found", qPrintable(channelId));
}

int ChannelList::getChannelUnreadCount(const QString& channelId) const {
    for (int row = 0; row < m_model->rowCount(); row++) {
        QStandardItem* item = m_model->item(row);
        if (item && item->data(ChannelChannelIdRole).toString() == channelId)
            return item->data(ChannelUnreadCountRole).toInt();
    }
    return 0;
}

void ChannelList::changeEvent(QEvent* event) {
    QWidget::changeEvent(event);
    if (event->type() != QEvent::PaletteChange) return;
    const QColor color = palette().color(QPalette::PlaceholderText);
    if (m_presence && m_presence->property("online").toBool())
        m_presence->setStyleSheet(QStringLiteral("font-size: 12px; color: %1;").arg(ChatStyle::live(palette()).name()));
    if (m_searchIcon) m_searchIcon->setIcon(ChatStyle::icon(ChatStyle::Search, palette().color(QPalette::PlaceholderText)));
    const struct { const char* name; ChatStyle::Icon icon; } icons[] = {
        {"settingsButton", ChatStyle::Settings}, {"connectionMonitorButton", ChatStyle::Pulse}, {"musicAnalyzerButton", ChatStyle::Music},
        {"networkTrafficButton", ChatStyle::Chart}, {"createGroupButton", ChatStyle::Plus},
        {"joinGroupButton", ChatStyle::Login}, {"openLinkButton", ChatStyle::Link}
    };
    for (const auto& entry : icons)
        if (auto* button = findChild<QPushButton*>(QLatin1String(entry.name)))
            button->setIcon(ChatStyle::icon(entry.icon, entry.icon == ChatStyle::Plus ? palette().link().color() : color, button->iconSize().width()));
    DEBUG_DEBUG(DEBUG_CATEGORY_CHAT, "Channel actions: palette changed, icon color=%s", qPrintable(color.name()));
}
