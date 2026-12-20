#include <QCoreApplication>
#include "audiodevicesettingspage.h"
#include "settings_layout.h"
#include "audio_path_panel.h"
#include "audio_device.h"
#include "audio_capture.h"
#include "acoustic_latency_test.h"
#include <QHideEvent>
#include <QScrollArea>
#include "sound_manager.h"
#include "audiorecorder.h"
#include "voicemessageencoder.h"

extern "C" {
#include "audio_compressor.h"
}
#include "debug_config.h"
#include "../db/db_manager.h"
#include "../transport/gui_bridge.h"
#include "../transport/setting_preview.h"
#include <QMap>
#include <functional>
#include <optional>
#include "../transport/config_updater.h"
extern "C" {
#include "call/call_video_rate.h"
}
#include <QVBoxLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QFormLayout>
#include <QFrame>
#include <QDebug>
#include <QDoubleSpinBox>
#include <QSpinBox>
#include <QMessageBox>
#include <QPointer>
#include <cmath>
#include "chat_style.h"

QDialog* AudioDeviceSettingsPage::openDialog(QWidget* parent, DbManager* db, AudioRecorder* recorder, const QString& config, Profile profile) {
    auto* dialog = new QDialog(parent);
    dialog->setStyleSheet(ChatStyle::settingsStyle());
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->setWindowTitle(QCoreApplication::translate("ChatGui","Sound and microphone"));
    auto* layout = new QVBoxLayout(dialog);
    layout->setContentsMargins(0,0,0,0);
    auto* scroll = new QScrollArea(dialog);
    scroll->setFrameShape(QFrame::NoFrame); scroll->setWidgetResizable(true);
    auto* page = new AudioDeviceSettingsPage(db,recorder);
    page->setConfigPath(config);
    page->loadFromDb();
    page->selectProfile(profile);
    scroll->setWidget(page); layout->addWidget(scroll);
    auto* actions = new QHBoxLayout;
    actions->setContentsMargins(12,6,12,12);
    actions->setSpacing(8);
    actions->addStretch();
    layout->addLayout(actions);
    connect(dialog,&QDialog::rejected,page,&AudioDeviceSettingsPage::discardChanges);
    connect(settingsActions(dialog,actions),&QPushButton::clicked,page,[dialog,page] {
        if (page->applyAndSave(false)) dialog->accept();
        else QMessageBox::warning(dialog,dialog->windowTitle(),QCoreApplication::translate("ChatGui","Could not save audio settings."));
    });
    dialog->resize(720,820); dialog->setMinimumSize(394,360);
    dialog->setWindowModality(Qt::ApplicationModal);
    dialog->show();
    return dialog;
}

struct AudioDeviceSettingsPage::Draft {
    struct Value { QString text; bool chat, queued; }; // chat также хранится в INI, queued уже передан ядру.
    QMap<QByteArray, Value> changes; // Единственное последнее значение каждого изменённого ключа.
    ChatSettingPreview preview; // Исходные значения ядра могут отличаться от умолчаний формы.
    QMap<audio_path::Control*, int> controls;
    std::function<void()> restoreDevices; // Исходные ID и режим до первого переключения.
    std::optional<int> voicePreset, vadGain;
    bool stages = false, recorder = false;
};

AudioDeviceSettingsPage::AudioDeviceSettingsPage(DbManager* db, AudioRecorder* recorder, QWidget* parent)
    : QWidget(parent), m_draft(std::make_unique<Draft>()), m_db(db), m_recorder(recorder)
{
    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    m_radioOpusBitrateCombo = new QComboBox(this);
    m_radioOpusBitrateCombo->setObjectName("radioOpusBitrate");
    for (int br : {16, 32, 64, 96, 128})
        m_radioOpusBitrateCombo->addItem(QString::number(br) + QCoreApplication::translate("ChatGui", " kbps"), br);
    m_panel = new AudioPathPanel(this);
    layout->addWidget(m_panel, 0, Qt::AlignHCenter);
#ifdef __linux__
    m_captureWarning = new QLabel(this);
    m_captureWarning->setObjectName("linuxCaptureWarning");
    m_captureWarning->setWordWrap(true);
    m_captureWarning->hide();
    layout->addWidget(m_captureWarning);
    connect(m_inputCombo, qOverload<int>(&QComboBox::currentIndexChanged), this, &AudioDeviceSettingsPage::updateCaptureWarning);
    connect(m_linuxAudioMode, qOverload<int>(&QComboBox::currentIndexChanged), this, &AudioDeviceSettingsPage::updateCaptureWarning);
    connect(SoundManager::instance(), &SoundManager::captureWarningChanged, this, &AudioDeviceSettingsPage::updateCaptureWarning);
#endif
    auto* outputWarning = new QLabel(this);
    outputWarning->setObjectName("exclusiveOutputWarning"); outputWarning->setWordWrap(true);
    layout->addWidget(outputWarning);
    const auto refreshOutputWarning = [outputWarning] {
        const auto warning = SoundManager::instance()->outputWarning();
        outputWarning->setText(warning); outputWarning->setVisible(!warning.isEmpty());
    };
    connect(SoundManager::instance(), &SoundManager::outputWarningChanged, outputWarning, refreshOutputWarning);
    refreshOutputWarning();
    layout->addStretch();
    connect(m_testMicBtn, &QPushButton::toggled, this, &AudioDeviceSettingsPage::onTestMicToggled);
    connect(m_testSpeakerBtn, &QPushButton::clicked, this, &AudioDeviceSettingsPage::onTestSpeaker);
    m_latencyTimer = new QTimer(this);
    m_latencyTimer->setInterval(150);
    connect(m_latencyButton, &QPushButton::clicked, this, &AudioDeviceSettingsPage::toggleLatencyTest);
    connect(m_latencyTimer, &QTimer::timeout, this, &AudioDeviceSettingsPage::updateLatencyTest);
    connect(SoundManager::instance(), &SoundManager::contextAboutToReset, this, &AudioDeviceSettingsPage::stopLatencyTest);

    m_radioCodecPage = new QWidget(this);
    m_radioCodecPage->setObjectName("radioQualitySettings"); m_radioCodecPage->hide();
    auto* radioLayout = new QVBoxLayout(m_radioCodecPage);
    radioLayout->setContentsMargins(0, 0, 0, 0); radioLayout->setSpacing(12);
    /* --- Radio (PTT) Opus --- */
    auto* radioLabel = new QLabel(QCoreApplication::translate("ChatGui", "Radio (PTT) — Opus"), this);
    radioLabel->setStyleSheet("font-size: 13px; font-weight: bold;");
    radioLayout->addWidget(radioLabel);

    auto* radioForm = new QFormLayout();
    radioForm->setContentsMargins(0, 0, 0, 0);
    radioForm->setSpacing(10);

    m_radioOpusModeCombo = new QComboBox(this);
    m_radioOpusModeCombo->setObjectName("radioOpusMode");
    m_radioOpusModeCombo->addItem(QCoreApplication::translate("ChatGui", "Voice (VOIP)"), 0);
    m_radioOpusModeCombo->addItem(QCoreApplication::translate("ChatGui", "Music (AUDIO)"), 1);
    radioForm->addRow(new QLabel(QCoreApplication::translate("ChatGui", "Mode:"), this), m_radioOpusModeCombo);

    radioForm->addRow(new QLabel(QCoreApplication::translate("ChatGui", "Bitrate:"), this), m_radioOpusBitrateCombo);

    radioLayout->addLayout(radioForm);

    m_radioCaptureStereoCb = new ChatStyle::Switch(QCoreApplication::translate("ChatGui", "Capture stereo (playback is always stereo)"), this);
    m_radioCaptureStereoCb->setStyleSheet("font-size: 12px;");
    radioLayout->addWidget(m_radioCaptureStereoCb);


    m_callPage = new QWidget(this);
    m_callPage->setObjectName("callMediaSettings"); m_callPage->hide();
    auto* callLayout = new QVBoxLayout(m_callPage);
    callLayout->setContentsMargins(0, 0, 0, 0); callLayout->setSpacing(12);
    settingsHeading(callLayout, QCoreApplication::translate("ChatGui", "Call audio"));
    settingsHeading(callLayout, QCoreApplication::translate("ChatGui", "Video quality"));
    auto* callForm = new QFormLayout();
    m_jitterReserveSpin = new QDoubleSpinBox(this);
    m_jitterReserveSpin->setRange(0.5, 2.0);
    m_jitterReserveSpin->setDecimals(1);
    m_jitterReserveSpin->setSingleStep(0.1);
    m_jitterReserveSpin->setValue(1.0);
    m_jitterReserveSpin->setSuffix(QCoreApplication::translate("ChatGui", " s"));
    m_jitterReserveSpin->setToolTip(QCoreApplication::translate("ChatGui", "Maximum adaptive jitter reserve for calls. Applies to the next call."));

    m_videoMinimumSpin = new QSpinBox(this);
    m_videoMaximumSpin = new QSpinBox(this);
    m_videoMinimumSpin->setObjectName("callVideoMinimumBitrate"); m_videoMaximumSpin->setObjectName("callVideoMaximumBitrate");
    for (auto* spin : {m_videoMinimumSpin, m_videoMaximumSpin}) {
        spin->setRange(CALL_VIDEO_RATE_MIN_BPS / 1000, CALL_VIDEO_RATE_MAX_BPS / 1000);
        spin->setSingleStep(100);
        spin->setSuffix(QCoreApplication::translate("ChatGui", " kbit/s"));
    }
    m_videoMinimumSpin->setValue(CALL_VIDEO_RATE_MIN_BPS / 1000);
    m_videoMaximumSpin->setValue(CALL_VIDEO_RATE_MAX_BPS / 1000);
    connect(m_videoMinimumSpin, QOverload<int>::of(&QSpinBox::valueChanged), m_videoMaximumSpin, &QSpinBox::setMinimum);
    connect(m_videoMaximumSpin, QOverload<int>::of(&QSpinBox::valueChanged), m_videoMinimumSpin, &QSpinBox::setMaximum);
    callForm->addRow(QCoreApplication::translate("ChatGui", "Call video: minimum bitrate"), m_videoMinimumSpin);
    callForm->addRow(QCoreApplication::translate("ChatGui", "Call video: maximum bitrate"), m_videoMaximumSpin);
    callLayout->addLayout(callForm);
    auto* videoHint = new QLabel(QCoreApplication::translate("ChatGui",
        "Video bitrate adapts to the connection within this range. Default: 300–4000 kbit/s."), this);
    videoHint->setWordWrap(true);
    callLayout->addWidget(videoHint);
    auto* delayDetails = settingsDetails(callLayout, QCoreApplication::translate("ChatGui", "Connection buffering"));
    auto* delayForm = new QFormLayout;
    delayForm->addRow(QCoreApplication::translate("ChatGui", "Call: maximum jitter reserve"), m_jitterReserveSpin);
    delayDetails->addLayout(delayForm);

    connect(SoundManager::instance(), &SoundManager::contextAboutToReset, this, &AudioDeviceSettingsPage::stopSpeakerTest);
    m_speakerTimer = new QTimer(this); m_speakerTimer->setSingleShot(true);
    connect(m_speakerTimer, &QTimer::timeout, this, &AudioDeviceSettingsPage::stopSpeakerTest);

    bindPath();
    m_levelTimer = new QTimer(this);
    m_levelTimer->setInterval(25);
    connect(m_levelTimer, &QTimer::timeout, this, &AudioDeviceSettingsPage::onLevelTimer);
}

AudioDeviceSettingsPage::~AudioDeviceSettingsPage() { discardChanges(); }

void AudioDeviceSettingsPage::stopTests() {
    m_panel->stopMonitor();
    stopLatencyTest();
    stopMicTest();
    stopSpeakerTest();
}

void AudioDeviceSettingsPage::loadFromDb() {
    if (!m_loading) discardChanges();
    m_loading = true;
    auto playbackDevs = SoundManager::enumeratePlaybackDevices();
    auto captureDevs = SoundManager::enumerateCaptureDevices();

    /* Output devices */
    m_outputCombo->clear();
    m_outputCombo->addItem(QCoreApplication::translate("ChatGui", "Default (auto)"), QString());
    for (int i = 0; i < playbackDevs.size(); i++) {
        QString label = playbackDevs[i].name;
        if (playbackDevs[i].isDefault) {
            m_outputCombo->setItemText(0, m_outputCombo->itemText(0) + " · " + label);
            label += QCoreApplication::translate("ChatGui", " (default)");
        }
        m_outputCombo->addItem(label, playbackDevs[i].id);
    }

    /* Input devices */
    m_inputCombo->clear();
    m_inputCombo->addItem(QCoreApplication::translate("ChatGui", "Default (auto)"), QString());
    for (int i = 0; i < captureDevs.size(); i++) {
        QString label = captureDevs[i].name;
        if (captureDevs[i].isDefault) {
            m_inputCombo->setItemText(0, m_inputCombo->itemText(0) + " · " + label);
            label += QCoreApplication::translate("ChatGui", " (default)");
        }
        m_inputCombo->addItem(label, captureDevs[i].id);
#ifdef __linux__
        if (captureDevs[i].isDefault) m_inputCombo->setItemData(0, captureDevs[i].id, Qt::UserRole + 1);
#endif
    }

    if (m_db) {
        m_savedOutputId = m_db->getUiState("audio_output_id");
        m_savedInputId  = m_db->getUiState("audio_input_id");
#ifdef _WIN32
        m_waveRt->setCurrentIndex(m_db->getUiStateInt("audio_wavert", 0));
#endif
#ifdef __linux__
        const auto mode = m_linuxAudioMode->findData(m_db->getUiStateInt(SoundManager::directAlsaSetting, 0));
        m_linuxAudioMode->setCurrentIndex(std::max(0, mode));
#endif
        m_savedCodecPreset = m_db->getUiStateInt("voice_opus_preset", 1);
        m_savedRadioOpusMode = m_db->getUiStateInt("radio_opus_mode", 0);
        m_savedRadioOpusBitrate = m_db->getUiStateInt("radio_opus_bitrate", 32);
        m_savedRadioCaptureStereo = m_db->getUiStateInt("radio_capture_stereo", 0);
        m_savedCompressorEnabled = m_db->getUiStateInt("compressor_enabled", 0);
        m_savedCompressorMaxGainDb = m_db->getUiStateInt("compressor_max_gain_db", 20);
        m_savedCompressorLookbackMs = m_db->getUiStateInt("compressor_lookback_ms", 200);
        m_savedCompressorLookaheadMs = m_db->getUiStateInt("compressor_lookahead_ms", 100);
        m_savedCompressorRiseRate = m_db->getUiStateInt("compressor_rise_rate", 10);
        m_savedCompressorTargetLevelDb = m_db->getUiStateInt("compressor_target_level_db", 0);
        m_savedCompressorSpeechOnly = m_db->getUiStateInt("compressor_gain_only_on_speech", 0);
        m_savedCompressorVadGain = m_db->getUiStateInt("radio_vad_compressor_max_gain_db", audio_compressor_shared_vad_max_gain());
        m_jitterReserveSpin->setValue(m_db->getUiStateInt("call_jitter_max_reserve_ms", 1000) / 1000.0);
        QByteArray range = m_db->getUiState("call_video_bitrate_range_kbps").toUtf8();
        uint32_t minimum = CALL_VIDEO_RATE_MIN_BPS, maximum = CALL_VIDEO_RATE_MAX_BPS;
        if (!range.isEmpty()) call_video_rate_parse_range(range.constData(), &minimum, &maximum);
        m_videoMinimumSpin->setValue(CALL_VIDEO_RATE_MIN_BPS / 1000);
        m_videoMaximumSpin->setValue(maximum / 1000);
        m_videoMinimumSpin->setValue(minimum / 1000);
        for (size_t i = 0; i < m_savedMicStages.size(); ++i)
            m_savedMicStages[i] = m_db->getUiStateInt(AudioCapture::micStageKeys[i], 1) != 0;
        m_savedNoiseSuppressionEnabled = m_db->getUiStateInt("noise_suppression_enabled", 1);
        m_savedNoiseSuppressionDb = m_db->getUiStateInt("noise_suppression_db", SPEEX_NS_DEFAULT_DB);
    }

    /* Select saved indices */
    for (int i = 0; i < m_outputCombo->count(); i++) {
        if (m_outputCombo->itemData(i).toString() == m_savedOutputId)
            { m_outputCombo->setCurrentIndex(i); break; }
    }
    for (int i = 0; i < m_inputCombo->count(); i++) {
        if (m_inputCombo->itemData(i).toString() == m_savedInputId)
            { m_inputCombo->setCurrentIndex(i); break; }
    }
    for (int i = 0; i < m_codecPresetCombo->count(); i++) {
        if (m_codecPresetCombo->itemData(i).toInt() == m_savedCodecPreset)
            { m_codecPresetCombo->setCurrentIndex(i); break; }
    }
    for (int i = 0; i < m_radioOpusModeCombo->count(); i++) {
        if (m_radioOpusModeCombo->itemData(i).toInt() == m_savedRadioOpusMode)
            { m_radioOpusModeCombo->setCurrentIndex(i); break; }
    }
    for (int i = 0; i < m_radioOpusBitrateCombo->count(); i++) {
        if (m_radioOpusBitrateCombo->itemData(i).toInt() == m_savedRadioOpusBitrate)
            { m_radioOpusBitrateCombo->setCurrentIndex(i); break; }
    }
    m_radioCaptureStereoCb->setChecked(m_savedRadioCaptureStereo != 0);

    loadRecorderControls();
    m_compressorVadGain->setValue(m_savedCompressorVadGain);
    for (size_t i = 0; i < m_micStages.size(); ++i) m_micStages[i]->setChecked(m_savedMicStages[i]);
    m_panel->load();
    m_loading = false;
}

void AudioDeviceSettingsPage::loadRecorderControls() {
    m_compressorEnabledCb->setChecked(m_savedCompressorEnabled != 0);
    m_compressorMaxGainSlider->setValue(m_savedCompressorMaxGainDb);
    m_compressorLookbackSlider->setValue(m_savedCompressorLookbackMs);
    m_compressorLookaheadSlider->setValue(m_savedCompressorLookaheadMs);
    m_compressorRiseRateSlider->setValue(m_savedCompressorRiseRate);
    m_compressorTargetLevelSlider->setValue(m_savedCompressorTargetLevelDb);
    m_compressorSpeechOnlyCb->setChecked(m_savedCompressorSpeechOnly != 0);
    m_noiseSuppressionEnabledCb->setChecked(m_savedNoiseSuppressionEnabled != 0);
    m_noiseSuppressionSpin->setValue(m_savedNoiseSuppressionDb);
}

bool AudioDeviceSettingsPage::applyAndSave(bool includeSections) {
    stopTests();
    auto changes = m_draft->changes;
    if (includeSections) {
        const auto range = QStringLiteral("%1:%2").arg(m_videoMinimumSpin->value()).arg(m_videoMaximumSpin->value());
        changes.insert("call_video_bitrate_range_kbps",{range,true,false});
        changes.insert("radio_opus_mode",{QString::number(m_radioOpusModeCombo->currentData().toInt()),true,false});
        changes.insert("radio_capture_stereo",{QString::number(m_radioCaptureStereoCb->isChecked()),true,false});
        changes.insert("call_jitter_max_reserve_ms",{QString::number(qRound(m_jitterReserveSpin->value() * 1000)),true,false});
    }
    // Все параметры звука в INI заменяем одним QSaveFile, до любых записей в ui_state.
    QStringList lines;
    bool updateConfig = false;
    if (!m_configPath.isEmpty()) {
        for (auto it = changes.cbegin(); it != changes.cend(); ++it) {
            if (!it->chat) continue;
            if (!updateConfig && !config_read_lines(m_configPath,lines,true)) return false;
            updateConfig = true;
            if (!config_update_in_lines(lines,"chatserver",QString::fromLatin1(it.key()),it->text,true)) return false;
        }
        if (updateConfig && !config_write_lines(m_configPath,lines)) return false;
    }
    for (auto it = changes.cbegin(); it != changes.cend(); ++it) {
        const char* key = it.key().constData();
        const auto data = it->text.toUtf8();
        if (it->chat && !it->queued && gui_bridge_post_setting(GUI_SETTING_CHAT,key,data.constData()))
            DEBUG_ERROR(DEBUG_CATEGORY_CONFIG, "Audio: failed to enqueue chat setting %s", key);
        if (gui_bridge_post_setting(GUI_SETTING_UI_STATE,key,data.constData()))
            DEBUG_ERROR(DEBUG_CATEGORY_CONFIG, "Audio: failed to enqueue UI setting %s", key);
    }
    if (m_draft->stages)
        for (size_t i = 0; i < m_micStages.size(); ++i) m_savedMicStages[i] = m_micStages[i]->isChecked();
    if (m_draft->recorder) {
        m_savedCompressorEnabled = m_compressorEnabledCb->isChecked();
        m_savedCompressorMaxGainDb = m_compressorMaxGainSlider->value();
        m_savedCompressorLookbackMs = m_compressorLookbackSlider->value();
        m_savedCompressorLookaheadMs = m_compressorLookaheadSlider->value();
        m_savedCompressorRiseRate = m_compressorRiseRateSlider->value();
        m_savedCompressorTargetLevelDb = m_compressorTargetLevelSlider->value();
        m_savedCompressorSpeechOnly = m_compressorSpeechOnlyCb->isChecked();
        m_savedNoiseSuppressionEnabled = m_noiseSuppressionEnabledCb->isChecked();
        m_savedNoiseSuppressionDb = m_noiseSuppressionSpin->value();
    }
    DEBUG_INFO(DEBUG_CATEGORY_CONFIG, "Audio: submitted %d settings, updated_ini=%d", int(changes.size()),updateConfig);
    m_draft = std::make_unique<Draft>();
    return true;
}

void AudioDeviceSettingsPage::discardChanges() {
    stopTests();
    if (m_draft->changes.isEmpty()) return;
    m_loading = true;
    m_draft->preview.restore();
    for (auto it = m_draft->controls.cbegin(); it != m_draft->controls.cend(); ++it) it.key()->set(it.value());
    if (m_draft->controls.contains(&audio_path::gain) || m_draft->controls.contains(&audio_path::rise))
        audio_compressor_set_live_dynamics(audio_path::gain.get(),audio_path::rise.get());
    if (m_draft->stages) AudioCapture::setMicStages(m_savedMicStages);
    if (m_draft->voicePreset) VoiceEncoder::setPreset(*m_draft->voicePreset);
    if (m_draft->vadGain) audio_compressor_set_vad_max_gain(*m_draft->vadGain);
    if (m_draft->recorder) {
        loadRecorderControls();
        applyRecorder();
    }
    if (m_draft->restoreDevices) m_draft->restoreDevices();
    DEBUG_INFO(DEBUG_CATEGORY_CONFIG, "Audio: discarded %d changes, restored_devices=%d",
               int(m_draft->changes.size()),bool(m_draft->restoreDevices));
    m_draft = std::make_unique<Draft>();
    m_loading = false;
}

void AudioDeviceSettingsPage::selectProfile(Profile profile) { m_panel->select(profile); }

void AudioDeviceSettingsPage::restorePath(DbManager* db) {
    using namespace audio_path;
    for (auto* control : {&queue, &lc3, &streamOpus, &gain, &rise, &dma})
        control->set(db->getUiStateInt(control->key, control->initial));
    if (lc3.get() % 64) lc3.set(lc3.initial);
    if (!std::binary_search(std::begin(streamOpusRates), std::end(streamOpusRates), streamOpus.get())) {
        DEBUG_WARN(DEBUG_CATEGORY_CONFIG, "Audio: unsupported stream Opus bitrate %d, using %d", streamOpus.get(), streamOpus.initial);
        streamOpus.set(streamOpus.initial);
    }
    audio_compressor_set_live_dynamics(gain.get(), rise.get());
    DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "audio path restored stream_queue_ms=%d dma_frames=%d lc3_kbps=%d opus_kbps=%d",
        queue.get(), dma.get(), lc3.get(), streamOpus.get());
}

void AudioDeviceSettingsPage::previewSetting(const char* key, const QString& value, bool chat) {
    const bool queued = chat && m_draft->preview.apply(key,value.toUtf8().constData());
    m_draft->changes.insert(key,{value,chat,queued});
    DEBUG_DEBUG(DEBUG_CATEGORY_CONFIG, "Audio: preview %s=%s", key,qPrintable(value));
}

void AudioDeviceSettingsPage::previewControl(audio_path::Control& control, int value) {
    if (!m_draft->controls.contains(&control)) m_draft->controls.insert(&control,control.get());
    control.set(value);
    if (&control == &audio_path::gain || &control == &audio_path::rise)
        audio_compressor_set_live_dynamics(audio_path::gain.get(),audio_path::rise.get());
    previewSetting(control.key,QString::number(control.get()));
}

void AudioDeviceSettingsPage::applyDevices() {
    if (m_loading) return;
    auto* sound = SoundManager::instance();
    if (!m_draft->restoreDevices) {
        const auto output = sound->playbackDevice(), input = sound->captureDevice();
#ifdef __linux__
        m_draft->restoreDevices = [sound,output,input,out = sound->directAlsa(),in = sound->directCapture()] {
            sound->setLinuxAudioRouting(output,input,out,in);
        };
#elif defined(_WIN32)
        m_draft->restoreDevices = [sound,output,input,direct = sound->useCommonOutputForDirectStream()] {
            sound->setDevices(output,input);
            sound->setWaveRt(direct);
        };
#else
        m_draft->restoreDevices = [sound,output,input] { sound->setDevices(output,input); };
#endif
    }
    if (sender() != m_outputCombo) m_panel->stopMonitor();
    stopMicTest(); stopSpeakerTest();
    const auto out = m_outputCombo->currentData().toString();
    const auto in = m_inputCombo->currentData().toString();
    if (sender() == m_outputCombo) previewSetting("audio_output_id", out);
    if (sender() == m_inputCombo) previewSetting("audio_input_id", in);
#ifdef __linux__
    int mode = m_linuxAudioMode->currentData().toInt();
    if (sender() == m_linuxAudioMode) previewSetting(SoundManager::directAlsaSetting, QString::number(mode));
    sound->setLinuxAudioRouting(out, in, mode != 0, mode == 2);
#else
    sound->setDevices(out, in);
#ifdef _WIN32
    if (sender() == m_waveRt) {
        const int mode = m_waveRt->currentData().toInt();
        previewSetting("audio_wavert", QString::number(mode));
        sound->setWaveRt(mode);
    }
#endif
#endif
    m_panel->refresh();
}

void AudioDeviceSettingsPage::applyRecorder() {
    audio_compressor_set_shared_settings(m_compressorTargetLevelSlider->value(), m_compressorSpeechOnlyCb->isChecked());
    if (!m_recorder) return;
    m_recorder->configureNoiseSuppression(m_noiseSuppressionEnabledCb->isChecked(), m_noiseSuppressionSpin->value());
    m_recorder->setCompressorEnabled(m_compressorEnabledCb->isChecked());
    audio_compressor_config_t config{};
    config.sample_rate = 48000; config.channels = 1;
    config.max_gain_db = m_compressorMaxGainSlider->value();
    config.lookback_ms = m_compressorLookbackSlider->value();
    config.lookahead_ms = m_compressorLookaheadSlider->value();
    config.rise_rate_per_sec = m_compressorRiseRateSlider->value();
    config.target_level = std::pow(10.f, m_compressorTargetLevelSlider->value() / 20.f);
    config.use_shared_settings = 1;
    m_recorder->configureCompressor(config);
}

void AudioDeviceSettingsPage::bindPath() {
    auto bindDevice = [this](QComboBox* combo) {
        connect(combo, qOverload<int>(&QComboBox::currentIndexChanged), this, &AudioDeviceSettingsPage::applyDevices);
    };
    bindDevice(m_inputCombo); bindDevice(m_outputCombo);
#ifdef __linux__
    bindDevice(m_linuxAudioMode);
#endif
#ifdef _WIN32
    bindDevice(m_waveRt);
#endif
    connect(m_codecPresetCombo, qOverload<int>(&QComboBox::currentIndexChanged), this, [this] {
        if (m_loading) return;
        const int preset = m_codecPresetCombo->currentData().toInt();
        if (!m_draft->voicePreset) m_draft->voicePreset = VoiceEncoder::preset();
        VoiceEncoder::setPreset(preset);
        previewSetting("voice_opus_preset", QString::number(preset));
    });
    connect(m_radioOpusBitrateCombo, qOverload<int>(&QComboBox::currentIndexChanged), this, [this](int index) {
        if (m_loading || index < 0) return;
        previewSetting("radio_opus_bitrate", QString::number(m_radioOpusBitrateCombo->currentData().toInt()), true);
    });
    for (size_t i = 0; i < m_micStages.size(); ++i) {
        connect(m_micStages[i], &QCheckBox::toggled, this, [this, i](bool value) {
            if (m_loading) return;
            m_draft->stages = true;
            auto current = m_savedMicStages;
            for (size_t j = 0; j < m_micStages.size(); ++j) current[j] = m_micStages[j]->isChecked();
            AudioCapture::setMicStages(current);
            previewSetting(AudioCapture::micStageKeys[i], QString::number(value));
            m_panel->refresh();
        });
    }
    auto bind = [this](auto* widget, auto signal, const char* key, bool chat) {
        connect(widget, signal, this, [this, key, chat, widget](int value) {
            if (m_loading) return;
            if (static_cast<QWidget*>(widget) == m_compressorVadGain) {
                if (!m_draft->vadGain) m_draft->vadGain = audio_compressor_shared_vad_max_gain();
                audio_compressor_set_vad_max_gain(value);
            } else {
                m_draft->recorder = true;
                applyRecorder();
            }
            previewSetting(key, QString::number(value), chat);
            m_panel->refresh();
        });
    };
    bind(m_compressorVadGain, qOverload<int>(&QSpinBox::valueChanged), "radio_vad_compressor_max_gain_db", true);
    bind(m_noiseSuppressionSpin, qOverload<int>(&QSpinBox::valueChanged), "noise_suppression_db", true);
    bind(m_noiseSuppressionEnabledCb, &QCheckBox::toggled, "noise_suppression_enabled", true);
    bind(m_compressorEnabledCb, &QCheckBox::toggled, "compressor_enabled", true);
    bind(m_compressorSpeechOnlyCb, &QCheckBox::toggled, "compressor_gain_only_on_speech", false);
    bind(m_compressorMaxGainSlider, &QSlider::valueChanged, "compressor_max_gain_db", true);
    bind(m_compressorRiseRateSlider, &QSlider::valueChanged, "compressor_rise_rate", true);
    bind(m_compressorLookbackSlider, &QSlider::valueChanged, "compressor_lookback_ms", false);
    bind(m_compressorLookaheadSlider, &QSlider::valueChanged, "compressor_lookahead_ms", false);
    bind(m_compressorTargetLevelSlider, &QSlider::valueChanged, "compressor_target_level_db", false);
}

#ifdef __linux__
void AudioDeviceSettingsPage::updateCaptureWarning() {
    QString input = m_inputCombo->currentData().toString();
    if (input.isEmpty()) input = m_inputCombo->itemData(0, Qt::UserRole + 1).toString();
    const auto warning = SoundManager::instance()->captureWarning(input);
    m_captureWarning->setText(warning.isEmpty() ? QString() :
        QCoreApplication::translate("ChatGui", "Last direct capture attempt: %1").arg(warning));
    m_captureWarning->setVisible(m_linuxAudioMode->currentData().toInt() == 2 && !warning.isEmpty());
}
#endif

void AudioDeviceSettingsPage::onTestMicToggled() {
    if (m_testMicBtn->isChecked()) {
        m_panel->stopMonitor();
        m_testRecorder = new AudioRecorder(this);
        m_testRecorder->init();
        QString id = m_inputCombo->currentData().toString();
        m_testRecorder->setCaptureDevice(id);
#ifdef __linux__
        m_testRecorder->setTestDirectCapture(m_linuxAudioMode->currentData().toInt() == 2);
        connect(m_testRecorder, &AudioRecorder::recordingStopped, this, [this, test = QPointer<AudioRecorder>(m_testRecorder)] {
            if (test && m_testRecorder == test && m_micTestActive) m_testMicBtn->setChecked(false);
        }, Qt::QueuedConnection);
#endif
        m_testRecorder->startRecording(true);
        if (!m_testRecorder->isRecording()) { m_testMicBtn->setChecked(false); return; }
        m_micTestActive = true; m_micLevelBar->show();
        m_levelTimer->start();
        m_testMicBtn->setText(QCoreApplication::translate("ChatGui", "Stop Test"));
        m_micLevelBar->setValue(0);
    } else {
        stopMicTest();
        m_testMicBtn->setText(QCoreApplication::translate("ChatGui", "Test Microphone"));
    }
}

void AudioDeviceSettingsPage::stopMicTest() {
    m_levelTimer->stop();
    if (m_testRecorder) {
        m_testRecorder->stopRecording();
        m_testRecorder->shutdown();
        delete m_testRecorder;
        m_testRecorder = nullptr;
    }
    m_micTestActive = false; m_micLevelBar->hide();
    m_micLevelBar->setValue(0);
    m_testMicBtn->setChecked(false);
}

void AudioDeviceSettingsPage::onLevelTimer() {
    if (!m_micTestActive || !m_testRecorder || !m_testRecorder->isRecording()) {
        stopMicTest();
        return;
    }
    float peak = m_testRecorder->peakLevel();
    /* Linear to dB: 20*log10(peak), map -60..0 dB to 0..100 */
    float dbVal = peak > 0.0001f ? 20.0f * std::log10(peak) : -70.0f;
    int pct = (int)((dbVal + 70.0f) / 70.0f * 100.0f);
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    m_micLevelBar->setValue(pct);
    const char* color = pct < 60 ? "#27ae60" : pct < 85 ? "#f1c40f" : "#e74c3c";
    m_micLevelBar->setStyleSheet(QString(
        "QProgressBar { border: 1px solid palette(mid); border-radius: 4px; background: palette(base); }"
        "QProgressBar::chunk { background: %1; border-radius: 3px; }").arg(color));
}

void AudioDeviceSettingsPage::stopSpeakerTest() {
    if (m_speakerTimer) m_speakerTimer->stop();
    m_speakerTest.reset();
    m_testSpeakerBtn->setText(QCoreApplication::translate("ChatGui", "Test Speaker (440Hz)"));
}

void AudioDeviceSettingsPage::hideEvent(QHideEvent* event) {
    stopLatencyTest();
    stopMicTest(); stopSpeakerTest();
    QWidget::hideEvent(event);
}

void AudioDeviceSettingsPage::setLatencyControls(bool active) {
    m_latencyButton->setText(active ? QCoreApplication::translate("ChatGui", "Finish") :
                                    QCoreApplication::translate("ChatGui", "Test audio latency"));
    m_testMicBtn->setEnabled(!active);
    m_testSpeakerBtn->setEnabled(!active);
    m_inputCombo->setEnabled(!active);
    m_outputCombo->setEnabled(!active);
#ifdef __linux__
    m_linuxAudioMode->setEnabled(!active);
#endif
#ifdef _WIN32
    m_waveRt->setEnabled(!active);
#endif
}

void AudioDeviceSettingsPage::toggleLatencyTest() {
    if (m_latency) { stopLatencyTest(); return; }
    QPointer<AudioDeviceSettingsPage> page(this);
    const auto answer = QMessageBox::question(this, m_latencyButton->text(), QCoreApplication::translate("ChatGui",
        "Remove your headphones and place the microphone near the speaker. Short tones will repeat until you press Finish. "
        "This test measures local audio input and output. No audio is saved or sent. Start the test?"),
        QMessageBox::Yes | QMessageBox::Cancel, QMessageBox::Cancel);
    if (!page || !isVisible() || answer != QMessageBox::Yes) return;
    m_panel->stopMonitor();
    stopMicTest();
    stopSpeakerTest();
    int mode = 0;
#ifdef __linux__
    mode = m_linuxAudioMode->currentData().toInt();
#endif
    m_latency = std::make_unique<AcousticLatencyTest>();
    setLatencyControls(true);
    m_latencyResult->show();
    m_panel->measure({});
    const auto error = m_latency->start(m_outputCombo->currentData().toString(), m_inputCombo->currentData().toString(), mode);
    if (!error.isEmpty()) {
        stopLatencyTest();
        m_latencyResult->setText(error);
        m_panel->refresh();
        return;
    }
    m_latencyResult->setText(QCoreApplication::translate("ChatGui", "Opening audio devices…"));
    m_latencyTimer->start();
}

void AudioDeviceSettingsPage::updateLatencyTest() {
    if (!m_latency) return;
    const auto error = m_latency->updateMeasurements();
    if (!error.isEmpty()) {
        const bool measured = m_latency->stats().rendered != 0;
        stopLatencyTest();
        m_latencyResult->setText(measured ? m_latencyResult->text() + '\n' + error : error);
        m_panel->refresh();
        return;
    }
    if (m_latency->running()) { m_latencyResult->setText(latencySummary()); m_panel->measure(m_latency->stats()); }
}

QString AudioDeviceSettingsPage::latencySummary() const {
    const auto& s = m_latency->stats();
    const auto ms = [this](double v) { return locale().toString(v, 'f', 2); };
    QString text = QCoreApplication::translate("ChatGui", "%1 s · Measurements %2 · No response %3 · Interrupted %4")
        .arg(m_latency->elapsed() / 1000).arg(s.detected).arg(s.missed).arg(s.broken);
    text += '\n';
    if (s.last >= 0) text += QCoreApplication::translate("ChatGui", "Last probe · %1 ms").arg(ms(s.last));
    else if (s.interrupted) text += QCoreApplication::translate("ChatGui", "Last measurement interrupted by an audio glitch.");
    else if (s.missed) text += QCoreApplication::translate("ChatGui", "No reliable signal. Check the microphone position and volume.");
    else text += QCoreApplication::translate("ChatGui", "Waiting for the first signal…");
    if (s.detected) text += '\n' + QCoreApplication::translate("ChatGui",
        "Last %1 measurements · Median %2 ms · P95 %3 ms · Range %4–%5 ms")
        .arg(std::min<uint64_t>(s.detected, 60)).arg(ms(s.median), ms(s.p95), ms(s.minimum), ms(s.maximum));
    text += '\n' + QCoreApplication::translate("ChatGui", "Input gaps %1 · Device XRUNs %2 · Analysis windows lost %3")
        .arg(s.inputGaps).arg(s.xruns).arg(s.dropped);
    return text;
}

void AudioDeviceSettingsPage::stopLatencyTest() {
    if (!m_latency) return;
    m_latencyTimer->stop();
    m_latency->finish();
    const auto previous = m_latency->stats().rendered ? latencySummary() : QString();
    m_panel->measure(m_latency->stats());
    m_latency.reset();
    setLatencyControls(false);
    const auto done = QCoreApplication::translate("ChatGui", "Test finished.");
    m_latencyResult->setText(previous.isEmpty() ? done : done + '\n' + previous);
    m_panel->refresh();
}

void AudioDeviceSettingsPage::onTestSpeaker() {
    if (m_speakerTest) { stopSpeakerTest(); return; }
    auto* context = SoundManager::instance()->context();
    const QString output = m_outputCombo->currentData().toString();
    ma_device_id id;
    if (!context || (!output.isEmpty() && !SoundManager::deviceId(output, &id))) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "Speaker test: selected device unavailable id=%s context=%p", qPrintable(output), (void*)context);
        QMessageBox::warning(this, QCoreApplication::translate("ChatGui", "Speaker test"),
            QCoreApplication::translate("ChatGui", "The selected playback device is unavailable."));
        return;
    }
    auto config = ma_device_config_init(ma_device_type_playback);
    config.playback.format = ma_format_f32; config.playback.channels = 2; config.sampleRate = 48000;
    config.playback.pDeviceID = output.isEmpty() ? nullptr : &id;
    m_speakerTest = std::make_unique<AudioDevice>();
    auto tone = [frame = unsigned(0)](const void*, void* out, unsigned count) mutable {
        auto* pcm = static_cast<float*>(out);
        for (unsigned i = 0; i < count; ++i, ++frame) {
            const float fade = qBound(0.0f, qMin(float(frame), 12000.0f - frame) / 240.0f, 1.0f);
            const float sample = frame < 12000 ? .15f * fade * std::sin(2.0 * M_PI * 440.0 * frame / 48000.0) : 0;
            pcm[2 * i] = sample; pcm[2 * i + 1] = sample;
        }
    };
    if (!m_speakerTest->init(context, config, "settings-speaker-test", 0, tone) || !m_speakerTest->start()) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "Speaker test: failed to start selected output id=%s", qPrintable(output));
        stopSpeakerTest();
        QMessageBox::warning(this, QCoreApplication::translate("ChatGui", "Speaker test"),
            QCoreApplication::translate("ChatGui", "The selected playback device is unavailable."));
        return;
    }
    m_testSpeakerBtn->setText(QCoreApplication::translate("ChatGui", "Stop Test"));
    m_speakerTimer->start(300);
    DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "Speaker test: selected output id=%s duration=250ms tone=440Hz", qPrintable(output));
}
