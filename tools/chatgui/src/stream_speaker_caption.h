/* Номер сверху и имя снизу, в 4 px от края видео. Маска по контуру букв сохраняет
 * изображение между ними даже у отдельной нативной EGL/DXGI поверхности. */
#pragma once
#include <QEvent>
#include <QPainter>
#include <QPainterPath>
#include <QRegion>
#include <QWidget>

class StreamSpeakerCaption final : public QWidget {
public:
    explicit StreamSpeakerCaption(QWidget* surface) : QWidget(surface) {
        setObjectName(QStringLiteral("streamSpeakerCaption"));
        setAttribute(Qt::WA_TransparentForMouseEvents);
        setAttribute(Qt::WA_DontCreateNativeAncestors);
        if (surface->internalWinId()) setAttribute(Qt::WA_NativeWindow);
        surface->installEventFilter(this);
    }

    // Пустой номер/имя убирает соответствующую надпись.
    void setCaption(QString number, QString name) {
        if (number == m_number && name == m_name && size() == parentWidget()->size()) return;
        m_number = std::move(number); m_name = std::move(name);
        rebuild();
    }
protected:
    bool eventFilter(QObject* object, QEvent* event) override {
        if (object == parentWidget()) {
            if (event->type() == QEvent::Resize && !isHidden()) rebuild();
            if (event->type() == QEvent::WinIdChange && parentWidget()->internalWinId()) setAttribute(Qt::WA_NativeWindow);
        }
        return false;
    }
    void paintEvent(QPaintEvent*) override {
        QPainter p(this); p.setRenderHint(QPainter::Antialiasing);
        p.setPen(QPen(Qt::black, 2, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
        p.setBrush(Qt::white); p.drawPath(m_letters);
        p.fillPath(m_letters, Qt::white); // Внешний 1 px обводки остаётся чёрным.
    }
private:
    void rebuild() {
        setGeometry(parentWidget()->rect());
        QFont face = font(); face.setPixelSize(18); face.setWeight(QFont::DemiBold);
        const QFontMetrics fm(face);
        m_letters = {};
        auto add = [&](const QString& label, bool bottom) {
            const auto clipped = fm.elidedText(label, Qt::ElideRight, qMax(0, width() - 8));
            QPainterPath path; path.addText(0, 0, face, clipped);
            const auto bounds = path.boundingRect();
            path.translate(4 - bounds.left(), bottom ? height() - 4 - bounds.bottom() : 4 - bounds.top());
            m_letters.addPath(path);
        };
        if (!m_number.isEmpty()) add(m_number, false);
        if (!m_name.isEmpty()) add(m_name, true);
        QPainterPathStroker stroke; stroke.setWidth(2);
        const auto shape = m_letters.united(stroke.createStroke(m_letters));
        QRegion mask;
        for (const auto& polygon : shape.toFillPolygons()) mask |= QRegion(polygon.toPolygon());
        setMask(mask); setVisible(!mask.isEmpty()); raise(); update();
    }
    QString m_number, m_name;
    QPainterPath m_letters;
};
