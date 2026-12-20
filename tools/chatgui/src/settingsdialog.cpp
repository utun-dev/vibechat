#include <QCoreApplication>
// settingsdialog.cpp — Settings dialog with category list
#include "settingsdialog.h"
#include <QButtonGroup>
#include "gui_theme.h"
#include "chat_style.h"
#include <QScreen>
#include <QDialogButtonBox>
#include <QPointer>
#include <QToolButton>
#include <QButtonGroup>
#include <QScrollBar>
#include "settings_layout.h"
#include "desktop_integration.h"
#include <QFrame>
#include <QLayoutItem>
#include "networksettingspage.h"
#include "bluetoothsettingspage.h"
#include "databasesettingspage.h"
#include "statuspage.h"
#include "soundsettingspage.h"
#include "audiodevicesettingspage.h"
#include "storagesettingspage.h"
#include "radiosettingspage.h"
#include "avatars/avatarmanager.h"
#include "avatars/avatarcrop.h"
#include "ptt_hotkey_manager.h"
#include "../transport/gui_bridge.h"
#include "../db/db_manager.h"
#include "../transport/utun_node.h"
#include "../transport/node_config.h"
#include "../transport/config_updater.h"
#include "../../lib/debug_config.h"
extern "C" {
#include "call/call.h"
#include "stream/stream.h"
}
#include <QVBoxLayout>
#include <QHBoxLayout>
#include <QPushButton>
#include <QLabel>
#include <QFormLayout>
#include <QLineEdit>
#include <QComboBox>
#include <QFile>
#include <QTextStream>
#include <QMessageBox>
#include <QFileDialog>
#include <QPointer>
#include <QScopeGuard>
#include <QPair>
#include <QScrollArea>
#include <QSpinBox>
#include <QSettings>
#include <QFileInfo>

/* Порядок совпадает с m_streamLimits; границы соответствуют реестру chat_setting.c. */
static const struct { const char* key; const char* label; int initial, minimum, maximum; } streamBudgetSettings[] = {
    {"stream_regular_limit", QT_TRANSLATE_NOOP("ChatGui", "Regular DATA slots:"), STREAM_REGULAR_LIMIT, 1, 4096},
    {"stream_temporary_limit", QT_TRANSLATE_NOOP("ChatGui", "Temporary slots:"), STREAM_TEMP_LIMIT, 1, 1024},
    {"stream_background_limit", QT_TRANSLATE_NOOP("ChatGui", "Background slots:"), STREAM_BACKGROUND_LIMIT, 1, 1024},
    {"stream_peer_temporary_limit", QT_TRANSLATE_NOOP("ChatGui", "Temporary slots per peer:"), STREAM_PEER_TEMP_LIMIT, 1, 1024},
    {"stream_peer_limit", QT_TRANSLATE_NOOP("ChatGui", "Connected stream peers:"), STREAM_PEER_LIMIT, 1, 1024},
    {"stream_control_limit", QT_TRANSLATE_NOOP("ChatGui", "Concurrent control requests per peer:"), STREAM_CONTROL_LIMIT, 8, 4096},
    {"stream_extra_receive_limit", QT_TRANSLATE_NOOP("ChatGui", "Extra received subblocks above k:"), STREAM_EXTRA_RECEIVE_LIMIT, 0, 254}
};

SettingsDialog::SettingsDialog(const QString& configPath, DbManager* db, UtunNode* node,
                               AudioRecorder* recorder, QWidget* parent)
    : QDialog(parent)
    , m_configPath(configPath)
{
    setWindowTitle(QCoreApplication::translate("ChatGui", "Settings"));
    setObjectName(QStringLiteral("settingsDialog"));
    setMinimumSize(450, 410);
    setStyleSheet(ChatStyle::settingsStyle());
    setWindowModality(Qt::WindowModal);

    auto* outer = new QVBoxLayout(this);
    outer->setSpacing(0); outer->setContentsMargins(0, 0, 0, 0);
    auto* advancedTitle = new QWidget(this);
    advancedTitle->setObjectName("advancedTitle"); advancedTitle->hide();
    auto* title = new QHBoxLayout(advancedTitle);
    title->setContentsMargins(14, 12, 24, 12);
    m_back = new QPushButton(ChatStyle::icon(ChatStyle::Back, palette().windowText().color()), QString(), advancedTitle);
    m_back->setObjectName("settingsBack"); m_back->setAutoDefault(false);
    m_back->setAccessibleName(QCoreApplication::translate("ChatGui", "Back"));
    m_back->setFlat(true); title->addWidget(m_back);
    auto* label = new QLabel(QCoreApplication::translate("ChatGui", "Advanced settings"), advancedTitle);
    label->setStyleSheet("font-size: 19px; font-weight: 600;");
    title->addWidget(label, 1); outer->addWidget(advancedTitle);
    auto* mainLayout = new QHBoxLayout;
    outer->addLayout(mainLayout, 1);
    mainLayout->setSpacing(0);
    mainLayout->setContentsMargins(0, 0, 0, 0);

    m_sidebar = new QWidget(this);
    m_sidebar->setObjectName("settingsSidebar"); m_sidebar->setFixedWidth(242);
    auto* navigation = new QVBoxLayout(m_sidebar);
    navigation->setContentsMargins(12, 18, 12, 8);
    m_search = new QLineEdit(m_sidebar);
    m_search->setObjectName("settingsSearch");
    m_search->setPlaceholderText(QCoreApplication::translate("ChatGui", "Search settings"));
    m_search->setClearButtonEnabled(true);
    m_search->addAction(ChatStyle::icon(ChatStyle::Search, palette().color(QPalette::PlaceholderText)), QLineEdit::LeadingPosition);
    navigation->addWidget(m_search);
    m_categoryList = new QListWidget(m_sidebar);
    m_categoryList->setObjectName("settingsNavigation");
    m_categoryList->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_categoryList->setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
    m_categoryList->setStyleSheet(
        "QListWidget { border: none; background: palette(button); font-size: 13px; }"
        "QListWidget::item { padding: 8px; border-radius: 7px; }"
        "QListWidget::item:hover:enabled { background: palette(light); }"
        "QListWidget::item:selected { background: palette(midlight); color: palette(link); }");
    navigation->addWidget(m_categoryList);
    mainLayout->addWidget(m_sidebar);
    m_sidebar->hide();
    auto* divider = new QFrame(this); divider->setFrameShape(QFrame::VLine);
    mainLayout->addWidget(divider);
    divider->hide();

    // --- Right panel: stacked pages ---
    auto* rightPanel = new QWidget(this);
    auto* rightLayout = new QVBoxLayout(rightPanel);
    rightLayout->setContentsMargins(24, 18, 24, 18);
    rightLayout->setSpacing(16);

    m_pageTitle = new QLabel(rightPanel);
    m_pageTitle->setStyleSheet("font-size: 20px; font-weight: 600;");
    rightLayout->addWidget(m_pageTitle);
    m_tabs = new QWidget(rightPanel); m_tabs->setObjectName("settingsTabs");
    auto* tabs = new QHBoxLayout(m_tabs); tabs->setContentsMargins(4, 4, 4, 4); tabs->setSpacing(3);
    rightLayout->addWidget(m_tabs);
    m_pages = new QStackedWidget(rightPanel);

    // Profile page
    auto* profilePage = new QWidget(m_pages);
    auto* profLayout = new QFormLayout(profilePage);
    profLayout->setContentsMargins(0, 12, 0, 0);
    auto* nameLabel = new QLabel(QCoreApplication::translate("ChatGui", "Display name:"), profilePage);
    m_nicknameEdit = new QLineEdit(profilePage);
    m_nicknameEdit->setPlaceholderText(QCoreApplication::translate("ChatGui", "Your name (shown to others)"));
    m_nicknameEdit->setMaxLength(32);
    m_nicknameEdit->setObjectName("profileName");
    auto* nameRow = new QHBoxLayout;
    auto* count = new QLabel(QStringLiteral("0 / 32"), profilePage);
    count->setProperty("settingsRole", "hint");
    nameRow->addWidget(nameLabel); nameRow->addStretch(); nameRow->addWidget(count);
    connect(m_nicknameEdit, &QLineEdit::textChanged, count, [count](const QString& name) {
        count->setText(QStringLiteral("%1 / 32").arg(name.size()));
    });

    if (auto* avatars = AvatarManager::instance()) {
        auto* controls = new QWidget(profilePage); auto* box = new QHBoxLayout(controls); box->setContentsMargins(0, 0, 0, 0);
        auto* preview = new QLabel(controls); preview->setFixedSize(64, 64); preview->setAlignment(Qt::AlignCenter); preview->setWordWrap(true);
        preview->setTextFormat(Qt::PlainText);
        preview->setStyleSheet("background: palette(midlight); color: palette(link); border-radius: 32px; font-size: 24px;");
        auto* server = new QComboBox(controls); server->setObjectName(QStringLiteral("avatarServer"));
        auto* buttons = new QHBoxLayout;
        auto* upload = new QPushButton(QCoreApplication::translate("ChatGui", "Upload avatar"), controls);
        auto* clear = new QPushButton(QCoreApplication::translate("ChatGui", "Remove avatar"), controls);
        upload->setObjectName(QStringLiteral("uploadAvatar")); clear->setObjectName(QStringLiteral("removeAvatar"));
        auto* status = new QLabel(controls); status->setWordWrap(true); status->setObjectName(QStringLiteral("avatarStatus")); status->hide();
        auto* location = new QLabel(controls); location->setWordWrap(true); location->setTextFormat(Qt::PlainText);
        location->setObjectName("avatarStorageLocation");
        auto* note = new QLabel(QCoreApplication::translate("ChatGui", "Avatars are stored on your device and copied to an available supernode with storage permission."), controls);
        note->setWordWrap(true); note->setProperty("settingsRole", "hint");
        box->addWidget(preview, 0, Qt::AlignTop);
        auto* avatarFields = new QVBoxLayout; avatarFields->setSpacing(8);
        auto* display = new QLabel(controls); display->setTextFormat(Qt::PlainText);
        display->setStyleSheet("font-size: 17px; font-weight: 600;");
        display->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
        connect(m_nicknameEdit, &QLineEdit::textChanged, display, &QLabel::setText);
        avatarFields->addWidget(display);
        server->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
        server->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
        server->setToolTip(note->text()); note->hide();
        location->setProperty("settingsRole", "hint");
        ChatStyle::photoActions(upload, clear); box->setSpacing(16);
        buttons->addWidget(upload); buttons->addWidget(clear); buttons->addStretch();
        avatarFields->addLayout(buttons);
        avatarFields->addWidget(server); avatarFields->addWidget(status); avatarFields->addWidget(location);
        box->addLayout(avatarFields, 1);
        profLayout->addRow(controls);
        auto photo = [avatars, display, preview] {
            const QImage image = avatars->defaultImage();
            if (image.isNull()) preview->setText(display->text().trimmed().left(1).toUpper());
            else preview->setPixmap(ChatStyle::avatarPhoto(image, 64, ChatStyle::AvatarShape::Person));
        };
        connect(m_nicknameEdit, &QLineEdit::textChanged, controls, photo);
        auto update = [avatars, server, photo, upload, clear, location] {
            const QByteArray selected = server->count() ? server->currentData().toByteArray() : avatars->defaultServer(); server->clear();
            location->setText(avatars->profileStorageLocations());
            const auto servers = avatars->servers();
            for (auto it = servers.begin(); it != servers.end(); ++it)
                server->addItem(QString("%1 · %2").arg(it.value(), QString::fromLatin1(it.key().toHex())), it.key());
            int index = server->findData(QVariant::fromValue(selected)); if (index >= 0) server->setCurrentIndex(index);
            if (servers.isEmpty()) server->addItem(QCoreApplication::translate("ChatGui", "No storage server available"));
            server->setEnabled(!servers.isEmpty());
            upload->setEnabled(avatars->ready() && !servers.isEmpty() && gui_bridge_is_uasync_ready());
            clear->setEnabled(avatars->ready() && gui_bridge_is_uasync_ready());
            photo();
        };
        connect(avatars, &AvatarManager::serversChanged, controls, update);
        connect(avatars, &AvatarManager::changed, controls, [update](const QString&, const QByteArray&) { update(); });
        connect(avatars, &AvatarManager::statusChanged, status, [status](const QString& text) {
            status->setText(text); status->setVisible(!text.isEmpty());
        });
        connect(upload, &QPushButton::clicked, controls,
            [manager = QPointer<AvatarManager>(avatars), owner = QPointer<QWidget>(controls), selection = QPointer<QComboBox>(server)] {
            if (!manager || !owner || !selection) return;
            QPointer<QFileDialog> chooser = new QFileDialog(owner, QCoreApplication::translate("ChatGui", "Choose avatar"));
            auto release = qScopeGuard([&] { delete chooser.data(); });
            chooser->setNameFilter(QCoreApplication::translate("ChatGui", "Images (*.png *.jpg *.jpeg *.webp)"));
            chooser->setFileMode(QFileDialog::ExistingFile);
            QObject::connect(manager, &QObject::destroyed, chooser, &QDialog::reject);
            if (chooser->exec() != QDialog::Accepted || !chooser || !manager || !owner || !selection) return;
            const auto files = chooser->selectedFiles(); if (files.isEmpty()) return;
            const QString path = files.first(); const QByteArray serverId = selection->currentData().toByteArray();
            QRectF crop;
            if (selectAvatarCrop(path, crop, owner) && manager) manager->uploadDefault(path, serverId, crop);
        });
        connect(clear, &QPushButton::clicked, avatars, &AvatarManager::clearDefault); update();
    }

    profLayout->addRow(nameRow); profLayout->addRow(m_nicknameEdit);
    auto* nameHint = new QLabel(QCoreApplication::translate("ChatGui", "Other chat members see this name."), profilePage);
    nameHint->setProperty("settingsRole", "hint"); profLayout->addRow(nameHint);
    auto* interfacePage = new QWidget(m_pages);
    auto* interfaceForm = new QFormLayout(interfacePage);
    m_languageCombo = new QComboBox(interfacePage);
    m_languageCombo->setObjectName(QStringLiteral("languageCombo"));
    m_languageCombo->addItem(QCoreApplication::translate("ChatGui", "System language"), QStringLiteral("system"));
    m_languageCombo->addItem(QStringLiteral("English"), QStringLiteral("en"));
    m_languageCombo->addItem(QStringLiteral("Русский"), QStringLiteral("ru"));
    NodeConfig languageConfig(m_configPath);
    if (!languageConfig.load()) {
        DEBUG_WARN(DEBUG_CATEGORY_CONFIG, "GUI interface: cannot read preferences from %s", qPrintable(m_configPath));
    }
    m_languageCombo->setCurrentIndex(m_languageCombo->findData(languageConfig.language()));
    interfaceForm->addRow(QCoreApplication::translate("ChatGui", "Interface language:"), m_languageCombo);
    auto* languageNote = new QLabel(QCoreApplication::translate("ChatGui", "Language changes take effect after restart."), interfacePage);
    languageNote->setWordWrap(true); languageNote->setProperty("settingsRole", "hint");
    interfaceForm->addRow(languageNote);

    m_themeCards = new QButtonGroup(interfacePage);
    auto* previews = new QHBoxLayout; previews->setSpacing(8);
    const QPair<QString, QString> themes[] = {
        {QStringLiteral("dark"), QCoreApplication::translate("ChatGui", "North")},
        {QStringLiteral("graphite"), QCoreApplication::translate("ChatGui", "Graphite")},
        {QStringLiteral("light"), QCoreApplication::translate("ChatGui", "Clouds")}
    };
    for (const auto& [key, title] : themes) {
        const QPalette colors = guiThemePalette(key);
        QPixmap pix(216, 112); pix.fill(Qt::transparent); pix.setDevicePixelRatio(2);
        QPainter paint(&pix); paint.setRenderHint(QPainter::Antialiasing); paint.setPen(Qt::NoPen);
        paint.setBrush(colors.base()); paint.drawRoundedRect(QRectF(0, 0, 108, 56), 6, 6);
        paint.setBrush(colors.mid()); paint.drawRoundedRect(QRectF(0, 0, 32, 56), 6, 6);
        for (int y : {11, 23, 35}) {
            paint.setBrush(y == 11 ? colors.highlight() : colors.window()); paint.drawRoundedRect(QRectF(5, y, 22, 6), 3, 3);
            paint.setBrush(y == 23 ? colors.highlight() : colors.midlight());
            paint.drawRoundedRect(QRectF(y == 23 ? 57 : 38, y, y == 35 ? 38 : 45, 9), 4, 4);
        }
        paint.end();
        auto* card = new QToolButton(interfacePage); card->setObjectName("theme-" + key);
        card->setText(title); card->setToolButtonStyle(Qt::ToolButtonTextUnderIcon);
        card->setIcon(QIcon(pix)); card->setIconSize(QSize(108, 56)); card->setCheckable(true);
        m_themeCards->addButton(card); card->setProperty("theme", key); card->setChecked(key == languageConfig.theme());
        card->setStyleSheet("QToolButton { border: 2px solid palette(mid); border-radius: 10px; padding: 5px; }"
                            "QToolButton:checked { border-color: palette(highlight); color: palette(link); }"
                            "QToolButton:hover { background: palette(button); }");
        card->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred); previews->addWidget(card);
    }
    interfaceForm->insertRow(0, previews);

    auto* sortLabel = new QLabel(QCoreApplication::translate("ChatGui", "Group sorting:"), interfacePage);
    m_sortCombo = new QComboBox(interfacePage);
    m_sortCombo->addItem(QCoreApplication::translate("ChatGui", "Alphabetical (A-Z)"));
    m_sortCombo->addItem(QCoreApplication::translate("ChatGui", "Recent Activity"));
    interfaceForm->addRow(sortLabel, m_sortCombo);
    m_deviceActions = new QComboBox(interfacePage); m_deviceActions->setObjectName("deviceActions");
    m_deviceActions->addItem(QCoreApplication::translate("ChatGui", "In the group header"));
    m_deviceActions->addItem(QCoreApplication::translate("ChatGui", "On each device"));
    m_deviceActions->setCurrentIndex(db && db->getUiStateInt("device_call_buttons", 0) == 1 ? 1 : 0);
    interfaceForm->addRow(QCoreApplication::translate("ChatGui", "Device call buttons"), m_deviceActions);
#ifdef Q_OS_LINUX
    m_startAtLoginCheck = new ChatStyle::Switch(QCoreApplication::translate("ChatGui", "Start at login"), interfacePage);
    m_startAtLoginCheck->setObjectName(QStringLiteral("linuxStartAtLogin"));
    m_startAtLoginInitiallyEnabled = desktopAutostartEnabled();
    m_startAtLoginCheck->setChecked(m_startAtLoginInitiallyEnabled);
    interfaceForm->addRow(m_startAtLoginCheck);
    auto* autostartNote = new QLabel(QCoreApplication::translate("ChatGui",
        "VibeChat starts minimized when you sign in."), interfacePage);
    autostartNote->setWordWrap(true); autostartNote->setProperty("settingsRole", "hint");
    interfaceForm->addRow(autostartNote);
#endif
    
    auto* joinLabel = new QLabel(QCoreApplication::translate("ChatGui", "Join requests:"), profilePage);
    m_joinPolicyCombo = new QComboBox(profilePage);
    m_joinPolicyCombo->addItem(QCoreApplication::translate("ChatGui", "Auto-join"));
    m_joinPolicyCombo->addItem(QCoreApplication::translate("ChatGui", "Ask before joining"));
    m_joinPolicyCombo->addItem(QCoreApplication::translate("ChatGui", "Deny all"));
    profLayout->addRow(joinLabel, m_joinPolicyCombo);

    m_autoConnectCheck = new ChatStyle::Switch(QCoreApplication::translate("ChatGui", "Auto-connect to group nodes"), profilePage);
    m_autoConnectCheck->setStyleSheet("font-size: 13px;");

    auto* callsPage = new QWidget(m_pages);
    auto* callsLayout = new QVBoxLayout(callsPage);
    callsLayout->setSpacing(12);
    settingsHeading(callsLayout, QCoreApplication::translate("ChatGui", "Privacy"));
    m_publishCallStatus = new ChatStyle::Switch(QCoreApplication::translate("ChatGui", "Share my call status"), callsPage);
    m_publishCallStatus->setObjectName(QStringLiteral("publishCallStatus"));
    QSettings callConfig(m_configPath, QSettings::IniFormat);
    const int callPolicy = callConfig.value("chatserver/incoming_call_policy", CALL_POLICY_PUBLISH_PHONE).toInt();
    m_publishCallStatus->setChecked(callPolicy & CALL_POLICY_PUBLISH_PHONE);
    callsLayout->addWidget(m_publishCallStatus);
    auto* callStatusNote = new QLabel(QCoreApplication::translate("ChatGui",
        "Other participants can see whether you are busy with a call in this app."), callsPage);
    callStatusNote->setWordWrap(true); callStatusNote->setProperty("settingsRole", "hint");
    callsLayout->addWidget(callStatusNote);
    // Storage page
    m_storagePage = new StorageSettingsPage(db, m_pages);
    m_storagePage->setConfigPath(m_configPath);

    // Network page
    m_networkPage = new NetworkSettingsPage(m_pages);
    static_cast<QVBoxLayout*>(m_networkPage->layout())->insertWidget(0, m_autoConnectCheck);

    // Database page
    m_databasePage = new DatabaseSettingsPage(db, m_pages);

    // Status page
    m_statusPage = new StatusPage(node, m_pages);

    m_soundPage = new SoundSettingsPage(db, m_pages);

    m_audioDevicePage = new AudioDeviceSettingsPage(db, recorder, m_pages);
    m_audioDevicePage->setConfigPath(m_configPath); m_audioDevicePage->loadFromDb();
    callsLayout->addWidget(m_audioDevicePage->callPage()); m_audioDevicePage->callPage()->show(); callsLayout->addStretch();
    m_radioPage = new RadioSettingsPage(db, m_pages);
    auto* radioLayout = static_cast<QVBoxLayout*>(m_radioPage->layout());
    radioLayout->insertWidget(qMax(0, radioLayout->count() - 1), m_audioDevicePage->radioCodecPage());
    m_audioDevicePage->radioCodecPage()->show();
    auto* streamPage = new QWidget(m_pages);
    auto* streamForm = new QFormLayout(streamPage);
    m_streamSubblocks = new QSpinBox(streamPage);
    m_streamSubblocks->setObjectName(QStringLiteral("streamSubblocks"));
    m_streamSubblocks->setRange(1, 255);
    m_streamRedundant = new QSpinBox(streamPage);
    m_streamRedundant->setObjectName(QStringLiteral("streamRedundant"));
    QSettings streamConfig(m_configPath, QSettings::IniFormat);
    m_streamSubblocks->setValue(streamConfig.value("chatserver/stream_subblocks", 8).toInt());
    m_streamRedundant->setRange(0, m_streamSubblocks->value() - 1);
    m_streamRedundant->setValue(streamConfig.value("chatserver/stream_rs_redundant", 0).toInt());
    m_streamStallTimeout = new QSpinBox(streamPage);
    m_streamStallTimeout->setObjectName(QStringLiteral("streamStallTimeout"));
    m_streamStallTimeout->setRange(100, 60000);
    m_streamStallTimeout->setValue(streamConfig.value("chatserver/stream_stall_timeout_ms", 500).toInt());
    m_streamMaxLiveLag = new QSpinBox(streamPage);
    m_streamMaxLiveLag->setObjectName(QStringLiteral("streamMaxLiveLag"));
    m_streamMaxLiveLag->setRange(1000, 60000);
    m_streamMaxLiveLag->setValue(streamConfig.value("chatserver/stream_max_live_lag_ms", 10000).toInt());
    connect(m_streamSubblocks, QOverload<int>::of(&QSpinBox::valueChanged), this, [this](int n) {
        m_streamRedundant->setMaximum(n - 1);
    });
    streamForm->addRow(QCoreApplication::translate("ChatGui", "Total subblocks:"), m_streamSubblocks);
    streamForm->addRow(QCoreApplication::translate("ChatGui", "Redundant RS subblocks:"), m_streamRedundant);
    auto* streamNote = new QLabel(QCoreApplication::translate("ChatGui",
        "The total includes redundant subblocks. Zero redundancy is allowed. Changes apply to the next broadcast."), streamPage);
    streamNote->setWordWrap(true);
    streamForm->addRow(streamNote);
    streamForm->addRow(QCoreApplication::translate("ChatGui", "Supplier pause timeout (ms):"), m_streamStallTimeout);
    auto* stallNote = new QLabel(QCoreApplication::translate("ChatGui",
        "Start searching for a backup after this pause. Applies to current playback."), streamPage);
    stallNote->setWordWrap(true);
    streamForm->addRow(stallNote);
    streamForm->addRow(QCoreApplication::translate("ChatGui", "Maximum live delay (ms):"), m_streamMaxLiveLag);
    auto* lagNote = new QLabel(QCoreApplication::translate("ChatGui",
        "If content falls behind this limit, skip to a recent complete keyframe when available. A source pause does not increase the delay."), streamPage);
    lagNote->setWordWrap(true); streamForm->addRow(lagNote);
    for (unsigned i = 0; i < sizeof(streamBudgetSettings) / sizeof(streamBudgetSettings[0]); i++) {
        const auto& setting = streamBudgetSettings[i];
        auto* spin = new QSpinBox(streamPage); m_streamLimits[i] = spin;
        spin->setObjectName(QString::fromLatin1(setting.key)); spin->setRange(setting.minimum, setting.maximum);
        spin->setValue(streamConfig.value(QStringLiteral("chatserver/") + setting.key, setting.initial).toInt());
        streamForm->addRow(QCoreApplication::translate("ChatGui", setting.label), spin);
    }
    auto* budgetNote = new QLabel(QCoreApplication::translate("ChatGui",
        "Budgets are shared by all broadcasts. k = total minus redundant subblocks. Background and per-peer temporary limits are capped by the temporary budget. Reducing DATA slots requests migration; essential delivery continues until a replacement is ready."), streamPage);
    budgetNote->setWordWrap(true); streamForm->addRow(budgetNote);
    m_bluetoothPage = new BluetoothSettingsPage(m_configPath, node, m_pages);
    addGroup(QCoreApplication::translate("ChatGui", "General"));
    addPage(QCoreApplication::translate("ChatGui", "Profile"), "profile", profilePage);
    addPage(QCoreApplication::translate("ChatGui", "Interface"), "interface", interfacePage);
    addPage(QCoreApplication::translate("ChatGui", "Notification sounds"), "sounds", m_soundPage);
    addGroup(QCoreApplication::translate("ChatGui", "Communication"));
    addPage(QCoreApplication::translate("ChatGui", "Sound and microphone"), "audio", m_audioDevicePage);
    addPage(QCoreApplication::translate("ChatGui", "Calls"), "calls", callsPage);
    addPage(QCoreApplication::translate("ChatGui", "Radio"), "radio", m_radioPage);
    addPage(QCoreApplication::translate("ChatGui", "Broadcast"), "broadcast", streamPage);
    addGroup(QCoreApplication::translate("ChatGui", "Connections and data"));
    addPage(QCoreApplication::translate("ChatGui", "Network"), "network", m_networkPage);
    addPage(QCoreApplication::translate("ChatGui", "Bluetooth"), "bluetooth", m_bluetoothPage);
    addPage(QCoreApplication::translate("ChatGui", "Storage"), "storage", m_storagePage);
    addGroup(QCoreApplication::translate("ChatGui", "Diagnostics"));
    addPage(QCoreApplication::translate("ChatGui", "Status"), "status", m_statusPage);
    addPage(QCoreApplication::translate("ChatGui", "Database"), "database", m_databasePage);
    for (int row : {1, 2}) {
        auto* item = m_categoryList->item(row); item->setHidden(true);
        auto* tab = new QPushButton(item->icon(), item->text(), m_tabs);
        tab->setObjectName("tab-" + item->data(Qt::UserRole + 1).toString());
        tab->setAutoDefault(false); tab->setCheckable(true); tab->setAutoExclusive(true);
        tabs->addWidget(tab);
        connect(tab, &QPushButton::clicked, this, [this, row] { m_categoryList->setCurrentRow(row); });
        connect(m_categoryList, &QListWidget::currentRowChanged, tab, [tab, row](int next) {
            if (row == next) tab->setChecked(true);
        });
    }
    rightLayout->addWidget(m_pages, 1);
    m_advanced = new QPushButton(rightPanel);
    m_advanced->setObjectName("advancedSettings");
    m_advanced->setAccessibleName(label->text());
    auto* details = new QHBoxLayout(m_advanced); details->setContentsMargins(14, 10, 14, 10); details->setSpacing(12);
    auto* mark = new QLabel(m_advanced);
    mark->setPixmap(ChatStyle::icon(ChatStyle::Adjust, palette().link().color(), 19).pixmap(19, 19));
    details->addWidget(mark);
    auto* text = new QVBoxLayout; text->setSpacing(3);
    auto* caption = new QLabel(label->text(), m_advanced); caption->setStyleSheet("font-weight: 600;");
    auto* hint = new QLabel(QCoreApplication::translate("ChatGui", "Sound, calls, radio, network and storage"), m_advanced);
    hint->setProperty("settingsRole", "hint"); hint->setStyleSheet("font-size: 12px;");
    m_advanced->setAccessibleDescription(hint->text());
    for (auto* child : {mark, caption, hint}) child->setAttribute(Qt::WA_TransparentForMouseEvents);
    text->addWidget(caption); text->addWidget(hint); details->addLayout(text);
    ChatStyle::addChevron(m_advanced, details);
    m_advanced->setMinimumHeight(details->minimumSize().height() + 4);
    rightLayout->addWidget(m_advanced);
    connect(m_advanced, &QPushButton::clicked, this, [this] {
        m_search->clear();
        for (int i = 0; i < m_categoryList->count(); ++i) {
            if (m_categoryList->item(i)->data(Qt::UserRole + 1).toString() == "audio") {
                m_categoryList->setCurrentRow(i); break;
            }
        }
    });
    connect(m_back, &QPushButton::clicked, this, [this] { m_categoryList->setCurrentRow(m_compactRow); });
    connect(m_search, &QLineEdit::textChanged, this, &SettingsDialog::filterPages);
    connect(m_categoryList, &QListWidget::currentRowChanged, divider, [divider, advancedTitle](int row) {
        divider->setVisible(row > 2); advancedTitle->setVisible(row > 2);
    });

    auto* separator = new QFrame(rightPanel); separator->setFixedHeight(1);
    separator->setStyleSheet("background: palette(mid);"); rightLayout->addWidget(separator);
    auto* btnLayout = new QHBoxLayout();
    btnLayout->setSpacing(8);
    auto* editConfigBtn = new QPushButton(QCoreApplication::translate("ChatGui", "Edit config"), rightPanel);
    editConfigBtn->setFlat(true);
    editConfigBtn->setIcon(ChatStyle::icon(ChatStyle::Settings, palette().color(QPalette::PlaceholderText)));
    m_editConfig = editConfigBtn;
    editConfigBtn->setObjectName(QStringLiteral("editConfig"));
    connect(editConfigBtn, &QPushButton::clicked, this, &SettingsDialog::onEditConfig);
    btnLayout->addWidget(editConfigBtn);
    btnLayout->addStretch();

    connect(settingsActions(this,btnLayout),&QPushButton::clicked,this,&SettingsDialog::onSave);
    connect(this,&QDialog::rejected,m_audioDevicePage,&AudioDeviceSettingsPage::discardChanges);
    rightLayout->addLayout(btnLayout);
    mainLayout->addWidget(rightPanel, 1);

    connect(m_categoryList, &QListWidget::currentRowChanged,
            this, &SettingsDialog::onCategoryChanged);

    // Черновик всех редактируемых страниц загружаем один раз на время жизни диалога.
    loadProfileFromConfig(m_configPath);
    if (db) {
        int sortMode = db->getUiStateInt("channel_sort", 0);
        m_sortCombo->setCurrentIndex(sortMode == 1 ? 1 : 0);
        int joinPolicy = db->getUiStateInt("join_policy", 1);
        m_joinPolicyCombo->setCurrentIndex(joinPolicy >= 0 && joinPolicy <= 2 ? joinPolicy : 1);
        m_autoConnectCheck->setChecked(db->getUiStateInt("group_autoconnect", 1) != 0);
    }
    m_networkPage->loadFromConfig(m_configPath);
    m_storagePage->loadFromDb();
    m_soundPage->loadFromDb();
    DEBUG_DEBUG(DEBUG_CATEGORY_CONFIG, "Settings: draft initialized; audio changes apply immediately");
    m_categoryList->setCurrentRow(1);
}

void SettingsDialog::loadProfileFromConfig(const QString& path) {
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly | QIODevice::Text)) return;
    QTextStream in(&f);
    while (!in.atEnd()) {
        QString line = in.readLine().trimmed();
        if (line.startsWith("my_node_name=")) {
            QString nm = line.mid(QString("my_node_name=").size()).trimmed();
            m_nicknameEdit->setText(nm);
            m_oldNickname = nm;
            break;
        }
    }
}

void SettingsDialog::addGroup(const QString& title) {
    auto* item = new QListWidgetItem(title.toUpper(), m_categoryList);
    item->setFlags(Qt::NoItemFlags);
    QFont font = item->font(); font.setBold(true); if (font.pointSize() > 1) font.setPointSize(font.pointSize() - 1);
    item->setFont(font); item->setSizeHint(QSize(0, 28));
}

void SettingsDialog::addPage(const QString& title, const QString& key, QWidget* page) {
    page->setObjectName("settings-" + key);
    if (page->layout()) { page->layout()->setContentsMargins(0, 0, 0, 0); page->layout()->setSpacing(12); }
    for (auto* form : page->findChildren<QFormLayout*>()) {
        form->setLabelAlignment(Qt::AlignLeft | Qt::AlignVCenter);
        form->setFormAlignment(Qt::AlignLeft | Qt::AlignTop);
        form->setHorizontalSpacing(16); form->setVerticalSpacing(10);
        form->setRowWrapPolicy(QFormLayout::WrapLongRows);
        for (int row = 0; row < form->rowCount(); ++row) {
            const auto* item = form->itemAt(row, QFormLayout::LabelRole);
            if (auto* label = item ? qobject_cast<QLabel*>(item->widget()) : nullptr) {
                label->setFixedWidth(170); label->setWordWrap(true);
            }
        }
    }
    for (auto* spin : page->findChildren<QAbstractSpinBox*>()) spin->setMaximumWidth(160);
    auto* scroll = new QScrollArea(m_pages);
    scroll->setWidgetResizable(true); scroll->setFrameShape(QFrame::NoFrame); scroll->setWidget(page);
    const int index = m_pages->addWidget(scroll);
    auto* item = new QListWidgetItem(title, m_categoryList);
    static const QHash<QString, ChatStyle::Icon> icons{
        {"profile", ChatStyle::Profile}, {"interface", ChatStyle::Colors}, {"sounds", ChatStyle::Sound},
        {"audio", ChatStyle::Headset}, {"calls", ChatStyle::Call}, {"radio", ChatStyle::Radio}, {"broadcast", ChatStyle::Video},
        {"network", ChatStyle::Network}, {"bluetooth", ChatStyle::Bluetooth}, {"storage", ChatStyle::Storage},
        {"status", ChatStyle::Pulse}, {"database", ChatStyle::Database}
    };
    item->setIcon(ChatStyle::icon(icons.value(key), palette().color(QPalette::PlaceholderText)));
    item->setData(Qt::UserRole, index); item->setData(Qt::UserRole + 1, key);
}

void SettingsDialog::showInterface() { m_categoryList->setCurrentRow(2); }

bool SettingsDialog::deviceButtons() const { return m_deviceActions->currentIndex() == 1; }

void SettingsDialog::filterPages(const QString& query) {
    const QString text = query.trimmed();
    int first = -1, exact = -1;
    QListWidgetItem* section = nullptr;
    for (int i = 0; i < m_categoryList->count(); ++i) {
        auto* item = m_categoryList->item(i);
        if (!item->data(Qt::UserRole).isValid()) { section = item; item->setHidden(true); continue; }
        if (i <= 2) continue;
        auto* page = m_pages->widget(item->data(Qt::UserRole).toInt());
        if (!item->text().compare(text, Qt::CaseInsensitive)) exact = i;
        bool match = item->text().contains(text, Qt::CaseInsensitive);
        if (!match) for (auto* label : page->findChildren<QLabel*>())
            if (label->text().contains(text, Qt::CaseInsensitive)) { match = true; break; }
        if (!match) for (auto* button : page->findChildren<QAbstractButton*>())
            if (button->text().contains(text, Qt::CaseInsensitive)) { match = true; break; }
        item->setHidden(!match);
        if (match && section) section->setHidden(false);
        if (match && first < 0) first = i;
    }
    if (exact >= 0) m_categoryList->setCurrentRow(exact);
    else if (first >= 0 && (!m_categoryList->currentItem() || m_categoryList->currentItem()->isHidden())) m_categoryList->setCurrentRow(first);
    m_pages->setVisible(first >= 0);
    m_pageTitle->setText(first < 0 ? QCoreApplication::translate("ChatGui", "No matches") : m_categoryList->currentItem()->text());
    DEBUG_TRACE(DEBUG_CATEGORY_CONFIG, "Settings filter: length=%d first_match=%d", int(text.size()), first);
}

void SettingsDialog::onCategoryChanged(int row) {
    const auto* item = m_categoryList->item(row);
    if (!item || !item->data(Qt::UserRole).isValid()) return;
    m_pages->setCurrentIndex(item->data(Qt::UserRole).toInt()); m_pageTitle->setText(item->text());
    const QString key = item->data(Qt::UserRole + 1).toString();
    m_pageTitle->setVisible(key != "audio");
    const bool compact = key == "profile" || key == "interface";
    const bool switching = m_sidebar->isHidden() != compact;
    if (compact) {
        m_compactRow = row;
        m_pageTitle->setText(QCoreApplication::translate("ChatGui", "Settings"));
    }
    setWindowTitle(QCoreApplication::translate("ChatGui", compact ? "Settings" : "Advanced settings"));
    m_sidebar->setVisible(!compact); m_back->setVisible(!compact); m_editConfig->setVisible(!compact);
    m_tabs->setVisible(compact); m_advanced->setVisible(compact); m_pages->show();
    if (switching || !isVisible()) {
        const QPoint center = geometry().center();
        setMinimumWidth(compact ? 450 : 740);
        const QRect bounds = screen()->availableGeometry().adjusted(8, 24, -8, -8);
        resize((compact ? QSize(500, 628) : QSize(960, 748)).boundedTo(bounds.size()));
        if (isVisible()) move(qBound(bounds.left(), center.x() - width()/2, qMax(bounds.left(), bounds.right()-width())),
                              qBound(bounds.top(), center.y() - height()/2, qMax(bounds.top(), bounds.bottom()-height())));
    }
    DEBUG_DEBUG(DEBUG_CATEGORY_CONFIG, "Settings: selected page=%s; draft retained", qPrintable(key));
    if (key == "database") m_databasePage->refreshStatus();
    if (key == "status") m_statusPage->refreshStatus();
}

// Оба редактора пишут одинаковые ключи. Назначение Wayland хранит системный портал.
static bool saveShortcut(const RadioSettingsPage* page) {
    return gui_bridge_post_setting(GUI_SETTING_UI_STATE, "radio_ptt_double_press", page->doublePressEnabled() ? "1" : "0") == 0 &&
        (PttHotkeyManager::usesPortal() || gui_bridge_post_setting(GUI_SETTING_UI_STATE, "radio_ptt_hotkey", page->hotkey().toUtf8().constData()) == 0);
}

void SettingsDialog::editShortcut(DbManager* db, QWidget* anchor) {
    auto* popup = new QDialog(anchor, Qt::Dialog);
    popup->setObjectName("radioShortcutPopup"); popup->setWindowTitle(QCoreApplication::translate("ChatGui", "PTT shortcut"));
    popup->setAttribute(Qt::WA_DeleteOnClose);
    auto* layout = new QVBoxLayout(popup); layout->setContentsMargins(18, 16, 18, 16); layout->setSpacing(12);
    auto* title = new QHBoxLayout;
    auto* icon = new QLabel(popup); icon->setPixmap(ChatStyle::icon(ChatStyle::Keyboard, popup->palette().link().color(), 22).pixmap(22, 22));
    auto* label = new QLabel(popup->windowTitle(), popup); label->setStyleSheet("font-size: 17px; font-weight: 600;");
    title->addWidget(icon); title->addWidget(label, 1); layout->addLayout(title);
    auto* editor = new RadioSettingsPage(db, popup, true); layout->addWidget(editor);
    auto* separator = new QFrame(popup); separator->setFixedHeight(1);
    separator->setStyleSheet("background: palette(mid);"); layout->addWidget(separator);
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Save | QDialogButtonBox::Cancel, popup);
    buttons->button(QDialogButtonBox::Cancel)->setText(QCoreApplication::translate("ChatGui", "Cancel"));
    buttons->button(QDialogButtonBox::Save)->setText(QCoreApplication::translate("ChatGui", "Save"));
    auto* cancel = buttons->button(QDialogButtonBox::Cancel);
    auto* save = buttons->button(QDialogButtonBox::Save);
    cancel->setIcon(QIcon()); cancel->setFlat(true); save->setIcon(QIcon());
    save->setProperty("primary", true); save->setDefault(true); layout->addWidget(buttons);
    popup->setStyleSheet(ChatStyle::settingsStyle());
    connect(buttons, &QDialogButtonBox::rejected, popup, &QDialog::reject);
    connect(buttons, &QDialogButtonBox::accepted, popup, [popup, editor] {
        if (!saveShortcut(editor)) {
            DEBUG_ERROR(DEBUG_CATEGORY_RADIO, "PTT shortcut: could not queue settings");
            QMessageBox::warning(popup, popup->windowTitle(), QCoreApplication::translate("ChatGui", "Could not save the PTT shortcut."));
            return;
        }
        editor->applyShortcut();
        DEBUG_INFO(DEBUG_CATEGORY_RADIO, "PTT shortcut saved: double press=%d", editor->doublePressEnabled());
        popup->accept();
    });
    popup->setFixedWidth(390); popup->adjustSize();
    const QRect screen = anchor->screen()->availableGeometry();
    const QPoint point = anchor->mapToGlobal(QPoint(-popup->width() - 10, 4));
    popup->move(qBound(screen.left(), point.x(), qMax(screen.left(), screen.right() - popup->width())),
                qBound(screen.top(), point.y(), qMax(screen.top(), screen.bottom() - popup->height())));
    DEBUG_INFO(DEBUG_CATEGORY_RADIO, "PTT shortcut editor opened from radio panel");
    popup->open();
}

void SettingsDialog::onSave() {
    if (m_streamSubblocks->value() - m_streamRedundant->value() > m_streamLimits[0]->value()) {
        DEBUG_WARN(DEBUG_CATEGORY_CONFIG, "Settings: stream capacity rejected n=%d r=%d limit=%u",
            m_streamSubblocks->value(), m_streamRedundant->value(), (unsigned)m_streamLimits[0]->value());
        QMessageBox::warning(this, QCoreApplication::translate("ChatGui", "Settings"),
            QCoreApplication::translate("ChatGui", "Total minus redundant subblocks must not exceed %1.").arg(m_streamLimits[0]->value()));
        return;
    }
    if (!m_bluetoothPage->save()) {
        QMessageBox::warning(this, QCoreApplication::translate("ChatGui", "Settings"),
            QCoreApplication::translate("ChatGui", "Failed to save Bluetooth settings. Check the configuration file."));
        return;
    }
    // Меняем только разрешение публикации, сохраняя остальные настройки входящих вызовов.
    QSettings callConfig(m_configPath, QSettings::IniFormat);
    int callPolicy = callConfig.value("chatserver/incoming_call_policy", CALL_POLICY_PUBLISH_PHONE).toInt();
    callPolicy = (callPolicy & ~CALL_POLICY_PUBLISH_PHONE) | (m_publishCallStatus->isChecked() ? CALL_POLICY_PUBLISH_PHONE : 0);
    if (!config_update_option(m_configPath, "chatserver", "incoming_call_policy", QString::number(callPolicy))) {
        DEBUG_ERROR(DEBUG_CATEGORY_CONFIG, "Call status: failed to save policy=%d path=%s", callPolicy, qPrintable(m_configPath));
        QMessageBox::warning(this, QCoreApplication::translate("ChatGui", "Settings"),
            QCoreApplication::translate("ChatGui", "Failed to save call status settings. Check the configuration file."));
        return;
    }
    if (gui_bridge_is_uasync_ready() && gui_bridge_get_inst()) {
        gui_bridge_post_setting(GUI_SETTING_CHAT, "incoming_call_policy", QByteArray::number(callPolicy).constData());
    } else DEBUG_WARN(DEBUG_CATEGORY_CALL, "Call status: core unavailable; saved policy=%d applies at startup", callPolicy);
    DEBUG_INFO(DEBUG_CATEGORY_CALL, "Call status: sharing=%d policy=%d saved", m_publishCallStatus->isChecked(), callPolicy);

    QString newName = m_nicknameEdit->text().trimmed();
    bool nameChanged = (newName != m_oldNickname);

    /* update name in uTun if changed */
    if (nameChanged) {
        gui_bridge_update_name(newName.toUtf8().constData());
        m_oldNickname = newName;
    }

    /* Save nickname to config — только при изменении имени, иначе перезапись плодит дубли */
    if (nameChanged) {
        QFile f(m_configPath);
        if (f.open(QIODevice::ReadOnly | QIODevice::Text)) {
            QString content = f.readAll();
            f.close();

            QTextStream ts(&content);
            QStringList lines;
            while (!ts.atEnd()) lines << ts.readLine();

            bool found = false;
            for (int i = 0; i < lines.size(); i++) {
                if (lines[i].trimmed().startsWith("my_node_name=")) {
                    if (!found) { lines[i] = "my_node_name=" + newName; found = true; }
                    else lines.removeAt(i--);   /* дубль — удалить */
                }
            }
            if (!found) {
                for (int i = 0; i < lines.size(); i++) {
                    if (lines[i].trimmed() == "[global]") {
                        lines.insert(i + 1, "my_node_name=" + newName);
                        found = true;
                        break;
                    }
                }
                if (!found) lines << "my_node_name=" + newName;
            }

            if (f.open(QIODevice::WriteOnly | QIODevice::Truncate | QIODevice::Text)) {
                f.write(lines.join('\n').toUtf8());
                f.close();
            }
        }
    }

    QList<QPair<const char*, int>> streamSettings{{"stream_subblocks", m_streamSubblocks->value()},
        {"stream_rs_redundant", m_streamRedundant->value()}, {"stream_stall_timeout_ms", m_streamStallTimeout->value()},
        {"stream_max_live_lag_ms", m_streamMaxLiveLag->value()}};
    for (unsigned i = 0; i < sizeof(streamBudgetSettings) / sizeof(streamBudgetSettings[0]); i++)
        streamSettings.append({streamBudgetSettings[i].key, m_streamLimits[i]->value()});
    for (const auto& setting : streamSettings) {
        if (!config_update_option(m_configPath, "chatserver", setting.first, QString::number(setting.second))) {
            DEBUG_ERROR(DEBUG_CATEGORY_CONFIG, "Broadcast settings: failed to save %s", setting.first);
            QMessageBox::warning(this, QCoreApplication::translate("ChatGui", "Broadcast"),
                QCoreApplication::translate("ChatGui", "Failed to save broadcast settings. Check the configuration file."));
            return;
        }
        gui_bridge_post_setting(GUI_SETTING_CHAT, setting.first, QByteArray::number(setting.second).constData());
    }
    DEBUG_INFO(DEBUG_CATEGORY_CONFIG, "Broadcast settings saved n=%d r=%d (next start), stall_timeout_ms=%d (current playback)",
        m_streamSubblocks->value(), m_streamRedundant->value(), m_streamStallTimeout->value());
    if (!m_networkPage->saveToConfig(m_configPath)) {
        QMessageBox::warning(this, QCoreApplication::translate("ChatGui", "Settings"),
            QCoreApplication::translate("ChatGui", "Failed to save network settings. Check the configuration file.")); return;
    }
    for (const auto& setting : {QPair<const char*, bool>{"local_invites_enabled", m_networkPage->localInvitesEnabled()},
                                QPair<const char*, bool>{"local_broadcasts_enabled", m_networkPage->localBroadcastsEnabled()}}) {
        if (!gui_bridge_is_uasync_ready() || !gui_bridge_get_inst()) continue;
        gui_bridge_post_setting(GUI_SETTING_CHAT, setting.first, setting.second ? "1" : "0");
    }

    /* save channel sort preference to ui_state */
    gui_bridge_post_setting(GUI_SETTING_UI_STATE, "channel_sort", QByteArray::number(m_sortCombo->currentIndex()).constData());

    if (gui_bridge_post_setting(GUI_SETTING_UI_STATE, "device_call_buttons", deviceButtons() ? "1" : "0") < 0) {
        DEBUG_ERROR(DEBUG_CATEGORY_CONFIG, "Settings: cannot queue device call button preference");
        QMessageBox::warning(this, windowTitle(), QCoreApplication::translate("ChatGui", "Failed to save device call buttons."));
        return;
    }
    m_soundPage->applyAndSave();
    m_storagePage->applyAndSave();
    if (!m_radioPage->apply()) {
        QMessageBox::warning(this, QCoreApplication::translate("ChatGui",
            "Radio settings"), QCoreApplication::translate("ChatGui",
            "Failed to apply radio settings. Check that the core and configuration file are available; "
            "see the radio log for details."));
        return;
    }

    if (!saveShortcut(m_radioPage)) {
        DEBUG_ERROR(DEBUG_CATEGORY_RADIO, "Settings: failed to queue PTT preferences");
        QMessageBox::warning(this, windowTitle(), QCoreApplication::translate("ChatGui", "Could not save the PTT shortcut."));
        return;
    }

    const QPair<const char*, int> policies[] = {{"join_policy", m_joinPolicyCombo->currentIndex()},
                                               {"group_autoconnect", m_autoConnectCheck->isChecked() ? 1 : 0}};
    for (const auto& setting : policies) {
        const QByteArray value = QByteArray::number(setting.second);
        gui_bridge_post_setting(GUI_SETTING_UI_STATE, setting.first, value.constData());
        if (m_configPath.isEmpty()) continue;
        if (!config_update_option(m_configPath, "chatserver", setting.first, QString::fromLatin1(value))) {
            DEBUG_ERROR(DEBUG_CATEGORY_CONFIG, "Settings: config save failed key=%s", setting.first); continue;
        }
        gui_bridge_post_setting(GUI_SETTING_CHAT, setting.first, value.constData());
    }
    const QString language = m_languageCombo->currentData().toString();
    if (!config_update_option(m_configPath, "gui", "language", language)) {
        DEBUG_ERROR(DEBUG_CATEGORY_CONFIG, "GUI language: failed to save preference=%s path=%s",
                    qPrintable(language), qPrintable(m_configPath));
        QMessageBox::warning(this, QCoreApplication::translate("ChatGui", "Settings"),
                             QCoreApplication::translate("ChatGui", "Failed to save the interface language. Check the configuration file."));
        return;
    }
    DEBUG_INFO(DEBUG_CATEGORY_CONFIG, "GUI language: saved preference=%s; applies after restart", qPrintable(language));
    const QString theme = m_themeCards->checkedButton()->property("theme").toString();
    if (!config_update_option(m_configPath, "gui", "theme", theme)) {
        DEBUG_ERROR(DEBUG_CATEGORY_CONFIG, "GUI theme: failed to save preference=%s path=%s", qPrintable(theme), qPrintable(m_configPath));
        QMessageBox::warning(this, QCoreApplication::translate("ChatGui", "Settings"),
            QCoreApplication::translate("ChatGui", "Failed to save the interface theme. Check the configuration file."));
        return;
    }
#ifdef Q_OS_LINUX
    if (m_startAtLoginCheck->isChecked() != m_startAtLoginInitiallyEnabled) {
        if (!setDesktopAutostartEnabled(m_startAtLoginCheck->isChecked(), QCoreApplication::applicationFilePath())) {
            QMessageBox::warning(this, QCoreApplication::translate("ChatGui", "Settings"),
                QCoreApplication::translate("ChatGui", "Failed to update automatic startup. Check access to your user configuration directory."));
            return;
        }
        m_startAtLoginInitiallyEnabled = m_startAtLoginCheck->isChecked();
    }
#endif
    if (!m_audioDevicePage->applyAndSave()) {
        QMessageBox::warning(this,windowTitle(),QCoreApplication::translate("ChatGui","Could not save audio settings."));
        return;
    }
    applyGuiTheme(theme);
    accept();
}

bool SettingsDialog::requiresCoreRestart() const { return m_networkPage->hideMySocketsChanged(); }

void SettingsDialog::onEditConfig() { openConfigurationEditor(m_configPath, this); }
