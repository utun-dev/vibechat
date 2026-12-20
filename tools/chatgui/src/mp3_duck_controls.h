/* Две общие для desktop-плееров шкалы. Применяют значения при движении, сохраняют после отпускания. */
#pragma once

#include "../../cgathui_common/mp3/mp3_network_sink.h"
#include "mp3_mouse_slider.h"

#include <QCoreApplication>
#include <QGridLayout>
#include <QLabel>
#include <QLocale>
#include <algorithm>
#include <utility>

class Mp3DuckControls final : public QWidget {
    Q_DECLARE_TR_FUNCTIONS(Mp3DuckControls)
public:
    using Changed = std::function<void(int db, int holdMs)>;
    static constexpr int HoldStepMs = 100;

    // Начальные значения уже проверены. Изменения от мыши, колеса и клавиатуры не требуют перезапуска плеера.
    Mp3DuckControls(QWidget* parent, const QString& prefix, int db, int holdMs, Changed apply, Changed save)
        : QWidget(parent), m_savedDb(db), m_savedHoldStep(holdStep(holdMs)), m_save(std::move(save)) {
        auto* grid = new QGridLayout(this); grid->setContentsMargins(0, 0, 0, 0); grid->setVerticalSpacing(2);
        grid->setColumnStretch(1, 1);
        auto add = [&](int row, const QString& name, const QString& title, int max, int value, QLabel*& readout) {
            auto* slider = new Mp3MouseSlider(this); slider->setObjectName(prefix + name);
            slider->setRange(0, max); slider->setValue(value); slider->setMinimumHeight(Mp3VolumeHitHeight);
            slider->setMinimumWidth(100);
            slider->setFocusPolicy(Qt::TabFocus); slider->setAccessibleName(title);
            slider->setPageStep(5);
            auto* caption = new QLabel(title, this); caption->setBuddy(slider);
            readout = new QLabel(this); readout->setObjectName(prefix + name + QStringLiteral("Value"));
            readout->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
            grid->addWidget(caption, row, 0); grid->addWidget(slider, row, 1); grid->addWidget(readout, row, 2);
            return slider;
        };
        m_depth = add(0, QStringLiteral("Db"), tr("Attenuate on stream VAD"), Mp3NetworkAudio::MaxDuckDb, db, m_depthValue);
        m_hold = add(1, QStringLiteral("Hold"), tr("Hold after speech"), Mp3NetworkAudio::MaxDuckHoldMs / HoldStepMs,
                     m_savedHoldStep, m_holdValue);
        const auto font = m_depthValue->fontMetrics();
        grid->setColumnMinimumWidth(2, std::max({font.horizontalAdvance(depthText(0)), font.horizontalAdvance(depthText(m_depth->maximum())),
                                                font.horizontalAdvance(holdText(m_hold->maximum()))}));
        updateReadouts();
        auto changed = [this, apply = std::move(apply)] {
            updateReadouts();
            apply(m_depth->value(), m_hold->value() * HoldStepMs);
            if (!m_depth->isSliderDown() && !m_hold->isSliderDown()) this->save();
        };
        for (auto* slider : {m_depth, m_hold}) {
            connect(slider, &QSlider::valueChanged, this, changed);
            connect(slider, &QSlider::sliderReleased, this, [this] { this->save(); });
        }
    }

    bool isSlider(const QObject* object) const { return object == m_depth || object == m_hold; } // Для маршрутизации горячих клавиш.

    // Положение ползунка для проверенных миллисекунд, округлённое до ближайшего шага.
    static int holdStep(int holdMs) { return (holdMs + HoldStepMs / 2) / HoldStepMs; }

private:
    static QString depthText(int db) { return db ? tr("%1 dB").arg(db) : tr("Off"); }

    static QString holdText(int step) { return tr("%1 s").arg(QLocale().toString(step / 10.0, 'f', 1)); }

    void updateReadouts() {
        m_depthValue->setText(depthText(m_depth->value()));
        m_holdValue->setText(holdText(m_hold->value()));
        m_depth->setToolTip(m_depthValue->text()); m_hold->setToolTip(m_holdValue->text());
    }

    void save() {
        const int db = m_depth->value(), hold = m_hold->value();
        if (db == m_savedDb && hold == m_savedHoldStep) return;
        m_savedDb = db; m_savedHoldStep = hold;
        m_save(db, hold * HoldStepMs);
    }

    QSlider *m_depth = nullptr, *m_hold = nullptr;
    QLabel *m_depthValue = nullptr, *m_holdValue = nullptr;
    int m_savedDb, m_savedHoldStep; // Последние переданные на сохранение значения.
    Changed m_save;
};
