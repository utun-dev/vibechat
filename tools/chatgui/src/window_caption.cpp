/* Заголовок главного окна. Windows с поддержкой цвета DWM сохраняет системное оформление.
 * На остальных платформах Qt рисует заголовок и передаёт перемещение и размер оконной системе. */
#include "desktop_integration.h"
#include "frameless_window_chrome.h"
#include "outline_icon.h"

#include <QContextMenuEvent>
#include <QHBoxLayout>
#include <QLabel>
#include <QMainWindow>
#include <QMenu>
#include <QToolButton>

#ifdef Q_OS_WIN
#include <windows.h>
#include <dwmapi.h>
#endif

namespace {
// Слабый оттенок выделения на основном фоне окна. DWM принимает только сплошной цвет.
QColor captionTint(const QPalette& palette) {
    const auto base = palette.window().color(), accent = palette.midlight().color();
    return QColor((base.red() + accent.red()) / 2, (base.green() + accent.green()) / 2, (base.blue() + accent.blue()) / 2);
}

#ifdef Q_OS_WIN
// Проверяем возможность задать цвет на самом HWND до первого показа, независимо от версии ОС.
bool colorCaption(const QWidget& window) {
    const auto handle = reinterpret_cast<HWND>(window.internalWinId());
    const auto background = captionTint(window.palette());
    const auto text = window.palette().windowText().color();
    const COLORREF color = RGB(background.red(), background.green(), background.blue());
    const COLORREF ink = RGB(text.red(), text.green(), text.blue());
    const HRESULT result = DwmSetWindowAttribute(handle, DWMWA_CAPTION_COLOR, &color, sizeof(color));
    if (result == E_INVALIDARG) {
        DEBUG_DEBUG(DEBUG_CATEGORY_GENERAL, "Window caption: DWM caption color unsupported");
        return false;
    }
    if (FAILED(result)) {
        DEBUG_WARN(DEBUG_CATEGORY_GENERAL, "Window caption: cannot apply DWM color HRESULT=0x%08lx", (unsigned long)result);
        return false;
    }
    const BOOL dark = background.lightness() < 128;
    const HRESULT mode = DwmSetWindowAttribute(handle, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof(dark));
    const HRESULT foreground = DwmSetWindowAttribute(handle, DWMWA_TEXT_COLOR, &ink, sizeof(ink));
    if (FAILED(mode) || FAILED(foreground))
        DEBUG_WARN(DEBUG_CATEGORY_GENERAL, "Window caption: DWM mode=0x%08lx text=0x%08lx", (unsigned long)mode, (unsigned long)foreground);
    DEBUG_DEBUG(DEBUG_CATEGORY_GENERAL, "Window caption: native background=%s", qPrintable(background.name()));
    return true;
}

class NativeCaption final : public QObject {
public:
    using QObject::QObject;

protected:
    bool eventFilter(QObject* object, QEvent* event) override {
        auto* window = static_cast<QWidget*>(object);
        if ((event->type() == QEvent::PaletteChange || event->type() == QEvent::WinIdChange) && window->internalWinId())
            colorCaption(*window);
        return false;
    }
};
#endif

// Маска оставляет под ввод только узкую кромку. Списки, кнопки и разделители внутри неё работают как обычно.
class ResizeBorder final : public QWidget {
public:
    explicit ResizeBorder(QWidget* parent) : QWidget(parent) {
        setObjectName("windowResizeBorder"); setMouseTracking(true);
    }

protected:
    void resizeEvent(QResizeEvent*) override {
        setMask(QRegion(rect()).subtracted(QRegion(rect().adjusted(edge, edge, -edge, -edge))));
    }

    void mouseMoveEvent(QMouseEvent* event) override {
        const auto sides = edges(event->pos());
        if (sides == (Qt::TopEdge | Qt::LeftEdge) || sides == (Qt::BottomEdge | Qt::RightEdge)) setCursor(Qt::SizeFDiagCursor);
        else if (sides == (Qt::TopEdge | Qt::RightEdge) || sides == (Qt::BottomEdge | Qt::LeftEdge)) setCursor(Qt::SizeBDiagCursor);
        else setCursor(sides & (Qt::TopEdge | Qt::BottomEdge) ? Qt::SizeVerCursor : Qt::SizeHorCursor);
    }

    void mousePressEvent(QMouseEvent* event) override {
        if (event->button() != Qt::LeftButton) return QWidget::mousePressEvent(event);
        const auto sides = edges(event->pos());
        auto* handle = window()->windowHandle();
        if (!handle || !handle->startSystemResize(sides))
            DEBUG_WARN(DEBUG_CATEGORY_GENERAL, "Window caption: system resize unavailable edges=%d", int(sides));
        else DEBUG_DEBUG(DEBUG_CATEGORY_GENERAL, "Window caption: system resize edges=%d", int(sides));
    }

private:
    static constexpr int edge = 4;
    Qt::Edges edges(const QPoint& pos) const {
        Qt::Edges sides;
        if (pos.x() < edge) sides |= Qt::LeftEdge;
        else if (pos.x() >= width() - edge) sides |= Qt::RightEdge;
        if (pos.y() < edge) sides |= Qt::TopEdge;
        else if (pos.y() >= height() - edge) sides |= Qt::BottomEdge;
        return sides;
    }
};

QString captionText(const char* source) { return QCoreApplication::translate("ChatGui", source); }

class CaptionBar final : public QWidget {
public:
    explicit CaptionBar(QMainWindow& owner) : QWidget(&owner) {
        setObjectName("windowCaption");
        // Свободное поле слева уравновешивает три системные кнопки, название остаётся по центру окна.
        constexpr int buttonWidth = 46;
        auto* row = new QHBoxLayout(this); row->setContentsMargins(3 * buttonWidth, 0, 0, 1); row->setSpacing(0);
        auto* title = new QLabel(owner.windowTitle(), this); title->setTextFormat(Qt::PlainText);
        title->setAlignment(Qt::AlignCenter); title->setAttribute(Qt::WA_TransparentForMouseEvents);
        title->setStyleSheet("font-size: 13px; font-weight: 600; color: palette(placeholder-text);");
        connect(&owner, &QWidget::windowTitleChanged, title, &QLabel::setText);
        row->addWidget(title, 1);
        auto button = [this, row](const char* name, const char* text) {
            auto* control = new QToolButton(this); control->setObjectName(name);
            control->setFixedSize(buttonWidth, 33); control->setIconSize(QSize(16, 16)); control->setFocusPolicy(Qt::NoFocus);
            control->setToolTip(captionText(text)); control->setAccessibleName(control->toolTip());
            row->addWidget(control); return control;
        };
        m_minimize = button("captionMinimize", "Minimize");
        m_maximize = button("captionMaximize", "Maximize");
        m_close = button("captionClose", "Close");
        setStyleSheet("QToolButton { border: none; background: transparent; }"
                      "QToolButton:hover { background: palette(light); } QToolButton:pressed { background: palette(mid); }"
                      "QToolButton#captionClose:hover { background: #d32b40; }");
        connect(m_minimize, &QToolButton::clicked, &owner, &QWidget::showMinimized);
        connect(m_maximize, &QToolButton::clicked, this, &CaptionBar::toggleMaximize);
        connect(m_close, &QToolButton::clicked, &owner, &QWidget::close);
        owner.installEventFilter(this); updateButtons();
    }

protected:
    void paintEvent(QPaintEvent*) override {
        QLinearGradient background(0, 0, width() * 0.82, 0);
        background.setColorAt(0, captionTint(palette()));
        background.setColorAt(1, palette().window().color());
        QPainter painter(this);
        painter.fillRect(rect(), background);
        painter.fillRect(0, height() - 1, width(), 1, palette().mid());
    }

    bool eventFilter(QObject*, QEvent* event) override {
        if (event->type() == QEvent::WindowStateChange) updateButtons();
        return false;
    }

    void changeEvent(QEvent* event) override {
        QWidget::changeEvent(event);
        if (event->type() == QEvent::PaletteChange && m_close) updateButtons();
    }

    void mouseDoubleClickEvent(QMouseEvent* event) override {
        if (event->button() == Qt::LeftButton) toggleMaximize();
        else QWidget::mouseDoubleClickEvent(event);
    }

    void contextMenuEvent(QContextMenuEvent* event) override {
        QMenu menu;
        connect(this, &QObject::destroyed, &menu, &QMenu::close);
        for (auto* button : {m_maximize, m_minimize, m_close})
            connect(menu.addAction(button->icon(), button->toolTip()), &QAction::triggered, button, &QToolButton::click);
        menu.exec(event->globalPos());
    }

private:
    void toggleMaximize() {
        if (window()->isMaximized()) window()->showNormal();
        else window()->showMaximized();
    }

    void updateButtons() {
        const auto ink = palette().windowText().color();
        const bool maximized = window()->isMaximized();
        m_maximize->setToolTip(captionText(maximized ? "Restore" : "Maximize"));
        m_maximize->setAccessibleName(m_maximize->toolTip());
        QPainterPath minimize, maximize, close;
        minimize.moveTo(4, 12); minimize.lineTo(20, 12);
        if (maximized) {
            maximize.addRect(4, 8, 12, 12); maximize.moveTo(8, 8); maximize.lineTo(8, 4);
            maximize.lineTo(20, 4); maximize.lineTo(20, 16); maximize.lineTo(16, 16);
        } else maximize.addRect(5, 5, 14, 14);
        close.moveTo(5, 5); close.lineTo(19, 19); close.moveTo(19, 5); close.lineTo(5, 19);
        m_minimize->setIcon(outlineIcon(minimize, ink, 16));
        m_maximize->setIcon(outlineIcon(maximize, ink, 16));
        m_close->setIcon(outlineIcon(close, ink, 16));
        DEBUG_DEBUG(DEBUG_CATEGORY_GENERAL, "Window caption: custom tint=%s background=%s maximized=%d",
                    qPrintable(captionTint(palette()).name()), qPrintable(palette().window().color().name()), maximized);
    }

    QToolButton *m_minimize = nullptr, *m_maximize = nullptr, *m_close = nullptr;
};
}

QWidget* createWindowCaption(QMainWindow& window) {
#ifdef Q_OS_WIN
    if (window.winId() && colorCaption(window)) {
        window.installEventFilter(new NativeCaption(&window));
        DEBUG_INFO(DEBUG_CATEGORY_GENERAL, "Main window: native caption with DWM theme colors");
        return nullptr;
    }
#endif
    window.setWindowFlag(Qt::FramelessWindowHint);
    auto* caption = new CaptionBar(window);
    new FramelessWindowChrome(window, {caption}, new ResizeBorder(&window));
    DEBUG_INFO(DEBUG_CATEGORY_GENERAL, "Main window: custom caption platform=%s", qPrintable(QGuiApplication::platformName()));
    return caption;
}
