/* Общая отрисовка постера в сообщении и при переходе к плееру. Рисование в логических пикселях Qt.
 * Вызывающий задаёт скруглённое отсечение. Все фазы вычисляются из пройденной доли пути, включая возврат. */
#pragma once

#include <QPainter>
#include <QPainterPath>
#include <QCoreApplication>

namespace VideoPreview {
inline qreal smooth(qreal start, qreal end, qreal progress) {
    const auto t = qBound(0., (progress - start) / (end - start), 1.);
    return t * t * (3 - 2 * t);
}

inline QString time(qint64 ms) {
    return QStringLiteral("%1:%2").arg(ms / 60000).arg(ms / 1000 % 60, 2, 10, QLatin1Char('0'));
}

// Время плеера в сотых долях. Усечение оставляет последнюю сотую в своей секунде.
inline QString preciseTime(qint64 ms) {
    return time(ms) + QStringLiteral(".%1").arg(ms / 10 % 100, 2, 10, QLatin1Char('0'));
}

// Значок мини-плеера вписан в квадрат 24×24 с центром center.
inline void pictureInPicture(QPainter& p, QPointF center, QColor ink) {
    p.save();
    p.translate(center);
    p.setBrush(Qt::NoBrush);
    p.setPen(QPen(ink, 1.65, Qt::SolidLine, Qt::RoundCap));
    QPainterPath path;
    path.moveTo(-4, 7); path.lineTo(-8, 7); path.quadTo(-10, 7, -10, 5);
    path.lineTo(-10, -6); path.quadTo(-10, -8, -8, -8);
    path.lineTo(8, -8); path.quadTo(10, -8, 10, -6); path.lineTo(10, -3);
    p.drawPath(path);
    p.drawRoundedRect(QRectF(1, 0, 10, 8), 1.5, 1.5);
    p.restore();
}

inline void triangle(QPainter& p, QPointF center, qreal size, QColor ink) {
    QPainterPath path;
    path.moveTo(-.62, -.88); path.quadTo(-.62, -1.14, -.38, -1);
    path.lineTo(1.09, -.15); path.quadTo(1.35, 0, 1.09, .15); path.lineTo(-.38, 1);
    path.quadTo(-.62, 1.14, -.62, .88); path.closeSubpath();
    p.save();
    p.translate(center); p.scale(size, size);
    p.fillPath(path, ink);
    p.restore();
}

// Размер после поворота из контейнера. Размеры декодера и кадров индекса остаются исходными.
inline QSizeF displaySize(QSizeF source, int rotation) {
    if (source.isEmpty() || rotation == 0 || rotation == 180) return source;
    if (rotation == 90 || rotation == 270) return source.transposed();
    return QTransform().rotate(rotation).mapRect(QRectF(QPointF(), source)).size();
}

// Рамка миниатюры над шкалой seek. cursor — положение мыши по X в координатах панели.
// window — размер окна плеера. Вписываем повёрнутый кадр в половину ширины и высоты, оставляя отступ над шкалой.
inline QRectF seekRect(QSizeF source, int rotation, QRectF seek, qreal cursor, QSizeF window) {
    const auto limit = QSizeF(385., 217.5).boundedTo(window * .5).boundedTo(QSizeF(seek.width(), seek.top() - 14.));
    if (source.isEmpty() || limit.isEmpty()) return {};
    const auto size = displaySize(source, rotation).scaled(limit, Qt::KeepAspectRatio);
    const auto x = qBound(seek.left(), cursor - size.width() / 2, seek.right() - size.width());
    return QRectF(QPointF(x, seek.top() - 7 - size.height()), size);
}

// target — место всего изображения после поворота. Поворачиваем при выводе без копирования кадров на CPU.
inline void frame(QPainter& p, QRectF target, const QImage& image, int rotation) {
    if (image.isNull() || !target.isValid()) return;
    if (!rotation) { p.drawImage(target, image); return; }
    const auto size = displaySize(image.size(), rotation);
    p.save();
    p.translate(target.center());
    p.scale(target.width() / size.width(), target.height() / size.height());
    p.rotate(rotation);
    p.drawImage(QPointF(-image.width() * .5, -image.height() * .5), image);
    p.restore();
}

// Полный постер в координатах карточки. Обрезку по её краям задаёт общий скруглённый clip.
inline QRectF posterRect(QRectF box, const QImage& image) {
    if (!box.isValid() || image.isNull()) return {};
    QRectF picture(QPointF(), QSizeF(image.size()).scaled(box.size(), Qt::KeepAspectRatioByExpanding));
    picture.moveCenter(box.center());
    return picture;
}

inline void badges(QPainter& p, QRectF rect, qint64 duration, qreal progress, bool hovered = false) {
    if (progress >= .66) return;
    const auto fade = smooth(0, .66, progress);
    qreal r = qMin(28., rect.height() / 2 - 4) * (1 + .13 * fade);
    p.save();
    p.setOpacity(p.opacity() * (1 - fade));
    p.setBrush(QColor(9, 18, 35, hovered ? 158 : 120));
    p.setPen(QPen(QColor(255, 255, 255, 101), 1));
    p.drawEllipse(rect.center(), r, r);
    triangle(p, rect.center(), r * .36, Qt::white);
    p.restore();
    if (duration <= 0 || progress >= .44) return;
    p.save();
    p.setOpacity(p.opacity() * (1 - smooth(0, .44, progress)));
    auto font = p.font(); font.setPixelSize(12); font.setWeight(QFont::DemiBold); p.setFont(font);
    const QString label = time(duration);
    const auto width = p.fontMetrics().horizontalAdvance(label) + 18;
    const QRectF box(rect.right() - 11 - width, rect.bottom() - 34, width, 23);
    p.setPen(Qt::NoPen);
    p.setBrush(QColor(4, 10, 23, 140));
    p.drawRoundedRect(box, 7, 7);
    p.setPen(Qt::white);
    p.drawText(box, Qt::AlignCenter, label);
    p.restore();
}

inline void mount(QPainter& p, const QRectF& rect, const QPalette& palette, qreal progress) {
    const QColor accent = palette.link().color();
    const bool light = palette.window().color().lightness() > 150;
    const QColor base(light ? "#e7eff8" : accent.green() > accent.blue() ? "#121c20" : "#101e31");
    auto tint = [accent](int alpha) { QColor c = accent; c.setAlpha(alpha); return c; };
    p.fillRect(rect, base);
    p.save();
    p.setOpacity(smooth(0, .27, progress));
    QLinearGradient glow(rect.topLeft(), rect.bottomRight());
    glow.setColorAt(0, tint(19)); glow.setColorAt(.52, tint(3)); glow.setColorAt(1, tint(24));
    p.fillRect(rect, glow);
    QLinearGradient edge(rect.topLeft(), rect.bottomRight());
    edge.setColorAt(0, tint(74)); edge.setColorAt(.48, tint(20)); edge.setColorAt(1, tint(92));
    p.setBrush(Qt::NoBrush);
    for (int i = 1; i < 6; ++i) {
        p.setPen(QPen(QColor(0, 5, 16, (light ? 2 : 5) * (6 - i)), 1.2));
        p.drawRoundedRect(rect.adjusted(i, i, -i, -i), 11 - i, 11 - i);
    }
    p.setPen(QPen(edge, 1)); p.drawRoundedRect(rect.adjusted(.5, .5, -.5, -.5), 11, 11);
    p.setPen(QPen(tint(31), 1)); p.drawRoundedRect(rect.adjusted(6, 6, -6, -6), 6, 6);
    p.setOpacity(.86 * smooth(.3, .84, progress));
    pictureInPicture(p, rect.center() - QPointF(0, 13), accent);
    auto font = p.font(); font.setPixelSize(12); font.setWeight(QFont::Medium); p.setFont(font);
    p.setPen(palette.placeholderText().color());
    p.drawText(rect.translated(0, 16), Qt::AlignCenter, QCoreApplication::translate("ChatGui", "In player"));
    p.restore();
}
} // namespace VideoPreview
