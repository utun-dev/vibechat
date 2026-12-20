#include <QCoreApplication>
#include "radiopanel.h"
#include "chat_style.h"
#include "radio_audio_engine.h"
#include "radiosettingspage.h"
#include "sound_manager.h"
#include "memberlistmodel.h"
#include "outline_icon.h"
#include "capture_controls.h"
#include "../transport/gui_bridge.h"
extern "C" {
#include "chat/chat_core.h"
#include "chat/chat_member.h"
#include "../../lib/debug_config.h"
#include "../../lib/mem.h"
}
#include <QHBoxLayout>
#include <QMenuBar>
#include <QPushButton>
#include <QLabel>
#include <QMenu>
#include <QActionGroup>
#include <QSignalBlocker>
#include <QStyle>
#include <QMouseEvent>
#include <QWidgetAction>
#include <QScrollArea>
#include <QVBoxLayout>
#include <QPainter>
#include <QScreen>
#include <QGuiApplication>
#include <cstring>
#include <algorithm>

// Оставляем управление устройствами у QMenuBar, в том числе навигацию стрелками.
class RadioMenuStyle final : public CaptureControls::MenuStyle {
public:
    RadioMenuStyle() : MenuStyle(34, QSize(19, 19)) {}
    QSize sizeFromContents(ContentsType type, const QStyleOption* option, const QSize& size, const QWidget* widget) const override {
        if (type == CT_MenuBarItem) return QSize(52, 34);
        return MenuStyle::sizeFromContents(type, option, size, widget);
    }
    void drawControl(ControlElement element, const QStyleOption* option, QPainter* painter, const QWidget* widget) const override {
        const auto* item = qstyleoption_cast<const QStyleOptionMenuItem*>(option);
        if (element != CE_MenuBarItem || !item) return MenuStyle::drawControl(element, option, painter, widget);
        const auto rect = item->rect;
        if (item->state & (State_Selected | State_Sunken)) {
            painter->save(); painter->setPen(Qt::NoPen); painter->setBrush(item->palette.button());
            painter->drawRoundedRect(rect, 8, 8); painter->restore();
        }
        item->icon.paint(painter, QRect(rect.left() + 4, rect.center().y() - 9, 19, 19));
        ChatStyle::drawIcon(*painter, QRectF(rect.right() - 21, rect.center().y() - 7, 15, 15),
                            ChatStyle::Down, item->palette.color(QPalette::PlaceholderText));
    }
};

// Круг ограничивает и рисование, и область нажатия. Состояние передачи общее для мыши, хоткея и VAD.
class RadioPttButton final : public QPushButton {
public:
    explicit RadioPttButton(QWidget* parent) : QPushButton(parent) {
        setObjectName("radioPttButton");
        setFixedSize(68, 68);
        setMask(QRegion(rect(), QRegion::Ellipse));
        setCursor(Qt::PointingHandCursor);
    }

protected:
    bool hitButton(const QPoint& pos) const override { return mask().contains(pos); }

    void paintEvent(QPaintEvent*) override {
        QPainter p(this); p.setRenderHint(QPainter::Antialiasing);
        const bool tx = property("transmitting").toBool();
        const auto colors = palette();
        QColor base = tx ? ChatStyle::live(colors) : colors.highlight().color();
        QColor ink = tx ? (base.lightness() > 128 ? QColor("#0a392e") : QColor(Qt::white)) : colors.highlightedText().color();
        if (!isEnabled()) { base = colors.button().color(); ink = colors.color(QPalette::PlaceholderText); }
        else if (isDown()) base = base.darker(112);
        else if (underMouse()) base = base.lighter(108);
        const QRectF disc = QRectF(rect()).adjusted(6, 6, -6, -6);
        QColor ring = hasFocus() ? colors.link().color() : base;
        ring.setAlpha(hasFocus() ? 255 : tx || underMouse() ? 180 : 85);
        p.setPen(QPen(ring, hasFocus() || tx ? 2 : 1.5)); p.setBrush(Qt::NoBrush);
        p.drawEllipse(disc.adjusted(-4, -4, 4, 4));
        p.setPen(Qt::NoPen); p.setBrush(base); p.drawEllipse(disc);
        ChatStyle::drawIcon(p, QRectF(20, 20, 28, 28), ChatStyle::Mic, ink);
        // В «Графите» основной цвет близок к цвету эфира, поэтому TX различим и по контуру.
        if (tx) {
            p.setPen(QPen(ink, 1.8, Qt::SolidLine, Qt::RoundCap));
            for (const int radius : {14, 19}) {
                const QRectF wave(34 - radius, 31 - radius, 2 * radius, 2 * radius);
                p.drawArc(wave, -21 * 16, 42 * 16);
                p.drawArc(wave, 159 * 16, 42 * 16);
            }
        }
        if (!property("latched").toBool()) return;
        p.translate(50, 50);
        p.setPen(QPen(colors.window(), 2)); p.setBrush(colors.windowText()); p.drawEllipse(QPointF(), 10, 10);
        p.setPen(QPen(colors.window(), 1.5)); p.setBrush(Qt::NoBrush);
        p.drawArc(QRectF(-3, -6, 6, 8), 0, 180 * 16);
        p.drawRoundedRect(QRectF(-4.5, -2, 9, 7), 1.5, 1.5);
    }
};

/* Полоса показывает текущую вероятность речи, не установленный порог срабатывания. */
class RadioAutoButton final : public QPushButton {
public:
    explicit RadioAutoButton(QWidget* parent) : QPushButton(QStringLiteral("VAD"), parent) {}
protected:
    void paintEvent(QPaintEvent* event) override {
        QPushButton::paintEvent(event);
        auto* engine = RadioAudioEngine::instance();
        QPainter painter(this);
        ChatStyle::drawIcon(painter, QRectF(width() - 26, 5, 23, 23), isChecked() ? ChatStyle::ToggleOn : ChatStyle::ToggleOff,
                            isChecked() ? ChatStyle::live(palette()) : palette().color(QPalette::PlaceholderText));
        if (engine->autoMode() != 1 && engine->autoMode() != 3) return;
        QRectF track(6, height() - 4, width() - 12, 2);
        painter.fillRect(track, isChecked() ? QColor(0, 0, 0, 65) : palette().color(QPalette::Mid));
        if (!engine->vadValid()) return;
        track.setWidth(track.width() * std::clamp(engine->vadProbability(), 0.0f, 1.0f));
        painter.fillRect(track, QColor("#4cdb88"));
    }
};

// Таймер только забирает накопленные окна. Шаг спектра задаётся отсчётами PCM и не зависит от задержек GUI.
class RadioSpeakingMark final : public QWidget {
public:
    explicit RadioSpeakingMark(QWidget* parent) : QWidget(parent) {
        setObjectName("radioSpeakingMark"); setFixedHeight(22); hide();
        m_timer.setTimerType(Qt::PreciseTimer); m_timer.setInterval(1000 * RadioSpectrum::Hop / RadioSpectrum::Rate);
        connect(&m_timer, &QTimer::timeout, this, [this] {
            const auto& levels = m_spectrum.updateLevels(RadioSpectrum::nowUs());
            if (levels != m_levels) { m_levels = levels; update(); }
        });
    }
    ~RadioSpeakingMark() override { if (m_timer.isActive()) m_spectrum.watch(false); }

protected:
    void showEvent(QShowEvent* event) override {
        QWidget::showEvent(event);
        if (!m_timer.isActive()) { m_spectrum.watch(true); m_levels.fill(0); m_timer.start(); }
    }
    void hideEvent(QHideEvent* event) override {
        if (m_timer.isActive()) { m_timer.stop(); m_spectrum.watch(false); }
        QWidget::hideEvent(event);
    }
    void paintEvent(QPaintEvent*) override {
        QPainter painter(this); painter.setRenderHint(QPainter::Antialiasing);
        const qreal step = width() / qreal(RadioSpectrum::Bars);
        painter.setBrush(ChatStyle::live(palette())); painter.setPen(Qt::NoPen);
        for (int i = 0; i < RadioSpectrum::Bars; ++i) {
            const qreal h = 2 + (height() - 2) * m_levels[i];
            painter.drawRoundedRect(QRectF(i * step, (height() - h) / 2., qMin(3., step * .6), h), 1.5, 1.5);
        }
    }

private:
    RadioSpectrum& m_spectrum = RadioAudioEngine::instance()->spectrum();
    RadioSpectrum::Levels m_levels{};
    QTimer m_timer;
};

RadioPanel::RadioPanel(QWidget* parent) : QWidget(parent) {
    setObjectName(QStringLiteral("radioPanel"));
    setAttribute(Qt::WA_StyledBackground);
    setStyleSheet("QWidget#radioPanel { border-bottom: 1px solid palette(mid); }");
    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 11, 0, 8); layout->setSpacing(6);
    auto* title = new QHBoxLayout; title->setContentsMargins(20, 0, 20, 0); title->setSpacing(8);
    auto* mark = new QLabel(this); mark->setObjectName("radioMark"); title->addWidget(mark);
    auto* radio = new QLabel(QCoreApplication::translate("ChatGui", "Radio"), this);
    radio->setStyleSheet("font-weight: 600; font-size: 17px;");
    title->addWidget(radio); title->addStretch();
    auto* off = new QPushButton(QCoreApplication::translate("ChatGui", "Listening"), this);
    off->setObjectName("radioListening"); off->setCursor(Qt::PointingHandCursor);
    off->setLayoutDirection(Qt::RightToLeft);
    off->setIconSize(QSize(28, 28)); off->setFixedHeight(35);
    off->setToolTip(QCoreApplication::translate("ChatGui", "Stop listening"));
    connect(off, &QPushButton::clicked, this, &RadioPanel::stopRequested);
    title->addWidget(off); layout->addLayout(title);
    auto* row = new QHBoxLayout; row->setSpacing(0);
    m_devices = new QMenuBar(this); m_devices->setObjectName("radioDeviceMenus");
    m_devices->setNativeMenuBar(false); m_devices->setMouseTracking(true);
    m_devices->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
    auto* menuStyle = new RadioMenuStyle; menuStyle->setParent(this); m_devices->setStyle(menuStyle);
    m_input = m_devices->addMenu(QCoreApplication::translate("ChatGui", "Microphone"));
    m_output = m_devices->addMenu(QCoreApplication::translate("ChatGui", "Audio output"));
    m_input->setObjectName("radioInputMenu"); m_output->setObjectName("radioOutputMenu");
    m_input->menuAction()->setObjectName("radioInputButton"); m_output->menuAction()->setObjectName("radioOutputButton");
    for (auto* menu : {m_input, m_output}) {
        auto* group = new QActionGroup(menu); group->setExclusive(true);
        connect(menu, &QMenu::aboutToShow, this, [this, menu]() { populateDevices(menu, menu == m_input); });
    }
    row->addStretch(2); row->addWidget(m_devices);
    m_status = new QLabel(this);
    m_status->setObjectName(QStringLiteral("radioStatus"));
    m_status->setTextFormat(Qt::RichText);
    m_status->setWordWrap(false);
    m_status->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Ignored);
    auto* speakers = new QHBoxLayout; speakers->setContentsMargins(20, 0, 20, 0); speakers->setSpacing(10);
    m_speakerPhoto = new QLabel(this); m_speakerPhoto->setFixedSize(40, 40);
    m_speakerPhoto->setAlignment(Qt::AlignCenter);
    m_speakerPhoto->setStyleSheet("border: 1px solid palette(link); border-radius: 20px;");
    m_speakerPhoto->hide();
    auto* indication = new QVBoxLayout; indication->setSpacing(1);
    m_speakingMark = new RadioSpeakingMark(this);
    // Всегда оставляем место для аватара, строки имени и спектра. Скрытый спектр не опрашивает аудиодвижок.
    const int lineHeight = m_status->fontMetrics().height() + indication->spacing() + m_speakingMark->height();
    speakers->addStrut(qMax(m_speakerPhoto->height(), lineHeight));
    indication->addWidget(m_status, 1); indication->addWidget(m_speakingMark);
    speakers->addWidget(m_speakerPhoto); speakers->addLayout(indication, 1);
    layout->addLayout(speakers);
    m_ptt = new RadioPttButton(this);
    m_ptt->installEventFilter(this);
    layout->addWidget(m_ptt, 0, Qt::AlignHCenter);
    layout->addLayout(row);
    auto action = [this,row](const char* name, const QString& title) {
        auto* button = new QPushButton(this);
        button->setObjectName(name);
        button->setFixedSize(32, 34);
        button->setIconSize(QSize(19, 19));
        button->setCursor(Qt::PointingHandCursor);
        button->setStyleSheet("QPushButton { border: none; background: transparent; border-radius: 8px; }"
                              "QPushButton:hover, QPushButton:focus { background: palette(button); }");
        button->setToolTip(title);
        button->setAccessibleName(title);
        row->addStretch(1);
        row->addWidget(button);
        return button;
    };
    auto* audio = action("radioAudioSettings", QCoreApplication::translate("ChatGui", "Sound and microphone"));
    connect(audio, &QPushButton::clicked, this, &RadioPanel::audioSettingsRequested);
    auto* shortcut = action("radioShortcutButton", QCoreApplication::translate("ChatGui", "PTT shortcut"));
    connect(shortcut, &QPushButton::clicked, this, &RadioPanel::shortcutRequested);
    row->addStretch(1);
    m_auto = new RadioAutoButton(this);
    m_auto->setObjectName(QStringLiteral("radioAutoButton"));
    m_auto->setAccessibleName(QCoreApplication::translate("ChatGui", "Automatic voice transmission"));
    m_auto->setCheckable(true);
    m_auto->setMinimumWidth(72);
    m_auto->setFixedHeight(34);
    m_auto->installEventFilter(this);
    m_auto->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(m_auto, &QWidget::customContextMenuRequested, this, [this]() { showActivationSettings(); });
    m_autoHold.setSingleShot(true); m_autoHold.setInterval(500);
    connect(&m_autoHold, &QTimer::timeout, this, [this]() {
        if (!m_auto->isDown() || !m_auto->isEnabled()) return;
        m_autoLongPressed = true; m_auto->setDown(false);
        showActivationSettings();
    });
    m_auto->setStyleSheet("QPushButton { background: transparent; padding-right: 25px; border-radius: 8px;"
                          " border: none; font-size: 12px; color: palette(placeholder-text); }"
                          "QPushButton:hover { background: palette(button); }");
    row->addWidget(m_auto); row->addStretch(2);
    m_ptt->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(m_ptt, &QWidget::customContextMenuRequested, this, [this] {
        if (!m_ptt->isDown()) emit shortcutRequested();
    });
    auto* engine = RadioAudioEngine::instance();
    connect(m_ptt, &QPushButton::pressed, this, [engine]() {
        if (engine->pttLatched()) engine->setPttLatched(false, "button-pressed");
        else engine->talkBegin();
    });
    connect(m_ptt, &QPushButton::released, engine, &RadioAudioEngine::talkEnd);
    connect(m_auto, &QPushButton::clicked, this, [this](bool checked) {
        if (m_autoLongPressed) { updateState(); return; }
        RadioAudioEngine::instance()->applySettings({{QStringLiteral("radio_auto_enabled"), checked ? 1 : 0}});
        updateState();
    });
    connect(engine, &RadioAudioEngine::stateChanged, this, &RadioPanel::updateState);
    connect(engine, &RadioAudioEngine::pttLatchChanged, this, &RadioPanel::updateState);
    connect(engine, &RadioAudioEngine::inputLevelChanged, m_auto, [this]() { m_auto->update(); });
    DEBUG_DEBUG(DEBUG_CATEGORY_RADIO, "RadioPanel: VAD button meter uses live speech probability (0..100%%), refresh <=10Hz");
    connect(SoundManager::instance(), &SoundManager::devicesChanged, this, &RadioPanel::updateDevices);
    updateState();
    updateDevices();
    updateDeviceIcons();
    DEBUG_DEBUG(DEBUG_CATEGORY_RADIO, "RadioPanel: round PTT=%dpx speaker row=%dpx spectrum=%d bands",
                m_ptt->width(), qMax(m_speakerPhoto->height(), lineHeight), RadioSpectrum::Bars);
}

void RadioPanel::setMembers(MemberListModel* members) {
    if (m_members == members) return;
    if (m_members) disconnect(m_members, nullptr, this, nullptr);
    m_members = members;
    if (members) {
        connect(members, &QAbstractItemModel::dataChanged, this, &RadioPanel::updateSpeakers);
        connect(members, &QAbstractItemModel::modelReset, this, &RadioPanel::updateSpeakers);
        connect(members, &QAbstractItemModel::rowsInserted, this, &RadioPanel::updateSpeakers);
        connect(members, &QAbstractItemModel::rowsRemoved, this, &RadioPanel::updateSpeakers);
        connect(members, &QObject::destroyed, this, [this] { m_members.clear(); updateSpeakers(); });
    }
    updateSpeakers();
}

RadioPanel::~RadioPanel() {
    if (m_ptt->isDown()) {
        DEBUG_DEBUG(DEBUG_CATEGORY_RADIO, "RadioPanel: release held button on panel destruction");
        RadioAudioEngine::instance()->talkEnd();
    }
}

/* Второе нажатие Qt приходит как DoubleClick: не отдаём его обычному переключателю pressed. */
bool RadioPanel::eventFilter(QObject* watched, QEvent* event) {
    if (watched == m_auto) {
        if (event->type() == QEvent::MouseButtonPress && static_cast<QMouseEvent*>(event)->button() == Qt::LeftButton) {
            m_autoLongPressed = false; m_autoHold.start();
        } else if (event->type() == QEvent::MouseButtonRelease && static_cast<QMouseEvent*>(event)->button() == Qt::LeftButton) {
            m_autoHold.stop();
            if (m_autoLongPressed) { m_autoLongPressed = false; m_auto->setDown(false); return true; }
        } else if (event->type() == QEvent::Leave || event->type() == QEvent::Hide || event->type() == QEvent::WindowDeactivate) {
            m_autoHold.stop();
        } else if (event->type() == QEvent::KeyPress) m_autoLongPressed = false;
    }
    if (watched == m_ptt && event->type() == QEvent::MouseButtonDblClick && m_ptt->isEnabled()) {
        auto* mouse = static_cast<QMouseEvent*>(event);
        if (mouse->button() == Qt::LeftButton && m_ptt->mask().contains(mouse->pos())) {
            RadioAudioEngine::instance()->setPttLatched(true, "button-double-click");
            return true;
        }
    }
    return QWidget::eventFilter(watched, event);
}

void RadioPanel::showActivationSettings() {
    if (!m_auto->isEnabled()) return;
    m_autoHold.stop(); m_auto->setDown(false);
    if (!m_activationMenu) {
        m_activationMenu = new QMenu(this);
        m_activationMenu->setObjectName(QStringLiteral("radioActivationPopup"));
        auto* action = new QWidgetAction(m_activationMenu);
        auto* contents = new QWidget(m_activationMenu);
        auto* layout = new QVBoxLayout(contents);
        auto* scroll = new QScrollArea(contents);
        scroll->setFrameShape(QFrame::NoFrame); scroll->setWidgetResizable(true);
        m_activationSettings = new RadioActivationSettings;
        scroll->setWidget(m_activationSettings);
        int height = QGuiApplication::primaryScreen()->availableGeometry().height();
        int contentHeight = m_activationSettings->heightForWidth(420);
        if (contentHeight < 0) contentHeight = m_activationSettings->sizeHint().height();
        scroll->setFixedSize(420, std::min(contentHeight + 24, std::min(480, std::max(160, height - 120))));
        layout->addWidget(scroll);
        action->setDefaultWidget(contents); m_activationMenu->addAction(action);
        connect(m_activationMenu, &QMenu::aboutToHide, this, [this]() {
            m_autoLongPressed = false;
            DEBUG_DEBUG(DEBUG_CATEGORY_RADIO, "RadioPanel: close activation quick settings");
        });
    }
    m_activationSettings->loadSettings();
    DEBUG_INFO(DEBUG_CATEGORY_RADIO, "RadioPanel: open activation quick settings mode=%d automatic_apply=1",
        RadioAudioEngine::instance()->autoMode());
    m_activationMenu->popup(m_auto->mapToGlobal(QPoint(0, m_auto->height())));
}

void RadioPanel::updateState() {
    auto* engine = RadioAudioEngine::instance();
    QSignalBlocker blocker(m_auto);
    m_auto->setText(engine->autoMode() == 2 ? QString() : engine->autoMode() == 3 ? QStringLiteral("VAD+") : QStringLiteral("VAD"));
    QIcon levelIcon;
    if (engine->autoMode() == 2) {
        QPixmap pixmap(24, 24); pixmap.fill(Qt::transparent);
        QPainter painter(&pixmap);
        painter.setPen(QPen(engine->autoEnabled() ? Qt::white : palette().color(QPalette::ButtonText), 3, Qt::SolidLine, Qt::RoundCap));
        painter.drawLine(5, 10, 5, 19); painter.drawLine(12, 4, 12, 19); painter.drawLine(19, 7, 19, 19);
        painter.end(); levelIcon = QIcon(pixmap);
    }
    m_auto->setIcon(levelIcon); m_auto->setIconSize(QSize(24, 24));
    m_auto->setChecked(engine->autoEnabled());
    m_auto->setEnabled(engine->isActive() && engine->settingsReady() && !engine->settingsBusy());
    if (!engine->isActive() && m_activationMenu) m_activationMenu->hide();
    m_ptt->setEnabled(engine->isActive() && engine->captureAvailable());
    m_ptt->setProperty("latched", engine->pttLatched());
    m_ptt->setToolTip(engine->pttLatched() ? QCoreApplication::translate("ChatGui", "PTT locked. Click to release.")
        : QCoreApplication::translate("ChatGui", "Hold to talk, or double-click to lock PTT. Click again to release. Global shortcuts also work."));
    m_ptt->setToolTip(m_ptt->toolTip() + "\n" + QCoreApplication::translate("ChatGui", "Right-click to set the PTT shortcut."));
    m_ptt->setAccessibleName(engine->pttLatched() ? QCoreApplication::translate("ChatGui", "PTT locked. Click to release.")
                                        : QCoreApplication::translate("ChatGui", "Hold to talk"));
    const bool transmitting = engine->isTransmitting();
    m_ptt->setProperty("transmitting", transmitting);
    m_ptt->update();
    QString state;
    if (!engine->captureError().isEmpty()) state = engine->captureError();
    else if (!engine->settingsError().isEmpty()) state = QCoreApplication::translate("ChatGui", "Settings error");
    else if (engine->settingsBusy()) state = QCoreApplication::translate("ChatGui", "Applying settings…");
    else if (!engine->captureAvailable()) state = QCoreApplication::translate("ChatGui", "Microphone unavailable");
    else if (engine->autoEnabled() && !engine->autoAvailable()) state = QCoreApplication::translate("ChatGui", "Automatic transmission unavailable");
    else if (transmitting) state = QString();
    else if (engine->autoEnabled() && engine->autoBlocked()) state = QCoreApplication::translate("ChatGui", "Channel busy");
    else if (!engine->autoEnabled()) state = QString();
    else state = engine->autoMode() == 2 ? QCoreApplication::translate("ChatGui", "Waiting for signal")
                                       : QCoreApplication::translate("ChatGui", "VAD listening");
    m_state = state; updateSpeakers();
    const QString toggle = engine->autoEnabled() ? QCoreApplication::translate("ChatGui", "Disable automatic voice transmission")
                                                : QCoreApplication::translate("ChatGui", "Enable automatic voice transmission");
    const QString mode = engine->autoMode() == 2 ? QCoreApplication::translate("ChatGui", "By signal level") :
        engine->autoMode() == 3 ? QCoreApplication::translate("ChatGui", "VAD + level") : QStringLiteral("VAD");
    const QString hint = QCoreApplication::translate("ChatGui", "Hold or right-click to adjust activation mode and thresholds");
    m_auto->setToolTip(mode + "\n" + toggle + "\n" + hint);
    m_auto->setAccessibleName(mode + ". " + toggle); m_auto->setAccessibleDescription(hint);
    m_auto->update();
}

void RadioPanel::updateSpeakers() {
    auto* engine = RadioAudioEngine::instance();
    QIcon portrait;
    QStringList names, styled; bool speaking = engine->isTransmitting(); int muted = 0;
    if (m_members && engine->isActive()) for (int row = 0; row < m_members->rowCount(); ++row) {
        const auto index = m_members->index(row, 0); const int flags = index.data(Qt::UserRole + 3).toInt();
        if (!index.data(MemberListModel::RadioSpeakingRole).toBool() || (flags & CHAT_MEMBER_FLAG_DELETED)) continue;
        speaking = true;
        if (names.isEmpty()) portrait = index.data(Qt::DecorationRole).value<QIcon>();
        const bool silent = flags & CHAT_MEMBER_FLAG_RADIO_MUTED; muted += silent;
        const QString name = index.data(Qt::DisplayRole).toString(); names.append(name);
        styled.append(QStringLiteral("<span style=\"color:%1; font-weight:600\">%2</span>")
            .arg(silent ? QStringLiteral("#EF5350") : QStringLiteral("#4CAF50"), name.toHtmlEscaped()));
    }
    QString text = styled.join(QStringLiteral(", ")), hint = names.join(QStringLiteral(", "));
    if (names.size() == 1 && !muted) text = QStringLiteral("<b>%1</b>").arg(names.first().toHtmlEscaped());
    if (!m_state.isEmpty()) {
        if (!text.isEmpty()) { text += QStringLiteral(" · "); hint += QStringLiteral(" · "); }
        text += m_state.toHtmlEscaped(); hint += engine->settingsError().isEmpty() ? m_state : engine->settingsError();
    }
    const bool single = names.size() == 1 && !portrait.isNull();
    if (single) m_speakerPhoto->setPixmap(portrait.pixmap(36, 36));
    m_speakerPhoto->setVisible(single);
    const bool spectrum = engine->isTransmitting() || names.size() > muted;
    m_speakingMark->setVisible(spectrum);
    const bool idle = text.isEmpty() && !spectrum;
    if (idle) text = QCoreApplication::translate("ChatGui", "Waiting for speech…");
    if (m_status->text() != text || m_status->accessibleName() != hint || m_speaking != speaking) {
        DEBUG_DEBUG(DEBUG_CATEGORY_RADIO, "RadioPanel: speaker indicator active=%d names=%d muted=%d status=%d idle=%d spectrum=%d",
                    speaking, int(names.size()), muted, !m_state.isEmpty(), idle, spectrum);
        m_status->setAlignment(idle ? Qt::AlignCenter : Qt::AlignLeft | Qt::AlignVCenter);
        m_status->setForegroundRole(idle ? QPalette::PlaceholderText : QPalette::WindowText);
        m_status->setText(text);
        m_status->setToolTip(hint.isEmpty() ? QString() :
            QStringLiteral("<qt>%1</qt>").arg(hint.toHtmlEscaped().replace('\n', QStringLiteral("<br>"))));
        m_status->setAccessibleName(hint);
    }
    if (m_speaking != speaking) { m_speaking = speaking; updateDeviceIcons(); }
}

void RadioPanel::updateDeviceIcons() {
    const auto live = ChatStyle::live(palette());
    const auto ink = palette().color(QPalette::PlaceholderText);
    auto* off = findChild<QPushButton*>("radioListening");
    findChild<QLabel*>("radioMark")->setPixmap(ChatStyle::icon(ChatStyle::Radio, live, 22).pixmap(22, 22));
    off->setText(QCoreApplication::translate("ChatGui", m_speaking ? "On air" : "Listening"));
    off->setIcon(ChatStyle::icon(ChatStyle::ToggleOn, live, 28));
    off->setStyleSheet(QStringLiteral("QPushButton { color: %1; padding: 0 2px; border: none; border-radius: 8px; font-size: 12px; }"
                                      "QPushButton:hover { background: palette(button); }").arg(live.name()));
    findChild<QPushButton*>("radioAudioSettings")->setIcon(ChatStyle::icon(ChatStyle::Adjust, ink, 19));
    findChild<QPushButton*>("radioShortcutButton")->setIcon(ChatStyle::icon(ChatStyle::Keyboard, ink, 19));
    m_input->menuAction()->setIcon(ChatStyle::icon(ChatStyle::Mic, ink, 19));
    m_output->menuAction()->setIcon(ChatStyle::icon(ChatStyle::Sound, m_speaking ? live : ink, 19));
}

void RadioPanel::changeEvent(QEvent* event) {
    QWidget::changeEvent(event);
    if (event->type() == QEvent::PaletteChange) updateDeviceIcons();
}

/* Список перечитывается при открытии меню: подключённые устройства видны без перезапуска. */
void RadioPanel::populateDevices(QMenu* menu, bool capture) {
    menu->clear();
    auto* group = menu->findChild<QActionGroup*>();
    QString selected = capture ? SoundManager::instance()->captureDevice() : SoundManager::instance()->playbackDevice();
    auto add = [&](const QString& name, const QString& id) {
        auto* action = menu->addAction(name);
        action->setCheckable(true);
        action->setChecked(id == selected);
        group->addAction(action);
        connect(action, &QAction::triggered, this, [this, id, capture]() { selectDevice(id, capture); });
    };
    add(QCoreApplication::translate("ChatGui", "Default (auto)"), QString());
    auto devices = capture ? SoundManager::enumerateCaptureDevices() : SoundManager::enumeratePlaybackDevices();
    for (const auto& device : devices) add(device.name, device.id);
}

void RadioPanel::selectDevice(const QString& id, bool capture) {
    auto* inst = gui_bridge_get_inst();
    if (!inst || !gui_bridge_is_uasync_ready()) {
        DEBUG_ERROR(DEBUG_CATEGORY_RADIO, "RadioPanel: cannot save device: core unavailable");
        m_state = QCoreApplication::translate("ChatGui", "Core unavailable"); updateSpeakers();
        return;
    }
    const char* key = capture ? "audio_input_id" : "audio_output_id";
    QByteArray value = id.toUtf8();
    auto* request = static_cast<save_ui_state_arg*>(u_calloc(1, sizeof(save_ui_state_arg)));
    if (!request) {
        DEBUG_ERROR(DEBUG_CATEGORY_RADIO, "RadioPanel: device settings allocation failed");
        m_state = QCoreApplication::translate("ChatGui", "Failed to select device"); updateSpeakers();
        return;
    }
    size_t keyLen = strlen(key), valueLen = value.size();
    if (keyLen + valueLen + 2 > sizeof(request->data)) {
        DEBUG_ERROR(DEBUG_CATEGORY_RADIO, "RadioPanel: device ID too long bytes=%zu", valueLen);
        u_free(request);
        m_state = QCoreApplication::translate("ChatGui", "Failed to select device"); updateSpeakers();
        return;
    }
    request->inst = inst;
    memcpy(request->data, key, keyLen + 1);
    memcpy(request->data + keyLen + 1, value.constData(), valueLen + 1);
    gui_bridge_post_uasync_fn(chat_core_save_ui_state_trampoline, request);
    auto* manager = SoundManager::instance();
    DEBUG_INFO(DEBUG_CATEGORY_RADIO, "RadioPanel: selected %s default=%d", capture ? "input" : "output", id.isEmpty());
    manager->setDevices(capture ? manager->playbackDevice() : id, capture ? id : manager->captureDevice());
}

void RadioPanel::updateDevices() {
    auto* manager = SoundManager::instance();
    for (auto* menu : {m_input, m_output}) {
        bool capture = menu == m_input;
        QString id = capture ? manager->captureDevice() : manager->playbackDevice();
        QString name = QCoreApplication::translate("ChatGui", "Default (auto)");
        if (!id.isEmpty()) {
            name = QCoreApplication::translate("ChatGui", "Selected device unavailable; using an available device");
            auto devices = capture ? manager->enumerateCaptureDevices() : manager->enumeratePlaybackDevices();
            for (const auto& device : devices) if (device.id == id) { name = device.name; break; }
        }
        const QString title = QCoreApplication::translate("ChatGui", capture ? "Microphone" : "Audio output");
        const QString description = title + ": " + name;
        menu->menuAction()->setToolTip(description); menu->menuAction()->setText(description); menu->setAccessibleName(description);
    }
}
