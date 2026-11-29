#include <QCoreApplication>
#include "creategroupdialog.h"
#include "chat/chat_core.h"
#include <QVBoxLayout>
#include <QHBoxLayout>
#include <QFormLayout>
#include <QLabel>
#include <QComboBox>
#include <QPushButton>

CreateGroupDialog::CreateGroupDialog(QWidget* parent)
    : QDialog(parent)
    , m_nameEdit(new QLineEdit(this))
{
    setWindowTitle(QCoreApplication::translate("ChatGui", "Create group"));
    setMinimumWidth(350);
    setModal(true);

    auto* layout = new QVBoxLayout(this);

    auto* nameLabel = new QLabel(QCoreApplication::translate("ChatGui", "Group name:"), this);
    layout->addWidget(nameLabel);

    m_nameEdit->setPlaceholderText(QCoreApplication::translate("ChatGui", "Enter a name..."));
    m_nameEdit->setMaxLength(128);
    layout->addWidget(m_nameEdit);

    m_type = new QComboBox(this);
    m_type->setObjectName(QStringLiteral("newGroupType"));
    m_type->addItem(QCoreApplication::translate("ChatGui", "Chat"), QStringLiteral("chat"));
    m_type->addItem(QCoreApplication::translate("ChatGui", "Kanban board"), QStringLiteral("kanban"));
    layout->addWidget(m_type);

    const auto text = [](const char* value) { return QCoreApplication::translate("ChatGui", value); };
    auto* permissions = new QWidget(this);
    auto* form = new QFormLayout(permissions);
    form->setContentsMargins(0, 0, 0, 0);
    form->setRowWrapPolicy(QFormLayout::WrapAllRows);
    m_writers = new QComboBox(permissions);
    m_writers->setObjectName(QStringLiteral("newGroupWriters"));
    m_writers->addItem(text("Verified members only"), false);
    m_writers->addItem(text("All group members"), true);
    form->addRow(text("Who may post, react and vote"), m_writers);
    m_inviters = new QComboBox(permissions);
    m_inviters->setObjectName(QStringLiteral("newGroupInviters"));
    m_inviters->addItem(text("Owner and moderators with invitation permission"), false);
    m_inviters->addItem(text("Also verified members"), true);
    form->addRow(text("Who may invite members"), m_inviters);
    layout->addWidget(permissions);
    connect(m_type, qOverload<int>(&QComboBox::currentIndexChanged), this, [this, permissions] {
        permissions->setVisible(groupType() == QStringLiteral("chat"));
    });
    layout->addSpacing(12);

    auto* btnLayout = new QHBoxLayout();
    btnLayout->addStretch();

    auto* cancelBtn = new QPushButton(QCoreApplication::translate("ChatGui", "Cancel"), this);
    connect(cancelBtn, &QPushButton::clicked, this, &QDialog::reject);
    btnLayout->addWidget(cancelBtn);

    auto* createBtn = new QPushButton(QCoreApplication::translate("ChatGui", "Create"), this);
    createBtn->setDefault(true);
    connect(createBtn, &QPushButton::clicked, this, [this]() {
        if (m_nameEdit->text().trimmed().isEmpty()) {
            m_nameEdit->setFocus();
            return;
        }
        accept();
    });
    btnLayout->addWidget(createBtn);

    layout->addLayout(btnLayout);

    m_nameEdit->setFocus();
}

QString CreateGroupDialog::groupName() const {
    return m_nameEdit->text().trimmed();
}

QString CreateGroupDialog::groupType() const { return m_type->currentData().toString(); }

chat_initial_policy CreateGroupDialog::initialPolicy() const {
    if (groupType() != QStringLiteral("chat")) return {};
    return {uint8_t(m_writers->currentData().toBool()), uint8_t(m_inviters->currentData().toBool())};
}
