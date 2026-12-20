#include "accountdelegate.h"
#include "gui_theme.h"
#include "chat_style.h"
#include "flagpainter.h"
#include "memberlistmodel.h"
#include "debug_ui.h"
#include <QPainter>
#include <QFont>
#include <QMouseEvent>
#include <QHelpEvent>
#include <QToolTip>
#include <QPainterPath>
#include <QCoreApplication>
#include <QAbstractItemView>

extern "C" {
#include "chat/chat_member.h"
#include "routing_layer/topo_node.h"
}

static constexpr int NameOffset = GroupedMemberModel::DisclosureWidth + MemberListModel::kAvatarSize + 12;
static constexpr int MinimumNameWidth = 56; // Примерно семь символов при принятом размере шрифта 13px.
static constexpr int ActionStep = 24;

int AccountDelegate::assignment(const QModelIndex& index) const {
    if (!assignmentState || index.data(GroupedMemberModel::GroupHeaderRole).toBool() ||
        (index.data(Qt::UserRole + 3).toInt() & MEMBER_FLAG_DELETED)) return -1;
    return assignmentState(index.data(MemberListModel::Ed25519Role).toString());
}
int AccountDelegate::visibleActionCount(const QStyleOptionViewItem& option, const QModelIndex& index) const {
    const bool header = index.data(GroupedMemberModel::GroupHeaderRole).toBool();
    const bool nested = index.data(GroupedMemberModel::GroupBranchRole).toInt() != 0;
    const bool shared = nested && !index.data(GroupedMemberModel::DeviceButtonsRole).toBool();
    const bool self = index.data(Qt::UserRole + 2).toBool();
    const bool calls = header ? index.data(GroupedMemberModel::CallAvailableRole).toBool() : !self && index.data(MemberListModel::OnlineRole).toBool();
    const int flags = header ? 0 : index.data(Qt::UserRole + 3).toInt() & (MEMBER_FLAG_ADMIN | MEMBER_FLAG_MODER);
    const int badges = __builtin_popcount(unsigned(flags));
    const int badgeWidth = badges * 13 + qMax(0, badges - 1) * 2;
    const int available = option.rect.width() - NameOffset - 5 - badgeWidth - MinimumNameWidth - (assignment(index) >= 0 ? ActionStep : 0);
    const int count = calls && !shared ? 4 : self || (header && !calls) ? 1 : 2;
    return qBound(0, available / ActionStep, count);
}

QRect AccountDelegate::actionRect(const QRect& row, Action action) {
    const int slot = action == Action::RadioCall ? 4 : action == Action::Call ? 3 : action == Action::RadioMute ? 2 : 1;
    return QRect(row.right() - 3 - slot * ActionStep, row.center().y() - 14, ActionStep, 29);
}

static QRect avatarRect(const QRect& row) {
    const int size = MemberListModel::kAvatarSize;
    return QRect(row.left() + GroupedMemberModel::DisclosureWidth + 4, row.top() + (row.height() - size) / 2, size, size);
}

AccountDelegate::Action AccountDelegate::actionAt(const QPoint& position, const QStyleOptionViewItem& option,
                                                  const QModelIndex& index) const {
    const QRect& row = option.rect;
    const bool hasAssignment = assignment(index) >= 0;
    if (hasAssignment && actionRect(row, Action::Assign).contains(position)) return Action::Assign;
    if (avatarRect(row).contains(position) && index.data(MemberListModel::HasAvatarRole).toBool()) return Action::Avatar;
    const QRect controls = hasAssignment ? row.adjusted(0, 0, -ActionStep, 0) : row;
    const int actionCount = visibleActionCount(option, index);
    if (actionCount >= 1 && actionRect(controls, Action::Options).contains(position)) return Action::Options;
    if (actionCount >= 2 && actionRect(controls, Action::RadioMute).contains(position)) return Action::RadioMute;
    if (actionCount >= 3 && actionRect(controls, Action::Call).contains(position)) return Action::Call;
    if (actionCount >= 4 && actionRect(controls, Action::RadioCall).contains(position)) return Action::RadioCall;
    return Action::None;
}

AccountDelegate::AccountDelegate(QObject *parent)
    : QStyledItemDelegate(parent) {
    GUI_DEBUG("AccountDelegate: row height=%dpx avatar=%dpx gap=%dpx", MemberListModel::kRowHeight,
        MemberListModel::kAvatarSize, MemberListModel::kRowHeight - MemberListModel::kAvatarSize);
    GUI_DEBUG("AccountDelegate: adaptive actions name_reserve=%dpx order=radio-call/call/speaker/menu", MinimumNameWidth);
    if (const auto* view = qobject_cast<QWidget*>(parent))
        GUI_DEBUG("AccountDelegate: tree text=%s background=%s alpha=96 width=1px",
            qPrintable(view->palette().color(QPalette::Text).name()), qPrintable(view->palette().color(QPalette::AlternateBase).name()));
}

void AccountDelegate::paint(QPainter *painter, const QStyleOptionViewItem &option,
                             const QModelIndex &index) const {
    painter->save();

    if (option.state & QStyle::State_Selected)
        painter->fillRect(option.rect, option.palette.midlight());
    else if (option.state & QStyle::State_MouseOver)
        painter->fillRect(option.rect, option.palette.light());
    else
        painter->fillRect(option.rect, option.palette.window());

    const bool header = index.data(GroupedMemberModel::GroupHeaderRole).toBool();
    const bool expanded = index.data(GroupedMemberModel::GroupExpandedRole).toBool();
    const int branch = index.data(GroupedMemberModel::GroupBranchRole).toInt();
    const qreal branchX = option.rect.left() + 12.5, branchY = option.rect.center().y() + 0.5;
    QColor branchColor = option.palette.color(QPalette::Text);
    branchColor.setAlpha(96);
    painter->setRenderHint(QPainter::Antialiasing); painter->setPen(QPen(branchColor, 1));
    if (header && expanded) painter->drawLine(QPointF(branchX, branchY + 7), QPointF(branchX, option.rect.bottom() + 1));
    if (branch) {
        painter->drawLine(QPointF(branchX, option.rect.top()), QPointF(branchX, branch == 2 ? branchY : option.rect.bottom() + 1));
        painter->drawLine(QPointF(branchX, branchY), QPointF(avatarRect(option.rect).left() - 4, branchY));
    }
    if (header) {
        const QRectF box(option.rect.left() + 5, option.rect.center().y() - 7, 14, 14);
        painter->setRenderHint(QPainter::Antialiasing); painter->setBrush(Qt::NoBrush);
        painter->setPen(QPen(option.palette.color(QPalette::Text), 1.3)); painter->drawRoundedRect(box, 2, 2);
        painter->drawLine(QPointF(box.left() + 3, box.center().y()), QPointF(box.right() - 3, box.center().y()));
        if (!expanded)
            painter->drawLine(QPointF(box.center().x(), box.top() + 3), QPointF(box.center().x(), box.bottom() - 3));
    }
    if (index.data(GroupedMemberModel::DeletedGroupRole).toBool()) {
        QFont font = painter->font(); font.setBold(true); painter->setFont(font);
        painter->setPen(option.palette.color(QPalette::Text));
        painter->drawText(option.rect.adjusted(GroupedMemberModel::DisclosureWidth + 4, 0, -4, 0),
            Qt::AlignLeft | Qt::AlignVCenter, index.data(Qt::DisplayRole).toString());
        painter->restore(); return;
    }
    const int margin = 4;

    QIcon icon = qvariant_cast<QIcon>(index.data(Qt::DecorationRole));
    const int type = index.data(MemberListModel::DeviceTypeRole).toInt();
    const bool knownDevice = type == CLIENT_TYPE_MOBILE || type == CLIENT_TYPE_DESKTOP;
    const bool deviceAsAvatar = branch && knownDevice && !index.data(MemberListModel::HasAvatarRole).toBool();
    if (deviceAsAvatar) {
        const auto color = index.data(MemberListModel::OnlineRole).toBool() ? ChatStyle::live(option.palette) : guiSecondaryText(option.palette);
        ChatStyle::drawIcon(*painter, avatarRect(option.rect).adjusted(9, 9, -9, -9),
                            type == CLIENT_TYPE_MOBILE ? ChatStyle::Mobile : ChatStyle::Desktop, color);
    } else if (!icon.isNull()) icon.paint(painter, avatarRect(option.rect));
    if (header) {
        const QRect avatar = avatarRect(option.rect); const QColor color(index.data(MemberListModel::OnlineRole).toBool() ? "#4CAF50" : "#9E9E9E");
        ChatStyle::drawPresence(*painter, avatar, color, option.palette.window().color());
    }

    const int assigned = assignment(index);
    const QRect controls = assigned >= 0 ? option.rect.adjusted(0, 0, -ActionStep, 0) : option.rect;
    const int x = option.rect.left() + NameOffset, actions = visibleActionCount(option, index);
    const bool online = index.data(MemberListModel::OnlineRole).toBool();
    const int w = qMax(0, option.rect.right() - x - margin - actions * ActionStep - (assigned >= 0 ? ActionStep : 0));
    const int yMid = option.rect.top() + option.rect.height() / 2;

    uint8_t flags = (uint8_t)(index.data(Qt::UserRole + 3).toInt() & 0xFF);

    QFont nameFont = painter->font();
    nameFont.setWeight(branch ? QFont::Normal : QFont::DemiBold);
    nameFont.setPixelSize(13);
    if (!header && (flags & MEMBER_FLAG_DELETED)) nameFont.setStrikeOut(true);
    painter->setFont(nameFont);

    QColor textColor = option.palette.color(QPalette::Text);
    if (option.state & QStyle::State_Selected) textColor = option.palette.link().color();
    if (!online && !(option.state & QStyle::State_Selected)) textColor = guiSecondaryText(option.palette);
    painter->setPen(textColor);

    painter->save();
    painter->setClipRect(QRect(x, option.rect.top(), w, option.rect.height()), Qt::IntersectClip);
    const uint8_t visualFlags = header ? 0 : flags & (MEMBER_FLAG_ADMIN | MEMBER_FLAG_MODER);
    int flagX = x;
    if (visualFlags) {
        FlagPainter::draw(painter, flags, flagX, option.rect.top() + (option.rect.height() - nameFont.pixelSize()) / 2, nameFont.pixelSize());
        int n = __builtin_popcount(visualFlags);
        flagX += nameFont.pixelSize() * n + (n - 1) * 2;
    }
    if (!header && !index.data(MemberListModel::ProtocolWarningRole).toString().isEmpty()) {
        painter->save();
        const int y = option.rect.top() + 3;
        QPolygon triangle; triangle << QPoint(flagX + 7, y) << QPoint(flagX, y + 13) << QPoint(flagX + 14, y + 13);
        painter->setPen(QColor("#8A6500")); painter->setBrush(QColor("#FFC107")); painter->drawPolygon(triangle);
        painter->setPen(Qt::black); painter->drawText(QRect(flagX, y + 2, 14, 12), Qt::AlignCenter, "!");
        painter->restore(); flagX += 18;
    }
    QString name = index.data(Qt::DisplayRole).toString();
    const int nameWidth = qMax(0, w - (flagX - x));
    if (painter->fontMetrics().horizontalAdvance(name) > nameWidth) {
        nameFont.setPixelSize(12); painter->setFont(nameFont);
    }
    painter->drawText(QRect(flagX, option.rect.top() + 2, nameWidth, yMid - option.rect.top() - 2),
                      Qt::AlignLeft | Qt::AlignBottom, painter->fontMetrics().elidedText(name, Qt::ElideRight, nameWidth));

    QFont subFont = painter->font();
    subFont.setBold(false);
    subFont.setPixelSize(11);
    painter->setFont(subFont);
    painter->setPen(guiSecondaryText(option.palette));

    QString sub = index.data(Qt::UserRole + 1).toString();
    const QVariant route = index.data(MemberListModel::RouteRole);
    if (header) {
        if (index.data(GroupedMemberModel::TargetedRole).toBool()) {
            sub = QStringLiteral("→ ") + sub.section(QStringLiteral(" · "), 0, 0);
            painter->setPen(option.palette.link().color());
        } else sub = QCoreApplication::translate("ChatGui", "%n device(s)", nullptr, index.data(GroupedMemberModel::DeviceCountRole).toInt());
    } else if (index.data(Qt::UserRole + 2).toBool()) sub = QCoreApplication::translate("ChatGui", "You");
    else if (route.isValid()) {
        const QVariant latency = index.data(MemberListModel::LatencyRole);
        sub = latency.isValid() ? QCoreApplication::translate("ChatGui", "%1 ms").arg(latency.toInt()/10.0, 0, 'f', latency.toInt()%10 ? 1 : 0) : QString();
    }
    // С фотографией тип устройства переходит в строку состояния и остаётся виден в раскрытой группе.
    if (!header && knownDevice && !deviceAsAvatar) {
        ChatStyle::drawIcon(*painter, QRectF(flagX, yMid + 2, 14, 14),
                            type == CLIENT_TYPE_MOBILE ? ChatStyle::Mobile : ChatStyle::Desktop, textColor);
        flagX += 17;
    }
    if (!header && route.isValid()) {
        painter->save(); painter->setRenderHint(QPainter::Antialiasing);
        const int hops = route.toInt(), cy = yMid + 9;
        const QColor routeColor = hops == -2 ? ChatStyle::live(option.palette)
            : hops == -1 ? option.palette.linkVisited().color() : option.palette.link().color();
        painter->setPen(QPen(routeColor, 1.4)); painter->setBrush(Qt::NoBrush);
        const int span = hops > 99 ? 36 : 29;
        const QPoint left(flagX + 3, cy), right(flagX + span, cy);
        painter->drawEllipse(left, 2, 2); painter->drawEllipse(right, 2, 2);
        if (hops == -2) painter->drawLine(left + QPoint(2, 0), right - QPoint(2, 0));
        else if (hops == -1) {
            const QPoint via(flagX + 16, cy - 4);
            painter->drawLine(left + QPoint(2, 0), via - QPoint(2, 0));
            painter->drawEllipse(via, 2, 2); painter->drawLine(via + QPoint(2, 0), right - QPoint(2, 0));
        } else {
            const QRect badge(flagX + 8, cy - 6, span - 13, 13);
            painter->drawLine(left + QPoint(2, 0), QPoint(badge.left(), cy));
            painter->drawLine(QPoint(badge.right(), cy), right - QPoint(2, 0));
            painter->drawRoundedRect(badge, 3, 3); painter->drawText(badge, Qt::AlignCenter, QString::number(hops));
        }
        painter->restore(); flagX += span + 7;
    }
    const int textWidth = qMax(0, w - (flagX - x));
    if (!sub.isEmpty()) painter->drawText(QRect(flagX, yMid + 2, textWidth, option.rect.bottom() - yMid - 2),
        Qt::AlignLeft | Qt::AlignTop, painter->fontMetrics().elidedText(sub, Qt::ElideRight, textWidth));

    painter->restore();
    if (assigned >= 0) {
        const QRect button = actionRect(option.rect, Action::Assign);
        const QColor color = assigned ? QColor("#4CAF50") : option.palette.color(QPalette::Text);
        painter->setPen(QPen(color, 1.8)); painter->setBrush(Qt::NoBrush);
        painter->drawRoundedRect(button.adjusted(5, 5, -5, -5), 3, 3);
        if (assigned) {
            QPainterPath check; check.moveTo(button.left() + 8, button.center().y());
            check.lineTo(button.left() + 12, button.center().y() + 4); check.lineTo(button.right() - 6, button.top() + 8);
            painter->drawPath(check);
        } else {
            painter->drawLine(button.center() + QPoint(-4, 0), button.center() + QPoint(4, 0));
            painter->drawLine(button.center() + QPoint(0, -4), button.center() + QPoint(0, 4));
        }
    }
    const auto ink = guiSecondaryText(option.palette);
    const auto draw = [&](Action action, ChatStyle::Icon icon, const QColor& color) {
        const QPoint center = actionRect(controls, action).center();
        ChatStyle::drawIcon(*painter, QRectF(center.x() - 9, center.y() - 9, 18, 18), icon, color);
    };
    if (actions >= 1) draw(Action::Options, ChatStyle::More, ink);
    if (actions >= 2) {
        const bool muted = flags & CHAT_MEMBER_FLAG_RADIO_MUTED;
        const bool speaking = index.data(MemberListModel::RadioSpeakingRole).toBool();
        const auto speaker = speaking ? ChatStyle::VolumeOff : ChatStyle::MutedSilent;
        draw(Action::RadioMute, muted ? speaker : ChatStyle::Sound, muted ? QColor("#EF5350") : speaking ? QColor("#4CAF50") : ink);
    }
    if (actions >= 3) {
        const bool known = flags & CHAT_MEMBER_FLAG_PHONE_KNOWN, busy = flags & CHAT_MEMBER_FLAG_PHONE_BUSY;
        draw(Action::Call, ChatStyle::Call, known && busy ? QColor("#E53935") : ink);
        if (known && !busy) {
            const QPoint center = actionRect(controls, Action::Call).center();
            painter->setPen(Qt::NoPen); painter->setBrush(QColor("#4CAF50")); painter->drawEllipse(center + QPoint(5, -5), 2, 2);
        }
    }
    if (actions >= 4) draw(Action::RadioCall, ChatStyle::Radio, flags & CHAT_MEMBER_FLAG_RADIO ? ChatStyle::live(option.palette) : ink);
    painter->restore();
}

bool AccountDelegate::editorEvent(QEvent* event, QAbstractItemModel* model, const QStyleOptionViewItem& option,
                                  const QModelIndex& index) {
    Q_UNUSED(model);
    if (event->type() == QEvent::MouseMove) {
        const auto* mouse = static_cast<QMouseEvent*>(event);
        if (m_pressedIndex.isValid() && (!(mouse->buttons() & Qt::LeftButton) ||
            (mouse->pos() - m_pressedPosition).manhattanLength() >= ClickDistance)) {
            GUI_DEBUG("AccountDelegate: action cancelled row=%d action=%d distance=%d left_down=%d", m_pressedIndex.row(),
                int(m_pressedAction), (mouse->pos() - m_pressedPosition).manhattanLength(), bool(mouse->buttons() & Qt::LeftButton));
            m_pressedIndex = QPersistentModelIndex(); m_pressedAction = Action::None;
        }
        return false;
    }
    if (event->type() != QEvent::MouseButtonPress && event->type() != QEvent::MouseButtonRelease &&
        event->type() != QEvent::MouseButtonDblClick) return false;
    auto* mouse = static_cast<QMouseEvent*>(event);
    if (mouse->button() != Qt::LeftButton) return false;
    const bool header = index.data(GroupedMemberModel::GroupHeaderRole).toBool();
    const bool self = index.data(Qt::UserRole + 2).toBool(), online = index.data(MemberListModel::OnlineRole).toBool();
    Action action = actionAt(mouse->pos(), option, index);
    if (index.data(GroupedMemberModel::DeletedGroupRole).toBool()) action = Action::ToggleGroup;
    if (header && action == Action::None && mouse->pos().x() < option.rect.left() + GroupedMemberModel::DisclosureWidth)
        action = Action::ToggleGroup;
    const bool isCall = action == Action::Call || action == Action::RadioCall;
    const bool enabled = action == Action::Options || action == Action::Assign || action == Action::Avatar || action == Action::ToggleGroup ||
        (isCall ? (header ? index.data(GroupedMemberModel::CallAvailableRole).toBool() : !self && online) : !self && (!header || online));
    if (event->type() == QEvent::MouseButtonPress) {
        GUI_DEBUG("AccountDelegate: press row=%d width=%d action=%d", index.row(), option.rect.width(), int(action));
        m_pressedIndex = action != Action::None && enabled ? index : QModelIndex();
        m_pressedPeer = index.data(GroupedMemberModel::ActionPeerRole).toByteArray();
        m_pressedSpecific = index.data(GroupedMemberModel::TargetedRole).toBool();
        m_pressedAction = action; m_pressedPosition = mouse->pos();
        return action != Action::None;
    }
    if (event->type() == QEvent::MouseButtonDblClick) return action != Action::None;
    const bool handled = action != Action::None || m_pressedIndex.isValid();
    const bool activate = enabled && action != Action::None && action == m_pressedAction && m_pressedIndex == index &&
        m_pressedPeer == index.data(GroupedMemberModel::ActionPeerRole).toByteArray() &&
        m_pressedSpecific == index.data(GroupedMemberModel::TargetedRole).toBool() &&
        (mouse->pos() - m_pressedPosition).manhattanLength() < ClickDistance;
    m_pressedIndex = QPersistentModelIndex(); m_pressedAction = Action::None;
    if (activate) {
        GUI_DEBUG("AccountDelegate: action activated row=%d group=%d action=%d peer=%s online=%d flags=%02x",
            index.row(), header, int(action), m_pressedPeer.toHex().constData(), online, index.data(Qt::UserRole + 3).toInt());
        if (action == Action::Assign) emit assignmentRequested(index.data(MemberListModel::Ed25519Role).toString());
        else if (action == Action::Options) {
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
            emit menuRequested(index, mouse->globalPosition().toPoint());
#else
            emit menuRequested(index, mouse->globalPos());
#endif
        }
        else if (action == Action::Avatar) emit avatarRequested(index);
        else if (action == Action::RadioMute) emit radioMuteRequested(index);
        else if (action == Action::RadioCall) emit radioCallRequested(index);
        else if (action == Action::Call) emit callRequested(index);
        else if (action == Action::ToggleGroup) emit groupToggleRequested(index);
    }
    return handled;
}

bool AccountDelegate::helpEvent(QHelpEvent* event, QAbstractItemView* view, const QStyleOptionViewItem& option,
                                const QModelIndex& index) {
    if (index.data(GroupedMemberModel::DeletedGroupRole).toBool() && event) {
        QToolTip::showText(event->globalPos(), QCoreApplication::translate("ChatGui",
            index.data(GroupedMemberModel::GroupExpandedRole).toBool() ? "Collapse deleted accounts" : "Expand deleted accounts"), view);
        return true;
    }
    if (index.data(GroupedMemberModel::GroupHeaderRole).toBool() && event &&
        event->pos().x() < option.rect.left() + GroupedMemberModel::DisclosureWidth) {
        QToolTip::showText(event->globalPos(), QCoreApplication::translate("ChatGui",
            index.data(GroupedMemberModel::GroupExpandedRole).toBool() ? "Collapse devices" : "Expand devices"), view); return true;
    }
    const bool self = index.data(Qt::UserRole + 2).toBool();
    const bool header = index.data(GroupedMemberModel::GroupHeaderRole).toBool(), online = index.data(MemberListModel::OnlineRole).toBool();
    const Action action = event ? actionAt(event->pos(), option, index) : Action::None;
    if (action == Action::Options) {
        QToolTip::showText(event->globalPos(), QCoreApplication::translate("ChatGui", "Options"), view);
        return true;
    }
    const QString warning = index.data(MemberListModel::ProtocolWarningRole).toString();
    if (!header && !warning.isEmpty() && action == Action::None && event) {
        QToolTip::showText(event->globalPos(), warning, view); return true;
    }
    if (action == Action::Assign) {
        QToolTip::showText(event->globalPos(), QCoreApplication::translate("ChatGui",
            assignment(index) ? "Remove assignee" : "Assign to card"), view); return true;
    }
    if (action == Action::RadioMute) {
        const bool muted = index.data(Qt::UserRole + 3).toInt() & CHAT_MEMBER_FLAG_RADIO_MUTED;
        const bool speaking = index.data(MemberListModel::RadioSpeakingRole).toBool();
        QString text = QCoreApplication::translate("ChatGui", speaking ? "Radio: speaking" : "Radio: silent");
        if (muted) text += " · " + QCoreApplication::translate("ChatGui", "Radio: muted");
        if (!self && (!header || online)) text += '\n' + QCoreApplication::translate("ChatGui",
            muted ? "Listen to this member in radio" : "Mute this member in radio");
        QToolTip::showText(event->globalPos(), text, view);
        return true;
    }
    if (event && (header ? index.data(GroupedMemberModel::CallAvailableRole).toBool() : !self)) {
        if (action == Action::RadioCall || action == Action::Call) {
            QString text = QCoreApplication::translate("ChatGui", action == Action::RadioCall ? "Call by radio" : "Call peer");
            if (action == Action::RadioCall && (index.data(Qt::UserRole + 3).toInt() & CHAT_MEMBER_FLAG_RADIO))
                text += QCoreApplication::translate("ChatGui", " · Radio enabled");
            if (action == Action::Call && index.data(MemberListModel::OnlineRole).toBool()) {
                const int flags = index.data(Qt::UserRole + 3).toInt();
                text += " · " + QCoreApplication::translate("ChatGui", !(flags & CHAT_MEMBER_FLAG_PHONE_KNOWN) ? "Phone status unknown" :
                    (flags & CHAT_MEMBER_FLAG_PHONE_BUSY) ? "Busy on a call" : "Phone is free");
            }
            if (!index.data(MemberListModel::OnlineRole).toBool()) text += " · " + QCoreApplication::translate("ChatGui", "offline");
            if (header) text += QStringLiteral(" · ") + (index.data(GroupedMemberModel::TargetedRole).toBool()
                ? index.data(Qt::UserRole + 1).toString() : QCoreApplication::translate("ChatGui", "All devices"));
            QToolTip::showText(event->globalPos(), text, view);
            return true;
        }
    }
    return QStyledItemDelegate::helpEvent(event, view, option, index);
}

QSize AccountDelegate::sizeHint(const QStyleOptionViewItem &option,
                                 const QModelIndex &index) const {
    (void)option; (void)index;
    return QSize(160, MemberListModel::kRowHeight);
}
