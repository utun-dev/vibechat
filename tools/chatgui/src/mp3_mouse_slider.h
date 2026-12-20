/* Горизонтальная шкала MP3: левая кнопка сразу выбирает позицию, перетаскивание обновляет её до отпускания. */
#pragma once

#include <QMouseEvent>
#include <QSlider>
#include <QStyleOptionSlider>
#include <QWheelEvent>
#include <algorithm>
#include <functional>

inline constexpr int Mp3VolumeHitHeight = 24;

class Mp3MouseSlider final : public QSlider {
public:
    explicit Mp3MouseSlider(QWidget* parent) : QSlider(Qt::Horizontal, parent) {}
    std::function<void(int)> scrubTo;
    std::function<void(int)> wheelSteps; // Число щелчков, только если шкала обрабатывает колесо сама.

protected:
    bool event(QEvent* event) override {
        if (event->type() == QEvent::Hide || event->type() == QEvent::EnabledChange) m_wheelRemainder = 0;
        if (isSliderDown() && (event->type() == QEvent::Hide || event->type() == QEvent::UngrabMouse)) setSliderDown(false);
        return QSlider::event(event);
    }

    void mousePressEvent(QMouseEvent* event) override {
        if (event->button() != Qt::LeftButton) { event->ignore(); return; }
        m_wheelRemainder = 0;
        setSliderDown(true);
        setFromMouse(event, true);
        event->accept();
    }

    void mouseMoveEvent(QMouseEvent* event) override {
        if (!isSliderDown() || !(event->buttons() & Qt::LeftButton)) { event->ignore(); return; }
        setFromMouse(event, false);
        event->accept();
    }

    void mouseReleaseEvent(QMouseEvent* event) override {
        if (!isSliderDown() || event->button() != Qt::LeftButton) { event->ignore(); return; }
        setFromMouse(event, false);
        setSliderDown(false);
        event->accept();
    }

    void wheelEvent(QWheelEvent* event) override {
        if (!wheelSteps) { QSlider::wheelEvent(event); return; }
        const int angle = event->angleDelta().y();
        if (!angle) { event->ignore(); return; }
        event->accept();
        if (isSliderDown()) return;
        constexpr int AnglePerStep = 120; // Угловой delta Qt за один щелчок. Точные колёса могут прислать части щелчка.
        const auto total = qint64(m_wheelRemainder) + angle;
        m_wheelRemainder = int(total % AnglePerStep);
        if (const int clicks = int(total / AnglePerStep)) wheelSteps(clicks);
    }

private:
    int m_wheelRemainder = 0;

    void setFromMouse(QMouseEvent* event, bool force) {
        QStyleOptionSlider opt; initStyleOption(&opt);
        const auto groove = style()->subControlRect(QStyle::CC_Slider, &opt, QStyle::SC_SliderGroove, this);
        const auto handle = style()->subControlRect(QStyle::CC_Slider, &opt, QStyle::SC_SliderHandle, this);
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
        const int x = qRound(event->position().x());
#else
        const int x = event->pos().x();
#endif
        const int value = QStyle::sliderValueFromPosition(minimum(), maximum(), x - groove.left() - handle.width() / 2,
            std::max(1, groove.width() - handle.width()), opt.upsideDown);
        if (!force && value == sliderPosition()) return;
        setSliderPosition(value);
        if (scrubTo) scrubTo(value);
    }
};
