/* Одно меню CHAT-группы в навигации и над историей. Создавать на стеке для одного exec().
 * Владелец проверяет актуальность канала после exec() и только затем запускает выбранное действие. */
#pragma once

#include <QCoreApplication>
#include <QMenu>
#include <QLabel>
#include <QWidgetAction>
#include "chat_style.h"

// Имена и подпись остаются видимыми в стилях Qt, рисующих addSection() как простую линию.
inline void addChatMenuTitle(QMenu& menu, const QString& title, const QIcon& photo = {}, const QString& detail = {}) {
    auto* panel = new QWidget;
    auto* row = new QHBoxLayout(panel); row->setContentsMargins(10, 7, 10, 7); row->setSpacing(10);
    if (!photo.isNull()) {
        auto* avatar = new QLabel(panel); avatar->setPixmap(photo.pixmap(34, 34)); row->addWidget(avatar);
    }
    auto* labels = new QVBoxLayout; labels->setSpacing(2);
    auto* name = new QLabel(panel); name->setTextFormat(Qt::PlainText);
    QFont font = name->font(); font.setWeight(QFont::DemiBold); name->setFont(font);
    name->setText(name->fontMetrics().elidedText(title, Qt::ElideRight, 238)); name->setToolTip(title);
    labels->addWidget(name);
    if (!detail.isEmpty()) {
        auto* status = new QLabel(panel); status->setTextFormat(Qt::PlainText); status->setText(detail);
        status->setStyleSheet("font-size: 12px; color: palette(placeholder-text);"); labels->addWidget(status);
    }
    row->addLayout(labels, 1); panel->setMinimumWidth(222);
    auto* header = new QWidgetAction(&menu); header->setDefaultWidget(panel); header->setEnabled(false);
    menu.addAction(header); panel->setEnabled(true); menu.addSeparator();
}

class GroupMenu final : public QMenu {
public:
    // title — отображаемое имя (пользовательский текст), без разбора разметки и мнемоник.
    explicit GroupMenu(const QString& title, const QIcon& photo = {}, const QString& detail = {}) {
        setObjectName("groupMenu");
        auto text = [](const char* s) { return QCoreApplication::translate("ChatGui", s); };
        const auto color = palette().color(QPalette::PlaceholderText);
        addChatMenuTitle(*this, title, photo, detail);
        share = addAction(ChatStyle::icon(ChatStyle::Invite, color), text("Invite"));
        files = addAction(ChatStyle::icon(ChatStyle::Folder, color), text("Group files"));
        addSeparator();
        settings = addAction(ChatStyle::icon(ChatStyle::Settings, color), text("Group Settings"));
        blockchain = addAction(ChatStyle::icon(ChatStyle::Blocks, color), QCoreApplication::translate("BlockchainWindow", "Group blockchain"));
        blockchain->setObjectName("groupBlockchainAction");
        addSeparator();
        leave = addAction(ChatStyle::icon(ChatStyle::Leave, palette().brightText().color()), text("Leave group"));
    }
    QAction *share, *files, *settings, *blockchain, *leave; // Принадлежат меню, сравниваются с результатом exec().
};
