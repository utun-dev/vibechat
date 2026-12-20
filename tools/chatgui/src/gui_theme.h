/* Три палитры GUI: applyGuiTheme вызывается в Qt-потоке при запуске и после Save.
 * Виджеты наследуют палитру приложения; растровые значки обновляются по PaletteChange. */
#pragma once

#include <QApplication>
#include <QPalette>
#include <QString>
#include "../../../lib/debug_config.h"

/* Север (dark), Графит (graphite) и Облака (light). Неизвестная тема получает палитру Севера. */
inline QPalette guiThemePalette(const QString& theme) {
    const bool light = theme == QStringLiteral("light"), graphite = theme == QStringLiteral("graphite");
    QPalette p;
    auto color = [&](QPalette::ColorRole role, QRgb north, QRgb mint, QRgb cloud) {
        p.setColor(role, QColor::fromRgb(light ? cloud : graphite ? mint : north));
    };
    color(QPalette::Window,          0x171e2b, 0x1b1e20, 0xffffff);
    color(QPalette::WindowText,      0xf0f4fc, 0xedf3f3, 0x162741);
    color(QPalette::Base,            0x101622, 0x111416, 0xf5f8fc);
    color(QPalette::AlternateBase,   0x222c3c, 0x282e30, 0xeaf1fa);
    color(QPalette::Button,          0x222c3c, 0x282e30, 0xf0f4fa);
    color(QPalette::Light,           0x303d52, 0x344043, 0xe3edfb);
    color(QPalette::Midlight,        0x273f68, 0x204540, 0xdfeeff);
    color(QPalette::Mid,             0x344055, 0x394244, 0xd4dfec);
    color(QPalette::Dark,            0x101622, 0x111416, 0xc3cfdd);
    color(QPalette::Shadow,          0x080c14, 0x070b0c, 0xb7c5d6);
    color(QPalette::BrightText,      0xff989f, 0xff989f, 0xb12240);
    color(QPalette::Link,            0x88b9ff, 0x65e1ba, 0x215fc5);
    color(QPalette::LinkVisited,     0xc7aeff, 0xc7aeff, 0x7646ae);
    color(QPalette::Highlight,       0x2464cf, 0x65e1ba, 0x2865cd);
    color(QPalette::HighlightedText, 0xffffff, 0x0c3028, 0xffffff);
    color(QPalette::PlaceholderText, 0xafbed4, 0xacb9bc, 0x4c617b);
    p.setColor(QPalette::ToolTipBase, p.color(QPalette::Window));
    for (auto role : {QPalette::ToolTipText, QPalette::Text, QPalette::ButtonText}) p.setColor(role, p.color(QPalette::WindowText));
    for (auto role : {QPalette::WindowText, QPalette::Text, QPalette::ButtonText})
        p.setColor(QPalette::Disabled, role, light ? QColor("#576984") : QColor("#96a4b9"));
    return p;
}

/* Второстепенный текст, включая подписи на выделенных строках; palette — палитра рисуемого виджета. */
inline QColor guiSecondaryText(const QPalette& palette, bool selected = false) {
    return palette.color(selected ? QPalette::HighlightedText : QPalette::PlaceholderText);
}

/* Устанавливает палитру всему приложению; неизвестная тема логируется и заменяется на dark. */
inline void applyGuiTheme(const QString& theme) {
    const bool valid = theme == "dark" || theme == "graphite" || theme == "light";
    if (!valid) DEBUG_WARN(DEBUG_CATEGORY_CONFIG, "GUI theme: invalid preference=%s; using dark", qPrintable(theme));
    const QPalette palette = guiThemePalette(theme);
    // Цвета подсказок задаём явно: tooltip-роли доступны не во всех версиях QSS Qt.
    const QString sheet = QStringLiteral(
        "QMenu { background: palette(window); color: palette(window-text); border: 1px solid palette(mid); padding: 6px; }"
        "QMenu::item { padding: 8px 21px 8px 23px; border-radius: 6px; }"
        "QMenu::icon { padding-left: 8px; }"
        "QMenu::item:selected { background: palette(midlight); color: palette(window-text); }"
        "QMenu::item:disabled { color: palette(placeholder-text); }"
        "QMenu::separator { height: 1px; margin: 4px 8px; background: palette(mid); }"
        "QToolTip { color: %1; background: %2; border: 1px solid %3; }"
        "QFrame[frameShape=\"4\"] { border: none; background: palette(mid); min-height: 1px; max-height: 1px; }"
        "QFrame[frameShape=\"5\"] { border: none; background: palette(mid); min-width: 1px; max-width: 1px; }")
        .arg(palette.color(QPalette::ToolTipText).name(), palette.color(QPalette::ToolTipBase).name(), palette.mid().color().name());
    if (qApp->styleSheet() == sheet && QApplication::palette().window().color() == palette.window().color()) {
        DEBUG_DEBUG(DEBUG_CATEGORY_CONFIG, "GUI theme unchanged: theme=%s", qPrintable(theme));
        return;
    }
    // Пересчитываем palette(...) в локальных QSS, чтобы уже открытые поля получили новый фон.
    QApplication::setPalette(palette);
    qApp->setStyleSheet(sheet);
    DEBUG_INFO(DEBUG_CATEGORY_CONFIG, "GUI theme applied: theme=%s window=%s base=%s text=%s secondary=%s highlight=%s tooltip=%s/%s",
        valid ? qPrintable(theme) : "dark", qPrintable(palette.window().color().name()),
        qPrintable(palette.base().color().name()), qPrintable(palette.text().color().name()),
        qPrintable(guiSecondaryText(palette).name()), qPrintable(palette.highlight().color().name()),
        qPrintable(palette.color(QPalette::ToolTipText).name()), qPrintable(palette.color(QPalette::ToolTipBase).name()));
}
