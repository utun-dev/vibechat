/* Реальные страницы/диалог/MainWindow/bridge/SQLite: запросы переживают форму, освобождаются при отказе/отмене/OOM. */
#include "../src/storagesettingspage.h"
#include "../src/audiodevicesettingspage.h"
#include "../src/audiorecorder.h"
#include "../src/compressor_monitor.h"
#include "../src/audio_path_panel.h"
#include <cmath>
#include "../src/settingsdialog.h"
#include "../src/desktop_integration.h"
#include "../src/networksettingspage.h"
#include "../src/gui_theme.h"
#include "../src/channellist.h"
#include "../src/channeldelegate.h"
#include "../src/messagelist.h"
#include "../src/messagedelegate.h"
#include "../src/chatview.h"
#include "../src/emojitabbar.h"
#include "../src/message_notification.h"
#include "../src/bluetoothsettingspage.h"
#include "../src/mainwindow.h"
#include "../src/imageviewer_window.h"
#include "../src/videoplayer_window.h"
#include "../src/radio_audio_engine.h"
#include "../src/radiosettingspage.h"
#include "../src/sound_manager.h"
#include "../src/voicemessageencoder.h"
#include "../db/db_manager.h"
#include "../transport/gui_bridge.h"
#include "../transport/node_config.h"
#include <QtTest>
#include <QTemporaryDir>
#include <QFile>
#include <QMessageBox>
#include <QCheckBox>
#include <QSpinBox>
#include <QSettings>
#include <QSplitter>
#include <QComboBox>
#include <QListWidget>
#include <QTextEdit>
#include <QDir>
#include <QTranslator>
#include <QToolButton>
#include <QHelpEvent>
#include <QToolTip>
#include <QDialogButtonBox>
#include <QStackedWidget>
#include <QScrollArea>
#include <QScrollBar>
#if __has_include(<QtTest/qtestwheel.h>)
#include <QtTest/qtestwheel.h>
#endif
#include <QScopeGuard>
#include <QPushButton>
#include <QJsonDocument>
#include <map>
#include <memory>
#include <cstring>
extern "C" {
#include "utun_instance.h"
#include "chat/chat_core.h"
#include "chat/chat_setting.h"
#include "audio_compressor.h"
#include "mem.h"
#include "debug_config.h"
}

#ifdef UTUN_TEST_SETTINGS_ALLOC_FAILURES
static bool watching, failMalloc;
static int failAllocation;
static std::map<void*, const char*> outstanding;
static bool commandSource(const char* where) {
    return strstr(where, "/gui_bridge_impl.cpp:") || strstr(where, "/settingsdialog.cpp:") ||
           strstr(where, "/storagesettingspage.cpp:") || strstr(where, "/audiodevicesettingspage.cpp:") ||
           strstr(where, "/mainwindow.cpp:");
}
static bool rejectAllocation(const char* where, bool mallocCall) {
    if (!failAllocation || mallocCall != failMalloc || !strstr(where, "/gui_bridge_impl.cpp:") || --failAllocation) return false;
    DEBUG_WARN(DEBUG_CATEGORY_CONFIG, "[INJECT] settings allocation failure malloc=%d at %s", mallocCall, where);
    return true;
}
extern "C" void* __real_u_malloc_impl(uint32_t, const char*);
extern "C" void* __wrap_u_malloc_impl(uint32_t bytes, const char* where) {
    if (rejectAllocation(where, true)) return nullptr;
    void* ptr = __real_u_malloc_impl(bytes, where);
    if (ptr && watching && commandSource(where)) outstanding.emplace(ptr, where);
    return ptr;
}
extern "C" void* __real_u_calloc_impl(uint32_t, uint32_t, const char*);
extern "C" void* __wrap_u_calloc_impl(uint32_t count, uint32_t bytes, const char* where) {
    if (rejectAllocation(where, false)) return nullptr;
    void* ptr = __real_u_calloc_impl(count, bytes, where);
    if (ptr && watching && commandSource(where)) outstanding.emplace(ptr, where);
    return ptr;
}
extern "C" void __real_u_free_impl(void*, const char*);
extern "C" void __wrap_u_free_impl(void* ptr, const char* where) {
    if (watching) outstanding.erase(ptr);
    __real_u_free_impl(ptr, where);
}
#endif

#ifdef UTUN_TEST_SETTINGS_NULL_AUDIO
#ifdef __linux__
extern "C" int __wrap_audio_linux_system_capture_available(const ma_context* context) {
    return context && context->backend == ma_backend_null;
}
#endif
// Настоящий микшер работает без аппаратного устройства. На Windows это принудительно исключает WaveRT.
extern "C" ma_result __real_ma_context_init(const ma_backend*, ma_uint32, const ma_context_config*, ma_context*);
extern "C" ma_result __wrap_ma_context_init(const ma_backend*, ma_uint32, const ma_context_config* config, ma_context* context) {
    const ma_backend backend = ma_backend_null;
    return __real_ma_context_init(&backend, 1, config, context);
}

// Только для проверки графика. Реальный backend никогда не подменяем и не открываем.
static std::atomic<bool> virtualVoice{false};
static ma_device_data_proc deliverVirtualVoice = nullptr;
static void virtualVoiceCallback(ma_device* device, void* output, const void*, ma_uint32 frames) {
    thread_local unsigned tick = 0;
    int16_t pcm[960 * 2];
    while (frames) {
        const auto n = std::min(frames,960u);
        for (unsigned i = 0; i < n; ++i, ++tick) {
            const double t = tick / 48000.;
            const double envelope = std::pow(std::abs(std::sin(t*3.1)),3) * (.52+.47*std::cos(t*27));
            const int16_t v = int16_t((110+10000*envelope)*std::sin(1900*t));
            for (unsigned ch=0; ch<device->capture.channels; ++ch) pcm[i*device->capture.channels+ch] = v;
        }
        deliverVirtualVoice(device,output,pcm,n);
        frames -= n;
    }
}
extern "C" ma_result __real_ma_device_init(ma_context*,const ma_device_config*,ma_device*);
extern "C" ma_result __wrap_ma_device_init(ma_context* ctx, const ma_device_config* config, ma_device* device) {
    if (!virtualVoice || !ctx || ctx->backend!=ma_backend_null || !config || config->deviceType!=ma_device_type_capture ||
        config->capture.format!=ma_format_s16 || config->capture.channels<1 || config->capture.channels>2)
        return __real_ma_device_init(ctx,config,device);
    auto adjusted = *config;
    deliverVirtualVoice = config->dataCallback;
    adjusted.dataCallback = virtualVoiceCallback;
    return __real_ma_device_init(ctx,&adjusted,device);
}
#endif

struct SettingsCore {
    QTemporaryDir directory;
    UASYNC* ua = uasync_create();
    UTUN_INSTANCE* inst = nullptr;
    DbManager db;
    QString path() const { return directory.filePath("utun.cfg"); }
    ~SettingsCore() {
        gui_bridge_set_inst(nullptr); gui_bridge_set_uasync(nullptr);
        if (ua) uasync_mark_stopped(ua);
        db.setDb(nullptr);
        if (inst) utun_instance_destroy(inst);
        if (ua) uasync_destroy(ua, 0);
    }
    bool start() {
        if (!ua || !directory.isValid()) return false;
        const QByteArray text = "[global]\n"
            "my_private_key=704f2e012c8fa8768130cb0f988a997dccb628372bc5ceccacc78dcbfec5916f\n"
            "my_public_key=7c3bfd8ea1410a9b3d979f56743ca8cd7f52a6e33c7bdcd3cd56163e11b6274f\n"
            "my_node_name=Before\n[chatserver]\ngroup_autoconnect=0\nmember_files_enabled=0\nstorage_autoload=0\n";
        QFile file(path());
        if (!file.open(QIODevice::WriteOnly) || file.write(text) != text.size()) return false;
        file.close();
        inst = utun_instance_create_from_str(ua, text.constData());
        if (!inst || utun_core_start(inst) || chat_service_start(inst)) return false;
        db.setDb(inst->topo_sqlite_db);
        gui_bridge_set_uasync(ua); gui_bridge_set_inst(inst);
        RadioAudioEngine::instance()->loadSettings(path());
        uasync_poll(ua, 0); QCoreApplication::processEvents();
        return RadioAudioEngine::instance()->settingsReady();
    }
};

class SettingsSaveTest : public QObject {
    Q_OBJECT
    QTemporaryDir m_desktopConfig;
    enum Page { Storage, Audio, Dialog };
    enum WindowOutcome { Unavailable, Cancelled, Executed, Destroyed };
    std::unique_ptr<QWidget> createPage(SettingsCore& core, int kind) {
        std::unique_ptr<QWidget> result;
        if (kind == Storage) {
            auto* page = new StorageSettingsPage(&core.db);
            page->setConfigPath(core.path()); page->loadFromDb(); result.reset(page);
        } else if (kind == Audio) {
            auto* page = new AudioDeviceSettingsPage(&core.db, nullptr);
            page->setConfigPath(core.path()); page->loadFromDb(); result.reset(page);
        } else {
            auto* page = new SettingsDialog(core.path(), &core.db, nullptr, nullptr);
            for (auto* edit : page->findChildren<QLineEdit*>()) if (edit->text() == "Before") edit->setText("After");
            page->findChild<QSpinBox*>("streamSubblocks")->setValue(12);
            page->findChild<QSpinBox*>("streamRedundant")->setValue(3);
            page->findChild<QSpinBox*>("streamStallTimeout")->setValue(750);
            page->findChild<QSpinBox*>("streamMaxLiveLag")->setValue(12000);
            page->findChild<QSpinBox*>("stream_regular_limit")->setValue(256);
            page->findChild<QSpinBox*>("stream_temporary_limit")->setValue(96);
            page->findChild<QSpinBox*>("stream_background_limit")->setValue(24);
            page->findChild<QSpinBox*>("stream_peer_temporary_limit")->setValue(20);
            page->findChild<QSpinBox*>("stream_peer_limit")->setValue(80);
            page->findChild<QSpinBox*>("stream_control_limit")->setValue(256);
            page->findChild<QSpinBox*>("stream_extra_receive_limit")->setValue(8);
            page->findChild<QCheckBox*>("radioPttDoublePress")->setChecked(false);
            page->findChild<QSpinBox*>("callVideoMinimumBitrate")->setValue(700);
            result.reset(page);
        }
        auto* storage = kind == Storage ? static_cast<StorageSettingsPage*>(result.get()) : result->findChild<StorageSettingsPage*>();
        if (storage) {
            storage->findChild<QCheckBox*>()->setChecked(true);
            const auto spins = storage->findChildren<QSpinBox*>();
            spins[0]->setValue(17); spins[1]->setValue(3);
        }
        return result;
    }
    void apply(QWidget* page, int kind) {
        auto* audio = kind == Audio ? static_cast<AudioDeviceSettingsPage*>(page) : page->findChild<AudioDeviceSettingsPage*>();
        if (audio) {
            audio->findChild<QCheckBox*>("compressorGainOnlyOnSpeech")->setChecked(true);
            audio->findChild<QSpinBox*>("compressorVadMaxGain")->setValue(27);
            audio->findChild<QCheckBox*>("noiseSuppressionEnabled")->setChecked(false);
            audio->findChild<QSpinBox*>("noiseSuppressionDb")->setValue(-30);
            auto* codec = audio->findChild<QComboBox*>("voiceCodecPreset");
            if (!codec) { QTest::qFail("voiceCodecPreset", __FILE__, __LINE__); return; }
            codec->setCurrentIndex(codec->findData(2));
            auto* callRate = audio->findChild<QComboBox*>("pathCallRate"); QVERIFY(callRate);
            callRate->setCurrentIndex(callRate->findData(0));
            auto* rate = audio->findChild<QComboBox*>("pathStreamRate"); QVERIFY(rate);
            rate->setCurrentIndex(rate->findData(192));
            page->findChild<QComboBox*>("radioOpusBitrate")->setCurrentIndex(2);
            const QMap<QString, int> compressor{{"compressorMaxGain", 0}, {"compressorLookback", 350},
                                                {"compressorLookahead", 220}, {"compressorTargetLevel", -9}};
            for (auto it = compressor.cbegin(); it != compressor.cend(); ++it) {
                auto* slider = audio->findChild<QSlider*>(it.key());
                if (!slider) { QTest::qFail(qPrintable(it.key()), __FILE__, __LINE__); return; }
                slider->setValue(it.value());
            }
        }
        if (kind == Storage) static_cast<StorageSettingsPage*>(page)->applyAndSave();
        else if (kind == Audio) static_cast<AudioDeviceSettingsPage*>(page)->applyAndSave();
        else QVERIFY(QMetaObject::invokeMethod(page, "onSave", Qt::DirectConnection));
    }
    void checkSaved(SettingsCore& core, int kind) {
        if (kind != Audio) {
            QCOMPARE(core.db.getUiStateInt("storage_autoload", -1), 1);
            QCOMPARE(core.db.getUiStateInt("storage_autoload_maxsize_mb", -1), 17);
            QCOMPARE(core.db.getUiStateInt("storage_maxsize_gb", -1), 3);
            QCOMPARE(chat_setting_get_int(core.inst, "storage_autoload", -1), 1);
            QSettings config(core.path(), QSettings::IniFormat);
            QCOMPARE(config.value("chatserver/storage_unit_size").toString(), QString("17M"));
            QCOMPARE(config.value("chatserver/storage_total_size").toString(), QString("3G"));
        }
        if (kind != Storage) {
            QCOMPARE(core.db.getUiStateInt("stream_opus_kbps", -1), 192);
            QCOMPARE(core.db.getUiStateInt("voice_opus_preset", -1), 2);
            QCOMPARE(core.db.getUiStateInt("opus_codec_preset", -1), 0);
            QCOMPARE(chat_setting_get_int(core.inst, "opus_codec_preset", -1), 0);
            QVERIFY(!core.db.getUiState("call_video_bitrate_range_kbps").isEmpty());
            QCOMPARE(core.db.getUiState("call_video_bitrate_range_kbps"), QString::fromUtf8(chat_setting_get(core.inst,
                                                                                                       "call_video_bitrate_range_kbps")));
            QCOMPARE(VoiceEncoder::preset(), 2);
            QCOMPARE(core.db.getUiStateInt("compressor_max_gain_db", -1), 0);
            QCOMPARE(chat_setting_get_int(core.inst, "compressor_max_gain_db", -1), 0);
            AudioDeviceSettingsPage restored(&core.db, nullptr); restored.loadFromDb();
            QCOMPARE(core.db.getUiStateInt("noise_suppression_enabled", -1), 0);
            QCOMPARE(core.db.getUiStateInt("noise_suppression_db", 0), -30);
            QCOMPARE(chat_setting_get_int(core.inst, "noise_suppression_enabled", -1), 0);
            QCOMPARE(chat_setting_get_int(core.inst, "noise_suppression_db", 0), -30);
            QVERIFY(!restored.findChild<QCheckBox*>("noiseSuppressionEnabled")->isChecked());
            QCOMPARE(restored.findChild<QSpinBox*>("noiseSuppressionDb")->value(), -30);
            QVERIFY(!restored.findChild<QSpinBox*>("noiseSuppressionDb")->isEnabled());
            QSettings noiseConfig(core.path(), QSettings::IniFormat);
            QCOMPARE(core.db.getUiStateInt("compressor_gain_only_on_speech", -1), 1);
            QCOMPARE(core.db.getUiStateInt("radio_vad_compressor_max_gain_db", -1), 27);
            QCOMPARE(restored.findChild<QSpinBox*>("compressorVadMaxGain")->value(), 27);
            QVERIFY(restored.findChild<QCheckBox*>("compressorGainOnlyOnSpeech")->isChecked());
            QVERIFY(restored.findChild<QCheckBox*>("compressorGainOnlyOnSpeech")->isEnabled());
            QVERIFY(restored.findChild<QSlider*>("compressorTargetLevel")->isEnabled());
            QCOMPARE(noiseConfig.value("chatserver/noise_suppression_enabled").toInt(), 0);
            QCOMPARE(noiseConfig.value("chatserver/noise_suppression_db").toInt(), -30);
            const QMap<QString, QPair<const char*, int>> compressor{
                {"compressorLookback", {"compressor_lookback_ms", 350}},
                {"compressorLookahead", {"compressor_lookahead_ms", 220}},
                {"compressorTargetLevel", {"compressor_target_level_db", -9}}};
            for (auto it = compressor.cbegin(); it != compressor.cend(); ++it) {
                QCOMPARE(core.db.getUiStateInt(it.value().first, -100), it.value().second);
                auto* slider = restored.findChild<QSlider*>(it.key()); QVERIFY(slider);
                QCOMPARE(slider->value(), it.value().second);
            }
        }
        if (kind == Dialog) {
            QCOMPARE(core.db.getUiState("call_video_bitrate_range_kbps"), QString("700:4000"));
            QCOMPARE(core.db.getUiStateInt("radio_opus_bitrate", -1), 64);
            QCOMPARE(chat_setting_get_int(core.inst, "radio_opus_bitrate", -1), 64);
            QCOMPARE(QString::fromUtf8(core.inst->name), QString("After"));
            QCOMPARE(chat_setting_get_int(core.inst, "stream_subblocks", -1), 12);
            QCOMPARE(chat_setting_get_int(core.inst, "stream_rs_redundant", -1), 3);
            QCOMPARE(chat_setting_get_int(core.inst, "stream_stall_timeout_ms", -1), 750);
            QCOMPARE(chat_setting_get_int(core.inst, "stream_max_live_lag_ms", -1), 12000);
            for (const auto& limit : {QPair<const char*, int>{"stream_regular_limit", 256}, {"stream_temporary_limit", 96},
                {"stream_background_limit", 24}, {"stream_peer_temporary_limit", 20}, {"stream_peer_limit", 80},
                {"stream_control_limit", 256}, {"stream_extra_receive_limit", 8}}) {
                QCOMPARE(chat_setting_get_int(core.inst, limit.first, -1), limit.second);
                QSettings config(core.path(), QSettings::IniFormat);
                QCOMPARE(config.value(QStringLiteral("chatserver/") + limit.first).toInt(), limit.second);
            }
            QCOMPARE(core.db.getUiStateInt("join_policy", -1), 1);
            QCOMPARE(core.db.getUiStateInt("group_autoconnect", -1), 1);
            QCOMPARE(core.db.getUiState("radio_ptt_double_press"), QString("0"));
            QCOMPARE(core.db.getUiState("radio_ptt_hotkey"), QString());
            RadioSettingsPage restored(&core.db);
            QVERIFY(!restored.doublePressEnabled());
        }
    }
private slots:
    void streamRequiredPartsLimitIsAtomicAndAllowsParityAbove192() {
        SettingsCore core; QVERIFY(core.start());
        SettingsDialog page(core.path(), &core.db, nullptr, nullptr);
        auto* total = page.findChild<QSpinBox*>("streamSubblocks");
        auto* parity = page.findChild<QSpinBox*>("streamRedundant");
        QVERIFY(total && parity);
        QFile before(core.path()); QVERIFY(before.open(QIODevice::ReadOnly)); const auto original = before.readAll(); before.close();
        const int oldTotal = chat_setting_get_int(core.inst, "stream_subblocks", -1);
        for (int n : {193, 255}) {
            total->setValue(n); parity->setValue(n - 193);
            QVERIFY(QMetaObject::invokeMethod(&page, "onSave", Qt::DirectConnection));
            uasync_poll(core.ua, 0); QCoreApplication::processEvents();
            QFile after(core.path()); QVERIFY(after.open(QIODevice::ReadOnly)); QCOMPARE(after.readAll(), original);
            QCOMPARE(chat_setting_get_int(core.inst, "stream_subblocks", -1), oldTotal);
        }
        parity->setValue(63);
        QVERIFY(QMetaObject::invokeMethod(&page, "onSave", Qt::DirectConnection));
        uasync_poll(core.ua, 0); QCoreApplication::processEvents();
        QSettings config(core.path(), QSettings::IniFormat);
        QCOMPARE(config.value("chatserver/stream_subblocks").toInt(), 255);
        QCOMPARE(config.value("chatserver/stream_rs_redundant").toInt(), 63);
        QCOMPARE(chat_setting_get_int(core.inst, "stream_subblocks", -1), 255);
        QCOMPARE(chat_setting_get_int(core.inst, "stream_rs_redundant", -1), 63);
        page.findChild<QSpinBox*>("stream_regular_limit")->setValue(256); parity->setValue(0);
        QVERIFY(QMetaObject::invokeMethod(&page, "onSave", Qt::DirectConnection));
        uasync_poll(core.ua, 0); QCoreApplication::processEvents();
        QCOMPARE(chat_setting_get_int(core.inst, "stream_regular_limit", -1), 256);
        QCOMPARE(chat_setting_get_int(core.inst, "stream_rs_redundant", -1), 0);
    }
    void hideMySocketsPersistsWithoutOverwritingServerType() {
        SettingsCore core; QVERIFY(core.start());
        NetworkSettingsPage page;
        page.loadFromConfig(core.path());
        auto* hidden = page.findChild<QCheckBox*>("hideMySockets"); QVERIFY(hidden);
        QVERIFY(!hidden->isChecked()); QVERIFY(!page.hideMySocketsChanged());
        hidden->setChecked(true); QVERIFY(page.hideMySocketsChanged());
        QVERIFY(page.saveToConfig(core.path()));
        NetworkSettingsPage restored; restored.loadFromConfig(core.path());
        QVERIFY(restored.findChild<QCheckBox*>("hideMySockets")->isChecked());
        QVERIFY(!restored.hideMySocketsChanged());
        hidden->setChecked(false); QVERIFY(!page.hideMySocketsChanged());
        QVERIFY(page.saveToConfig(core.path()));
        restored.loadFromConfig(core.path());
        QVERIFY(!restored.findChild<QCheckBox*>("hideMySockets")->isChecked());
    }

    void audioPath() {
        SettingsCore core; QVERIFY(core.start());
        QTranslator translator; QVERIFY(translator.load(":/translations/chatgui_ru.qm"));
        QVERIFY(qApp->installTranslator(&translator));
        auto remove = qScopeGuard([&] { qApp->removeTranslator(&translator); });
        const QString screenshots = qEnvironmentVariable("UTUN_THEME_SCREENSHOTS");
        AudioDeviceSettingsPage page(&core.db,nullptr); page.loadFromDb();
        page.resize(692,1050); page.show(); QCoreApplication::processEvents();
        auto* panel = page.findChild<QWidget*>("audioPathPanel"); QVERIFY(panel);
        auto* bitrate = page.findChild<QComboBox*>("pathLc3Rate");
        auto* stream = page.findChild<QComboBox*>("pathStreamRate");
        auto* call = page.findChild<QComboBox*>("pathCallRate");
        auto* radio = page.findChild<QComboBox*>("pathRadioRate");
        auto* legacyRadio = page.findChild<QComboBox*>("radioOpusBitrate");
        auto* voice = page.findChild<QComboBox*>("voiceCodecPreset");
        QVERIFY(stream && call && radio && voice && legacyRadio);
        QVERIFY(stream->isVisible() && !call->isVisible() && !radio->isVisible() && !voice->isVisible());
        QCOMPARE(stream->currentData().toInt(), 128);
        auto* pcmReserve = page.findChild<QSlider*>("pathReserve");
        QVERIFY(!page.findChild<QSlider*>("pathMaster") && !page.findChild<QPushButton*>("pathMute"));
        QVERIFY(pcmReserve && pcmReserve->isVisible());
        auto* gain = page.findChild<QSlider*>("pathGain");
        QVERIFY(bitrate && pcmReserve && gain && bitrate->isVisible());
        const int voiceBefore = VoiceEncoder::preset();
        auto reset = qScopeGuard([voiceBefore] {
            VoiceEncoder::setPreset(voiceBefore);
            audio_path::streamOpus.set(128);
            audio_path::queue.set(3); audio_path::lc3.set(256); audio_path::gain.set(20);
            audio_compressor_set_live_dynamics(20, 2);
        });
        const auto checkFilterTips = [&] {
            for (int i : {1,2}) {
                auto* stage = panel->findChild<QCheckBox*>(AudioCapture::micStageKeys[i]);
                QVERIFY(stage && stage->isVisible());
                const auto tip = stage->toolTip();
                QVERIFY(tip.contains(i==1 ? "остаточное эхо" : "4 кГц"));
                QVERIFY(tip.contains(i==1 ? "10 мс" : "25 дБ"));
                QCOMPARE(stage->accessibleDescription(),tip);
                // Наведение на график внутри карточки, в стороне от кнопки питания.
                const auto at = stage->geometry().center()+QPoint(-32,54);
                QHelpEvent help(QEvent::ToolTip,at,panel->mapToGlobal(at));
                QVERIFY(QApplication::sendEvent(panel,&help));
                QCOMPARE(QToolTip::text(),tip);
            }
            QToolTip::hideText();
        };
        checkFilterTips();
        QVERIFY(!panel->findChild<QPushButton*>("pathMotion"));
        auto* input = page.findChild<QComboBox*>("pathInput");
        auto* output = page.findChild<QComboBox*>("pathOutput");
        QVERIFY(input && output);
        const auto bufferShot = [panel](QComboBox* picker) {
            const auto corner = picker->mapTo(panel,QPoint(0,picker->height()+4));
            return panel->grab(QRect(corner,QSize(52,74))).toImage();
        };
        const auto checkMotion = [&] {
            const auto mic = bufferShot(input), speakers = bufferShot(output);
            QTRY_VERIFY_WITH_TIMEOUT(bufferShot(input)!=mic && bufferShot(output)!=speakers,1000);
        };
        checkMotion();
        if (!screenshots.isEmpty()) QVERIFY(panel->grab().save(screenshots+"/path.png"));
#ifdef __linux__
        auto* mode = page.findChild<QComboBox*>("linuxAudioMode"); QVERIFY(mode);
        mode->setCurrentIndex(mode->findData(2));
        QVERIFY(page.findChild<QSlider*>("pathDma")->isVisible());
        checkMotion();
        if (!screenshots.isEmpty()) QVERIFY(panel->grab().save(screenshots+"/direct.png"));
        // Обезличенные снимки разных окон ALSA на HDA PCH. Отрисовка не открывает физическое устройство.
        auto* path = static_cast<AudioPathPanel*>(panel);
        audio_path::Device out{"ALSA · DMA",480,120,30,48000,112,120};
        audio_path::Device in{"ALSA · DMA",1920,120,40,48000,40,0,16};
        path->setDeviceInfo(out,in);
        const auto plain = panel->grab().toImage();
        out.jitter = {84,120}; in.jitter = {8,40};
        path->setDeviceInfo(out,in);
        const auto measured = panel->grab().toImage();
        QVERIFY(plain.copy(433,253,75,74)!=measured.copy(433,253,75,74));
        QVERIFY(plain.copy(33,439,75,74)!=measured.copy(33,439,75,74));
        if (!screenshots.isEmpty()) QVERIFY(measured.save(screenshots+"/jitter.png"));
        path->setDeviceInfo({},{});
        mode->setCurrentIndex(mode->findData(0));
        QVERIFY(!page.findChild<QSlider*>("pathDma")->isVisible());
#endif
        QTest::keyClick(gain,Qt::Key_Up);
        QCOMPARE(audio_path::gain.get(),21);
        stream->setCurrentIndex(stream->findData(192));
        QCOMPARE(audio_path::streamOpus.get(),192);
        bitrate->setCurrentIndex(1); pcmReserve->setValue(73);
        uasync_poll(core.ua,0);
        QVERIFY(core.db.getUiState("stream_pcm_reserve_ms").isEmpty());
        QVERIFY(core.db.getUiState("mic_live_gain_db").isEmpty());
        QCOMPARE(audio_path::queue.get(),73);
        QCOMPARE(audio_path::lc3.get(),320);
        QVERIFY(page.applyAndSave(false));
        uasync_poll(core.ua,0);
        QCOMPARE(core.db.getUiStateInt("stream_pcm_reserve_ms",0),73);
        QCOMPARE(core.db.getUiStateInt("mic_live_gain_db",0),21);
        QVERIFY(core.db.getUiState("call_video_bitrate_range_kbps").isEmpty());
        audio_path::gain.set(20);
        audio_path::streamOpus.set(64);
        AudioDeviceSettingsPage::restorePath(&core.db);
        QCOMPARE(audio_path::streamOpus.get(),192);
        QCOMPARE(audio_path::lc3.get(),320);
        QCOMPARE(audio_path::gain.get(),21);
        page.selectProfile(AudioDeviceSettingsPage::Profile::Voice);
        QVERIFY(!gain->isVisible() && !bitrate->isVisible() && page.findChild<QSlider*>("compressorMaxGain")->isVisible());
        page.findChild<QPushButton*>("pathMore")->click();
        QVERIFY(page.findChild<QSlider*>("compressorLookahead")->isVisible());
        QVERIFY(voice->isVisible() && !call->isVisible() && !radio->isVisible() && !stream->isVisible());
        voice->setCurrentIndex(0);
        if (!screenshots.isEmpty()) QVERIFY(panel->grab().save(screenshots+"/voice.png"));
        page.selectProfile(AudioDeviceSettingsPage::Profile::Call);
        QVERIFY(gain->isVisible() && !page.findChild<QSlider*>("pathReserve")->isVisible());
        QVERIFY(call->isVisible() && radio->isVisible() && !voice->isVisible() && !stream->isVisible());
        QCOMPARE(call->currentData().toInt(),1);
        call->setCurrentIndex(2);
        legacyRadio->setCurrentIndex(2);
        QCOMPARE(radio->currentData().toInt(),64);
        radio->setCurrentIndex(radio->findData(96));
        QCOMPARE(legacyRadio->currentData().toInt(),96);
        uasync_poll(core.ua,0);
        QCOMPARE(VoiceEncoder::preset(),0);
        QVERIFY(core.db.getUiState("voice_opus_preset").isEmpty());
        QCOMPARE(chat_setting_get_int(core.inst,"opus_codec_preset",-1),2);
        QCOMPARE(chat_setting_get_int(core.inst,"radio_opus_bitrate",-1),96);
        QVERIFY(page.applyAndSave(false));
        uasync_poll(core.ua,0);
        QCOMPARE(core.db.getUiStateInt("voice_opus_preset",-1),0);
        QCOMPARE(audio_path::streamOpus.get(),192);
        QCOMPARE(audio_path::lc3.get(),320);
        AudioDeviceSettingsPage restored(&core.db,nullptr); restored.loadFromDb();
        for (auto* control : {bitrate,stream,call,radio,voice}) {
            auto* saved = restored.findChild<QComboBox*>(control->objectName());
            QVERIFY(saved); QCOMPARE(saved->currentData(),control->currentData());
        }
        if (!screenshots.isEmpty()) QVERIFY(panel->grab().save(screenshots+"/calls.png"));
        page.resize(425,1420); QCoreApplication::processEvents();
        QVERIFY(panel->height()>1100);
        checkFilterTips();
        checkMotion();
        page.hide();
        const auto paused = bufferShot(input);
        QTest::qWait(120);
        QCOMPARE(bufferShot(input),paused);
        page.show();
        QCoreApplication::processEvents();
        checkMotion();
        if (!screenshots.isEmpty()) QVERIFY(panel->grab().save(screenshots+"/compact.png"));
    }

    void audioCancel() {
        SettingsCore core; QVERIFY(core.start());
        auto* sound = SoundManager::instance();
        const int voiceBefore = VoiceEncoder::preset();
        const int gainBefore = audio_path::gain.get();
        const int reserveBefore = audio_path::queue.get();
        const auto outputBefore = sound->playbackDevice(), inputBefore = sound->captureDevice();
        const auto directBefore = sound->useCommonOutputForDirectStream();
#ifdef __linux__
        const auto captureBefore = sound->directCapture();
#endif
        // Настройки в работающем ядре могут отличаться от умолчаний GUI.
        QCOMPARE(chat_setting_set(core.inst,"radio_opus_bitrate","64"),0);
        const int compressorBefore = chat_setting_get_int(core.inst,"compressor_enabled",-1);
        QFile file(core.path()); QVERIFY(file.open(QIODevice::ReadOnly));
        const auto original = file.readAll(); file.close();
        AudioCapture::setMicStages({true,true,true,true,true,true});
        for (int action = 0; action < 4; ++action) {
            auto dialog = std::make_unique<SettingsDialog>(core.path(),&core.db,nullptr,nullptr);
            dialog->show();
            dialog->findChild<QPushButton*>("advancedSettings")->click();
            auto* cancel = dialog->findChild<QPushButton*>("settingsCancel");
            auto* save = dialog->findChild<QPushButton*>("settingsSave");
            QVERIFY(cancel && cancel->isVisible() && save && save->isVisible() && save->isDefault());
            auto* page = dialog->findChild<AudioDeviceSettingsPage*>(); QVERIFY(page && page->isVisible());
            page->findChild<QSlider*>("pathReserve")->setValue(23);
            page->findChild<QSlider*>("pathGain")->setValue(42);
            page->findChild<QCheckBox*>("mic_output_compressor_enabled")->setChecked(false);
            page->findChild<QSpinBox*>("compressorVadMaxGain")->setValue(23);
            page->findChild<QComboBox*>("pathRadioRate")->setCurrentIndex(3);
            page->findChild<QComboBox*>("pathCallRate")->setCurrentIndex(2);
            page->findChild<QComboBox*>("voiceCodecPreset")->setCurrentIndex(0);
            page->findChild<QCheckBox*>("voiceCompressor")->setChecked(true);
            page->findChild<QSlider*>("compressorTargetLevel")->setValue(-12);
#ifdef __linux__
            page->findChild<QComboBox*>("linuxAudioMode")->setCurrentIndex(2);
            QVERIFY(sound->directAlsa() && sound->directCapture());
#endif
            QCOMPARE(audio_path::gain.get(),42);
            QCOMPARE(audio_path::queue.get(),23);
            QCOMPARE(audio_compressor_mic_output_enabled(1),0);
            QCOMPARE(audio_compressor_shared_vad_max_gain(),23);
            QCOMPARE(VoiceEncoder::preset(),0);
            if (action == 0) {
                uasync_poll(core.ua,0);
                QCOMPARE(chat_setting_get_int(core.inst,"radio_opus_bitrate",-1),96);
                QCOMPARE(chat_setting_get_int(core.inst,"opus_codec_preset",-1),2);
                cancel->click();
            } else if (action == 1) QTest::keyClick(dialog.get(),Qt::Key_Escape);
            else if (action == 2) dialog->close();
            else dialog.reset(); // Родитель окна эфира закрыт до исполнения команд.
            if (dialog) QVERIFY(!dialog->isVisible());
            uasync_poll(core.ua,0);
            QCOMPARE(audio_path::gain.get(),gainBefore);
            QCOMPARE(audio_path::queue.get(),reserveBefore);
            QCOMPARE(VoiceEncoder::preset(),voiceBefore);
            QCOMPARE(audio_compressor_mic_output_enabled(0),1);
            QCOMPARE(audio_compressor_shared_vad_max_gain(),10);
            QCOMPARE(audio_compressor_shared_target_level(),1.f);
            QCOMPARE(chat_setting_get_int(core.inst,"radio_opus_bitrate",-1),64);
            QCOMPARE(chat_setting_get_int(core.inst,"opus_codec_preset",-1),1);
            QCOMPARE(chat_setting_get_int(core.inst,"compressor_enabled",-1),compressorBefore);
            QCOMPARE(sound->playbackDevice(),outputBefore);
            QCOMPARE(sound->captureDevice(),inputBefore);
            QCOMPARE(sound->useCommonOutputForDirectStream(),directBefore);
#ifdef __linux__
            QCOMPARE(sound->directCapture(),captureBefore);
#endif
            for (const char* key : {"mic_live_gain_db","stream_pcm_reserve_ms","voice_opus_preset",
                                    "mic_output_compressor_enabled","radio_opus_bitrate","opus_codec_preset","compressor_enabled",
                                    "compressor_target_level_db","audio_capture_direct","audio_wavert"})
                QVERIFY2(core.db.getUiState(key).isEmpty(),key);
            QVERIFY(file.open(QIODevice::ReadOnly)); QCOMPARE(file.readAll(),original); file.close();
        }
    }

    void radioAudioSettings() {
        MainWindow window(nullptr, nullptr, QString());
        auto* button = window.findChild<QPushButton*>("radioAudioSettings");
        QVERIFY(button && button->isEnabled());
        const auto before = audio_path::rise.get();
        button->click();
        QPointer<QDialog> dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
        QVERIFY(dialog && dialog->isVisible());
        auto* bitrate = dialog->findChild<QComboBox*>("pathRadioRate");
        auto* level = dialog->findChild<QSlider*>("pathRise");
        auto* cancel = dialog->findChild<QPushButton*>("settingsCancel");
        QVERIFY(bitrate && bitrate->isVisible() && level && level->isVisible() && cancel);
        level->setValue(37);
        QCOMPARE(audio_path::rise.get(),37);
        cancel->click();
        QTRY_VERIFY(!dialog);
        QCOMPARE(audio_path::rise.get(),before);
    }

    void audioSaveAndReopen() {
        SettingsCore core; QVERIFY(core.start());
        QTranslator translator; QVERIFY(translator.load(":/translations/chatgui_ru.qm"));
        QVERIFY(qApp->installTranslator(&translator));
        auto remove = qScopeGuard([&] { qApp->removeTranslator(&translator); });
        using Page = AudioDeviceSettingsPage;
        QWidget anchor;
        AudioRecorder recorder;
        const int queueBefore = audio_path::queue.get();
        const auto reset = qScopeGuard([&] { audio_path::queue.set(queueBefore); });
        const auto screenshots = qEnvironmentVariable("UTUN_THEME_SCREENSHOTS");
        for (bool save : {true,false}) {
            QPointer<QDialog> window = Page::openDialog(&anchor,&core.db,&recorder,core.path(),
                                                       save ? Page::Profile::Call : Page::Profile::Broadcast);
            QCoreApplication::processEvents();
            auto* pcmReserve = window->findChild<QSlider*>("pathReserve");
            auto* radio = window->findChild<QComboBox*>("pathRadioRate");
            auto* compressor = window->findChild<QCheckBox*>("voiceCompressor");
            auto* button = window->findChild<QPushButton*>(save ? "settingsSave" : "settingsCancel");
            QVERIFY(pcmReserve && radio && compressor && button && button->isVisible());
            QCOMPARE(button->text(),save ? QStringLiteral("Сохранить") : QStringLiteral("Отмена"));
            QCOMPARE(radio->isVisible(),save);
            if (!save) {
                QCOMPARE(pcmReserve->value(),67);
                QCOMPARE(radio->currentData().toInt(),96);
                QVERIFY(compressor->isChecked());
            }
            pcmReserve->setValue(save ? 67 : 11);
            radio->setCurrentIndex(radio->findData(save ? 96 : 16));
            compressor->setChecked(save);
            uasync_poll(core.ua,0);
            QCOMPARE(audio_path::queue.get(),save ? 67 : 11);
            QCOMPARE(recorder.isCompressorEnabled(),save);
            QCOMPARE(chat_setting_get_int(core.inst,"radio_opus_bitrate",-1),save ? 96 : 16);
            QCOMPARE(core.db.getUiStateInt("stream_pcm_reserve_ms",-1),save ? -1 : 67);
            if (save && !screenshots.isEmpty()) QVERIFY(window->grab().save(screenshots+"/actions.png"));
            button->click();
            QTRY_VERIFY(!window);
            uasync_poll(core.ua,0);
            QCOMPARE(audio_path::queue.get(),67);
            QCOMPARE(chat_setting_get_int(core.inst,"radio_opus_bitrate",-1),96);
            QVERIFY(recorder.isCompressorEnabled());
            QCOMPARE(core.db.getUiStateInt("stream_pcm_reserve_ms",-1),67);
            QCOMPARE(core.db.getUiStateInt("radio_opus_bitrate",-1),96);
            QVERIFY(core.db.getUiState("call_video_bitrate_range_kbps").isEmpty());
            QSettings config(core.path(),QSettings::IniFormat);
            QCOMPARE(config.value("chatserver/radio_opus_bitrate").toInt(),96);
            QVERIFY(!config.contains("chatserver/radio_capture_stereo"));
        }
    }

    void lastLatencyProbe() {
        SettingsCore core; QVERIFY(core.start());
        QTranslator translator; QVERIFY(translator.load(":/translations/chatgui_ru.qm"));
        QVERIFY(qApp->installTranslator(&translator));
        auto remove = qScopeGuard([&] { qApp->removeTranslator(&translator); });
        AudioDeviceSettingsPage page(&core.db,nullptr); page.loadFromDb();
        page.setLocale(QLocale("ru_RU")); page.resize(692,1050); page.show();
        QCoreApplication::processEvents();
        auto* panel = static_cast<AudioPathPanel*>(page.findChild<QWidget*>("audioPathPanel"));
        auto* button = page.findChild<QPushButton*>("testAudioLatency");
        QVERIFY(panel && button);
        AcousticLoop::Stats s;
        panel->measure(s);
        QCOMPARE(button->accessibleDescription(),QString("Последняя проба · —"));
        s.detected = 12; s.last = 9.4375; s.median = 10.25; s.p95 = 11.5;
        panel->measure(s);
        QCOMPARE(button->accessibleDescription(),QString("Последняя проба · 9,44 мс"));
        const auto shots = qEnvironmentVariable("UTUN_THEME_SCREENSHOTS");
        if (!shots.isEmpty()) QVERIFY(panel->grab().save(shots+"/latest.png"));
        s.last = -1; ++s.missed;
        panel->measure(s);
        QCOMPARE(button->accessibleDescription(),QString("Последняя проба · Нет отклика"));
        if (!shots.isEmpty()) {
            page.resize(360,1500); QCoreApplication::processEvents();
            QVERIFY(panel->grab().save(shots+"/latest-compact.png"));
        }
        s.interrupted = true; ++s.broken;
        panel->measure(s);
        QCOMPARE(button->accessibleDescription(),QString("Последняя проба · Сбой"));
        s.interrupted = false; ++s.detected; s.last = 12.5;
        panel->measure(s);
        QCOMPARE(button->accessibleDescription(),QString("Последняя проба · 12,50 мс"));
    }

    void compressorRange() {
        using Monitor = CompressorMonitor;
        std::array<Monitor::Point,54> curve{};
        curve.fill({-30,-20,0,false});
        curve[0].input = -2; curve[1].input = -55; curve[3].output = -4;
        auto at = [&](int pos, double Monitor::Point::*member) {
            return Monitor::levelRange(curve.data(), &curve[pos], member);
        };
        // Полсекунды — 50 точек вместе с текущей. Проверяем выход обоих пиков за границу окна.
        QCOMPARE(at(49,&Monitor::Point::input).high,-2.);
        QCOMPARE(at(50,&Monitor::Point::input).high,-30.);
        QCOMPARE(at(50,&Monitor::Point::input).low,-55.);
        QCOMPARE(at(51,&Monitor::Point::input).low,-30.);
        QCOMPARE(at(52,&Monitor::Point::output).high,-4.);
        QCOMPARE(at(53,&Monitor::Point::output).high,-20.);
        curve[4].gap = true;
        QCOMPARE(at(52,&Monitor::Point::output).high,-20.);
        QCOMPARE(at(3,&Monitor::Point::output).high,-4.);
    }

    void compressorMonitorLevels() {
        using Monitor = CompressorMonitor;
        Monitor::Settings settings{true,20,2,200,40,0};
        Monitor monitor(Monitor::Profile::Voice,settings);
        std::array<int16_t,960> pcm;
        std::fill_n(pcm.begin(),480,1024);
        std::fill_n(pcm.begin()+480,480,2048);
        monitor.submit(pcm.data(),137,1,false);
        monitor.submit(pcm.data()+137,823,1,false);
        pcm.fill(512);
        for (int i=0; i<2; ++i) monitor.submit(pcm.data(),960,1,false);
        Monitor::Point point;
        auto get = [&] {
            QElapsedTimer clock; clock.start();
            while (!monitor.pop(point)) {
                if (monitor.failed() || clock.elapsed()>2000) return false;
                QTest::qWait(5);
            }
            return true;
        };
        QVERIFY(get());
        QVERIFY(std::abs(point.input + 30.103) < .001);
        QVERIFY(point.gain > 0 && std::abs(point.output-point.input-point.gain) < .02);
        QVERIFY(get());
        QVERIFY(std::abs(point.input + 24.0824) < .001);
        QVERIFY(!monitor.pop(point)); // Ещё две порции ожидают упреждения.
        settings.enabled = false;
        monitor.configure(settings);
        monitor.submit(pcm.data(),960,1,true);
        QVERIFY(get() && point.gap);
        QCOMPARE(point.input,point.output);
        QCOMPARE(point.gain,0.);
        QVERIFY(std::abs(point.input + 36.1236) < .001);
    }

#ifdef UTUN_TEST_SETTINGS_NULL_AUDIO
    void compressorMicrophoneGraph() {
        SettingsCore core; QVERIFY(core.start());
        auto* sound = SoundManager::instance();
        QVERIFY(sound->init() && sound->context()->backend==ma_backend_null);
        virtualVoice = true;
        const auto reset = qScopeGuard([&] {
            virtualVoice = false;
            AudioCapture::setMicStages({true,true,true,true,true,true});
            sound->shutdown();
        });
        QTranslator translator; QVERIFY(translator.load(":/translations/chatgui_ru.qm"));
        QVERIFY(qApp->installTranslator(&translator));
        auto remove = qScopeGuard([&] { qApp->removeTranslator(&translator); });
        AudioDeviceSettingsPage page(&core.db,nullptr); page.loadFromDb();
        page.resize(692,1050); page.show(); QCoreApplication::processEvents();
        auto* panel = page.findChild<QWidget*>("audioPathPanel");
        auto* power = page.findChild<QCheckBox*>("mic_output_compressor_enabled");
        auto* mic = page.findChild<QPushButton*>("pathPlay");
        auto* cursor = page.findChild<QSlider*>("pathHistoryCursor");
        QVERIFY(panel && power && mic && cursor);
        QVERIFY(!AudioCapture::busyForLatencyTest() && !mic->isChecked());
        page.findChild<QCheckBox*>("mic_vad_growth_enabled")->setChecked(false);
        if (power->isChecked()) power->click();
        power->click();
        QVERIFY(mic->isChecked() && AudioCapture::busyForLatencyTest());
        QTRY_VERIFY_WITH_TIMEOUT(AudioCapture::captureInfo().chunk>0,3000);
        const auto shot = [&] { return panel->grab(cursor->geometry()).toImage(); };
        QTest::qWait(220);
        const auto first = shot();
        QTRY_VERIFY_WITH_TIMEOUT(shot()!=first,2000);
        const auto screenshots = qEnvironmentVariable("UTUN_THEME_SCREENSHOTS");
        if (!screenshots.isEmpty()) {
            QTest::qWait(6100);
            QVERIFY(panel->grab().save(screenshots+"/microphone.png"));
        }
        mic->click();
        QVERIFY(!AudioCapture::busyForLatencyTest());
        const auto freeze = shot();
        QTest::qWait(150);
        QCOMPARE(shot(),freeze);
        // Пересоздаём слой кривых на другой ширине. Полная отрисовка должна совпадать с прокрученной.
        const auto initialSize = page.size();
        page.resize(552,initialSize.height()); QCoreApplication::processEvents();
        QVERIFY(shot().width() < freeze.width());
        page.resize(initialSize); QCoreApplication::processEvents();
        QCOMPARE(shot(),freeze);
        auto* target = page.findChild<QSlider*>("compressorTargetLevel");
        QVERIFY(target);
        const int before = target->value();
        target->setValue(before < -12 ? -6 : -24);
        QVERIFY(shot()!=freeze);
        target->setValue(before);
        QCOMPARE(shot(),freeze);
        mic->click();
        QVERIFY(mic->isChecked());
        page.findChild<QPushButton*>("pathFold")->click();
        QVERIFY(!mic->isChecked() && !AudioCapture::busyForLatencyTest());
        page.selectProfile(AudioDeviceSettingsPage::Profile::Voice);
        page.findChild<QPushButton*>("pathFold")->click();
        mic->click();
        QVERIFY(mic->isChecked());
        page.hide();
        QVERIFY(!AudioCapture::busyForLatencyTest());
    }

#if __has_include(<QtTest/qtestwheel.h>)
    // UTUN_PROFILE_AUDIO_SCROLL=1 заполняет все 6 с истории и измеряет серии по 1,7 с.
    // Тайминги зависят от ПК. В CI проверяем саму прокрутку и неизменность графика на паузе.
    void compressorScroll() {
        SettingsCore core; QVERIFY(core.start());
        auto* sound = SoundManager::instance();
        QVERIFY(sound->init() && sound->context()->backend==ma_backend_null);
        virtualVoice = true;
        const auto reset = qScopeGuard([&] { virtualVoice = false; sound->shutdown(); });
        QTranslator translator; QVERIFY(translator.load(":/translations/chatgui_ru.qm"));
        QVERIFY(qApp->installTranslator(&translator));
        auto remove = qScopeGuard([&] { qApp->removeTranslator(&translator); });
        struct Window : SettingsDialog {
            using SettingsDialog::SettingsDialog;
            QElapsedTimer wheel;
            QVector<double> times;
            bool event(QEvent* e) override {
                if (e->type()!=QEvent::UpdateRequest || !wheel.isValid()) return SettingsDialog::event(e);
                const bool result = SettingsDialog::event(e);
                times.append(wheel.nsecsElapsed()/1e6);
                wheel.invalidate();
                return result;
            }
        } window(core.path(),&core.db,nullptr,nullptr);
        window.setAttribute(Qt::WA_DontShowOnScreen);
        window.show();
        window.findChild<QPushButton*>("advancedSettings")->click();
        window.resize(960,740);
        QCoreApplication::processEvents();
        auto* page = window.findChild<AudioDeviceSettingsPage*>();
        QVERIFY(page && page->isVisible());
        auto* scroll = qobject_cast<QScrollArea*>(page->parentWidget()->parentWidget());
        auto* panel = page->findChild<QWidget*>("audioPathPanel");
        auto* cursor = page->findChild<QSlider*>("pathHistoryCursor");
        auto* play = page->findChild<QPushButton*>("pathPlay");
        QVERIFY(scroll && panel && cursor && play);
        auto* bar = scroll->verticalScrollBar();
        QVERIFY(bar->maximum()>144);
        const bool profile = qEnvironmentVariableIntValue("UTUN_PROFILE_AUDIO_SCROLL")!=0;
        auto run = [&](const char* state) {
            bar->setValue(bar->maximum());
            QTest::qWait(80);
            auto* view = scroll->viewport();
            const auto pt = view->mapTo(&window,QPoint(view->width()/2,view->height()*2/3));
            int sign = 1, sent = 0, moved = 0;
            window.times.clear();
            QEventLoop loop;
            QTimer spin;
            spin.setTimerType(Qt::PreciseTimer);
            connect(&spin,&QTimer::timeout,&loop,[&] {
                const int from = bar->value();
                if (from==bar->maximum()) sign = 1;
                if (from<=bar->maximum()-144) sign = -1;
                ++sent;
                window.wheel.start();
                QTest::wheelEvent(window.windowHandle(),pt,QPoint(0,sign*30));
                if (bar->value()!=from) ++moved;
            });
            spin.start(16);
            QTimer::singleShot(profile ? 1700 : 240,Qt::PreciseTimer,&loop,&QEventLoop::quit);
            loop.exec();
            spin.stop();
            window.wheel.invalidate();
            auto& times = window.times;
            QVERIFY(moved>0 && !times.isEmpty());
            std::sort(times.begin(),times.end());
            qInfo("Audio scroll %s DPR=%.2f moved=%d/%d paints=%d wheel to paint median=%.2f p95=%.2f max=%.2f ms",
                  state,window.devicePixelRatioF(),moved,sent,int(times.size()),times[times.size()/2],times[times.size()*95/100],times.last());
        };
        run("empty");
        play->click();
        QVERIFY(play->isChecked());
        QTRY_VERIFY_WITH_TIMEOUT(AudioCapture::captureInfo().chunk>0,3000);
        QTest::qWait(profile ? 6400 : 300);
        run("live");
        QVERIFY(play->isChecked());
        play->click();
        const auto freeze = panel->grab(cursor->geometry()).toImage();
        run("paused");
        QCOMPARE(panel->grab(cursor->geometry()).toImage(),freeze);
        window.reject();
    }
#endif
#endif

    void noiseSuppressionDefaultsAndRuntimeWithoutConfig() {
        SettingsCore core; QVERIFY(core.start());
        AudioDeviceSettingsPage page(&core.db, nullptr); page.loadFromDb();
        auto* enabled = page.findChild<QCheckBox*>("noiseSuppressionEnabled");
        auto* level = page.findChild<QSpinBox*>("noiseSuppressionDb");
        QVERIFY(enabled && level && enabled->isChecked() && level->isEnabled());
        QCOMPARE(level->value(), -20);
        QCOMPARE(chat_setting_get_int(core.inst, "noise_suppression_enabled", 0), 1);
        QCOMPARE(chat_setting_get_int(core.inst, "noise_suppression_db", 0), -20);
        enabled->setChecked(false); level->setValue(-35); page.applyAndSave();
        uasync_poll(core.ua, 0);
        QCOMPARE(chat_setting_get_int(core.inst, "noise_suppression_enabled", -1), 0);
        QCOMPARE(chat_setting_get_int(core.inst, "noise_suppression_db", 0), -35);
        AudioDeviceSettingsPage restored(&core.db, nullptr); restored.loadFromDb();
        QVERIFY(!restored.findChild<QCheckBox*>("noiseSuppressionEnabled")->isChecked());
        QCOMPARE(restored.findChild<QSpinBox*>("noiseSuppressionDb")->value(), -35);
    }
#ifdef __linux__
#ifdef UTUN_TEST_SETTINGS_NULL_AUDIO
    void continuousAcousticTest() {
        SettingsCore core; QVERIFY(core.start());
        auto* sound = SoundManager::instance();
        QVERIFY(sound->init() && sound->context() && sound->context()->backend == ma_backend_null);
        const auto reset = qScopeGuard([&] { sound->shutdown(); });
        AudioDeviceSettingsPage page(&core.db, nullptr);
        page.loadFromDb();
        auto* button = page.findChild<QPushButton*>("testAudioLatency");
        auto* result = page.findChild<QLabel*>("audioLatencyResult");
        auto* mode = page.findChild<QComboBox*>("linuxAudioMode");
        QVERIFY(button && result && mode);
        mode->setCurrentIndex(mode->findData(0));
        page.show();
        const auto launch = [&](QMessageBox::StandardButton answer) {
            QTimer::singleShot(0, &page, [answer] {
                if (auto* box = qobject_cast<QMessageBox*>(QApplication::activeModalWidget())) box->button(answer)->click();
            });
            button->click();
        };
        const auto title = button->text();
        launch(QMessageBox::Cancel);
        QVERIFY(mode->isEnabled() && result->isHidden());
        launch(QMessageBox::Yes);
        QVERIFY(!mode->isEnabled() && button->isEnabled() && result->isVisible());
        QCOMPARE(button->text(), QCoreApplication::translate("ChatGui", "Finish"));
        const auto absent = QCoreApplication::translate("ChatGui", "No reliable signal. Check the microphone position and volume.");
        const auto interrupted = QCoreApplication::translate("ChatGui", "Last measurement interrupted by an audio glitch.");
        QTRY_VERIFY_WITH_TIMEOUT(result->text().contains(absent) || result->text().contains(interrupted), 4000);
        const auto lastProbe = QCoreApplication::translate("AudioPath", "Last probe")+" · ";
        QVERIFY(button->accessibleDescription() == lastProbe+QCoreApplication::translate("AudioPath","No response") ||
                button->accessibleDescription() == lastProbe+QCoreApplication::translate("AudioPath","Glitch"));
        const auto first = result->text();
        QTRY_VERIFY_WITH_TIMEOUT(result->text() != first, 2000);
        QVERIFY(!mode->isEnabled());
        button->click();
        QCOMPARE(button->text(), title);
        QVERIFY(mode->isEnabled() && result->text().contains(QCoreApplication::translate("ChatGui", "Test finished.")));
        const auto summary = result->text();
        auto* history = page.findChild<QPushButton*>("pathHistory");
        QVERIFY(history && history->isVisible());
        history->click();
        QVERIFY(page.findChild<QPushButton*>("pathTestMic")->isVisible());
        const auto screenshots = qEnvironmentVariable("UTUN_THEME_SCREENSHOTS");
        if (!screenshots.isEmpty()) {
            page.resize(692,1440); QCoreApplication::processEvents();
            QVERIFY(page.findChild<QWidget*>("audioPathPanel")->grab().save(screenshots+"/loop.png"));
        }
        history->click();
        QTest::qWait(250);
        QCOMPARE(result->text(), summary);
        launch(QMessageBox::Yes);
        QVERIFY(!mode->isEnabled());
        QCOMPARE(button->accessibleDescription(),lastProbe+"—");
        auto* reserve = page.findChild<QSlider*>("pathReserve"); QVERIFY(reserve);
        const int streamBefore = audio_path::queue.get();
        QVERIFY(!reserve->isVisible());
        QCOMPARE(audio_path::queue.get(),streamBefore);
        page.hide();
        QVERIFY(mode->isEnabled() && button->text() == title);
        reserve->setValue(17);
        QCOMPARE(audio_path::queue.get(),17);
        page.discardChanges();
        QCOMPARE(audio_path::queue.get(),streamBefore);
        uasync_poll(core.ua,0);
        QVERIFY(core.db.getUiState("test_pcm_reserve_ms").isEmpty());
        QVERIFY(core.db.getUiState("stream_pcm_reserve_ms").isEmpty());
    }
#endif
    void linuxAudioMode() {
        SettingsCore core; QVERIFY(core.start());
        auto* sound = SoundManager::instance();
        sound->setDirectAlsa(false);
        AudioDeviceSettingsPage page(&core.db, nullptr); page.loadFromDb();
        auto* mode = page.findChild<QComboBox*>("linuxAudioMode");
        auto* warning = page.findChild<QLabel*>("linuxCaptureWarning");
        QVERIFY(mode && warning);
        QVERIFY(!mode->currentData().toBool() && warning->isHidden());
        mode->setCurrentIndex(mode->findData(1));
        QVERIFY(sound->directAlsa() && warning->isHidden());
        uasync_poll(core.ua, 0);
        QVERIFY(sound->directAlsa() && !sound->directCapture());
        QVERIFY(core.db.getUiState("audio_capture_direct").isEmpty());
        QVERIFY(page.applyAndSave(false));
        uasync_poll(core.ua, 0);
        QCOMPARE(core.db.getUiStateInt("audio_capture_direct", 0), 1);
        AudioDeviceSettingsPage restored(&core.db, nullptr); restored.loadFromDb();
        QCOMPARE(restored.findChild<QComboBox*>("linuxAudioMode")->currentData().toInt(), 1);
        mode->setCurrentIndex(mode->findData(2));
        page.applyAndSave(); uasync_poll(core.ua, 0);
        QVERIFY(sound->directAlsa() && sound->directCapture());
        QCOMPARE(core.db.getUiStateInt("audio_capture_direct", 0), 2);
        mode->setCurrentIndex(mode->findData(0));
        page.applyAndSave(); uasync_poll(core.ua, 0);
        QVERIFY(!sound->directAlsa());
        QCOMPARE(core.db.getUiStateInt("audio_capture_direct", -1), 0);
    }

    void linuxAudioWarningInGroupHeader() {
        MainWindow window(nullptr, nullptr, QString());
        auto* sound = SoundManager::instance();
        QVERIFY(sound->init());
        auto* badge = window.findChild<QToolButton*>("mainAudioWarning"); QVERIFY(badge && badge->isHidden());
        QVERIFY(window.findChild<QWidget*>("channelFooter")->findChild<QWidget*>("cpuLoadIndicator"));
        QCOMPARE(badge->parentWidget(), window.findChild<QWidget*>("channelTitle")->parentWidget());
        sound->setLinuxAudioRouting({}, "test-input", true, true);
        QVERIFY(badge->isHidden()); // До запроса захвата и вывода предупреждения нет.
        sound->setCaptureWarning("test-input", "Device busy");
        QVERIFY(!badge->isHidden() && badge->toolTip().contains(QStringLiteral("Device busy")));
        window.show();
        QTest::mouseClick(badge, Qt::LeftButton);
        QCOMPARE(sound->captureWarning("test-input"), QStringLiteral("This input has no direct ALSA device."));
        QVERIFY(!badge->isHidden() && !sound->outputAvailable());
        sound->setCaptureWarning("test-input", {});
        QVERIFY(badge->isHidden());
        sound->setCaptureWarning("test-input", "Device busy");
        sound->setLinuxAudioRouting({}, "test-input-2", true, true);
        QVERIFY(badge->isHidden());
        sound->setCaptureWarning("test-input-2", "Device busy");
        const uint64_t stream = 42;
        auto detach = qScopeGuard([&] { sound->detachStream(stream); });
        QVERIFY(sound->attachStream(stream, [](float*, unsigned, int64_t, uint64_t) {}));
        QVERIFY(!badge->isHidden() && !sound->outputWarning().isEmpty());
        QSignalSpy retry(sound, &SoundManager::outputRetrying);
        QTest::mouseClick(badge, Qt::LeftButton);
        QCOMPARE(retry.size(), 2);
        QCOMPARE(sound->captureWarning("test-input-2"), QStringLiteral("This input has no direct ALSA device."));
        QVERIFY(sound->outputAvailable() && !sound->exclusiveOutput() && !badge->isHidden());
        sound->detachStream(stream);
        QTRY_VERIFY(!sound->outputAvailable());
        QTest::mouseClick(badge, Qt::LeftButton);
        QCOMPARE(retry.size(), 4);
        QVERIFY(!sound->outputAvailable() && !sound->outputWarning().isEmpty());
        sound->setLinuxAudioRouting({}, {}, false);
        QVERIFY(badge->isHidden());
    }
#endif
#if defined(_WIN32) && defined(UTUN_TEST_SETTINGS_NULL_AUDIO)
    void waveRtWarningInGroupHeader() {
        MainWindow window(nullptr, nullptr, QString());
        auto* sound = SoundManager::instance();
        const uint64_t stream = 42;
        struct Cleanup {
            SoundManager* sound;
            uint64_t stream;
            ~Cleanup() { sound->detachStream(stream); sound->setWaveRt(false); sound->shutdown(); }
        } cleanup{sound, stream};
        sound->setWaveRt(false);
        auto* badge = window.findChild<QToolButton*>("mainAudioWarning"); QVERIFY(badge && badge->isHidden());
        QVERIFY(window.findChild<QWidget*>("channelFooter")->findChild<QWidget*>("cpuLoadIndicator"));
        QCOMPARE(badge->parentWidget(), window.findChild<QWidget*>("channelTitle")->parentWidget());
        sound->setWaveRt(true);
        QVERIFY(sound->init());
        QVERIFY(badge->isHidden()); // До первой попытки открыть выход отказа нет.
        QVERIFY(sound->attachStream(stream, [](float*, unsigned, int64_t, uint64_t) {}));
        QVERIFY(sound->outputAvailable() && !sound->exclusiveOutput());
        QVERIFY(!badge->isHidden() && badge->toolTip().contains(QStringLiteral("Could not open WaveRT playback.")));
        QVERIFY(badge->toolTip().contains(QStringLiteral("Using system audio.")));
        window.show();
        QSignalSpy retry(sound, &SoundManager::outputRetrying);
        QTest::mouseClick(badge, Qt::LeftButton);
        QCOMPARE(retry.size(), 2);
        QVERIFY(sound->outputAvailable() && !sound->exclusiveOutput() && !badge->isHidden());
        sound->detachStream(stream);
        QTRY_VERIFY(!sound->outputAvailable());
        QTest::mouseClick(badge, Qt::LeftButton);
        QCOMPARE(retry.size(), 4);
        QVERIFY(!sound->outputAvailable() && !badge->isHidden());
        QCOMPARE(sound->outputWarning(), QStringLiteral("Could not open WaveRT playback."));
        QVERIFY(sound->attachStream(stream, [](float*, unsigned, int64_t, uint64_t) {}));
        sound->setWaveRt(false);
        QVERIFY(badge->isHidden() && sound->outputWarning().isEmpty());
        QVERIFY(sound->outputAvailable());
    }
#endif
    void mediaGeometryCachedBeforeDatabaseWrite() {
        SettingsCore core; QVERIFY(core.start());
        MainWindow window(nullptr, nullptr, QString());
        const QString photo = core.directory.filePath("photo.png");
        QImage image(32, 24, QImage::Format_RGB32); image.fill(Qt::green); QVERIFY(image.save(photo));
        auto findWindow = [](const QString& name) -> QWidget* {
            for (auto* widget : QApplication::topLevelWidgets())
                if (widget->objectName() == name && widget->isVisible()) return widget;
            return nullptr;
        };
        QVERIFY(QMetaObject::invokeMethod(&window, "openImage", Q_ARG(QString, photo)));
        auto* viewer = findWindow("chatImageViewer"); QVERIFY(viewer && !viewer->isFullScreen());
        viewer->setGeometry(90, 70, 540, 360); QCoreApplication::processEvents();
        const QRect expected = viewer->normalGeometry();
        QVERIFY(viewer->close());
        QVERIFY(core.db.getUiState("media_window_geometry").isEmpty()); // uasync ещё не исполнил запись.
        QVERIFY(QMetaObject::invokeMethod(&window, "openVideo", Q_ARG(QString, core.directory.filePath("missing.mp4"))));
        auto* player = findWindow("chatVideoPlayer"); QVERIFY(player);
        QCOMPARE(player->normalGeometry(), expected);
        QVERIFY(QMetaObject::invokeMethod(player, "onEngineOpened", Q_ARG(int, 3840), Q_ARG(int, 2160),
                                         Q_ARG(qint64, 60000), Q_ARG(bool, false)));
        QCOMPARE(player->normalGeometry(), expected); QVERIFY(!player->isFullScreen());
        QVERIFY(player->close());
        QVERIFY(QMetaObject::invokeMethod(&window, "openImage", Q_ARG(QString, photo)));
        viewer = findWindow("chatImageViewer"); QVERIFY(viewer);
        QCOMPARE(viewer->normalGeometry(), expected);
        uasync_poll(core.ua, 0);
        const auto saved = QJsonDocument::fromJson(core.db.getUiState("media_window_geometry").toUtf8()).object();
        QCOMPARE(saved.value("x").toInt(), expected.x()); QCOMPARE(saved.value("y").toInt(), expected.y());
        QCOMPARE(saved.value("width").toInt(), expected.width()); QCOMPARE(saved.value("height").toInt(), expected.height());
        QVERIFY(viewer->close()); uasync_poll(core.ua, 0);
    }

    void bluetoothSettingsPersistAllPermissions() {
        QTemporaryDir directory; QVERIFY(directory.isValid());
        const QString path = directory.filePath("bluetooth.cfg");
        BluetoothSettingsPage page(path, nullptr);
        auto* enabled = page.findChild<QCheckBox*>("bluetoothEnabled");
        auto* advertise = page.findChild<QCheckBox*>("bluetoothAdvertise");
        auto* incoming = page.findChild<QCheckBox*>("bluetoothIncoming");
        QVERIFY(enabled && advertise && incoming);
        QVERIFY(!enabled->isChecked()); QVERIFY(!advertise->isEnabled());
        enabled->setChecked(true); advertise->setChecked(true); incoming->setChecked(true);
        QVERIFY(page.save());
        NodeConfig config(path); QVERIFY(config.load()); QCOMPARE(config.bluetoothFlags(), 7);
        BluetoothSettingsPage restored(path, nullptr);
        QVERIFY(restored.findChild<QCheckBox*>("bluetoothEnabled")->isChecked());
        QVERIFY(restored.findChild<QCheckBox*>("bluetoothIncoming")->isChecked());
        enabled->setChecked(false); QVERIFY(page.save());
        QVERIFY(config.load()); QCOMPARE(config.bluetoothFlags(), 6);
        BluetoothSettingsPage disabled(path, nullptr);
        QVERIFY(!disabled.findChild<QCheckBox*>("bluetoothEnabled")->isChecked());
    }
    void radioShortcutEditorSharesSettings() {
        SettingsCore core; QVERIFY(core.start());
        QWidget anchor; anchor.show();
        for (bool save : {false, true}) {
            SettingsDialog::editShortcut(&core.db, &anchor);
            QPointer<QDialog> popup = anchor.findChild<QDialog*>("radioShortcutPopup"); QVERIFY(popup);
            auto* check = popup->findChild<QCheckBox*>("radioPttDoublePress");
            auto* buttons = popup->findChild<QDialogButtonBox*>();
            QVERIFY(check && buttons && check->isChecked());
            QVERIFY(!popup->findChild<QSpinBox*>("radioBurstFrames"));
            check->setChecked(false);
            buttons->button(save ? QDialogButtonBox::Save : QDialogButtonBox::Cancel)->click();
            QTRY_VERIFY(!popup);
            uasync_poll(core.ua, 0);
            QCOMPARE(core.db.getUiStateInt("radio_ptt_double_press", 1), save ? 0 : 1);
        }
        RadioSettingsPage full(&core.db); QVERIFY(!full.doublePressEnabled());
    }

    void settingsNavigationRetainsDraft() {
        SettingsCore core; QVERIFY(core.start());
        SettingsDialog settings(core.path(), &core.db, nullptr, nullptr); settings.show();
        auto* navigation = settings.findChild<QListWidget*>("settingsNavigation"); QVERIFY(navigation);
        auto* theme = settings.findChild<QToolButton*>("theme-light"); QVERIFY(theme);
        auto* bitrate = settings.findChild<QSpinBox*>("callVideoMinimumBitrate"); QVERIFY(bitrate);
        auto* radio = settings.findChild<QComboBox*>("radioOpusBitrate"); QVERIFY(radio);
        theme->click(); bitrate->setValue(700); radio->setCurrentIndex(radio->findData(96));
        auto* advanced = settings.findChild<QPushButton*>("advancedSettings");
        auto* back = settings.findChild<QPushButton*>("settingsBack");
        auto* search = settings.findChild<QLineEdit*>("settingsSearch");
        QVERIFY(advanced && back && search);
        settings.showInterface(); advanced->click(); QVERIFY(search->isVisible());
        search->setText("no_such_setting"); QVERIFY(!settings.findChild<QWidget*>("settings-audio")->isVisible());
        search->setText("Radio"); QVERIFY(settings.findChild<QWidget*>("settings-radio")->isVisible());
        back->click(); QVERIFY(theme->isVisible() && theme->isChecked());
        advanced->click(); QVERIFY(search->text().isEmpty() && settings.findChild<QWidget*>("settings-audio")->isVisible());
        QStringList visited;
        for (int row = 0; row < navigation->count(); ++row) {
            auto* item = navigation->item(row);
            if (!(item->flags() & Qt::ItemIsSelectable)) continue;
            navigation->setCurrentRow(row); QCoreApplication::processEvents();
            const QString key = item->data(Qt::UserRole + 1).toString(); visited.append(key);
            auto* page = settings.findChild<QWidget*>("settings-" + key); QVERIFY(page && page->isVisible());
            QVERIFY(theme->isChecked()); QCOMPARE(bitrate->value(), 700);
            QCOMPARE(radio->currentData().toInt(), 96);
        }
        QCOMPARE(visited, QStringList({"profile", "interface", "sounds", "audio", "calls", "radio", "broadcast",
                                       "network", "bluetooth", "storage", "status", "database"}));
        QVERIFY(settings.findChild<QWidget*>("settings-interface")->isAncestorOf(theme));
        QVERIFY(settings.findChild<QWidget*>("settings-calls")->isAncestorOf(bitrate));
        QVERIFY(settings.findChild<QWidget*>("settings-radio")->isAncestorOf(radio));
        settings.reject();
        uasync_poll(core.ua,0);
        QCOMPARE(chat_setting_get_int(core.inst,"radio_opus_bitrate",-1),32);
        QVERIFY(core.db.getUiState("radio_opus_bitrate").isEmpty());
        NodeConfig restored(core.path()); QVERIFY(restored.load()); QCOMPARE(restored.theme(), QString("dark"));
        QCOMPARE(core.db.getUiState("call_video_bitrate_range_kbps"), QString());
    }

    void customCaptionControlsAndDrag() {
        MainWindow window(nullptr, nullptr, QString());
        window.resize(980, 620); window.show(); QCoreApplication::processEvents();
        auto* bar = window.findChild<QWidget*>("windowCaption");
#ifdef Q_OS_WIN
        if (!bar) { QVERIFY(!window.windowFlags().testFlag(Qt::FramelessWindowHint)); return; }
#endif
        DEBUG_DEBUG(DEBUG_CATEGORY_GENERAL, "Caption test: style=%s caption_present=%d visible=%d menu_widget=%s",
                    qPrintable(qApp->style()->objectName()), bool(bar), bar && bar->isVisible(),
                    window.menuWidget() ? window.menuWidget()->metaObject()->className() : "none");
        QVERIFY(bar && bar->isVisible()); QCOMPARE(bar->parentWidget(), window.centralWidget());
        QVERIFY(window.windowFlags().testFlag(Qt::FramelessWindowHint));
        auto* maximize = bar->findChild<QToolButton*>("captionMaximize");
        auto* minimize = bar->findChild<QToolButton*>("captionMinimize");
        auto* close = bar->findChild<QToolButton*>("captionClose");
        auto* border = window.findChild<QWidget*>("windowResizeBorder");
        QVERIFY(maximize && minimize && close && border);
        QCOMPARE(border->geometry(), window.rect());
        QVERIFY(!border->mask().contains(window.rect().center()));
        for (const QPoint& corner : {window.rect().topLeft(), window.rect().topRight(), window.rect().bottomLeft(), window.rect().bottomRight()})
            QCOMPARE(window.childAt(corner), border);
        const auto drag = [bar] {
            const QPoint point = bar->rect().center(), target = point + QPoint(40, 20);
            QTest::mousePress(bar, Qt::LeftButton, Qt::NoModifier, point);
            QMouseEvent move(QEvent::MouseMove, target, bar->mapToGlobal(target), Qt::NoButton, Qt::LeftButton, Qt::NoModifier);
            QApplication::sendEvent(bar, &move);
            QTest::mouseRelease(bar, Qt::LeftButton, Qt::NoModifier, target);
        };
        if (QGuiApplication::platformName() == "offscreen") {
            const auto before = window.pos();
            drag(); QCOMPARE(window.pos(), before + QPoint(40, 20));
        }
        QTest::mouseClick(maximize, Qt::LeftButton);
        QTRY_VERIFY(window.isMaximized() && !border->isVisible());
        QCOMPARE(maximize->accessibleName(), QCoreApplication::translate("ChatGui", "Restore"));
        QTest::mouseDClick(bar, Qt::LeftButton);
        QTRY_VERIFY(!window.isMaximized() && border->isVisible());
        QTest::mouseDClick(bar, Qt::LeftButton); QTRY_VERIFY(window.isMaximized());
        if (QGuiApplication::platformName() == "offscreen") drag();
        else QTest::mouseClick(maximize, Qt::LeftButton);
        QTRY_VERIFY(!window.isMaximized());
        QTest::mouseClick(minimize, Qt::LeftButton); QTRY_VERIFY(window.isMinimized());
        window.showNormal(); QCoreApplication::processEvents();
        QTest::mouseClick(close, Qt::LeftButton); QVERIFY(window.isHidden());
        window.show(); QTRY_VERIFY(bar->isVisible() && border->isVisible());
    }

    void themeSaveCancelAndLiveWidgets() {
        SettingsCore core; QVERIFY(core.start());
        const auto previous = QApplication::palette();
        const auto previousStyle = qApp->styleSheet();
        auto restore = qScopeGuard([&] { QApplication::setPalette(previous); qApp->setStyleSheet(previousStyle); });
        applyGuiTheme("dark");
        MainWindow preview(nullptr, nullptr, core.path());
        auto* channels = preview.findChild<ChannelList*>(); QVERIFY(channels);
        auto* messages = preview.findChild<MessageList*>(); QVERIFY(messages);
        auto* channelView = channels->findChild<QListView*>(); QVERIFY(channelView);
        auto* channelModel = qobject_cast<QStandardItemModel*>(channelView->model()); QVERIFY(channelModel);
        for (int i = 0; i < 2; ++i) {
            auto* item = new QStandardItem;
            item->setData(i == 0 ? "Selected channel" : "General", ChannelNameRole);
            item->setData("Alice: Latest message preview", ChannelLastMessageRole);
            item->setData(QString::number(i + 1), ChannelChannelIdRole);
            item->setData(i + 1, ChannelPeersOnlineRole); channelModel->appendRow(item);
        }
        channelView->setCurrentIndex(channelModel->index(0, 0));
        auto* view = messages->findChild<ChatView*>(); QVERIFY(view);
        auto* model = qobject_cast<QStandardItemModel*>(view->model()); QVERIFY(model);
        for (int i = 0; i < 4; ++i) {
            auto* item = new QStandardItem;
            item->setData(i % 2 ? "Me" : "Alice", MsgAuthorRole);
            item->setData(i == 2 ? "Code example:\n```cpp\nint main() { return 0; }\n```" :
                i == 3 ? "A link: https://example.com and **bold text**" : "Чёрный текст на белом фоне. Hello!", MsgTextRole);
            item->setData("12:34", MsgTimeRole); item->setData(i % 2, MsgIsOutgoingRole);
            item->setData(i + 1, MsgIdRole);
            if (i == 1) {
                item->setData(true, MsgHasQuoteRole); item->setData("Alice", MsgQuoteAuthorRole);
                item->setData("Quoted message", MsgQuoteTextRole);
            }
            model->appendRow(item);
        }
        preview.resize(1100, 650); preview.show();
        auto* gear = channels->findChild<QPushButton*>("settingsButton"); QVERIFY(gear);
        QCoreApplication::processEvents();
        const QImage darkIcon = gear->icon().pixmap(24, 24).toImage();
        auto* legend = preview.findChild<QScrollArea*>("memberNatLegend"); QVERIFY(legend);
        QPointer<QWidget> legendContent = legend->widget(); QVERIFY(legendContent);
        {
            SettingsDialog cancelled(core.path(), &core.db, nullptr, nullptr);
            auto* card = cancelled.findChild<QToolButton*>("theme-light"); QVERIFY(card);
            card->click(); cancelled.reject();
        }
        NodeConfig config(core.path()); QVERIFY(config.load()); QCOMPARE(config.theme(), QString("dark"));
        QCOMPARE(QApplication::palette().window().color(), guiThemePalette("dark").window().color());
        {
            SettingsDialog settings(core.path(), &core.db, nullptr, nullptr);
            struct StyleEvents : QObject {
                int changes = 0;
                bool eventFilter(QObject*, QEvent* event) override {
                    if (event->type() == QEvent::StyleChange) ++changes;
                    return false;
                }
            } events;
            preview.installEventFilter(&events);
            QVERIFY(QMetaObject::invokeMethod(&settings, "onSave", Qt::DirectConnection));
            QCOMPARE(settings.result(), int(QDialog::Accepted));
            QCOMPARE(events.changes, 0);
        }
        auto* composer = messages->findChild<QTextEdit*>(); QVERIFY(composer);
        composer->setPlainText("Message input / Поле ввода");
        MessageNotification notification;
        const QString screenshots = qEnvironmentVariable("UTUN_THEME_SCREENSHOTS");
        if (!screenshots.isEmpty()) QVERIFY(QDir().mkpath(screenshots));
        for (const QString& theme : {QString("light"), QString("graphite"), QString("dark")}) {
            SettingsDialog settings(core.path(), &core.db, nullptr, nullptr);
            auto* card = settings.findChild<QToolButton*>("theme-" + theme); QVERIFY(card);
            card->click(); QVERIFY(card->isChecked());
            auto* devices = settings.findChild<QComboBox*>("deviceActions"); QVERIFY(devices);
            QCOMPARE(devices->currentIndex(), theme == "light" ? 0 : 1);
            devices->setCurrentIndex(theme == "dark" ? 0 : 1);
            QVERIFY(QMetaObject::invokeMethod(&settings, "onSave", Qt::DirectConnection));
            QCOMPARE(settings.result(), int(QDialog::Accepted));
            QVERIFY(config.load()); QCOMPARE(config.theme(), theme);
            uasync_poll(core.ua, 0); QCoreApplication::processEvents();
            QVERIFY(legendContent && legendContent.data() == legend->widget());
            QCOMPARE(core.db.getUiStateInt("device_call_buttons", -1), devices->currentIndex());
            QCOMPARE(view->palette().text().color(), guiThemePalette(theme).text().color());
            auto* editor = messages->findChild<QTextEdit*>(); QVERIFY(editor);
            QCOMPARE(editor->palette().base().color(), guiThemePalette(theme).button().color());
            QCOMPARE(editor->palette().text().color(), guiThemePalette(theme).text().color());
            if (theme == "light") QVERIFY(darkIcon != gear->icon().pixmap(24, 24).toImage());
            // Проверяем фактические цвета и границы, включая верх окна после смены темы.
            const auto image = preview.grab().toImage();
            const auto palette = guiThemePalette(theme);
            const auto headerColor = palette.window().color();
            auto* columns = preview.findChild<QSplitter*>("mainColumns"); QVERIFY(columns);
            for (int i = 0; i < columns->count(); ++i) {
                const auto point = columns->widget(i)->mapTo(&preview, QPoint(5, 5));
                QCOMPARE(image.pixelColor(point * image.devicePixelRatio()), headerColor);
            }
            auto* title = channels->findChild<QLabel*>("channelTitle"); QVERIFY(title);
            QCOMPARE(title->text(), QStringLiteral("VibeChat"));
            auto* filter = channels->findChild<QLineEdit*>("channelFilter"); QVERIFY(filter);
            QVERIFY(filter->geometry().top() > title->geometry().bottom());
            auto* header = messages->findChild<QWidget*>("messageHeader"); QVERIFY(header);
            const auto edge = header->mapTo(&preview, QPoint(5, header->height() - 1));
            QCOMPARE(image.pixelColor(edge * image.devicePixelRatio()), palette.mid().color());
            if (auto* bar = preview.findChild<QWidget*>("windowCaption")) {
                const auto pixel = [&](int x, int y) { return image.pixelColor(bar->mapTo(&preview, QPoint(x, y)) * image.devicePixelRatio()); };
                QCOMPARE(pixel(bar->width() - 6, 6), headerColor);
                QCOMPARE(pixel(bar->width() / 2, bar->height() - 1), palette.mid().color());
                const auto tint = pixel(5, 6);
                QVERIFY(tint != headerColor && tint != palette.midlight().color());
            }
            if (!screenshots.isEmpty()) {
                QVERIFY(preview.grab().save(screenshots + "/chat-" + theme + ".png"));
                notification.showMessage("1", "Alice", "General", QRect());
                QCoreApplication::processEvents();
                QVERIFY(notification.grab().save(screenshots + "/notification-" + theme + ".png"));
                notification.dismiss("theme-test");
                for (const QString& language : {QString("en"), QString("ru")}) {
                    QTranslator translator; QVERIFY(translator.load(":/translations/chatgui_" + language + ".qm"));
                    QVERIFY(qApp->installTranslator(&translator));
                    auto remove = qScopeGuard([&] { qApp->removeTranslator(&translator); });
                    SettingsDialog pages(core.path(), &core.db, nullptr, nullptr); pages.show();
                    auto* categories = pages.findChild<QListWidget*>("settingsNavigation"); QVERIFY(categories);
                    const QString prefix = screenshots + "/settings-" + theme + (language == "en" ? "" : "-ru") + "-";
                    for (int row = 0; row < categories->count(); ++row) {
                        const auto* item = categories->item(row);
                        if (!(item->flags() & Qt::ItemIsSelectable)) continue;
                        const QString key = item->data(Qt::UserRole + 1).toString();
                        categories->setCurrentRow(row); QCoreApplication::processEvents();
                        QVERIFY(pages.grab().save(prefix + key + ".png"));
                        auto* page = pages.findChild<QWidget*>("settings-" + key); QVERIFY(page);
                        for (auto* button : page->findChildren<QToolButton*>())
                            if (button->property("settingsRole").toString() == "details") button->setChecked(true);
                        QCoreApplication::processEvents();
                        QVERIFY(pages.grab().save(prefix + key + "-expanded.png"));
                        for (auto* button : page->findChildren<QToolButton*>())
                            if (button->property("settingsRole").toString() == "details") button->setChecked(false);
                        pages.resize(760, 460); QCoreApplication::processEvents();
                        QVERIFY(pages.grab().save(prefix + key + "-small.png"));
                        if (key == "network") {
                            const auto* network = pages.findChild<NetworkSettingsPage*>(); QVERIFY(network);
                            for (auto* edit : network->findChildren<QLineEdit*>())
                                QVERIFY2(edit->height() >= edit->fontMetrics().height() + 2,
                                    qPrintable(QString("Network field clipped: height=%1 text=%2")
                                        .arg(edit->height()).arg(edit->fontMetrics().height())));
                        }
                        pages.resize(960, 680); QCoreApplication::processEvents();
                    }
                }
            }
        }
    }

    void initTestCase() {
#ifdef Q_OS_LINUX
        QVERIFY(m_desktopConfig.isValid());
        qputenv("XDG_CONFIG_HOME", m_desktopConfig.path().toUtf8());
        qputenv("XDG_CONFIG_DIRS", m_desktopConfig.filePath("system-config").toUtf8());
#endif
        debug_config_init(); debug_set_level(DEBUG_LEVEL_WARN); gui_bridge_init();
        debug_set_category_level(DEBUG_CATEGORY_CONFIG, DEBUG_LEVEL_DEBUG);
        debug_set_category_level(DEBUG_CATEGORY_GENERAL, DEBUG_LEVEL_DEBUG);
        auto* warnings = new QTimer(this);
        connect(warnings, &QTimer::timeout, [] {
            if (auto* box = qobject_cast<QMessageBox*>(QApplication::activeModalWidget())) box->accept();
        });
        warnings->start(10);
    }
#ifdef Q_OS_LINUX
    void linuxAutostartSettings() {
        SettingsCore core; QVERIFY(core.start());
        const QString path = m_desktopConfig.filePath("autostart/org.utun.vibechat.desktop");
        QVERIFY(!desktopAutostartEnabled());
        {
            SettingsDialog cancelled(core.path(), &core.db, nullptr, nullptr);
            auto* check = cancelled.findChild<QCheckBox*>("linuxStartAtLogin"); QVERIFY(check);
            QVERIFY(!check->isChecked()); check->setChecked(true); cancelled.reject();
        }
        QVERIFY(!QFile::exists(path));
        {
            SettingsDialog settings(core.path(), &core.db, nullptr, nullptr);
            auto* check = settings.findChild<QCheckBox*>("linuxStartAtLogin"); QVERIFY(check);
            check->setChecked(true);
            QVERIFY(QMetaObject::invokeMethod(&settings, "onSave", Qt::DirectConnection));
            QCOMPARE(settings.result(), int(QDialog::Accepted));
        }
        QVERIFY(desktopAutostartEnabled());
        {
            SettingsDialog settings(core.path(), &core.db, nullptr, nullptr);
            auto* check = settings.findChild<QCheckBox*>("linuxStartAtLogin"); QVERIFY(check);
            QVERIFY(check->isChecked()); check->setChecked(false);
            QVERIFY(QMetaObject::invokeMethod(&settings, "onSave", Qt::DirectConnection));
            QCOMPARE(settings.result(), int(QDialog::Accepted));
        }
        QVERIFY(!desktopAutostartEnabled()); QVERIFY(!QFile::exists(path));
        QVERIFY(setDesktopAutostartEnabled(true, QCoreApplication::applicationFilePath()));
        {
            QFile entry(path); QVERIFY(entry.open(QIODevice::ReadOnly));
            QByteArray content = entry.readAll(); entry.close(); content.replace("Hidden=false", "Hidden=true");
            QVERIFY(entry.open(QIODevice::WriteOnly | QIODevice::Truncate));
            QCOMPARE(entry.write(content), qint64(content.size()));
        }
        {
            SettingsDialog settings(core.path(), &core.db, nullptr, nullptr);
            auto* check = settings.findChild<QCheckBox*>("linuxStartAtLogin"); QVERIFY(check);
            QVERIFY(!check->isChecked());
            QVERIFY(QMetaObject::invokeMethod(&settings, "onSave", Qt::DirectConnection));
            QCOMPARE(settings.result(), int(QDialog::Accepted));
        }
        // Неизменённая опция не перезаписывает отключение, сделанное через рабочий стол.
        QVERIFY(!desktopAutostartEnabled()); QVERIFY(QFile::remove(path));
        QVERIFY(QDir().rmdir(m_desktopConfig.filePath("autostart")));
        QFile obstacle(m_desktopConfig.filePath("autostart")); QVERIFY(obstacle.open(QIODevice::WriteOnly)); obstacle.close();
        {
            SettingsDialog settings(core.path(), &core.db, nullptr, nullptr);
            settings.findChild<QCheckBox*>("linuxStartAtLogin")->setChecked(true);
            QVERIFY(QMetaObject::invokeMethod(&settings, "onSave", Qt::DirectConnection));
            QCOMPARE(settings.result(), int(QDialog::Rejected));
        }
        QVERIFY(!desktopAutostartEnabled()); QVERIFY(obstacle.remove());
    }
#endif
    void init() {
        // Каждая фикстура открывает новый профиль. Глобальный VAD не должен наследовать ручку из предыдущего.
        audio_compressor_set_vad_max_gain(10);
#ifdef UTUN_TEST_SETTINGS_ALLOC_FAILURES
        watching = false; outstanding.clear(); failAllocation = 0;
#endif
    }
    void cleanup() {
#ifdef UTUN_TEST_SETTINGS_ALLOC_FAILURES
        watching = false; failAllocation = 0; outstanding.clear();
#endif
    }
    void lifecycle_data() {
        QTest::addColumn<int>("kind"); QTest::addColumn<int>("outcome");
        for (int kind : {Storage, Audio, Dialog})
            for (int outcome = 0; outcome < 3; ++outcome)
                QTest::newRow(qPrintable(QString("%1-%2").arg(kind).arg(outcome))) << kind << outcome;
    }
    void lifecycle() {
        QFETCH(int, kind); QFETCH(int, outcome);
        SettingsCore core; QVERIFY(core.start());
        auto page = createPage(core, kind);
        if (!outcome) gui_bridge_set_inst(nullptr); // Отказ при недоступном ядре.
        const auto baseline = u_get_allocated_count();
#ifdef UTUN_TEST_SETTINGS_ALLOC_FAILURES
        watching = true;
#endif
        apply(page.get(), kind);
        page.reset(); // Снимок запросов не должен зависеть от формы.
        if (outcome == 2) { uasync_poll(core.ua, 0); checkSaved(core, kind); }
        else {
            gui_bridge_set_inst(nullptr);
            QCOMPARE(core.db.getUiStateInt("storage_autoload", -1), -1);
            QCOMPARE(core.db.getUiStateInt("opus_codec_preset", -1), -1);
            QCOMPARE(u_get_allocated_count(), baseline);
        }
#ifdef UTUN_TEST_SETTINGS_ALLOC_FAILURES
        QCOMPARE(outstanding.size(), size_t(0));
#endif
    }
    void windowGeometry_data() {
        QTest::addColumn<int>("outcome"); QTest::addColumn<bool>("payload"); QTest::addColumn<int>("position");
        QTest::newRow("unavailable") << int(Unavailable) << false << 0;
        QTest::newRow("cancelled") << int(Cancelled) << false << 0;
        QTest::newRow("executed") << int(Executed) << false << 0;
        QTest::newRow("window-destroyed-before-execution") << int(Destroyed) << false << 0;
#ifdef UTUN_TEST_SETTINGS_ALLOC_FAILURES
        for (bool payload : {false, true})
            for (int position : {1, 2, 3})
                for (int outcome : {int(Cancelled), int(Executed)})
                    QTest::newRow(qPrintable(QString("oom-%1-%2-%3").arg(payload ? "payload" : "queue").arg(position).arg(outcome)))
                        << outcome << payload << position;
#endif
    }
    void windowGeometry() {
        QFETCH(int, outcome); QFETCH(bool, payload); QFETCH(int, position);
        SettingsCore core; QVERIFY(core.start());
        // Ядро принадлежит fixture, nullptr db отключает создание фонового UtunNode в настоящем окне.
        auto window = std::make_unique<MainWindow>(nullptr, nullptr, QString());
        window->show(); QCoreApplication::processEvents();
        // Окно запрашивает статус «Моих устройств»; завершаем инициализацию до учёта команд сохранения/OOM.
        int startupTasks = 0;
        for (auto* task = core.ua->posted_tasks_head; task; task = task->next) ++startupTasks;
        DEBUG_DEBUG(DEBUG_CATEGORY_CONFIG, "Window geometry setup: processing startup tasks=%d", startupTasks);
        uasync_poll(core.ua, 0); QCoreApplication::processEvents();
        auto* splitter = window->findChild<QSplitter*>("mainColumns");
        QVERIFY(splitter); QCOMPARE(splitter->sizes().size(), 3);
        const QRect geometry = window->normalGeometry();
        QVERIFY(!geometry.isEmpty());
        const auto sizes = splitter->sizes();
        const QStringList keys{"window_geometry", "window_maximized", "window_splitter"};
        const QStringList values{
            QStringLiteral("%1,%2,%3,%4").arg(geometry.width()).arg(geometry.height()).arg(geometry.x()).arg(geometry.y()),
            window->isMaximized() ? QStringLiteral("1") : QStringLiteral("0"),
            QStringLiteral("%1,%2,%3").arg(sizes[0]).arg(sizes[1]).arg(sizes[2])};
        if (outcome == Unavailable) gui_bridge_set_inst(nullptr);
        QVERIFY(!core.ua->posted_tasks_head);
        const auto baseline = u_get_allocated_count();
#ifdef UTUN_TEST_SETTINGS_ALLOC_FAILURES
        watching = true; failMalloc = payload; failAllocation = position;
#endif
        QVERIFY(!window->close()); // closeEvent сохраняет настройки и скрывает окно в tray.
        QVERIFY(!window->isVisible());
        int queued = 0;
        for (auto* task = core.ua->posted_tasks_head; task; task = task->next) ++queued;
        QCOMPARE(queued, outcome == Unavailable ? 0 : position ? 2 : 3);
        window->resize(1100, 700); // В очереди должен остаться снимок исходной геометрии.
        if (outcome == Destroyed) window.reset();
        if (outcome == Executed || outcome == Destroyed) uasync_poll(core.ua, 0);
        else gui_bridge_set_inst(nullptr);
        QVERIFY(!core.ua->posted_tasks_head);
        for (int i = 0; i < keys.size(); ++i) {
            const bool saved = (outcome == Executed || outcome == Destroyed) && i + 1 != position;
            QCOMPARE(core.db.getUiState(keys[i]), saved ? values[i] : QString());
        }
        // poll может расширить пул таймеров uasync; владение командами проверяется отдельно по местам выделения.
        if (outcome == Unavailable || outcome == Cancelled) QCOMPARE(u_get_allocated_count(), baseline);
#ifdef UTUN_TEST_SETTINGS_ALLOC_FAILURES
        QCOMPARE(failAllocation, 0);
        for (const auto& item : outstanding)
            DEBUG_ERROR(DEBUG_CATEGORY_CONFIG, "Unfreed UI setting command ptr=%p source=%s", item.first, item.second);
        QCOMPARE(outstanding.size(), size_t(0));
#endif
        DEBUG_INFO(DEBUG_CATEGORY_CONFIG, "Window geometry verified: outcome=%d failed_setting=%d payload=%d queued=%d",
                   outcome, position, payload, queued);
    }
    void pairLimits_data() {
        QTest::addColumn<int>("target"); QTest::addColumn<QByteArray>("key"); QTest::addColumn<QByteArray>("value");
        QTest::addColumn<bool>("accepted");
        for (int target : {int(GUI_SETTING_UI_STATE), int(GUI_SETTING_CHAT)}) {
            const int capacity = target == GUI_SETTING_UI_STATE ? sizeof(save_ui_state_arg::data) : sizeof(chat_setting_arg::data);
            const QByteArray prefix = QByteArray::number(target) + '-';
            QTest::newRow((prefix + "null-key").constData()) << target << QByteArray() << QByteArray("v") << false;
            QTest::newRow((prefix + "empty-key").constData()) << target << QByteArray("") << QByteArray("v") << false;
            QTest::newRow((prefix + "null-value").constData()) << target << QByteArray("k") << QByteArray() << false;
            QTest::newRow((prefix + "empty-value").constData()) << target << QByteArray("k") << QByteArray("") << true;
            QTest::newRow((prefix + "exact-fit").constData()) << target << QByteArray("k") << QByteArray(capacity - 3, 'v') << true;
            QTest::newRow((prefix + "long-value").constData()) << target << QByteArray("k") << QByteArray(capacity - 2, 'v') << false;
            QTest::newRow((prefix + "long-key").constData()) << target << QByteArray(capacity, 'k') << QByteArray("") << false;
        }
    }
    void pairLimits() {
        QFETCH(int, target); QFETCH(QByteArray, key); QFETCH(QByteArray, value); QFETCH(bool, accepted);
        SettingsCore core; QVERIFY(core.start());
        const auto baseline = u_get_allocated_count();
        QCOMPARE(gui_bridge_post_setting(static_cast<gui_setting_target>(target), key.isNull() ? nullptr : key.constData(),
                                         value.isNull() ? nullptr : value.constData()), accepted ? 0 : -1);
        gui_bridge_set_inst(nullptr);
        QCOMPARE(u_get_allocated_count(), baseline);
    }
    void nameLimits_data() {
        QTest::addColumn<QByteArray>("name"); QTest::addColumn<bool>("accepted");
        QTest::newRow("null") << QByteArray() << false;
        QTest::newRow("empty") << QByteArray("") << true;
        QTest::newRow("exact-fit") << QByteArray(sizeof(update_my_name_arg::name) - 1, 'n') << true;
        QTest::newRow("too-long") << QByteArray(sizeof(update_my_name_arg::name), 'n') << false;
    }
    void nameLimits() {
        QFETCH(QByteArray, name); QFETCH(bool, accepted);
        SettingsCore core; QVERIFY(core.start());
        const auto baseline = u_get_allocated_count();
        QCOMPARE(gui_bridge_update_name(name.isNull() ? nullptr : name.constData()), accepted ? 0 : -1);
        gui_bridge_set_inst(nullptr);
        QCOMPARE(u_get_allocated_count(), baseline);
    }
    void copiesInputsBeforeReturning() {
        SettingsCore core; QVERIFY(core.start());
#ifdef UTUN_TEST_SETTINGS_ALLOC_FAILURES
        watching = true;
#endif
        QByteArray key("snapshot"), value("before"), name("After"), setting("storage_autoload"), enabled("1");
        QCOMPARE(gui_bridge_post_setting(GUI_SETTING_UI_STATE, key.constData(), value.constData()), 0);
        QCOMPARE(gui_bridge_post_setting(GUI_SETTING_CHAT, setting.constData(), enabled.constData()), 0);
        QCOMPARE(gui_bridge_update_name(name.constData()), 0);
        key.fill('x'); value.fill('x'); name.fill('x'); setting.fill('x'); enabled.fill('0');
        uasync_poll(core.ua, 0);
        QCOMPARE(core.db.getUiState("snapshot"), QString("before"));
        QCOMPARE(chat_setting_get_int(core.inst, "storage_autoload", -1), 1);
        QCOMPARE(QString::fromUtf8(core.inst->name), QString("After"));
#ifdef UTUN_TEST_SETTINGS_ALLOC_FAILURES
        QCOMPARE(outstanding.size(), size_t(0));
#endif
    }
#ifdef UTUN_TEST_SETTINGS_ALLOC_FAILURES
    void allocationFailure_data() {
        QTest::addColumn<int>("kind"); QTest::addColumn<bool>("payload"); QTest::addColumn<int>("position");
        QTest::addColumn<bool>("cancel");
        for (int kind : {Storage, Audio, Dialog}) {
            for (bool payload : {false, true}) {
                const int count = kind == Storage ? 4 : kind == Audio ? 26 : payload ? 43 : 61;
                QList<int> positions{1, 2, count};
                if (count / 2 > 2) positions.append(count / 2);
                for (int position : positions)
                    for (bool cancel : {false, true})
                        QTest::newRow(qPrintable(QString("%1-%2-%3-%4").arg(kind).arg(payload).arg(position).arg(cancel)))
                            << kind << payload << position << cancel;
            }
        }
    }
    void allocationFailure() {
        QFETCH(int, kind); QFETCH(bool, payload); QFETCH(int, position); QFETCH(bool, cancel);
        SettingsCore core; QVERIFY(core.start());
        auto page = createPage(core, kind);
        watching = true; failMalloc = payload; failAllocation = position;
        apply(page.get(), kind);
        QCOMPARE(failAllocation, 0);
        if (cancel) gui_bridge_set_inst(nullptr);
        else uasync_poll(core.ua, 0);
        QCOMPARE(outstanding.size(), size_t(0));
    }
    void nameAllocationFailure_data() {
        QTest::addColumn<bool>("payload");
        QTest::newRow("payload") << true; QTest::newRow("queue") << false;
    }
    void nameAllocationFailure() {
        QFETCH(bool, payload);
        SettingsCore core; QVERIFY(core.start());
        watching = true; failMalloc = payload; failAllocation = 1;
        QCOMPARE(gui_bridge_update_name("After"), -1);
        QCOMPARE(failAllocation, 0);
        QCOMPARE(outstanding.size(), size_t(0));
        QVERIFY(!core.ua->posted_tasks_head);
    }
#endif
};

QTEST_MAIN(SettingsSaveTest)
#include "test_settings_save.moc"
