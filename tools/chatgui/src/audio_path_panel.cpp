#include "audio_path_panel.h"
#include "acoustic_latency_test.h"
#include "audio_capture.h"
#include "speex_ns.h"
#include "sound_manager.h"
#include "../db/db_manager.h"
#include "debug_config.h"
extern "C" {
#include "audio_compressor.h"
}
#include <QApplication>
#include <QMouseEvent>
#include <QHelpEvent>
#include <QToolTip>
#include <QPainter>
#include <QPainterPath>
#include <QPaintEvent>
#include <QSpinBox>
#include <QWheelEvent>
#include <cmath>

namespace {
const QColor paper("#202836"), panel("#2d3747"), glass("#111a27"), edge("#445267"), ink("#f2f6ff"), sub("#b6c4d6");
const QColor variation("#ff91ad"); // Размах в скользящем окне на кольцах и шкалах.
const QColor blue("#81baff"), green("#58e1bf"), gold("#ffca78"), violet("#c9a7ff"), accent("#2467d6");
constexpr double pi = 3.141592653589793;
constexpr int gainHeight = 26; // Нижняя часть графика со своей шкалой усиления в дБ.

QString tx(const char* key) { return QCoreApplication::translate("AudioPath", key); }
QString ms(double time) {
    auto n = QString::number(time, 'f', 2);
    while (n.endsWith('0')) n.chop(1);
    if (n.endsWith('.')) n.chop(1);
    return n.replace(".", QLocale().decimalPoint()) + tx(" ms");
}

QColor alpha(QColor color, int a) { color.setAlpha(a); return color; }
void box(QPainter& p, QRectF area, QColor fill, int radius = 7, QColor line = Qt::transparent) {
    p.setBrush(fill); p.setPen(line);
    p.drawRoundedRect(area.adjusted(.5,.5,-.5,-.5), radius, radius);
}

void label(QPainter& p, QRect rect, const QString& text, int size = 12, QColor color = sub, bool bold = false, int align = Qt::AlignLeft) {
    QFont font = QApplication::font();
    font.setPixelSize(size);
    font.setBold(bold);
    p.setFont(font); p.setPen(color);
    while (size > 10 && p.fontMetrics().horizontalAdvance(text) > rect.width()) {
        font.setPixelSize(--size); p.setFont(font);
    }
    p.drawText(rect, align | Qt::AlignVCenter, p.fontMetrics().elidedText(text, Qt::ElideRight, rect.width()));
}

void line(QPainter& p, QPointF a, QPointF b, QColor color, double width = 1) {
    p.setPen(QPen(color, width, Qt::SolidLine, Qt::RoundCap));
    p.drawLine(a,b);
}

// Векторные значки в сетке 24 × 24. Не зависят от наличия плагина SVG в дистрибутиве.
enum Icon { Brand, Chip, Mic, Speaker, Phone, Radio, Power, Clock, Decoder, Mixer, Meter, Pause, Up, Down, Send };
void icon(QPainter& p, Icon symbol, int x, int y, int size, QColor color) {
    p.save(); p.translate(x, y); p.scale(size / 24., size / 24.);
    p.setPen(QPen(color, symbol == Brand ? 2.6 : 1.75, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
    p.setBrush(Qt::NoBrush);
    auto path = [&](std::initializer_list<QPointF> points) { p.drawPolyline(points.begin(), int(points.size())); };
    auto stroke = [&](int x, int y, int a, int b) { p.drawLine(x,y,a,b); };
    switch (symbol) {
    case Brand:
        stroke(3,10,3,14); stroke(7,5,7,19); stroke(12,2,12,22); stroke(17,7,17,17); stroke(21,10,21,14); break;
    case Chip:
        p.drawRoundedRect(4,4,16,16,2,2); p.drawRect(9,9,6,6);
        for (int i : {8,16}) { stroke(1,i,4,i); stroke(20,i,23,i); stroke(i,1,i,4); stroke(i,20,i,23); }
        break;
    case Mic:
        p.drawRoundedRect(9,2,6,13,3,3); p.drawArc(5,5,14,14,180*16,180*16);
        stroke(12,19,12,22); stroke(9,22,15,22); break;
    case Speaker:
        path({{3,9},{7,9},{12,5},{12,19},{7,15},{3,15},{3,9}});
        p.drawArc(6,6,12,12,-42*16,84*16); p.drawArc(2,2,20,20,-42*16,84*16);
        break;
    case Phone: {
        QPainterPath q; q.moveTo(4,3);
        q.lineTo(8,3); q.lineTo(10,8); q.lineTo(7,11); q.quadTo(9,15,13,17);
        q.lineTo(16,14); q.lineTo(21,16); q.lineTo(21,20); q.quadTo(16,23,8,16); q.quadTo(1,9,4,3);
        p.drawPath(q); break;
    }
    case Radio:
        for (int r : {7,11}) for (int angle : {-40,140}) p.drawArc(12-r,12-r,r*2,r*2,angle*16,80*16);
        p.drawEllipse(10,10,4,4); break;
    case Power: stroke(12,2,12,12); p.drawArc(3,3,18,18,128*16,284*16); break;
    case Clock: p.drawEllipse(3,3,18,18); path({{12,7},{12,12},{15,14}}); break;
    case Decoder:
        p.drawRect(3,5,18,14); stroke(7,11,7,13); stroke(10,9,10,15); stroke(14,10,14,14); stroke(17,11,17,13); break;
    case Mixer:
        for (int i = 0; i < 3; ++i) {
            const int a = 5 + i*7, b = i == 0 ? 8 : i == 1 ? 13 : 6;
            stroke(a,3,a,b); p.drawRect(a-2,b,4,4); stroke(a,b+4,a,21);
        }
        break;
    case Meter: path({{2,12},{6,12},{9,3},{14,21},{17,12},{22,12}}); break;
    case Pause: stroke(8,5,8,19); stroke(16,5,16,19); break;
    case Up: path({{6,15},{12,9},{18,15}}); break;
    case Down: path({{6,9},{12,15},{18,9}}); break;
    case Send: path({{21,3},{14,21},{10,14},{3,10},{21,3},{10,14}}); break;
    }
    p.restore();
}

class Picker final : public QComboBox {
public:
    enum Kind { Mode, Rate, Input, Output, Run };
    Picker(QWidget* parent, Kind kind, const QString& name) : QComboBox(parent), kind(kind) {
        setAccessibleName(name); setCursor(Qt::PointingHandCursor);
        setSizeAdjustPolicy(AdjustToMinimumContentsLengthWithIcon);
        setStyleSheet("QComboBox {padding:0px; margin:0px; border:none; min-width:0px; min-height:0px;}"
                      "QAbstractItemView {background:#162231;color:#f2f6ff;selection-background-color:#2467d6; padding:4px;}");
        connect(this, &QComboBox::currentTextChanged, this, [this](const QString& name) { setToolTip(name); });
    }
private:
    Kind kind;
    void wheelEvent(QWheelEvent* e) override { if (hasFocus()) QComboBox::wheelEvent(e); else e->ignore(); }
    void paintEvent(QPaintEvent*) override {
        QPainter p(this); p.setRenderHint(QPainter::Antialiasing);
        if (!isEnabled()) p.setOpacity(.64);
        const bool input = kind == Input;
        const QColor c = input ? blue : green;
        const bool endpoint = input || kind == Output;
        box(p, rect(), endpoint ? glass : kind == Mode ? paper : panel, kind == Mode ? 9 : 5,
            hasFocus() || underMouse() ? blue : kind == Mode ? edge : Qt::transparent);
        const int center = height()/2;
        icon(p, Down, width()-22, center-7, 14, endpoint ? c : sub);
        if (endpoint) {
            icon(p, input ? Mic : Speaker, 7, center-8, 16, c);
            const int title = width() < 153 ? 0 : 79;
            if (title) label(p, {29,0,title,height()}, input ? tx("Microphone") : tx("Speakers"), 13, ink, true);
            QString name = currentText();
            if (currentIndex() == 0) name = tx("Auto");
            label(p,{30+title,0,width()-55-title,height()},name,12,c);
        } else label(p, {10,0,width()-32,height()}, currentText(), 13, kind == Rate ? blue : ink, true);
    }
};

class Switch final : public QCheckBox {
public:
    Switch(QWidget* parent, const QString& name, bool toggle) : QCheckBox(parent), toggle(toggle) {
        setToolTip(name); setAccessibleName(name); setCursor(Qt::PointingHandCursor);
    }
private:
    bool toggle;
    bool hitButton(const QPoint& pos) const override { return rect().contains(pos); }
    void paintEvent(QPaintEvent*) override {
        QPainter p(this); p.setRenderHint(QPainter::Antialiasing);
        const auto active = hasFocus() || underMouse() ? blue : QColor(Qt::transparent);
        if (!toggle) {
            box(p, rect(), isChecked() ? QColor("#223043") : glass, 12, active);
            ::icon(p, Power, (width()-14)/2, (height()-14)/2, 14, isChecked() ? blue : sub);
        } else {
            box(p, {1,4,30,17}, isChecked() ? accent : edge, 9, active);
            p.setBrush(ink); p.setPen(Qt::NoPen); p.drawEllipse(QRectF(isChecked()?15:3,6,13,13));
            label(p, {38,0,width()-38,height()}, accessibleName(), 13, ink);
        }
    }
};

class Slider final : public QSlider {
public:
    enum Style { Fader, Knob, Timeline };
    Slider(QWidget* parent, Style style, const QString& name, QColor color, int low, int high, int step = 1)
        : QSlider(Qt::Horizontal, parent), style(style), color(color) {
        setAccessibleName(name); setToolTip(name); setRange(low,high); setSingleStep(step); setPageStep(step*3);
        setCursor(style == Timeline ? Qt::CrossCursor : style == Knob ? Qt::SizeVerCursor : Qt::PointingHandCursor);
        setFocusPolicy(Qt::StrongFocus);
    }
private:
    Style style;
    QColor color;
    QPoint start;
    int initial = 0;
    void wheelEvent(QWheelEvent* e) override { if (hasFocus()) QSlider::wheelEvent(e); else e->ignore(); }
    void mousePressEvent(QMouseEvent* e) override {
        if (e->button() != Qt::LeftButton) return;
        start = e->pos(); initial = value(); setSliderDown(true); mouseMoveEvent(e);
    }
    void mouseReleaseEvent(QMouseEvent*) override { setSliderDown(false); }
    void mouseMoveEvent(QMouseEvent* e) override {
        if (!isSliderDown()) return;
        const int inset = style == Timeline ? 0 : 4;
        const double v = style == Knob ? initial + (maximum()-minimum()) * (start.y()-e->pos().y()+e->pos().x()-start.x()) / 140. :
            minimum() + double(e->pos().x()-inset)*(maximum()-minimum()) / std::max(1,width()-2*inset-1);
        setValue(minimum() + qRound((v-minimum()) / singleStep()) * singleStep());
    }
    void paintEvent(QPaintEvent*) override {
        QPainter p(this); p.setRenderHint(QPainter::Antialiasing);
        if (!isEnabled()) p.setOpacity(.45);
        const double f = double(value()-minimum()) / std::max(1,maximum()-minimum());
        if (style == Knob) {
            p.translate(width()/2.,height()/2.);
            for (int i : {0,1}) {
                p.setPen(QPen(i ? color : glass, 3, Qt::SolidLine, Qt::RoundCap));
                p.drawArc(QRectF(-25,-25,50,50), 225*16, -qRound(270*16*(i ? f : 1)));
            }
            QLinearGradient cap(0,-20,0,20);
            cap.setColorAt(0,"#78879a"); cap.setColorAt(.12,"#313d50"); cap.setColorAt(.72,"#424f63"); cap.setColorAt(1,"#222c3c");
            p.setPen(QPen(hasFocus() || underMouse() ? color : glass, 1.5));
            p.setBrush(cap); p.drawEllipse(QPointF(0,0),20,20);
            p.rotate(-135 + f*270); line(p,{0,-6},{0,-18},color,2);
        } else if (style == Fader) {
            const int y = height()/2, x = 4+qRound(f*(width()-8));
            line(p,{2.,double(y)},{width()-2.,double(y)},glass,4);
            line(p,{2.,double(y)},{double(x),double(y)},color,4);
            box(p, QRect(x-4,y-8,8,16), hasFocus() || underMouse() ? color : ink, 2, paper);
        } else if (hasFocus()) box(p, rect(), Qt::transparent, 3, blue);
    }
};
} // namespace

AudioPathPanel::AudioPathPanel(AudioDeviceSettingsPage* owner) : QWidget(owner), page(*owner) {
    setObjectName("audioPathPanel");
    setMinimumWidth(360); setMaximumWidth(700);
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    setStyleSheet("QPushButton {background:transparent; color:transparent; border:none; padding:0; margin:0; min-width:0; min-height:0;}"
                  "QPushButton:hover, QPushButton:focus {background:rgba(129,186,255,25); border:1px solid #6584aa; border-radius:5px;}"
                  "QSpinBox {background:#162231; color:#f2f6ff; border:1px solid #465975; border-radius:4px; padding:2px; font-size:12px;}"
                  "QLabel {background:transparent;color:#becce0;font-size:12px; border:none; padding:0;}");
    clock.start();
    timer.setTimerType(Qt::PreciseTimer);
    connect(&timer, &QTimer::timeout, this, &AudioPathPanel::tick);
    auto button = [this](const char* id, const QString& text, bool check = false) {
        auto* b = new QPushButton(text, this);
        b->setObjectName(id); b->setToolTip(text); b->setCheckable(check); b->setCursor(Qt::PointingHandCursor);
        b->setAutoDefault(false);
        if (check) connect(b, &QPushButton::toggled, this, &AudioPathPanel::refresh);
        return b;
    };
    tabs = {button("pathBroadcast",tx("Broadcast")),button("pathCall",tx("Calls")),button("pathVoice",tx("Voice notes"))};
    for (int i = 0; i < 3; ++i)
        connect(tabs[i], &QPushButton::clicked, this, [this,i] { select(AudioDeviceSettingsPage::Profile(i)); });
    mode = new Picker(this,Picker::Mode,tx("Audio driver"));
#ifdef __linux__
    page.m_linuxAudioMode = mode;
    mode->setObjectName("linuxAudioMode");
    mode->addItem(tx("Shared input and output"),0);
    mode->addItem(tx("ALSA · output, shared input"),1);
    mode->addItem(tx("ALSA · direct input and output"),2);
#elif defined(_WIN32)
    page.m_waveRt = mode;
    mode->setObjectName("windowsAudioMode");
    mode->addItem(tx("WASAPI · system output"),0);
    mode->addItem(tx("WaveRT · direct access"),1);
#else
    mode->addItem(tx("System audio"),0);
    mode->setEnabled(false);
#endif
    page.m_inputCombo = new Picker(this,Picker::Input,tx("Recording device"));
    page.m_outputCombo = new Picker(this,Picker::Output,tx("Playback device"));
    page.m_inputCombo->setObjectName("pathInput"); page.m_outputCombo->setObjectName("pathOutput");
    page.m_latencyButton = button("testAudioLatency",QCoreApplication::translate("ChatGui","Test audio latency"));
    page.m_testMicBtn = button("pathTestMic",QCoreApplication::translate("ChatGui","Test Microphone"),true);
    page.m_testSpeakerBtn = button("pathTestOutput",QCoreApplication::translate("ChatGui","Test Speaker (440Hz)"));
    page.m_micLevelBar = new QProgressBar(this);
    page.m_micLevelBar->setTextVisible(false); page.m_micLevelBar->hide();
    page.m_latencyResult = new QLabel(this);
    page.m_latencyResult->setObjectName("audioLatencyResult");
    page.m_latencyResult->setTextFormat(Qt::PlainText); page.m_latencyResult->setWordWrap(true);
    page.m_latencyResult->setTextInteractionFlags(Qt::TextSelectableByMouse);
    page.m_latencyResult->hide();
    archive = button("pathHistory",tx("Results and device checks"),true);
    connect(archive,&QPushButton::toggled,this,[this](bool shown) {
        if (!shown) { page.stopMicTest(); page.stopSpeakerTest(); }
    });
    fold = button("pathFold",tx("Collapse or expand compressor"),true);
    more = button("pathMore",tx("More options"),true);
    play = button("pathPlay",tx("Show microphone levels without recording or playback"),true);
    connect(play,&QPushButton::toggled,this,&AudioPathPanel::toggleMonitor);
    connect(fold,&QPushButton::toggled,this,[this](bool collapsed) { if (collapsed) stopMonitor(); });
    connect(SoundManager::instance(),&SoundManager::contextAboutToReset,this,&AudioPathPanel::stopMonitor);
    cursor = new Slider(this, Slider::Timeline,tx("Microphone history position"), blue, 0, 600);
    cursor->setObjectName("pathHistoryCursor");
    cursor->setValue(position);
    connect(cursor,&QSlider::sliderPressed,this,&AudioPathPanel::stopMonitor);
    connect(cursor,&QSlider::valueChanged,this,[this](int value) { position = value; update(monitorArea()); });
    mark = new Slider(this, Slider::Timeline,tx("Test signal"), green, 0, 1);
    connect(mark,&QSlider::valueChanged,this,[this] { update(); });
    auto slider = [this](const char* id, QString title, QColor color, int lo, int hi, bool knob = false, int step = 1) {
        auto* s = new Slider(this, knob ? Slider::Knob : Slider::Fader, title, color, lo, hi, step);
        s->setObjectName(id); return s;
    };
    queue = slider("pathReserve",tx("Minimum decoded PCM reserve"),blue,0,80);
#ifdef _WIN32
    constexpr int step = 48;
#else
    constexpr int step = 24;
#endif
    reserve = slider("pathDma",tx("Minimum DMA output reserve"),green,96,288,false,step);
    gain = slider("pathGain",tx("Max gain"),gold,1,60,true);
    rise = slider("pathRise",tx("Rise rate"),blue,1,100,true);
    page.m_compressorMaxGainSlider = slider("compressorMaxGain",gain->accessibleName(),gold,0,60,true);
    page.m_compressorRiseRateSlider = slider("compressorRiseRate",rise->accessibleName(),blue,1,100,true);
    page.m_compressorTargetLevelSlider = slider("compressorTargetLevel",tx("Target level"),green,-40,0,true);
    page.m_compressorLookbackSlider = slider("compressorLookback",tx("Lookback"),blue,50,500,false,10);
    page.m_compressorLookaheadSlider = slider("compressorLookahead",tx("Lookahead"),gold,20,500,false,10);
    const QString growth = tx("Grow only on speech");
    const QString names[] = {tx("Echo cancellation"),tx("Postfilter"),tx("HF peaks"),
                             tx("Gain before VAD"),growth,tx("Compressor")};
    for (int i = 0; i < 6; ++i) {
        auto* item = new Switch(this,names[i],i == 3 || i == 4);
        item->setObjectName(AudioCapture::micStageKeys[i]);
        page.m_micStages[i] = item;
    }
    const auto filterTip = [](QCheckBox* stage, const QString& text) {
        stage->setToolTip(text);
        stage->setAccessibleDescription(text);
    };
    filterTip(page.m_micStages[1],tx(
        "Speex reduces background noise in the microphone signal by up to 30 dB.\n"
        "When AEC is on, it also reduces residual echo.\n"
        "It waits for the next audio block, adding 10 ms of latency."));
    filterTip(page.m_micStages[2],tx(
        "When speaker audio spikes at 4 kHz or above, the filter briefly\n"
        "reduces high frequencies in the microphone signal by up to 25 dB.\n"
        "This reduces echo without waiting for the next audio block."));
    page.m_compressorEnabledCb = new Switch(this,names[5],false);
    page.m_compressorEnabledCb->setObjectName("voiceCompressor");
    // Только явное нажатие. Открытие страницы и загрузка сохранённого флага не включают микрофон.
    for (auto* power : {page.m_compressorEnabledCb,page.m_micStages[5]}) {
        power->setToolTip(tx("Enable compressor and microphone graph"));
        connect(power,&QCheckBox::clicked,this,[this](bool on) {
            if (on) fold->setChecked(false);
            play->setChecked(on && !page.m_latency);
        });
    }
    page.m_compressorSpeechOnlyCb = new Switch(this,growth,true);
    page.m_compressorSpeechOnlyCb->setObjectName("compressorGainOnlyOnSpeech");
    page.m_noiseSuppressionEnabledCb = new Switch(this,tx("Noise filter"),false);
    page.m_noiseSuppressionEnabledCb->setObjectName("noiseSuppressionEnabled");
    page.m_noiseSuppressionSpin = new QSpinBox(this);
    page.m_noiseSuppressionSpin->setObjectName("noiseSuppressionDb");
    page.m_noiseSuppressionSpin->setEnabled(false);
    page.m_noiseSuppressionSpin->setRange(SPEEX_NS_MIN_DB,SPEEX_NS_MAX_DB);
    page.m_compressorVadGain = new QSpinBox(this);
    page.m_compressorVadGain->setObjectName("compressorVadMaxGain"); page.m_compressorVadGain->setRange(1,60);
    for (auto* spin : {page.m_noiseSuppressionSpin,page.m_compressorVadGain}) spin->setSuffix(tx(" dB"));
    connect(page.m_noiseSuppressionEnabledCb,&QCheckBox::toggled,page.m_noiseSuppressionSpin,&QSpinBox::setEnabled);
    auto ratePicker = [this](const char* id, const QString& role) {
        auto* combo = new Picker(this, Picker::Rate, role + " · " + tx("Bitrate"));
        combo->setObjectName(id);
        return combo;
    };
    bitrate = ratePicker("pathLc3Rate", QStringLiteral("RT · LC3plus"));
    streamRate = ratePicker("pathStreamRate", tx("Stream"));
    callRate = ratePicker("pathCallRate", tx("Call"));
    radioRate = ratePicker("pathRadioRate", tx("Radio"));
    page.m_codecPresetCombo = ratePicker("voiceCodecPreset", tx("Voice message"));
    for (int kbps : audio_path::streamOpusRates)
        streamRate->addItem(QString::number(kbps) + tx(" kbps"), kbps);
    for (int i = 0; i < 3; ++i) {
        page.m_codecPresetCombo->addItem(QString::number(16<<i)+tx(" kbps"),i);
        bitrate->addItem(QString::number(256+64*i)+tx(" kbps"),256+64*i);
    }
    callRate->setModel(page.m_codecPresetCombo->model());
    // Отдельная страница рации и тракт управляют одним параметром. Запись только из основного списка.
    auto* radio = page.m_radioOpusBitrateCombo;
    radioRate->setModel(radio->model());
    connect(radioRate, qOverload<int>(&QComboBox::currentIndexChanged), radio, &QComboBox::setCurrentIndex);
    connect(radio, qOverload<int>(&QComboBox::currentIndexChanged), radioRate, &QComboBox::setCurrentIndex);
    connect(callRate, qOverload<int>(&QComboBox::currentIndexChanged), this, [this](int index) {
        if (!page.m_loading && index >= 0)
            page.previewSetting("opus_codec_preset", QString::number(callRate->currentData().toInt()), true);
    });
    auto apply = [this](audio_path::Control& control, int value) {
        if (page.m_loading) return;
        page.previewControl(control,value);
        refresh();
    };
    auto bind = [this,apply](QSlider* slider, audio_path::Control& setting) {
        connect(slider,&QSlider::valueChanged,this,[apply,&setting](int v){ apply(setting,v); });
    };
    bind(reserve,audio_path::dma); bind(gain,audio_path::gain); bind(rise,audio_path::rise);
    bind(queue,audio_path::queue);
    connect(streamRate, qOverload<int>(&QComboBox::currentIndexChanged), this, [this,apply] {
        apply(audio_path::streamOpus,streamRate->currentData().toInt());
    });
    connect(bitrate,qOverload<int>(&QComboBox::currentIndexChanged),this,[this,apply]{ apply(audio_path::lc3,bitrate->currentData().toInt()); });
}

void AudioPathPanel::load() {
    auto read = [this](const audio_path::Control& c) {
        return page.m_db ? page.m_db->getUiStateInt(c.key,c.initial) : c.get();
    };
    reserve->setValue(read(audio_path::dma));
    queue->setValue(read(audio_path::queue));
    gain->setValue(read(audio_path::gain)); rise->setValue(read(audio_path::rise));
    bitrate->setCurrentIndex(std::max(0,bitrate->findData(read(audio_path::lc3))));
    const int streamIndex = streamRate->findData(read(audio_path::streamOpus));
    streamRate->setCurrentIndex(streamIndex >= 0 ? streamIndex : streamRate->findData(audio_path::streamOpus.initial));
    callRate->setCurrentIndex(page.m_db ? std::clamp(page.m_db->getUiStateInt("opus_codec_preset", 1), 0, 2) : 1);
    refresh();
}

void AudioPathPanel::select(AudioDeviceSettingsPage::Profile selected) {
    if (profile == int(selected)) return;
    stopMonitor();
    resetCurve();
    profile = int(selected);
    more->setChecked(false);
    refresh();
    DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA,"Audio path view profile=%d",profile);
}

void AudioPathPanel::measure(const AcousticLoop::Stats& next) {
    if (!next.rendered && page.m_latency && !page.m_latency->running()) {
        history.clear(); probes = 0; probeAt = -1000;
    } else if (next.detected + next.missed + next.broken > stats.detected + stats.missed + stats.broken) {
        if (history.size() >= 600) history.removeFirst();
        history.push_back(next.interrupted ? -2 : next.last);
        mark->setMaximum(history.size()-1);
        mark->setValue(history.size()-1);
    }
    stats = next;
    if (stats.last >= 0) lastProbe = locale().toString(stats.last,'f',2)+tx(" ms");
    else if (stats.interrupted) lastProbe = tx("Glitch");
    else if (stats.missed) lastProbe = tx("No response");
    else lastProbe = QStringLiteral("—");
    page.m_latencyButton->setAccessibleDescription(tx("Last probe")+" · "+lastProbe);
    layoutControls();
    update();
}

void AudioPathPanel::tick() {
    frameAt = clock.elapsed();
    if (monitor) updateMonitor();
    if (page.m_latency && probes != page.m_latency->probes()) {
        probes = page.m_latency->probes();
        probeAt = frameAt;
    }
    const bool tracing = page.m_latency && frameAt-probeAt < 400;
    const int interval = tracing ? 16 : monitor ? 20 : 40;
    if (timer.interval()!=interval) timer.setInterval(interval);
    setDeviceInfo(page.m_latency ? page.m_latency->playbackInfo() : SoundManager::instance()->playbackInfo(), AudioCapture::captureInfo());
}

// Внутри непрозрачной части карточки, ниже выпадающего списка устройств.
static QRect bufferArea(QRect card) { return card.adjusted(5,35,-5,-5); }

QRect AudioPathPanel::monitorArea() const { return {pad+12,processor+41,body-24,176}; }

void AudioPathPanel::setDeviceInfo(const audio_path::Device& out, const audio_path::Device& in) {
    const bool activeChanged = bool(playback.name || capture.name) != bool(out.name || in.name);
    const bool chunkChanged = playback.chunk != out.chunk;
    playback = out;
    capture = in;
    const auto target = playback.target ? ms(playback.target/48.) : QStringLiteral("—");
    reserve->setToolTip(tx("Minimum %1 · current target %2").arg(ms(reserve->value()/48.),target));
    reserve->setEnabled(!playback.name || playback.target);
    if (activeChanged || page.m_latency) { background = {}; update(); }
    else {
        auto dirty = QRegion(bufferArea(output[2])) + bufferArea(input[0]);
        if (chunkChanged) dirty += output[1].adjusted(10,output[1].height()-28,-8,-5);
        update(dirty);
    }
}

bool AudioPathPanel::event(QEvent* event) {
    if (event->type()==QEvent::FontChange || event->type()==QEvent::ApplicationFontChange || event->type()==QEvent::LanguageChange ||
        event->type()==QEvent::LocaleChange || event->type()==QEvent::StyleChange) background = {};
    if (event->type() != QEvent::ToolTip) return QWidget::event(event);
    auto* help = static_cast<QHelpEvent*>(event);
    const auto at = help->pos();
    for (int i : {1,2}) {
        const auto* stage = page.m_micStages[i];
        const auto& card = input[i+1];
        if (stage->isVisible() && card.contains(at)) {
            QToolTip::showText(help->globalPos(),stage->toolTip(),this,card);
            return true;
        }
    }
    const auto first = int(curve.size())-points;
    QString tip;
    for (bool mic : {false,true}) {
        const auto& device = mic ? capture : playback;
        const auto area = mic ? input[0] : output[2];
        if (!device.jitter.valid() || !area.adjusted(0,35,0,-33).contains(at)) continue;
        const auto range = device.jitter;
        const double frame = 1000./std::max(1u,device.rate);
        tip = (mic ? tx("Before reading microphone") : tx("After writing to output")) +
            tx(" over 2 s · %1–%2 frames (%3–%4)").arg(range.low).arg(range.high)
                .arg(ms(range.low*frame),ms(range.high*frame));
    }
    if (!fold->isChecked() && position>=first && monitorError.isEmpty()) {
        for (int i=0; i<2; ++i) {
            if (!QRect(width()-pad-82+i*31,graph.y()-3,31,132).contains(at)) continue;
            const auto range = CompressorMonitor::levelRange(&curve[first],&curve[position],i ? &Point::output : &Point::input);
            auto text = [this](double v){ return v<=-96 ? QStringLiteral("−∞") : locale().toString(v,'f',1); };
            tip = (i ? tx("Output") : tx("Input")) + tx(" over %1 · %2…%3 dBFS")
                .arg(ms(CompressorMonitor::levelWindowMs),text(range.low),text(range.high));
        }
    }
    if (tip.isEmpty()) return QWidget::event(event);
    QToolTip::showText(help->globalPos(),tip,this);
    return true;
}

void AudioPathPanel::showEvent(QShowEvent*) { tick(); timer.start(); }
void AudioPathPanel::hideEvent(QHideEvent*) { timer.stop(); play->setChecked(false); background = {}; }
void AudioPathPanel::resizeEvent(QResizeEvent*) { layoutControls(); }
void AudioPathPanel::refresh() {
    if (monitor) monitor->configure(monitorSettings());
    layoutControls();
    update();
}

void AudioPathPanel::layoutControls() {
    background = {};
    const int w = width();
    narrow = w < 590;
    const bool tiny = w < 495, voice = profile == 2, test = bool(page.m_latency);
    const bool expanded = archive->isChecked(), open = !fold->isChecked(), extra = open && more->isChecked();
    const bool live = !voice;
    pad = narrow ? 12 : w < 660 ? 16 : 24;
    body = w - 2*pad;
    auto place = [](QWidget* item, QRect area, bool show = true) {
        if (show) item->setGeometry(area);
        item->setVisible(show);
    };
    int x = tiny ? (w-224)/2 : w-pad-224;
    const int first = tabs[0]->text().size() > 5 ? 76 : 60;
    const int size[] = {first,132-first,92};
    for (int i = 0; i < 3; ++i) {
        place(tabs[i],{x,tiny ? 52 : 16,size[i],32}); x += size[i];
    }
    const int header = tiny ? 97 : 64;
    const int bar = header+53;
    place(mode,{w-pad-std::min(body-97,223),header+11,std::min(body-97,223),32});
    place(page.m_latencyButton,{pad+10,bar+10,138,36});
    place(archive,{w-pad-92,bar+10,84,36});
    top = bar + (body<600 ? 94 : 56);
    place(page.m_testMicBtn,{pad+10,top,(body-30)/2,28},expanded);
    place(page.m_testSpeakerBtn,{pad+20+(body-30)/2,top,(body-30)/2,28},expanded);
    page.m_micLevelBar->setGeometry(pad+10,top+28,(body-30)/2,4);
    if (expanded) top += 36;
    plot = {pad+43,top+31,body-66,112};
    const bool historyShown = expanded && !history.isEmpty();
    place(mark,plot,historyShown);
    if (historyShown) top += 178;
    if (!page.m_latencyResult->isHidden()) {
        auto* result = page.m_latencyResult;
        result->setAlignment(Qt::AlignLeft|Qt::AlignTop);
        const int height = expanded || (!test && history.isEmpty()) ? std::max(20,result->heightForWidth(body-24)) : 18;
        result->setGeometry(pad+12,top,body-24,height); top += height+5;
        result->setToolTip(result->text());
    }
    const int y = top+41;
    const int gap = narrow ? 24 : 17;
    const int column = (body-gap)/2;
    if (narrow) {
        for (int i=0; i<4; ++i) input[i] = {w-pad-column,y+i*164,column,146};
        output[0] = {pad,y,column,228};
        output[1] = {pad,y+246,column,228};
        output[2] = {pad,y+492,column,146};
        processor = output[2].bottom()+21;
    } else {
        const int terminal = qRound(body*.376);
        const int cell = (body-terminal-2*gap)/2;
        for (int i=0; i<2; ++i) output[i] = {pad+i*(cell+gap),y,cell,146};
        output[2] = {pad+2*(cell+gap),y,body-2*(cell+gap),146};
        const int row = y+186;
        input[0] = {pad,row,terminal,146};
        const int side = (body-terminal-3*gap)*108/351;
        input[1] = {pad+terminal+gap,row,side,146};
        input[2] = {input[1].right()+gap+1,row,body-terminal-3*gap-side*2,146};
        input[3] = {w-pad-side,row,side,146};
        processor = row+166;
    }
    if (!live) {
        input[1] = {input[1].left(),input[1].top(),w-pad-input[1].left(),146};
        if (narrow) input[1] = {input[0].x(),input[0].y()+164,column,146};
    }
    const auto picker = [&](QWidget* item, QRect r) { place(item,{r.x()+10,r.y()+7,r.width()-20,27}); };
    picker(page.m_outputCombo,output[2]); picker(page.m_inputCombo,input[0]);
    const auto& decoder = output[0];
    place(queue,{decoder.x()+10,decoder.bottom()-33,decoder.width()-20,22},profile == 0 && !test);
    const auto& out = output[2];
    place(reserve,{out.x()+42,out.bottom()-28,out.width()-111,21},mode->currentData().toInt()!=0);
    for (int i=0; i<3; ++i) place(page.m_micStages[i],{input[i+1].right()-28,input[i+1].top()+8,23,23},live);
    place(page.m_noiseSuppressionEnabledCb,{input[1].right()-28,input[1].top()+8,23,23},!live);
    place(page.m_noiseSuppressionSpin,{input[1].right()-93,input[1].top()+105,84,29},!live);
    place(page.m_micStages[5],{pad+12,processor+8,24,24},!voice);
    place(page.m_compressorEnabledCb,{pad+12,processor+8,24,24},voice);
    place(fold,{w-pad-162,processor+4,155,32});
    graph = {pad+52,processor+83,body-147,110};
    place(play,{pad+20,processor+48,88,23},open);
    play->setEnabled(!test);
    place(cursor,graph,open);
    const int dy = processor+235, dw = (body-(narrow ? 12 : 228))/3;
    auto dial = [&](QWidget* widget,int index,bool visible) {
        place(widget,{pad+11+dw*index+(dw-56)/2,dy+9,56,56},open && visible);
    };
    dial(gain,0,!voice); dial(page.m_compressorMaxGainSlider,0,voice);
    dial(page.m_compressorTargetLevelSlider,1,true);
    dial(rise,2,!voice); dial(page.m_compressorRiseRateSlider,2,voice);
    const int ox = narrow ? pad+10 : w-pad-200;
    const int oy = narrow ? dy+87 : dy+9;
    const int toggleWidth = narrow ? std::min(body-179,190) : 190;
    place(page.m_micStages[4],{ox,oy,toggleWidth,25},open && !voice);
    place(page.m_compressorSpeechOnlyCb,{ox,oy,toggleWidth,25},open && voice);
    place(more,{narrow ? w-pad-161 : ox,narrow ? oy : oy+32,155,26},open);
    const int bottom = processor+(open ? (narrow ? 361 : 328) : 40);
    place(page.m_micStages[3],{pad+12,bottom+1,185,26},extra && !voice);
    place(page.m_compressorVadGain,{w-pad-93,bottom,80,27},extra && !voice);
    place(page.m_compressorLookbackSlider,{pad+116,bottom,body-205,23},extra && voice);
    place(page.m_compressorLookaheadSlider,{pad+116,bottom+29,body-205,23},extra && voice);
    encoder = bottom+(extra ? 66 : 0)+11;
    const QRect rate(w-pad-111,encoder,109,27);
    place(bitrate,rate,!profile);
    place(streamRate,rate.translated(0,34),!profile);
    place(callRate,rate,profile==1);
    place(radioRate,rate.translated(0,34),profile==1);
    place(page.m_codecPresetCombo,rate,profile==2);
    const int height = encoder+75+(profile==2 ? 0 : 34);
    if (minimumHeight()!=height) setFixedHeight(height);
}

namespace {
void wave(QPainter& p, QRect rect, Icon kind, QColor color) {
    box(p,rect,glass,4);
    p.save(); p.setRenderHint(QPainter::Antialiasing,false);
    p.translate(rect.x()+5,rect.y()+3); p.scale((rect.width()-10)/100.,(rect.height()-6)/18.);
    for (int j=0; j<40; ++j) {
        double h = 2+16*std::abs(std::sin(j*.83)*std::cos(j*.17));
        if (kind == Mic) {
            const int echo[] = {18,10,5,2};
            h = 1+echo[j/10]*std::pow(std::sin(pi*(j%10)/10.),3);
        } else if (kind == Meter) {
            const double base = 2+5*std::abs(std::sin(j*34.));
            p.fillRect(QRectF(j*2.5,18-base,1.75,base),edge);
            h = 17*std::pow(std::sin(j*.28),6)*std::sin(j*.08);
        } else if (kind == Up) h = 1+std::abs(std::sin(j*1.6))*(j>26 ? 3 : 14)*std::exp(-j*.022);
        else if (kind == Decoder) h = 1+std::abs(std::sin(j*2.3))*(6+10*std::abs(std::sin(j*.26)));
        p.fillRect(QRectF(j*2.5,kind==Mic || kind==Brand ? (18-h)/2 : 18-h,1.65,h),alpha(color,kind==Up && j>26 ? 120:230));
    }
    p.restore();
}

void arrow(QPainter& p, QPointF a, QPointF b, QColor color) {
    p.save(); p.translate(a); p.rotate(-QLineF(a,b).angle());
    const auto d = QLineF(a,b).length();
    line(p,{0,0},{d,0},color,1.5);
    for (int i : {-1,1}) line(p,{d-3.5,i*3.5},{d,0},color,1.5);
    p.restore();
}

void module(QPainter& p, QRect r, QColor fill = panel) {
    box(p,r.translated(0,3),QColor(0,0,0,36),8);
    QLinearGradient gradient(r.topLeft(),r.bottomLeft());
    gradient.setColorAt(0,fill.lighter(112)); gradient.setColorAt(.55,fill);
    p.setBrush(gradient); p.setPen(edge);
    p.drawRoundedRect(QRectF(r).adjusted(.5,.5,-.5,-.5),8,8);
}

void buffer(QPainter& p, QRect card, bool mic, audio_path::Device device, bool requested, int target, double phase) {
    const QColor color = mic ? blue : green;
    const bool active = device.name;
    const bool direct = active ? QString::fromUtf8(device.name).contains("DMA") : requested;
    const bool small = card.width() < 206;
    const int d = small ? 53 : 72;
    const QPoint center(card.left()+9+d/2,card.top()+76);
    const auto backend = active ? QString::fromUtf8(device.name) :
#ifdef _WIN32
        requested ? QStringLiteral("WaveRT · DMA") : QStringLiteral("WASAPI");
#else
        requested ? QStringLiteral("ALSA · DMA") : QStringLiteral("PipeWire");
#endif
    // Дуга отклонений и цифры только из снимков драйвера. При измерении вращаем шкалу без изменения размаха.
    const auto range = device.jitter;
    const bool measured = direct && active && device.queued>=0 && range.valid() && unsigned(range.high)<=device.ring;
    const int step = device.pollFrames ? device.pollFrames : device.chunk ? device.chunk : 48u;
    const int ring = std::max(1u,device.ring ? device.ring : (mic ? 1920u : 480u));
    const auto duration = [device](int n) { return n ? ms(n*1000./std::max(1u,device.rate)) : QStringLiteral("—"); };
    p.save(); p.translate(center); p.scale(d/100.,d/100.);
    if (direct) {
        p.setBrush(Qt::NoBrush);
        p.setPen(QPen(alpha(color,40),9)); p.drawEllipse(QPointF(),37,37);
        for (int i=0; i<48; ++i) { line(p,{0,-46},{0,-44},alpha(color,144),1.2); p.rotate(7.5); }
        const double pos = std::fmod(phase,ring);
        const int occupied = device.queued>=0 ? device.queued : mic ? step/2 : target;
        const double span = measured ? 360.*occupied/ring :
            360*std::clamp((occupied+(mic ? 1 : -1)*std::fmod(phase,step))/ring,.025,.97);
        p.rotate(212+pos/ring*360);
        p.setPen(QPen(color,9,Qt::SolidLine,Qt::FlatCap)); p.drawArc(QRectF(-37,-37,74,74),90*16,-qRound(span*16));
        if (measured && range.spread()) {
            // Отсчёт от указателя чтения, полный оборот соответствует ёмкости DMA. На большом кольце
            // даже несколько кадров видны благодаря скруглённым концам внешней полосы.
            p.setPen(QPen(variation,6,Qt::SolidLine,Qt::RoundCap));
            p.drawArc(QRectF(-47,-47,94,94),90*16-qRound(5760.*range.low/ring),-qRound(5760.*range.spread()/ring));
        }
        p.setPen(QPen(glass,1.6)); p.setBrush(ink); p.drawEllipse(QPointF(0,span<17?-31:-37),4.3,4.3);
        p.rotate(span); p.translate(0,span<17?-40:-37); p.rotate(45); p.drawRoundedRect(QRectF(-3.7,-3.7,7.4,7.4),.8,.8);
    } else {
        // Одна порция проходит через все шесть делений, яркость переходит плавно.
        const double cursor = std::fmod(phase,step) * 6. / step;
        for (int i=0; i<6; ++i) {
            const double distance = std::abs(cursor-i);
            const double weight = std::max(0.,1.-std::min(distance,6.-distance));
            box(p,{-42.+i*14,-39,10,14},alpha(color,74+qRound(181*weight)),2);
        }
        arrow(p,{-39,28},{39,28},color);
    }
    p.restore();
    const int length = d*3/4;
    const bool occupied = direct && device.queued>=0;
    const auto value = occupied ? ms(device.queued*1000./std::max(1u,device.rate)) : device.chunk ? ms(device.chunk/48.) : QStringLiteral("—");
    label(p,{center.x()-length/2,center.y()-16,length,17},value,12,color,true,Qt::AlignCenter);
    label(p,{center.x()-length/2,center.y(),length,15},occupied ? tx("filled") : tx("chunk"),11,sub,false,Qt::AlignCenter);
    const int x = center.x()+d/2+7, w = card.right()-x-8, y = card.top()+(measured ? 36 : 39);
    const int pitch = measured ? 15 : 18;
    label(p,{x,y,w,16},backend,12,color,true);
    auto datum = [&](int row, const QString& title, const QString& value, QColor tint = ink) {
        const int titleWidth = w<118 ? w/2 : row==4 ? 61 : 47;
        label(p,{x,y+row*pitch,titleWidth,16},title,12,row==4 ? tint : sub);
        label(p,{x+titleWidth,y+row*pitch,w-titleWidth,16},value,12,tint,true,Qt::AlignRight);
    };
    auto frames = [&](unsigned count, bool native) {
        if (!count) return QStringLiteral("—");
        const auto time = native ? duration(count) : ms(count/48.);
        if (w<118) return time;
        return QString::number(count)+(w>=151 ? tx(" fr · ") : QStringLiteral(" · "))+time;
    };
    datum(1,direct ? tx("Ring") : tx("Access"),direct ? frames(device.ring,true) : tx("Shared"));
    datum(2,tx("Period"),duration(device.period));
    if (device.pollFrames) datum(3,tx("Poll"),frames(device.pollFrames,true));
    else datum(3,mic ? tx("Capture") : tx("Write"),frames(device.chunk,false));
    if (measured) datum(4,tx("Jitter"),ms(range.spread()*1000./std::max(1u,device.rate)),variation);
}
} // namespace

void AudioPathPanel::drawDevices(QPainter& p) {
    const int route = mode->currentData().toInt();
    const double phase = frameAt * .048; // 48 кГц, замедление ×0,001.
    const auto& out = output[2];
    buffer(p,out,false,playback,route!=0,reserve->value(),phase);
    if (route) {
        const bool adaptive = playback.target && playback.target != unsigned(reserve->value());
        label(p,{out.x()+7,out.y()+113,35,29},tx("Reserve"),11);
        if (adaptive && !playback.jitter.valid()) label(p,{out.x()+42,out.y()+103,out.width()-55,15},
                            tx("Minimum %1").arg(ms(reserve->value()/48.)),10,gold);
        icon(p,Clock,out.right()-64,out.bottom()-24,13,gold);
        label(p,out.adjusted(out.width()-49,113,-7,-4),ms((adaptive ? playback.target : reserve->value())/48.),12,gold,true,Qt::AlignRight);
    } else label(p,out.adjusted(12,114,-9,-5),tx("System output"));
    buffer(p,input[0],true,capture,
#ifdef _WIN32
           route!=0,
#else
           route==2,
#endif
           0,phase);
    wave(p,input[0].adjusted(10,118,-10,-8),Brand,blue);
}

void AudioPathPanel::paintEvent(QPaintEvent* event) {
    QPainter p(this); p.setRenderHint(QPainter::Antialiasing);
    // QScrollArea может запросить вторую отрисовку за тот же кадр, особенно при дробном DPI.
    // Держим фон в координатах всей страницы. Дочерние виджеты по-прежнему рисует Qt.
    const auto dpr = devicePixelRatioF();
    if (!page.m_latency && (background.isNull() || background.devicePixelRatio()!=dpr)) {
        background = QPixmap(int(std::ceil(width()*dpr)),int(std::ceil(height()*dpr)));
        if (background.isNull()) {
            DEBUG_WARN(DEBUG_CATEGORY_MEDIA,"audio panel: cannot cache background %dx%d scale=%.2f",width(),height(),dpr);
        } else {
            background.setDevicePixelRatio(dpr);
            background.fill(Qt::transparent);
            QPainter cache(&background);
            cache.setRenderHint(QPainter::Antialiasing);
            drawBackground(cache);
        }
    }
    if (page.m_latency || background.isNull()) drawBackground(p);
    else p.drawPixmap(0,0,background);
    const auto& dirty = event->region();
    if (dirty.intersects(output[2]) || dirty.intersects(input[0])) drawDevices(p);
    const auto chunk = output[1].adjusted(10,output[1].height()-28,-8,-5);
    if (dirty.intersects(chunk)) label(p,chunk,playback.chunk ? tx("Block %1").arg(ms(playback.chunk/48.)) : tx("Stereo"),11);
    if (!fold->isChecked() && dirty.intersects(monitorArea())) drawMonitor(p);
    if (archive->isChecked() && dirty.intersects(QRect(0,0,width(),top))) {
        for (auto* b : {page.m_testMicBtn,page.m_testSpeakerBtn}) {
            box(p,b->geometry(),panel,5);
            label(p,b->geometry(),b->text(),12,b->isEnabled()?ink:sub,true,Qt::AlignCenter);
        }
        if (!history.isEmpty()) drawHistory(p);
    }
    if (page.m_latency) drawProbe(p);
}

void AudioPathPanel::drawBackground(QPainter& p) {
    const int w = width(), header = w<495 ? 97 : 64;
    const int r = w-pad, bar = header+53;
    const bool test = bool(page.m_latency), live = profile!=2;
    const QString codec = !profile ? QStringLiteral("LC3plus / Opus") : QStringLiteral("Opus");
    box(p,rect(),paper,18,edge);
    box(p,{pad-3.,15,34,34},accent,10);
    icon(p,Brand,pad+2,20,24,ink);
    label(p,{pad+42,13,w<495 ? body-45 : body-275,37},tx("Sound and microphone"),20,ink,true);
    box(p,tabs[0]->geometry().united(tabs[2]->geometry()).adjusted(-2,-2,2,2),glass,10);
    for (int i=0; i<3; ++i) {
        const auto tab = tabs[i]->geometry();
        if (profile == i) box(p,tab,panel,9,edge);
        label(p,tab,tabs[i]->text(),13,profile == i ? ink : sub,true,Qt::AlignCenter);
    }
    line(p,{0.,double(header)},{double(w),double(header)},edge);
    icon(p,Chip,pad-3,header+18,18,ink);
#ifdef _WIN32
    const auto os = QStringLiteral("Windows");
#else
    const auto os = QStringLiteral("Linux");
#endif
    label(p,{pad+22,header+9,69,34},os,14,ink,true);
    const int left = pad+94;
    const bool running = playback.name || capture.name;
    if (w>465) {
        line(p,{left-5.,header+19.},{left-5.,header+34.},edge);
        label(p,{left+4,header+10,mode->x()-left-9,33},tx("48 kHz")+
              (running ? tx(" · active") : tx(" · idle")),12);
    }
    box(p,{double(pad),double(bar),double(body),double(top-bar)},glass,10);
    const auto button = page.m_latencyButton->geometry();
    const auto c = test ? gold : green;
    box(p,button,alpha(c,25),7);
    if (test) box(p,QRect(button.x()+15,button.y()+13,10,10),gold,2);
    else icon(p,Meter,button.x()+11,button.y()+10,16,c);
    label(p,button.adjusted(35,0,-6,0),test ? page.m_latencyButton->text() : tx("Latency test"),13,c,true);
    label(p,archive->geometry().adjusted(0,0,-18,0),tx("Results"),12,sub,false,Qt::AlignRight);
    icon(p,archive->isChecked()?Up:Down,r-27,bar+21,14,sub);
    const auto total = stats.detected+stats.missed+stats.broken;
    auto timing = [&](double value) { return stats.detected ? locale().toString(value,'f',2)+tx(" ms") : QStringLiteral("—"); };
    const int leftEdge = button.right()+11, space = archive->x()-leftEdge;
    const bool split = body<600;
    const int latestWidth = split ? space : space/5+28;
    const int pitch = (split ? body-20 : space-latestWidth)/4;
    auto stat = [&](int x, int y, int width, const QString& heading, const QString& value, QColor color) {
        label(p,{x,y,width-4,17},heading,12);
        label(p,{x,y+15,width-4,20},value,14,total ? color : sub,true);
    };
    const auto heading = latestWidth < 100 ? tx("Latest") : tx("Last probe");
    stat(leftEdge,bar+9,latestWidth,heading,lastProbe,stats.last>=0 ? green : gold);
    const int start = split ? pad+10 : leftEdge+latestWidth, statY = bar+(split?50:9);
    stat(start,statY,pitch,tx("Median"),timing(stats.median),ink);
    stat(start+pitch,statY,pitch,"P95",timing(stats.p95),blue);
    stat(start+2*pitch,statY,pitch,tx("Detected"),QString("%1 / %2").arg(stats.detected).arg(total),green);
    stat(start+3*pitch,statY,pitch,tx("Disrupted"),QString("%1 / %2").arg(stats.broken).arg(total),gold);
    icon(p,Speaker,pad,top+15,17,green);
    label(p,{pad+23,top+5,86,33},tx("Output"),14,green,true);
    if (!narrow) {
        const int x = r-403, y = top+23;
        label(p,{r-181,y-10,174,20},tx("Buffer motion · ×0.001"),12,sub,false,Qt::AlignRight);
        box(p,QRect(x,y-4,8,8),sub,4);
        label(p,{x+14,y-10,52,20},tx("Read"));
        p.save(); p.translate(x+74,y); p.rotate(45); p.fillRect(-3,-3,7,7,sub); p.restore();
        label(p,{x+84,y-10,48,20},tx("Write"));
        box(p,QRect(x+137,y-3,17,6),green,3); box(p,QRect(x+137,y-3,8,6),blue,2);
        label(p,{x+160,y-10,54,20},tx("Filled"));
    }
    const int iy = narrow ? top+23 : input[0].y()-19;
    const int ix = narrow ? input[0].x() : pad;

    icon(p,Mic,ix,iy-8,17,blue);
    label(p,{ix+23,iy-14,50,28},tx("Input"),14,blue,true);
    const auto& stages = page.m_micStages;
    const bool dsp = stages[0]->isChecked() || stages[1]->isChecked() || stages[2]->isChecked();
    if (live) {
        label(p,{ix+68,iy-14,input[0].width()-69,28},!profile && !dsp ? tx("No DSP block") : tx("10 ms block¹"));
        const bool echo = stages[0]->isChecked();
        const auto color = echo ? violet : alpha(sub,128);
        const auto from = narrow ? QPoint(output[2].right(),output[2].center().y()) : QPoint(output[2].center().x(),output[2].bottom());
        const auto to = narrow ? QPoint(input[1].left(),input[1].center().y()) : QPoint(input[1].center().x(),input[1].top());
        QPainterPath link(from);
        if (narrow) {
            link.lineTo(from+QPoint(12,0)); link.lineTo(to-QPoint(12,0)); link.lineTo(to);
        } else {
            link.lineTo(from.x(),iy-8); link.quadTo(from.x(),iy,from.x()-8,iy);
            link.lineTo(to.x()+8,iy); link.quadTo(to.x(),iy,to.x(),iy+8); link.lineTo(to);
        }
        p.setPen(QPen(color,1.5,Qt::DashLine,Qt::RoundCap)); p.setBrush(Qt::NoBrush); p.drawPath(link);
        p.setPen(Qt::NoPen); p.setBrush(color); p.drawEllipse(from,3,3);
        arrow(p,to-(narrow ? QPoint(5,0) : QPoint(0,5)),to-QPoint(narrow?2:0,narrow?0:2),color);
        if (!narrow) {
            const QRect tag(to.x()+9,iy-11,from.x()-to.x()-18,22);
            box(p,tag,paper);
            label(p,tag,echo ? tx("AEC reference · output") : tx("AEC disabled"),12,color,true,Qt::AlignCenter);
        }
    }
    auto row = [&](const QRect* nodes,int count,QColor color) {
        for (int i=0; i<count; ++i) {
            module(p,nodes[i],i == (nodes==input?0:2) ? (nodes==input?QColor("#313e50"):QColor("#2e404c")) : panel);
            if (!i) continue;
            const auto prev = nodes[i-1];
            if (narrow) arrow(p,{prev.center().x()+.0,prev.bottom()+3.},{prev.center().x()+.0,nodes[i].top()-3.},color);
            else arrow(p,{prev.right()+3.,prev.center().y()+.0},{nodes[i].left()-3.,prev.center().y()+.0},color);
        }
    };
    row(output,3,green); row(input,live ? 4 : 2,blue);
    const auto& source = input[live?3:1];
    const double feed = source.center().x();
    arrow(p,{feed,source.bottom()+4.},{feed,processor-5.},blue);
    const auto& decoder = output[0];
    const auto& mixer = output[1];
    const bool adjustable = profile == 0 && !test;
    auto nodeHeading = [&](const QRect& card, const QString& text, Icon symbol) {
        label(p,{card.x()+10,card.y()+6,card.width()-35,26},text,13,ink,true);
        icon(p,symbol,card.right()-23,card.top()+12,14,green);
    };
    nodeHeading(decoder,test ? tx("Probe") : tx("Decoder"),Decoder);
    if (!adjustable || narrow) wave(p,decoder.adjusted(10,45,-10,adjustable ? -117 : -49),Decoder,green);
    if (adjustable) {
        label(p,decoder.adjusted(10,decoder.height()-111,-8,-83),codec,12);
        label(p,decoder.adjusted(10,decoder.height()-83,-8,-62),tx("Stream reserve"),11,sub);
        label(p,decoder.adjusted(10,decoder.height()-63,-8,-35),ms(queue->value()),16,gold,true);
    } else label(p,decoder.adjusted(10,decoder.height()-36,-8,-4),test ? tx("Direct marker") : codec);
    nodeHeading(mixer,tx("Mixer"),Mixer);
    wave(p,mixer.adjusted(10,44,-10,-55),Decoder,green);
    label(p,mixer.adjusted(10,mixer.height()-51,-8,-29),QStringLiteral("PCM · 48 kHz"),12,green,true);
    const QString titles[] = {live?tx("Echo · AEC"):tx("Noise filter"),tx("Postfilter"),tx("HF peaks")};
    const Icon pictures[] = {Mic,Meter,Up};
    for (int i=0; i<(live?3:1); ++i) {
        const auto b = input[i+1];
        const bool enabled = live ? stages[i]->isChecked() : page.m_noiseSuppressionEnabledCb->isChecked();
        if (!enabled) box(p,b,QColor("#252e3c"),7,edge);
        label(p,b.adjusted(10,6,-29,-112),titles[i],13,enabled ? ink : sub,true);
        wave(p,b.adjusted(10,52,-10,-50),live ? pictures[i] : Meter,enabled ? blue : sub);
        const bool lag = enabled && (i==1 || !live);
        const auto value = !enabled ? tx("Off") : lag ? (live ? tx("+10 ms") : "+"+ms(SPEEX_NS_FRAME_SAMPLES/48.)) :
            i==2 ? tx("Up to −25 dB") : tx("From output");
        if (lag) icon(p,Clock,b.x()+10,b.bottom()-25,13,gold);
        label(p,b.adjusted(lag ? 27:10,111,live ? -5 : -96,-4),value,12,lag?gold:sub,lag);
    }
    drawCompressor(p);
    const int last = encoder + (profile == 2 ? 0 : 34);
    auto encoderRow = [&](int y, Icon symbol, const QString& role, const QString& format, const QString& duration) {
        icon(p,symbol,pad+2,y+5,17,blue);
        const int badge = pad + (narrow ? std::min(153,body-186) : 184);
        label(p,{pad+24,y,badge-pad-30,27},role,13,ink,true);
        box(p,{double(badge),y+3.,66,21},alpha(accent,45),5,alpha(blue,76));
        label(p,{badge,y+3,66,21},format,12,blue,true,Qt::AlignCenter);
        if (!narrow) label(p,{badge+78,y,r-267-badge,27},duration);
        if (badge+70 < r-181) label(p,{r-181,y,65,27},tx("Bitrate"),12,sub,false,Qt::AlignRight);
    };
    const auto opus = QStringLiteral("Opus");
    if (profile == 0) {
        encoderRow(encoder,Send,tx("RT · low latency"),QStringLiteral("LC3plus"),
                   tx("1.25 ms frame · %1 bytes").arg(bitrate->currentData().toInt()*5/32));
        encoderRow(last,Send,tx("Stream"),opus,tx("Stereo · 20 ms frame"));
    } else if (profile == 1) {
        encoderRow(encoder,Phone,tx("Call"),opus,tx("20 ms frame"));
        encoderRow(last,Radio,tx("Radio"),opus,tx("20 ms frame"));
    } else {
        encoderRow(encoder,Mic,tx("Voice message"),opus,QString());
    }
    line(p,{0.,last+38.},{double(w),last+38.},edge);
    const QString note = profile == 2 ? tx("Processing applies to the next recording.") :
        !profile && !dsp ? tx("Direct PCM chunks when voice activation permits.") :
        tx("¹ Block assembly takes up to 10 ms.") +
        (stages[1]->isChecked() ? tx(" Postfilter adds 10 ms.") : QString());
    label(p,{pad,last+41,body,23},note,12);
}

void AudioPathPanel::drawProbe(QPainter& p) {
    const auto& out = output[2];
    const int iy = narrow ? top+23 : input[0].y()-19;
    const auto elapsed = clock.elapsed()-probeAt;
    if (elapsed>=0 && elapsed<380) {
        QPainterPath path(output[1].center());
        path.lineTo(out.center());
        if (narrow) {
            path.lineTo(out.right()+12,out.center().y()); path.lineTo(out.right()+12,input[0].center().y());
        } else {
            path.lineTo(out.center().x(),iy); path.lineTo(input[0].center().x(),iy);
        }
        path.lineTo(input[0].center());
        for (int i=12; i>=0; --i) {
            const double t = (elapsed-i*3.)/380;
            if (t<0) continue;
            const auto center = path.pointAtPercent(path.percentAtLength(path.length()*t));
            p.setPen(Qt::NoPen); p.setBrush(alpha(t<.5?green:blue,200-15*i)); p.drawEllipse(center,4.,4.);
            if (!i) { p.setBrush(ink); p.drawEllipse(center,3.,3.); }
        }
    }
}

CompressorMonitor::Settings AudioPathPanel::monitorSettings() const {
    if (profile != 2) return {page.m_micStages[5]->isChecked(),gain->value(),rise->value()};
    return {page.m_compressorEnabledCb->isChecked(),page.m_compressorMaxGainSlider->value(),
            page.m_compressorRiseRateSlider->value(),page.m_compressorLookbackSlider->value(),
            page.m_compressorLookaheadSlider->value(),page.m_noiseSuppressionEnabledCb->isChecked() ? page.m_noiseSuppressionSpin->value() : 0};
}

void AudioPathPanel::resetCurve() {
    points = pendingPoints = 0;
    traces = {};
    curve.fill({});
    cursor->setValue(600);
    monitorError.clear();
}

void AudioPathPanel::stopMonitor() { play->setChecked(false); }

void AudioPathPanel::toggleMonitor(bool active) {
    if (!active) {
        microphone.close(); // Дожидается последнего callback, затем можно освободить очередь.
        monitor.reset();
        update();
        return;
    }
    if (!isVisible() || page.m_loading || page.m_latency) { stopMonitor(); return; }
    page.stopMicTest();
    resetCurve();
    const auto kind = profile == 2 ? CompressorMonitor::Profile::Voice :
                      profile == 1 ? CompressorMonitor::Profile::Call : CompressorMonitor::Profile::Broadcast;
    monitor = std::make_unique<CompressorMonitor>(kind,monitorSettings());
    lastPointAt = recoverAt = clock.elapsed();
    if (SoundManager::instance()->context() && !monitor->failed()) {
        // Эфир и звонок получают сигнал общего DSP. Голосовые применяют свой Speex к исходному PCM.
        const auto role = profile == 2 ? AudioCapture::Role::Meter : AudioCapture::Role::Compressor;
        microphone.open(page.m_inputCombo->currentData().toString(),role,profile == 0 ? 2 : 1,0,
            [](int,int) { return true; },[this] { monitor->submit(nullptr,0,0,true); },
            [sink=monitor.get()](const AudioCapture::Frame& f) {
                sink->submit(f.missing ? nullptr : f.pcm,f.frames,f.channels,f.gapBefore);
            });
    }
    if (!microphone.subscribed()) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA,"compressor monitor: input unavailable profile=%d",profile);
        monitorError = tx("Microphone unavailable");
        stopMonitor();
        return;
    }
    timer.setInterval(20); // Две точки по 10 мс за один блок CompressorMonitor.
}

void AudioPathPanel::updateMonitor() {
    const auto now = clock.elapsed();
    if (now >= recoverAt) {
        recoverAt = now + 200;
        microphone.recover();
    }
    std::array<Point,128> next;
    int count = 0;
    while (count < int(next.size()) && monitor->pop(next[count])) ++count;
    if (count) {
        std::move(curve.begin()+count,curve.end(),curve.begin());
        std::copy_n(next.begin(),count,curve.end()-count);
        points = std::min(int(curve.size()),points+count);
        pendingPoints = std::min(points,pendingPoints+count);
        cursor->setValue(600);
        lastPointAt = now;
        update(monitorArea());
    }
    if (monitor->failed() || (!microphone.awaitingDecision() && now-lastPointAt > 4000)) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA,"compressor monitor: no data profile=%d failed=%d",profile,monitor->failed());
        monitorError = tx("Could not read the microphone signal");
        stopMonitor();
    }
}

void AudioPathPanel::drawCompressor(QPainter& p) {
    const bool voice = profile==2;
    const bool on = (voice ? page.m_compressorEnabledCb : page.m_micStages[5])->isChecked();
    const int y = processor, right = width()-pad;
    module(p,{pad,y,body,encoder-11-y});
    label(p,{pad+45,y+3,body-185,33},tx("Compressor"),14,ink,true);
    const auto tag = !on ? tx("Bypass") : voice ? "+"+ms(page.m_compressorLookaheadSlider->value()) :
        tx("No lookahead");
    label(p,fold->geometry().adjusted(0,0,-28,0),tag,13,voice && on ? gold : sub,false,Qt::AlignRight);
    icon(p,fold->isChecked()?Down:Up,right-27,y+12,16,sub);
    if (fold->isChecked()) return;
    box(p,monitorArea(),glass);
    const int left = graph.x();
    auto x = [&](int i) { return left+(graph.width()-1)*i/600.; };
    auto level = [&](double db) { return graph.top()-std::max(-60.,db)*1.2; };
    for (int db=0; db>=-60; db-=12) {
        line(p,{x(0),level(db)},{x(600),level(db)},alpha(sub,45));
        if (db%24==0) label(p,{left-29,qRound(level(db))-8,23,16},QString::number(db),11,sub,false,Qt::AlignRight);
    }
    for (int i=0; i<=6; ++i) {
        const int dx = qRound(x(100*i));
        line(p,{double(dx),level(0)},{double(dx),double(graph.bottom())},alpha(sub,37));
        label(p,{dx-16,graph.bottom()+3,32,15},i ? QString::number(i-6) : "−"+tx("6 s"),11,sub,false,Qt::AlignCenter);
    }
    if (on) {
        p.setPen(QPen(alpha(green,176),1,Qt::DashLine));
        const double target = level(page.m_compressorTargetLevelSlider->value());
        p.drawLine(QPointF(x(0),target),QPointF(x(600),target));
    }
    QSlider* knobs[] = {voice?page.m_compressorMaxGainSlider:gain,page.m_compressorTargetLevelSlider,voice?page.m_compressorRiseRateSlider:rise};
    const QColor colors[] = {gold,green,blue};
    const QString units[] = {tx(" dB"),tx(" dBFS"),tx("×/s")};
    const int area = (body-(narrow?12:228))/3;
    for (int i=0; i<3; ++i) {
        const int mid = knobs[i]->geometry().center().x();
        label(p,{mid-area/2,y+224,area,20},knobs[i]->accessibleName(),12,sub,false,Qt::AlignCenter);
        label(p,{mid-area/2,y+297,area,22},QString::number(knobs[i]->value())+units[i],13,colors[i],true,Qt::AlignCenter);
    }
    if (!narrow) line(p,{right-216.,y+244.},{right-216.,y+301.},edge);
    label(p,more->geometry().adjusted(0,0,-15,0),voice ? tx("Analysis window") : tx("Speech detector · VAD"),12,blue,true);
    icon(p,more->isChecked()?Up:Down,more->geometry().right()-15,more->y()+6,14,blue);
    if (more->isChecked()) {
        const int extra = encoder-77;
        if (voice) for (auto* control : {page.m_compressorLookbackSlider,page.m_compressorLookaheadSlider}) {
            label(p,{pad+14,control->y(),100,22},control->accessibleName());
            label(p,{right-83,control->y(),72,22},ms(control->value()),12,ink,true,Qt::AlignRight);
        } else {
            label(p,{pad+205,extra,body-304,27},tx("Gain limit"),12,sub,false,Qt::AlignRight);
            label(p,{pad+14,extra+29,body-28,28},tx("Gating gain growth does not mute the microphone."));
        }
    }
}

void AudioPathPanel::drawMonitor(QPainter& p) {
    const int y = processor, right = width()-pad;
    const auto mic = play->geometry();
    const QColor tint = monitor ? green : play->isEnabled() ? ink : sub;
    box(p,mic,monitor ? alpha(green,28) : panel,4);
    icon(p,monitor ? Pause : Mic,mic.x()+5,mic.y()+4,15,tint);
    label(p,mic.adjusted(22,0,-3,0),monitor ? tx("Pause") : tx("Microphone"),12,tint,true,Qt::AlignCenter);
    const int first = int(curve.size())-points;
    const bool valid = position >= first && monitorError.isEmpty();
    const auto& s = curve[position];
    auto number = [this](double n) { return (n>0 ? QStringLiteral("+") : QString())+locale().toString(n,'f',1); };
    const int pitch = (body-121)/3;
    auto read = [&](int i, const QString& name, const QColor& c, double value) {
        const int x = pad+113+pitch*i;
        const QString text = !valid ? QStringLiteral("—") :
            (i<2 && value <= -96 ? QStringLiteral("−∞") : number(value)) + (narrow ? QString() : i==2 ? tx(" dB") : tx(" dBFS"));
        box(p,QRect(x,y+56,7,7),c,2);
        const int title = narrow ? 0 : i==2 ? 61 : 44;
        if (title) label(p,{x+12,y+50,title,18},name,12);
        label(p,{x+12+title,y+50,pitch-15-title,18},text,12,c,true);
    };
    read(0,tx("Input"),blue,s.input);
    read(1,tx("Output"),green,s.output);
    read(2,tx("Gain"),gold,s.gain);
    const int left = graph.x();
    double floor = 0, ceil = 5;
    for (auto& point : curve) {
        floor = std::min(floor,5*std::floor(point.gain/5));
        ceil = std::max(ceil,5*std::ceil(point.gain/5));
    }
    auto x = [&](int i) { return left+(graph.width()-1)*i/600.; };
    auto level = [&](double db) { return graph.top()-std::max(-60.,db)*1.2; };
    auto amp = [&](double db) { return graph.bottom()-(db-floor)*gainHeight/(ceil-floor); };
    for (double n : {floor,ceil}) label(p,{left-33,qRound(amp(n))-8,27,16},QString::number(n),11,gold,false,Qt::AlignRight);
    if (valid) line(p,{x(position),level(0)-3},{x(position),amp(floor)+1},alpha(ink,166));
    if (points) drawTraces(p,floor,ceil);
    if (valid) {
        auto dot = [&](QColor color, double y) {
            p.setPen(Qt::NoPen); p.setBrush(color); p.drawEllipse(QPointF(x(position),y),3.,3.);
        };
        dot(blue,level(s.input)); dot(green,level(s.output)); dot(gold,amp(s.gain));
    }
    if (!points || !monitorError.isEmpty()) {
        const auto hint = !monitorError.isEmpty() ? monitorError : page.m_latency ? tx("Latency test in progress") :
            monitor ? tx("Waiting for microphone…") :
            tx("Press Microphone to see the signal");
        label(p,graph.adjusted(0,0,0,-38),hint,12,monitorError.isEmpty()?sub:gold,false,Qt::AlignCenter);
    }
    for (int i=0; i<2; ++i) {
        const auto color = i ? green : blue;
        const int a = right-72+i*31;
        const auto member = i ? &Point::output : &Point::input;
        for (int j=0; j<28; ++j)
            p.fillRect(a-3,graph.bottom()-4-j*4,11,3,valid && s.*member>=-60+j*60./28 ? color : edge);
        if (valid) {
            const auto range = CompressorMonitor::levelRange(&curve[first],&s,member);
            const auto meterY = [&](double db) { return graph.bottom()-2-std::clamp((db+60)/60,0.,1.)*109; };
            const double lo = meterY(range.low), hi = meterY(range.high), current = meterY(s.*member);
            line(p,{a+12.,meterY(-60)},{a+12.,meterY(0)},alpha(edge,140),4);
            if (lo>hi) line(p,{a+12.,hi},{a+12.,lo},variation,4);
            if (s.*member>-60) line(p,{a-4.,current},{a+7.,current},ink,1.5);
        }
        label(p,{a-10,graph.bottom()+1,31,16},i?tx("Out"):tx("In"),11,color,true,Qt::AlignCenter);
    }
}

void AudioPathPanel::drawTraces(QPainter& painter, double low, double high) {
    // Целый шаг внутри слоя исключает накопление ошибок при прокрутке на дробном масштабе.
    // Растягиваем только готовую картинку. Сами точки остаются в исходном разрешении 10 мс.
    const int last = int(curve.size())-1, first = last+1-points;
    const double dpr = devicePixelRatioF();
    const int step = std::max(1,int(std::ceil((graph.width()-1)*dpr/last)));
    const double sx = double(step*last)/(graph.width()-1);
    const int margin = int(std::ceil(2*sx));
    const int marginY = int(std::ceil(2*dpr));
    const QSize size(step*last+2*margin,int(std::ceil(graph.height()*dpr))+2*marginY);
    const bool rebuild = traces.isNull() || traceWidth!=graph.width() || traceDpr!=dpr;
    const bool rescaleGain = traceLow!=low || traceHigh!=high;
    if (rebuild || rescaleGain || pendingPoints) {
        if (traces.size()!=size) traces = QPixmap(size);
        if (traces.isNull()) {
            DEBUG_WARN(DEBUG_CATEGORY_MEDIA,"compressor graph: cannot allocate layer %dx%d",size.width(),size.height());
            return;
        }
        const int shift = pendingPoints*step;
        const bool full = rebuild || pendingPoints>=points || shift+6*margin>=size.width();
        if (full) traces.fill(Qt::transparent);
        else traces.scroll(-shift,0,traces.rect());
        QPainter p(&traces);
        p.setRenderHint(QPainter::Antialiasing);
        // После сдвига восстанавливаем оба конца с запасом на скруглённые стыки пера.
        const int border = 2*margin;
        if (!full) {
            const QRect start(0,0,border,size.height()), end(size.width()-shift-border,0,shift+border,size.height());
            QRegion dirty = QRegion(start)+end;
            // Смена диапазона усиления не меняет ни входной, ни выходной сигнал.
            if (rescaleGain) {
                const int y = int(std::floor((graph.height()-1-gainHeight)*dpr));
                dirty += QRect(0,y,size.width(),size.height()-y);
            }
            p.setClipRegion(dirty);
            p.setCompositionMode(QPainter::CompositionMode_Source);
            p.fillRect(traces.rect(),Qt::transparent);
            p.setCompositionMode(QPainter::CompositionMode_SourceOver);
        }
        p.translate(margin,marginY);
        p.scale(sx,dpr);
        const int overlap = 1+2*border/step;
        const auto x = [&](int i) { return i*step/sx; };
        auto trace = [&](QColor color, double Point::*member, bool gainPlot) {
            const auto y = [&](int i) {
                const auto db = curve[i].*member;
                return gainPlot ? graph.height()-1-(db-low)*gainHeight/(high-low) : -std::max(-60.,db)*1.2;
            };
            QPainterPath path, fill;
            auto segment = [&](int begin,int end) {
                begin = std::max(begin,first);
                for (int i=begin; i<=end; ++i) {
                    const bool open = i==begin || curve[i].gap;
                    const QPointF point(x(i),y(i));
                    if (open) path.moveTo(point); else path.lineTo(point);
                    if (gainPlot) continue;
                    if (open) fill.moveTo(point.x(),72);
                    fill.lineTo(point);
                    if (i==end || curve[i+1].gap) { fill.lineTo(point.x(),72); fill.closeSubpath(); }
                }
            };
            if (full || (gainPlot && rescaleGain)) segment(first,last);
            else { segment(0,overlap); segment(last-pendingPoints-overlap,last); }
            if (!gainPlot) {
                QLinearGradient g(0,0,0,72);
                g.setColorAt(0,alpha(color,78)); g.setColorAt(1,alpha(color,0));
                p.fillPath(fill,g);
            }
            p.strokePath(path,QPen(color,gainPlot?1.6:1.25,Qt::SolidLine,Qt::RoundCap,Qt::RoundJoin));
        };
        trace(blue,&Point::input,false); trace(green,&Point::output,false); trace(gold,&Point::gain,true);
        DEBUG_TRACE(DEBUG_CATEGORY_MEDIA,"compressor graph: points=%d new=%d full=%d rescale_gain=%d step=%d size=%dx%d",
                    points,pendingPoints,full,rescaleGain,step,size.width(),size.height());
        traceWidth = graph.width(); traceDpr = dpr; traceLow = low; traceHigh = high;
        pendingPoints = 0;
    }
    painter.save();
    painter.setRenderHint(QPainter::SmoothPixmapTransform);
    painter.drawPixmap(QRectF(graph.left()-margin/sx,graph.top()-marginY/dpr,size.width()/sx,size.height()/dpr),traces,traces.rect());
    painter.restore();
}

void AudioPathPanel::drawHistory(QPainter& p) {
    const int y = plot.top();
    label(p,{pad+12,y-27,128,22},tx("Latency, ms"),13,ink,true);
    label(p,{pad+145,y-27,body-159,22},tx("Sample")+"   ·   P95   ·   "+tx("Glitch"),12,sub,false,Qt::AlignRight);
    const double high = std::max(stats.p95,*std::max_element(history.cbegin(),history.cend()));
    const auto peak = std::max(5.,std::ceil(high/5)*5);
    auto x = [&](int i) { return plot.left()+i*double(plot.width()-1)/std::max(1,int(history.size())-1); };
    auto h = [&](double n) { return plot.bottom()-n*(plot.height()-1)/peak; };
    for (int i=0; i<=4; ++i) {
        const double n = peak*i/4;
        line(p,{x(0),h(n)},{double(plot.right()),h(n)},alpha(sub,60));
        label(p,{pad+2,qRound(h(n))-9,36,18},locale().toString(n,'f',1),11,sub,false,Qt::AlignRight);
    }
    if (stats.detected) {
        p.setPen(QPen(blue,1,Qt::DashLine));
        p.drawLine(QPointF(x(0),h(stats.p95)),QPointF(plot.right(),h(stats.p95)));
    }
    for (int i=0; i<history.size(); ++i) {
        if (history[i]<0) {
            const double a = x(i), b = h(0);
            p.setPen(Qt::NoPen); p.setBrush(history[i]==-2 ? gold : sub);
            p.drawPolygon(QPolygonF({{a-4,b},{a,b-8},{a+4,b}}));
        } else {
            if (i && history[i-1]>=0) line(p,{x(i-1),h(history[i-1])},{x(i),h(history[i])},green,1.7);
            p.setPen(Qt::NoPen); p.setBrush(green); p.drawEllipse(QPointF(x(i),h(history[i])),2.,2.);
        }
    }
    const int i = mark->value();
    line(p,{x(i),h(0)},{x(i),h(peak)},sub);
    const QString value = history[i]>=0 ? ms(history[i]) : history[i]==-2 ? tx("Glitch") : tx("No response");
    label(p,{pad+15,plot.bottom()+6,body-30,22},tx("Probe %1 · %2").arg(
          stats.detected+stats.missed+stats.broken-history.size()+i+1).arg(value),12,ink,true,Qt::AlignCenter);
}
