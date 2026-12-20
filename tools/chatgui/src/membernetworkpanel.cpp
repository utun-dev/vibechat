#include "membernetworkpanel.h"
#include "chat_style.h"
#include "debug_ui.h"
#include "../../../src/chat/chat_member.h"
#include <QScrollArea>
#include <QCoreApplication>
#include <QGraphicsDropShadowEffect>
#include <QScrollBar>
#include <QShortcut>
#include <QListWidget>
#include <QTabWidget>
#include <QTextEdit>
#include <QVBoxLayout>

MemberNetworkPanel::MemberNetworkPanel(QWidget* host) : QFrame(host) {
    setObjectName("memberNetworkPanel");
    setStyleSheet("QFrame#memberNetworkPanel { background: palette(base); border: 1px solid palette(midlight); border-radius: 14px; }");
    auto* shadow = new QGraphicsDropShadowEffect(this);
    shadow->setColor(QColor(8, 30, 66, 50)); shadow->setBlurRadius(22); shadow->setOffset(0, 5);
    setGraphicsEffect(shadow);
    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(14, 12, 14, 12);
    auto* head = new QHBoxLayout;
    m_avatar = new QLabel(this);
    m_title = new QLabel(this);
    m_title->setTextFormat(Qt::PlainText);
    m_title->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    m_title->setStyleSheet("font-weight: 600;");
    auto* close = new QPushButton(this);
    close->setObjectName("memberNetworkClose");
    close->setFixedSize(28, 28);
    close->setFlat(true);
    close->setIcon(ChatStyle::icon(ChatStyle::Close, palette().text().color()));
    close->setAccessibleName(QCoreApplication::translate("ChatGui", "Close"));
    close->setCursor(Qt::PointingHandCursor);
    head->addWidget(m_avatar); head->addWidget(m_title, 1); head->addWidget(close);
    layout->addLayout(head);
    m_text = new QTextEdit(this);
    m_text->setObjectName("memberDetailText");
    m_text->setReadOnly(true);
    m_text->setFrameShape(QFrame::NoFrame);
    m_text->setWordWrapMode(QTextOption::WrapAtWordBoundaryOrAnywhere);
    m_text->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_tabs = new QTabWidget(this);
    m_tabs->setDocumentMode(true);
    m_tabs->setElideMode(Qt::ElideRight);
    m_tabs->setStyleSheet("QTabBar::tab {padding: 7px 10px; border-bottom: 2px solid transparent;}"
        "QTabBar::tab:selected {color:palette(link);border-bottom-color:palette(link);}");
    m_path = new QListWidget(this);
    m_path->setObjectName("memberFullRoute");
    m_path->setFrameShape(QFrame::NoFrame);
    m_path->setIconSize(QSize(28, 28));
    m_path->setSpacing(3);
    m_path->setWordWrap(true);
    m_path->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_path->setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
    m_path->setSelectionMode(QAbstractItemView::NoSelection);
    m_nat = new QScrollArea(this);
    m_nat->setObjectName("memberNatLegend");
    m_nat->setWidgetResizable(true);
    m_nat->setFrameShape(QFrame::NoFrame);
    m_nat->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_tabs->addTab(m_text, QCoreApplication::translate("ChatGui", "Network"));
    m_tabs->addTab(m_path, QCoreApplication::translate("ChatGui", "BGP route"));
    m_tabs->addTab(m_nat, QCoreApplication::translate("ChatGui", "NAT types"));
    buildLegend();
    connect(m_tabs, &QTabWidget::currentChanged, this, [this] {
        if (isVisible() && m_tabs->currentWidget() == m_path) updatePath();
    });
    layout->addWidget(m_tabs, 1);
    connect(close, &QPushButton::clicked, this, &QWidget::hide);
    auto* escape = new QShortcut(QKeySequence(Qt::Key_Escape), this);
    escape->setContext(Qt::WindowShortcut);
    connect(escape, &QShortcut::activated, this, &QWidget::hide);
    host->installEventFilter(this);
    hide();
}

void MemberNetworkPanel::buildLegend() {
    auto* content = new QWidget;
    content->setBackgroundRole(QPalette::Base);
    auto* grid = new QGridLayout(content);
    grid->setContentsMargins(4, 8, 4, 8);
    grid->setHorizontalSpacing(6);
    grid->setColumnStretch(1, 1);
    grid->setVerticalSpacing(2);
    auto* guide = new QLabel(QCoreApplication::translate("ChatGui", "↓ From the node     ↑ To the node"), content);
    guide->setWordWrap(true);
    grid->addWidget(guide, 0, 0, 1, 2, Qt::AlignHCenter);
    grid->setRowMinimumHeight(1, 6);
    int row = 2;
    for (int type : {CHAT_NAT_STRICT, CHAT_NAT_EIM_PUNCH, CHAT_NAT_EIM_OPEN, CHAT_NAT_DIRECT, CHAT_NAT_LOCAL}) {
        auto* icon = new QLabel(content);
        m_natIcons.append(qMakePair(icon, type));
        auto* title = new QLabel(MemberRouteWidget::natText(type), content);
        auto font = title->font();
        font.setBold(true);
        title->setFont(font);
        auto* description = new QLabel(MemberRouteWidget::natDescription(type), content);
        description->setWordWrap(true);
        grid->addWidget(icon, row, 0, 2, 1, Qt::AlignTop);
        grid->addWidget(title, row, 1);
        grid->addWidget(description, row + 1, 1);
        grid->setRowMinimumHeight(row + 2, 8);
        row += 3;
        if (type != CHAT_NAT_STRICT && type != CHAT_NAT_DIRECT) continue;
        const int uncertain = type == CHAT_NAT_STRICT ? CHAT_NAT_UNKNOWN : CHAT_NAT_DIRECT_UNTESTED;
        auto* example = new QLabel(content);
        m_natIcons.append(qMakePair(example, uncertain));
        auto* note = new QLabel(MemberRouteWidget::natDescription(uncertain), content);
        note->setWordWrap(true);
        grid->addWidget(example, row, 0);
        grid->addWidget(note, row, 1);
        grid->setRowMinimumHeight(row + 1, 8);
        row += 2;
    }
    grid->setRowStretch(row, 1);
    updateLegendIcons();
    m_nat->setWidget(content);
}

void MemberNetworkPanel::updateLegendIcons() {
    // При PaletteChange Qt ещё обходит старые виджеты. QScrollArea::setWidget удалил бы их прямо во время обхода.
    for (const auto& icon : m_natIcons)
        icon.first->setPixmap(MemberRouteWidget::natSymbol(icon.second, palette(), devicePixelRatioF()));
    DEBUG_DEBUG(DEBUG_CATEGORY_CONNECTION, "member network legend: refreshed icons=%d", int(m_natIcons.size()));
}

void MemberNetworkPanel::setContent(const MemberRoute& route, const QVector<RouteLink>& links, const QString& html) {
    m_avatar->setPixmap(route.peer.avatar.pixmap(32, 32));
    m_title->setText(route.peer.name);
    m_title->setToolTip(Qt::convertFromPlainText(route.peer.name));
    m_route = route;
    m_links = links;
    if (isVisible() && m_tabs->currentWidget() == m_path) updatePath();
    if (m_html == html) return;
    m_html = html;
    const int scroll = m_text->verticalScrollBar()->value();
    const auto old = m_text->textCursor();
    const auto selected = old.selectedText();
    const int start = old.selectionStart(), end = old.selectionEnd();
    m_text->setHtml(html);
    if (end > start && end < m_text->document()->characterCount()) {
        auto cursor = m_text->textCursor();
        cursor.setPosition(start); cursor.setPosition(end, QTextCursor::KeepAnchor);
        if (cursor.selectedText() == selected) m_text->setTextCursor(cursor);
    }
    m_text->verticalScrollBar()->setValue(scroll);
}

void MemberNetworkPanel::updatePath() {
    const auto& route = m_route;
    const auto& links = m_links;
    // Сохраняем строки и прокрутку при обновлении только чисел.
    int row = 0;
    auto put = [&](const QIcon& icon, const QString& label) {
        auto* item = m_path->item(row++);
        if (!item) item = new QListWidgetItem(m_path);
        if (item->text() != label) item->setText(label);
        item->setIcon(icon);
        item->setToolTip(Qt::convertFromPlainText(label));
    };
    if (!route.status.isEmpty()) put(route.peer.avatar, route.status);
    else if (!route.peer.name.isEmpty()) {
        put(route.peer.avatar, route.peer.name + " · " + MemberRouteWidget::natText(route.peer.nat));
        for (const auto& via : route.via) put(via.avatar, via.name);
        put(route.self.avatar, route.self.name + " · " + MemberRouteWidget::natText(route.self.nat));
        const auto neighbor = route.via.isEmpty() ? route.peer.name : route.via.last().name;
        if (!links.isEmpty()) put(ChatStyle::icon(ChatStyle::BothWays, palette().link().color()),
            QCoreApplication::translate("ChatGui", "Local links to %1 · %2").arg(neighbor).arg(links.size()));
        for (const auto& link : links) {
            const bool chosen = link.up && link.id == route.link.id;
            const auto ink = chosen ? ChatStyle::live(palette()) : palette().text().color();
            const auto values = link.values();
            const auto stats = QCoreApplication::translate("ChatGui", "RTT %1 · Jitter %2 · Loss %3").arg(values[0], values[1], values[2]);
            const auto label = link.protocol + "  " + link.socket + "\n" + (link.up ? stats : QCoreApplication::translate("ChatGui", "offline"));
            put(ChatStyle::icon(chosen ? ChatStyle::Check : ChatStyle::Plug, ink),
                chosen ? QCoreApplication::translate("ChatGui", "Selected link") + " · " + label : label);
        }
    }
    while (m_path->count() > row) delete m_path->takeItem(row);

}

void MemberNetworkPanel::toggle(bool routePage) {
    const int page = routePage ? 1 : 0;
    if (isVisible() && m_tabs->currentIndex() == page) { hide(); return; }
    if (routePage && !isVisible()) updatePath();
    m_tabs->setCurrentIndex(page);
    positionPanel();
    show(); raise(); m_tabs->currentWidget()->setFocus();
    DEBUG_DEBUG(DEBUG_CATEGORY_CONNECTION, "member network opened size=%dx%d", width(), height());
}

void MemberNetworkPanel::positionPanel() {
    const auto area = parentWidget()->rect().adjusted(10, 10, -10, -10);
    const int w = qMin(398, area.width()), h = qMin(520, area.height());
    setGeometry(area.right() - w + 1, area.bottom() - h + 1, qMax(0, w), qMax(0, h));
}

bool MemberNetworkPanel::eventFilter(QObject* object, QEvent* event) {
    if (object == parentWidget() && isVisible() && event->type() == QEvent::Resize) positionPanel();
    return QFrame::eventFilter(object, event);
}

void MemberNetworkPanel::hideEvent(QHideEvent* event) {
    QFrame::hideEvent(event);
    m_path->clear();
    DEBUG_DEBUG(DEBUG_CATEGORY_CONNECTION, "member network closed");
    emit closed();
}

void MemberNetworkPanel::changeEvent(QEvent* event) {
    QFrame::changeEvent(event);
    if (event->type() == QEvent::PaletteChange && !m_natIcons.isEmpty()) {
        updateLegendIcons();
        if (auto* close = findChild<QPushButton*>("memberNetworkClose")) close->setIcon(ChatStyle::icon(ChatStyle::Close, palette().text().color()));
    }
}
