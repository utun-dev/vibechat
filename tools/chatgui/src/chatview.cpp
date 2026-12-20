#include <QCoreApplication>
#include "chatview.h"
#include <QTimer>
#include "chat_icons.h"
#include "messagedelegate.h"
#include "message_text.h"
#include "emoji.h"
#include "debug_ui.h"
#include <QPainter>
#include <QPaintEvent>
#include <QClipboard>
#include <QApplication>
#include <QMouseEvent>
#include <QKeyEvent>
#include <QScrollBar>

// Текст и реакции сообщения используют общий набор анимированных значков.
static QSet<QString> animatedEmojiPaths(const QModelIndex &index) {
    QSet<QString> paths;
    const auto formatted = formattedMessageText(index);
    const QString text = formatted ? formatted->text : index.data(MsgTextRole).toString();
    for (auto it = g_animatedEmojiMap.constBegin(); it != g_animatedEmojiMap.constEnd(); ++it) {
        for (int pos = text.indexOf(it.key()); pos >= 0; pos = text.indexOf(it.key(), pos + it.key().size())) {
            if (!formatted || !formatted->isCode(pos)) { paths.insert(it.value()); break; }
        }
    }
    for (const auto &reaction : index.data(MsgReactionsRole).toList()) {
        const QString path = g_animatedEmojiMap.value(reaction.toMap().value("emoji").toString());
        if (!path.isEmpty()) paths.insert(path);
    }
    return paths;
}

ChatView::ChatView(QWidget *parent)
    : QListView(parent)
{
    setMouseTracking(true);
    verticalScrollBar()->setStyleSheet(
        "QScrollBar:vertical { width: 10px; background: palette(base); margin: 0; border: none; }"
        "QScrollBar::handle:vertical { margin: 1px 2px; min-height: 28px; border-radius: 3px; background: palette(mid); }"
        "QScrollBar::handle:vertical:hover, QScrollBar::handle:vertical:pressed { background: palette(placeholder-text); }"
        "QScrollBar::add-line:vertical, QScrollBar::sub-line:vertical { height: 0; }"
        "QScrollBar::add-page:vertical, QScrollBar::sub-page:vertical { background: transparent; }");
    GUI_DEBUG("ChatView: 10px history scrollbar, palette-aware jump to latest message");

    m_scrollDownBtn = new QPushButton(ChatStyle::icon(ChatStyle::Down, palette().link().color(), 22), QString(), this);
    m_scrollDownBtn->setIconSize(QSize(22, 22)); m_scrollDownBtn->setFixedSize(36, 36);
    m_scrollDownBtn->setCursor(Qt::PointingHandCursor);
    m_scrollDownBtn->setStyleSheet(
        "QPushButton { background: palette(button); border: 1px solid palette(mid); border-radius: 18px; }"
        "QPushButton:hover, QPushButton:focus { background: palette(light); border-color: palette(link); }");
    m_scrollDownBtn->setToolTip(QCoreApplication::translate("ChatGui", "Scroll to bottom"));
    m_scrollDownBtn->setAccessibleName(m_scrollDownBtn->toolTip()); m_scrollDownBtn->setVisible(false);

    connect(m_scrollDownBtn, &QPushButton::clicked, this, [this]() {
        emit latestRequested();
        scrollToBottom();
    });
    connect(verticalScrollBar(), &QScrollBar::valueChanged, this, &ChatView::updateScrollDownBtn);
    connect(verticalScrollBar(), &QScrollBar::rangeChanged, this, &ChatView::updateScrollDownBtn);

    m_scrollDownBtn->raise();
}

void ChatView::changeEvent(QEvent* event) {
    QListView::changeEvent(event);
    if (event->type() == QEvent::PaletteChange && m_scrollDownBtn)
        m_scrollDownBtn->setIcon(ChatStyle::icon(ChatStyle::Down, palette().link().color(), 22));
}

void ChatView::setBackgroundImage(const QString &path) {
    if (!m_background.load(path)) {
        GUI_WARN("ChatView: failed to load background path=%s", qPrintable(path));
        return;
    }
    GUI_DEBUG("ChatView: background loaded path=%s size=%dx%d palette overlay",
              qPrintable(path), m_background.width(), m_background.height());
    viewport()->update();
}

void ChatView::setHistoricalWindow(bool enabled) {
    m_historicalWindow = enabled;
    updateScrollDownBtn();
}

void ChatView::resizeEvent(QResizeEvent *event) {
    QListView::resizeEvent(event);
    scheduleDelayedItemsLayout();
    updateScrollDownBtn();
}

void ChatView::scrollContentsBy(int dx, int dy) {
    QListView::scrollContentsBy(dx, dy);
    viewport()->update();
}

void ChatView::animateMedia(const QRect& rect) const {
    if (!viewport()->isVisible() || !rect.intersects(viewport()->rect())) return;
    if (m_mediaFrame.isEmpty()) {
        QTimer::singleShot(33, this, [this] {
            QRegion frame;
            frame.swap(m_mediaFrame);
            viewport()->update(frame);
        });
    }
    m_mediaFrame += rect;
}

void ChatView::paintEvent(QPaintEvent *event) {
    {
        QPainter p(viewport());
        p.fillRect(viewport()->rect(), palette().base());
        if (!m_background.isNull()) {
            p.setOpacity(palette().window().color().lightness() < 128 ? 0.1 : 0.035);
            p.drawTiledPixmap(viewport()->rect(), m_background);
        }
    }
    QListView::paintEvent(event);
    // Делегат уже запланировал следующий кадр видимых медиа. На таком кадре набор видимых эмодзи не меняется.
    if (!m_mediaFrame.isEmpty() && event->region().subtracted(m_mediaFrame).isEmpty()) return;
    QSet<QString> visible;
    if (model()) {
        const QRect area = viewport()->rect();
        for (int row = 0; row < model()->rowCount(); ++row) {
            const QModelIndex index = model()->index(row, 0);
            if (!visualRect(index).intersects(area)) continue;
            const QString message = QStringLiteral("%1/%2/%3/")
                .arg(index.data(MsgChannelIdRole).toString()).arg(index.data(MsgIdRole).toLongLong())
                .arg(index.data(MsgIsOutgoingRole).toInt());
            for (const auto &path : animatedEmojiPaths(index)) visible.insert(message + path);
        }
    }
    const int appeared = (visible - m_visibleAnimations).size();
    m_visibleAnimations = visible;
    if (appeared > 0) {
        GUI_DEBUG("ChatView: visible animation trigger appeared=%d visible=%d", appeared, (int)visible.size());
        emit animationTriggered();
    }
}

bool ChatView::isRowSelected(const QModelIndex &idx) const {
    if (!m_selStart.isValid() || !m_selEnd.isValid() || !idx.isValid())
        return false;
    int r = idx.row();
    int a = m_selStart.row();
    int b = m_selEnd.row();
    if (a > b) qSwap(a, b);
    return r >= a && r <= b;
}

void ChatView::mousePressEvent(QMouseEvent *event) {
    if (event->button() != Qt::LeftButton) {
        QListView::mousePressEvent(event);
        return;
    }
    if (hasSelection()) {
        m_selStart = QPersistentModelIndex();
        m_selEnd   = QPersistentModelIndex();
        m_textSel  = ChatTextSelection{};
        m_selecting = false;
        viewport()->update();
    }
    QModelIndex idx = indexAt(viewport()->mapFrom(this, event->pos()));
    m_pressIndex = QPersistentModelIndex(idx);
    m_pressPos = event->pos();
    QListView::mousePressEvent(event);
}

bool ChatView::viewportEvent(QEvent *event) {
    if (event->type() == QEvent::Leave && m_lastHovered.isValid()) {
        m_lastHovered = QPersistentModelIndex();
    }
    return QListView::viewportEvent(event);
}

void ChatView::mouseMoveEvent(QMouseEvent *event) {
    if (!m_selecting && m_pressIndex.isValid()) {
        int dx = event->pos().x() - m_pressPos.x();
        int dy = event->pos().y() - m_pressPos.y();
        if (dx * dx + dy * dy >= 25) {
            m_selStart = m_pressIndex;
            m_selEnd   = m_pressIndex;
            m_selecting = true;
            QRect r = visualRect(QModelIndex(m_pressIndex));
            m_textSel.index    = m_pressIndex;
            m_textSel.source   = m_pressIndex.data(MsgTextRole).toString();
            m_textSel.clickPos = m_pressPos - r.topLeft();
            m_textSel.dragPos  = m_textSel.clickPos;
            m_textSel.active   = true;
            viewport()->update();
        }
    }
    if (!m_selecting) {
        QModelIndex idx = indexAt(viewport()->mapFrom(this, event->pos()));
        const bool link = m_linkHitTest && !m_linkHitTest(idx, event->pos()).isEmpty();
        const bool copyCode = m_codeCopyHitTest && m_codeCopyHitTest(idx, event->pos());
        viewport()->setCursor(link || copyCode ? Qt::PointingHandCursor : Qt::ArrowCursor);
        if (idx != QModelIndex(m_lastHovered)) {
            m_lastHovered = idx;
            const auto paths = animatedEmojiPaths(idx);
            if (!paths.isEmpty()) {
                GUI_DEBUG("ChatView: hover animation trigger row=%d icons=%d", idx.row(), (int)paths.size());
                emit animationTriggered();
            }
        }
    }
    if (!m_selecting) {
        QListView::mouseMoveEvent(event);
        return;
    }
    QModelIndex idx = indexAt(viewport()->mapFrom(this, event->pos()));
    if (idx.isValid()) {
        m_selEnd = idx;
    }
    if (m_textSel.active) {
        QRect r = visualRect(QModelIndex(m_textSel.index));
        m_textSel.dragPos = event->pos() - r.topLeft();
    }
    viewport()->update();
    event->accept();
}

void ChatView::mouseReleaseEvent(QMouseEvent *event) {
    const QModelIndex pressed(m_pressIndex);
    if (event->button() == Qt::LeftButton && !m_selecting && pressed.isValid() &&
        (event->pos() - m_pressPos).manhattanLength() < 5 && indexAt(event->pos()) == pressed) {
        const QString link = m_linkHitTest ? m_linkHitTest(pressed, event->pos()) : QString();
        if (!link.isEmpty()) {
            m_pressIndex = QPersistentModelIndex();
            GUI_INFO("message link: activated row=%d bytes=%d", pressed.row(), link.size());
            emit linkActivated(link);
            event->accept(); return;
        }
    }
    if (event->button() == Qt::LeftButton && m_selecting) {
        m_selecting = false;
        viewport()->update();
    }
    m_pressIndex = QPersistentModelIndex();
    QListView::mouseReleaseEvent(event);
}

bool ChatView::scrollWithKey(QKeyEvent *event) {
    if (event->modifiers() != Qt::NoModifier) return false;
    QAbstractSlider::SliderAction action;
    switch (event->key()) {
        case Qt::Key_Up: action = QAbstractSlider::SliderSingleStepSub; break;
        case Qt::Key_Down: action = QAbstractSlider::SliderSingleStepAdd; break;
        case Qt::Key_PageUp: action = QAbstractSlider::SliderPageStepSub; break;
        case Qt::Key_PageDown: action = QAbstractSlider::SliderPageStepAdd; break;
        case Qt::Key_End: action = QAbstractSlider::SliderToMaximum; break;
        default: return false;
    }
    if (event->key() == Qt::Key_End) emit latestRequested();
    auto* bar = verticalScrollBar();
    const int before = bar->value();
    bar->triggerAction(action);
    GUI_DEBUG("history keyboard scroll: key=%d action=%d position=%d->%d range=%d..%d",
              event->key(), int(action), before, bar->value(), bar->minimum(), bar->maximum());
    event->accept();
    return true;
}

bool ChatView::eventFilter(QObject *object, QEvent *event) {
    if (event->type() == QEvent::KeyPress && isVisible() && isEnabled() && scrollWithKey(static_cast<QKeyEvent*>(event))) return true;
    return QListView::eventFilter(object, event);
}

void ChatView::keyPressEvent(QKeyEvent *event) {
    if (scrollWithKey(event)) return;
    if (event == QKeySequence::Copy) {
        copySelection();
        return;
    }
    QListView::keyPressEvent(event);
}

const ChatTextSelection& ChatView::textSelection() const {
    m_textSel.startChar = m_textSel.endChar = -1;
    const auto* delegate = dynamic_cast<const ChatSelectionDelegate*>(itemDelegate());
    if (delegate && hasSelection() && selStart() == selEnd() && m_textSel.active &&
        m_textSel.source == m_textSel.index.data(MsgTextRole).toString()) {
        QStyleOptionViewItem option; option.initFrom(this); option.font = font(); option.widget = this;
        option.rect = visualRect(m_textSel.index);
        const auto range = delegate->selectionRange(option, m_textSel.index, m_textSel.clickPos, m_textSel.dragPos);
        m_textSel.startChar = range.first; m_textSel.endChar = range.second;
    }
    return m_textSel;
}

QString ChatView::selectedText(const QModelIndex& index) const {
    if (!index.isValid() || selStart() != index || selStart() != selEnd()) return {};
    const auto& selection = textSelection();
    if (selection.startChar < 0 || selection.endChar <= selection.startChar) return {};
    const auto formatted = formattedMessageText(index);
    const QString text = formatted ? formatted->text : index.data(MsgTextRole).toString();
    return text.mid(selection.startChar, selection.endChar - selection.startChar);
}

void ChatView::copySelection() {
    if (!hasSelection()) return;
    auto *m = model();
    if (!m) return;

    if (selStart() == selEnd()) {
        QModelIndex idx(selStart());
        const auto formatted = formattedMessageText(idx);
        QString text = formatted ? formatted->text : idx.data(MsgTextRole).toString();
        const QString fragment = selectedText(idx);
        if (!fragment.isEmpty()) text = fragment;
        QApplication::clipboard()->clear(QClipboard::Clipboard);
        QApplication::clipboard()->setText(text);
    } else {
        QString r;
        int a = selStart().row(), b = selEnd().row();
        if (a > b) qSwap(a, b);
        for (int i = a; i <= b; ++i) {
            QModelIndex idx = m->index(i, 0);
            if (!r.isEmpty()) r += '\n';
            r += '[' + idx.data(MsgTimeRole).toString() + "] ";
            r += idx.data(MsgAuthorRole).toString() + ": ";
            const auto formatted = formattedMessageText(idx);
            r += formatted ? formatted->text : idx.data(MsgTextRole).toString();
        }
        QApplication::clipboard()->clear(QClipboard::Clipboard);
        QApplication::clipboard()->setText(r);
    }
}

void ChatView::updateScrollDownBtn() {
    QScrollBar* sb = verticalScrollBar();
    bool atBottom = sb && (sb->value() >= sb->maximum());
    m_scrollDownBtn->setVisible(m_historicalWindow || !atBottom);
    if (m_historicalWindow || !atBottom) {
        QRect vr = viewport()->geometry();
        m_scrollDownBtn->move(vr.right() - 44, vr.bottom() - 44);
        m_scrollDownBtn->raise();
    }
}
