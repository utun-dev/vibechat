/* Общие элементы навигации и окон настроек VibeChat. Вызывать в Qt-потоке.
 * Контуры строятся без системных шрифтов и SVG-плагинов. Цвета задаёт палитра окна. */
#pragma once

#include <QCheckBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QPalette>
#include <QPushButton>
#include <QPainter>
#include <QString>
#include "chat_icons.h"

namespace ChatStyle {
// Включённая рация и статус присутствия. Контраст зависит от фона выбранной темы.
inline QColor live(const QPalette& palette) {
    return palette.window().color().lightness() < 128 ? QColor("#62ddbf") : QColor("#007963");
}

// Точка 9 px с зазором 1,5 px. У кэшируемого аватара зазор прозрачный, у готовой строки — цвета панели.
inline void drawPresence(QPainter& painter, const QRectF& avatar, const QColor& dot, const QColor& rim) {
    const QPointF center = avatar.bottomRight() - QPointF(5.5, 5.5);
    painter.save();
    painter.setRenderHint(QPainter::Antialiasing);
    if (!rim.alpha()) painter.setCompositionMode(QPainter::CompositionMode_Source);
    painter.setPen(Qt::NoPen);
    painter.setBrush(rim); painter.drawEllipse(center, 6, 6);
    painter.setBrush(dot); painter.drawEllipse(center, 4.5, 4.5);
    painter.restore();
}

// Входное изображение уже обрезано до квадрата. У группы скругляем углы, у человека оставляем круг.
enum class AvatarShape { Person, Group };
inline QPixmap avatarPhoto(const QImage& image, int size, AvatarShape shape) {
    QPixmap icon(size * 2, size * 2); icon.fill(Qt::transparent); icon.setDevicePixelRatio(2);
    QPainter paint(&icon);
    paint.setRenderHint(QPainter::Antialiasing); paint.setRenderHint(QPainter::SmoothPixmapTransform);
    const qreal radius = size * (shape == AvatarShape::Group ? 0.27 : 0.5);
    QPainterPath edge; edge.addRoundedRect(QRectF(0, 0, size, size), radius, radius); paint.setClipPath(edge);
    paint.drawImage(QRect(0, 0, size, size), image);
    return icon;
}

// Переключатель сохраняет фокус, клавиатуру и доступность QCheckBox. Активна вся строка.
class Switch final : public QCheckBox {
public:
    Switch(const QString& text, QWidget* parent) : QCheckBox(text, parent) {
        setCursor(Qt::PointingHandCursor);
        setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
    }
    QSize sizeHint() const override {
        return QSize(fontMetrics().horizontalAdvance(text()) + 56, qMax(29, fontMetrics().height() + 8));
    }
    QSize minimumSizeHint() const override { return QSize(94, sizeHint().height()); }
    bool hasHeightForWidth() const override { return true; }
    int heightForWidth(int width) const override {
        const QRect bounds(0, 0, qMax(1, width - 56), 4096);
        return qMax(29, fontMetrics().boundingRect(bounds, Qt::TextWordWrap, text()).height() + 8);
    }

protected:
    bool hitButton(const QPoint& pos) const override { return rect().contains(pos); }
    void paintEvent(QPaintEvent*) override {
        QPainter p(this); p.setRenderHint(QPainter::Antialiasing);
        const auto colors = palette();
        p.setPen(colors.color(QPalette::WindowText));
        p.drawText(rect().adjusted(2, 0, -50, 0), Qt::AlignVCenter | Qt::TextWordWrap, text());
        if (!isEnabled()) p.setOpacity(0.55);
        const QRectF track(width() - 39, height() / 2.0 - 10, 36, 20);
        p.setPen(Qt::NoPen); p.setBrush(isChecked() ? colors.highlight() : colors.mid());
        p.drawRoundedRect(track, 10, 10);
        p.setBrush(isChecked() ? colors.highlightedText() : colors.text());
        p.drawEllipse(QPointF(track.left() + (isChecked() ? 26 : 10), track.center().y()), 7, 7);
        if (hasFocus()) {
            p.setBrush(Qt::NoBrush); p.setPen(colors.color(QPalette::Link));
            p.drawRoundedRect(track.adjusted(-2, -2, 2, 2), 12, 12);
        }
    }
};

/* Общий стиль полей, разделов и кнопок диалогов. primary/danger — свойства кнопок. */
// Вторичные действия у фотографии профиля и группы.
inline void photoActions(QPushButton* upload, QPushButton* remove) {
    upload->setIcon(icon(Camera, upload->palette().link().color(), 16));
    upload->setProperty("settingsRole", "photo");
    remove->setProperty("settingsRole", "removePhoto");
    for (auto* action : {upload, remove}) {
        action->setFlat(true);
        action->setAutoDefault(false);
        action->setCursor(Qt::PointingHandCursor);
    }
}

// Стрелка остаётся внутри кликабельной строки, в том числе при изменении ширины.
inline void addChevron(QPushButton* button, QHBoxLayout* row) {
    auto* arrow = new QLabel(button);
    arrow->setPixmap(icon(Next, button->palette().color(QPalette::PlaceholderText), 16).pixmap(16, 16));
    arrow->setAttribute(Qt::WA_TransparentForMouseEvents);
    row->addStretch();
    row->addWidget(arrow);
    button->setCursor(Qt::PointingHandCursor);
    button->setAutoDefault(false);
}

inline QString settingsStyle() {
    return QStringLiteral(
        "QPushButton { border: 1px solid palette(mid); background: palette(button); border-radius: 9px; padding: 8px 12px; }"
        "QPushButton:hover { background: palette(light); }"
        "QPushButton:focus, QLineEdit:focus, QComboBox:focus { border-color: palette(link); }"
        "QPushButton:checked { background: palette(midlight); color: palette(link); border-color: palette(link); }"
        "QPushButton:flat { border: none; background: transparent; }"
        "QPushButton[settingsRole=photo], QPushButton[settingsRole=removePhoto] { padding: 3px 4px; color: palette(placeholder-text); }"
        "QPushButton[settingsRole=photo]:enabled { color: palette(link); }"
        "QPushButton[settingsRole=removePhoto] { border-radius: 0; border-left: 1px solid palette(mid); padding-left: 10px; }"
        "QPushButton[settingsRole=navigate] { text-align: left; padding: 12px 24px 12px 0; background: transparent;"
        " border: none; border-bottom: 1px solid palette(mid); border-radius: 0; }"
        "QPushButton:flat:hover, QPushButton[settingsRole=navigate]:hover, QPushButton:flat:focus,"
        " QPushButton[settingsRole=navigate]:focus { background: palette(light); }"
        "QWidget#settingsTabs { background: palette(button); border-radius: 10px; }"
        "#settingsTabs QPushButton { background: transparent; border: none; padding: 8px; color: palette(placeholder-text); border-radius: 7px; }"
        "#settingsTabs QPushButton:hover { background: palette(light); }"
        "#settingsTabs QPushButton:checked { background: palette(midlight); color: palette(link); }"
        "QWidget#settingsSidebar { background: palette(button); }"
        "QWidget#advancedTitle { border-bottom: 1px solid palette(mid); }"
        "QPushButton[primary=true] { background: palette(highlight); color: palette(highlighted-text); border: none; font-weight: 600; }"
        "QPushButton[primary=true]:disabled { background: palette(mid); color: palette(placeholder-text); }"
        "QPushButton[danger=true] { color: palette(bright-text); border: none; background: transparent; }"
        "QLineEdit, QComboBox, QSpinBox, QDoubleSpinBox { background: palette(alternate-base); color: palette(text);"
        " min-height: 23px; padding: 5px 9px; border: 1px solid palette(mid); border-radius: 8px; }"
        "QComboBox { padding-right: 25px; }"
        "QComboBox::drop-down { border: none; width: 25px; }"
        "QComboBox::down-arrow { image: url(:/icons/chevron-down.xpm); width: 10px; height: 6px; }"
        "QAbstractSpinBox QLineEdit, QComboBox QLineEdit { min-height: 0; padding: 0; border: none; }"
        "QCheckBox { min-height: 25px; spacing: 9px; }"
        "QLabel[settingsRole=hint] { color: palette(placeholder-text); }"
        "QLabel[settingsRole=heading] { color: palette(link); font-weight: 600; padding-top: 9px; }"
        "QToolButton[settingsRole=details] { border: none; padding: 6px 0; color: palette(link); }");
}
}
