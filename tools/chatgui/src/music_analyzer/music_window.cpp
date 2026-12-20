#include "music_window.h"
#include "music_chart.h"
#include "../audio_capture.h"
#include "../audio_capture_lease.h"
#include "../mp3_group_player.h"
#include "../sound_manager.h"
#include "debug_config.h"
#include <QApplication>
#include <QComboBox>
#include <QHideEvent>
#include <QLabel>
#include <QPushButton>
#include <QSignalBlocker>
#include <QTimer>
#include <QVBoxLayout>

struct MusicWindow::Impl {
    MusicWindow& window;
    Mp3GroupPlayer* network;
    SoundManager* sound = SoundManager::instance();
    Music::Stream stream{QCoreApplication::applicationDirPath() + QStringLiteral("/music_models")};
    AudioCaptureLease lease;
    AudioCapture capture;
    QTimer timer;
    QComboBox* source = new QComboBox(&window);
    QPushButton* mic = new QPushButton(&window);
    Music::Chart* chart = new Music::Chart(&window);
    QLabel *drive = new QLabel(&window), *section = new QLabel(&window), *tempo = new QLabel(&window);
    QLabel *position = new QLabel(&window), *status = new QLabel(&window);
    QPushButton* anchor = new QPushButton(tr("Phrase start"), &window);
    QString input, inputName, problem;
    int64_t recoverAt = 0, paintAt = 0, labelsAt = 0;
    int attached = -1;

    Impl(MusicWindow& owner, Mp3GroupPlayer* player) : window(owner), network(player) {
        window.setWindowTitle(tr("Music analyzer"));
        window.setObjectName("musicAnalyzer");
        window.resize(1040, 630);
        window.setStyleSheet(QStringLiteral(R"(
            QWidget#musicAnalyzer { background: #101923; }
            QLabel { color: #b6c8d6; font-size: 13px; }
            QLabel#drive { font-size: 26px; font-weight: bold; color: #67e1cb; }
            QLabel#section { font-size: 16px; font-weight: bold; color: #ffba78; }
            QLabel#tempo { font-size: 19px; font-weight: bold; color: #e6f4ff; }
            QPushButton, QComboBox { color: #d7ecf7; background: #1c3041; border: 1px solid #37526a;
                                    border-radius: 5px; padding: 6px 9px; font-size: 13px; }
            QComboBox { padding-right: 22px; }
            QComboBox QAbstractItemView { background: #1c3041; color: #e2ecf5; selection-background-color: #376076; }
            QComboBox::drop-down { border: none; width: 20px; }
            QComboBox::down-arrow { image: url(:/icons/chevron-down.xpm); width: 10px; height: 6px; }
            QPushButton:hover, QPushButton:focus, QComboBox:focus { border-color: #6ad8d1; }
            QPushButton:disabled { color: #8496a7; }
            QPushButton:checked { background: #664333; border-color: #ffac70; }
        )"));
        auto* layout = new QVBoxLayout(&window);
        layout->setContentsMargins(15, 13, 15, 12);
        auto* top = new QHBoxLayout;
        layout->addLayout(top);
        source->setObjectName("musicSource");
        source->addItems({tr("MP3 · Host"), tr("MP3 · Listener"), tr("Microphone")});
        mic->setObjectName("musicListen");
        mic->setCheckable(true); mic->setText(tr("Listen to microphone"));
        top->addWidget(source); top->addWidget(mic);
        top->addStretch();
        tempo->setObjectName("tempo"); top->addWidget(tempo); top->addSpacing(14);
        drive->setObjectName("drive");
        drive->setToolTip(tr("Drive from rhythm and, when available, DEAM. Green shows drive (0–100), violet shows DEAM (1–9)."));
        top->addWidget(new QLabel(tr("Drive"), &window)); top->addWidget(drive);
        section->setObjectName("section");
        top->addSpacing(10); top->addWidget(section);
        layout->addWidget(chart, 1);
        auto* settings = new QHBoxLayout;
        layout->addLayout(settings);
        auto* bars = new QComboBox(&window);
        bars->addItems({QStringLiteral("4"), QStringLiteral("8"), QStringLiteral("16")});
        bars->setCurrentIndex(1);
        settings->addWidget(new QLabel(tr("Bars per phrase"), &window)); settings->addWidget(bars);
        settings->addWidget(anchor);
        anchor->setToolTip(tr("Anchor the current beat, or click a past beat on the chart"));
        auto* reset = new QPushButton(tr("Auto"), &window);
        auto* half = new QPushButton(QStringLiteral("÷2"), &window);
        auto* twice = new QPushButton(QStringLiteral("×2"), &window);
        auto* history = new QComboBox(&window);
        history->addItem(tr("History ×%1").arg(QStringLiteral("½")), .5);
        for (auto n : {1, 2, 4, 8}) history->addItem(tr("History ×%1").arg(n), n);
        settings->addWidget(reset); settings->addWidget(half); settings->addWidget(twice);
        settings->addStretch(); settings->addWidget(history);
        auto* bottom = new QHBoxLayout;
        bottom->addWidget(position); bottom->addStretch(); bottom->addWidget(status); layout->addLayout(bottom);
        QObject::connect(bars, &QComboBox::currentTextChanged, &window, [this](const QString& v) { chart->setBars(v.toInt()); });
        QObject::connect(history, &QComboBox::currentTextChanged, &window, [this, history] { chart->setHistory(history->currentData().toDouble()); });
        QObject::connect(anchor, &QPushButton::clicked, &window, [this] { chart->anchor(chart->now()); });
        QObject::connect(reset, &QPushButton::clicked, &window, [this] { chart->changeTempo(0); });
        QObject::connect(half, &QPushButton::clicked, &window, [this] { chart->changeTempo(-1); });
        QObject::connect(twice, &QPushButton::clicked, &window, [this] { chart->changeTempo(1); });
        QObject::connect(source, &QComboBox::currentTextChanged, &window, [this] { attach(); });
        QObject::connect(mic, &QPushButton::clicked, &window, [this](bool on) { if (on) listen(); else window.stopMicrophone(); });
        QObject::connect(sound, &SoundManager::contextAboutToReset, &window, &MusicWindow::stopMicrophone);
        QObject::connect(sound, &SoundManager::devicesChanged, &window, [this] {
            if (lease.held() && input != sound->captureDevice()) {
                window.stopMicrophone();
                problem = tr("Input changed. Start listening again.");
            }
        });
        timer.setInterval(8); timer.setTimerType(Qt::PreciseTimer);
        QObject::connect(&timer, &QTimer::timeout, &window, [this] { tick(); });
    }

    void stopMic() {
        if (lease.held()) {
            capture.close();
            lease.release();
            DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "Music analyzer: local microphone released");
            attached = -1;
        }
        mic->setChecked(false); mic->setText(tr("Listen to microphone"));
    }
    void detach() {
        timer.stop();
        if (attached == Host) sound->observeMusic({});
        if (attached == Listener) network->observeMusic({});
        stopMic();
        attached = -1; stream.clear(); chart->clear();
        problem.clear();
    }
    void attach() {
        detach();
        const int chosen = source->currentIndex();
        mic->setVisible(chosen == Microphone);
        if (chosen == Host) sound->observeMusic(stream.observer());
        else if (chosen == Listener) network->observeMusic(stream.observer());
        attached = chosen == Microphone ? -1 : chosen;
        paintAt = labelsAt = 0;
        timer.start(); tick();
        DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "Music analyzer: source=%s", qPrintable(source->currentText()));
    }
    void listen() {
        problem.clear();
        if (!lease.acquire() || !sound->context()) {
            DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "Music analyzer: microphone busy or unavailable");
            stopMic(); problem = tr("Microphone busy or unavailable");
            return;
        }
        stream.clear(); chart->clear();
        input = sound->captureDevice();
        capture.open(input, AudioCapture::Role::Meter, 1, 0, [](int, int) { return true; }, [] {},
            [this](const AudioCapture::Frame& f) {
                stream.microphone(f.missing ? nullptr : f.pcm, f.frames, f.channels, f.timeUs, f.route, f.gapBefore || f.lostBefore);
            });
        if (!capture.subscribed()) {
            DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "Music analyzer: microphone subscription failed");
            stopMic(); problem = tr("Cannot open microphone");
            return;
        }
        inputName.clear();
        for (const auto& device : SoundManager::enumerateCaptureDevices()) {
            if (input.isEmpty() ? device.isDefault : input == device.id) { inputName = device.name; break; }
        }
        attached = Microphone;
        mic->setChecked(true); mic->setText(tr("Stop microphone"));
        DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "Music analyzer: listening to local microphone, running=%d", capture.running());
    }
    void tick() {
        auto now = Mp3SpectrumTap::nowUs();
        if (capture.subscribed() && now >= recoverAt) {
            capture.recover(); recoverAt = now + 250000;
        }
        int64_t attackAt = 0;
        stream.drain([this] { chart->clear(); }, [&](const Music::DrumFrame& frame) {
            chart->appendDrums(frame);
            const auto& p = frame.probability;
            emit window.drumProbabilities(frame.atUs, p[0], p[1], p[2]);
            for (int row = 0; row < int(frame.events.size()); ++row) {
                const auto& event = frame.events[row];
                if (event.start != frame.index && !event.final) continue;
                if (event.start == frame.index && !attackAt) attackAt = event.atUs;
                DEBUG_TRACE(DEBUG_CATEGORY_MEDIA, "Music analyzer: drum=%s onset_us=%lld %s probability=%.3f strength=%.3f",
                            row == 0 ? "kick" : row == 1 ? "snare" : "hi-hat", (long long)event.atUs,
                            event.final ? "final" : "attack", event.probability, event.strength);
                emit window.drumHit(event.atUs, row, event.probability, event.strength, event.final);
            }
        }, [this](const Music::Result& result) {
            chart->append(result);
            for (int i = 0; i < int(result.columns.size()); ++i) {
                const auto time = stream.startUs() + (result.index + i) * 20000;
                const auto& motion = result.columns[i].motion;
                emit window.driveChanged(time, qRound(motion.drive));
                if (motion.arousal > 0) emit window.arousalChanged(time, motion.arousal);
            }
        });
        const bool active = stream.endUs() && now - stream.endUs() < 200000;
        // PCM плеера может прийти заранее. Перерисовываем, когда курсор дойдёт до атаки.
        if (attackAt) paintAt = std::min(paintAt, attackAt);
        if (now >= paintAt && stream.startUs()) {
            chart->setTime((std::min(now, stream.endUs()) - stream.startUs()) * 1e-6);
            paintAt = now + 15000;
            if (attackAt > now) paintAt = std::min(paintAt, attackAt);
        }
        if (now < labelsAt) return;
        labelsAt = now + 60000;
        QString name;
        if (attached == Microphone) name = inputName;
        if (attached == Host || attached == Listener) name = network->trackTitle(attached == Listener);
        const auto title = name.isEmpty() ? tr("Music analyzer") : tr("Music analyzer") + QStringLiteral(" — ") + name;
        if (title != window.windowTitle()) window.setWindowTitle(title);
        const auto& r = chart->last();
        bool valid = chart->ready() && active;
        drive->setText(valid ? QString::number(qRound(r.columns.back().motion.drive)) + QStringLiteral("/100") : QStringLiteral("—"));
        section->setText(valid ? chart->phaseName(r.columns.back().motion.phase) : QString());
        position->setText(chart->position());
        anchor->setEnabled(chart->bpm() > 0);
        tempo->setText(chart->bpm() ? QStringLiteral("%1 BPM").arg(chart->bpm(), 0, 'f', 1) : QStringLiteral("— BPM"));
        QString msg;
        if (!problem.isEmpty()) msg = problem;
        else if (attached < 0) msg = tr("Local analysis only · no recording or playback");
        else if (stream.failed()) msg = tr("Model error · attacks only");
        else if (attached == Microphone && !capture.running()) msg = tr("Waiting for microphone…");
        else if (!active) msg = tr("Waiting for audio");
        else if (!stream.ready()) msg = tr("Loading models · attacks available");
        else if (!chart->ready()) msg = tr("Analyzing…");
        else if (r.loading) msg = tr("Loading xumx · frequency bands");
        else msg = QStringLiteral("%1 · %2 · %3")
            .arg(r.beatNet ? QStringLiteral("BeatNet+") : tr("Onsets"), r.stems ? QStringLiteral("xumx") : tr("Frequency bands"))
            .arg(tr("%1 ms compute").arg(qRound(r.processingMs)));
        if (valid && r.columns.back().motion.arousal > 0) msg += QStringLiteral(" · DEAM");
        status->setText(msg);
    }
};

MusicWindow::MusicWindow(QWidget* parent, Mp3GroupPlayer* network)
    : QWidget(parent, Qt::Window), d(std::make_unique<Impl>(*this, network)) {}
MusicWindow::~MusicWindow() { d->detach(); }
void MusicWindow::open(Source source) {
    if (!isVisible() || source != d->source->currentIndex()) {
        QSignalBlocker block(d->source);
        d->source->setCurrentIndex(source);
        d->attach();
    }
    showNormal(); raise(); activateWindow();
}
void MusicWindow::stopMicrophone() {
    if (d->lease.held()) {
        d->stopMic(); d->stream.clear(); d->chart->clear();
    }
}
void MusicWindow::hideEvent(QHideEvent* e) {
    d->detach();
    QWidget::hideEvent(e);
}
