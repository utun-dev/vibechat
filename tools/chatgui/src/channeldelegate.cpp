#include "chat_style.h"
#include "channeldelegate.h"
#include "gui_theme.h"
#include "debug_ui.h"
#include <QPainter>
#include <QDateTime>
#include <QApplication>
#include <QMouseEvent>

// Правый индикатор рации, как в строке участника; узкая строка сохраняет место аватару.
QRect ChannelDelegate::radioRect(const QStyleOptionViewItem& option, const QModelIndex& index) {
    if (option.rect.width() < 90 || index.data(ChannelIsSectionRole).toBool() ||
        index.data(ChannelChannelIdRole).toString().startsWith(QStringLiteral("dm:")) ||
        !index.data(ChannelRadioActiveRole).toBool()) return {};
    return QRect(option.rect.right() - 29, option.rect.center().y() - 12, 24, 24);
}

ChannelDelegate::ChannelDelegate(QObject *parent)
    : QStyledItemDelegate(parent) {
    DEBUG_DEBUG(DEBUG_CATEGORY_CHAT, "ChannelDelegate created: row=61 avatar=41 bounded single-line preview");
}

void ChannelDelegate::paint(QPainter *painter, const QStyleOptionViewItem &option,
                            const QModelIndex &index) const {
    painter->save();
    painter->setClipRect(option.rect, Qt::IntersectClip);

    /* ── заголовок секции (например, «Личные») ── */
    if (index.data(ChannelIsSectionRole).toBool()) {
        painter->fillRect(option.rect, option.palette.window());
        painter->setPen(guiSecondaryText(option.palette));
        QFont f = option.font;
        f.setWeight(QFont::DemiBold); f.setPixelSize(11); f.setLetterSpacing(QFont::AbsoluteSpacing, 0.6);
        painter->setFont(f);
        QRect tr = option.rect.adjusted(21, 0, -8, 0);
        painter->drawText(tr, Qt::AlignLeft | Qt::AlignVCenter,
                          index.data(ChannelNameRole).toString().toUpper());
        painter->restore();
        return;
    }

    const int inset = option.rect.width() >= 230 ? 20 : 10;
    const int margin = option.rect.width() >= 230 ? 12 : 7;
    const int iconSize = 41;

    bool isDm = index.data(ChannelChannelIdRole).toString().startsWith(QStringLiteral("dm:"));
    bool dmOnline = index.data(ChannelDmOnlineRole).toBool();
    int peersOnline = index.data(ChannelPeersOnlineRole).toInt();
    int autoActive  = index.data(ChannelAutoConnectActiveRole).toInt();

    painter->setRenderHint(QPainter::Antialiasing);
    painter->fillRect(option.rect, option.palette.window());
    if (option.state & (QStyle::State_Selected | QStyle::State_MouseOver)) {
        painter->setPen(Qt::NoPen);
        painter->setBrush(option.state & QStyle::State_Selected ? option.palette.midlight() : option.palette.button());
        painter->drawRoundedRect(option.rect.adjusted(9, 0, -9, 0), 12, 12);
    }

    const QRect iconRect(option.rect.left() + inset, option.rect.center().y() - iconSize / 2, iconSize, iconSize);
    const auto icon = qvariant_cast<QIcon>(index.data(ChannelIconRole));
    if (!icon.isNull()) icon.paint(painter, iconRect);
    // Цвет и число подключённых узлов остаются у аватара, не занимая место у названия.
    if (!isDm && peersOnline > 0) {
        const QRect badge(iconRect.right() - 13, iconRect.bottom() - 13, 16, 16);
        painter->setPen(QPen(option.palette.window(), 2)); painter->setBrush(QColor("#226d57")); painter->drawEllipse(badge);
        QFont f = option.font; f.setPixelSize(10); f.setBold(true); painter->setFont(f);
        painter->setPen(Qt::white);
        painter->drawText(badge, Qt::AlignCenter, peersOnline > 9 ? QStringLiteral("9+") : QString::number(peersOnline));
    } else if (isDm ? dmOnline : autoActive) {
        ChatStyle::drawPresence(*painter, iconRect, isDm ? ChatStyle::live(option.palette) : QColor("#FFC107"), option.palette.window().color());
    }

    QRect textRect = option.rect.adjusted(inset + iconSize + margin, 10, -inset, -8);
    const QRect radio = radioRect(option, index);
    if (!radio.isEmpty()) {
        ChatStyle::drawIcon(*painter, radio.adjusted(2, 2, -2, -2), ChatStyle::Radio,
                            index.data(ChannelRadioTransmittingRole).toBool() ? ChatStyle::live(option.palette) : guiSecondaryText(option.palette));
        textRect.setRight(qMax(textRect.left() - 1, radio.left() - margin));
    }
    const QRect clipboard = clipboardRect(option, index);
    if (!clipboard.isEmpty()) {
        textRect.setRight(qMax(textRect.left() - 1, clipboard.left() - margin));
        const bool label = clipboard.width() >= 40;
        const QRect image(clipboard.center().x() - 12, label ? clipboard.top() : clipboard.center().y() - 12, 24, 24);
        qvariant_cast<QIcon>(index.data(ChannelClipboardIconRole)).paint(painter, image);
        if (label) {
            QFont font = option.font; font.setPixelSize(10); painter->setFont(font);
            painter->setPen(guiSecondaryText(option.palette));
            painter->drawText(QRect(clipboard.left(), image.bottom() + 2, clipboard.width(), clipboard.height() - 26),
                Qt::AlignHCenter | Qt::AlignTop | Qt::TextSingleLine,
                QFontMetrics(font).elidedText(index.data(ChannelClipboardSenderRole).toString(), Qt::ElideRight, clipboard.width()));
        }
    }

    QString name = index.data(ChannelNameRole).toString();
    QFont nameFont = option.font;
    nameFont.setWeight(QFont::DemiBold); nameFont.setPixelSize(14);
    painter->setFont(nameFont);

    QColor textColor = option.palette.text().color();
    painter->setPen(textColor);

    QRect nameRect = textRect;
    nameRect.setHeight(QFontMetrics(nameFont).height());
    int unread = index.data(ChannelUnreadCountRole).toInt();
    QString unreadText = unread > 99 ? QStringLiteral("99+") : QString::number(unread);
    QFont unreadFont = option.font; unreadFont.setBold(true); unreadFont.setPixelSize(11);
    int unreadWidth = qMax(18, QFontMetrics(unreadFont).horizontalAdvance(unreadText) + 8);
    const qint64 last = index.data(ChannelLastMsgAtRole).toLongLong();
    const bool showTime = last > 0 && textRect.width() >= 132;
    if (showTime) {
        const QDateTime dt = QDateTime::fromMSecsSinceEpoch(last);
        const auto time = dt.toString(dt.date() == QDate::currentDate() ? "HH:mm" : "dd.MM");
        QFont small = option.font; small.setPixelSize(11);
        painter->setFont(small); painter->setPen(guiSecondaryText(option.palette));
        painter->drawText(nameRect, Qt::AlignRight | Qt::AlignVCenter, time);
        nameRect.adjust(0, 0, -QFontMetrics(small).horizontalAdvance(time) - 6, 0);
        painter->setFont(nameFont); painter->setPen(textColor);
    } else if (unread > 0) nameRect.setWidth(qMax(0, nameRect.width() - unreadWidth - 6));
    painter->drawText(nameRect, Qt::AlignLeft | Qt::AlignTop | Qt::TextSingleLine,
                      painter->fontMetrics().elidedText(name, Qt::ElideRight, nameRect.width()));

    QString lastMsg = index.data(ChannelLastMessageRole).toString();
    if (isDm && lastMsg.isEmpty()) lastMsg = QCoreApplication::translate("ChatGui", dmOnline ? "Online" : "Offline");
    if (!lastMsg.isEmpty() && textRect.width() > 0) {
        QFont msgFont = option.font;
        msgFont.setPixelSize(13);
        const QColor msgColor = guiSecondaryText(option.palette);
        QRect msgRect(textRect.left(), nameRect.bottom() + 4,
                      textRect.width() - (showTime && unread ? unreadWidth + 6 : 0),
                      qMax(0, option.rect.bottom() - nameRect.bottom() - 3));
        QFontMetrics msgFm(msgFont);

        painter->setFont(msgFont);
        painter->setPen(msgColor);
        painter->drawText(msgRect, Qt::AlignLeft | Qt::AlignTop | Qt::TextSingleLine,
                          msgFm.elidedText(lastMsg, Qt::ElideRight, qMax(0, msgRect.width())));
    }

    /* ── unread count badge (right of channel name) ── */
    if (unread > 0) {
        int badgeH = 18;
        QRect badgeRect(textRect.right() - unreadWidth, showTime ? nameRect.bottom() + 3 : nameRect.top(), unreadWidth, badgeH);
        painter->setRenderHint(QPainter::Antialiasing);
        painter->setBrush(option.palette.highlight());
        painter->setPen(Qt::NoPen);
        painter->drawRoundedRect(badgeRect, badgeH / 2, badgeH / 2);
        painter->setFont(unreadFont);
        painter->setPen(option.palette.highlightedText().color());
        painter->drawText(badgeRect, Qt::AlignCenter, unreadText);
    }

    painter->restore();
}

QRect ChannelDelegate::clipboardRect(const QStyleOptionViewItem& option, const QModelIndex& index) {
    if (index.data(ChannelIsSectionRole).toBool() || qvariant_cast<QIcon>(index.data(ChannelClipboardIconRole)).isNull()) return {};
    QFont font = option.font; font.setPixelSize(10);
    const int width = option.rect.width() >= 240 ? qBound(40, QFontMetrics(font).horizontalAdvance(index.data(ChannelClipboardSenderRole).toString()) + 8, 96) : 28;
    const int radioWidth = radioRect(option, index).isEmpty() ? 0 : 30;
    return QRect(option.rect.right() - width - 5 - radioWidth, option.rect.top() + 6, width, option.rect.height() - 12);
}

bool ChannelDelegate::editorEvent(QEvent* event, QAbstractItemModel* model, const QStyleOptionViewItem& option, const QModelIndex& index) {
    if (event->type() == QEvent::MouseButtonPress || event->type() == QEvent::MouseButtonRelease) {
        auto* mouse = static_cast<QMouseEvent*>(event);
        if (mouse->button() == Qt::LeftButton && clipboardRect(option, index).contains(mouse->pos())) {
            if (event->type() == QEvent::MouseButtonRelease) emit clipboardClicked(index.data(ChannelChannelIdRole).toString());
            return true;
        }
    }
    return QStyledItemDelegate::editorEvent(event, model, option, index);
}

QSize ChannelDelegate::sizeHint(const QStyleOptionViewItem &option,
                                const QModelIndex &index) const {
    Q_UNUSED(option);
    return QSize(200, index.data(ChannelIsSectionRole).toBool() ? 29 : 61);
}
