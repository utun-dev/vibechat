/* Общие нейтральные карточки окон трансляции. Рендерер видео не обрезается и не перекрашивается. */
#pragma once

#include <QFont>
#include <QLabel>
#include <QPainter>

namespace StreamWindowStyle {
inline constexpr int Radius = 7; // Радиус карточек в логических пикселях.
inline constexpr int Inset = 3; // Рамка вокруг отдельной, в том числе нативной, поверхности видео.

// Контур чуть контрастнее окна в текущей теме, без отдельной цветовой схемы.
inline QColor edge(const QPalette& palette) {
    const QColor base = palette.window().color(), ink = palette.windowText().color();
    const auto mix = [](int from, int to) { return (from * 84 + to * 16 + 50) / 100; };
    return {mix(base.red(), ink.red()), mix(base.green(), ink.green()), mix(base.blue(), ink.blue())};
}

// Заголовок использует системную гарнитуру и размер шрифта владельца.
inline void heading(QLabel* label, QFont font) {
    font.setBold(true);
    label->setFont(font);
}

class Card : public QWidget {
public:
    explicit Card(QWidget* parent, QPalette::ColorRole background = QPalette::Button)
        : QWidget(parent), m_background(background) {}

    // Убрать рамку при переходе поверхности в fullscreen или показе маленькой плитки.
    void setDecorated(bool decorated) { if (m_decorated != decorated) { m_decorated = decorated; update(); } }
protected:
    void paintEvent(QPaintEvent*) override {
        if (!m_decorated) return;
        QPainter painter(this); painter.setRenderHint(QPainter::Antialiasing);
        painter.setBrush(palette().brush(m_background)); painter.setPen(edge(palette()));
        painter.drawRoundedRect(QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5), Radius, Radius);
    }
private:
    QPalette::ColorRole m_background; // Цвет внутри карточки: кнопки/панель или фон окаймления видео.
    bool m_decorated = true;
};
}
