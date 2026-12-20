/* Перетаскивание безрамочного окна за фон. По умолчанию размер меняется за нижний угол.
 * Для главного окна можно передать собственную рамку и разрешить движение из развёрнутого состояния. */
#pragma once

#include <initializer_list>

#include <QApplication>
#include <QMouseEvent>
#include <QSizeGrip>
#include <QWindow>

#include "debug_config.h"

class FramelessWindowChrome final : public QObject {
public:
    // Установить после сборки окна. Дополнительные панели разрешают хватать только свой фон, не дочерние элементы.
    // border — дочерняя рамка с прозрачной для ввода серединой, подгоняется под размер window.
    explicit FramelessWindowChrome(QWidget& window, std::initializer_list<QWidget*> panels = {}, QWidget* border = nullptr)
        : QObject(&window), m_window(window), m_panels(panels), m_grip(border ? border : new QSizeGrip(&window)), m_fullFrame(border != nullptr) {
        if (!border) { m_grip->setObjectName(QStringLiteral("framelessResizeGrip")); m_grip->setFixedSize(14, 14); }
        m_window.installEventFilter(this);
        for (auto* panel : m_panels) panel->installEventFilter(this);
        positionGrip();
    }

protected:
    bool eventFilter(QObject* watched, QEvent* event) override {
        switch (event->type()) {
        case QEvent::WindowStateChange:
        case QEvent::Show:
        case QEvent::Resize:
            if (watched == &m_window) positionGrip();
            break;
        case QEvent::Hide:
        case QEvent::WindowDeactivate:
        case QEvent::UngrabMouse:
            m_drag = Drag::None;
            break;
        case QEvent::MouseButtonPress:
        case QEvent::MouseMove:
        case QEvent::MouseButtonRelease:
            if (mouse(static_cast<QMouseEvent*>(event))) { event->accept(); return true; }
            break;
        default: break;
        }
        return false;
    }

private:
    enum class Drag { None, Pending, Manual };
    bool resizableState() const { return !(m_window.isFullScreen() || m_window.isMaximized()); }

    void positionGrip() {
        if (m_fullFrame) m_grip->setGeometry(m_window.rect());
        else m_grip->move(m_window.width() - m_grip->width(), m_window.height() - m_grip->height());
        m_grip->setVisible(resizableState()); m_grip->raise();
    }

    bool mouse(QMouseEvent* event) {
        if (m_window.isFullScreen() || (m_window.isMaximized() && !m_fullFrame)) { m_drag = Drag::None; return false; }
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
        const auto global = event->globalPosition().toPoint();
#else
        const auto global = event->globalPos();
#endif
        if (event->type() == QEvent::MouseButtonPress) {
            if (event->button() != Qt::LeftButton) return false;
            const auto local = m_window.mapFromGlobal(global);
            if (!m_window.rect().contains(local)) return false;
            auto* hit = m_window.childAt(local);
            // События дочерних контролов, в том числе выключенных, могут всплыть на фон.
            if (hit && !m_panels.contains(hit)) return false;
            m_press = global; m_origin = m_window.pos(); m_drag = Drag::Pending;
            return true;
        }
        if (m_drag == Drag::None) return false;
        if (event->type() == QEvent::MouseButtonRelease) {
            if (event->button() != Qt::LeftButton) return false;
            m_drag = Drag::None; return true;
        }
        if (!(event->buttons() & Qt::LeftButton)) { m_drag = Drag::None; return false; }
        const auto delta = global - m_press;
        if (m_drag == Drag::Pending) {
            if (delta.manhattanLength() < QApplication::startDragDistance()) return true;
            m_drag = Drag::None;
            const auto platform = QGuiApplication::platformName();
            if (m_window.isMaximized() && !platform.startsWith(QStringLiteral("wayland"))) {
                const auto hit = m_window.mapFromGlobal(m_press);
                const qreal fraction = qreal(hit.x()) / qMax(1, m_window.width());
                m_window.showNormal();
                m_origin = m_press - QPoint(qRound(fraction * m_window.width()), hit.y());
                m_window.move(m_origin + delta);
                DEBUG_DEBUG(DEBUG_CATEGORY_GENERAL, "Window restored for caption drag at %d,%d", global.x(), global.y());
            }
#if QT_VERSION >= QT_VERSION_CHECK(5, 15, 0)
            // При _NET_WM_MOVERESIZE KWin возвращает курсор в переданную точку. На X11 ведём окно сами.
            if (platform != QStringLiteral("xcb") && m_window.windowHandle() && m_window.windowHandle()->startSystemMove()) {
                DEBUG_DEBUG(DEBUG_CATEGORY_GENERAL, "frameless drag window=%s platform=%s mode=system",
                    qPrintable(m_window.objectName()), qPrintable(platform));
                return true;
            }
#endif
            if (platform.startsWith(QStringLiteral("wayland"))) {
                DEBUG_WARN(DEBUG_CATEGORY_GENERAL, "frameless drag refused by compositor window=%s platform=%s",
                    qPrintable(m_window.objectName()), qPrintable(platform));
                return true;
            }
            m_drag = Drag::Manual;
            DEBUG_DEBUG(DEBUG_CATEGORY_GENERAL, "frameless drag window=%s platform=%s mode=manual origin=%d,%d press=%d,%d delta=%d,%d",
                qPrintable(m_window.objectName()), qPrintable(platform), m_origin.x(), m_origin.y(), m_press.x(), m_press.y(), delta.x(), delta.y());
        }
        m_window.move(m_origin + delta);
        return true;
    }

    QWidget& m_window; // Владелец рамки и панелей.
    QList<QWidget*> m_panels; // Непосредственно пустые участки, не поддеревья.
    QWidget* m_grip; // Угловой QSizeGrip либо рамка по краям окна.
    const bool m_fullFrame; // Разрешает перетаскивание развёрнутого окна за шапку.
    QPoint m_press, m_origin; // Глобальная точка нажатия и позиция окна для ручного перемещения.
    Drag m_drag = Drag::None;
};
