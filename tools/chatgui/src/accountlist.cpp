#include "devgroupdialog.h"
#include <QPushButton>
#include <QCoreApplication>
#include "accountlist.h"
#include "membernetworkpanel.h"
#include "chat_style.h"
#include <QtEndian>
#include "group_menu.h"
#include <QHBoxLayout>
#include "addressprofiletext.h"
#include "accountdelegate.h"
#include "memberlistmodel.h"
#include "avatars/avatargallery.h"
#include "memberpropsdialog.h"
#include "renamedialog.h"
#include "../db/db_manager.h"
#include "../transport/gui_bridge.h"
#include <QVBoxLayout>
#include <QSplitter>
#include <QLabel>
#include <QDateTime>
#include <QFont>
#include <QSet>
#include <QMessageBox>
#include <QShowEvent>
#include <QHideEvent>
#include <QHostAddress>
#include <QScopeGuard>
#include <QMenu>
#include <QInputDialog>
#include <QDialogButtonBox>
#include <QLineEdit>
#include <QSortFilterProxyModel>
#include <QTreeWidget>
#include <QHeaderView>
#include <QScrollBar>
#include <QContextMenuEvent>
#include <QKeyEvent>
#include <QMouseEvent>
#include <algorithm>
#include <cstring>
#include <utility>
#include "../../../lib/platform_compat.h"

extern "C" {
    #include "../lib/socket_compat.h"
    #include "../lib/debug_config.h"
    #include "chat/chat_core.h"
    #include "dm/dm_core.h"
    #include "routing_layer/topo_node.h"
    #include "routing_layer/topo_node_sqlite.h"
    #include "member_files/protocol.h"
    #include "../../lib/mem.h"
}

static QList<QPointer<AccountList>> g_detailTargets; // только GUI; каждый ответ коррелируется своей панелью
static quint64 g_nextDetailRequest = 0; // только GUI-поток, не сбрасывается при пересоздании панели

static void memberDetailCb(const uint8_t* data, int len) {
    const auto targets = g_detailTargets;
    for (const auto& target : targets) if (target) target->onMemberDetailData(data, len);
}

/* pressed приходит только для жеста списка, который делегат не забрал себе. */
class MemberRowsView final : public QListView {
public:
    MemberRowsView(bool mainList, QWidget* parent) : QListView(parent), m_mainList(mainList) {
        setUniformItemSizes(true);
        connect(this, &QListView::pressed, this, [this](const QModelIndex& index) {
            const auto target = rowId(index);
            if (m_pressButton == Qt::RightButton) {
                m_menuTarget = target;
                if (index.data(GroupedMemberModel::TargetedRole).toBool())
                    m_menuTarget = {MemberRowId::Kind::Member, index.data(GroupedMemberModel::ActionPeerRole).toByteArray()};
                if (m_mainList) choose(m_menuTarget, "right press");
            } else if (m_pressButton == Qt::LeftButton) {
                if (m_mainList) choose(target, "left press");
                else m_pressedDevice = target;
            }
        });
        if (!m_mainList) connect(this, &QListView::clicked, this, [this](const QModelIndex& index) {
            const auto target = std::exchange(m_pressedDevice, {});
            if (target.kind == MemberRowId::Kind::Member && target == rowId(index)) choose(target, "device click");
        });
    }

    std::function<MemberRowId(const QModelIndex&)> rowId;
    std::function<void(const MemberRowId&, const char*)> choose;
    std::function<void(const MemberRowId&, const QPoint&)> openMenu;

    void cancelGestures() { m_menuTarget = {}; m_pressedDevice = {}; }

protected:
    void dataChanged(const QModelIndex& first, const QModelIndex& last, const QVector<int>& roles) override {
        // AccountDelegate возвращает постоянный sizeHint. Обновление значений не требует раскладки QListView.
        QAbstractItemView::dataChanged(first, last, roles);
    }

    void mousePressEvent(QMouseEvent* event) override {
        cancelGestures();
        m_pressButton = event->button();
        const bool clear = m_mainList && m_pressButton == Qt::LeftButton && !indexAt(event->pos()).isValid();
        QListView::mousePressEvent(event);
        m_pressButton = Qt::NoButton;
        if (clear) choose({}, "empty click");
    }

    void keyPressEvent(QKeyEvent* event) override {
        if (event->key() == Qt::Key_Return || event->key() == Qt::Key_Enter) {
            event->accept();
            if (currentIndex().isValid()) choose(rowId(currentIndex()), "keyboard activation");
            return;
        }
        const auto previous = currentIndex();
        QListView::keyPressEvent(event);
        if (m_mainList && event->isAccepted() && currentIndex() != previous && currentIndex().isValid())
            choose(rowId(currentIndex()), "keyboard navigation");
    }

    void contextMenuEvent(QContextMenuEvent* event) override {
        auto target = std::exchange(m_menuTarget, {});
        if (event->reason() == QContextMenuEvent::Keyboard) target = rowId(currentIndex());
        event->accept();
        if (target.kind != MemberRowId::Kind::None) openMenu(target, event->globalPos());
    }

private:
    const bool m_mainList; // В подсписке выбор открывает карточку и скрывает сам подсписок.
    Qt::MouseButton m_pressButton = Qt::NoButton;
    MemberRowId m_menuTarget; // Мышь может открыть меню уже после перестройки видимых строк.
    MemberRowId m_pressedDevice;
};

QString AccountList::addrStr(const QByteArray& addr, int family) {
    if (!family) return "?";
    const int required = family == 4 ? 4 : family == 6 ? 16 : 0;
    if (!required || addr.size() < required) {
        DEBUG_ERROR(DEBUG_CATEGORY_CONNECTION, "member detail address invalid family=%d bytes=%lld required=%d",
                    family, (long long)addr.size(), required); return "?";
    }
    if (family == 4) {
        const auto* a = reinterpret_cast<const uint8_t*>(addr.constData());
        return QString("%1.%2.%3.%4").arg(a[0]).arg(a[1]).arg(a[2]).arg(a[3]);
    }
    Q_IPV6ADDR ip{}; memcpy(ip.c, addr.constData(), sizeof(ip.c));
    return '[' + QHostAddress(ip).toString() + ']';
}

QString AccountList::relativeTimeStr(qint64 timestamp) {
    if (timestamp <= 0) return "";
    qint64 diff = QDateTime::currentSecsSinceEpoch() - timestamp;
    if (diff < 0) diff = 0;
    if (diff < 60)  return QCoreApplication::translate("ChatGui", "%1s").arg(diff);
    if (diff < 3600) return QCoreApplication::translate("ChatGui", "%1m").arg(diff / 60);
    if (diff < 86400) return QCoreApplication::translate("ChatGui", "%1h").arg(diff / 3600);
    return QCoreApplication::translate("ChatGui", "%1d").arg(diff / 86400);
}

AccountList::AccountList(DbManager* db, QWidget *parent, QWidget* networkHost)
    : QWidget(parent)
    , m_listView(new MemberRowsView(true, this))
    , m_model(new MemberListModel(this))
    , m_db(db)
    , m_header(nullptr)
    , m_detailPanel(nullptr)
{
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);

    m_header = new QLabel(QCoreApplication::translate("ChatGui", "Members"), this);
    auto* heading = new QHBoxLayout; heading->setContentsMargins(21, 14, 13, 9); heading->setSpacing(8);
    m_header->setStyleSheet("font-weight: 600; font-size: 16px;");
    m_header->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Preferred);
    m_count = new QLabel(QStringLiteral("0"), this);
    m_count->setStyleSheet("font-size: 14px; color: palette(placeholder-text);");
    m_addMember = new QPushButton(ChatStyle::icon(ChatStyle::Invite, palette().link().color()), QString(), this);
    m_addMember->setIconSize(QSize(20, 20)); m_addMember->setObjectName("inviteGroupMember"); m_addMember->setFixedSize(32, 32);
    m_addMember->setToolTip(QCoreApplication::translate("ChatGui", "Invite to group"));
    m_addMember->setAccessibleName(m_addMember->toolTip()); m_addMember->hide();
    m_addMember->setStyleSheet("QPushButton { border: none; border-radius: 8px; } QPushButton:hover { background: palette(button); }");
    connect(m_addMember, &QPushButton::clicked, this, [this] {
        if (m_channelId.size() == 64) emit inviteGroupRequested(m_channelId);
    });
    heading->addWidget(m_header); heading->addWidget(m_count); heading->addStretch(); heading->addWidget(m_addMember);
    layout->addLayout(heading);
    m_presence = new QLabel(this); m_presence->setObjectName("memberPresence");
    m_presence->setStyleSheet("font-size: 11px; font-weight: 600; color: palette(placeholder-text); padding: 1px 5px 5px 24px;");
    m_presence->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    m_presence->hide(); layout->addWidget(m_presence);

    m_dmDevices = new QTreeWidget(this); m_dmDevices->setObjectName("dmDevices");
    m_dmDevices->setStyleSheet("QTreeWidget#dmDevices { border: none; border-top: 1px solid palette(mid); }");
    m_dmDevices->setColumnCount(2); m_dmDevices->setHeaderHidden(true); m_dmDevices->setRootIsDecorated(false);
    m_dmDevices->setItemsExpandable(false); m_dmDevices->setIndentation(12);
    m_dmDevices->header()->setSectionResizeMode(0, QHeaderView::Stretch);
    m_dmDevices->header()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
    m_dmDevices->hide(); layout->addWidget(m_dmDevices, 1);
    m_dmTimer = new QTimer(this); m_dmTimer->setInterval(2000);
    connect(m_dmTimer, &QTimer::timeout, this, &AccountList::refresh);

    m_grouped = new GroupedMemberModel(m_model, this);
    connect(m_grouped, &QAbstractItemModel::modelAboutToBeReset, this, &AccountList::saveMemberViewport);
    m_listView->setModel(m_grouped);
    connect(m_grouped, &QAbstractItemModel::modelReset, this, &AccountList::restoreMemberViewport);
    m_listView->setObjectName(QStringLiteral("memberItems"));
    m_listView->setStyleSheet("QListView#memberItems { border: none; background: palette(window); }");
    auto* delegate = new AccountDelegate(m_listView);
    auto* devicesDelegate = new AccountDelegate(this);
    m_listView->setItemDelegate(delegate);
    connect(delegate, &AccountDelegate::groupToggleRequested, this, [this](const QModelIndex& index) {
        const auto target = m_grouped->rowId(index.row());
        if (m_grouped->toggle(index.row())) selectTarget(target, "group disclosure");
    });
    for (auto* actions : {delegate, devicesDelegate}) {
        connect(actions, &AccountDelegate::assignmentRequested, this, &AccountList::assignmentRequested);
        connect(actions, &AccountDelegate::radioMuteRequested, this, [this](const QModelIndex& index) {
            const auto peer = QByteArray::fromHex(index.data(MemberListModel::Ed25519Role).toByteArray());
            if (peer.size() != 32) return;
            if (gui_bridge_toggle_member_radio_mute(m_channelId.toUtf8().constData(), reinterpret_cast<const uint8_t*>(peer.constData())) < 0)
                QMessageBox::warning(this, QCoreApplication::translate("ChatGui", "Error"),
                    QCoreApplication::translate("ChatGui", "Cannot change radio listening setting"));
        });
        connect(actions, &AccountDelegate::avatarRequested, this, [this](const QModelIndex& index) {
            showAvatarGallery(m_channelId, index.data(MemberListModel::AvatarEdRole).toByteArray());
        });
        connect(actions, &AccountDelegate::radioCallRequested, this, [this](const QModelIndex& index) { callMember(index, true); });
        connect(actions, &AccountDelegate::callRequested, this, [this](const QModelIndex& index) { callMember(index, false); });
    }
    m_listView->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_listView->setSelectionMode(QAbstractItemView::SingleSelection);
    m_listView->setMouseTracking(true);
    m_listView->setIconSize(QSize(MemberListModel::kAvatarSize, MemberListModel::kAvatarSize));
    m_listView->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_listView->setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
    m_detailPanel = new QWidget(this);
    auto* detailLayout = new QVBoxLayout(m_detailPanel);
    detailLayout->setContentsMargins(0, 0, 0, 0);
    detailLayout->setSpacing(0);

    m_detailHeader = new QLabel(QCoreApplication::translate("ChatGui", "Select a member"), m_detailPanel);
    m_detailHeader->setObjectName("memberDetailHeader");
    m_detailHeader->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    m_detailHeader->setStyleSheet("font-weight: bold; padding: 4px 8px; background: palette(window);");
    auto* detailHeading = new QHBoxLayout;
    m_pathCount = new QLabel(m_detailPanel);
    m_pathCount->setStyleSheet("color:palette(placeholder-text); padding-right:10px;");
    m_pathCount->hide();
    m_deviceIcon = new QLabel(m_detailPanel);
    m_deviceIcon->setContentsMargins(10, 7, 0, 7);
    m_deviceIcon->hide();
    detailHeading->addWidget(m_deviceIcon);
    detailHeading->addWidget(m_detailHeader, 1);
    detailHeading->addWidget(m_pathCount);
    detailLayout->addLayout(detailHeading);

    m_route = new MemberRouteWidget(m_detailPanel);
    detailLayout->addWidget(m_route, 1);
    m_interfaces = new DeviceInterfaces(m_detailPanel);
    m_interfaces->hide();
    detailLayout->addWidget(m_interfaces, 1);
    m_network = new MemberNetworkPanel(networkHost ? networkHost : this);
    m_showNetwork = new QPushButton(QCoreApplication::translate("ChatGui", "Addresses and connections"), m_detailPanel);
    m_showNetwork->setObjectName("showMemberNetwork");
    m_showNetwork->setCheckable(true);
    m_showNetwork->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
    m_showNetwork->setCursor(Qt::PointingHandCursor);
    m_showNetwork->setStyleSheet("QPushButton {text-align:left; color:palette(link); border:1px solid palette(midlight);"
        "border-radius:8px; padding:7px; margin:4px 6px;} QPushButton:hover,QPushButton:checked {background:palette(alternate-base);}");
    detailLayout->addWidget(m_showNetwork);
    connect(m_route, &QAbstractButton::clicked, this, [this] {
        if (m_network) { m_network->toggle(true); m_showNetwork->setChecked(m_network->isVisible()); }
    });
    connect(m_showNetwork, &QPushButton::clicked, this, [this] {
        if (m_network) { m_network->toggle(false); m_showNetwork->setChecked(m_network->isVisible()); }
    });
    connect(m_network, &MemberNetworkPanel::closed, this, [this] { m_showNetwork->setChecked(false); });

    auto *memberSplitter = new QSplitter(Qt::Vertical, this);
    memberSplitter->setObjectName(QStringLiteral("memberSections"));
    memberSplitter->setHandleWidth(1);
    memberSplitter->setStyleSheet("QSplitter#memberSections::handle:vertical { background: palette(mid); }");
    memberSplitter->addWidget(m_listView);
    memberSplitter->addWidget(m_detailPanel);
    memberSplitter->setStretchFactor(0, 3);
    memberSplitter->setStretchFactor(1, 2);
    memberSplitter->setSizes({360, 240});
    layout->addWidget(memberSplitter, 1);
    m_detailPanel->hide();
    auto* monitor = new QPushButton(this); monitor->setObjectName("connectionsButton");
    monitor->setCursor(Qt::PointingHandCursor);
    monitor->setStyleSheet("QPushButton { border: none; border-top: 1px solid palette(mid); } QPushButton:hover { background: palette(button); }");
    monitor->setFixedHeight(46);
    auto* monitorRow = new QHBoxLayout(monitor); monitorRow->setContentsMargins(16, 8, 16, 8); monitorRow->setSpacing(9);
    auto* label = new QLabel(QCoreApplication::translate("ChatGui", "Connections"), monitor);
    label->setStyleSheet("font-weight: 500; color: palette(placeholder-text);");
    auto* pulse = new QLabel(monitor); pulse->setObjectName("connectionsIcon"); monitorRow->addWidget(pulse);
    monitor->setAccessibleName(label->text());
    m_connections = new QLabel(QStringLiteral("0"), monitor); m_connections->setObjectName("connectionCount");
    m_connections->setAlignment(Qt::AlignCenter); m_connections->setMinimumWidth(22); m_connections->setFixedHeight(22);
    m_connections->setStyleSheet("border-radius: 11px; padding: 0 5px; background: palette(midlight); color: palette(link); font-weight: 600;");
    monitorRow->addWidget(label); monitorRow->addWidget(m_connections); monitorRow->addStretch();
    auto* arrow = new QLabel(monitor); arrow->setObjectName("connectionsArrow");
    updatePanelIcons();
    monitorRow->addWidget(arrow); layout->addWidget(monitor);
    connect(monitor, &QPushButton::clicked, this, &AccountList::connectionsRequested);
    DEBUG_DEBUG(DEBUG_CATEGORY_CHAT, "Member panel: single 1px separators, list side frames removed, detail divider=1px");

    m_groupDevicesModel = new QSortFilterProxyModel(this); m_groupDevicesModel->setSourceModel(m_model);
    m_groupDevicesModel->setFilterRole(MemberListModel::ActiveDevgroupRole); m_groupDevicesModel->setSortRole(Qt::UserRole + 2);
    m_groupDevicesModel->sort(0, Qt::DescendingOrder);
    m_groupDevices = new MemberRowsView(false, m_detailPanel); m_groupDevices->setObjectName("devgroupDevices");
    m_groupDevices->setFrameShape(QFrame::NoFrame);
    m_groupDevices->setModel(m_groupDevicesModel); m_groupDevices->setItemDelegate(devicesDelegate);
    m_groupDevices->setEditTriggers(QAbstractItemView::NoEditTriggers); m_groupDevices->setMouseTracking(true);
    m_groupDevices->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_groupDevices->setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
    m_groupDevices->hide(); detailLayout->addWidget(m_groupDevices, 1);

    m_listView->rowId = [this](const QModelIndex& index) { return m_grouped->rowId(index.row()); };
    m_groupDevices->rowId = [](const QModelIndex& index) {
        return index.isValid() ? MemberRowId{MemberRowId::Kind::Member, index.data(MemberListModel::AvatarEdRole).toByteArray()} : MemberRowId{};
    };
    for (auto* view : {m_listView, m_groupDevices}) {
        auto* actions = static_cast<AccountDelegate*>(view->itemDelegate());
        connect(actions, &AccountDelegate::menuRequested, this, [this, view](const QModelIndex& index, const QPoint& pos) {
            auto target = view->rowId(index);
            if (index.data(GroupedMemberModel::TargetedRole).toBool())
                target = {MemberRowId::Kind::Member, index.data(GroupedMemberModel::ActionPeerRole).toByteArray()};
            DEBUG_DEBUG(DEBUG_CATEGORY_CHAT, "Member options menu: row=%d kind=%d", index.row(), int(target.kind));
            // QMenu::exec запускает вложенный цикл. Сначала завершаем доставку release в QListView.
            QTimer::singleShot(0, view, [this, view, target, pos, channel = m_channelId] {
                if (channel == m_channelId) showMemberContextMenu(view, target, pos);
            });
        });
        view->choose = [this](const MemberRowId& target, const char* source) { selectTarget(target, source); };
        view->openMenu = [this, view](const MemberRowId& target, const QPoint& pos) { showMemberContextMenu(view, target, pos); };
        connect(view, &QListView::doubleClicked, this, &AccountList::onMemberDoubleClicked);
    }

    connect(m_listView->selectionModel(), &QItemSelectionModel::selectionChanged,
            m_listView->viewport(), qOverload<>(&QWidget::update));

    m_detailClock.start();
    m_detailTimer = new QTimer(this);
    m_detailTimer->setInterval(1000);
    connect(m_detailTimer, &QTimer::timeout, this, &AccountList::onDetailTimerTick);
    connect(m_model, &MemberListModel::snapshotChanged, this, &AccountList::onSnapshotChanged);

    if (g_detailTargets.isEmpty()) {
        gui_bridge_set_radio_mute_result_cb([](const uint8_t* data, int len) {
            if (!data || len != CHAT_RADIO_MUTE_RESULT_SIZE) { DEBUG_ERROR(DEBUG_CATEGORY_RADIO, "radio: invalid GUI mute result bytes=%d", len); return; }
            if (data[64]) return;
            const auto targets = g_detailTargets;
            for (auto it = targets.crbegin(); it != targets.crend(); ++it) {
                if (!*it || !(*it)->isVisible() || (*it)->m_channelId != QString::fromLatin1(QByteArray(reinterpret_cast<const char*>(data), 32).toHex())) continue;
                QMessageBox::warning(*it, QCoreApplication::translate("ChatGui", "Error"),
                    QCoreApplication::translate("ChatGui", "Cannot change radio listening setting"));
                return;
            }
            DEBUG_WARN(DEBUG_CATEGORY_RADIO, "radio mute failed with no visible member panel group=%s member=%s",
                        QByteArray(reinterpret_cast<const char*>(data), 32).toHex().constData(), QByteArray(reinterpret_cast<const char*>(data + 32), 32).toHex().constData());
        });
        gui_bridge_set_member_detail_cb(memberDetailCb);
    }
    g_detailTargets.append(this);
    DEBUG_DEBUG(DEBUG_CATEGORY_CONNECTION, "member detail panel registered count=%lld", (long long)g_detailTargets.size());

}

QSize AccountList::minimumSizeHint() const {
    QSize size = QWidget::minimumSizeHint();
    size.setWidth(qRound(size.width() / 1.6));
    return size;
}

AccountList::~AccountList() {
    clearMemberDetail();
    delete m_network.data();
    g_detailTargets.erase(std::remove_if(g_detailTargets.begin(), g_detailTargets.end(), [this](const auto& target) {
        return !target || target.data() == this;
    }), g_detailTargets.end());
    if (g_detailTargets.isEmpty()) { gui_bridge_set_radio_mute_result_cb(nullptr); gui_bridge_set_member_detail_cb(nullptr); }
    DEBUG_DEBUG(DEBUG_CATEGORY_CONNECTION, "member detail panel removed remaining=%lld", (long long)g_detailTargets.size());
}

void AccountList::updatePanelIcons() {
    const auto ink = palette().color(QPalette::PlaceholderText);
    QPixmap device(30, 30);
    device.fill(Qt::transparent);
    QPainter painter(&device);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.setPen(Qt::NoPen);
    painter.setBrush(palette().alternateBase());
    painter.drawEllipse(0, 0, 29, 29);
    ChatStyle::drawIcon(painter, {5, 5, 19, 19}, ChatStyle::Desktop, palette().link().color());
    painter.setPen(QPen(palette().window(), 2));
    painter.setBrush(ChatStyle::live(palette()));
    painter.drawEllipse(19, 19, 10, 10);
    painter.end();
    m_deviceIcon->setPixmap(device);
    m_showNetwork->setIcon(ChatStyle::icon(ChatStyle::Network, palette().link().color()));
    m_addMember->setIcon(ChatStyle::icon(ChatStyle::Invite, ink, 20));
    findChild<QLabel*>("connectionsIcon")->setPixmap(ChatStyle::icon(ChatStyle::Pulse, ink).pixmap(18, 18));
    findChild<QLabel*>("connectionsArrow")->setPixmap(ChatStyle::icon(ChatStyle::Next, ink, 17).pixmap(17, 17));
    DEBUG_DEBUG(DEBUG_CATEGORY_CHAT, "Participant panel: updated invite and connection icons, color=%s", qPrintable(ink.name()));
}

void AccountList::changeEvent(QEvent* event) {
    QWidget::changeEvent(event);
    if (event->type() == QEvent::PaletteChange && findChild<QLabel*>("connectionsArrow")) updatePanelIcons();
}

void AccountList::setConnectionCount(int count) {
    const auto value = QString::number(count);
    if (m_connections->text() == value) return;
    m_connections->setText(value); m_connections->parentWidget()->setAccessibleDescription(value);
}

void AccountList::updateMemberCount() {
    int active = 0, online = 0;
    for (int i = 0; i < m_model->rowCount(); ++i) {
        const auto row = m_model->index(i);
        if (row.data(Qt::UserRole + 3).toInt() & CHAT_MEMBER_FLAG_DELETED) continue;
        ++active;
        if (row.data(MemberListModel::OnlineRole).toBool()) ++online;
    }
    m_count->setText(QString::number(active));
    m_presence->setVisible(!m_dmGeneration && active > 0);
    m_presence->setText(QCoreApplication::translate("ChatGui", "Online · %1     Offline · %2").arg(online).arg(active - online).toUpper());
    emit memberCountChanged(active, online);
}

void AccountList::setDeviceButtons(bool enabled) {
    m_deviceButtons = enabled;
    m_grouped->setCallTarget(selectedMemberKey(), enabled);
}

void AccountList::callMember(const QModelIndex& index, bool radio) {
    const QByteArray peer = QByteArray::fromHex(index.data(MemberListModel::Ed25519Role).toByteArray());
    const bool devices = index.data(GroupedMemberModel::GroupHeaderRole).toBool() && !index.data(GroupedMemberModel::TargetedRole).toBool();
    const auto member = m_model->member(peer);
    if (!member || !member->online || (!devices && member->is_self) || (member->flags & CHAT_MEMBER_FLAG_DELETED) ||
        (devices && !index.data(GroupedMemberModel::CallAvailableRole).toBool())) {
        DEBUG_WARN(DEBUG_CATEGORY_CALL, "Call target unavailable: radio=%d group=%d peer=%s", radio, devices, peer.toHex().constData());
        return;
    }
    DEBUG_INFO(DEBUG_CATEGORY_CALL, "Member call: radio=%d group=%d peer=%s", radio, devices, peer.toHex().constData());
    if (radio) emit radioCallRequested(m_channelId, peer, devices);
    else emit callRequested(m_channelId, peer, devices ? index.data(Qt::DisplayRole).toString() : QString::fromUtf8(member->name), devices);
}

void AccountList::setChannel(const QString& channelId, quint64 dmGeneration) {
    const QByteArray channel = channelId.toUtf8();
    if (channel.size() >= int(sizeof(chat_member_list_req::ch_id)) || channel.contains('\0')) {
        DEBUG_ERROR(DEBUG_CATEGORY_CHAT_SYNC, "member panel channel rejected bytes=%lld embedded_nul=%d",
                    (long long)channel.size(), channel.contains('\0')); return;
    }
    if (!dmGeneration && channelId.startsWith("dm:") && m_db && m_db->isOpen())
        for (const auto& conv : m_db->getDmConversations())
            if (conv.convId == channelId.mid(3) && conv.mode == DM_MODE_GROUPS) { dmGeneration = conv.generation; break; }
    const bool changed = m_channelId != channelId || m_dmGeneration != dmGeneration;
    if (changed) {
        selectTarget({}, "channel changed");
        m_listView->cancelGestures(); m_groupDevices->cancelGestures();
        m_dmDevices->clear(); m_dmSnapshot.clear();
    }
    m_channelId = channelId;
    m_dmGeneration = channelId.startsWith("dm:") ? dmGeneration : 0;
    m_dmDevices->setVisible(m_dmGeneration != 0);
    m_listView->parentWidget()->setVisible(!m_dmGeneration); // Общий splitter списка/карточки не занимает место в режиме PM.
    m_listView->setVisible(!m_dmGeneration);
    m_count->setVisible(!m_dmGeneration);
    if (m_dmGeneration) m_presence->hide();
    m_addMember->setVisible(channelId.size() == 64);
    if (m_dmGeneration && isVisible()) m_dmTimer->start(); else m_dmTimer->stop();

    bool isOwner = false;
    if (m_db && m_db->isOpen()) {
        const auto chs = m_db->getChannels();
        for (const auto& ch : chs) {
            if (ch.channelId == channelId) { isOwner = (ch.ed25519_privkey.size() == 32); break; }
        }
    }

    m_model->setChannel(channelId.startsWith("dm:") ? QString() : channelId, isOwner);
    if (changed) m_listView->verticalScrollBar()->setValue(0);
    if (m_dmGeneration) refresh();

    m_header->setText(isOwner ? QCoreApplication::translate("ChatGui", "Members 🔑") : QCoreApplication::translate("ChatGui", "Members"));
    m_header->setToolTip(isOwner ? QCoreApplication::translate("ChatGui", "Group owner (has private key)") : QString());
}

void AccountList::refresh() {
    if (!m_dmGeneration) { m_model->refresh(); return; }
    if (!gui_bridge_is_uasync_ready()) return;
    auto* req = static_cast<dm_messages_req*>(u_calloc(1, sizeof(dm_messages_req)));
    if (!req) { DEBUG_ERROR(DEBUG_CATEGORY_DM, "DM members: request allocation failed"); return; }
    req->inst = gui_bridge_get_inst(); req->generation = m_dmGeneration;
    snprintf(req->conv_id, sizeof(req->conv_id), "%s", m_channelId.mid(3).toUtf8().constData());
    if (gui_bridge_post_uasync_owned_fn(dm_members_trampoline, req) < 0) {
        DEBUG_WARN(DEBUG_CATEGORY_DM, "DM members: request rejected conv=%s", req->conv_id); u_free(req);
    }
}

void AccountList::onDmMembers(const uint8_t* data, int len) {
    if (!data || len < 12 || !data[0] || data[0] > 63 || len < 11 + data[0]) {
        DEBUG_ERROR(DEBUG_CATEGORY_DM, "DM members: invalid header bytes=%d", len); return;
    }
    const int cl = data[0], count = data[9 + cl] | (unsigned(data[10 + cl]) << 8);
    const QString channel = "dm:" + QString::fromUtf8(reinterpret_cast<const char*>(data + 1), cl);
    if (!m_dmGeneration || m_channelId != channel || mf_get64(data + 1 + cl) != m_dmGeneration) return;
    if (count > DM_TARGET_MAX || len != 11 + cl + count * DM_MEMBER_WIRE_SIZE) {
        DEBUG_ERROR(DEBUG_CATEGORY_DM, "DM members: invalid count=%d bytes=%d", count, len); return;
    }
    const QByteArray snapshot(reinterpret_cast<const char*>(data), len);
    if (snapshot == m_dmSnapshot) return;
    QVector<QPair<int, chat_member_display>> members; QSet<QByteArray> nodes;
    for (int i = 0; i < count; i++) {
        const auto* row = data + 11 + cl + i * DM_MEMBER_WIRE_SIZE; chat_member_display member{};
        if (row[0] > 1 || chat_core_deserialize_member(row + 1, &member) || mf_zero(member.ed25519, 32)) {
            DEBUG_ERROR(DEBUG_CATEGORY_DM, "DM members: invalid/duplicate row=%d", i); return;
        }
        const QByteArray ed(reinterpret_cast<const char*>(member.ed25519), 32);
        if (nodes.contains(ed)) { DEBUG_ERROR(DEBUG_CATEGORY_DM, "DM members: duplicate peer=%s", ed.toHex().constData()); return; }
        nodes.insert(ed); members.append({row[0], member});
    }
    std::stable_sort(members.begin(), members.end(), [](const auto& a, const auto& b) {
        if (a.first != b.first) return a.first < b.first;
        if (a.second.is_self != b.second.is_self) return a.second.is_self > b.second.is_self;
        if (a.second.online != b.second.online) return a.second.online > b.second.online;
        return memcmp(a.second.ed25519, b.second.ed25519, 32) < 0;
    });
    const QByteArray selected = m_dmDevices->currentItem() ? m_dmDevices->currentItem()->data(0, Qt::UserRole).toByteArray() : QByteArray();
    const int scroll = m_dmDevices->verticalScrollBar()->value();
    m_dmDevices->clear(); QTreeWidgetItem* sections[2];
    for (int side = 0; side < 2; side++) {
        sections[side] = new QTreeWidgetItem(m_dmDevices, {QCoreApplication::translate("ChatGui", side ? "Peer devices" : "My devices")});
        sections[side]->setFlags(Qt::ItemIsEnabled); QFont font = sections[side]->font(0); font.setBold(true);
        sections[side]->setFont(0, font); sections[side]->setExpanded(true);
    }
    for (const auto& entry : members) {
        const auto& member = entry.second;
        auto* row = new QTreeWidgetItem(sections[entry.first], {QString::fromUtf8(member.name),
            QCoreApplication::translate("ChatGui", member.online ? "online" : "offline")});
        const QByteArray ed(reinterpret_cast<const char*>(member.ed25519), 32);
        row->setData(0, Qt::UserRole, ed);
        row->setToolTip(0, QString::fromLatin1(ed.toHex()));
        if (member.is_self) { QFont font = row->font(0); font.setBold(true); row->setFont(0, font); }
        if (ed == selected) m_dmDevices->setCurrentItem(row);
    }
    m_dmDevices->verticalScrollBar()->setValue(scroll); m_dmSnapshot = snapshot;
    DEBUG_DEBUG(DEBUG_CATEGORY_DM, "DM members: panel updated channel=%s count=%d", qPrintable(channel), count);
}

void AccountList::selectTarget(const MemberRowId& target, const char* source) {
    using Kind = MemberRowId::Kind;
    if ((target.kind == Kind::Member && !m_model->member(target.key)) ||
        ((target.kind == Kind::DeviceGroup || target.kind == Kind::Deleted) && !m_grouped->indexForId(target).isValid())) {
        DEBUG_DEBUG(DEBUG_CATEGORY_CONNECTION, "member selection ignored: target disappeared channel=%s kind=%d key=%s source=%s",
            qPrintable(m_channelId), int(target.kind), target.key.toHex().constData(), source);
        return;
    }
    if (!(target == m_selection)) {
        clearMemberDetail();
        m_selection = target;
        m_grouped->setCallTarget(selectedMemberKey(), m_deviceButtons);
        DEBUG_TRACE(DEBUG_CATEGORY_CONNECTION, "member selection channel=%s kind=%d key=%s source=%s",
            qPrintable(m_channelId), int(target.kind), target.key.toHex().constData(), source);
        showSelectedDetail();
    }
    projectSelection();
}

void AccountList::projectSelection() {
    const auto index = m_grouped->indexForId(m_selection);
    auto* selection = m_listView->selectionModel();
    if (!index.isValid() && !selection->currentIndex().isValid() && !selection->hasSelection()) return;
    if (index.isValid() && selection->currentIndex() == index && selection->isSelected(index)) return;
    const bool autoScroll = m_listView->hasAutoScroll();
    m_listView->setAutoScroll(false);
    if (index.isValid()) selection->setCurrentIndex(index, QItemSelectionModel::ClearAndSelect);
    else selection->clear();
    m_listView->setAutoScroll(autoScroll);
}

void AccountList::saveMemberViewport() {
    const auto first = m_listView->indexAt(QPoint(1, 0));
    m_viewAnchor = m_grouped->rowId(first.row());
    m_viewAnchorOffset = m_listView->visualRect(first).top();
    m_viewScroll = m_listView->verticalScrollBar()->value();
}

void AccountList::restoreMemberViewport() {
    m_listView->doItemsLayout();
    projectSelection();
    const auto first = m_grouped->indexForId(m_viewAnchor);
    auto* scroll = m_listView->verticalScrollBar();
    if (first.isValid()) {
        m_listView->scrollTo(first, QAbstractItemView::PositionAtTop);
        scroll->setValue(scroll->value() + m_listView->visualRect(first).top() - m_viewAnchorOffset);
    } else scroll->setValue(m_viewScroll);
    DEBUG_TRACE(DEBUG_CATEGORY_CONNECTION, "member viewport channel=%s anchor_kind=%d anchor=%s recovered=%d scroll=%d->%d",
        qPrintable(m_channelId), int(m_viewAnchor.kind), m_viewAnchor.key.toHex().constData(), first.isValid(), m_viewScroll, scroll->value());
    m_viewAnchor = {};
}

QByteArray AccountList::selectedMemberKey() const {
    return m_selection.kind == MemberRowId::Kind::Member ? m_selection.key : QByteArray();
}

void AccountList::showSelectedDetail() {
    m_detailPanel->setVisible(m_detailsEnabled && !m_dmGeneration &&
        (m_selection.kind == MemberRowId::Kind::DeviceGroup || m_selection.kind == MemberRowId::Kind::Member));
    if (!m_detailsEnabled) return;
    if (m_selection.kind == MemberRowId::Kind::DeviceGroup) {
        m_groupDevicesModel->setFilterFixedString(QString::fromLatin1(m_selection.key.toHex()));
        m_deviceIcon->hide(); m_interfaces->hide(); m_pathCount->hide();
        m_detailHeader->clear(); m_detailHeader->hide();
        m_route->hide(); m_showNetwork->hide(); m_groupDevices->show();
    } else if (m_selection.kind == MemberRowId::Kind::Member) {
        readDetailMetadata(); updateDetailDisplay();
        if (isVisible()) { m_detailTimer->start(); requestMemberDetail(); }
    }
}

void AccountList::setDetailsEnabled(bool enabled) {
    if (m_detailsEnabled == enabled) return;
    m_detailsEnabled = enabled;
    clearMemberDetail();

    showSelectedDetail();
    DEBUG_DEBUG(DEBUG_CATEGORY_KANBAN, "member details enabled=%d channel=%s", enabled, qPrintable(m_channelId));
}

void AccountList::resetRoute() {
    m_detailHops.clear(); m_snapLinks.clear(); m_snapSocks.clear();
    m_connectionId = m_bestLink = 0; m_chainRtt = UINT16_MAX;
}

void AccountList::clearMemberDetail() {
    if (m_detailRequest) DEBUG_DEBUG(DEBUG_CATEGORY_CONNECTION,
        "member detail cleared channel=%s peer=%s request=%llu", qPrintable(m_channelId),
        selectedMemberKey().toHex().constData(), (unsigned long long)m_detailRequest);
    m_detailTimer->stop(); m_detailRequest = 0; m_detailDirty = false;
    resetRoute(); m_detailAddrs.clear();
    if (m_network) { m_network->hide(); m_network->setContent({}, {}, {}); }
    m_detailLastSeen = 0; m_detailCreated = 0; m_detailConnectionOrder.clear();
    m_pathCount->hide();
    m_detailHeader->setText(QCoreApplication::translate("ChatGui", "Select a member"));
    m_deviceIcon->hide(); m_interfaces->hide();
    m_route->setRoute({});
    m_groupDevices->cancelGestures(); m_groupDevices->hide(); m_detailHeader->show(); m_route->show(); m_showNetwork->show();
}

QByteArray AccountList::ownGroupNode(const QString& group) const {
    if (group.isEmpty()) return {};
    for (int row = 0; row < m_model->rowCount(); ++row) {
        const auto index = m_model->index(row);
        if (index.data(Qt::UserRole + 2).toBool() && index.data(MemberListModel::DevgroupRole).toString() == group &&
            !(index.data(Qt::UserRole + 3).toInt() & CHAT_MEMBER_FLAG_DELETED)) return index.data(MemberListModel::AvatarEdRole).toByteArray();
    }
    return {};
}

void AccountList::renameGroup(QString group) {
    const QByteArray own = ownGroupNode(group); const auto member = m_model->member(own);
    if (!member) { DEBUG_WARN(DEBUG_CATEGORY_CHAT, "devgroup rename ignored: group is no longer ours"); return; }
    const QString channel = m_channelId; QPointer<AccountList> alive(this);
    QPointer<QInputDialog> dialog = new QInputDialog(this);
    const auto release = qScopeGuard([dialog] { if (dialog) delete dialog.data(); });
    dialog->setObjectName("devgroupRenameDialog"); dialog->setWindowTitle(QCoreApplication::translate("ChatGui", "Rename"));
    dialog->setLabelText(QCoreApplication::translate("ChatGui", "Device group name"));
    dialog->setTextValue(QString::fromUtf8(member->devgroup_name));
    if (auto* edit = dialog->findChild<QLineEdit*>()) edit->setMaxLength(63);
    connect(dialog, &QInputDialog::textValueChanged, dialog, [dialog](const QString& name) {
        const auto bytes = name.trimmed().toUtf8();
        if (auto* box = dialog->findChild<QDialogButtonBox*>())
            box->button(QDialogButtonBox::Ok)->setEnabled(!bytes.isEmpty() && bytes.size() <= 63 && !bytes.contains('\0'));
    });
    const int result = dialog->exec();
    if (!alive || !dialog || result != QDialog::Accepted) return;
    if (channel != m_channelId || ownGroupNode(group) != own) {
        DEBUG_WARN(DEBUG_CATEGORY_CHAT, "devgroup rename cancelled: membership/channel changed"); return;
    }
    const QString name = dialog->textValue().trimmed();
    if (name != QString::fromUtf8(member->devgroup_name)) renameMyDeviceGroup(this, name);
}

void AccountList::showEvent(QShowEvent* event) {
    QWidget::showEvent(event);
    DEBUG_DEBUG(DEBUG_CATEGORY_CHAT, "Member panel shown: width=%d minimum_width=%d layout_minimum_width=%d",
        width(), minimumSizeHint().width(), QWidget::minimumSizeHint().width());
    if (m_dmGeneration) { m_dmTimer->start(); refresh(); }
    if (m_detailsEnabled && m_selection.kind == MemberRowId::Kind::Member) {
        updateDetailDisplay();
        m_detailTimer->start();
        requestMemberDetail();
    }
}

void AccountList::hideEvent(QHideEvent* event) {
    m_dmTimer->stop();
    m_detailTimer->stop(); m_detailRequest = 0; resetRoute();
    if (m_network) m_network->hide();
    m_listView->cancelGestures(); m_groupDevices->cancelGestures();
    QWidget::hideEvent(event);
}

void AccountList::onSnapshotChanged(const QByteArray& ed) {
    using Kind = MemberRowId::Kind;
    updateMemberCount();
    if (m_selection.kind != Kind::Member) {
        if (m_selection.kind != Kind::None && !m_grouped->indexForId(m_selection).isValid()) selectTarget({}, "header removed");
        return;
    }
    if (!ed.isEmpty() && ed != m_selection.key) {
        const auto changed = m_model->member(ed);
        if (m_detailsEnabled && ((changed && changed->is_self) || m_detailHops.contains(ed))) updateDetailDisplay();
        return;
    }
    const auto selected = m_model->member(m_selection.key);
    if (!selected) { selectTarget({}, "member removed"); return; }
    if (!m_detailsEnabled) return;
    m_detailDirty = true;
    if (!selected->online || (!m_detailHops.isEmpty() && selected->intermediaries + 1 != m_detailHops.size())) resetRoute();
    updateDetailDisplay();
    requestMemberDetail();
}

/* Только статические сведения БД; имя и live-состояние принадлежат модели участников. */
void AccountList::readDetailMetadata() {
    const auto peer = selectedMemberKey();
    m_detailAddrs.clear(); m_detailLastSeen = 0; m_detailCreated = 0; m_detailConnectionOrder.clear();
    if (!m_db || !m_db->m_db || peer.isEmpty()) return;
    sqlite3* d = m_db->m_db;
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(d, "SELECT last_seen_at,created_at,x25519_pubkey FROM nodes WHERE ed25519_pubkey=?", -1, &st, nullptr) == SQLITE_OK) {
        int rc = sqlite3_bind_blob(st, 1, peer.constData(), peer.size(), SQLITE_STATIC);
        if (rc == SQLITE_OK) rc = sqlite3_step(st);
        if (rc == SQLITE_ROW) {
            m_detailLastSeen = sqlite3_column_int64(st, 0); m_detailCreated = sqlite3_column_int64(st, 1);
            char order[256];
            const auto* x = static_cast<const uint8_t*>(sqlite3_column_blob(st, 2));
            if (x && sqlite3_column_bytes(st, 2) == 32 && topo_node_sqlite_get_connection_order(d, x, order) == 0)
                m_detailConnectionOrder = QString::fromLatin1(order);
        }
        else if (rc != SQLITE_DONE) DEBUG_ERROR(DEBUG_CATEGORY_CONNECTION, "member detail dates read: %s", sqlite3_errmsg(d));
    } else DEBUG_ERROR(DEBUG_CATEGORY_CONNECTION, "member detail dates prepare: %s", sqlite3_errmsg(d));
    sqlite3_finalize(st);

    sqlite3_stmt* na = nullptr;
    if (sqlite3_prepare_v2(d,
        "SELECT family, protocol, address, port, socket_id, addr_type, nat_mapping, nat_inbound, nat_source"
        " FROM node_addresses WHERE node_x IN (SELECT x25519_pubkey FROM nodes WHERE ed25519_pubkey=?)", -1, &na, nullptr) != SQLITE_OK) {
        DEBUG_ERROR(DEBUG_CATEGORY_CONNECTION, "member detail addresses prepare: %s", sqlite3_errmsg(d)); return;
    }
    if (na) {
        int rc = sqlite3_bind_blob(na, 1, peer.constData(), peer.size(), SQLITE_STATIC);
        if (rc == SQLITE_OK) rc = sqlite3_step(na);
        for (; rc == SQLITE_ROW; rc = sqlite3_step(na)) {
            DetailAddress a;
            a.family   = sqlite3_column_int(na, 0);
            a.protocol = sqlite3_column_int(na, 1);
            const void* adr = sqlite3_column_blob(na, 2);
            int sz = sqlite3_column_bytes(na, 2);
            if (!adr || !((a.family == 4 && sz >= 4) || (a.family == 6 && sz >= 16))) {
                DEBUG_WARN(DEBUG_CATEGORY_CONNECTION, "member detail invalid stored address peer=%s family=%d bytes=%d",
                           peer.toHex().constData(), a.family, sz); continue;
            }
            if (adr && sz > 0) a.addr = QByteArray((const char*)adr, sz);
            a.port      = sqlite3_column_int(na, 3);
            a.socket_id = sqlite3_column_int(na, 4);
            a.addr_type = sqlite3_column_int(na, 5);
            a.nat_mapping = sqlite3_column_int(na, 6);
            a.nat_inbound = sqlite3_column_int(na, 7);
            a.nat_source = sqlite3_column_int(na, 8);
            if (!a.addr.isEmpty()) m_detailAddrs.append(a);
        }
        if (rc != SQLITE_DONE) DEBUG_ERROR(DEBUG_CATEGORY_CONNECTION, "member detail addresses read: %s", sqlite3_errmsg(d));
        sqlite3_finalize(na);
    }

    std::sort(m_detailAddrs.begin(), m_detailAddrs.end(),
        [](const DetailAddress& a, const DetailAddress& b) {
            if (a.socket_id != b.socket_id) return a.socket_id < b.socket_id;
            if (a.addr_type != b.addr_type) return a.addr_type < b.addr_type;
            if (a.addr != b.addr) return a.addr < b.addr;
            if (a.protocol != b.protocol) return a.protocol < b.protocol;
            return a.port < b.port;
        });

}

void AccountList::requestMemberDetail() {
    const auto peer = selectedMemberKey();
    if (!m_detailsEnabled || peer.isEmpty() || !isVisible()) return;
    if (!gui_bridge_is_uasync_ready()) {
        if (m_detailRequest) DEBUG_DEBUG(DEBUG_CATEGORY_CONNECTION, "member detail request abandoned: core unavailable request=%llu",
                                       (unsigned long long)m_detailRequest);
        m_detailRequest = 0;
        if (!m_detailHops.isEmpty() || !m_snapLinks.isEmpty() || !m_snapSocks.isEmpty()) { resetRoute(); updateDetailDisplay(); }
        return;
    }
    const qint64 now = m_detailClock.elapsed();
    if (m_detailRequest && now - m_detailRequestedAt < 5000) return;
    if (m_detailRequest) {
        DEBUG_WARN(DEBUG_CATEGORY_CONNECTION, "member detail timeout channel=%s peer=%s request=%llu",
            qPrintable(m_channelId), peer.toHex().constData(), (unsigned long long)m_detailRequest);
        resetRoute(); updateDetailDisplay();
    }
    auto* req = (chat_member_detail_req*)u_calloc(1, sizeof(chat_member_detail_req));
    if (!req) { DEBUG_ERROR(DEBUG_CATEGORY_CONNECTION, "member detail request allocation failed"); m_detailRequest = 0; return; }
    req->inst = gui_bridge_get_inst(); sc_hex_to_binary(m_channelId.toLatin1().constData(), req->group, sizeof(req->group));
    memcpy(req->ed, peer.constData(), sizeof(req->ed));
    if (++g_nextDetailRequest == 0) ++g_nextDetailRequest;
    req->request_id = g_nextDetailRequest;
    m_detailRequest = req->request_id; m_detailRequestedAt = now; m_detailDirty = false;
    DEBUG_TRACE(DEBUG_CATEGORY_CONNECTION, "member detail requested channel=%s peer=%s request=%llu", qPrintable(m_channelId),
        peer.toHex().constData(), (unsigned long long)m_detailRequest);
    if (gui_bridge_post_uasync_owned_fn(chat_core_collect_member_detail_trampoline, req) < 0) {
        DEBUG_WARN(DEBUG_CATEGORY_CONNECTION, "member detail request rejected channel=%s peer=%s request=%llu",
            qPrintable(m_channelId), peer.toHex().constData(), (unsigned long long)m_detailRequest);
        u_free(req); m_detailRequest = 0;
    }
}

void AccountList::onMemberDetailData(const uint8_t* data, int len) {
    chat_member_detail_view view{};
    if (len < 0) { DEBUG_ERROR(DEBUG_CATEGORY_CONNECTION, "member detail negative packet length=%d", len); return; }
    if (chat_core_parse_member_detail(data, (size_t)len, &view) < 0) return;
    const auto peer = selectedMemberKey();
    if (!m_detailRequest || view.request_id != m_detailRequest || m_channelId != QString::fromLatin1(QByteArray(reinterpret_cast<const char*>(view.group), 32).toHex()) ||
        peer != QByteArray(reinterpret_cast<const char*>(view.ed), sizeof(view.ed))) {
        DEBUG_TRACE(DEBUG_CATEGORY_CONNECTION, "member detail ignored stale request=%llu group=%s peer=%s",
            (unsigned long long)view.request_id, QByteArray(reinterpret_cast<const char*>(view.group), 32).toHex().constData(), QByteArray(reinterpret_cast<const char*>(view.ed), sizeof(view.ed)).toHex().constData()); return;
    }
    m_detailRequest = 0;
    if (view.result != CHAT_MEMBER_DETAIL_OK) {
        DEBUG_WARN(DEBUG_CATEGORY_CONNECTION, "member detail failed channel=%s peer=%s request=%llu result=%u",
            qPrintable(m_channelId), peer.toHex().constData(), (unsigned long long)view.request_id, view.result);
        resetRoute(); updateDetailDisplay(); return;
    }
    if (m_detailDirty) { requestMemberDetail(); return; }
    QVector<MemberLinkSnap> links;
    for (int i = 0; i < view.link_count; i++) {
        const uint8_t* p = view.links + i * CHAT_MEMBER_DETAIL_LINK_SIZE;
        MemberLinkSnap lk{};
        lk.direction = p[0]; lk.linkState = p[1]; lk.linkStatus = p[2]; lk.hasIp = p[3] != 0;
        lk.localFamily = p[4]; lk.localAddr = QByteArray((const char*)p + 5, 16);
        lk.localPort = (uint16_t)p[21] | ((uint16_t)p[22] << 8);
        lk.family = p[23]; lk.addr = QByteArray((const char*)p + 24, 16);
        lk.port = (uint16_t)p[40] | ((uint16_t)p[41] << 8);
        memcpy(lk.sockName, p + 42, 20); lk.protocol = QString::fromUtf8((const char*)p + 62);
        lk.ipHint = p[CHAT_MEMBER_DETAIL_IP_HINT_OFF];
        const auto* metrics = p + CHAT_MEMBER_DETAIL_QUALITY_OFF;
        lk.quality = {qFromLittleEndian<quint64>(metrics), lk.protocol, QString::fromUtf8(lk.sockName),
            qFromLittleEndian<quint16>(metrics + 8), qFromLittleEndian<quint16>(metrics + 10),
            qFromLittleEndian<quint16>(metrics + 12), lk.linkState == 3 && lk.linkStatus == 1};
        links.append(lk);
    }
    QVector<MemberSockSnap> socks;
    for (int i = 0; i < view.sock_count; i++) {
        const uint8_t* p = view.socks + i * CHAT_MEMBER_DETAIL_SOCK_SIZE;
        MemberSockSnap s{};
        uint32_t id = 0; for (int j = 0; j < 4; j++) id |= (uint32_t)p[j] << (8 * j);
        s.sockId = id; s.port = (uint16_t)p[4] | ((uint16_t)p[5] << 8);
        s.linksUp = (uint16_t)p[6] | ((uint16_t)p[7] << 8); s.linksDown = (uint16_t)p[8] | ((uint16_t)p[9] << 8);
        s.ifname = QString::fromUtf8((const char*)p + 10);
        s.index = qFromLittleEndian<quint32>(p + CHAT_MEMBER_DETAIL_SOCK_INDEX_OFF);
        s.protocol = p[CHAT_MEMBER_DETAIL_SOCK_PROTO_OFF];
        const auto* ip = p + CHAT_MEMBER_DETAIL_SOCK_ADDR_OFF;
        if (p[CHAT_MEMBER_DETAIL_SOCK_FAMILY_OFF] == 6) s.address.setAddress(ip);
        else s.address.setAddress(qFromBigEndian<quint32>(ip));
        socks.append(s);
    }
    QVector<QByteArray> hops;
    for (int i = 0; i < view.hop_count; i++) hops.append(QByteArray(reinterpret_cast<const char*>(view.hops + i * 32), 32));
    if (view.connection_id != m_connectionId) m_bestLink = 0;
    m_connectionId = view.connection_id;
    m_chainRtt = view.chain_rtt;
    m_snapLinks = links; m_snapSocks = socks; m_detailHops = hops;
    readDetailMetadata();
    /* Снимок сокетов локальный; socket_id другого узла относится к другому пространству ID. */
    const auto member = m_model->member(peer);
    const bool isSelf = member && member->is_self;
    int namedAddresses = 0;
    if (isSelf) {
        m_detailConnectionOrder = QString::fromLatin1(view.order);
        m_interfaces->setSnapshot(m_snapSocks, m_detailConnectionOrder);
        for (auto& a : m_detailAddrs) {
            for (const auto& s : m_snapSocks) {
                if (s.sockId == a.socket_id) { a.ifname = s.ifname; namedAddresses += !a.ifname.isEmpty(); break; }
            }
        }
    }
    DEBUG_TRACE(DEBUG_CATEGORY_CONNECTION, "member detail interfaces: peer=%s self=%d local_sockets=%d addresses=%d named=%d",
        peer.toHex().constData(), isSelf, (int)m_snapSocks.size(), (int)m_detailAddrs.size(), namedAddresses);
    updateDetailDisplay();
}

QString AccountList::detailNodeLabel(const QByteArray& ed, const char* memberName) const {
    const QString key = QString::fromLatin1(ed.toHex());
    const QString name = QString::fromUtf8(memberName);
    // Снимки CHAT и DM подставляют 16 и 24 знака ключа, если имя неизвестно.
    if (!name.isEmpty() && name != key.left(16) && name != key.left(24)) return name;
    if (m_db && m_db->isOpen()) {
        const QString stored = m_db->getNodeName(ed);
        if (!stored.isEmpty()) return stored;
    }
    return key.left(8) + QStringLiteral("...");
}

void AccountList::updateDetailDisplay() {
    const auto peer = selectedMemberKey();
    const auto member = m_model->member(peer);
    if (!member) return;
    const bool isSelf = member->is_self != 0;

    /* ── Header ── */
    const auto peerName = detailNodeLabel(peer, member->name);
    QString dotColor = member->online ? "#4CAF50" : "#9E9E9E";
    QStringList hdr;
    hdr.append(QString("<span style='color:%1;'>●</span> %2")
        .arg(dotColor, peerName.toHtmlEscaped()));
    if (m_detailLastSeen > 0)
        hdr.append(QCoreApplication::translate("ChatGui", "seen %1").arg(relativeTimeStr(m_detailLastSeen)));
    if (m_detailCreated > 0)
        hdr.append(QCoreApplication::translate("ChatGui", "created %1").arg(relativeTimeStr(m_detailCreated)));
    m_deviceIcon->setVisible(isSelf);
    m_interfaces->setVisible(isSelf);
    m_route->setVisible(!isSelf);
    if (isSelf && m_snapSocks.isEmpty()) m_interfaces->setSnapshot(m_snapSocks, m_detailConnectionOrder);
    m_detailHeader->setText(isSelf ? QCoreApplication::translate("ChatGui", "This device") : hdr.first());
    m_detailHeader->setToolTip(hdr.join("  "));

    MemberRoute route;
    route.peer = {peerName, {}, member->nat_type};
    route.self.name = MemberRouteWidget::tr("You");
    route.rtt = m_chainRtt ? m_chainRtt : member->rtt;
    if (isSelf) route.status = QCoreApplication::translate("ChatGui", "This device");
    else if (!member->online) route.status = QCoreApplication::translate("ChatGui", "offline");
    else if (m_detailHops.isEmpty()) route.status = QCoreApplication::translate("ChatGui", "Route unavailable");
    QHash<QByteArray, QIcon> avatars;
    for (int i = 0; i < m_model->rowCount(); ++i) {
        const auto index = m_model->index(i);
        const auto key = m_model->memberKeyAt(i);
        if (index.data(Qt::UserRole + 2).toBool()) {
            route.self.avatar = QIcon(m_model->routeAvatarAt(i));
            route.self.nat = m_model->member(key)->nat_type;
        }
        if (key == peer || m_detailHops.contains(key)) avatars.insert(key, QIcon(m_model->routeAvatarAt(i)));
    }
    route.peer.avatar = avatars.value(peer);
    for (int i = 1; i < m_detailHops.size(); ++i) {
        const auto& key = m_detailHops.at(i);
        const auto hop = m_model->member(key);
        route.via.append({detailNodeLabel(key, hop ? hop->name : nullptr), avatars.value(key)});
    }
    QVector<RouteLink> metrics;
    for (const auto& link : m_snapLinks) metrics.append(link.quality);
    const int best = RouteLink::choose(metrics, m_bestLink);
    if (best >= 0) {
        route.link = metrics[best];
        const int hint = m_snapLinks[best].ipHint;
        if (hint == CHAT_NAT_LOCAL) {
            route.self.nat = CHAT_NAT_LOCAL;
            if (route.via.isEmpty()) route.peer.nat = CHAT_NAT_LOCAL;
        } else if (hint == CHAT_NAT_DIRECT_UNTESTED) {
            if (route.self.nat != CHAT_NAT_DIRECT && route.self.nat != CHAT_NAT_DIRECT_FILTERED) route.self.nat = hint;
        } else if (hint == CHAT_NAT_UNKNOWN && (route.self.nat == CHAT_NAT_DIRECT || route.self.nat == CHAT_NAT_DIRECT_FILTERED ||
                   route.self.nat == CHAT_NAT_DIRECT_UNTESTED || route.self.nat == CHAT_NAT_INTERFACE || route.self.nat == CHAT_NAT_NO_ADDRESS)) {
            route.self.nat = hint;
        }
    }
    if (m_bestLink != route.link.id) {
        DEBUG_DEBUG(DEBUG_CATEGORY_CONNECTION, "member route conn=%llu best=%llu protocol=%s hops=%d local_type=%d peer_type=%d",
            (unsigned long long)m_connectionId, (unsigned long long)route.link.id, qPrintable(route.link.protocol), int(route.via.size()),
            route.self.nat, route.peer.nat);
        m_bestLink = route.link.id;
    }
    m_route->setRoute(route);
    m_pathCount->setVisible(isSelf || route.status.isEmpty());
    m_pathCount->setText(route.via.isEmpty() ? QCoreApplication::translate("ChatGui", "Direct connection")
        : QStringLiteral("BGP · %1").arg(route.via.size()));
    m_pathCount->setToolTip(route.via.isEmpty() ? m_pathCount->text()
        : QCoreApplication::translate("ChatGui", "Via nodes: %1").arg(route.via.size()));

    if (isSelf) {
        const auto os = QSysInfo::kernelType();
        m_pathCount->setText(os == "winnt" ? "Windows" : os == "linux" ? "Linux" : os);
        m_pathCount->setToolTip(QSysInfo::prettyProductName());
    }

    /* ── Body ── */
    QStringList lines;

    auto protoName = [](int protocol) -> QString {
        if (protocol & 0x04) return (protocol & 0x02) ? "TCP+REALITY" : "REALITY";
        switch (protocol) { case 1: return "UDP"; case 2: return "TCP"; default: return "?"; }
    };

    QString policy = QCoreApplication::translate("ChatGui", "unknown");
    if (!m_detailConnectionOrder.isEmpty()) {
        QStringList protocols;
        int i = 0;
        for (; i < m_detailConnectionOrder.size() && m_detailConnectionOrder[i].isLetter(); ++i)
            protocols.append(m_detailConnectionOrder[i] == 'T' ? "TCP" : m_detailConnectionOrder[i] == 'U' ? "UDP" : "REA");
        const QChar mode = m_detailConnectionOrder[i];
        QString behavior = mode == '1' ? "first" : mode == '2' ? "seq" : "par";
        if (mode == '2') behavior += " " + QString::number(m_detailConnectionOrder.mid(i + 2).toInt()) + "s";
        policy = protocols.join("->") + " " + behavior;
    }
    if (hdr.size() > 1) lines.append(hdr.mid(1).join(" · "));
    const auto translate = [](const char* key) { return QCoreApplication::translate("ChatGui", key); };
    const bool dark = palette().base().color().lightness() < 128;
    const auto accent = QColor(dark ? "#88c4ff" : "#1766bd").name();
    const auto secondary = QColor(dark ? "#abbbce" : "#596b81").name();
    const auto caption = [&](const QString& name) { return QString("<span style='color:%1'>%2</span>").arg(secondary, name); };
    const auto driver = [&](const QString& name) {
        const auto color = name.startsWith("TCP") ? QColor(dark ? "#c5a6fa" : "#7852af").name() : accent;
        return QString("<b style='color:%1'>%2</b>").arg(color, name.toHtmlEscaped());
    };
    const auto section = [&](const QString& title) {
        lines.append("<b style='font-size:14px'>" + title.toHtmlEscaped() + "</b>");
    };
    lines.append(caption(translate("Connection order")) + " · " + policy);

    if (!m_detailAddrs.isEmpty()) {
        section(translate("IP addresses"));
        for (const auto& a : m_detailAddrs) {
            const QString socket = QString("IPv%1 · [sock%2]").arg(a.family).arg(a.socket_id);
            const QString address = QString("<code>%1:%2</code>").arg(addrStr(a.addr, a.family)).arg(a.port);
            const QString info = a.family == 4 ? addressProfileText(a.nat_mapping, a.nat_inbound, a.nat_source) : QString();
            lines.append(caption(socket) + " " + driver(protoName(a.protocol)) + " " + a.ifname.toHtmlEscaped());
            lines.append(address + (info.isEmpty() ? QString() : "<br>" + caption(info.toHtmlEscaped())));
            DEBUG_TRACE(DEBUG_CATEGORY_CONNECTION, "member address: peer=%s family=%d socket=%d nat_profile=%d",
                peer.toHex().constData(), a.family, a.socket_id, a.family == 4);
        }
    }

    if (isSelf) {
        if (!m_snapSocks.isEmpty()) section(translate("Listening sockets"));
        for (const auto& s : m_snapSocks) {
            const QString proto = (s.protocol & 4) ? "REA" : protoName(s.protocol);
            auto ip = s.address.toString();
            if (ip.contains(':')) ip = "[" + ip + "]";
            lines.append(QString("  [%1/%2]  %3:%4  %5  %6").arg(s.linksUp).arg(s.linksDown)
                .arg(ip).arg(s.port).arg(proto, s.ifname.toHtmlEscaped()));
        }
    } else {
        if (!m_snapLinks.isEmpty()) {
            const QString neighbor = route.via.isEmpty() ? route.peer.name : route.via.last().name;
            section(translate("Local links to %1").arg(neighbor));
            for (const auto& lk : m_snapLinks) {
                const bool up = lk.quality.up;
                QString c = up ? "#4CAF50" : "#E53935";
                QString arrow = lk.direction == 2 ? "◀" : lk.direction == 1 ? "▶" : "";
                QString description = driver(lk.protocol);
                if (up && lk.ipHint == CHAT_NAT_LOCAL) description += " · " + caption(translate("Local network"));
                if (lk.sockName[0]) description += " · " + caption(QString::fromUtf8(lk.sockName).toHtmlEscaped());
                if (lk.hasIp) description += QString("<br><code>%1:%2  %3  %4:%5</code>")
                    .arg(addrStr(lk.localAddr, lk.localFamily)).arg(lk.localPort)
                    .arg(arrow).arg(addrStr(lk.addr, lk.family)).arg(lk.port);
                else if (!arrow.isEmpty()) description += "  " + arrow;
                lines.append(QString("<span style='color:%1;'>●</span> %2").arg(c, description));
                if (up) {
                    const auto values = lk.quality.values();
                    QString stats = QCoreApplication::translate("ChatGui", "RTT %1 · Jitter %2 · Loss %3").arg(values[0], values[1], values[2]);
                    if (best >= 0 && &lk == &m_snapLinks[best]) stats = "<b>✓ " + stats + "</b>";
                    lines.append(stats);
                }
            }
        }
        lines.prepend(m_model->routeText(*member, true));
        if (!m_detailHops.isEmpty() && member->online) {
            QStringList hops;
            for (auto it = route.via.crbegin(); it != route.via.crend(); ++it) hops.append(it->name.toHtmlEscaped());
            hops.append(route.peer.name.toHtmlEscaped());
            const QString path = hops.join(QStringLiteral(" → "));
            DEBUG_TRACE(DEBUG_CATEGORY_CONNECTION, "member detail BGP: peer=%s path=%s", peer.toHex().constData(), qPrintable(path));
            lines.append(QStringLiteral("BGP: ") + path);
        }
    }

    for (auto& line : lines) {
        const bool heading = line.startsWith("<b style='font-size:");
        line = QStringLiteral("<p style='margin: %1px 0 4px 0'>%2</p>").arg(heading ? 16 : 3).arg(line.trimmed());
    }
    if (m_network) m_network->setContent(route, metrics, lines.join(QString()));
}

void AccountList::onDetailTimerTick() {
    requestMemberDetail();
}

/* Диалог может пережить закрытие панели/БД: QObject-владение и QPointer исключают повторное удаление. */
void AccountList::editMember(const QByteArray& ed, bool properties) {
    const auto member = m_model->member(ed);
    if (!member || !m_db || !m_db->isOpen()) {
        DEBUG_WARN(DEBUG_CATEGORY_CHAT, "member edit unavailable channel=%s ed=%s database=%d",
                   qPrintable(m_channelId), ed.toHex().constData(), m_db && m_db->isOpen());
        return;
    }
    const QString channel = m_channelId, name = QString::fromUtf8(member->name);
    QPointer<AccountList> alive(this);
    QPointer<QDialog> dialog;
    if (properties) dialog = new MemberPropsDialog(m_db, channel, ed, name, member->flags, member->is_self, this);
    else dialog = new RenameDialog(m_db, channel, ed, name, this);
    const auto release = qScopeGuard([dialog] { if (dialog) delete dialog.data(); });
    connect(m_db.data(), &QObject::destroyed, dialog.data(), &QDialog::reject);
    const int result = dialog->exec();
    if (!alive || result != QDialog::Accepted || channel != m_channelId) return;
    m_model->refresh();
    emit memberRenamed();
}

void AccountList::onMemberDoubleClicked(const QModelIndex& index) {
    if (index.isValid() && !index.data(GroupedMemberModel::GroupHeaderRole).toBool())
        editMember(QByteArray::fromHex(index.data(MemberListModel::Ed25519Role).toByteArray()), true);
}

bool AccountList::canLinkMyDevice(const QByteArray& ed) const {
    const auto member = m_model->member(ed);
    static const uint8_t noGroup[32] = {};
    return member && memcmp(member->ed25519, noGroup, 32) && !member->is_self && member->online && (member->conn_up & NCONN_BGP)
        && !(member->flags & CHAT_MEMBER_FLAG_DELETED) && !memcmp(member->devgroup, noGroup, sizeof(noGroup));
}

void AccountList::confirmMyDeviceLink(const QByteArray& ed) {
    if (!canLinkMyDevice(ed) || !gui_bridge_is_uasync_ready()) {
        DEBUG_WARN(DEBUG_CATEGORY_CHAT, "device link: target unavailable channel=%s peer=%s", qPrintable(m_channelId),
            ed.toHex().constData()); return;
    }
    const QString channel = m_channelId; QPointer<AccountList> alive(this);
    const auto member = m_model->member(ed);
    QPointer<QMessageBox> dialog = new QMessageBox(QMessageBox::Information,
        QCoreApplication::translate("ChatGui", "This is my device"),
        QCoreApplication::translate("ChatGui", "Link %1 to your device subgroup. The device will receive the subgroup's shared keys.\n\n"
            "Enter the first PIN on that device, then enter its return PIN here. On the other device, open Finish pairing in your own member menu. Complete both steps within two minutes.")
            .arg(QString::fromUtf8(member->name)), QMessageBox::Cancel, this);
    const auto release = qScopeGuard([dialog] { if (dialog) delete dialog.data(); });
    dialog->setObjectName("linkMyDeviceConfirmation"); dialog->setTextFormat(Qt::PlainText);
    auto* link = dialog->addButton(QCoreApplication::translate("ChatGui", "Start linking"), QMessageBox::AcceptRole);
    dialog->setDefaultButton(QMessageBox::Cancel);
    connect(m_model, &MemberListModel::snapshotChanged, dialog, [this, channel, ed, link] {
        link->setEnabled(channel == m_channelId && canLinkMyDevice(ed) && gui_bridge_is_uasync_ready());
    });
    DEBUG_INFO(DEBUG_CATEGORY_CHAT, "device link: explanation opened channel=%s peer=%s", qPrintable(channel),
        ed.toHex().constData());
    dialog->exec();
    if (!alive || !dialog || dialog->clickedButton() != link) return;
    if (channel != m_channelId || !canLinkMyDevice(ed) || !gui_bridge_is_uasync_ready()) {
        DEBUG_WARN(DEBUG_CATEGORY_CHAT, "device link: cancelled after target changed peer=%s", ed.toHex().constData()); return;
    }
    inviteMyDevice(this, channel, ed);
}

/* Вложенный event loop меню допускает смену канала, снимка и уничтожение панели. */
void AccountList::showMemberContextMenu(MemberRowsView* view, const MemberRowId& target, const QPoint& globalPos) {
    using Kind = MemberRowId::Kind;
    if (target.kind == Kind::DeviceGroup) {
        const auto header = m_grouped->indexForId(target);
        if (header.data(GroupedMemberModel::TargetedRole).toBool()) {
            showMemberContextMenu(view, {Kind::Member, header.data(GroupedMemberModel::ActionPeerRole).toByteArray()}, globalPos);
            return;
        }
    }
    selectTarget(target, "context menu");
    if (!(m_selection == target)) return;
    if (target.kind == Kind::DeviceGroup) {
        const QString group = QString::fromLatin1(target.key.toHex()), channel = m_channelId;
        const bool own = !ownGroupNode(group).isEmpty();
        QByteArray peer; QString name;
        for (int row = 0; row < m_model->rowCount(); ++row) {
            const auto item = m_model->index(row);
            if (item.data(MemberListModel::DevgroupRole).toString() != group ||
                (item.data(Qt::UserRole + 3).toInt() & CHAT_MEMBER_FLAG_DELETED)) continue;
            const auto member = m_model->member(QByteArray::fromHex(item.data(MemberListModel::Ed25519Role).toByteArray()));
            if (member && !member->is_self) {
                peer = QByteArray(reinterpret_cast<const char*>(member->ed25519), 32);
                name = QString::fromUtf8(member->devgroup_name); break;
            }
        }
        QPointer<AccountList> alive(this); QMenu menu;
        connect(this, &QObject::destroyed, &menu, &QMenu::close);
        const auto header = m_grouped->indexForId(target);
        const auto ink = palette().color(QPalette::PlaceholderText);
        const auto devices = QCoreApplication::translate("ChatGui", "All devices") + QStringLiteral(" · ") +
                             QString::number(header.data(GroupedMemberModel::DeviceCountRole).toInt());
        addChatMenuTitle(menu, header.data().toString(), header.data(Qt::DecorationRole).value<QIcon>(), devices);
        auto* message = !own && !peer.isEmpty() ? menu.addAction(ChatStyle::icon(ChatStyle::Message, ink), QCoreApplication::translate("ChatGui", "Send message")) : nullptr;
        auto* call = menu.addAction(ChatStyle::icon(ChatStyle::Call, ink), QCoreApplication::translate("ChatGui", "Call peer"));
        auto* radio = menu.addAction(ChatStyle::icon(ChatStyle::Radio, ink), QCoreApplication::translate("ChatGui", "Call by radio"));
        call->setEnabled(header.data(GroupedMemberModel::CallAvailableRole).toBool()); radio->setEnabled(call->isEnabled());
        auto* rename = own ? menu.addAction(ChatStyle::icon(ChatStyle::Rename, ink), QCoreApplication::translate("ChatGui", "Rename")) : nullptr;
        if (rename) rename->setEnabled(gui_bridge_is_uasync_ready());
        auto* finish = own && hasPendingDevicePairing() ? menu.addAction(ChatStyle::icon(ChatStyle::Link, ink), QCoreApplication::translate("ChatGui", "Finish pairing")) : nullptr;
        auto* chosen = menu.exec(globalPos);
        if (!chosen || !alive || channel != m_channelId) return;
        if (chosen == call || chosen == radio) {
            const auto current = m_grouped->indexForId(target);
            if (current.isValid() && !current.data(GroupedMemberModel::TargetedRole).toBool()) callMember(current, chosen == radio);
            else DEBUG_WARN(DEBUG_CATEGORY_CALL, "Device group call cancelled: target changed during menu");
            return;
        }
        if (message && chosen == message) {
            const auto current = m_model->member(peer);
            if (current && !(current->flags & CHAT_MEMBER_FLAG_DELETED) &&
                QByteArray(reinterpret_cast<const char*>(current->devgroup), 32).toHex() == group.toLatin1())
                emit pmRequested(channel, peer, name, true);
            return;
        }
        if (ownGroupNode(group).isEmpty()) return;
        if (chosen == rename) renameGroup(group);
        else if (finish && chosen == finish) finishDevicePairing(this);
        return;
    }
    if (target.kind != Kind::Member) return;
    const auto& ed = target.key;
    const auto member = m_model->member(ed);
    if (!member) return;
    const QString channel = m_channelId;
    const bool self = member->is_self != 0, editable = m_db && m_db->isOpen();

    QPointer<AccountList> alive(this);
    QMenu menu;
    connect(this, &QObject::destroyed, &menu, &QMenu::close);
    const auto ink = palette().color(QPalette::PlaceholderText);
    const auto photo = m_grouped->indexForId(target).data(Qt::DecorationRole).value<QIcon>();
    const auto presence = QCoreApplication::translate("ChatGui", self ? "You" : member->online ? "Online" : "Offline");
    addChatMenuTitle(menu, QString::fromUtf8(member->name), photo, presence);
    auto* assignmentDelegate = qobject_cast<AccountDelegate*>(view->itemDelegate());
    const QString memberEd = QString::fromLatin1(ed.toHex());
    const int assignment = assignmentDelegate && assignmentDelegate->assignmentState && !(member->flags & CHAT_MEMBER_FLAG_DELETED) ?
        assignmentDelegate->assignmentState(memberEd) : -1;
    QAction* assignAction = assignment >= 0 ? menu.addAction(QCoreApplication::translate("ChatGui",
        assignment ? "Remove assignee" : "Assign to card")) : nullptr;
    if (assignAction) { assignAction->setCheckable(true); assignAction->setChecked(assignment == 1); menu.addSeparator(); }
    QAction* pmAction = menu.addAction(ChatStyle::icon(ChatStyle::Message, ink), QCoreApplication::translate("ChatGui", "Send message"));
    pmAction->setEnabled(!self);
    QAction* callAction = menu.addAction(ChatStyle::icon(ChatStyle::Call, ink), QCoreApplication::translate("ChatGui", "Call peer"));
    callAction->setEnabled(!self && member->online);
    QAction* radioCallAction = menu.addAction(ChatStyle::icon(ChatStyle::Radio, ink), QCoreApplication::translate("ChatGui", "Call by radio"));
    radioCallAction->setEnabled(!self && member->online);
    menu.addSeparator();
    const auto muteIcon = member->flags & CHAT_MEMBER_FLAG_RADIO_MUTED ? ChatStyle::Sound : ChatStyle::Mute;
    auto* mute = menu.addAction(ChatStyle::icon(muteIcon, ink), QCoreApplication::translate("ChatGui",
        member->flags & CHAT_MEMBER_FLAG_RADIO_MUTED ? "Listen to this member in radio" : "Mute this member in radio"));
    mute->setEnabled(!self && !(member->flags & CHAT_MEMBER_FLAG_DELETED));
    QAction* inviteAction = menu.addAction(ChatStyle::icon(ChatStyle::Invite, ink), QCoreApplication::translate("ChatGui", "Invite to group"));
    inviteAction->setEnabled(!self);
    QAction* connectAction = menu.addAction(ChatStyle::icon(ChatStyle::Plug, ink), QCoreApplication::translate("ChatGui", "Connect"));
    connectAction->setEnabled(!self);
    QAction* renameAction = menu.addAction(ChatStyle::icon(ChatStyle::Rename, ink), QCoreApplication::translate("ChatGui", "Rename"));
    renameAction->setEnabled(!self && editable);
    QAction* editAction = menu.addAction(ChatStyle::icon(ChatStyle::Edit, ink), QCoreApplication::translate("ChatGui", "Edit"));
    editAction->setEnabled(editable);
    QAction* filesAction = menu.addAction(ChatStyle::icon(ChatStyle::Files, ink), QCoreApplication::translate("ChatGui", "Member files"));
    QAction* blockchain = editable && channel.size() == 64 && m_db->groupType(channel) == QStringLiteral("chat") ?
        menu.addAction(ChatStyle::icon(ChatStyle::Blocks, ink), QCoreApplication::translate("BlockchainWindow", "Member blockchain")) : nullptr;
    if (blockchain) blockchain->setObjectName(QStringLiteral("memberBlockchainAction"));
    QAction* clipboardAction = channel.size() == 64 && editable && m_db->clipboardAllowed(channel) ?
        menu.addAction(ChatStyle::icon(ChatStyle::Clipboard, ink), QCoreApplication::translate("ChatGui", "Send clipboard")) : nullptr;
    if (clipboardAction) clipboardAction->setEnabled(!self && member->online && !(member->flags & CHAT_MEMBER_FLAG_DELETED));
    QAction* myDeviceAction = canLinkMyDevice(ed) ? menu.addAction(ChatStyle::icon(ChatStyle::Desktop, ink), QCoreApplication::translate("ChatGui", "This is my device")) : nullptr;
    if (myDeviceAction) myDeviceAction->setEnabled(gui_bridge_is_uasync_ready());
    QAction* finishAction = self && hasPendingDevicePairing() ?
        menu.addAction(ChatStyle::icon(ChatStyle::Link, ink), QCoreApplication::translate("ChatGui", "Finish pairing")) : nullptr;
    QAction* chosen = menu.exec(globalPos);
    if (!alive || !chosen) return;
    const auto current = m_model->member(ed);
    if (channel != m_channelId || !current) {
        DEBUG_DEBUG(DEBUG_CATEGORY_CONNECTION, "member menu cancelled after snapshot/channel change peer=%s",
                    ed.toHex().constData());
        return;
    }
    if (assignAction && chosen == assignAction) {
        if (!(current->flags & CHAT_MEMBER_FLAG_DELETED) && assignmentDelegate->assignmentState(memberEd) == assignment) {
            DEBUG_DEBUG(DEBUG_CATEGORY_KANBAN, "member menu assignment peer=%s assigned=%d", ed.toHex().constData(), assignment);
            emit assignmentRequested(memberEd);
        } else DEBUG_WARN(DEBUG_CATEGORY_KANBAN, "member menu assignment changed while open peer=%s", ed.toHex().constData());
        return;
    }
    if (chosen == blockchain) {
        if (m_db && m_db->isOpen()) emit memberBlockchainRequested(channel, ed);
        return;
    }
    if (current->is_self && chosen != editAction && chosen != filesAction && chosen != finishAction) {
        DEBUG_DEBUG(DEBUG_CATEGORY_CONNECTION, "member menu action cancelled: target became self peer=%s", ed.toHex().constData());
        return;
    }
    if (chosen == mute) {
        if ((current->flags & CHAT_MEMBER_FLAG_DELETED) || ((member->flags ^ current->flags) & CHAT_MEMBER_FLAG_RADIO_MUTED)) {
            DEBUG_WARN(DEBUG_CATEGORY_RADIO, "Radio mute skipped: member flags changed during menu"); return;
        }
        if (gui_bridge_toggle_member_radio_mute(channel.toUtf8().constData(), reinterpret_cast<const uint8_t*>(ed.constData())) < 0)
            QMessageBox::warning(this, QCoreApplication::translate("ChatGui", "Error"),
                QCoreApplication::translate("ChatGui", "Cannot change radio listening setting"));
        return;
    }
    if ((chosen == callAction || chosen == radioCallAction) && (!current->online || (current->flags & CHAT_MEMBER_FLAG_DELETED))) {
        DEBUG_DEBUG(DEBUG_CATEGORY_CONNECTION, "member menu call cancelled: peer went offline peer=%s", ed.toHex().constData());
        return;
    }
    const QString name = QString::fromUtf8(current->name);
    if (clipboardAction && chosen == clipboardAction) {
        if (!current->is_self && current->online && !(current->flags & CHAT_MEMBER_FLAG_DELETED) &&
            m_db && m_db->isOpen() && m_db->clipboardAllowed(channel)) emit clipboardRequested(channel, ed, name);
        else DEBUG_WARN(DEBUG_CATEGORY_CHAT, "member clipboard action revoked group=%s peer=%s", qPrintable(channel), ed.toHex().constData());
        return;
    }
    if (finishAction && chosen == finishAction && current->is_self) { finishDevicePairing(this); return; }
    if (myDeviceAction && chosen == myDeviceAction) { confirmMyDeviceLink(ed); return; }
    if (chosen == inviteAction) { emit inviteRequested(channel, ed, name); return; }
    if (chosen == radioCallAction) { emit radioCallRequested(channel, ed); return; }
    if (chosen == filesAction) { emit filesRequested(channel, ed); return; }
    if (chosen == pmAction) {
        bool ownGroup = false, groups = false; const uint8_t noGroup[32] = {0};
        for (int row = 0; row < m_model->rowCount(); ++row) {
            const auto item = m_model->index(row);
            if (item.data(Qt::UserRole + 2).toBool() && !item.data(MemberListModel::DevgroupRole).toString().isEmpty() &&
                !(item.data(Qt::UserRole + 3).toInt() & CHAT_MEMBER_FLAG_DELETED)) ownGroup = true;
        }
        if (ownGroup && !memcmp(current->devgroup, noGroup, 32)) {
            QMessageBox choice(QMessageBox::Question, QCoreApplication::translate("ChatGui", "Send message"),
                QCoreApplication::translate("ChatGui", "Choose which devices participate in this conversation."), QMessageBox::Cancel, this);
            auto* withGroups = choice.addButton(QCoreApplication::translate("ChatGui", "With device groups"), QMessageBox::AcceptRole);
            auto* devices = choice.addButton(QCoreApplication::translate("ChatGui", "Only these devices"), QMessageBox::AcceptRole);
            choice.exec(); if (!alive || channel != m_channelId) return;
            if (choice.clickedButton() != withGroups && choice.clickedButton() != devices) return;
            groups = choice.clickedButton() == withGroups;
            const auto latest = m_model->member(ed);
            if (!latest || latest->is_self || memcmp(latest->devgroup, current->devgroup, 32)) return;
        }
        emit pmRequested(channel, ed, name, groups); return;
    }
    if (chosen == callAction) { emit callRequested(channel, ed, name); return; }
    if (chosen == connectAction) {
        auto* request = static_cast<chat_connect_node_req*>(u_calloc(1, sizeof(chat_connect_node_req)));
        if (!request) { DEBUG_ERROR(DEBUG_CATEGORY_CONNECTION, "member connect request allocation failed"); return; }
        request->inst = gui_bridge_get_inst(); memcpy(request->ed, ed.constData(), sizeof(request->ed));
        strncpy(request->ch_id, channel.toUtf8().constData(), sizeof(request->ch_id) - 1);
        if (gui_bridge_post_uasync_owned_fn(chat_core_connect_node_trampoline, request) < 0) {
            DEBUG_WARN(DEBUG_CATEGORY_CONNECTION, "member connect request rejected channel=%s peer=%s",
                       qPrintable(channel), ed.toHex().constData());
            u_free(request);
        }
        return;
    }
    if (chosen == renameAction || chosen == editAction) editMember(ed, chosen == editAction);
}
void AccountList::onMemberList(const QString& chId, int count, const uint8_t* data, int dataLen) {
    m_model->onMemberList(chId, count, data, dataLen);
}

void AccountList::onMemberUpdated(const QString& chId, const uint8_t* data) {
    m_model->onMemberUpdated(chId, data);
}

void AccountList::onMemberRemoved(const QString& chId, const QByteArray& ed) {
    m_model->onMemberRemoved(chId, ed);
}

void AccountList::setAssignmentState(std::function<int(const QString&)> state) {
    for (auto* view : {m_listView, m_groupDevices}) {
        if (auto* delegate = qobject_cast<AccountDelegate*>(view->itemDelegate())) delegate->assignmentState = state;
    }
    refreshAssignments();
}
void AccountList::refreshAssignments() {
    m_listView->viewport()->update(); m_groupDevices->viewport()->update();
}
