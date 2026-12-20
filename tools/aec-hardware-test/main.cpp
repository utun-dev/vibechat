#include "hardware_session.h"
#include "spectrogram.h"
#include "audio_diagnostics.h"
#include "debug_config.h"
#include "engine.h"
#include "tx_panel.h"

#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QCommandLineParser>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QSettings>
#include <QSignalBlocker>
#include <QSlider>
#include <QSpinBox>
#include <QTimer>
#include <QVBoxLayout>

#include <cstdio>
#include <cmath>
#include <cstring>
#include <cwchar>
#include <limits>
#include <optional>

namespace aec_test {

struct RunOptions {
    QString file, receiver;
    int startAtMs = 0, durationMs = 0, volume = 35;
    std::optional<int> referenceOffsetMs, hihatDelayMs;
    HihatConfig hihat;
    AecProfile profile = AecProfile::mumbleMixed;
    bool autoStart = true, lowLatency = false, exitAfterRun = false, residualEcho = false, agc = false;
};

class Window : public QWidget {
public:
    explicit Window(const RunOptions& options)
        : m_options(options), m_autoPending(options.autoStart), m_autoReceiver(options.receiver) {
        setWindowTitle(tr("Аппаратный тест AEC"));
        resize(680, 550);
        auto* layout = new QVBoxLayout(this);
        auto* form = new QFormLayout;
        auto* file = new QHBoxLayout;
        m_file = new QLineEdit(this);
        m_file->setReadOnly(true);
        m_file->setText(options.file);
        m_choose = new QPushButton(tr("Выбрать MP3…"), this);
        connect(m_choose, &QPushButton::clicked, this, [this] {
            const auto path = QFileDialog::getOpenFileName(this, tr("Стерео MP3"), {}, tr("MP3 (*.mp3 *.MP3)"));
            if (!path.isEmpty()) m_file->setText(path);
        });
        file->addWidget(m_file, 1); file->addWidget(m_choose);
        form->addRow(tr("Дорожка"), file);
        m_repeat = new QCheckBox(tr("Повторять"), this);
        m_repeat->setChecked(true);
        form->addRow(m_repeat);
        m_volume = new QSlider(Qt::Horizontal, this);
        m_volume->setRange(0, 100); m_volume->setValue(options.volume);
        connect(m_volume, &QSlider::valueChanged, this, [this](int percent) { m_session.setVolume(percent); });
        form->addRow(tr("Громкость колонок"), m_volume);
        m_input = new QComboBox(this); m_output = new QComboBox(this);
        form->addRow(tr("Микрофон"), m_input);
        auto* outputs = new QHBoxLayout;
        m_refresh = new QPushButton(tr("Обновить"), this);
        outputs->addWidget(m_output, 1); outputs->addWidget(m_refresh);
        connect(m_refresh, &QPushButton::clicked, this, &Window::refreshDevices);
        form->addRow(tr("Выход"), outputs);
        m_mode = new QComboBox(this);
#ifdef __linux__
        m_mode->addItem(tr("Обычный · PulseAudio / PipeWire"));
        m_mode->addItem(tr("Низкая задержка · Direct ALSA"));
#else
        m_mode->addItem(tr("Обычный · WASAPI Shared"));
        m_mode->addItem(tr("Низкая задержка · WaveRT"));
#endif
        form->addRow(tr("Режим"), m_mode);
        m_profile = new QComboBox(this);
        auto addProfile = [&](const QString& name, AecProfile profile) { m_profile->addItem(name, int(profile)); };
        addProfile(tr("Mumble · Speex, сведённый референс"), AecProfile::mumbleMixed);
        addProfile(tr("Mumble · Speex, стереореференс"), AecProfile::mumbleStereo);
        if (WebRtcEcho::available()) addProfile(tr("WebRTC · AEC3, стереореференс"), AecProfile::webrtc);
        if (LocalVqeEcho::available()) addProfile(tr("LocalVQE · v1.3, моно 16 кГц"), AecProfile::localvqe);
        addProfile(tr("Legacy · Speex по временным меткам"), AecProfile::legacy);
        m_profile->setCurrentIndex(m_profile->findData(int(options.profile)));
        form->addRow(tr("Тракт AEC"), m_profile);
        m_offset = new QSpinBox(this);
        m_offset->setRange(-100, 200); m_offset->setSuffix(tr(" мс"));
        m_offset->setToolTip(tr("Положительная поправка берёт более ранний референс выхода."));
        m_offset->setValue(m_preferences.value(QStringLiteral("standard-offset-ms"), 0).toInt());
        connect(m_mode, qOverload<int>(&QComboBox::currentIndexChanged), this, [this](int) {
            m_offset->setValue(m_preferences.value(offsetKey(), 0).toInt());
        });
        connect(m_offset, qOverload<int>(&QSpinBox::valueChanged), this, [this](int value) {
            m_preferences.setValue(offsetKey(), value);
            m_session.setOffset(value);
        });
        m_mode->setCurrentIndex(options.lowLatency ? 1 : 0);
        if (options.referenceOffsetMs) {
            const QSignalBlocker blocker(m_offset);
            m_offset->setValue(*options.referenceOffsetMs);
        }
        m_offsetLabel = new QLabel(tr("Поправка референса (legacy)"), this);
        form->addRow(m_offsetLabel, m_offset);
        m_bypass = new QCheckBox(tr("Обойти AEC · отправлять сырой микрофон"), this);
        m_bypass->setToolTip(tr("Для сравнения. Фильтр продолжает адаптироваться, а по RTLA идёт сигнал без его обработки."));
        connect(m_bypass, &QCheckBox::toggled, this, [this](bool bypass) { m_session.setBypassAec(bypass); });
        form->addRow(m_bypass);
        m_agc = new QCheckBox(tr("Автоусиление микрофона"), this);
        m_agc->setToolTip(tr("Использует AGC выбранного тракта. Усиление может вернуть остатки музыки на выход."));
        m_agc->setChecked(options.agc);
        form->addRow(m_agc);
        m_hihatArm = new QCheckBox(tr("Эксперимент ВЧ"), this);
        m_hihatWet = new QCheckBox(tr("Приглушать всплески (A/B)"), this);
        m_hihatArm->setChecked(options.hihat.armed); m_hihatWet->setChecked(options.hihat.enabled);
        m_hihatOptions = new QWidget(this);
        auto* hf = new QHBoxLayout(m_hihatOptions);
        hf->setContentsMargins(0, 0, 0, 0);
        m_hihatFft = new QComboBox(this);
        m_hihatFft->addItems({QStringLiteral("960 / +10 мс"), QStringLiteral("480 / +5 мс")});
        m_hihatFft->setCurrentIndex(options.hihat.fft == 480);
        auto spin = [&](const QString& name, const QString& suffix, int min, int max, int step, int value) {
            auto* control = new QSpinBox(this);
            control->setRange(min, max); control->setSingleStep(step); control->setValue(value); control->setSuffix(suffix);
            control->setAccessibleName(name);
            hf->addWidget(new QLabel(name, this)); hf->addWidget(control);
            return control;
        };
        hf->addWidget(new QLabel(tr("FFT"), this)); hf->addWidget(m_hihatFft);
        m_hihatHz = spin(tr("От"), tr(" Гц"), 1000, 16000, 100, options.hihat.startHz);
        m_hihatDelay = spin(tr("Эхо"), tr(" мс"), -1, 120, 1, options.hihatDelayMs.value_or(-1));
        m_hihatDelay->setSpecialValueText(tr("Авто"));
        m_hihatMax = spin(tr("Макс."), tr(" дБ"), 0, 30, 1, options.hihat.maxDb);
        auto* switches = new QHBoxLayout;
        switches->addWidget(m_hihatArm); switches->addWidget(m_hihatWet); switches->addStretch();
        m_spectrumButton = new QPushButton(tr("Спектрограммы"), this);
        switches->addWidget(m_spectrumButton);
        m_spectrogram = new Spectrogram(this);
        form->addRow(switches); form->addRow(m_hihatOptions);
        connect(m_hihatArm, &QCheckBox::toggled, this, [this](bool) { updateUi(); });
        connect(m_hihatWet, &QCheckBox::toggled, this, [this](bool enabled) { m_session.setHihatEnabled(enabled); });
        connect(m_spectrumButton, &QPushButton::clicked, m_spectrogram, &QWidget::show);
        auto* drawTimer = new QTimer(this);
        connect(drawTimer, &QTimer::timeout, this, [this] {
            SpectrumColumn column;
            bool changed = false;
            while (m_session.takeSpectrum(column)) { m_spectrogram->append(column); changed = true; }
            if (changed) m_spectrogram->update();
        });
        drawTimer->start(33);
        layout->addLayout(form);

        m_rtla = new rtla::TxPanel(QStringLiteral("AEC test"), this);
        m_rtla->setDestination(options.receiver);
        layout->addWidget(m_rtla);
        auto* buttons = new QHBoxLayout;
        m_start = new QPushButton(tr("Старт"), this);
        m_stop = new QPushButton(tr("Стоп"), this);
        buttons->addWidget(m_start); buttons->addWidget(m_stop); buttons->addStretch();
        connect(m_start, &QPushButton::clicked, this, &Window::start);
        connect(m_stop, &QPushButton::clicked, this, [this] { m_session.stop(); updateUi(tr("Остановлен")); });
        layout->addLayout(buttons);
        m_status = textLabel(layout);
        m_routes = textLabel(layout);
        m_metrics = textLabel(layout);
        layout->addStretch();
        connect(m_profile, qOverload<int>(&QComboBox::currentIndexChanged), this, [this](int) { updateUi(); });
        updateUi();
        auto* timer = new QTimer(this);
        connect(timer, &QTimer::timeout, this, &Window::tick);
        timer->start(100);
        QTimer::singleShot(0, this, &Window::refreshDevices);
    }

private:
    QLabel* textLabel(QVBoxLayout* layout) {
        auto* label = new QLabel(this);
        label->setWordWrap(true);
        label->setTextFormat(Qt::PlainText);
        label->setTextInteractionFlags(Qt::TextSelectableByMouse);
        layout->addWidget(label);
        return label;
    }

    AecProfile profile() const { return AecProfile(m_profile->currentData().toInt()); }

    QString offsetKey() const { return m_mode->currentIndex() ? QStringLiteral("low-offset-ms") : QStringLiteral("standard-offset-ms"); }

    static void setRoutes(QComboBox* box, const std::vector<AudioRoute>& routes, const ma_device_id* old) {
        box->clear();
        int preferred = 0, selected = -1;
        for (const auto& route : routes) {
            if (route.preferred) preferred = box->count();
#ifdef __linux__
            if (old && std::strcmp(old->pulse, route.id.pulse) == 0) selected = box->count();
#else
            if (old && std::wcscmp(old->wasapi, route.id.wasapi) == 0) selected = box->count();
#endif
            box->addItem(route.name);
        }
        box->setCurrentIndex(selected >= 0 ? selected : preferred);
    }

    void refreshDevices() {
        if (m_session.state() != HardwareSession::State::idle) return;
        const auto in = m_input->currentIndex() >= 0 ? std::optional(m_inputs[m_input->currentIndex()].id) : std::nullopt;
        const auto out = m_output->currentIndex() >= 0 ? std::optional(m_outputs[m_output->currentIndex()].id) : std::nullopt;
        const auto error = HardwareSession::enumerate(m_inputs, m_outputs);
        setRoutes(m_input, m_inputs, in ? &*in : nullptr);
        setRoutes(m_output, m_outputs, out ? &*out : nullptr);
        updateUi(error.isEmpty() ? tr("Готов к запуску") : error);
        if (!error.isEmpty() && m_options.exitAfterRun) QCoreApplication::exit(1);
    }

    void start() {
        if (m_file->text().isEmpty()) { m_status->setText(tr("Выберите стереофайл MP3.")); return; }
        const int in = m_input->currentIndex(), out = m_output->currentIndex();
        if (in < 0 || out < 0) { m_status->setText(tr("Выберите микрофон и выход.")); return; }
        Settings settings;
        settings.file = m_file->text(); settings.input = m_inputs[in]; settings.output = m_outputs[out];
        settings.lowLatency = m_mode->currentIndex() != 0; settings.repeat = m_repeat->isChecked();
        settings.bypassAec = m_bypass->isChecked();
        settings.profile = profile();
        const bool legacy = settings.profile == AecProfile::legacy;
        settings.residualEcho = legacy && m_options.residualEcho;
        settings.agc = !legacy && settings.profile != AecProfile::localvqe && m_agc->isChecked();
        settings.volume = m_volume->value(); settings.offsetMs = m_offset->value();
        const bool autoDelay = m_hihatDelay->value() < 0;
        const int manualMs = autoDelay ? (settings.lowLatency ? 23 : 29) : m_hihatDelay->value();
        settings.hihat = {m_hihatFft->currentIndex() ? 480 : 960, m_hihatHz->value(), manualMs, m_hihatMax->value(),
                          !legacy && m_hihatArm->isChecked(), m_hihatWet->isChecked(), autoDelay, m_options.hihat.marginMs};
        settings.startAtMs = m_options.startAtMs; settings.durationMs = m_options.durationMs;
        QString error;
        if (!m_rtla->readConfig(settings.tx, error)) { m_status->setText(error); return; }
        m_autoPending = false;
        m_metrics->clear(); m_routes->clear();
        error = m_session.start(settings);
        if (error.isEmpty() && settings.hihat.armed) {
            m_spectrogram->reset(settings.hihat.startHz, unsigned(settings.hihat.fft / 2));
            m_spectrogram->show();
        }
        updateUi(error);
        if (!error.isEmpty() && m_options.exitAfterRun) QCoreApplication::exit(1);
    }

    void tick() {
        const auto before = m_session.state();
        const auto error = m_session.advance();
        updateUi(error);
        if (before != HardwareSession::State::idle && m_session.state() == HardwareSession::State::idle) {
            if (m_session.durationReached()) updateUi(tr("Заданное время воспроизведения истекло"));
            if (m_options.exitAfterRun) QCoreApplication::exit(error.isEmpty() ? 0 : 1);
            return;
        }
        if (!m_autoPending || m_session.state() != HardwareSession::State::idle) return;
        if (m_rtla->destination() != m_autoReceiver) {
            // Ручной выбор оставляем пользователю. Автоподключение никогда не перезаписывает его адрес.
            m_autoPending = false;
            return;
        }
        if (m_autoReceiver.isEmpty()) {
            m_autoReceiver = m_rtla->firstDiscovered();
            if (m_autoReceiver.isEmpty()) {
                if (!m_file->text().isEmpty() && m_input->count() && m_output->count()) m_status->setText(tr("Ожидание первого приёмника RTLA…"));
                return;
            }
            m_rtla->setDestination(m_autoReceiver);
            DEBUG_INFO(DEBUG_CATEGORY_STREAM, "aec-test: first RTLA receiver selected address=%s", qUtf8Printable(m_autoReceiver));
        }
        if (!m_file->text().isEmpty() && m_input->count() && m_output->count()) start();
    }

    void updateUi(const QString& message = {}) {
        const auto state = m_session.state();
        const bool active = state != HardwareSession::State::idle;
        m_start->setEnabled(!active && m_input->count() && m_output->count()); m_stop->setEnabled(active);
        for (auto* control : std::array<QWidget*, 7>{m_mode, m_input, m_output, m_choose, m_refresh, m_repeat, m_profile}) control->setEnabled(!active);
        const bool legacy = profile() == AecProfile::legacy;
        m_offsetLabel->setVisible(legacy); m_offset->setVisible(legacy);
        m_agc->setVisible(!legacy && profile() != AecProfile::localvqe); m_agc->setEnabled(!active);
        m_agc->setText(profile() == AecProfile::webrtc ? tr("Автоусиление WebRTC (AGC2)") : tr("Автоусиление Speex (AGC)"));
        m_hihatArm->setVisible(!legacy); m_hihatWet->setVisible(!legacy);
        m_spectrumButton->setVisible(!legacy); m_hihatOptions->setVisible(!legacy);
        m_hihatArm->setEnabled(!active); m_hihatOptions->setEnabled(!active && m_hihatArm->isChecked());
        m_hihatWet->setEnabled(m_hihatArm->isChecked()); m_spectrumButton->setEnabled(m_hihatArm->isChecked());
        m_rtla->setRunning(active); m_rtla->showStatus(m_session.txStatus());
        if (!message.isEmpty()) m_status->setText(message);
        else if (state == HardwareSession::State::starting) m_status->setText(tr("Запуск декодера, RTLA и аудиотракта…"));
        else if (state == HardwareSession::State::running) {
            m_status->setText(m_session.fileEnded() ? tr("MP3 закончился · захват и передача продолжаются") : tr("Тест запущен"));
            const auto s = m_session.stats();
            m_routes->setText(m_session.routes());
            const auto signal = s.aligned ? tr("Микрофон %1 → %2 dBFS после AEC · разница %3 дБ (сравнивать без речи)")
                .arg(s.rawDb, 0, 'f', 1).arg(s.cleanDb, 0, 'f', 1).arg(s.rawDb - s.cleanDb, 0, 'f', 1)
                : s.cleanBlocks || s.silentBlocks || s.bypassBlocks ? tr("Референс ожидается или потерян")
                : tr("Ожидание обработанного PCM");
            const auto txMode = m_bypass->isChecked() ? tr("RTLA · сырой микрофон (обход AEC)")
                : s.aligned ? (!legacy && m_hihatArm->isChecked() && m_hihatWet->isChecked() ? tr("RTLA · после AEC и приглушения ВЧ")
                                                                               : tr("RTLA · микрофон после AEC"))
                            : tr("RTLA · тишина при отсутствии референса");
            const auto timing = tr("Метки входа / выхода · %1 / %2").arg(
                s.captureBackendTime ? tr("по данным бэкенда") : tr("оценка колбэка"),
                s.renderBackendTime ? tr("по данным бэкенда") : tr("оценка колбэка"));
            m_metrics->setText(txMode + QLatin1Char('\n') + signal + QLatin1Char('\n') + timing + QLatin1Char('\n')
                + tr("Захват → очередь TX · в среднем %1 мс, максимум %2 мс")
                    .arg(s.txMeanMs, 0, 'f', 1).arg(s.txMaxMs, 0, 'f', 1) + QLatin1Char('\n')
                + tr("Кадры · обработано AEC %1 · тишина в RTLA %2 · без референса %3 · обход %4")
                    .arg(s.cleanBlocks).arg(s.silentBlocks).arg(s.missedRefBlocks).arg(s.bypassBlocks) + QLatin1Char('\n')
                + tr("Потери PCM вход/выход %1/%2 · разрывы %3/%4 · XRUN выхода %5 · пустой декодер %6 · TX пропущено %7")
                    .arg(s.captureDrops).arg(s.referenceDrops).arg(s.captureGaps).arg(s.referenceGaps)
                    .arg(m_session.playbackXruns()).arg(m_session.playbackDrops()).arg(s.txMissed));
        }
    }

    HardwareSession m_session;
    RunOptions m_options;
    bool m_autoPending;
    QString m_autoReceiver;
    QSettings m_preferences;
    std::vector<AudioRoute> m_inputs, m_outputs;
    QLineEdit* m_file;
    QPushButton *m_choose, *m_refresh, *m_start, *m_stop;
    QCheckBox *m_repeat, *m_bypass, *m_agc;
    QSlider* m_volume;
    QComboBox *m_input, *m_output, *m_mode, *m_profile;
    QSpinBox *m_offset, *m_hihatHz, *m_hihatDelay, *m_hihatMax;
    QCheckBox *m_hihatArm, *m_hihatWet;
    QComboBox* m_hihatFft;
    QPushButton* m_spectrumButton;
    QWidget* m_hihatOptions;
    Spectrogram* m_spectrogram;
    QLabel *m_status, *m_routes, *m_metrics, *m_offsetLabel;
    rtla::TxPanel* m_rtla;
};

} // namespace aec_test

int main(int argc, char** argv) {
    QApplication app(argc, argv);
    app.setOrganizationName(QStringLiteral("uTun"));
    app.setApplicationName(QStringLiteral("aec_hardware_test"));
    QCommandLineParser parser;
    parser.addHelpOption();
    const QCommandLineOption log(QStringLiteral("log"), QStringLiteral("Задать путь диагностического лога вместо файла рядом со стендом."),
                                 QStringLiteral("file"));
    const QCommandLineOption list(QStringLiteral("list-devices"), QStringLiteral("Перечислить системные аудиоустройства и выйти."));
    const QCommandLineOption seek(QStringLiteral("start-at"), QStringLiteral("Начать MP3 с указанной секунды."), QStringLiteral("seconds"));
    const QCommandLineOption duration(QStringLiteral("duration"), QStringLiteral("Остановить тест через указанное число секунд."),
                                      QStringLiteral("seconds"));
    const QCommandLineOption receiver(QStringLiteral("rtla"), QStringLiteral("Задать приёмник вместо обнаружения."), QStringLiteral("IPv4:port"));
    const QCommandLineOption volume(QStringLiteral("volume"), QStringLiteral("Громкость колонок от 0 до 100."), QStringLiteral("percent"));
    const QCommandLineOption offset(QStringLiteral("reference-offset"), QStringLiteral("Ручная поправка референса AEC в миллисекундах."),
                                    QStringLiteral("ms"));
    const QCommandLineOption low(QStringLiteral("low-latency"), QStringLiteral("Запустить в режиме низкой задержки."));
    const QCommandLineOption residual(QStringLiteral("residual-echo"), QStringLiteral("Добавить спектральное подавление остаточного эха."));
    const QCommandLineOption profile(QStringLiteral("aec-profile"), QStringLiteral("Тракт AEC: mumble-mixed (по умолчанию), mumble-stereo, webrtc, localvqe или legacy."),
                                     QStringLiteral("profile"));
    const QCommandLineOption agc(QStringLiteral("mumble-agc"), QStringLiteral("Включить автоусиление Speex как в Mumble."));
    const QCommandLineOption webAgc(QStringLiteral("webrtc-agc"), QStringLiteral("Включить цифровое автоусиление WebRTC AGC2."));
    const QCommandLineOption manual(QStringLiteral("manual"), QStringLiteral("Не выбирать приёмник и не запускать автоматически."));
    const QCommandLineOption exitAfterRun(QStringLiteral("exit-after-run"), QStringLiteral("Закрыть окно по окончании заданной длительности."));
    const QCommandLineOption chatPreset(QStringLiteral("chat-preset"), QStringLiteral("Запустить пресет чата Speex stereo + FFT −25 дБ."));
    const QCommandLineOption hihat(QStringLiteral("hihat"), QStringLiteral("Запустить эксперимент ВЧ с приглушением."));
    const QCommandLineOption hihatDry(QStringLiteral("hihat-dry"), QStringLiteral("Запустить эксперимент ВЧ без приглушения (контроль A/B)."));
    const QCommandLineOption hihatFft(QStringLiteral("hihat-fft"), QStringLiteral("Размер FFT эксперимента: 480 или 960."), QStringLiteral("samples"));
    const QCommandLineOption hihatHz(QStringLiteral("hihat-start-hz"), QStringLiteral("Нижняя граница полос эксперимента."), QStringLiteral("Hz"));
    const QCommandLineOption hihatDelay(QStringLiteral("hihat-delay-ms"), QStringLiteral("Ручная задержка эха вместо автоматического совмещения."), QStringLiteral("ms"));
    const QCommandLineOption hihatMax(QStringLiteral("hihat-max-db"), QStringLiteral("Максимум приглушения в одной полосе."), QStringLiteral("dB"));
    const QCommandLineOption hihatMargin(QStringLiteral("hihat-margin-ms"), QStringLiteral("Временной запас вокруг всплеска."), QStringLiteral("ms"));
    parser.addOption(log); parser.addOption(list);
    parser.addOptions({seek, duration, receiver, volume, offset, low, residual, profile, agc, webAgc, manual, exitAfterRun,
                       chatPreset, hihat, hihatDry, hihatFft, hihatHz, hihatDelay, hihatMax, hihatMargin});
    parser.addPositionalArgument(QStringLiteral("mp3"), QStringLiteral("Предварительно выбрать стереофайл MP3."), QStringLiteral("[mp3]"));
    parser.process(app);
    debug_config_init();
    debug_set_level(DEBUG_LEVEL_INFO);
    debug_set_category_level(DEBUG_CATEGORY_AEC, DEBUG_LEVEL_DEBUG);
    debug_set_category_level(DEBUG_CATEGORY_CALL, DEBUG_LEVEL_DEBUG);
    const auto logPath = (parser.isSet(log) ? parser.value(log) : app.applicationDirPath() + QStringLiteral("/aec-hardware-test.log")).toUtf8();
    debug_set_file_rotation(8 * 1024 * 1024, 3);
    debug_enable_file_output(logPath.constData(), 0);
    if (parser.isSet(log) && !g_debug_config.file_output) return 2;
    debug_enable_console(1);
    DEBUG_INFO(DEBUG_CATEGORY_CALL, "aec-test: app started log=%s file_logging=%d", logPath.constData(), g_debug_config.file_output != nullptr);
    auto invalidOptions = [](const char* reason) {
        DEBUG_ERROR(DEBUG_CATEGORY_CONFIG, "aec-test: %s", reason);
        debug_disable_file_output();
        return 2;
    };
    const auto files = parser.positionalArguments();
    aec_test::RunOptions options;
    if (!files.isEmpty()) {
        const QFileInfo file(files.front());
        if (files.size() != 1 || !file.isFile() || file.suffix().compare(QStringLiteral("mp3"), Qt::CaseInsensitive) != 0) {
            DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "aec-test: expected one existing MP3 path; arguments=%lld first=%s",
                        (long long)files.size(), qUtf8Printable(files.front()));
            debug_disable_file_output();
            return 2;
        }
        options.file = file.absoluteFilePath();
        DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "aec-test: preselected MP3 path=%s", qUtf8Printable(options.file));
    }
    auto timeArgument = [&parser](const QCommandLineOption& option, int& milliseconds, bool allowZero) {
        if (!parser.isSet(option)) return true;
        bool ok = false;
        const double ms = parser.value(option).toDouble(&ok) * 1000;
        if (!ok || !std::isfinite(ms) || ms < 0 || ms > std::numeric_limits<int>::max()) return false;
        milliseconds = int(std::llround(ms));
        return allowZero || milliseconds > 0;
    };
    if (!timeArgument(seek, options.startAtMs, true) || !timeArgument(duration, options.durationMs, false))
        return invalidOptions("invalid --start-at or --duration in seconds");
    options.receiver = parser.value(receiver).trimmed();
    if (parser.isSet(receiver)) {
        rtla::Endpoint endpoint;
        if (!rtla::parseEndpoint(options.receiver.toStdString(), endpoint) || !endpoint.port || endpoint.ip == rtla::Endpoint{}.ip
            || endpoint.ip[0] >= 224) return invalidOptions("--rtla requires unicast IPv4:port");
    }
    if (parser.isSet(volume)) {
        bool ok = false;
        options.volume = parser.value(volume).toInt(&ok);
        if (!ok || options.volume < 0 || options.volume > 100) return invalidOptions("--volume must be an integer from 0 to 100");
    }
    if (parser.isSet(offset)) {
        bool ok = false;
        const auto ms = parser.value(offset).toInt(&ok);
        if (!ok || ms < -100 || ms > 200) return invalidOptions("--reference-offset requires an integer from -100 to 200 ms");
        options.referenceOffsetMs = ms;
    }
    options.autoStart = !parser.isSet(manual);
    options.lowLatency = parser.isSet(low);
    options.residualEcho = parser.isSet(residual);
    if (parser.isSet(profile)) {
        const auto name = parser.value(profile);
        if (name == QStringLiteral("mumble-mixed")) options.profile = aec_test::AecProfile::mumbleMixed;
        else if (name == QStringLiteral("mumble-stereo")) options.profile = aec_test::AecProfile::mumbleStereo;
        else if (name == QStringLiteral("localvqe")) options.profile = aec_test::AecProfile::localvqe;
        else if (name == QStringLiteral("webrtc")) options.profile = aec_test::AecProfile::webrtc;
        else if (name == QStringLiteral("legacy")) options.profile = aec_test::AecProfile::legacy;
        else return invalidOptions("unknown --aec-profile");
    } else if (parser.isSet(offset) || parser.isSet(residual)) options.profile = aec_test::AecProfile::legacy;
    if (parser.isSet(chatPreset)) {
        if (parser.isSet(profile) || parser.isSet(agc) || parser.isSet(webAgc) || parser.isSet(offset) || parser.isSet(residual) ||
            parser.isSet(hihatFft) || parser.isSet(hihatHz) || parser.isSet(hihatDelay) || parser.isSet(hihatMax) || parser.isSet(hihatMargin))
            return invalidOptions("--chat-preset already selects the AEC and FFT parameters");
        options.profile = aec_test::AecProfile::mumbleStereo;
        options.hihat = voice_dsp::microphonePreset();
    }
    if (options.profile != aec_test::AecProfile::legacy && (parser.isSet(offset) || parser.isSet(residual)))
        return invalidOptions("--reference-offset and --residual-echo only apply to the legacy profile");

    const bool web = options.profile == aec_test::AecProfile::webrtc;
    const bool vqe = options.profile == aec_test::AecProfile::localvqe;
    if (vqe && !aec_test::LocalVqeEcho::available()) return invalidOptions("LocalVQE is not built; use build.py without --without-localvqe");
    if (web && !aec_test::WebRtcEcho::available()) return invalidOptions("WebRTC is not built; use build.py --with-webrtc");
    if (parser.isSet(agc) && (web || vqe || options.profile == aec_test::AecProfile::legacy))
        return invalidOptions("--mumble-agc requires a mumble profile");
    if (parser.isSet(webAgc) && !web) return invalidOptions("--webrtc-agc requires --aec-profile webrtc");
    options.agc = parser.isSet(agc) || parser.isSet(webAgc);
    auto parseInt = [&](const QCommandLineOption& option, int& value) {
        if (!parser.isSet(option)) return true;
        bool ok = false;
        value = parser.value(option).toInt(&ok);
        return ok;
    };
    if (!parseInt(hihatFft, options.hihat.fft) || !parseInt(hihatHz, options.hihat.startHz)
        || !parseInt(hihatDelay, options.hihat.delayMs) || !parseInt(hihatMax, options.hihat.maxDb)
        || !parseInt(hihatMargin, options.hihat.marginMs) || !options.hihat.valid())
        return invalidOptions("invalid hihat FFT, cutoff, delay, margin or attenuation");
    if (parser.isSet(hihatDelay)) options.hihatDelayMs = options.hihat.delayMs;
    if (parser.isSet(hihat) && parser.isSet(hihatDry)) return invalidOptions("choose one of --hihat and --hihat-dry");
    options.hihat.armed = parser.isSet(chatPreset) || parser.isSet(hihat) || parser.isSet(hihatDry);
    options.hihat.enabled = !parser.isSet(hihatDry);
    if (options.hihat.armed && options.profile == aec_test::AecProfile::legacy) return invalidOptions("hihat is not available in the legacy profile");
    options.exitAfterRun = parser.isSet(exitAfterRun);
    if (options.exitAfterRun && !options.durationMs) return invalidOptions("--exit-after-run requires --duration");
    rtla::setLogSink([](const char* level) { return debug_should_output(debug_level_from_name(level), DEBUG_CATEGORY_STREAM) != 0; },
        [](const char* level, const char* message) {
            debug_output(debug_level_from_name(level), DEBUG_CATEGORY_STREAM, "rtla", __FILE__, __LINE__, "%s", message);
        });
    if (parser.isSet(list)) {
        std::vector<aec_test::AudioRoute> inputs, outputs;
        const auto error = aec_test::HardwareSession::enumerate(inputs, outputs);
        for (const auto& route : inputs) std::printf("input\t%s\n", qUtf8Printable(route.name));
        for (const auto& route : outputs) std::printf("output\t%s\n", qUtf8Printable(route.name));
        if (!error.isEmpty()) std::fprintf(stderr, "%s\n", qUtf8Printable(error));
        debug_disable_file_output();
        return error.isEmpty() ? 0 : 1;
    }
    audio_diag_start();
    int rc;
    {
        aec_test::Window window(options);
        window.show();
        rc = app.exec();
    }
    audio_diag_stop();
    debug_disable_file_output();
    return rc;
}
