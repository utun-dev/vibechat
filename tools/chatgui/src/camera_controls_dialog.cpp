#include "camera_controls_dialog.h"
#include "stream_publish_engine.h"
#include "video_capture.h"
#include <QCheckBox>
#include <QComboBox>
#include <QCoreApplication>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QLocale>
#include <QPointer>
#include <QScrollArea>
#include <QScrollBar>
#include <QSlider>
#include <QVBoxLayout>
#include <algorithm>
#include <cmath>
#include <limits>

namespace {
QString text(const char* label) { return QCoreApplication::translate("ChatGui", label); }
QString label(const QString& name) { return text(name.toUtf8().constData()); }

QString displayValue(const CameraControl& control, qint32 value) {
    if (control.unit == CameraControlUnit::Native) return QLocale().toString(value);
    const double seconds = control.unit == CameraControlUnit::Exposure100us ? value / 10000.0 : std::ldexp(1.0, value);
    if (seconds >= 1.0) return text("%1 s").arg(QLocale().toString(seconds, 'g', 4));
    return text("%1 ms").arg(QLocale().toString(seconds * 1000, 'g', 4));
}
}

CameraControlsDialog::CameraControlsDialog(StreamPublishEngine& engine, const QByteArray& device, const QString& name, QWidget* parent, QWidget* mode)
    : CameraControlsDialog(device, name, parent, mode) {
    bind(engine);
}

CameraControlsDialog::CameraControlsDialog(VideoCapture& camera, const QByteArray& device, const QString& name, QWidget* parent, QWidget* mode)
    : CameraControlsDialog(device, name, parent, mode) {
    bind(camera);
}

CameraControlsDialog::CameraControlsDialog(const QByteArray& device, const QString& name, QWidget* parent, QWidget* mode)
    : QDialog(parent), m_device(device) {
    setAttribute(Qt::WA_DeleteOnClose);
    setObjectName(QStringLiteral("streamCameraControlsDialog"));
    setWindowTitle(text("Camera settings")); resize(470, 380);
    auto* layout = new QVBoxLayout(this);
    auto* heading = new QLabel(name, this); heading->setTextFormat(Qt::PlainText); heading->setWordWrap(true); layout->addWidget(heading);
    if (mode) layout->addWidget(mode);
    m_status = new QLabel(this); m_status->setObjectName(QStringLiteral("streamCameraControlsStatus"));
    m_status->setTextFormat(Qt::PlainText); m_status->setWordWrap(true); layout->addWidget(m_status);
    m_scroll = new QScrollArea(this); m_scroll->setWidgetResizable(true); layout->addWidget(m_scroll, 1);
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Close, this); layout->addWidget(buttons);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::close);
}

template<class Source> void CameraControlsDialog::bind(Source& source) {
    m_send = [this, owner = QPointer<Source>(&source)](quint32 control, qint32 value) -> quint64 {
        return owner && owner->cameraControlsAvailable(m_device) ? owner->requestCameraControls(m_device, control, value) : 0;
    };
    connect(&source, &Source::cameraControlsReceived, this, [this, &source](quint64 request, const CameraControlResult& result) {
        // Публикация и Motion Estimation могут показывать один захват. Worker возвращает последний полный снимок.
        if (request < m_request || !source.cameraControlsAvailable(m_device) || !isVisible()) return;
        m_request = 0; refresh(result);
    });
    connect(&source, &Source::cameraControlsAvailabilityChanged, this, [this] {
        m_request = 0;
        if (isVisible()) request();
    });
    request();
}

void CameraControlsDialog::request(quint32 control, qint32 value) {
    if (m_request) return;
    if (auto* focused = focusWidget()) m_focusedField = focused->objectName();
    m_request = m_send(control, value);
    if (auto* form = m_scroll->widget()) form->setEnabled(false);
    if (m_request) {
        m_status->setText(text(control ? "Applying camera setting…" : "Reading camera settings…")); m_status->show();
    } else {
        m_status->setText(text("Camera controls are unavailable.")); m_status->show();
    }
}

void CameraControlsDialog::refresh(const CameraControlResult& result) {
    auto* fields = new QWidget;
    auto* form = new QFormLayout(fields);
    for (const auto& control : result.controls) {
        const auto title = label(control.label);
        auto* caption = new QLabel(title, fields); caption->setTextFormat(Qt::PlainText);
        const auto edit = [this, controlId = control.id, before = control.value](qint32 value) {
            if (value != before) request(controlId, value);
        };
        const auto object = QStringLiteral("cameraControl_%1").arg(control.id);
        if (control.kind == CameraControlKind::Toggle) {
            auto* box = new QCheckBox(fields); box->setObjectName(object); box->setAccessibleName(title);
            box->setChecked(control.value != 0); box->setEnabled(control.writable);
            connect(box, &QCheckBox::toggled, this, [edit](bool checked) { edit(checked ? 1 : 0); });
            caption->setBuddy(box); form->addRow(caption, box);
        } else if (control.kind == CameraControlKind::Choice) {
            auto* menu = new QComboBox(fields); menu->setObjectName(object); menu->setAccessibleName(title);
            for (const auto& entry : control.choices) menu->addItem(label(entry.label), entry.value);
            menu->setCurrentIndex(menu->findData(control.value)); menu->setEnabled(control.writable);
            connect(menu, &QComboBox::activated, this, [menu, edit](int index) { edit(menu->itemData(index).toInt()); });
            caption->setBuddy(menu); form->addRow(caption, menu);
        } else {
            auto* row = new QWidget(fields);
            auto* layout = new QHBoxLayout(row); layout->setContentsMargins(0, 0, 0, 0);
            auto* number = new QLabel(displayValue(control, control.value), row);
            const qint64 steps = (qint64(control.maximum) - control.minimum) / control.step;
            if (steps > 0) {
                auto* slider = new QSlider(Qt::Horizontal, row); slider->setObjectName(object); slider->setAccessibleName(title);
                auto valueAt = [min = control.minimum, step = control.step](int index) { return qint32(min + qint64(step) * index); };
                slider->setRange(0, int(std::min<qint64>(steps, std::numeric_limits<int>::max())));
                slider->setValue(int(std::clamp<qint64>((qint64(control.value) - control.minimum) / control.step, 0, slider->maximum())));
                slider->setEnabled(control.writable && steps <= std::numeric_limits<int>::max());
                caption->setBuddy(slider);
                slider->setToolTip(QStringLiteral("%1 – %2").arg(displayValue(control, control.minimum), displayValue(control, control.maximum)));
                layout->addWidget(slider, 1);
                connect(slider, &QSlider::valueChanged, this, [slider, number, valueAt, control, edit](int index) {
                    const qint32 value = valueAt(index);
                    number->setText(displayValue(control, value));
                    if (!slider->isSliderDown()) edit(value);
                });
                connect(slider, &QSlider::sliderReleased, this, [slider, valueAt, edit] { edit(valueAt(slider->value())); });
            }
            layout->addWidget(number);
            form->addRow(caption, row);
        }
    }
    auto* bar = m_scroll->verticalScrollBar(); const int position = bar->value();
    m_scroll->setWidget(fields); bar->setValue(position);
    if (!m_focusedField.isEmpty()) {
        auto* next = fields->findChild<QWidget*>(m_focusedField);
        if (next && next->isEnabled()) next->setFocus(Qt::OtherFocusReason);
        m_focusedField.clear();
    }
    if (!result.error.isEmpty()) m_status->setText(text("Camera settings: %1").arg(label(result.error)));
    else m_status->setText(result.controls.isEmpty() ? text("This camera does not expose adjustable settings.") : QString());
    m_status->setVisible(!m_status->text().isEmpty());
}
