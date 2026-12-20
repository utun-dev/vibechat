/* Синтетический drag без перемещения курсора ОС. Глобальные точки не меняются при сдвиге окна. */
#pragma once

#include <QApplication>
#include <QMouseEvent>
#include <QWidget>

inline void dragFramelessFixture(QWidget& window, QPoint from, const QPoint& delta) {
    auto* target = window.childAt(from);
    if (!target) target = &window;
    from = window.mapToGlobal(from);
    const auto send = [target](QEvent::Type type, QPoint at, Qt::MouseButton button, Qt::MouseButtons buttons) {
        QMouseEvent event(type, target->mapFromGlobal(at), at, button, buttons, Qt::NoModifier);
        QApplication::sendEvent(target, &event);
    };
    send(QEvent::MouseButtonPress, from, Qt::LeftButton, Qt::LeftButton);
    send(QEvent::MouseMove, from + delta, Qt::NoButton, Qt::LeftButton);
    send(QEvent::MouseButtonRelease, from + delta, Qt::LeftButton, Qt::NoButton);
}
