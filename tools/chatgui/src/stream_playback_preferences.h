/* Общая настройка просмотра: автоматический режим зависит от источника, явный выбор действует на все плееры.
 * GUI владеет переключателями и сохраняет выбор через ui_state; workers читают atomic. */
#pragma once
#include <QCoreApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QPainter>
#include <QPointer>
#include <QStyle>
#include <QStyleOptionFocusRect>
#include <QSignalBlocker>
#include <vector>
#include <atomic>
#include <functional>
#include "../transport/gui_bridge.h"
#include "../../../lib/debug_config.h"
enum class StreamPlaybackPreference { Automatic = -1, LowGlitches = 0, LowLatency = 1 }; // Значения ui_state.
inline std::function<bool(StreamPlaybackPreference)> streamModeSave; // Устанавливается владельцем профиля, GUI-поток.
inline std::atomic<StreamPlaybackPreference> streamPlaybackPreference{StreamPlaybackPreference::Automatic};
inline std::atomic<unsigned> streamPlaybackExtraMs{0}; // Запас видео на время работы приложения.
inline constexpr unsigned streamPlaybackDefaultAudioExtraMs = 0;
inline std::atomic<unsigned> streamPlaybackAudioExtraMs{streamPlaybackDefaultAudioExtraMs};
inline unsigned streamPlaybackAudioTargetMs() { return streamPlaybackExtraMs.load() + streamPlaybackAudioExtraMs.load(); }

// Возвращает рабочий режим плеера по общему выбору и признаку ультранизкой задержки источника.
inline bool streamPlaybackLowLatency(bool ultraLowLatency) {
    const auto preference = streamPlaybackPreference.load();
    return preference == StreamPlaybackPreference::Automatic ? ultraLowLatency : preference == StreamPlaybackPreference::LowLatency;
}

// Тумблер с молнией: положение бегунка и цвет дорожки показывают режим. Клавиатуру и доступность обслуживает QCheckBox.
class StreamLatencySwitch : public QCheckBox {
public:
    StreamLatencySwitch(QWidget* parent, QComboBox* reserve, QComboBox* audioReserve)
        : QCheckBox(QCoreApplication::translate("ChatGui", "Low latency"), parent), m_reserve(reserve), m_audioReserve(audioReserve) {
        setFixedSize(50, 32); setCursor(Qt::PointingHandCursor);
        setObjectName(QStringLiteral("streamLowLatency")); setAccessibleName(text());
        setAccessibleDescription(QCoreApplication::translate("ChatGui", "Off: Low glitches (+0.5 s, 30 s history). Applies to all viewers."));
        setToolTip(text() + QLatin1Char('\n') + accessibleDescription());
    }

    // GUI: после определения формата источника обновляет автоматический режим этой кнопки.
    void setSourceDefault(bool ultraLowLatency) { m_ultraLowLatency = ultraLowLatency; refresh(); }

    void refresh() {
        const QSignalBlocker block(this);
        setChecked(streamPlaybackLowLatency(m_ultraLowLatency));
        if (m_reserve) m_reserve->setEnabled(isChecked());
        if (m_audioReserve) m_audioReserve->setEnabled(isChecked());
    }
protected:
    bool hitButton(const QPoint& point) const override { return rect().contains(point); }

    void paintEvent(QPaintEvent*) override {
        QPainter painter(this); painter.setRenderHint(QPainter::Antialiasing);
        const QRectF track(3, 5, width() - 6, height() - 10);
        const bool on = isChecked();
        painter.setPen(Qt::NoPen); painter.setBrush(on ? palette().highlight() : palette().mid());
        painter.drawRoundedRect(track, track.height() / 2, track.height() / 2);
        const bool right = on != (layoutDirection() == Qt::RightToLeft);
        const QPointF center(right ? track.right() - track.height() / 2 : track.left() + track.height() / 2, track.center().y());
        painter.save(); painter.translate(center);
        painter.setBrush(on ? palette().highlightedText() : palette().window());
        painter.drawEllipse(QPointF(), 9, 9);
        QPolygonF bolt;
        bolt << QPointF(2, -6) << QPointF(-4, 1) << QPointF(-0.5, 1) << QPointF(-2, 6) << QPointF(4, -1) << QPointF(0.5, -1);
        painter.setBrush(on ? palette().highlight() : palette().windowText()); painter.drawPolygon(bolt);
        painter.restore();
        if (hasFocus()) {
            QStyleOptionFocusRect focus; focus.initFrom(this); focus.rect = rect().adjusted(1, 1, -1, -1);
            style()->drawPrimitive(QStyle::PE_FrameFocusRect, &focus, &painter, this);
        }
    }
private:
    bool m_ultraLowLatency = false; // Формат источника для автоматического режима.
    QPointer<QComboBox> m_reserve, m_audioReserve;
};

inline std::vector<QPointer<StreamLatencySwitch>> streamModeButtons; // Переключатели живых плееров, GUI-поток.

// GUI: обновляет общую настройку, переключатели и, при save, запрашивает сохранение в профиле.
inline void streamPlaybackModeChanged(StreamPlaybackPreference preference, bool save = true) {
    streamPlaybackPreference = preference;
    for (auto it = streamModeButtons.begin(); it != streamModeButtons.end();) {
        if (!*it) { it = streamModeButtons.erase(it); continue; }
        (*it)->refresh(); ++it;
    }
    DEBUG_INFO(DEBUG_CATEGORY_STREAM, "viewer policy preference=%d shared=1", static_cast<int>(preference));
    if (save && streamModeSave && !streamModeSave(preference))
        DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "viewer policy persistence request failed preference=%d", static_cast<int>(preference));
}

// Создаёт у parent переключатель. Действие пользователя задаёт явный режим для всех плееров.
inline StreamLatencySwitch* streamPlaybackSwitch(QWidget* parent, QComboBox* reserve = nullptr, QComboBox* audioReserve = nullptr) {
    auto* button = new StreamLatencySwitch(parent, reserve, audioReserve); button->refresh();
    streamModeButtons.push_back(button);
    QObject::connect(button, &QCheckBox::toggled, button, [](bool low) {
        streamPlaybackModeChanged(low ? StreamPlaybackPreference::LowLatency : StreamPlaybackPreference::LowGlitches);
    });
    return button;
}

inline QComboBox* streamPlaybackReserveBox(QWidget* parent, bool audio = false) {
    static std::vector<QPointer<QComboBox>> audioBoxes, videoBoxes;
    auto& boxes = audio ? audioBoxes : videoBoxes;
    auto& setting = audio ? streamPlaybackAudioExtraMs : streamPlaybackExtraMs;
    auto* box = new QComboBox(parent);
    box->setObjectName(audio ? QStringLiteral("streamAudioExtraReserve") : QStringLiteral("streamExtraReserve"));
    box->setAccessibleName(QCoreApplication::translate("ChatGui", audio ? "Extra audio reserve" : "Video reserve"));
    box->setToolTip(box->accessibleName());
    const auto presets = audio ? std::initializer_list<unsigned>{0, 10, 20, 40, 80}
                               : std::initializer_list<unsigned>{0, 5, 10, 25, 50, 100, 200, 400, 800};
    for (unsigned ms : presets)
        box->addItem(QCoreApplication::translate("ChatGui", "%1 ms").arg(ms), ms);
    box->setCurrentIndex(box->findData(setting.load()));
    boxes.push_back(box);
    QObject::connect(box, qOverload<int>(&QComboBox::currentIndexChanged), box, [box, &boxes, &setting, audio](int index) {
        if (index < 0) return;
        const auto ms = box->itemData(index).toUInt();
        setting = ms;
        for (auto it = boxes.begin(); it != boxes.end();) {
            if (!*it) { it = boxes.erase(it); continue; }
            const QSignalBlocker block(it->data());
            (*it)->setCurrentIndex((*it)->findData(ms)); ++it;
        }
        DEBUG_INFO(DEBUG_CATEGORY_STREAM, "viewer reserve changed track=%s selected_ms=%u audio_target_ms=%u shared=1",
                   audio ? "audio" : "video", ms, streamPlaybackAudioTargetMs());
    });
    return box;
}
