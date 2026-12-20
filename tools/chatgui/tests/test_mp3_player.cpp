/* GUI и настоящий потоковый MP3. Null backend не требует аппаратного выхода или звукового сервера. */
#include "../src/mp3_player_window.h"
#include "../src/music_analyzer/music_window.h"
#include "../src/music_analyzer/music_chart.h"
#include <QComboBox>
#include <QPushButton>
#include <QTranslator>
#include "frameless_drag_fixture.h"
#include "../../cgathui_common/mp3/mp3_audio_curve.h"
#include "../../cgathui_common/mp3/mp3_listener.h"
#include "../src/mp3_group_player.h"
#include "../src/mp3_network_audio.h"
#include "../src/mp3_spectrum.h"
#include "../src/sound_manager.h"
#include "../transport/mp3_seek_index.h"
#include "chat/chat_mp3.h"
#include <QJsonDocument>
#include "debug_config.h"
#include "opus_codec.h"
#include "u_async.h"
#include "stream/stream_playback_audio.h"
#include <QtTest>
#include <QtEndian>
#include <QCryptographicHash>
#include <QDir>
#include <QDialog>
#include <QHelpEvent>
#include <QJsonArray>
#include <QJsonObject>
#include <QLabel>
#include <QListWidget>
#include <QProcess>
#include <QSlider>
#include <QScrollBar>
#include <QScopeGuard>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QToolButton>
#include <QToolTip>
#include <QUuid>
#include <QWheelEvent>
#include <QWindow>
#include <algorithm>
#include <cmath>
#include <numbers>
#include <vector>

#ifdef UTUN_TEST_MP3_NULL_AUDIO
extern "C" ma_result __real_ma_context_init(const ma_backend*, ma_uint32, const ma_context_config*, ma_context*);
extern "C" ma_result __wrap_ma_context_init(const ma_backend*, ma_uint32, const ma_context_config* config, ma_context* context) {
    const ma_backend backend = ma_backend_null;
    return __real_ma_context_init(&backend, 1, config, context);
}

namespace {
struct OutputStartupProbe {
    bool armed = false;
    bool silentPrefill = false;
    ma_device_data_proc forward = nullptr;
    std::atomic_bool hold{false};
    std::atomic_uint heldCallbacks{0};
    std::atomic_bool measure{false};
    std::atomic<float> peak{0};
} startupProbe;

void holdOutputCallback(ma_device* device, void* output, const void* input, ma_uint32 frames) {
    if (startupProbe.hold.load()) {
        std::fill_n(static_cast<float*>(output), size_t(frames) * 2, 0.f);
        ++startupProbe.heldCallbacks;
    } else {
        startupProbe.forward(device, output, input, frames);
        if (startupProbe.measure.load()) {
            const auto* pcm = static_cast<float*>(output);
            float peak = 0;
            for (unsigned i = 0; i < frames * 2; ++i) peak = std::max(peak, std::abs(pcm[i]));
            startupProbe.peak = peak;
        }
    }
}
}

extern "C" ma_result __real_ma_device_start(ma_device*);
extern "C" ma_result __wrap_ma_device_start(ma_device* device) {
    if (startupProbe.armed && device->type == ma_device_type_playback) {
        startupProbe.armed = false;
        // Имитируем предзаполнение внутри start. После этого backend стартует, но его callback пока не доходит до микшера.
        std::array<float, 4800> prefill;
        prefill.fill(1);
        startupProbe.forward = device->onData;
        startupProbe.forward(device, prefill.data(), nullptr, prefill.size() / 2);
        startupProbe.silentPrefill = std::all_of(prefill.cbegin(), prefill.cend(), [](float v) { return v == 0; });
        device->onData = holdOutputCallback;
    }
    return __real_ma_device_start(device);
}
#endif

namespace {
const QString GroupA(64, QLatin1Char('a')), GroupB(64, QLatin1Char('b'));
const QString Fixture = QString::fromUtf8(MP3_TEST_FIXTURE);
Mp3GroupPlayer *testHost = nullptr, *testListener = nullptr;
QList<QByteArray>* testClockStates = nullptr;
constexpr uint8_t TestHostKey = 0x11, TestListenerKey = 0x22;

QString makeTrack(const QString& base, const QString& name, const QString& source = Fixture) {
    const auto path = QDir(base).filePath(name);
    if (!QDir().mkpath(QFileInfo(path).path()) || !QFile::copy(source, path)) return {};
    // Тесты с одним исходным аудио получают разные MP3 за счёт ID3-тега, без изменения PCM.
    QByteArray tag(128, '\0');
    tag.replace(0, 3, "TAG");
    const auto title = name.toUtf8().left(30);
    tag.replace(3, title.size(), title);
    QFile file(path);
    if (!file.open(QIODevice::Append) || file.write(tag) != tag.size()) return {};
    return path;
}

Mp3Tracks populate(const Mp3PlaylistStore& store, const QStringList& paths) {
    const auto batch = store.import(paths, std::atomic_bool{false});
    QString error;
    if (batch->tracks.size() != paths.size() || !store.save(batch->tracks, error)) return {};
    batch->saved = true;
    return batch->tracks;
}

QStringList trackIds(const Mp3Tracks& tracks) {
    QStringList ids;
    for (const auto& track : tracks) ids.append(track.id);
    return ids;
}

void verifyVolumeMouse(QSlider* volume) {
    auto* widget = volume->window();
    auto* window = widget->windowHandle(); QVERIFY(window);
    QSignalSpy changes(volume, &QSlider::valueChanged);
    const auto left = volume->mapTo(widget, QPoint(1, 1));
    const auto middle = volume->mapTo(widget, QPoint(volume->width() / 2, volume->height() - 2));
    const auto right = volume->mapTo(widget, QPoint(volume->width() - 1, 1));
    QTest::mousePress(window, Qt::LeftButton, Qt::NoModifier, left);
    const int pressedValue = volume->value();
    const bool dragging = volume->isSliderDown();
    QTest::mouseMove(window, middle);
    const int middleValue = volume->value();
    QTest::mouseMove(window, right);
    const int rightValue = volume->value();
    QTest::mouseRelease(window, Qt::LeftButton, Qt::NoModifier, right);
    QCOMPARE(pressedValue, 0);
    QVERIFY(dragging);
    QVERIFY(middleValue >= 48 && middleValue <= 52);
    QCOMPARE(rightValue, 100);
    QVERIFY(!volume->isSliderDown());
    QCOMPARE(changes.size(), 3);
    QVERIFY(volume->height() >= 24);
}
}

// Заменяет только транспорт ядра: оба окна проходят обычный desktop-протокол с очередями GUI.
extern "C" int gui_bridge_mp3_send(int lane, const uint8_t* group, const uint8_t* peer, const uint8_t* payload, int size, uint64_t session) {
    const bool toListener = !peer || peer[0] == TestListenerKey;
    auto* target = toListener ? testListener : testHost;
    if (!group || !target) return -1;
    QByteArray event(CHAT_MP3_EVENT_SIZE, char(toListener ? TestHostKey : TestListenerKey));
    event[0] = char(lane);
    std::copy_n(reinterpret_cast<const char*>(group), 32, event.data() + 1);
    qToBigEndian<quint64>(get_time_us(), event.data() + 65);
    if (lane == CHAT_MP3_PRESENCE) {
        event.resize(CHAT_MP3_EVENT_SIZE + 8);
        qToBigEndian<quint64>(session, event.data() + CHAT_MP3_EVENT_SIZE);
    } else {
        event.append(reinterpret_cast<const char*>(payload), size);
        if (testClockStates && toListener && lane == CHAT_MP3_CONTROL && size && payload[0] == Mp3NetworkAudio::State)
            testClockStates->append(event.mid(CHAT_MP3_EVENT_SIZE));
    }
    return QMetaObject::invokeMethod(target, [target, event] {
        target->receive(reinterpret_cast<const uint8_t*>(event.constData()), event.size());
    }, Qt::QueuedConnection) ? 0 : -1;
}

class Mp3PlayerTest final : public QObject {
    Q_OBJECT
private slots:
    void initTestCase() {
        debug_config_init();
        debug_set_level(DEBUG_LEVEL_DEBUG);
        debug_set_category_level(DEBUG_CATEGORY_MEDIA, DEBUG_LEVEL_DEBUG);
        QVERIFY(SoundManager::instance()->init());
    }

    void cleanup() { SoundManager::instance()->stopMusic(); }
    void cleanupTestCase() { SoundManager::instance()->shutdown(); }

    void analyzerTracksPcmWithoutSpectrum() {
        auto tap = std::make_unique<Mp3SpectrumTap>();
        struct Stats { unsigned frames = 0; int64_t first = 0; uint64_t generation = 0; bool missing = false; } stats;
        tap->observe({&stats, [](void* p, const float*, unsigned n, int64_t t, uint64_t g, bool lost) noexcept {
            auto& current = *static_cast<Stats*>(p);
            current.frames += n; current.first = t; current.generation = g; current.missing = lost;
        }});
        std::array<float, 1920> data{};
        tap->beginBlock(100000, 1);
        tap->append(data.data(), 240);
        QCOMPARE(stats.first, 100000);
        auto generation = stats.generation;
        tap->setEnabled(true);
        tap->append(data.data(), 480);
        QCOMPARE(stats.first, 105000);
        QCOMPARE(stats.generation, generation);
        tap->setEnabled(false);
        tap->beginBlock(115000, 2);
        tap->append(data.data(), 960, true);
        QVERIFY(stats.generation != generation && stats.missing);
        tap->observe({});
        tap->append(data.data(), 480);
        QCOMPARE(stats.frames, 1680u);
    }

    void analyzerReference() {
        const auto path = qEnvironmentVariable("VIBECHAT_MUSIC_FIXTURE");
        if (path.isEmpty()) QSKIP("Set VIBECHAT_MUSIC_FIXTURE to test a local MP3 in the Qt analyzer");
        QTranslator translator;
        if (translator.load(QCoreApplication::applicationDirPath() + "/translations/chatgui_ru.qm"))
            qApp->installTranslator(&translator);
        QTemporaryDir directory; QVERIFY(directory.isValid());
        Mp3PlaylistStore store(directory.path(), GroupA);
        const auto tracks = populate(store, {path});
        QCOMPARE(tracks.size(), 1);
        auto& track = tracks.front();
        Mp3GroupPlayer player(nullptr, 0, 0);
        MusicWindow window(nullptr, &player);
        window.open(MusicWindow::Host);
        auto* chart = window.findChild<Music::Chart*>();
        QVERIFY(chart);
        QSignalSpy values(&window, &MusicWindow::driveChanged);
        QSignalSpy drums(&window, &MusicWindow::drumHit);
        QSignalSpy probabilities(&window, &MusicWindow::drumProbabilities);
        QSignalSpy neural(&window, &MusicWindow::arousalChanged);
        auto* sound = SoundManager::instance();
        const auto start = qEnvironmentVariableIntValue("VIBECHAT_MUSIC_START") * int64_t(track.rate);
        QVERIFY(sound->playMusic(path, track.frames, track.rate, 0.f, false, start));
        QTRY_VERIFY_WITH_TIMEOUT(values.size() >= 14, 5000);
        const auto duration = std::max(1, qEnvironmentVariableIntValue("VIBECHAT_MUSIC_SECONDS"));
        QTest::qWait(duration * 1000);
        QVERIFY(chart->ready());
        int hits[3]{};
        QVERIFY(probabilities.size() >= values.size() * Music::Steps);
        qint64 started[3]{};
        for (const auto& event : drums) {
            const int type = event[1].toInt();
            QVERIFY(type >= 0 && type < 3);
            QVERIFY(event[2].toFloat() >= 0 && event[2].toFloat() <= 1);
            QVERIFY(event[3].toFloat() >= 0 && event[3].toFloat() <= 1);
            if (event[4].toBool()) {
                QCOMPARE(event[0].toLongLong(), started[type]);
                ++hits[type];
            } else started[type] = event[0].toLongLong();
        }
        const auto& motion = chart->last().columns.back().motion;
        qInfo("analyzer live t=%.2f stems=%d bpm=%.2f phase=%d drive=%.2f arousal=%.2f kick=%d snare=%d hats=%d",
              chart->now(), chart->last().stems, chart->bpm(), int(motion.phase), motion.drive, motion.arousal, hits[0], hits[1], hits[2]);
        if (motion.arousal > 0) {
            QVERIFY(!neural.isEmpty());
            QCOMPARE(neural.back()[1].toFloat(), motion.arousal);
        }
        const auto image = qEnvironmentVariable("VIBECHAT_MUSIC_IMAGE");
        if (!image.isEmpty()) QVERIFY(window.grab().save(image));
        window.open(MusicWindow::Listener);
        QVERIFY(!chart->ready());
        window.open(MusicWindow::Microphone);
        auto* mic = window.findChild<QPushButton*>("musicListen");
        QVERIFY(mic && !mic->isChecked());
        window.close();
        SoundManager::MusicPosition position;
        QVERIFY(sound->musicPosition(position));
    }

    void listenerVadEnvelope() {
        Mp3VadDuck envelope;
        const auto middle = float(std::pow(10.0, -5.0 / 20));
        const auto floor = float(std::pow(10.0, -10.0 / 20));
        QCOMPARE(envelope.nextGain(), 1.f);
        envelope.target(10);
        float gain = 1.f;
        for (unsigned i = 0; i < 4800; ++i) {
            if (i == 2400) QCOMPARE(gain, middle);
            envelope.target(10); // Новый блок не перезапускает переход.
            gain = envelope.nextGain();
        }
        QCOMPARE(gain, floor);
        envelope.target(0);
        for (unsigned i = 0; i < 14400; ++i) {
            if (i == 7200) QCOMPARE(gain, middle);
            gain = envelope.nextGain();
        }
        QCOMPARE(gain, 1.f);
    }

    void spectrumResolvesAllNotesWithoutStereoCancellation() {
        Mp3Spectrum analyzer;
        Mp3SpectrumTap::Window window;
        Mp3Spectrum::Levels levels{};
        for (int zone = 0; zone < Mp3Spectrum::HighZone; ++zone) {
            for (int note = 0; note < Mp3Spectrum::BarsPerZone; ++note) {
                const double step = 2 * std::numbers::pi * Mp3Spectrum::noteFrequency(Mp3Spectrum::FirstNote[zone] + note) /
                                    Mp3SpectrumTap::Rate;
                for (unsigned i = 0; i < Mp3SpectrumTap::WindowFrames; ++i) {
                    const float v = float(0.25 * std::sin(i * step));
                    window.pcm[2 * i] = v; window.pcm[2 * i + 1] = -v;
                }
                ++window.epoch;
                analyzer.analyze(window, levels);
                const auto group = levels.begin() + zone * Mp3Spectrum::BarsPerZone;
                QCOMPARE(int(std::max_element(group, group + Mp3Spectrum::BarsPerZone) - group), note);
                QVERIFY(group[note] > 0.75f && group[note] < 0.98f);
            }
        }
        window.pcm.fill(0); ++window.epoch;
        analyzer.analyze(window, levels);
        QVERIFY(std::all_of(levels.begin(), levels.end(), [](float v) { return v == 0; }));
    }

    void spectrumOnlyCompensatesImmediateNeighbors() {
        constexpr unsigned Rate = Mp3SpectrumTap::Rate, Radius = Mp3SpectrumTap::Radius, Step = Rate * 16 / 1000;
        constexpr unsigned On = 100 * Step, Off = On + 125 * Step, End = Off + 28 * Step;
        constexpr int Bars = Mp3Spectrum::BarsPerZone, ToneBars = Mp3Spectrum::HighZone * Bars;
        Mp3Spectrum analyzer;
        auto window = std::make_unique<Mp3SpectrumTap::Window>();
        Mp3Spectrum::Levels raw{}, shown{};
        std::vector<float> pcm(2 * (End + Radius + 1));
        for (int zone = 0; zone < Mp3Spectrum::HighZone; ++zone) {
            for (int note = 0; note < Bars; ++note) {
                const double hz = Mp3Spectrum::noteFrequency(Mp3Spectrum::FirstNote[zone] + note);
                const double step = 2 * std::numbers::pi * hz / Rate;
                for (unsigned i = On; i < Off; ++i) {
                    const float v = float(0.25 * std::sin((i - On) * step));
                    pcm[2 * i] = v; pcm[2 * i + 1] = -v;
                }
                ++window->epoch;
                const int target = zone * Bars + note;
                unsigned first = End, lastBright = 0;
                bool sawCompensation = false;
                for (unsigned frame = On - 32 * Step; frame <= End; frame += Step) {
                    window->frame = frame;
                    std::copy_n(pcm.data() + 2 * (frame - Radius), window->pcm.size(), window->pcm.data());
                    analyzer.analyze(*window, raw);
                    analyzer.display(*window, shown);
                    for (int i = ToneBars; i < int(raw.size()); ++i) QCOMPARE(shown[i], raw[i]);
                    if (shown[target] >= .28f) { first = std::min(first, frame); lastBright = frame; }
                    if (frame >= On + 36 * Step && frame <= Off - 36 * Step) {
                        const auto begin = shown.begin() + zone * Bars;
                        QCOMPARE(int(std::max_element(begin, begin + Bars) - begin), note);
                        for (int i = 0; i < Bars; ++i) {
                            const float original = raw[zone * Bars + i];
                            if (std::abs(i - note) == 1) {
                                QVERIFY(begin[i] <= original + .001f);
                                sawCompensation |= original - begin[i] > .1f;
                            } else QVERIFY(std::abs(begin[i] - original) < .001f);
                        }
                    }
                }
                QVERIFY(sawCompensation);
                QVERIFY(first <= On + 2 * Step);
                QVERIFY(lastBright >= Off && lastBright < End);
                QCOMPARE(shown[target], 0.f);
            }
        }
    }

    void spectrumDisplayPreservesMajorAndMinorTriads() {
        constexpr unsigned Rate = Mp3SpectrumTap::Rate, Radius = Mp3SpectrumTap::Radius, Step = Rate * 16 / 1000;
        constexpr int Bars = Mp3Spectrum::BarsPerZone, Frames = 30;
        Mp3Spectrum analyzer;
        auto window = std::make_unique<Mp3SpectrumTap::Window>();
        Mp3Spectrum::Levels shown{};
        std::vector<float> pcm(2 * (Mp3SpectrumTap::WindowFrames + Frames * Step));
        for (int zone = 0; zone < Mp3Spectrum::HighZone; ++zone) {
            for (int root : {0, 2, 4}) {
                for (int third : {3, 4}) {
                    const int tonic = Mp3Spectrum::FirstNote[zone] + root;
                    const auto step = [&](int offset) { return 2 * std::numbers::pi * Mp3Spectrum::noteFrequency(tonic + offset) / Rate; };
                    const double w0 = step(0), w1 = step(third), w2 = step(7);
                    for (size_t i = 0; i < pcm.size() / 2; ++i) {
                        const float v = float(0.23 * std::sin(i * w0) + 0.17 * std::sin(i * w1 + 1) + 0.20 * std::sin(i * w2 + 2));
                        pcm[2 * i] = pcm[2 * i + 1] = v;
                    }
                    ++window->epoch;
                    const auto context = QString("zone=%1 root=%2 third=%3").arg(zone).arg(root).arg(third).toLatin1();
                    for (unsigned i = 0; i < Frames; ++i) {
                        window->frame = Radius + i * Step;
                        std::copy_n(pcm.data() + 2 * i * Step, window->pcm.size(), window->pcm.data());
                        analyzer.display(*window, shown);
                        for (int bar = 0; bar < Bars; ++bar) {
                            const float level = shown[zone * Bars + bar];
                            if (bar == root || bar == root + third || bar == root + 7)
                                QVERIFY2(level > (zone == 0 && i < 2 ? 0.f : 0.65f), context.constData());
                        }
                    }
                }
            }
        }
    }

    void spectrumPreservesDetunedQuietThird() {
        constexpr unsigned Rate = Mp3SpectrumTap::Rate, Radius = Mp3SpectrumTap::Radius, Step = Rate * 16 / 1000;
        constexpr unsigned On = 32 * Step, Change = On + 50 * Step, Off = Change + 40 * Step;
        constexpr int Bars = Mp3Spectrum::BarsPerZone;
        constexpr float Bright = .28f;
        Mp3Spectrum analyzer;
        auto window = std::make_unique<Mp3SpectrumTap::Window>();
        Mp3Spectrum::Levels shown{};
        std::vector<float> pcm(2 * (Off + Radius));
        for (int zone = 0; zone < Mp3Spectrum::HighZone; ++zone) {
            std::fill(pcm.begin(), pcm.end(), 0.f);
            const auto pitch = [&](int note, int cents) {
                return 2 * std::numbers::pi * Mp3Spectrum::noteFrequency(Mp3Spectrum::FirstNote[zone] + note) *
                       std::exp2(cents / 1200.) / Rate;
            };
            const double root = pitch(0, 11), major = pitch(4, -10), minor = pitch(3, -8), fifth = pitch(7, 14);
            for (unsigned i = On; i < Off; ++i) {
                const double t = i - On;
                const float common = float(.23 * std::sin(t * root) + .17 * std::sin(t * fifth + 2));
                const float third = float(.026 * std::sin(t * (i < Change ? major : minor) + 1));
                pcm[2 * i] = common + third; pcm[2 * i + 1] = -common + third;
            }
            ++window->epoch;
            for (unsigned frame = On - Step; frame <= Off - Step; frame += Step) {
                window->frame = frame;
                std::copy_n(pcm.data() + 2 * (frame - Radius), window->pcm.size(), window->pcm.data());
                analyzer.display(*window, shown);
                const auto group = shown.begin() + zone * Bars;
                if ((frame >= On + 25 * Step && frame <= Change - 25 * Step) ||
                    (frame >= Change + 25 * Step && frame <= Off - 8 * Step)) {
                    for (int bar : {0, 7, frame < Change ? 4 : 3})
                        QVERIFY2(group[bar] >= Bright, qPrintable(QString("zone=%1 frame=%2 bar=%3").arg(zone).arg(frame).arg(bar)));
                }
            }
        }
    }

    void spectrumDoesNotSuppressComparableNeighbors() {
        constexpr unsigned Rate = Mp3SpectrumTap::Rate, Radius = Mp3SpectrumTap::Radius, Step = Rate * 16 / 1000;
        Mp3Spectrum spectrum;
        auto window = std::make_unique<Mp3SpectrumTap::Window>();
        Mp3Spectrum::Levels shown{}, raw{};
        for (int zone = 0; zone < Mp3Spectrum::HighZone; ++zone) {
            const auto pitch = [&](int note) {
                return 2 * std::numbers::pi * Mp3Spectrum::noteFrequency(Mp3Spectrum::FirstNote[zone] + note) / Rate;
            };
            const double left = pitch(3), right = pitch(4);
            ++window->epoch;
            for (unsigned offset = 0; offset <= 28 * Step; offset += Step) {
                window->frame = Radius + offset;
                for (unsigned i = 0; i < Mp3SpectrumTap::WindowFrames; ++i) {
                    window->pcm[2 * i] = float(.25 * std::sin((i + offset) * left));
                    window->pcm[2 * i + 1] = float(.25 * std::sin((i + offset) * right));
                }
                spectrum.display(*window, shown);
            }
            spectrum.analyze(*window, raw);
            for (int note : {3, 4}) {
                const int bar = zone * Mp3Spectrum::BarsPerZone + note;
                QVERIFY(raw[bar] > .65f);
                QVERIFY(std::abs(shown[bar] - raw[bar]) < .001f);
            }
        }
    }

    void spectrumDisplayDoesNotCarryTonalLevelsAcrossSeek() {
        Mp3Spectrum analyzer;
        auto window = std::make_unique<Mp3SpectrumTap::Window>();
        Mp3Spectrum::Levels levels{};
        constexpr unsigned Radius = Mp3SpectrumTap::Radius;
        const auto step = 2 * std::numbers::pi * Mp3Spectrum::noteFrequency(28) / Mp3SpectrumTap::Rate;
        window->epoch = 1;
        constexpr unsigned Hop = Mp3SpectrumTap::Rate * 16 / 1000;
        for (unsigned offset : {0u, Hop, 2 * Hop}) {
            window->frame = Radius + offset;
            for (unsigned i = 0; i < Mp3SpectrumTap::WindowFrames; ++i) {
                window->pcm[2 * i] = window->pcm[2 * i + 1] = float(0.25 * std::sin((i + offset) * step));
            }
            analyzer.display(*window, levels);
        }
        QVERIFY(levels[0] > 0.5f);
        ++window->epoch; window->frame = 0;
        window->pcm.fill(0.f);
        analyzer.display(*window, levels);
        QCOMPARE(levels[0], 0.f);
    }

    void spectrumBassLimitsGroupedChangesAtUnevenIntervals() {
        constexpr unsigned Rate = Mp3SpectrumTap::Rate, Radius = Mp3SpectrumTap::Radius, Step = Rate * 16 / 1000;
        constexpr unsigned On = 32 * Step, End = On + 92 * Step;
        Mp3Spectrum spectrum;
        auto window = std::make_unique<Mp3SpectrumTap::Window>();
        window->epoch = 1;
        std::vector<float> pcm(2 * (End + Radius));
        const auto add = [&](int note, unsigned first, unsigned last, double amplitude, int cents) {
            const double advance = 2 * std::numbers::pi * Mp3Spectrum::noteFrequency(Mp3Spectrum::FirstNote[0] + note) *
                                   std::exp2(cents / 1200.) / Rate;
            for (unsigned i = first; i < last; ++i) pcm[2 * i] = pcm[2 * i + 1] += float(amplitude * std::sin((i - first) * advance + 1));
        };
        // Перекрывающиеся расстроенные ноты дают синхронные вспышки в басовой зоне.
        add(0, On, On + 29 * Step, .27, 12);
        add(5, On + 15 * Step, On + 44 * Step, .17, -9);
        add(0, On + 31 * Step, On + 60 * Step, .25, 17);
        add(7, On + 43 * Step, On + 78 * Step, .09, 9);
        Mp3Spectrum::Levels shown{}, previous{};
        bool bright = false;
        for (unsigned frame = On - 4 * Step, stride = Step / 2; frame <= End; frame += stride) {
            window->frame = frame;
            std::copy_n(pcm.data() + 2 * (frame - Radius), window->pcm.size(), window->pcm.data());
            spectrum.display(*window, shown);
            for (int bar = 0; bar < Mp3Spectrum::BarsPerZone; ++bar) {
                const float change = 12 * (shown[bar] - previous[bar]);
                const float intervals = frame == On - 4 * Step ? 1.f : float(stride) / Step;
                QVERIFY2(change <= 3.5f * intervals + 1e-5f && change >= -4.5f * intervals - 1e-5f,
                         qPrintable(QString("frame=%1 stride=%2 bar=%3 change=%4").arg(frame).arg(stride).arg(bar).arg(change)));
                bright |= shown[bar] >= .65f;
            }
            previous = shown;
            stride = stride == Step / 2 ? 3 * Step / 2 : Step / 2;
        }
        QVERIFY(bright);
    }

    void spectrumDoesNotGateBandDuringShortDip() {
        constexpr unsigned Rate = Mp3SpectrumTap::Rate, Radius = Mp3SpectrumTap::Radius, Step = Rate * 16 / 1000;
        constexpr unsigned On = 32 * Step, Off = On + 35 * Step, Again = Off + 5 * Step, End = Again + 35 * Step;
        Mp3Spectrum spectrum;
        auto window = std::make_unique<Mp3SpectrumTap::Window>();
        std::vector<float> pcm(2 * (End + Radius));
        Mp3Spectrum::Levels shown{}, raw{};
        for (int zone = 0; zone < Mp3Spectrum::HighZone; ++zone) {
            const double advance = 2 * std::numbers::pi * Mp3Spectrum::noteFrequency(Mp3Spectrum::FirstNote[zone]) / Rate;
            for (unsigned i = On; i < End; ++i) {
                const float v = i < Off || i >= Again ? float(.22 * std::sin((i - On) * advance)) : 0.f;
                pcm[2 * i] = pcm[2 * i + 1] = v;
            }
            ++window->epoch;
            for (unsigned frame = On; frame < End; frame += Step) {
                window->frame = frame;
                std::copy_n(pcm.data() + 2 * (frame - Radius), window->pcm.size(), window->pcm.data());
                spectrum.display(*window, shown);
                if (frame >= Off + 3 * Step && frame < Again) {
                    spectrum.analyze(*window, raw);
                    const int bar = zone * Mp3Spectrum::BarsPerZone;
                    QVERIFY(raw[bar] >= .35f);
                    QVERIFY(shown[bar] >= .3f);
                }
            }
        }
    }

    void spectrumBassIdleFadeUsesElapsedTime() {
        Mp3Spectrum spectrum;
        Mp3Spectrum::Levels levels;
        levels.fill(1);
        spectrum.fadeDisplay(levels, 8);
        QCOMPARE(levels[0], 1.f - 2.25f / 12);
        QCOMPARE(levels[Mp3Spectrum::BarsPerZone], float(std::exp(-.8)));
        QCOMPARE(levels[2 * Mp3Spectrum::BarsPerZone], float(std::exp(-8. / 135)));
        spectrum.fadeDisplay(levels, 16);
        QCOMPARE(levels[0], 1.f - 6.75f / 12);
        for (int i = 0; i < 8; ++i) spectrum.fadeDisplay(levels, 16);
        QCOMPARE(levels[0], 0.f);
    }

    void spectrumBassPaintsPartialTopSegment() {
        auto tap = std::make_unique<Mp3SpectrumTap>();
        const double advance = 2 * std::numbers::pi * Mp3Spectrum::noteFrequency(Mp3Spectrum::FirstNote[0]) / Mp3SpectrumTap::Rate;
        Mp3SpectrumWidget widget(*tap, [advance](int64_t, Mp3SpectrumTap::Window& window) {
            window.epoch = 1; window.frame = Mp3SpectrumTap::Radius; // Один снимок, чтобы увидеть ровно первый шаг подъёма.
            for (unsigned i = 0; i < Mp3SpectrumTap::WindowFrames; ++i)
                window.pcm[2 * i] = window.pcm[2 * i + 1] = float(.25 * std::sin(i * advance));
            return Mp3SpectrumTap::Status::Ready;
        }, nullptr);
        widget.show();
        const auto color = [&widget](int segment) {
            const auto image = widget.grab().toImage();
            const auto scale = image.devicePixelRatio();
            return image.pixelColor(qRound(8 * scale), qRound((56 - 4 * (segment + 1)) * scale));
        };
        QTRY_COMPARE(color(2), QColor("#79d7ea"));
        QCOMPARE(color(3), QColor("#4d8293")); // Половина яркости между цветом фона и подсвеченным сегментом.
        QCOMPARE(color(4), QColor("#202c3b"));
    }

    void spectrumHighRangeIsLogarithmicAndAveragesBinPower() {
        constexpr int High = Mp3Spectrum::HighZone, Bars = Mp3Spectrum::BarsPerZone, Offset = High * Bars;
        const double ratio = std::exp(std::log(15000.0 / 3000.0) / Bars);
        Mp3Spectrum analyzer;
        Mp3SpectrumTap::Window window;
        Mp3Spectrum::Levels levels{};
        const auto tone = [&](double frequency) {
            const double step = 2 * std::numbers::pi * frequency / Mp3SpectrumTap::Rate;
            for (unsigned i = 0; i < Mp3SpectrumTap::WindowFrames; ++i) {
                const float v = float(0.25 * std::sin(i * step));
                window.pcm[2 * i] = v; window.pcm[2 * i + 1] = -v;
            }
            ++window.epoch;
            analyzer.analyze(window, levels);
        };
        double previous = 3000;
        for (int bar = 0; bar < Bars; ++bar) {
            const auto [low, high] = Mp3Spectrum::frequencyRange(High, bar);
            QCOMPARE(low, previous);
            QVERIFY(std::abs(high / low - ratio) < 1e-12);
            previous = high;
            tone(std::sqrt(low * high));
            const auto group = levels.begin() + Offset;
            QCOMPARE(int(std::max_element(group, levels.end()) - group), bar);
            QVERIFY(group[bar] > 0.5f);
        }
        QCOMPARE(previous, 15000.0);
        for (const double outside : {2000.0, 17000.0}) {
            tone(outside);
            QVERIFY(std::all_of(levels.begin() + Offset, levels.end(), [](float v) { return v == 0.0f; }));
        }

        // Один отсчёт в центре Hann даёт плоский спектр: ширина полосы не должна повышать уровень.
        window.pcm.fill(0);
        const auto center = Mp3SpectrumTap::Radius;
        window.pcm[2 * center] = window.pcm[2 * center + 1] = 1.0f;
        ++window.epoch;
        analyzer.analyze(window, levels);
        QVERIFY(levels[Offset] > 0.1f);
        for (int bar = 1; bar < Bars; ++bar) QVERIFY(std::abs(levels[Offset + bar] - levels[Offset]) < 1e-5f);
    }

    void spectrumHighRangeRespondsToShortBurst() {
        constexpr int High = Mp3Spectrum::HighZone, Bar = 4, Offset = High * Mp3Spectrum::BarsPerZone;
        constexpr unsigned Size = Mp3Spectrum::FftSize[High], Center = Mp3SpectrumTap::Radius;
        const auto [low, high] = Mp3Spectrum::frequencyRange(High, Bar);
        const double step = 2 * std::numbers::pi * std::sqrt(low * high) / Mp3SpectrumTap::Rate;
        Mp3Spectrum analyzer;
        Mp3SpectrumTap::Window window{};
        Mp3Spectrum::Levels levels{};
        for (unsigned i = Center - Size / 6; i < Center + Size / 6; ++i) {
            const float v = float(0.25 * std::sin(i * step));
            window.pcm[2 * i] = window.pcm[2 * i + 1] = v;
        }
        ++window.epoch;
        analyzer.analyze(window, levels);
        QCOMPARE(int(std::max_element(levels.begin() + Offset, levels.end()) - levels.begin() - Offset), Bar);
        QVERIFY(levels[Offset + Bar] > 0.5f);
        QVERIFY(*std::max_element(levels.begin(), levels.begin() + Offset) < 0.55f);
    }

    void spectrumUsesAudibleTimeAndWaitsForFuturePcm() {
        using Status = Mp3SpectrumTap::Status;
        Mp3SpectrumTap tap;
        Mp3SpectrumTap::Window out;
        constexpr unsigned Frames = 960, Mid = Mp3SpectrumTap::Radius;
        constexpr int64_t First = 1000000, End = First + 20000;
        std::array<float, 2 * Frames> samples;
        for (unsigned i = 0; i < Frames; ++i) samples[2 * i] = samples[2 * i + 1] = float(i + 1);
        const auto noData = [](float*, unsigned) { return false; };
        const auto ahead = [](float* dst, unsigned count) {
            for (unsigned i = 0; i < count; ++i) dst[2 * i] = dst[2 * i + 1] = float(Frames + i + 1);
            return true;
        };
        tap.beginBlock(First, 1); tap.append(samples.data(), Frames);
        QCOMPARE(tap.read(End, out, noData), Status::Idle);
        tap.setEnabled(true);
        tap.beginBlock(First, 1); tap.append(samples.data(), Frames);
        QCOMPARE(tap.read(First - 1, out, ahead), Status::Waiting); // Не показываем звук, который ещё в очереди устройства.
        QCOMPARE(tap.read(First + 10000, out, noData), Status::Waiting);
        QCOMPARE(tap.read(First + 10000, out, ahead), Status::Ready);
        QCOMPARE(out.frame, uint64_t(480));
        QCOMPARE(out.pcm[2 * (Mid - 481)], 0.0f); // До начала трека — тишина.
        QCOMPARE(out.pcm[2 * Mid], 481.0f);
        QCOMPARE(out.pcm[2 * (Mid + 480)], 961.0f); // Без скачка между уже выданными и готовыми кадрами.
        const auto epoch = out.epoch;
        tap.reset();
        tap.beginBlock(End, 1); tap.append(samples.data(), Frames);
        QCOMPARE(tap.read(End - 1, out, ahead), Status::Waiting);
        QCOMPARE(tap.read(End, out, ahead), Status::Ready);
        QVERIFY(out.epoch != epoch);
        QCOMPARE(out.frame, uint64_t(0));
        QCOMPARE(out.pcm[2 * (Mid - 1)], 0.0f);
        QCOMPARE(out.pcm[2 * Mid], 1.0f);
        QCOMPARE(tap.read(End + 120000, out, ahead), Status::Idle);
    }

    void spectrumUsesSameOverlapForEveryBand() {
        Mp3Spectrum analyzer;
        Mp3SpectrumTap::Window window;
        Mp3Spectrum::Levels start{}, middle{}, end{};
        constexpr auto Radius = Mp3SpectrumTap::Radius;
        for (int band = 0; band < Mp3Spectrum::Zones; ++band) {
            const auto hop = Mp3SpectrumTap::Hops[band];
            QCOMPARE(hop, Mp3Spectrum::FftSize[band] / 4);
            window.pcm.fill(0); window.frame = 0; ++window.epoch;
            const auto [low, high] = Mp3Spectrum::frequencyRange(band, 5);
            const auto tone = std::sqrt(low * high);
            const auto index = band * Mp3Spectrum::BarsPerZone + 5;
            // Сигнал только у дальнего края окна. Соседние центры дают разную мощность.
            const auto onset = int(Mp3Spectrum::FftSize[band] / 2 - hop / 2);
            for (int i = onset; i < int(Radius) - int(hop); ++i) {
                const float v = float(0.2 * std::sin(2 * std::numbers::pi * tone * i / Mp3SpectrumTap::Rate));
                window.pcm[2 * (Radius + i)] = window.pcm[2 * (Radius + i) + 1] = v;
            }
            analyzer.analyze(window, start);
            window.frame = hop / 2;
            std::move(window.pcm.begin() + hop, window.pcm.end(), window.pcm.begin());
            std::fill_n(window.pcm.end() - hop, hop, 0.0f);
            analyzer.analyze(window, middle);
            window.frame = hop;
            std::move(window.pcm.begin() + hop, window.pcm.end(), window.pcm.begin());
            std::fill_n(window.pcm.end() - hop, hop, 0.0f);
            analyzer.analyze(window, end);
            QVERIFY(end[index] > start[index] + 0.03f);
            QVERIFY(std::abs(middle[index] - (start[index] + end[index]) / 2) < 1e-5f);
        }
    }

    void spectrumPeeksTheSamePcmAsTheLocalMixer() {
        ma_resource_manager resources{};
        auto resourcesConfig = ma_resource_manager_config_init();
        resourcesConfig.decodedFormat = ma_format_f32; resourcesConfig.decodedSampleRate = Mp3SpectrumTap::Rate;
        QCOMPARE(ma_resource_manager_init(&resourcesConfig, &resources), MA_SUCCESS);
        const auto closeResources = qScopeGuard([&] { ma_resource_manager_uninit(&resources); });
        ma_engine engine{};
        auto config = ma_engine_config_init();
        config.noDevice = MA_TRUE; config.sampleRate = Mp3SpectrumTap::Rate; config.channels = 2; config.pResourceManager = &resources;
        QCOMPARE(ma_engine_init(&config, &engine), MA_SUCCESS);
        const auto closeEngine = qScopeGuard([&] { ma_engine_uninit(&engine); });
        for (const auto& file : {Fixture, QFileInfo(Fixture).dir().filePath("call_busy.mp3")}) {
            ma_sound sound{};
            const auto flags = MA_SOUND_FLAG_STREAM | MA_SOUND_FLAG_UNKNOWN_LENGTH | MA_SOUND_FLAG_NO_SPATIALIZATION | MA_SOUND_FLAG_NO_PITCH;
            QCOMPARE(ma_sound_init_from_file_w(&engine, file.toStdWString().c_str(), flags, nullptr, nullptr, &sound), MA_SUCCESS);
            const auto closeSound = qScopeGuard([&] { ma_sound_uninit(&sound); });
            ma_uint64 skipped = 0, before = 0, after = 0;
            // Снимок пересекает границу секундных страниц. Следующий снимок начинается с внутреннего cache узла.
            QCOMPARE(ma_data_source_read_pcm_frames(ma_sound_get_data_source(&sound), nullptr, Mp3SpectrumTap::Rate - 96, &skipped),
                     MA_SUCCESS);
            QCOMPARE(ma_sound_start(&sound), MA_SUCCESS);
            for (const unsigned count : {73u, 1200u}) {
                std::vector<float> peek(2 * count), mixed(2 * count);
                QCOMPARE(ma_sound_get_cursor_in_pcm_frames(&sound, &before), MA_SUCCESS);
                QCOMPARE(chatgui_mp3_peek_stereo(&sound, peek.data(), count), MA_SUCCESS);
                QCOMPARE(ma_sound_get_cursor_in_pcm_frames(&sound, &after), MA_SUCCESS);
                QCOMPARE(after, before);
                QCOMPARE(ma_engine_read_pcm_frames(&engine, mixed.data(), count, nullptr), MA_SUCCESS);
                for (unsigned i = 0; i < mixed.size(); ++i) QVERIFY(std::abs(mixed[i] - peek[i]) < 1e-6f);
            }
        }
    }

    void desktopSpectrumWorksWhenMutedAndReleasesOnPause() {
        QTemporaryDir directory; QVERIFY(directory.isValid());
        Mp3PlaylistStore store(directory.path(), GroupA);
        QCOMPARE(populate(store, {makeTrack(directory.path(), "sample.mp3")}).size(), 1);
        Mp3PlayerWindow player;
        player.showGroup(directory.path(), GroupA, "One");
        auto* spectrum = player.findChild<Mp3SpectrumWidget*>();
        auto* list = player.findChild<QListWidget*>("mp3Playlist");
        auto* volume = player.findChild<QSlider*>("mp3Volume");
        auto* button = player.findChild<QToolButton*>("mp3Play");
        auto* close = player.findChild<QToolButton*>("mp3Close");
        QVERIFY(spectrum && list && volume && button && close && close->isVisible());
        QVERIFY(player.windowFlags().testFlag(Qt::FramelessWindowHint));
        QCOMPARE(spectrum->size(), QSize(168, 72));
        QCOMPARE(spectrum->focusPolicy(), Qt::NoFocus);
        QVERIFY(spectrum->mapTo(&player, QPoint(0, 0)).x() > volume->mapTo(&player, QPoint(volume->width() - 1, 0)).x());
        QVERIFY(spectrum->geometry().top() > close->geometry().bottom());
        if (QGuiApplication::platformName() == QStringLiteral("offscreen")) {
            const QPoint gap(spectrum->geometry().left() + 10, close->geometry().center().y()), delta(40, 35);
            QVERIFY(!player.childAt(gap));
            const auto before = player.pos();
            dragFramelessFixture(player, spectrum->geometry().center(), delta); QCOMPARE(player.pos(), before);
            dragFramelessFixture(player, list->mapTo(&player, list->rect().center()), delta); QCOMPARE(player.pos(), before);
            dragFramelessFixture(player, gap, delta); QCOMPARE(player.pos(), before + delta);
        }
        const auto spectrumIdle = spectrum->grab().toImage();
        const auto scale = spectrumIdle.devicePixelRatio();
        const auto pixel = [&](int x) { return spectrumIdle.pixelColor(qRound(x * scale), qRound(20 * scale)); };
        QCOMPARE(pixel(8), pixel(61));
        QCOMPARE(pixel(61), pixel(114));
        QCOMPARE(pixel(56), pixel(109));
        QVERIFY(pixel(8) != pixel(56)); // Три группы, разделённые чистыми зазорами без фоновых столбиков.
        const auto animated = [&] { return spectrum->grab().toImage() != spectrumIdle; };
        volume->setValue(0);
        QTest::keyClick(list, Qt::Key_Return);
        QTRY_VERIFY(animated());
        QCOMPARE(player.focusWidget(), static_cast<QWidget*>(list));
        spectrum->resize(230, 120);
        QCOMPARE(spectrum->size(), QSize(168, 72));
        QTest::keyClick(list, Qt::Key_Space);
        QCOMPARE(button->accessibleName(), QString("Play"));
        QTRY_VERIFY(!animated());
        QTest::keyClick(list, Qt::Key_Space);
        QTRY_VERIFY(animated());
        close->click(); QVERIFY(!player.isVisible());
        QVERIFY(player.remoteState(0).value("playing").toBool()); // Закрытие окна не останавливает музыку.
        QVERIFY(!SoundManager::instance()->musicSpectrum().enabled());
    }

    void networkWindowShowsItsOwnSpectrumEvenWhenMuted() {
        using namespace Mp3NetworkAudio;
        QWidget hostWindow, listenerWindow;
        Mp3GroupPlayer host(&hostWindow, 10, 700), listener(&listenerWindow, 10, 700);
        testHost = &host; testListener = &listener;
        const auto reset = qScopeGuard([] { testHost = testListener = nullptr; });
        listener.watchGroup(GroupA);
        QSignalSpy sources(&listener, &Mp3GroupPlayer::sourcesChanged);
        host.host(GroupA);
        QTRY_VERIFY(!sources.isEmpty() && sources.last().first().toBool());
        listener.openClient(GroupA);
        auto* dialog = listenerWindow.findChild<QDialog*>();
        auto* spectrum = dialog ? dialog->findChild<Mp3SpectrumWidget*>() : nullptr;
        auto* volume = dialog ? dialog->findChild<QSlider*>("mp3NetworkVolume") : nullptr;
        QVERIFY(spectrum && volume && dialog->isVisible());
        QCOMPARE(spectrum->size(), QSize(168, 72));
        const auto idle = spectrum->grab().toImage();
        const auto animated = [&] { return spectrum->grab().toImage() != idle; };
        const auto paused = [&] {
            const auto labels = dialog->findChildren<QLabel*>();
            return std::any_of(labels.begin(), labels.end(), [](const QLabel* label) { return label->text() == "Paused"; });
        };
        volume->setValue(0);
        host.playback(GroupA, Fixture, "Listen", 0, Rate * 5, Rate, true);
        QTRY_VERIFY_WITH_TIMEOUT(animated(), 3000);
        QVERIFY(!SoundManager::instance()->musicSpectrum().enabled()); // Локальное окно в этот тест не открывалось.
        host.playback(GroupA, Fixture, "Listen", Rate / 2, Rate * 5, Rate, false);
        QTRY_VERIFY_WITH_TIMEOUT(paused() && !animated(), 3000);
        dialog->close();
    }

    void networkVolumeJumpsAndTracksMouse() {
        QWidget hostWindow, listenerWindow;
        Mp3GroupPlayer host(&hostWindow, 10, 700), listener(&listenerWindow, 10, 700);
        testHost = &host; testListener = &listener;
        const auto reset = qScopeGuard([] { testHost = testListener = nullptr; });
        listener.watchGroup(GroupA);
        QSignalSpy sources(&listener, &Mp3GroupPlayer::sourcesChanged);
        host.host(GroupA);
        QTRY_VERIFY(!sources.isEmpty() && sources.last().first().toBool());
        listener.openClient(GroupA);
        auto* dialog = listenerWindow.findChild<QDialog*>("mp3NetworkPlayer"); QVERIFY(dialog && dialog->isVisible());
        auto* volume = dialog->findChild<QSlider*>("mp3NetworkVolume"); QVERIFY(volume);
        verifyVolumeMouse(volume);
        dialog->close();
    }

    void hostAndListenerDuckSlidersSaveOnlyCommittedChanges() {
        const auto verify = [](QWidget& window, const QString& prefix, int startDb, int startHold, QSignalSpy& saved) {
            auto* depth = window.findChild<QSlider*>(prefix + QStringLiteral("Db"));
            auto* hold = window.findChild<QSlider*>(prefix + QStringLiteral("Hold"));
            auto* label = window.findChild<QLabel*>(prefix + QStringLiteral("DbValue"));
            QVERIFY(depth && hold && label);
            QCOMPARE(depth->minimum(), 0); QCOMPARE(depth->maximum(), 60); QCOMPARE(depth->value(), startDb);
            QCOMPARE(hold->minimum(), 0); QCOMPARE(hold->maximum(), 30); QCOMPARE(hold->value(), startHold);
            const auto click = [&](int x) { return depth->mapTo(&window, QPoint(x, depth->height() / 2)); };
            const auto left = click(1), right = click(depth->width() - 1);
            auto* handle = window.windowHandle(); QVERIFY(handle);
            QTest::mousePress(handle, Qt::LeftButton, Qt::NoModifier, left);
            QCOMPARE(depth->value(), 0); QCOMPARE(label->text(), QStringLiteral("Off")); QVERIFY(saved.isEmpty());
            QTest::mouseMove(handle, right);
            QCOMPARE(depth->value(), 60); QCOMPARE(label->text(), QStringLiteral("60 dB")); QVERIFY(saved.isEmpty());
            QTest::mouseRelease(handle, Qt::LeftButton, Qt::NoModifier, right);
            QCOMPARE(saved.size(), 1);
            QCOMPARE(saved.takeFirst(), (QList<QVariant>{60, startHold * 100}));
            hold->setFocus();
            QTest::keyClick(hold, Qt::Key_Right);
            QCOMPARE(hold->value(), startHold + 1);
            QCOMPARE(saved.size(), 1);
            QCOMPARE(saved.takeFirst(), (QList<QVariant>{60, (startHold + 1) * 100}));
        };
        QTemporaryDir directory; QVERIFY(directory.isValid());
        Mp3PlayerWindow player(nullptr, {23, 700}); player.showGroup(directory.path(), GroupA, "One");
        QSignalSpy hostSaved(&player, &Mp3PlayerWindow::hostDuckChanged);
        verify(player, "mp3HostVadDuck", 23, 7, hostSaved);

        QWidget hostWindow, listenerWindow;
        Mp3GroupPlayer host(&hostWindow, 10, 700), listener(&listenerWindow, 16, 1100);
        testHost = &host; testListener = &listener;
        const auto reset = qScopeGuard([] { testHost = testListener = nullptr; });
        listener.watchGroup(GroupA);
        QSignalSpy sources(&listener, &Mp3GroupPlayer::sourcesChanged);
        host.host(GroupA);
        QTRY_VERIFY(!sources.isEmpty() && sources.last().first().toBool());
        listener.openClient(GroupA);
        auto* dialog = listenerWindow.findChild<QDialog*>("mp3NetworkPlayer"); QVERIFY(dialog && dialog->isVisible());
        QSignalSpy listenerSaved(&listener, &Mp3GroupPlayer::listenerDuckChanged);
        verify(*dialog, "mp3VadDuck", 16, 11, listenerSaved);
        dialog->close();
    }

    void hostDuckReadsLegacyDepthAndRestoresNewSetting() {
        const QString capture = QStringLiteral(R"({"mixer_duck_db":23,"mic_gate_mode":2})");
        bool migrated = false;
        const auto moved = Mp3HostDuckSettings::restore({}, capture, &migrated);
        QVERIFY(migrated); QCOMPARE(moved.depthDb, 23); QCOMPARE(moved.holdMs, 700);
        const auto updated = Mp3HostDuckSettings::restore(Mp3HostDuckSettings{0, 1800}.serialize(), capture, &migrated);
        QVERIFY(!migrated); QCOMPARE(updated.depthDb, 0); QCOMPARE(updated.holdMs, 1800);
        const auto empty = Mp3HostDuckSettings::restore({}, {}, &migrated);
        QVERIFY(!migrated); QCOMPARE(empty.depthDb, 0); QCOMPARE(empty.holdMs, 700);
    }

    void networkWindowRejoinsSameServerAfterRestart() {
        using namespace Mp3NetworkAudio;
        QWidget hostWindow, listenerWindow;
        Mp3GroupPlayer host(&hostWindow, 10, 700), listener(&listenerWindow, 10, 700);
        testHost = &host; testListener = &listener;
        const auto reset = qScopeGuard([] { testHost = testListener = nullptr; });
        listener.watchGroup(GroupA);
        QSignalSpy sources(&listener, &Mp3GroupPlayer::sourcesChanged);
        host.host(GroupA);
        QTRY_VERIFY(!sources.isEmpty() && sources.last().first().toBool());
        listener.openClient(GroupA);
        auto* dialog = listenerWindow.findChild<QDialog*>("mp3NetworkPlayer"); QVERIFY(dialog && dialog->isVisible());
        auto* title = dialog->findChild<QLabel*>("mp3NetworkTrack"); QVERIFY(title);
        auto* volume = dialog->findChild<QSlider*>("mp3NetworkVolume"); QVERIFY(volume);
        volume->setValue(31);
        QTRY_COMPARE(host.listenerCount(GroupA), 1);
        host.playback(GroupA, Fixture, "Before restart", 0, Rate * 5, Rate, false);
        QTRY_COMPARE(title->text(), QString("Before restart"));

        host.host({}); host.host(GroupA);
        host.playback(GroupA, Fixture, "After restart", Rate, Rate * 5, Rate, false);
        QCOMPARE(host.listenerCount(GroupA), 0);
        QTRY_COMPARE(host.listenerCount(GroupA), 1);
        QTRY_COMPARE(title->text(), QString("After restart"));
        QVERIFY(dialog->isVisible());
        QCOMPARE(volume->value(), 31);

        dialog->close();
        QTRY_COMPARE(host.listenerCount(GroupA), 0);
        sources.clear();
        host.host({}); host.host(GroupA);
        QTRY_VERIFY(!sources.isEmpty() && sources.last().first().toBool());
        QVERIFY(!dialog->isVisible());
        QCOMPARE(host.listenerCount(GroupA), 0);
    }

    void cacheValidationAndReorder() {
        QTemporaryDir directory; QVERIFY(directory.isValid());
        const auto first = makeTrack(directory.path(), QString::fromUtf8("А/трек.mp3"));
        const auto second = makeTrack(directory.path(), QString::fromUtf8("Б/трек.mp3"));
        const auto third = makeTrack(directory.path(), "different.mp3");
        QVERIFY(!first.isEmpty() && !second.isEmpty() && !third.isEmpty());
        QFile bad(directory.filePath("bad.mp3"));
        QVERIFY(bad.open(QIODevice::WriteOnly)); QCOMPARE(bad.write("not audio"), qint64(9)); bad.close();
        Mp3PlaylistStore store(directory.path(), GroupA);
        const auto batch = store.import({first, bad.fileName(), second, first, third}, std::atomic_bool{false});
        QCOMPARE(batch->tracks.size(), 3); QCOMPARE(batch->errors.size(), 1); QCOMPARE(batch->duplicates, 1);
        const auto& tracks = batch->tracks;
        const auto a = tracks[0], b = tracks[1], c = tracks[2];
        QCOMPARE(a.title, b.title); QVERIFY(a.frames > 0 && a.rate > 0);
        QVERIFY(a.id != b.id && a.id != c.id);
        QCOMPARE(QDir(store.directory()).entryList({"*.mp3"}, QDir::Files).size(), 3);
        QString error;
        QCOMPARE(trackIds(moveMp3Tracks(tracks, {c.id, a.id}, 1)), (QStringList{a.id, c.id, b.id}));
        const auto reordered = moveMp3Tracks(tracks, {c.id, a.id}, 3);
        QCOMPARE(trackIds(reordered), (QStringList{b.id, a.id, c.id}));
        QVERIFY(store.save(reordered, error)); batch->saved = true;
        const auto saved = store.load(error); QVERIFY(saved);
        QCOMPARE(trackIds(*saved), trackIds(reordered));
        QFile manifest(QDir(store.directory()).filePath("playlist.json"));
        const auto permissions = manifest.permissions();
        QVERIFY(manifest.setPermissions(QFileDevice::ReadOwner | QFileDevice::ReadUser));
        if (!QFileInfo(manifest).isWritable()) {
            QVERIFY(!store.save(tracks, error));
            const auto stillSaved = store.load(error); QVERIFY(stillSaved);
            QCOMPARE(trackIds(*stillSaved), trackIds(reordered));
        }
        QVERIFY(manifest.setPermissions(permissions));
        QFile original(first), cached(store.path(a));
        QVERIFY(original.open(QIODevice::ReadOnly)); QVERIFY(cached.open(QIODevice::ReadOnly));
        QCOMPARE(cached.readAll(), original.readAll()); cached.close(); original.close();
        QVERIFY(store.removeCopy(a, error)); QVERIFY(store.removeCopy(a, error));
        QVERIFY(QFile::exists(first)); QVERIFY(!QFile::exists(store.path(a)));
        QVERIFY(store.load(error)); // Пропавшая копия не мешает редактировать список.
    }

    void importSurvivesSwitchAndReopen() {
        QTemporaryDir directory; QVERIFY(directory.isValid());
        const auto song = makeTrack(directory.path(), "song.mp3"); QVERIFY(!song.isEmpty());
        Mp3PlaylistStore first(directory.path(), GroupA), second(directory.path(), GroupB);
        QString error;
        {
            Mp3PlayerWindow player;
            auto* list = player.findChild<QListWidget*>("mp3Playlist"); QVERIFY(list);
            player.showGroup(directory.path(), GroupA, "One");
            player.importFiles({song});
            player.showGroup(directory.path(), GroupB, "Two");
            auto* add = player.findChild<QToolButton*>("mp3Add"); QVERIFY(add);
            QTRY_VERIFY(add->isEnabled());
            QCOMPARE(list->count(), 0);
            const auto imported = first.load(error); QVERIFY(imported); QCOMPARE(imported->size(), 1);
            QVERIFY(QFile::exists(first.path(imported->first()))); QVERIFY(!QFile::exists(second.directory()));
            player.showGroup(directory.path(), GroupA, "One"); QCOMPARE(list->count(), 1);

            const auto manifest = QDir(first.directory()).filePath("playlist.json");
            QVERIFY(QFile::rename(manifest, manifest + ".backup")); QVERIFY(QDir().mkdir(manifest));
            player.importFiles({song});
            QTRY_VERIFY(add->isEnabled());
            QTRY_COMPARE(QDir(first.directory()).entryList({"*.mp3"}, QDir::Files).size(), 1);
            QCOMPARE(list->count(), 1);
            QVERIFY(player.findChild<QLabel*>("mp3Status")->text().contains("Could not read"));
            QVERIFY(QDir().rmdir(manifest)); QVERIFY(QFile::rename(manifest + ".backup", manifest));
        }
        Mp3PlayerWindow reopened;
        reopened.showGroup(directory.path(), GroupA, "One");
        QCOMPARE(reopened.findChild<QListWidget*>("mp3Playlist")->count(), 1);
        QCOMPARE(reopened.findChild<QLabel*>("mp3Track")->text(), QString("No track playing"));
    }

    void folderImportDeduplicatesByContentAndPersistsLegacyHashes() {
        QTemporaryDir directory; QVERIFY(directory.isValid());
        const auto root = directory.filePath("music");
        const auto first = makeTrack(root, "A/track.mp3");
        const auto second = makeTrack(root, "B/deeper/track.mp3");
        const auto mixedCase = makeTrack(root, "B/deeper/other.Mp3");
        QVERIFY(!first.isEmpty() && !second.isEmpty() && !mixedCase.isEmpty());
        QCOMPARE(QFileInfo(first).size(), QFileInfo(second).size()); // Имя и размер одинаковы, содержимое различается.
        const auto renamed = QDir(root).filePath("renamed.mp3");
        QVERIFY(QFile::copy(first, renamed));
        QVERIFY(QFile::copy(first, QDir(root).filePath("ignored.bin")));
        Mp3PlaylistStore store(directory.path(), GroupA);
        Mp3PlayerWindow player;
        player.showGroup(directory.path(), GroupA, "One");
        auto* list = player.findChild<QListWidget*>("mp3Playlist"); QVERIFY(list);
        auto* addFolder = player.findChild<QToolButton*>("mp3AddFolder"); QVERIFY(addFolder && addFolder->isEnabled());
        auto* status = player.findChild<QLabel*>("mp3Status"); QVERIFY(status);
        player.importFiles({root});
        QVERIFY(!addFolder->isEnabled());
        QTRY_VERIFY(addFolder->isEnabled());
        QCOMPARE(list->count(), 3);
        QVERIFY(status->text().contains("Identical files skipped: 1"));

        QString error;
        auto tracks = store.load(error); QVERIFY(tracks); QCOMPARE(tracks->size(), 3);
        const auto ids = trackIds(*tracks);
        QFile input(first); QVERIFY(input.open(QIODevice::ReadOnly));
        const auto digest = QCryptographicHash::hash(input.readAll(), QCryptographicHash::Sha256);
        QCOMPARE(tracks->first().sha256, digest);
        QVERIFY((*tracks)[1].sha256.size() == 32 && (*tracks)[1].sha256 != digest);
        // Старый манифест без хеша остаётся читаемым. Импорт только дубликатов должен сохранить досчитанные хеши.
        for (auto& track : *tracks) track.sha256.clear();
        QVERIFY(store.save(*tracks, error));
        player.importFiles({directory.path()}); // Обход не захватывает собственный кеш mp3_player.
        QTRY_VERIFY(addFolder->isEnabled());
        QCOMPARE(list->count(), 3);
        QVERIFY(status->text().contains("Identical files skipped: 4"));
        tracks = store.load(error); QVERIFY(tracks);
        QCOMPARE(trackIds(*tracks), ids);
        for (const auto& track : *tracks) QCOMPARE(track.sha256.size(), 32);
        const auto repeat = store.import({renamed}, std::atomic_bool{false});
        QCOMPARE(repeat->duplicates, 1);
        QVERIFY(repeat->tracks.isEmpty() && repeat->upgradedHashes.isEmpty());
        QCOMPARE(QDir(store.directory()).entryList({"*.mp3"}, QDir::Files).size(), 3);
    }

    void playbackAtNativeRate_data() {
        QTest::addColumn<QString>("source");
        QTest::addColumn<int>("sampleRate");
        QTest::newRow("44100") << QFileInfo(Fixture).dir().filePath("call_busy.mp3") << 44100;
        QTest::newRow("48000") << Fixture << 48000;
    }

    void playbackAtNativeRate() {
        QFETCH(QString, source);
        QFETCH(int, sampleRate);
        QTemporaryDir directory; QVERIFY(directory.isValid());
        Mp3PlaylistStore store(directory.path(), GroupA);
        const auto tracks = populate(store, {makeTrack(directory.path(), "current.mp3", source), makeTrack(directory.path(), "next.mp3")});
        QCOMPARE(tracks.size(), 2);
        const auto& track = tracks[0];
        QCOMPARE(track.rate, sampleRate);

        Mp3PlayerWindow player;
        player.showGroup(directory.path(), GroupA, "One");
        auto* title = player.findChild<QLabel*>("mp3Track"); QVERIFY(title);
        auto* play = player.findChild<QToolButton*>("mp3Play"); QVERIFY(play);
        play->click();
        QCOMPARE(title->text(), QString("current.mp3"));
        QCOMPARE(play->accessibleName(), QString("Pause"));
        play->click();
        QCOMPARE(play->accessibleName(), QString("Play"));
        auto* sound = SoundManager::instance();
        SoundManager::MusicPosition position;
        // Не ровная миллисекунда: проверяем перевод в обе стороны, а не только позиции на границах секунд.
        const uint64_t target = uint64_t(sampleRate / 2 + 17);
        QVERIFY(sound->seekMusic(target));
        QVERIFY(sound->musicPosition(position));
        QCOMPARE(position.frame, target);
        QVERIFY(!position.ended);
        play->click();
        QCOMPARE(play->accessibleName(), QString("Pause"));
#ifdef UTUN_TEST_MP3_NULL_AUDIO
        QTRY_VERIFY(sound->musicPosition(position) && position.frame > target);
        QVERIFY(position.frame < uint64_t(track.frames));
        QVERIFY(player.remoteCommand({{"op", "mode"}, {"value", 2}}));
        QVERIFY(sound->seekMusic(uint64_t(track.frames - sampleRate / 8)));
        QTRY_COMPARE(title->text(), QString("next.mp3"));
#endif
    }

    void keyboardHideDeleteAndSwitch() {
        QTemporaryDir directory; QVERIFY(directory.isValid());
        const QStringList paths{makeTrack(directory.path(), "one.mp3"), makeTrack(directory.path(), "two.mp3"),
                                makeTrack(directory.path(), "three.mp3"), makeTrack(directory.path(), "four.mp3")};
        Mp3PlaylistStore store(directory.path(), GroupA);
        const auto tracks = populate(store, paths); QCOMPARE(tracks.size(), paths.size());
        Mp3PlayerWindow player;
        player.showGroup(directory.path(), GroupA, "One");
        auto* list = player.findChild<QListWidget*>("mp3Playlist"); QVERIFY(list);
        auto* title = player.findChild<QLabel*>("mp3Track"); QVERIFY(title);
        auto* play = player.findChild<QToolButton*>("mp3Play"); QVERIFY(play);
        auto* volume = player.findChild<QSlider*>("mp3Volume"); QVERIFY(volume);
        auto* position = player.findChild<QSlider*>("mp3Position"); QVERIFY(position);
        auto* sound = SoundManager::instance();
        QTRY_VERIFY(list->hasFocus());
        QCOMPARE(list->currentRow(), 0);
        QTest::keyClick(list, Qt::Key_Down); QCOMPARE(list->currentRow(), 1);
        QTest::keyClick(list, Qt::Key_Return); QCOMPARE(title->text(), QString("two.mp3")); QCOMPARE(play->accessibleName(), QString("Pause"));
        QTest::keyClick(list, Qt::Key_Up); QCOMPARE(list->currentRow(), 0); QCOMPARE(title->text(), QString("two.mp3"));
        QTest::keyClick(list, Qt::Key_Space); QCOMPARE(play->accessibleName(), QString("Play"));
        SoundManager::MusicPosition cursor;
        QTest::mouseClick(volume, Qt::LeftButton, Qt::NoModifier, volume->rect().center());
        QVERIFY(list->hasFocus());
        QTest::keyClick(list, Qt::Key_Tab);
        auto* duckDepth = player.findChild<QSlider*>("mp3HostVadDuckDb"); QVERIFY(duckDepth && duckDepth->hasFocus());
        list->setFocus(); QVERIFY(list->hasFocus());
        const int beforeVolume = volume->value();
        QTest::keyClick(list, Qt::Key_Right);
        QVERIFY(sound->musicPosition(cursor)); QCOMPARE(cursor.frame, uint64_t(tracks[1].frames)); QCOMPARE(volume->value(), beforeVolume);
        QTest::keyClick(list, Qt::Key_Left);
        QVERIFY(sound->musicPosition(cursor)); QCOMPARE(cursor.frame, uint64_t(0)); QCOMPARE(volume->value(), beforeVolume);
        QCOMPARE(list->currentRow(), 0);
        position->setValue(position->maximum() / 2);
        QVERIFY(sound->musicPosition(cursor)); QCOMPARE(cursor.frame, uint64_t(qRound64(tracks[1].frames / 2.0)));
        position->setValue(0);
        QTest::mouseClick(play, Qt::LeftButton); QCOMPARE(play->accessibleName(), QString("Pause"));
        QVERIFY(list->hasFocus());
        QVERIFY(player.close()); QVERIFY(!player.isVisible());
#ifdef UTUN_TEST_MP3_NULL_AUDIO
        QTRY_VERIFY(sound->musicPosition(cursor) && cursor.frame > 0);
#endif
        player.showGroup(directory.path(), GroupA, "One"); QVERIFY(player.isVisible()); QCOMPARE(title->text(), QString("two.mp3"));
        QCOMPARE(player.focusWidget(), static_cast<QWidget*>(list));

        list->setCurrentRow(0, QItemSelectionModel::ClearAndSelect);
        list->item(1)->setSelected(true);
        QTest::keyClick(list, Qt::Key_Delete);
        QCOMPARE(list->count(), 2); QCOMPARE(title->text(), QString("three.mp3"));
        QVERIFY(!QFile::exists(store.path(tracks[0])) && !QFile::exists(store.path(tracks[1])));
        QVERIFY(QFile::exists(paths[0]) && QFile::exists(paths[1]));
        QTest::mouseClick(player.findChild<QToolButton*>("mp3Next"), Qt::LeftButton); QCOMPARE(title->text(), QString("four.mp3"));
        list->setCurrentRow(0); QTest::keyClick(list, Qt::Key_Return); QCOMPARE(title->text(), QString("three.mp3"));
        QCOMPARE(player.focusWidget(), static_cast<QWidget*>(list));

        player.showGroup(directory.path(), GroupB, "Two");
        QCOMPARE(title->text(), QString("No track playing")); QCOMPARE(list->count(), 0);
        player.showGroup(directory.path(), GroupA, "One");
        QCOMPARE(list->count(), 2); QCOMPARE(list->item(0)->text(), QString("three.mp3"));
        QCOMPARE(title->text(), QString("three.mp3"));
        QCOMPARE(play->accessibleName(), QString("Play"));
    }

    void pausedTrackAndPositionSurviveReopening() {
        QTemporaryDir directory; QVERIFY(directory.isValid());
        Mp3PlaylistStore store(directory.path(), GroupA);
        const auto tracks = populate(store, {makeTrack(directory.path(), "first.mp3"), makeTrack(directory.path(), "remember.mp3")});
        QCOMPARE(tracks.size(), 2);
        const auto& track = tracks[1];
        auto* sound = SoundManager::instance();
        SoundManager::MusicPosition position;
        const uint64_t target = uint64_t(track.rate) * 2;
        Mp3Resume saved;
        QString error;
        {
            Mp3PlayerWindow player;
            player.showGroup(directory.path(), GroupA, "One");
            QVERIFY(player.remoteCommand({{"op", "mode"}, {"value", 1}}));
            auto* list = player.findChild<QListWidget*>("mp3Playlist"); QVERIFY(list);
            auto* play = player.findChild<QToolButton*>("mp3Play"); QVERIFY(play);
            list->setCurrentRow(1);
            QTest::keyClick(list, Qt::Key_Return);
            QVERIFY(sound->seekMusic(target));
            QTRY_VERIFY(sound->musicPosition(position) && !position.seekPending && position.playingFrame >= target - 1);
            play->click();
            QCOMPARE(play->accessibleName(), QString("Play"));
            const auto persisted = [&] {
                if (!sound->musicPosition(position) || position.pauseFading || position.seekPending) return false;
                const auto state = store.loadState(error);
                saved = state.resume;
                if (state.mode != Mp3PlaybackMode::RepeatTrack) return false;
                return saved.trackId == track.id && saved.frame == qint64(position.playingFrame);
            };
            QTRY_VERIFY(persisted());
            QVERIFY(saved.frame >= qint64(target) - 1);
            QVERIFY(player.close());
        }
        {
            Mp3PlayerWindow reopened;
            reopened.showGroup(directory.path(), GroupA, "One");
            auto* list = reopened.findChild<QListWidget*>("mp3Playlist"); QVERIFY(list);
            auto* slider = reopened.findChild<QSlider*>("mp3Position"); QVERIFY(slider);
            auto* play = reopened.findChild<QToolButton*>("mp3Play"); QVERIFY(play);
            auto* power = reopened.findChild<QToolButton*>("mp3Power"); QVERIFY(power);
            QSignalSpy stream(&reopened, &Mp3PlayerWindow::networkPlayback);
            QCOMPARE(list->currentRow(), 1);
            QCOMPARE(reopened.remoteState(0).value("mode").toInt(-1), 1);
            QVERIFY(!power->isChecked());
            QCOMPARE(slider->value(), qRound(double(saved.frame) * slider->maximum() / track.frames));
            QVERIFY(!sound->musicPosition(position));
            QCOMPARE(stream.size(), 0);
            play->click();
            QVERIFY(power->isChecked());
            QVERIFY(sound->musicPosition(position));
            QVERIFY(position.frame >= uint64_t(saved.frame - 1));
            if (position.seekPending) QCOMPARE(position.playingFrame, uint64_t(0));
            QTRY_VERIFY(sound->musicPosition(position) && !position.seekPending && position.playingFrame >= uint64_t(saved.frame - 1));
            QTRY_VERIFY(!stream.isEmpty());
            QCOMPARE(stream.first().at(2).toString(), track.title);
            QVERIFY(stream.first().at(3).toLongLong() >= saved.frame - 1);
            QVERIFY(stream.first().at(6).toBool());
        }
        Mp3PlaylistStore other(directory.path(), GroupB);
        QVERIFY(other.loadState(error).resume.trackId.isEmpty());
        QVERIFY(error.isEmpty());
    }

    void firstPlayWaitsForOutputAfterPrefill() {
#ifndef UTUN_TEST_MP3_NULL_AUDIO
        QSKIP("Startup timing requires the null backend wrapper");
#else
        QTemporaryDir directory; QVERIFY(directory.isValid());
        Mp3PlaylistStore store(directory.path(), GroupA);
        const auto tracks = populate(store, {makeTrack(directory.path(), "first.mp3")});
        QCOMPARE(tracks.size(), 1);
        auto* sound = SoundManager::instance();
        sound->shutdown();
        QVERIFY(sound->init()); // Микшер жив, но аудиовыход ещё не открыт.

        startupProbe.armed = true;
        startupProbe.silentPrefill = false;
        startupProbe.heldCallbacks = 0;
        startupProbe.hold = true;
        const auto release = qScopeGuard([] { startupProbe.armed = false; startupProbe.hold = false; });
        Mp3PlayerWindow player;
        player.showGroup(directory.path(), GroupA, "One");
        auto* list = player.findChild<QListWidget*>("mp3Playlist"); QVERIFY(list);
        QSignalSpy stream(&player, &Mp3PlayerWindow::networkPlayback);
        QTest::keyClick(list, Qt::Key_Return);
        QVERIFY(!startupProbe.armed && startupProbe.silentPrefill);
        QTRY_VERIFY(startupProbe.heldCallbacks.load() >= 3);
        SoundManager::MusicPosition position;
        QVERIFY(sound->musicPosition(position));
        QVERIFY(position.startPending);
        QCOMPARE(position.frame, uint64_t(0));
        QCOMPARE(position.playingFrame, uint64_t(0));
        QCOMPARE(stream.size(), 0);
        QVERIFY(!player.remoteState(0).value("playing").toBool());

        startupProbe.hold = false;
        QTRY_VERIFY(sound->musicPosition(position) && !position.startPending && position.playingFrame > 0);
        QTRY_COMPARE(stream.size(), 1);
        QVERIFY(stream.first().at(6).toBool());
        QCOMPARE(stream.first().at(7).toLongLong(), qint64(0)); // Без слушателей нет сетевой предстартовой паузы.
        QVERIFY(stream.first().at(3).toLongLong() < tracks[0].rate / 25);
        QVERIFY(player.remoteState(0).value("playing").toBool());
#endif
    }

    void scheduledHostStartUsesLiveListenersAndCanBeCancelled() {
#ifndef UTUN_TEST_MP3_NULL_AUDIO
        QSKIP("Scheduled playback requires the null backend wrapper");
#else
        using namespace Mp3NetworkAudio;
        QTemporaryDir directory; QVERIFY(directory.isValid());
        Mp3PlaylistStore store(directory.path(), GroupA);
        const auto tracks = populate(store, {makeTrack(directory.path(), "first.mp3"), makeTrack(directory.path(), "second.mp3")});
        QCOMPARE(tracks.size(), 2);
        QWidget hostWindow, listenerWindow;
        Mp3GroupPlayer host(&hostWindow, 10, 700), listener(&listenerWindow, 10, 700);
        Mp3PlayerWindow player;
        testHost = &host; testListener = &listener;
        const auto reset = qScopeGuard([] { testHost = testListener = nullptr; });
        host.setRemoteWindow(&player);
        connect(&player, &Mp3PlayerWindow::networkPower, &host, &Mp3GroupPlayer::host);
        connect(&player, &Mp3PlayerWindow::networkPlayback, &host, &Mp3GroupPlayer::playback);
        connect(&player, &Mp3PlayerWindow::networkClock, &host, &Mp3GroupPlayer::alignHost);
        player.showGroup(directory.path(), GroupA, "One");
        auto* badge = player.findChild<QLabel*>("mp3ListenerCount"); QVERIFY(badge && badge->isHidden());
        auto* power = player.findChild<QToolButton*>("mp3Power"); QVERIFY(power);
        auto* list = player.findChild<QListWidget*>("mp3Playlist"); QVERIFY(list);
        auto* next = player.findChild<QToolButton*>("mp3Next"); QVERIFY(next);
        listener.watchGroup(GroupA);
        QSignalSpy sources(&listener, &Mp3GroupPlayer::sourcesChanged);
        power->click();
        QCOMPARE(badge->text(), QStringLiteral("0"));
        QTRY_VERIFY(!sources.isEmpty() && sources.last().first().toBool());
        listener.openClient(GroupA);
        auto* dialog = listenerWindow.findChild<QDialog*>(); QVERIFY(dialog);
        QTRY_COMPARE(host.listenerCount(GroupA), 1);
        QCOMPARE(badge->text(), QStringLiteral("1"));

        auto* sound = SoundManager::instance();
        SoundManager::MusicPosition position;
        QSignalSpy stream(&player, &Mp3PlayerWindow::networkPlayback);
        const auto requested = get_time_us();
        QTest::keyClick(list, Qt::Key_Return);
        QTRY_VERIFY(!stream.isEmpty() && stream.last().at(7).toLongLong() > 0);
        const auto cancelledAt = stream.last().at(7).toULongLong();
        QVERIFY(cancelledAt >= requested + ScheduledStartUs - 1000);
        QVERIFY(sound->musicPosition(position) && position.startPending && position.playingFrame == 0);
        QTest::keyClick(list, Qt::Key_Space); // Пауза до первого кадра больше не отпустит отменённую очередь.
        QTRY_VERIFY_WITH_TIMEOUT(get_time_us() > cancelledAt, 1500);
        QVERIFY(sound->musicPosition(position) && position.playingFrame == 0);
        QVERIFY(!stream.last().at(6).toBool());
        QCOMPARE(stream.last().at(7).toLongLong(), qint64(0));
        QTest::keyClick(list, Qt::Key_Space); // Продолжение не добавляет ещё 500 мс.
        QTRY_VERIFY(sound->musicPosition(position) && position.playingFrame > 0);
        QCOMPARE(stream.last().at(7).toLongLong(), qint64(0));

        next->click();
        QTRY_VERIFY(stream.last().at(2).toString() == "second.mp3" && stream.last().at(7).toLongLong() > 0);
        const auto at = stream.last().at(7).toULongLong();
        QTest::qWait(170);
        QVERIFY(get_time_us() < at);
        QVERIFY(sound->musicPosition(position) && position.startPending && position.playingFrame == 0);
        QCOMPARE(player.remoteState(0).value("position").toInt(), 0);
        QTRY_VERIFY(sound->musicPosition(position) && !position.startPending && position.playingFrame > 0);
        const auto listening = [&] {
            for (const auto* label : dialog->findChildren<QLabel*>()) if (label->text() == "Listening") return true;
            return false;
        };
        QTRY_VERIFY_WITH_TIMEOUT(listening(), 2500);
        dialog->close();
        QTRY_COMPARE(host.listenerCount(GroupA), 0);
        QCOMPARE(badge->text(), QStringLiteral("0"));
        power->click();
        QVERIFY(badge->isHidden());
#endif
    }

    void powerControlsPlaybackAndServer() {
        QTemporaryDir directory; QVERIFY(directory.isValid());
        Mp3PlaylistStore store(directory.path(), GroupA);
        const auto tracks = populate(store, {makeTrack(directory.path(), "first.mp3"), makeTrack(directory.path(), "second.mp3")});
        QCOMPARE(tracks.size(), 2);
        Mp3PlayerWindow player;
        auto* power = player.findChild<QToolButton*>("mp3Power"); QVERIFY(power);
        auto* play = player.findChild<QToolButton*>("mp3Play"); QVERIFY(play);
        auto* list = player.findChild<QListWidget*>("mp3Playlist"); QVERIFY(list);
        auto* slider = player.findChild<QSlider*>("mp3Position"); QVERIFY(slider);
        QSignalSpy events(&player, &Mp3PlayerWindow::networkPower);
        auto* sound = SoundManager::instance();
        SoundManager::MusicPosition position;
        player.showGroup(directory.path(), GroupA, "One");
        QVERIFY(!power->isChecked());
        QCOMPARE(events.size(), 0);
        QVERIFY(player.remoteCommand({{"op", "mode"}, {"value", 3}}));

        power->click();
        QVERIFY(power->isChecked());
        QVERIFY(!sound->musicPosition(position)); // Включение без Play не начинает трек.
        QCOMPARE(events.size(), 1);
        QCOMPARE(events.last().first().toString(), GroupA);
        play->click();
        slider->setValue(4000);
        QTRY_VERIFY(sound->musicPosition(position) && !position.seekPending);
        power->click();
        QVERIFY(!power->isChecked());
        QVERIFY(!sound->musicPosition(position));
        QCOMPARE(events.size(), 2);
        QVERIFY(events.last().first().toString().isEmpty());
        QString error;
        const auto bookmark = store.loadState(error).resume;
        QCOMPARE(bookmark.trackId, tracks[0].id);
        QVERIFY(bookmark.frame >= tracks[0].frames * 4 / 10 - 1);

        list->setCurrentRow(1);
        QTest::keyClick(list, Qt::Key_Return);
        QVERIFY(power->isChecked());
        QCOMPARE(events.size(), 3);
        QCOMPARE(events.last().first().toString(), GroupA);
        QCOMPARE(player.remoteState(0).value("active").toString(), tracks[1].id);
        power->click();
        QTest::keyClick(list, Qt::Key_Delete);
        QCOMPARE(list->count(), 1);
        const auto state = store.loadState(error);
        QVERIFY(state.resume.trackId.isEmpty());
        QCOMPARE(int(state.mode), 3);
        QVERIFY(error.isEmpty());
    }

    void longPlaylistTitleDoesNotScrollHorizontally() {
        QTemporaryDir directory; QVERIFY(directory.isValid());
        Mp3PlaylistStore store(directory.path(), GroupA);
        auto tracks = populate(store, {makeTrack(directory.path(), "track.mp3")});
        QCOMPARE(tracks.size(), 1);
        const auto title = QStringLiteral("<b>Live & unedited</b> ") + QStringLiteral("Long recording title ").repeated(4) + QStringLiteral("End.mp3");
        tracks[0].title = title;
        const auto seconds = tracks[0].frames / tracks[0].rate;
        QVERIFY(seconds > 0);
        const auto duration = QStringLiteral("%1:%2").arg(seconds / 60, 2, 10, QLatin1Char('0')).arg(seconds % 60, 2, 10, QLatin1Char('0'));
        QString error; QVERIFY2(store.save(tracks, error), qPrintable(error));
        QVERIFY(QFile::remove(store.path(tracks[0]))); // Плейлист берёт длительность из манифеста, даже если исходный PCM недоступен.

        Mp3PlayerWindow player;
        player.showGroup(directory.path(), GroupA, "One");
        auto* list = player.findChild<QListWidget*>("mp3Playlist"); QVERIFY(list);
        QCOMPARE(list->horizontalScrollBarPolicy(), Qt::ScrollBarAlwaysOff);
        QCOMPARE(list->textElideMode(), Qt::ElideRight);
        auto* item = list->item(0); QVERIFY(item);
        QCOMPARE(item->text(), title);
        constexpr int DurationRole = Qt::UserRole + 1;
        QCOMPARE(item->data(DurationRole).toString(), duration);
        for (int width : {700, 440}) {
            player.resize(width, 420);
            QTRY_VERIFY(list->visualItemRect(item).isValid());
            QTRY_COMPARE(list->horizontalScrollBar()->maximum(), 0);
            QTRY_COMPARE(list->visualItemRect(item).width(), list->viewport()->width());
            const auto row = list->visualItemRect(item);
            QCOMPARE(list->itemAt(row.center()), item);
        }
        const auto pos = list->visualItemRect(item).center();
        QHelpEvent tooltip(QEvent::ToolTip, pos, list->viewport()->mapToGlobal(pos));
        QCoreApplication::sendEvent(list->viewport(), &tooltip);
        QVERIFY(QToolTip::text().contains(title.toHtmlEscaped()));
        QToolTip::hideText();
        QTRY_VERIFY(!QToolTip::isVisible());

        item->setText(QStringLiteral("Short title"));
        const auto row = list->visualItemRect(item);
        const auto right = row.adjusted(row.width() - 85, 0, 0, 0);
        const auto withDuration = list->viewport()->grab(right).toImage();
        item->setData(DurationRole, QVariant());
        QVERIFY(withDuration != list->viewport()->grab(right).toImage());
    }

    void keyboardMovesSelectedPlaylistBlocks() {
        QTemporaryDir directory; QVERIFY(directory.isValid());
        Mp3PlaylistStore store(directory.path(), GroupA);
        const auto tracks = populate(store, {makeTrack(directory.path(), "a.mp3"), makeTrack(directory.path(), "b.mp3"),
            makeTrack(directory.path(), "c.mp3"), makeTrack(directory.path(), "d.mp3"), makeTrack(directory.path(), "e.mp3")});
        QCOMPARE(tracks.size(), 5);
        Mp3PlayerWindow player;
        player.showGroup(directory.path(), GroupA, "One");
        auto* list = player.findChild<QListWidget*>("mp3Playlist"); QVERIFY(list);
        QTRY_VERIFY(list->hasFocus());
        list->setCurrentRow(1, QItemSelectionModel::ClearAndSelect);
        QSignalSpy playback(&player, &Mp3PlayerWindow::networkPlayback);
        QTest::keyClick(list, Qt::Key_Return);
        QCOMPARE(playback.size(), 1);
        list->item(3)->setSelected(true);

        const auto checkOrder = [&](std::initializer_list<int> indices) {
            QStringList expected, actual, selected;
            for (int i : indices) expected.append(tracks[i].id);
            for (int i = 0; i < list->count(); ++i) {
                const auto* item = list->item(i);
                actual.append(item->data(Qt::UserRole).toString());
                if (item->isSelected()) selected.append(actual.last());
            }
            QCOMPARE(actual, expected);
            QCOMPARE(selected, (QStringList{tracks[1].id, tracks[3].id}));
            QCOMPARE(list->currentItem()->data(Qt::UserRole).toString(), tracks[1].id);
            QString error;
            const auto saved = store.load(error);
            QVERIFY2(saved, qPrintable(error));
            QCOMPARE(trackIds(*saved), expected);
            QCOMPARE(player.remoteState(0).value("active").toString(), tracks[1].id);
            QCOMPARE(playback.size(), 1);
        };
        const auto key = [&](Qt::Key direction) { QTest::keyClick(list, direction, Qt::ControlModifier); };
        const auto revision = [&] { return player.remoteState(0).value("revision").toString(); };
        key(Qt::Key_Up); checkOrder({1, 0, 3, 2, 4});
        key(Qt::Key_Up); checkOrder({1, 3, 0, 2, 4});
        const auto topRevision = revision();
        key(Qt::Key_Up); checkOrder({1, 3, 0, 2, 4});
        QCOMPARE(revision(), topRevision);
        key(Qt::Key_Down); checkOrder({0, 1, 3, 2, 4});
        key(Qt::Key_Down); checkOrder({0, 2, 1, 3, 4});
        key(Qt::Key_Down); checkOrder({0, 2, 4, 1, 3});
        const auto bottomRevision = revision();
        key(Qt::Key_Down); checkOrder({0, 2, 4, 1, 3});
        QCOMPARE(revision(), bottomRevision);
        QCOMPARE(player.focusWidget(), static_cast<QWidget*>(list));

        QTest::keyClick(list, Qt::Key_Up);
        QCOMPARE(list->currentItem()->data(Qt::UserRole).toString(), tracks[4].id);
        QCOMPARE(revision(), bottomRevision);
        key(Qt::Key_Down);
        QCOMPARE(list->currentItem()->data(Qt::UserRole).toString(), tracks[4].id);
        QCOMPARE(list->currentRow(), 3);
    }

    void playlistInsertInvokesAddFiles() {
        QTemporaryDir directory; QVERIFY(directory.isValid());
        Mp3PlayerWindow player;
        player.showGroup(directory.path(), GroupA, "One");
        auto* list = player.findChild<QListWidget*>("mp3Playlist"); QVERIFY(list);
        auto* add = player.findChild<QToolButton*>("mp3Add"); QVERIFY(add && add->isEnabled());
        // Test the shortcut without opening a native modal dialog in the test runner.
        QVERIFY(disconnect(add, &QToolButton::clicked, &player, nullptr));
        QSignalSpy clicked(add, &QToolButton::clicked);
        QTest::keyClick(list, Qt::Key_Insert);
        QCOMPARE(clicked.size(), 1);
        QTest::keyClick(list, Qt::Key_Insert, Qt::ControlModifier);
        QCOMPARE(clicked.size(), 1);
    }

    void keyboardReorderKeepsContextInMoveDirection() {
        QTemporaryDir directory; QVERIFY(directory.isValid());
        Mp3PlaylistStore store(directory.path(), GroupA);
        Mp3Tracks tracks;
        for (int i = 0; i < 36; ++i) tracks.append({QUuid::createUuid().toString(QUuid::WithoutBraces), QString::number(i), 240000, 48000, {}});
        QString error; QVERIFY2(store.save(tracks, error), qPrintable(error));
        Mp3PlayerWindow player;
        player.resize(player.width(), player.height() - 40); // Сделать плейлист компактнее, независимо от высоты нижнего блока.
        player.showGroup(directory.path(), GroupA, "One");
        auto* list = player.findChild<QListWidget*>("mp3Playlist"); QVERIFY(list);
        const auto visible = [&](int row) { return list->viewport()->rect().contains(list->visualItemRect(list->item(row))); };
        const auto select = [&](int first, int last, int cursor) {
            list->clearSelection();
            list->setCurrentRow(cursor, QItemSelectionModel::NoUpdate);
            for (int i = first; i <= last; ++i) list->item(i)->setSelected(true);
        };
        const auto shift = [&](Qt::Key key) { QTest::keyClick(list, key, Qt::ControlModifier); };

        select(8, 9, 8);
        list->scrollToItem(list->item(8), QAbstractItemView::PositionAtTop);
        QVERIFY(!visible(6));
        shift(Qt::Key_Up);
        QVERIFY(list->item(7)->isSelected() && list->item(8)->isSelected());
        QVERIFY2(visible(6) && visible(7) && visible(8) && visible(9),
                 qPrintable(QString("viewport_height=%1 row_height=%2").arg(list->viewport()->height()).arg(list->sizeHintForRow(7))));

        select(20, 21, 21);
        list->scrollToItem(list->item(21), QAbstractItemView::PositionAtBottom);
        QVERIFY(!visible(23));
        shift(Qt::Key_Down);
        QVERIFY(list->item(21)->isSelected() && list->item(22)->isSelected());
        QVERIFY(visible(20) && visible(21) && visible(22) && visible(23));

        select(8, 24, 24);
        list->scrollToItem(list->item(24), QAbstractItemView::PositionAtBottom);
        shift(Qt::Key_Up);
        QVERIFY(visible(6) && visible(7) && !visible(23));
        QCOMPARE(list->currentRow(), 23);
        list->setCurrentRow(7, QItemSelectionModel::NoUpdate);
        shift(Qt::Key_Down);
        QVERIFY(visible(24) && visible(25) && !visible(8));
        QCOMPARE(list->currentRow(), 8);
    }

    void playlistWheelScrollsWhileDragging() {
        if (QGuiApplication::platformName() != "xcb" || QStandardPaths::findExecutable("xdotool").isEmpty())
            QSKIP("Native pointer and wheel require X11 and xdotool");
        QTemporaryDir directory; QVERIFY(directory.isValid());
        Mp3PlaylistStore store(directory.path(), GroupA);
        Mp3Tracks tracks;
        for (int i = 0; i < 36; ++i) tracks.append({QUuid::createUuid().toString(QUuid::WithoutBraces), QString::number(i), 240000, 48000, {}});
        QString error; QVERIFY2(store.save(tracks, error), qPrintable(error));
        Mp3PlayerWindow player;
        player.showGroup(directory.path(), GroupA, "One");
        QVERIFY(QTest::qWaitForWindowExposed(&player));
        auto* list = player.findChild<QListWidget*>("mp3Playlist"); QVERIFY(list);
        QTRY_VERIFY(list->hasFocus());
        list->setCurrentRow(1, QItemSelectionModel::ClearAndSelect);
        list->item(3)->setSelected(true);
        const auto selected = QStringList{tracks[1].id, tracks[3].id};
        auto* view = list->viewport();
        const QPoint origin = list->visualItemRect(list->item(1)).center();
        const QPoint point = view->rect().center();
        const auto before = [&] {
            const auto* target = list->itemAt(point);
            return target ? list->row(target) + int(point.y() > list->visualItemRect(target).center().y()) : list->count();
        };
        const auto oldBefore = before();
        const auto start = view->mapToGlobal(origin), destination = view->mapToGlobal(point);
        const auto release = qScopeGuard([] { QProcess::execute("xdotool", {"mouseup", "1"}); });
        QProcess drag;
        const auto runMouse = [&](const QStringList& arguments) {
            drag.start("xdotool", arguments);
            QTRY_COMPARE(drag.state(), QProcess::NotRunning);
            QCOMPARE(drag.exitCode(), 0);
        };
        runMouse({"mousemove", QString::number(start.x()), QString::number(start.y()), "mousedown", "1", "sleep", "0.1",
                  "mousemove", QString::number(start.x() + QApplication::startDragDistance() + 6), QString::number(start.y())});
        // Qt 5 подготавливает drag на первом движении и вызывает startDrag на следующем.
        runMouse({"mousemove", QString::number(destination.x()), QString::number(destination.y())});
        QTRY_COMPARE(view->cursor().shape(), Qt::ClosedHandCursor);
        const auto scroll = list->verticalScrollBar()->value();
        runMouse({"click", "--repeat", "3", "5"});
        QTRY_VERIFY(list->verticalScrollBar()->value() > scroll);
        const auto newBefore = before();
        QVERIFY(newBefore > oldBefore);
        auto saved = store.load(error); QVERIFY2(saved, qPrintable(error));
        QCOMPARE(trackIds(*saved), trackIds(tracks));
        runMouse({"mouseup", "1"});
        QTRY_VERIFY(view->cursor().shape() != Qt::ClosedHandCursor);
        saved = store.load(error); QVERIFY2(saved, qPrintable(error));
        QCOMPARE(trackIds(*saved), trackIds(moveMp3Tracks(tracks, selected, newBefore)));
        QCOMPARE(list->selectedItems().size(), 2);
    }

    void playlistSpacingDoesNotFollowPlayingRow() {
        QTemporaryDir directory; QVERIFY(directory.isValid());
        Mp3PlaylistStore store(directory.path(), GroupA);
        const auto tracks = populate(store, {makeTrack(directory.path(), "one.mp3"), makeTrack(directory.path(), "two.mp3")});
        QCOMPARE(tracks.size(), 2);
        Mp3PlayerWindow player;
        player.showGroup(directory.path(), GroupA, "One");
        auto* list = player.findChild<QListWidget*>("mp3Playlist"); QVERIFY(list);
        auto* title = player.findChild<QLabel*>("mp3Track"); QVERIFY(title);
        auto* next = player.findChild<QToolButton*>("mp3Next"); QVERIFY(next);
        list->setIconSize(QSize(32, 32));
        const auto rowRects = [list] { return QList<QRect>{list->visualItemRect(list->item(0)), list->visualItemRect(list->item(1))}; };
        const auto idleRects = rowRects();
        QVERIFY(idleRects[0].isValid() && idleRects[1].isValid());
        QTest::keyClick(list, Qt::Key_Return); QCOMPARE(title->text(), QString("one.mp3"));
        QCOMPARE(rowRects(), idleRects);
        QTest::mouseClick(next, Qt::LeftButton); QCOMPARE(title->text(), QString("two.mp3"));
        QCOMPARE(rowRects(), idleRects);
        list->setCurrentRow(0); QTest::keyClick(list, Qt::Key_Return); QCOMPARE(title->text(), QString("one.mp3"));
        QCOMPARE(rowRects(), idleRects);
    }

    void pauseFadesBeforeStoppingAndResumesFromSamePosition() {
#ifndef UTUN_TEST_MP3_NULL_AUDIO
        QSKIP("Timed playback requires the null backend wrapper");
#else
        QTemporaryDir directory; QVERIFY(directory.isValid());
        Mp3PlaylistStore store(directory.path(), GroupA);
        const auto tracks = populate(store, {makeTrack(directory.path(), "one.mp3")});
        QCOMPARE(tracks.size(), 1);
        Mp3PlayerWindow player;
        player.showGroup(directory.path(), GroupA, "One");
        auto* list = player.findChild<QListWidget*>("mp3Playlist"); QVERIFY(list);
        auto* play = player.findChild<QToolButton*>("mp3Play"); QVERIFY(play);
        QTRY_VERIFY(list->hasFocus());
        auto* sound = SoundManager::instance();
        const uint64_t rate = tracks[0].rate;
        SoundManager::MusicPosition position;

        QTest::keyClick(list, Qt::Key_Space);
        QCOMPARE(play->accessibleName(), QString("Pause"));
        QTRY_VERIFY(sound->musicPosition(position) && position.playingFrame >= rate / 4);
        const auto beforePause = position.playingFrame;
        QTest::mouseClick(play, Qt::LeftButton);
        QCOMPARE(play->accessibleName(), QString("Play"));
        QTRY_VERIFY(sound->musicPosition(position) && position.playingFrame >= beforePause + rate * 15 / 100);
        QTest::qWait(60);
        QVERIFY(sound->musicPosition(position));
        const auto pausedAt = position.playingFrame;
        QVERIFY(pausedAt < beforePause + rate / 4);
        QTest::qWait(60);
        QVERIFY(sound->musicPosition(position));
        QCOMPARE(position.playingFrame, pausedAt);

        QTest::keyClick(list, Qt::Key_Space);
        QCOMPARE(play->accessibleName(), QString("Pause"));
        QTRY_VERIFY(sound->musicPosition(position) && position.playingFrame > pausedAt);
        QVERIFY(position.playingFrame < pausedAt + rate / 4);
#endif
    }

    void hostEchoesClockProbeOnlyInHelloResponse() {
        using namespace Mp3NetworkAudio;
        QWidget hostWindow, listenerWindow;
        Mp3GroupPlayer host(&hostWindow, 10, 700), listener(&listenerWindow, 10, 700);
        QList<QByteArray> states;
        testHost = &host; testListener = &listener; testClockStates = &states;
        const auto reset = qScopeGuard([] { testHost = testListener = nullptr; testClockStates = nullptr; });
        listener.watchGroup(GroupA);
        QSignalSpy sources(&listener, &Mp3GroupPlayer::sourcesChanged);
        host.host(GroupA);
        QTRY_VERIFY(!sources.isEmpty() && sources.last().first().toBool());
        listener.openClient(GroupA);
        QTRY_VERIFY(!states.isEmpty());
        const auto response = encodedView(states.first());
        QVERIFY(word(response, Header + 2) != 0);
        QVERIFY(word(response, Header + 10) != 0);
        QVERIFY(word(response, Header + 18) >= word(response, Header + 10));

        host.host({}); // Сервер посылает самостоятельный State об остановке, а не переиспользует последний Hello.
        const auto stopped = encodedView(states.last());
        QCOMPARE(word(stopped, Header + 2), UINT64_C(0));
        QCOMPARE(word(stopped, Header + 10), UINT64_C(0));
        QVERIFY(word(stopped, Header + 18) != 0);
    }

    void sharedListenerSchedulesClockProbes() {
        using namespace Mp3NetworkAudio;
        constexpr uint64_t Local = 10000000;
        std::vector<uint64_t> probes;
        Sink sink;
        Listener listener(sink, [&](const Target&, Bytes packet) {
            if (readHeader(packet)->command == Hello) probes.push_back(word(packet, Header));
            return true;
        }, [] { return 1; });
        QVERIFY(listener.start({{}, {}, 1}, Local));
        QCOMPARE(probes, (std::vector<uint64_t>{Local}));
        for (auto now = Local + 20000; now < Local + 2000000; now += 20000) listener.tick(now);
        QCOMPARE(probes.size(), size_t(10));
        for (size_t i = 0; i < probes.size(); ++i) QCOMPARE(probes[i], Local + i * 200000);

        listener.tick(Local + 2000000);
        QCOMPARE(probes.back(), Local + 2000000);
        listener.tick(Local + 2999999);
        QCOMPARE(probes.size(), size_t(11));
        listener.tick(Local + 3000000);
        QCOMPARE(probes.size(), size_t(12));
        QCOMPARE(probes.back(), Local + 3000000);

        listener.tick(Local + 6470000); // Не догоняем пропущенные интервалы, следующая проба остаётся на общей сетке.
        listener.tick(Local + 6999999);
        QCOMPARE(probes.size(), size_t(13));
        QCOMPARE(probes.back(), Local + 6470000);
        listener.tick(Local + 7000000);
        QCOMPARE(probes.size(), size_t(14));
        QCOMPARE(probes.back(), Local + 7000000);
    }

    void sharedListenerAveragesLastTenClockSamples() {
        using namespace Mp3NetworkAudio;
        constexpr uint64_t Local = 10000000, Host = 7, Client = 8, Work = 12000, Anchor = Local - 4000000;
        constexpr int64_t Offset = -3000000;
        const Target target{{}, {}, Host};
        Sink sink;
        Listener listener(sink, [](const Target&, Bytes) { return true; }, [] { return Client; });
        const auto append = [](QByteArray& packet, uint64_t value) {
            const auto wire = qToBigEndian(value);
            packet.append(reinterpret_cast<const char*>(&wire), sizeof(wire));
        };
        const auto state = [&](uint64_t echo, uint64_t serverRx, uint64_t serverTx, uint64_t received, bool playing = false) {
            QByteArray packet;
            packet.append(char(State)); packet.append(char(1)); append(packet, Host); append(packet, Client); append(packet, playing ? 2 : 1);
            packet.append(char(playing)); packet.append(char(1));
            for (auto v : {echo, serverRx, serverTx, Anchor, UINT64_C(0), Rate * 20, UINT64_C(0)}) append(packet, v);
            packet.append(char(ResetBuffer));
            listener.receive({CHAT_MP3_CONTROL, target.group, target.peer, received, encodedView(packet)}, received);
        };
        const auto reply = [&](uint64_t sent, uint64_t rtt, int64_t offset) {
            const auto serverRx = uint64_t(int64_t(sent + rtt / 2) + offset);
            state(sent, serverRx, serverRx + Work, sent + rtt + Work);
        };

        QVERIFY(listener.start(target, Local));
        state(0, 0, Anchor, Local + 1000); // Самостоятельный State не даёт замера.
        QCOMPARE(listener.clockEstimate().samples, size_t(0));
        listener.tick(Local + 200000);
        reply(Local, 220000, Offset); // Ответ на первую пробу пришёл после отправки второй.
        QCOMPARE(listener.clockEstimate().samples, size_t(1));
        QCOMPARE(listener.clockEstimate().rttUs, uint64_t(220000));
        QCOMPARE(listener.clockEstimate().oneWayUs(), uint64_t(110000));
        QCOMPARE(listener.clockEstimate().offsetUs, Offset);
        reply(Local + 200000, 22000, Offset + 4000);
        QCOMPARE(listener.clockEstimate().samples, size_t(2));
        QCOMPARE(listener.clockEstimate().rttUs, uint64_t(121000));
        QCOMPARE(listener.clockEstimate().offsetUs, Offset + 2000);
        state(Local, Anchor, Anchor + 1000, Local + 250000); // Дубликат с другой оценкой не меняет окно.
        state(Local + 1, Anchor, Anchor + 1000, Local + 260000); // Эта метка не отправлялась.
        QCOMPARE(listener.clockEstimate().samples, size_t(2));

        for (uint64_t i = 2; i <= 10; ++i) {
            const auto sent = Local + i * 200000;
            listener.tick(sent);
            if (i == 2) {
                state(sent, Anchor + 2000, Anchor + 1000, sent + 1000); // Невалидная пара не потребляет ожидающую пробу.
                QCOMPARE(listener.clockEstimate().samples, size_t(2));
            }
            reply(sent, 20000 + i * 2000, Offset + int64_t(i) * 4000);
        }
        QCOMPARE(listener.clockEstimate().samples, size_t(10));
        QCOMPARE(listener.clockEstimate().rttUs, uint64_t(31000));
        QCOMPARE(listener.clockEstimate().oneWayUs(), uint64_t(15500));
        QCOMPARE(listener.clockEstimate().offsetUs, Offset + 22000);

        constexpr auto Late = Local + 3000000;
        listener.tick(Late);
        reply(Late, ClientTtl - Work, Offset + 1000000); // Ответ ровно через 5 секунд уже просрочен.
        QCOMPARE(listener.clockEstimate().rttUs, uint64_t(31000));
        QCOMPARE(listener.clockEstimate().offsetUs, Offset + 22000);

        const auto now = Late + ClientTtl + 1000;
        state(0, 0, uint64_t(int64_t(now) + Offset), now, true);
        const auto elapsed = uint64_t(int64_t(now) + Offset + 22000 - int64_t(Anchor));
        QCOMPARE(listener.snapshot(now).position, elapsed * Rate / 1000000);
    }

    void sharedListenerOrdersBlocksAndUsesServerClock() {
        using namespace Mp3NetworkAudio;
        using Phase = Listener::Phase;
        QThreadPool pool;
        Source source(pool, Fixture, 0, Rate * 5, 0);
        QTRY_VERIFY(!source.block(5).isEmpty() || source.failed());
        QVERIFY(!source.failed());
        Target target{};
        target.group.fill(0x31); target.peer.fill(0x42); target.session = 0x53;
        constexpr uint64_t Client = 0x64, Local = 10000000, Offset = 17000000, Rtt = 40000, Generation = 3, FirstSteady = 2000000;
        const auto append = [](QByteArray& packet, uint64_t value) {
            const auto wire = qToBigEndian(value);
            packet.append(reinterpret_cast<const char*>(&wire), sizeof(wire));
        };
        const auto make = [&](Command command, uint64_t generation, uint64_t session = 0x53) {
            QByteArray packet;
            packet.append(char(command)); packet.append(char(1)); append(packet, session); append(packet, Client); append(packet, generation);
            return packet;
        };
        Sink sink;
        std::vector<std::vector<uint8_t>> sent;
        Listener listener(sink, [&](const Target& to, Bytes packet) {
            if (to.group != target.group || to.peer != target.peer) return false;
            sent.emplace_back(packet.begin(), packet.end());
            return true;
        }, [] { return Client; });
        const auto receive = [&](const Event& event) { listener.receive(event, event.received); };
        QVERIFY(listener.start(target, Local));
        QCOMPARE(sent.size(), size_t(1));
        QCOMPARE(readHeader(sent.back())->command, Hello);
        QCOMPARE(word(sent.back(), Header), Local);
        const auto block = [&](uint64_t index, uint64_t session = 0x53) {
            auto packet = make(Block, Generation, session); append(packet, index); packet.append(source.block(index));
            receive({CHAT_MP3_AUDIO, target.group, target.peer, Local + Rtt, encodedView(packet)});
        };
        block(0, 0x55); // Даже правильные группа, пир и ID клиента не разрешают другую сессию.
        block(2); block(1);
        auto state = make(State, Generation);
        state.append(char(1)); state.append(char(1));
        for (auto v : {Local, Local + Rtt / 2 + Offset, Local + Rtt / 2 + Offset, Local + Offset,
                       UINT64_C(0), Rate * 5, UINT64_C(0)}) append(state, v);
        state.append(char(1)); state.append("Song");
        receive({CHAT_MP3_CONTROL, target.group, target.peer, Local + Rtt, encodedView(state)});
        QCOMPARE(listener.snapshot(Local + 100000).position, Rate / 10);
        QCOMPARE(listener.snapshot(Local + 100000).phase, Phase::Buffering);
        QCOMPARE(sink.nextBlock(), UINT64_C(0));
        block(0);
        QCOMPARE(sink.nextBlock(), UINT64_C(3));
        block(4); block(3); block(5);
        QCOMPARE(sink.nextBlock(), UINT64_C(6));
        std::array<float, 960> pcm{};
        sink.mix(pcm.data(), 480, Local + 100000, Local + 100000, 1);
        QCOMPARE(listener.snapshot(Local + 100000).phase, Phase::Listening);
        listener.tick(Local + 200000);
        QCOMPARE(readHeader(sent.back())->command, Hello);
        QCOMPARE(word(sent.back(), Header), Local + 200000);
        QCOMPARE(readHeader(sent.back())->generation, UINT64_C(0));
        QCOMPARE(word(sent.back(), Header + 8), UINT64_C(0));
        listener.tick(Local + FirstSteady);
        QCOMPARE(readHeader(sent.back())->command, Hello);
        QCOMPARE(readHeader(sent.back())->generation, Generation);
        QCOMPARE(word(sent.back(), Header + 8), UINT64_C(6));
        const auto tx = Local + FirstSteady + Rtt / 2 + Offset;
        const auto received = Local + FirstSteady + Rtt;
        const auto nextState = [&](uint64_t scheduledUs, uint8_t flags) {
            auto next = make(State, Generation + 1);
            next.append(char(1)); next.append(char(1));
            for (auto v : {Local + FirstSteady, tx, tx, scheduledUs, UINT64_C(0), Rate * 5, UINT64_C(0)}) append(next, v);
            next.append(char(flags)); next.append("Scheduled");
            receive({CHAT_MP3_CONTROL, target.group, target.peer, received, encodedView(next)});
        };
        nextState(tx + ScheduledStartUs, ResetBuffer); // Старый формат запрещает будущий anchor.
        QCOMPARE(listener.snapshot(received).generation, Generation);
        nextState(tx + MaxFutureStartUs + 1, ResetBuffer | ScheduledStart);
        QCOMPARE(listener.snapshot(received).generation, Generation);
        nextState(tx + ScheduledStartUs, ResetBuffer | ScheduledStart);
        QCOMPARE(listener.snapshot(received).generation, Generation + 1);
        QCOMPARE(listener.snapshot(received).position, UINT64_C(0));
        QCOMPARE(listener.snapshot(received).phase, Phase::Buffering);
        listener.tick(Local + 3000000);
        QCOMPARE(word(sent.back(), Header), Local + 3000000);
        QCOMPARE(readHeader(sent.back())->generation, UINT64_C(0));
        listener.tick(Local + 4000000);
        QCOMPARE(word(sent.back(), Header), Local + 4000000);
        QCOMPARE(readHeader(sent.back())->generation, Generation + 1);
        listener.tick(received + PresenceTtl);
        QCOMPARE(readHeader(sent.back())->command, Leave);
        QCOMPARE(listener.snapshot(received + PresenceTtl).phase, Phase::Reconnecting);
        QVERIFY(listener.active());
        listener.close();
        QCOMPARE(listener.snapshot(received + PresenceTtl).phase, Phase::Disconnected);
        QVERIFY(!listener.active());
    }

    void sharedListenerConfirmsRestartAndWaitsForChosenServer() {
        using namespace Mp3NetworkAudio;
        using Phase = Listener::Phase;
        QThreadPool pool;
        Source source(pool, Fixture, 0, Rate * 5, 0);
        QTRY_VERIFY(!source.block(5).isEmpty() || source.failed());
        QVERIFY(!source.failed());
        Target target{}; target.group.fill(0x31); target.peer.fill(0x42); target.session = 0x53;
        constexpr uint64_t Restarted = 0x54, AfterTimeout = 0x55, Local = 10000000, Rtt = 40000, Offset = 17000000;
        const auto append = [](QByteArray& packet, uint64_t value) {
            const auto wire = qToBigEndian(value);
            packet.append(reinterpret_cast<const char*>(&wire), sizeof(wire));
        };
        std::vector<std::vector<uint8_t>> sent;
        uint64_t nextClient = 0x64;
        Sink sink;
        Listener listener(sink, [&](const Target& to, Bytes packet) {
            const auto header = readHeader(packet);
            if (!header || to.group != target.group || to.peer != target.peer || to.session != header->host) return false;
            sent.emplace_back(packet.begin(), packet.end());
            return true;
        }, [&] { return nextClient++; });
        const auto deliver = [&](chat_mp3_lane lane, const QByteArray& p, uint64_t received, uint64_t now) {
            listener.receive({lane, target.group, target.peer, received, encodedView(p)}, now);
        };
        const auto packet = [&](Command command, uint64_t host, uint64_t client, uint64_t generation) {
            QByteArray p; p.append(char(command)); p.append(char(1)); append(p, host); append(p, client); append(p, generation);
            return p;
        };
        const auto presence = [&](uint64_t host, uint64_t received, uint64_t now) {
            QByteArray p; append(p, host); deliver(CHAT_MP3_PRESENCE, p, received, now);
        };
        const auto state = [&](uint64_t host, uint64_t client, uint64_t generation, uint64_t echo, uint64_t received, uint64_t tx,
                               uint64_t start, bool playing) {
            auto p = packet(State, host, client, generation);
            p.append(char(playing)); p.append(char(1));
            for (auto v : {echo, tx, tx, tx, start, Rate * 5, UINT64_C(0)}) append(p, v);
            p.append(char(ResetBuffer)); p.append("Track");
            deliver(CHAT_MP3_CONTROL, p, received, received);
        };
        const auto block = [&](uint64_t host, uint64_t client, uint64_t generation, uint64_t index, uint64_t received) {
            auto p = packet(Block, host, client, generation); append(p, index); p.append(source.block(index));
            deliver(CHAT_MP3_AUDIO, p, received, received);
        };

        QVERIFY(listener.start(target, Local));
        QCOMPARE(readHeader(sent.back())->client, uint64_t(0x64));
        state(target.session, 0x64, 42, Local, Local + Rtt, Local + Rtt / 2 + Offset, 0, true);
        QCOMPARE(listener.clockEstimate().offsetUs, int64_t(Offset));
        for (unsigned index = 0; index < 6; ++index) block(target.session, 0x64, 42, index, Local + Rtt);
        std::array<float, 960> pcm{};
        sink.mix(pcm.data(), 480, Local + Rtt, Local + Rtt, 1);
        QCOMPARE(listener.snapshot(Local + Rtt).phase, Phase::Listening);

        constexpr auto Restart = Local + 100000;
        QByteArray foreign; append(foreign, Restarted);
        Address other = target.peer; other[0] ^= 1;
        listener.receive({CHAT_MP3_PRESENCE, target.group, other, Restart, encodedView(foreign)}, Restart);
        listener.receive({CHAT_MP3_PRESENCE, other, target.peer, Restart, encodedView(foreign)}, Restart);
        presence(Restarted, Restart, Restart + PresenceTtl); // Просроченное событие из очереди.
        QCOMPARE(sent.size(), size_t(1));
        presence(Restarted, Restart - 5000, Restart);
        QCOMPARE(sent.size(), size_t(2));
        QCOMPARE(readHeader(sent.back())->host, Restarted);
        QCOMPARE(readHeader(sent.back())->client, uint64_t(0x65));
        QCOMPARE(word(sent.back(), Header), Restart); // Время Hello, а не время приёма объявления.
        presence(Restarted, Restart + 1000, Restart + 1000);
        QCOMPARE(sent.size(), size_t(2)); // Повторное объявление не сбрасывает проверку.
        state(Restarted, 0x65, 1, Restart - 1, Restart + Rtt, 2000000, Rate, true);
        QCOMPARE(listener.snapshot(Restart + Rtt).session, target.session);
        QCOMPARE(listener.snapshot(Restart + Rtt).phase, Phase::Listening);
        QCOMPARE(sink.playingGeneration(), uint64_t(42));

        for (const auto i : {2, 1, 0, 3, 4, 5}) block(Restarted, 0x65, 1, i, Restart + Rtt);
        state(Restarted, 0x65, 1, Restart, Restart + Rtt, 2000000, Rate, true); // Новые часы и меньшее поколение допустимы.
        const auto resumed = listener.snapshot(Restart + Rtt);
        QCOMPARE(resumed.session, Restarted); QCOMPARE(resumed.generation, uint64_t(1));
        QCOMPARE(listener.clockEstimate().samples, size_t(1));
        QCOMPARE(listener.clockEstimate().offsetUs, int64_t(2000000) - int64_t(Restart + Rtt / 2));
        QCOMPARE(resumed.phase, Phase::Buffering);
        QCOMPARE(resumed.position, Rate + Rate * Rtt / 2000000);
        QCOMPARE(sink.nextBlock(), uint64_t(6));
        QCOMPARE(readHeader(sent.back())->command, Leave);
        QCOMPARE(readHeader(sent.back())->host, target.session);
        pcm.fill(0);
        sink.mix(pcm.data(), 480, Restart + Rtt, Restart + Rtt, 1);
        QCOMPARE(listener.snapshot(Restart + Rtt).phase, Phase::Listening);

        presence(target.session, Restart + Rtt + 1000, Restart + Rtt + 1000); // Запоздалое объявление не возвращает предыдущую сессию.
        state(target.session, 0x64, 99, Restart + Rtt + 1000, Restart + 2 * Rtt, 2000000 + Rtt, 0, false);
        QCOMPARE(listener.snapshot(Restart + 2 * Rtt).session, Restarted);
        constexpr auto SecondProbe = Restart + 200000;
        listener.tick(SecondProbe); // Продолжается график, начатый до подтверждения новой сессии.
        QCOMPARE(readHeader(sent.back())->host, Restarted);
        QCOMPARE(word(sent.back(), Header), SecondProbe);
        state(Restarted, 0x65, 1, SecondProbe, SecondProbe + Rtt, 2200000, Rate, true);
        QCOMPARE(listener.clockEstimate().samples, size_t(2));
        QCOMPARE(listener.clockEstimate().offsetUs, int64_t(2000000) - int64_t(Restart + Rtt / 2));
        constexpr auto Timeout = SecondProbe + Rtt + PresenceTtl;
        listener.tick(Timeout);
        QVERIFY(listener.active());
        QCOMPARE(listener.snapshot(Timeout).phase, Phase::Reconnecting);
        QCOMPARE(listener.clockEstimate().samples, size_t(0));
        constexpr auto Back = Timeout + PresenceTtl;
        listener.tick(Back);
        presence(AfterTimeout, Back, Back);
        const auto backClient = readHeader(sent.back())->client;
        QCOMPARE(readHeader(sent.back())->host, AfterTimeout);
        state(AfterTimeout, backClient, 1, Back, Back + Rtt, 3000000, Rate * 2, false);
        QCOMPARE(listener.snapshot(Back + Rtt).phase, Phase::Paused);
        QCOMPARE(listener.snapshot(Back + Rtt).position, Rate * 2);

        listener.tick(Back + Rtt + PresenceTtl);
        QCOMPARE(listener.snapshot(Back + Rtt + PresenceTtl).phase, Phase::Reconnecting);
        constexpr auto Again = Back + Rtt + PresenceTtl + 1000;
        presence(AfterTimeout, Again, Again); // Та же сессия снова доступна после потери связи.
        const auto retryClient = readHeader(sent.back())->client;
        QVERIFY(retryClient != backClient);
        listener.close();
        QCOMPARE(readHeader(sent.back())->command, Leave);
        const auto sentCount = sent.size();
        state(AfterTimeout, retryClient, 2, Again, Again + Rtt, 4000000, 0, true);
        presence(AfterTimeout, Again + Rtt, Again + Rtt);
        listener.tick(Again + Rtt + 2000000);
        QCOMPARE(sent.size(), sentCount);
        QCOMPARE(listener.snapshot(Again + Rtt).phase, Phase::Disconnected);
    }

    void analyzerListenerReadsMutedPcm() {
        using namespace Mp3NetworkAudio;
        QThreadPool pool;
        Source source(pool, Fixture, 0, Rate * 5, 0);
        QTRY_VERIFY(!source.block(2).isEmpty() || source.failed());
        QVERIFY(!source.failed());
        constexpr int64_t At = 1500000;
        Sink sink;
        sink.setVolume(0);
        struct Stats { int64_t first = 0; unsigned frames = 0; float peak = 0; } stats;
        sink.observeMusic({&stats, [](void* p, const float* pcm, unsigned n, int64_t t, uint64_t, bool lost) noexcept {
            auto& out = *static_cast<Stats*>(p);
            if (lost) return;
            if (!out.frames) out.first = t;
            out.frames += n;
            for (unsigned i = 0; i < 2*n; ++i) out.peak = std::max(out.peak, std::abs(pcm[i]));
        }});
        sink.begin({1, 0, Rate * 5, At, PreSkip, true}, 0);
        QVERIFY(sink.push(1, 0, encodedView(source.block(0))));
        std::array<float, 960> pcm{};
        for (auto dt : {-5000, 5000, 15000, 25000}) sink.mix(pcm.data(), 480, At + dt, At + dt, 1, nullptr, At + dt);
        QCOMPARE(stats.first, At);
        QCOMPARE(stats.frames, 1680u);
        QVERIFY(stats.peak > 0);
        QVERIFY(std::all_of(pcm.begin(), pcm.end(), [](float v) { return v == 0.f; }));
        sink.observeMusic({});
        sink.mix(pcm.data(), 480, At + 35000, At + 35000, 1, nullptr, At + 35000);
        QCOMPARE(stats.frames, 1680u);
    }

    void scheduledClientStartsOnPresentationWithOneBlock() {
        using namespace Mp3NetworkAudio;
        QThreadPool pool;
        Source source(pool, Fixture, 0, Rate * 5, 0);
        QTRY_VERIFY(!source.block(2).isEmpty() || source.failed());
        QVERIFY(!source.failed());
        constexpr int64_t At = 1500000;
        constexpr unsigned Chunk = 480;
        Sink sink, late;
        sink.spectrum().setEnabled(true);
        sink.begin({1, 0, Rate * 5, At, PreSkip, true}, 0);
        QVERIFY(sink.push(1, 0, encodedView(source.block(0))));
        std::array<float, Chunk * 2> pcm{};
        // Используем только физическое время, а не время вызова callback. До границы весь блок тих.
        sink.mix(pcm.data(), Chunk, At + 300000, At - 15000, 1, nullptr, At - 15000);
        QCOMPARE(sink.playingGeneration(), uint64_t(0));
        sink.mix(pcm.data(), Chunk, At + 300000, At - 5000, 1, nullptr, At - 5000);
        QCOMPARE(sink.playingGeneration(), uint64_t(1));
        const auto first = sink.activation();
        QCOMPARE(first.frame, uint64_t(0)); QCOMPARE(first.lateUs, uint64_t(0)); QCOMPARE(first.reserveMs, 50u);
        QVERIFY(!first.fadeIn);
        QVERIFY(std::all_of(pcm.begin(), pcm.begin() + Chunk, [](float v) { return v == 0.f; }));
        Mp3SpectrumTap::Window spectrum;
        QCOMPARE(sink.readSpectrum(At + 5000, spectrum), Mp3SpectrumTap::Status::Waiting); // FFT не задерживает звук.

        late.begin({10, 0, Rate * 5, At, PreSkip, true}, 0);
        late.mix(pcm.data(), Chunk, At, At, 1);
        QCOMPARE(late.playingGeneration(), uint64_t(0));
        QVERIFY(late.push(10, 0, encodedView(source.block(0))));
        late.mix(pcm.data(), Chunk, At + 20000, At + 20000, 1);
        QCOMPARE(late.activation().frame, Rate / 50);
        QCOMPARE(late.activation().lateUs, uint64_t(20000));
        QVERIFY(late.activation().fadeIn);

        // Пока данных нет, звучит старый трек. Одного блока хватает для переключения с запасом 50 мс.
        const auto replacement = At + 5000;
        sink.begin({2, 0, Rate * 5, replacement, PreSkip, true}, 0);
        sink.mix(pcm.data(), Chunk, replacement, replacement, 1);
        QCOMPARE(sink.playingGeneration(), uint64_t(1));
        QVERIFY(sink.push(2, 0, encodedView(source.block(0))));
        sink.mix(pcm.data(), Chunk, replacement + 10000, replacement + 10000, 1);
        QCOMPARE(sink.playingGeneration(), uint64_t(2));
        QCOMPARE(sink.activation().reserveMs, 50u);

        Sink shortTrack;
        shortTrack.begin({20, 0, Rate / 80, At, PreSkip, true}, 0);
        QVERIFY(shortTrack.push(20, 0, encodedView(source.block(0))));
        shortTrack.mix(pcm.data(), Chunk, At, At, 1);
        QCOMPARE(shortTrack.activation().frame, UINT64_C(0));
        QCOMPARE(shortTrack.activation().generation, UINT64_C(20));
    }

    void networkResumeNeedsExactlyFiftyMillisecondsOfReserve() {
        using namespace Mp3NetworkAudio;
        QThreadPool pool;
        constexpr uint64_t Origin = Rate * 2, End = Rate * 5;
        constexpr int64_t At = 1500000, Boundary = At + 33500;
        constexpr unsigned Chunk = 480;
        Source source(pool, Fixture, Origin, End, 0);
        QTRY_VERIFY(!source.block(1).isEmpty() || source.failed());
        QVERIFY(!source.failed());
        Sink exact, shortByFrame;
        for (auto* sink : {&exact, &shortByFrame}) {
            sink->begin({1, Origin, End, At, PreSkip}, 0);
            QVERIFY(sink->push(1, 0, encodedView(source.block(0))));
        }
        // Из 100 мс первого блока вычитаем 6,5 мс Opus, 10 мс вывода и 50 мс запаса.
        std::array<float, Chunk * 2> pcm{};
        exact.mix(pcm.data(), Chunk, Boundary, Boundary, 1);
        QCOMPARE(exact.activation().frame, Origin + 1608);
        QCOMPARE(exact.activation().reserveMs, 50u);

        shortByFrame.mix(pcm.data(), Chunk, Boundary + 21, Boundary + 21, 1); // Цель сдвигается на один PCM-кадр.
        QVERIFY(!shortByFrame.ready(1));
        QVERIFY(shortByFrame.push(1, 1, encodedView(source.block(1))));
        shortByFrame.mix(pcm.data(), Chunk, Boundary + 10000, Boundary + 10000, 1);
        QVERIFY(shortByFrame.ready(1));
        QCOMPARE(shortByFrame.activation().reserveMs, 50u);
    }

    void networkStartsWithFullIntroAndKeepsOutgoingFade() {
        using namespace Mp3NetworkAudio;
        QThreadPool pool;
        Source source(pool, Fixture, 0, Rate * 5, 0);
        QTRY_VERIFY(!source.block(5).isEmpty() || source.failed());
        QVERIFY(!source.failed());
        constexpr unsigned Chunk = 480, TailFrames = 2 * FadeFrames / 3;
        constexpr int64_t At = 1500000, Period = Chunk * 1000000 / Rate;
        static_assert(PreSkip + Chunk <= OpusFrames);
        const auto first = source.block(0);
        QVERIFY(first.size() > 2);
        const auto size = qFromBigEndian<quint16>(first.constData());
        QVERIFY(size > 0 && size <= first.size() - 2);
        std::unique_ptr<opus_codec_decoder_t, decltype(&opus_codec_decoder_destroy)> decoder{
            opus_codec_decoder_create(Rate, 2), opus_codec_decoder_destroy};
        QVERIFY(decoder);
        std::array<int16_t, OpusFrames * 2> decoded;
        QCOMPARE(opus_codec_decode(decoder.get(), encodedView(first).data() + 2, size, decoded.data(), OpusFrames), int(OpusFrames));

        const auto intro = [&](unsigned sample) { return decoded[2 * PreSkip + sample] / 32768.f; };
        Sink old, mixed, resumed;
        const auto feed = [&](Sink& sink, uint64_t generation, uint64_t origin, int64_t at, bool scheduled = false) {
            sink.begin({generation, origin, Rate * 5, at, PreSkip, scheduled}, 0);
            for (unsigned i = 0; i < 6; ++i) if (!sink.push(generation, i, encodedView(source.block(i)))) return false;
            return true;
        };
        for (auto* sink : {&old, &mixed, &resumed}) sink->setVolume(1.f);
        QVERIFY(feed(old, 1, 0, At)); QVERIFY(feed(mixed, 1, 0, At));
        std::array<float, Chunk * 2> oldPcm{}, heard{};
        old.mix(oldPcm.data(), Chunk, At, At, 1);
        mixed.mix(heard.data(), Chunk, At, At, 1);
        QVERIFY(!mixed.activation().fadeIn);
        QVERIFY(std::any_of(heard.cbegin(), heard.cend(), [](float v) { return v != 0.f; }));
        for (unsigned k = 0; k < heard.size(); ++k) QCOMPARE(heard[k], intro(k));

        QVERIFY(feed(mixed, 2, 0, At + Period, true));
        oldPcm.fill(0); heard.fill(0);
        old.mix(oldPcm.data(), Chunk, At + Period, At + Period, 1);
        mixed.mix(heard.data(), Chunk, At + Period, At + Period, 1);
        QCOMPARE(mixed.playingGeneration(), uint64_t(2));
        QVERIFY(!mixed.activation().fadeIn);
        QVERIFY(std::any_of(oldPcm.cbegin(), oldPcm.cend(), [](float v) { return v != 0.f; }));
        for (unsigned k = 0; k < heard.size(); ++k) {
            const auto tail = oldPcm[k] * mp3LogGain(1.f - float(k / 2) / TailFrames);
            QVERIFY(std::abs(heard[k] - std::clamp(intro(k) + tail, -1.f, 1.f)) < 1e-6f);
        }

        QVERIFY(feed(resumed, 3, Rate, At));
        heard.fill(0);
        resumed.mix(heard.data(), Chunk, At, At, 1);
        QCOMPARE(resumed.playingGeneration(), uint64_t(3));
        QVERIFY(resumed.activation().fadeIn);
        for (unsigned k = 0; k < heard.size(); ++k) QVERIFY(std::abs(heard[k] - intro(k) * mp3LogGain(float(k / 2) / FadeFrames)) < 1e-6f);
    }

    void networkOutputCanReprimeFromRetainedPcm() {
        using namespace Mp3NetworkAudio;
        QThreadPool pool;
        Source source(pool, Fixture, 0, Rate * 5, 0);
        QTRY_VERIFY(!source.block(14).isEmpty() || source.failed());
        QVERIFY(!source.failed());
        Sink sink(Rate);
        sink.begin({1, 0, Rate * 5, 0, PreSkip}, 0);
        for (unsigned index = 0; index <= 14; ++index) QVERIFY(sink.push(1, index, encodedView(source.block(index))));
        std::array<float, 960> out{};
        for (int i = 0; i < 80; ++i) sink.mix(out.data(), 480, i * 10000, i * 10000, 1);
        QVERIFY(sink.ready(1));
        const auto next = sink.nextBlock();
        sink.reprime();
        QVERIFY(!sink.ready(1));
        sink.mix(out.data(), 480, 600000, 600000, 2);
        QVERIFY(sink.ready(1));
        QCOMPARE(sink.nextBlock(), next); // Поправка устройства не сбрасывает Opus и сетевой ACK.
    }

    void networkBufferKeepsOldAudioUntilReserveIsReady() {
        using namespace Mp3NetworkAudio;
        QThreadPool pool;
        Source source(pool, Fixture, 0, Rate * 5, 0);
        QTRY_VERIFY(!source.block(8).isEmpty() || source.failed());
        QVERIFY(!source.failed());
        Sink sink;
        auto& tap = sink.spectrum();
        tap.setEnabled(true);
        using Status = Mp3SpectrumTap::Status;
        Mp3SpectrumTap::Window captured;
        constexpr unsigned Frames = 960;
        constexpr unsigned Mid = Mp3SpectrumTap::Radius;
        constexpr int64_t First = 1000000, Period = 20000;
        std::array<float, Frames * 2> pcm{};
        const auto mix = [&](int64_t now) { sink.mix(pcm.data(), Frames, now, First + now, 1); };
        const auto read = [&](int64_t now) { return sink.readSpectrum(First + now + Period, captured); };
        const auto energy = [&] {
            double result = 0;
            for (float sample : pcm) result += sample * sample;
            return result;
        };
        const auto feed = [&](uint64_t gen, uint64_t index) { return sink.push(gen, index, encodedView(source.block(index))); };
        sink.begin({1, 0, Rate * 5, 0, PreSkip}, 0);
        mix(0);
        QCOMPARE(energy(), 0.0);
        QCOMPARE(read(0), Status::Idle);
        QCOMPARE(sink.playingGeneration(), uint64_t(0));
        for (unsigned i = 0; i <= 8; ++i) QVERIFY(feed(1, i));
        uint32_t firstEpoch = 0;
        for (unsigned i = 0; i < 10; ++i) {
            // На входе есть другая дорожка. В захвате остаётся только музыка до регулятора громкости.
            pcm.fill(0.125f);
            mix(i * Period);
            QCOMPARE(read(i * Period), Status::Ready);
            firstEpoch = captured.epoch;
            for (unsigned f = 0; f < Frames; ++f)
                for (unsigned ch = 0; ch < 2; ++ch)
                    QVERIFY(std::abs(captured.pcm[2 * (Mid - Frames + f) + ch] * mp3VolumeGain(70) - (pcm[2 * f + ch] - 0.125f)) < 1e-6f);
        }
        QVERIFY(energy() > 0);
        QCOMPARE(sink.playingGeneration(), uint64_t(1));

        sink.begin({2, 0, Rate * 5, 200000, PreSkip}, 0);
        pcm.fill(0);
        mix(200000);
        QVERIFY(energy() > 0); // Старый блок остался в микшере, новый ещё не стартовал.
        QCOMPARE(sink.playingGeneration(), uint64_t(1));
        QCOMPARE(read(200000), Status::Ready);
        QCOMPARE(captured.epoch, firstEpoch);
        QVERIFY(feed(2, 0));
        mix(220000);
        QCOMPARE(sink.playingGeneration(), uint64_t(2));
        QCOMPARE(read(220000), Status::Waiting); // Звук уже переключился, но полного окна спектра ещё нет.
        for (unsigned i = 1; i <= 8; ++i) QVERIFY(feed(2, i));
        for (unsigned i = 0; i < 9; ++i) {
            mix(240000 + i * Period);
            QCOMPARE(read(240000 + i * Period), Status::Ready);
            QVERIFY(captured.epoch != firstEpoch);
        }
        QVERIFY(!sink.idle());
        QCOMPARE(sink.playingGeneration(), uint64_t(2));
        sink.stop();
        for (unsigned i = 0; i < 10; ++i) {
            mix(420000 + i * Period);
        }
        QVERIFY(sink.idle());
    }

    void networkCrossfadeUsesThreeEqualPhases() {
        using namespace Mp3NetworkAudio;
        QThreadPool pool;
        Source first(pool, Fixture, 0, Rate * 5, 0);
        Source second(pool, QFileInfo(Fixture).dir().filePath("call_busy.mp3"), 0, Rate * 5, 0);
        QTRY_VERIFY((!first.block(9).isEmpty() && !second.block(9).isEmpty()) || first.failed() || second.failed());
        QVERIFY(!first.failed() && !second.failed());
        Sink oldReference, newReference, mixed;
        const auto begin = [](Sink& sink, Source& source, uint64_t generation) {
            sink.begin({generation, 0, Rate * 5, 0, PreSkip}, 0);
            for (unsigned index = 0; index <= 9; ++index) if (!sink.push(generation, index, encodedView(source.block(index)))) return false;
            return true;
        };
        for (auto* sink : {&oldReference, &newReference, &mixed}) sink->setVolume(1.f);
        QVERIFY(begin(oldReference, first, 1));
        QVERIFY(begin(newReference, second, 2));
        QVERIFY(begin(mixed, first, 1));

        constexpr unsigned Chunk = 480, Third = FadeFrames / 3;
        constexpr int64_t Origin = 1000000, Period = Chunk * 1000000 / Rate;
        std::array<float, 2 * Chunk> oldPcm, newPcm, heard;
        const auto mix = [&](int64_t time) {
            oldPcm.fill(0); newPcm.fill(0); heard.fill(0);
            oldReference.mix(oldPcm.data(), Chunk, time, Origin + time, 1);
            newReference.mix(newPcm.data(), Chunk, time, Origin + time, 1);
            mixed.mix(heard.data(), Chunk, time, Origin + time, 1);
        };
        for (int i = 0; i < 20; ++i) mix(i * Period);
        QVERIFY(begin(mixed, second, 2));
        std::array<double, 3> energy{};
        for (unsigned offset = 0; offset < FadeFrames; offset += Chunk) {
            mix(20 * Period + offset / Chunk * Period);
            for (unsigned i = 0; i < Chunk; ++i) {
                const auto t = offset + i;
                const auto oldGain = mp3LogGain(1.f - float(t) / (2 * Third));
                const auto newGain = mp3LogGain((float(t) - Third) / (2 * Third));
                for (unsigned ch = 0; ch < 2; ++ch) {
                    const auto k = 2 * i + ch;
                    const float expected = oldPcm[k] * oldGain + newPcm[k] * newGain;
                    QVERIFY(std::abs(heard[k] - expected) < 1e-6f);
                    energy[t / Third] += expected * expected;
                }
            }
        }
        for (double phaseEnergy : energy) QVERIFY(phaseEnergy > 1e-6);
        const auto settledAt = 20 * Period + FadeFrames / Chunk * Period;
        mix(settledAt);
        QVERIFY(heard == newPcm);

        // Рестарт в первой трети не должен затушить всё: поток, который только готовился вступить, ещё не слышен.
        QVERIFY(begin(mixed, first, 3));
        mix(settledAt + Period);
        QVERIFY(begin(mixed, first, 4));
        mix(settledAt + 2 * Period);
        const float carry = mp3LogGain(1.f - float(Chunk) / (2 * Third));
        for (unsigned i = 0; i < Chunk; ++i) {
            const float gain = carry * mp3LogGain(1.f - float(i) / (2 * Third));
            for (unsigned ch = 0; ch < 2; ++ch) QVERIFY(std::abs(heard[2 * i + ch] - newPcm[2 * i + ch] * gain) < 1e-6f);
        }
    }

    void networkVolumeSlewAffectsAudioButNotSpectrum() {
        using namespace Mp3NetworkAudio;
        QThreadPool pool;
        Source source(pool, Fixture, 0, Rate * 5, 0);
        QTRY_VERIFY(!source.block(12).isEmpty() || source.failed());
        QVERIFY(!source.failed());
        Sink reference, slewed, metered;
        reference.setVolume(1.f); slewed.setVolume(0.f);
        metered.setVolume(0.f);
        slewed.spectrum().setEnabled(true);
        for (auto* sink : {&reference, &slewed, &metered}) {
            sink->begin({1, 0, Rate * 5, 0, PreSkip}, 0);
            for (unsigned index = 0; index <= 12; ++index) QVERIFY(sink->push(1, index, encodedView(source.block(index))));
        }

        constexpr unsigned Chunk = 960;
        constexpr unsigned FullScale = Rate * Mp3VolumeSlew::FullScaleMs / 1000;
        constexpr int64_t Origin = 1000000, Period = Chunk * 1000000 / Rate;
        constexpr auto Mid = Mp3SpectrumTap::Radius;
        Mp3SpectrumTap::Window predicted;
        std::array<float, 2 * Chunk> plain, output, muted{};
        bool peakSeen = false;
        const auto mix = [&](int64_t time) {
            plain.fill(0); output.fill(0);
            reference.mix(plain.data(), Chunk, time, Origin + time, 1);
            slewed.mix(output.data(), Chunk, time, Origin + time, 1);
            StereoPeaks peaks, expected;
            metered.mix(muted.data(), Chunk, time, Origin + time, 1, &peaks);
            for (unsigned i = 0; i < Chunk; ++i) {
                expected.left = std::max(expected.left, std::abs(plain[2 * i]));
                expected.right = std::max(expected.right, std::abs(plain[2 * i + 1]));
            }
            QCOMPARE(peaks.left, expected.left);
            QCOMPARE(peaks.right, expected.right);
            peakSeen = peakSeen || peaks.left > 0 || peaks.right > 0;
            QVERIFY(std::all_of(muted.begin(), muted.end(), [](float value) { return value == 0.f; }));
        };
        for (int i = 0; i < 10; ++i) mix(i * Period);
        QVERIFY(peakSeen);
        int64_t time = 10 * Period;
        QCOMPARE(slewed.readSpectrum(Origin + time, predicted), Mp3SpectrumTap::Status::Ready);
        const auto revision = predicted.revision;
        for (bool rising : {true, false}) {
            slewed.setVolume(rising ? 1.f : 0.f);
            double referenceEnergy = 0;
            for (unsigned offset = 0; offset < FullScale + Chunk; offset += Chunk, time += Period) {
                QCOMPARE(slewed.readSpectrum(Origin + time, predicted), Mp3SpectrumTap::Status::Ready);
                QCOMPARE(predicted.revision, revision);
                mix(time);
                for (unsigned i = 0; i < Chunk; ++i) {
                    const float progress = float(std::min(offset + i, FullScale)) / FullScale;
                    const float gain = mp3LogGain(rising ? progress : 1.f - progress);
                    for (unsigned ch = 0; ch < 2; ++ch) {
                        const auto i2 = 2 * i + ch;
                        referenceEnergy += double(plain[i2]) * plain[i2];
                        QVERIFY(std::abs(output[i2] - plain[i2] * gain) < 1e-6f);
                        QVERIFY(std::abs(plain[i2] - predicted.pcm[2 * Mid + i2]) < 1e-6f);
                    }
                }
                QCOMPARE(slewed.readSpectrum(Origin + time + Period, predicted), Mp3SpectrumTap::Status::Ready);
                for (unsigned i = 0; i < 2 * Chunk; ++i) QVERIFY(std::abs(plain[i] - predicted.pcm[2 * (Mid - Chunk) + i]) < 1e-6f);
            }
            QVERIFY(referenceEnergy > 1e-3);
        }
    }

    void remotePlaylistUsesStableTrackIds() {
        QTemporaryDir directory; QVERIFY(directory.isValid());
        Mp3PlaylistStore store(directory.path(), GroupA);
        const auto tracks = populate(store, {makeTrack(directory.path(), "one.mp3"), makeTrack(directory.path(), "two.mp3")});
        QCOMPARE(tracks.size(), 2);
        Mp3PlayerWindow player;
        player.showGroup(directory.path(), GroupA, "One");
        const auto initial = player.remoteState(0);
        const auto list = initial.value("tracks").toArray();
        QCOMPARE(list.size(), 2);
        QCOMPARE(list[0].toObject().value("name").toString(), QString("one.mp3"));
        QVERIFY(!list[0].toObject().contains("path"));
        QVERIFY(player.remoteCommand({{"op", "play"}, {"id", tracks[1].id}}));
        QCOMPARE(player.remoteState(0).value("active").toString(), tracks[1].id);
        QVERIFY(player.remoteCommand({{"op", "volume"}, {"value", 31}}));
        QCOMPARE(player.remoteState(0).value("volume").toInt(), 31);
        const QJsonObject move{{"op", "move"}, {"id", tracks[1].id}, {"before", tracks[0].id}, {"revision", initial.value("revision")}};
        QVERIFY(player.remoteCommand(move));
        const auto moved = player.remoteState(0);
        QVERIFY(moved.value("revision") != initial.value("revision"));
        QCOMPARE(moved.value("tracks").toArray()[0].toObject().value("id").toString(), tracks[1].id);
        QVERIFY(!player.remoteCommand(move)); // Перестановка, отправленная для устаревшего списка.
        QVERIFY(player.remoteCommand({{"op", "move"}, {"id", tracks[1].id}, {"before", ""}, {"revision", moved.value("revision")}}));
        QCOMPARE(player.remoteState(0).value("tracks").toArray()[1].toObject().value("id").toString(), tracks[1].id);
        QVERIFY(!player.remoteCommand({{"op", "remove"}, {"id", tracks[0].id}}));
        QCOMPARE(player.remoteState(0).value("count").toInt(), 2);
    }

    void playbackModeCyclesAndSyncsWithRemote() {
        QTemporaryDir directory; QVERIFY(directory.isValid());
        Mp3PlayerWindow player;
        player.showGroup(directory.path(), GroupA, "One");
        auto* button = player.findChild<QToolButton*>("mp3Mode"); QVERIFY(button && button->isEnabled());
        const QStringList labels{"Play one track", "Repeat track", "Repeat playlist", "Shuffle playlist on repeat"};
        const auto mode = [&] { return player.remoteState(0).value("mode").toInt(-1); };
        for (int i = 0; i < labels.size(); ++i) {
            QCOMPARE(mode(), i); QCOMPARE(button->accessibleName(), labels[i]); button->click();
        }
        QCOMPARE(mode(), 0);
        QVERIFY(!player.remoteCommand({{"op", "mode"}, {"value", 4}}));
        QVERIFY(!player.remoteCommand({{"op", "mode"}, {"value", 1.5}}));
        QCOMPARE(mode(), 0);
        QVERIFY(player.remoteCommand({{"op", "mode"}, {"value", 3}}));
        QCOMPARE(mode(), 3); QCOMPARE(button->accessibleName(), labels[3]);
    }

    void playbackModeKeysSelectDirectly() {
        QTemporaryDir directory; QVERIFY(directory.isValid());
        Mp3PlayerWindow player;
        player.showGroup(directory.path(), GroupA, "One");
        auto* list = player.findChild<QListWidget*>("mp3Playlist"); QVERIFY(list);
        auto* button = player.findChild<QToolButton*>("mp3Mode"); QVERIFY(button);
        QTRY_VERIFY(list->hasFocus());
        const QStringList labels{"Play one track", "Repeat track", "Repeat playlist", "Shuffle playlist on repeat"};
        const auto mode = [&] { return player.remoteState(0).value("mode").toInt(-1); };
        for (int i = 3; i >= 0; --i) {
            QTest::keyClick(list, Qt::Key(Qt::Key_1 + i));
            QCOMPARE(mode(), i); QCOMPARE(button->accessibleName(), labels[i]);
        }
        QTest::keyClick(list, Qt::Key_4, Qt::ControlModifier);
        QCOMPARE(mode(), 0);
        QTest::keyClick(list, Qt::Key_3, Qt::KeypadModifier);
        QCOMPARE(mode(), 2);
        QVERIFY(list->hasFocus());
    }

    void playbackModeSurvivesReopeningEvenWithoutTracks() {
        QTemporaryDir directory; QVERIFY(directory.isValid());
        const auto mode = [](const Mp3PlayerWindow& player) { return player.remoteState(0).value("mode").toInt(-1); };
        {
            Mp3PlayerWindow player;
            player.showGroup(directory.path(), GroupA, "One");
            auto* button = player.findChild<QToolButton*>("mp3Mode"); QVERIFY(button);
            button->click(); QCOMPARE(mode(player), 1);
            player.showGroup(directory.path(), GroupB, "Two"); QCOMPARE(mode(player), 0);
            QVERIFY(player.remoteCommand({{"op", "mode"}, {"value", 3}}));
            player.showGroup(directory.path(), GroupA, "One"); QCOMPARE(mode(player), 1);
            button->click(); QCOMPARE(mode(player), 2);
        }
        {
            Mp3PlayerWindow player;
            player.showGroup(directory.path(), GroupA, "One"); QCOMPARE(mode(player), 2);
            auto* button = player.findChild<QToolButton*>("mp3Mode"); QVERIFY(button);
            QCOMPARE(button->accessibleName(), QString("Repeat playlist"));
            player.showGroup(directory.path(), GroupB, "Two"); QCOMPARE(mode(player), 3);
            QCOMPARE(button->accessibleName(), QString("Shuffle playlist on repeat"));
            button->click(); QCOMPARE(mode(player), 0);
        }
        Mp3PlayerWindow player;
        player.showGroup(directory.path(), GroupB, "Two"); QCOMPARE(mode(player), 0);
    }

    void exclusiveMixerFallbackKeepsCommonOutput() {
#if defined(__linux__) && defined(UTUN_TEST_MP3_NULL_AUDIO)
        auto* sound = SoundManager::instance();
        sound->shutdown(); sound->setDirectAlsa(false); QVERIFY(sound->init());
        const auto restore = qScopeGuard([&] { sound->stopMusic(); sound->setDirectAlsa(false); sound->shutdown(); QVERIFY(sound->init()); });
        QTemporaryDir directory; QVERIFY(directory.isValid());
        Mp3PlaylistStore store(directory.path(), GroupA);
        const auto tracks = populate(store, {makeTrack(directory.path(), "live-mode.mp3")});
        QCOMPARE(tracks.size(), 1);
        const auto& track = tracks.front();
        QVERIFY(sound->playMusic(QDir(directory.path()).filePath("live-mode.mp3"), track.frames, track.rate, 0.1f));
        std::atomic<unsigned> mixed{0};
        constexpr uint64_t source = 71003;
        QVERIFY(sound->attachStream(source, [&](float*, unsigned frames, int64_t, uint64_t) { mixed += frames; }));
        const auto detach = qScopeGuard([&] { sound->detachStream(source); });
        QTRY_VERIFY(mixed.load() > 0);
        SoundManager::MusicPosition position;
        QTRY_VERIFY(sound->musicPosition(position) && position.playingFrame > 0);
        const auto before = position.playingFrame;
        auto* const context = sound->context();
        sound->setDirectAlsa(true);
        QVERIFY(sound->useCommonOutputForDirectStream());
        QVERIFY(sound->outputAvailable());
        QVERIFY(!sound->exclusiveOutput());
        QVERIFY(!sound->outputWarning().isEmpty());
        QVERIFY(sound->musicPosition(position) && position.frame >= before);
        QTRY_VERIFY(sound->musicPosition(position) && position.playingFrame > before);
        const auto during = position.playingFrame;
        sound->setDirectAlsa(false);
        QVERIFY(sound->outputWarning().isEmpty() && sound->context() == context);
        QVERIFY(sound->musicPosition(position) && position.frame >= during);
        QTRY_VERIFY(sound->musicPosition(position) && position.playingFrame > during);
#else
        QSKIP("Requires the Linux null output callback wrapper");
#endif
    }

    void hostVadDucksOnlyMusicForSourceViewerAndPreview() {
#ifndef UTUN_TEST_MP3_NULL_AUDIO
        QSKIP("Requires the null output callback wrapper");
#else
        QTemporaryDir directory; QVERIFY(directory.isValid());
        Mp3PlaylistStore store(directory.path(), GroupA);
        QVERIFY(!populate(store, {makeTrack(directory.path(), "duck.mp3")}).empty());
        auto* sound = SoundManager::instance();
        sound->shutdown(); QVERIFY(sound->init());
        startupProbe.armed = true; startupProbe.hold = false; startupProbe.peak = 0; startupProbe.measure = true;
        using Viewer = std::unique_ptr<stream_playback_audio, decltype(&stream_playback_audio_destroy)>;
        int decoder = 0;
        Viewer viewer(stream_playback_audio_create_direct(0, 320, 60, &decoder,
            [](void*, const uint8_t*, size_t, int16_t* pcm) { std::fill_n(pcm, 120, int16_t(0)); return 60; },
            [](void*) {}), stream_playback_audio_destroy);
        QVERIFY(viewer);
        const uint8_t packet = 42;
        for (int i = 0; i < 80; ++i)
            QCOMPARE(stream_playback_audio_feed_push_timed(viewer.get(), i * 1250, &packet, 1, nullptr, i != 0), 0);
        bool live = false, watching = false, preview = false;
        int64_t played = 250;
        QTimer heartbeat;
        connect(&heartbeat, &QTimer::timeout, &heartbeat, [&] {
            const auto now = stream_latency_now();
            stream_playback_audio_source_vad(live, now);
            stream_playback_audio_observe_vad(viewer.get(), watching ? (played += 1250) : -1, now);
            sound->publishStreamPreviewVad(preview);
        });
        heartbeat.start(20);
        const auto restore = qScopeGuard([&] {
            startupProbe.armed = false; startupProbe.measure = false;
            stream_playback_audio_source_vad(0, stream_latency_now());
            sound->publishStreamPreviewVad(false);
            sound->setMusicVadDuck(0, 0);
        });
        Mp3PlayerWindow player(nullptr, {40, 300}); player.showGroup(directory.path(), GroupA, "One");
        auto* spectrum = player.findChild<Mp3SpectrumWidget*>(); QVERIFY(spectrum);
        const auto idleSpectrum = spectrum->grab().toImage();
        constexpr uint64_t other = 71002;
        QVERIFY(sound->attachStream(other, [](float* pcm, unsigned frames, int64_t, uint64_t) {
            for (unsigned i = 0; i < frames * 2; ++i) pcm[i] += .04f;
        }));
        const auto detach = qScopeGuard([&] { sound->detachStream(other); });
        std::atomic<int> referencePeak{0};
        sound->addHardwareReference(&referencePeak, {}, [&](const int16_t* pcm, unsigned frames, int64_t, uint64_t, bool, AudioReferenceGap) {
            if (!pcm) return;
            int peak = 0;
            for (unsigned i = 0; i < frames * 2; ++i) peak = std::max(peak, std::abs(int(pcm[i])));
            referencePeak = peak;
        });
        const auto detachRef = qScopeGuard([&] { sound->removeHardwareReference(&referencePeak); });
        QVERIFY(player.remoteCommand({{"op", "volume"}, {"value", 100}}));
        QVERIFY(player.remoteCommand({{"op", "mode"}, {"value", 1}})); // Непрерывный тест при медленном backend.
        auto* play = player.findChild<QToolButton*>("mp3Play"); QVERIFY(play);
        const auto normal = [&] { return startupProbe.peak.load() > .065f; };
        const auto ducked = [&] {
            const auto peak = startupProbe.peak.load();
            return peak > .038f && peak < .052f;
        };
        stream_playback_audio_observe_vad(viewer.get(), played, stream_latency_now());
        play->click();
        QTRY_VERIFY(normal()); // Пакеты с будущей речью уже приняты, но не приглушают музыку.
        live = true;
        QTest::qWait(140);
        QTRY_VERIFY(ducked());
        QTRY_VERIFY(referencePeak.load() > 1245 && referencePeak.load() < 1704); // AEC слышит неизменный соседний вход.
        QTRY_VERIFY(spectrum->grab().toImage() != idleSpectrum);
        watching = true;
        QTest::qWait(60);
        live = false;
        QTest::qWait(480);
        QVERIFY(ducked()); // Удержание собственного эфира истекло, но зритель ещё воспроизводит речь.
        watching = false;
        QTest::qWait(150);
        QVERIFY(ducked()); // По завершении просмотра всё ещё действует выбранное удержание.
        QTRY_VERIFY(normal());
        preview = true;
        QTest::qWait(140);
        QTRY_VERIFY(ducked());
        auto* depth = player.findChild<QSlider*>("mp3HostVadDuckDb"); QVERIFY(depth);
        depth->setValue(0);
        QTRY_VERIFY(normal()); // Выключение глубины при продолжающейся речи.
        QCOMPARE(player.remoteState(0).value("volume").toInt(), 100);
#endif
    }

    void remoteMediaSessionCommandsAndBoundedState() {
#ifndef UTUN_TEST_MP3_NULL_AUDIO
        QSKIP("Playback requires the null backend wrapper");
#else
        QTemporaryDir directory; QVERIFY(directory.isValid());
        Mp3PlaylistStore store(directory.path(), GroupA);
        auto tracks = populate(store, {makeTrack(directory.path(), "first.mp3"), makeTrack(directory.path(), "middle.mp3"),
                                       makeTrack(directory.path(), "last.mp3")});
        QCOMPARE(tracks.size(), 3);
        for (auto& track : tracks) track.title = QString(72, QChar(1));
        QString error; QVERIFY2(store.save(tracks, error), qPrintable(error));
        Mp3PlayerWindow player; player.showGroup(directory.path(), GroupA, "One");
        const auto command = [&](const char* op) { return player.remoteCommand({{"op", QString::fromLatin1(op)}}); };
        const auto state = [&] { return player.remoteState(0); };
        QVERIFY(command("pause")); QVERIFY(state().value("active").toString().isEmpty());
        QVERIFY(command("play")); QVERIFY(command("play"));
        QCOMPARE(state().value("active").toString(), tracks[0].id);
        QVERIFY(!state().value("paused").toBool()); QVERIFY(state().value("canNext").toBool());
        QVERIFY(command("pause")); QVERIFY(command("pause"));
        QVERIFY(state().value("paused").toBool()); QCOMPARE(state().value("active").toString(), tracks[0].id);
        QVERIFY(command("play")); QVERIFY(command("play")); QVERIFY(!state().value("paused").toBool());
        QVERIFY(player.remoteCommand({{"op", "volume"}, {"value", 87}}));
        for (int i = 0; i < 2; ++i) QVERIFY(player.remoteCommand({{"op", "adjustVolume"}, {"value", 1}}));
        QCOMPARE(state().value("volume").toInt(), 97);
        QVERIFY(player.remoteCommand({{"op", "adjustVolume"}, {"value", 1}})); QCOMPARE(state().value("volume").toInt(), 100);
        QVERIFY(!player.remoteCommand({{"op", "adjustVolume"}, {"value", 2}})); QCOMPARE(state().value("volume").toInt(), 100);
        QVERIFY(player.remoteCommand({{"op", "adjustVolume"}, {"value", -1}})); QCOMPARE(state().value("volume").toInt(), 95);
        const QString session = "1234567890abcdef";
        const auto packet = player.remoteStatePacket(0, session);
        QVERIFY(!packet.isEmpty()); QVERIFY(packet.size() <= CHAT_MP3_MAX_PAYLOAD);
        const auto page = QJsonDocument::fromJson(packet).object();
        QCOMPARE(page.value("activeTitle").toString(), tracks[0].title);
        QCOMPARE(page.value("session").toString(), session);
        const auto rows = page.value("tracks").toArray();
        QVERIFY(!rows.isEmpty() && rows.size() < tracks.size());
        QCOMPARE(rows[0].toObject().value("id").toString(), tracks[0].id);
        const auto rest = QJsonDocument::fromJson(player.remoteStatePacket(rows.size(), session)).object();
        QCOMPARE(rest.value("first").toInt(), int(rows.size()));
        QCOMPARE(rest.value("tracks").toArray()[0].toObject().value("id").toString(), tracks[rows.size()].id);
        const auto overview = QJsonDocument::fromJson(player.remoteStatePacket(INT_MAX, session)).object();
        QVERIFY(overview.value("tracks").toArray().isEmpty()); QCOMPARE(overview.value("activeTitle").toString(), tracks[0].title);
        QVERIFY(command("next")); QVERIFY(command("next")); QVERIFY(!state().value("canNext").toBool());
#endif
    }

    void playbackModesAtTrackEnd() {
#ifndef UTUN_TEST_MP3_NULL_AUDIO
        QSKIP("Timed playback requires the null backend wrapper");
#else
        QTemporaryDir directory; QVERIFY(directory.isValid());
        Mp3PlaylistStore store(directory.path(), GroupA);
        const auto tracks = populate(store, {makeTrack(directory.path(), "first.mp3"), makeTrack(directory.path(), "last.mp3")});
        QCOMPARE(tracks.size(), 2);
        Mp3PlayerWindow player;
        player.showGroup(directory.path(), GroupA, "One");
        auto* sound = SoundManager::instance();
        const auto active = [&] { return player.remoteState(0).value("active").toString(); };
        const auto play = [&](int row) { return player.remoteCommand({{"op", "play"}, {"id", tracks[row].id}}); };
        const auto mode = [&](int value) { return player.remoteCommand({{"op", "mode"}, {"value", value}}); };
        const auto finish = [&](int row) { return sound->seekMusic(uint64_t(tracks[row].frames - tracks[row].rate / 12)); };
        QVERIFY(play(0));
        QVERIFY(finish(0)); QTRY_VERIFY(active().isEmpty());
        QVERIFY(player.remoteCommand({{"op", "toggle"}})); QCOMPARE(active(), tracks[0].id);

        QVERIFY(mode(1));
        QSignalSpy stream(&player, &Mp3PlayerWindow::networkPlayback);
        QVERIFY(finish(0));
        QTRY_VERIFY(std::any_of(stream.cbegin(), stream.cend(), [&](const auto& event) {
            return event[1].toString() == store.path(tracks[0]) && event[3].toLongLong() < tracks[0].rate / 4 && event[6].toBool();
        }));
        QCOMPARE(active(), tracks[0].id);
        QVERIFY(player.remoteCommand({{"op", "next"}})); QCOMPARE(active(), tracks[1].id);

        QVERIFY(mode(2)); QVERIFY(finish(1)); QTRY_COMPARE(active(), tracks[0].id);
        QVERIFY(player.remoteCommand({{"op", "next"}})); QCOMPARE(active(), tracks[1].id);
        QVERIFY(player.remoteCommand({{"op", "next"}})); QCOMPARE(active(), tracks[0].id);

        QVERIFY(mode(3)); QVERIFY(finish(0)); QTRY_COMPARE(active(), tracks[1].id);
        QVERIFY(finish(1)); QTRY_COMPARE(active(), tracks[0].id);
#endif
    }

    void localPlayRepeatAndNextDoNotFadeTheIntro() {
#ifndef UTUN_TEST_MP3_NULL_AUDIO
        QSKIP("Timed playback requires the null backend wrapper");
#else
        QTemporaryDir directory; QVERIFY(directory.isValid());
        Mp3PlaylistStore store(directory.path(), GroupA);
        const auto tracks = populate(store, {makeTrack(directory.path(), "repeat.mp3"), makeTrack(directory.path(), "next.mp3")});
        QCOMPARE(tracks.size(), 2);
        const auto& track = tracks[0];
        Mp3PlayerWindow player;
        player.showGroup(directory.path(), GroupA, "One");
        QVERIFY(player.remoteCommand({{"op", "mode"}, {"value", 1}}));
        QVERIFY(player.remoteCommand({{"op", "volume"}, {"value", 100}}));
        auto* sound = SoundManager::instance();
        auto* play = player.findChild<QToolButton*>("mp3Play"); QVERIFY(play);

        constexpr unsigned IntroFrames = Mp3SpectrumTap::Rate / 12;
        const auto energy = [](const float* pcm) {
            double result = 0;
            for (unsigned i = 0; i < 2 * IntroFrames; ++i) result += double(pcm[i]) * pcm[i];
            return result;
        };
        ma_decoder decoder{};
        const auto config = ma_decoder_config_init(ma_format_f32, 2, Mp3SpectrumTap::Rate);
        QCOMPARE(ma_decoder_init_file_w(store.path(track).toStdWString().c_str(), &config, &decoder), MA_SUCCESS);
        const auto closeDecoder = qScopeGuard([&] { ma_decoder_uninit(&decoder); });
        std::array<float, 2 * IntroFrames> decoded;
        ma_uint64 count = 0;
        QCOMPARE(ma_decoder_read_pcm_frames(&decoder, decoded.data(), IntroFrames, &count), MA_SUCCESS);
        QCOMPARE(count, ma_uint64(IntroFrames));
        const auto original = energy(decoded.data());
        QVERIFY(original > 1e-3);

        Mp3SpectrumTap::Window heard;
        const auto introRatio = [&](uint32_t previous) {
            if (sound->readMusicSpectrum(Mp3SpectrumTap::nowUs(), heard) != Mp3SpectrumTap::Status::Ready ||
                heard.epoch == previous || heard.frame >= Mp3SpectrumTap::Radius) return 0.0;
            return energy(heard.pcm.data() + 2 * (Mp3SpectrumTap::Radius - heard.frame)) / original;
        };
        QTest::mouseClick(play, Qt::LeftButton);
        QTRY_VERIFY(introRatio(0) > 0.85);
        const auto initialEpoch = heard.epoch;

        QSignalSpy stream(&player, &Mp3PlayerWindow::networkPlayback);
        QVERIFY(sound->seekMusic(uint64_t(track.frames - track.rate / 12)));
        QTRY_VERIFY(std::any_of(stream.cbegin(), stream.cend(), [](const auto& event) { return event[6].toBool(); }));
        QTRY_VERIFY(introRatio(initialEpoch) > 0.85);
        const auto repeatEpoch = heard.epoch;

        QVERIFY(player.remoteCommand({{"op", "next"}}));
        QCOMPARE(player.remoteState(0).value("active").toString(), tracks[1].id);
        QTRY_VERIFY(introRatio(repeatEpoch) > 0.85);
        const auto nextEpoch = heard.epoch;

        QVERIFY(player.remoteCommand({{"op", "toggle"}}));
        SoundManager::MusicPosition paused;
        QTRY_VERIFY(sound->musicPosition(paused) && !paused.pauseFading);
        QVERIFY(player.remoteCommand({{"op", "seek"}, {"id", tracks[1].id}, {"value", 0}}));
        QTRY_VERIFY(sound->musicPosition(paused) && !paused.seekPending && paused.frame == 0);
        QVERIFY(player.remoteCommand({{"op", "toggle"}}));
        QTRY_VERIFY(introRatio(nextEpoch) > 0.85);
#endif
    }

    void shuffleRoundsPlayEveryTrackOnceWithoutChangingOrder() {
        QTemporaryDir directory; QVERIFY(directory.isValid());
        Mp3PlaylistStore store(directory.path(), GroupA);
        const auto tracks = populate(store, {makeTrack(directory.path(), "one.mp3"), makeTrack(directory.path(), "two.mp3"),
                                             makeTrack(directory.path(), "three.mp3"), makeTrack(directory.path(), "four.mp3")});
        QCOMPARE(tracks.size(), 4);
        Mp3PlayerWindow player;
        player.showGroup(directory.path(), GroupA, "One");
        QVERIFY(player.remoteCommand({{"op", "mode"}, {"value", 3}}));
        QVERIFY(player.remoteCommand({{"op", "play"}, {"id", tracks[0].id}}));
        const auto revision = player.remoteState(0).value("revision");
        QString last;
        for (int round = 0; round < 3; ++round) {
            QSet<QString> seen;
            for (int i = 0; i < tracks.size(); ++i) {
                if (round > 0 || i > 0) QVERIFY(player.remoteCommand({{"op", "next"}}));
                const auto active = player.remoteState(0).value("active").toString();
                QVERIFY(!active.isEmpty() && active != last && !seen.contains(active));
                last = active; seen.insert(active);
            }
            QCOMPARE(seen.size(), tracks.size());
        }
        QCOMPARE(player.remoteState(0).value("revision"), revision);
        QString error;
        const auto saved = store.load(error); QVERIFY2(saved, qPrintable(error));
        QCOMPARE(trackIds(*saved), trackIds(tracks));
    }

    void remotePlaylistMovesNoncontiguousSelectionAtomically() {
        QTemporaryDir directory; QVERIFY(directory.isValid());
        Mp3PlaylistStore store(directory.path(), GroupA);
        const auto tracks = populate(store, {makeTrack(directory.path(), "one.mp3"), makeTrack(directory.path(), "two.mp3"),
                                             makeTrack(directory.path(), "three.mp3"), makeTrack(directory.path(), "four.mp3"),
                                             makeTrack(directory.path(), "five.mp3")});
        QCOMPARE(tracks.size(), 5);
        Mp3PlayerWindow player;
        player.showGroup(directory.path(), GroupA, "One");
        QVERIFY(player.remoteCommand({{"op", "play"}, {"id", tracks[3].id}}));
        const auto initial = player.remoteState(0);
        const auto revision = initial.value("revision").toString();
        const QJsonArray selected{tracks[3].id, tracks[1].id};
        QJsonObject move{{"op", "move"}, {"ids", selected}, {"before", ""}, {"revision", revision}};
        const auto rejected = [&](const QJsonArray& ids, const QString& anchor) {
            auto invalid = move;
            invalid.insert("ids", ids);
            invalid.insert("before", anchor);
            return !player.remoteCommand(invalid) && player.remoteState(0).value("revision").toString() == revision;
        };
        QVERIFY(rejected({}, ""));
        QVERIFY(rejected({tracks[1].id, tracks[1].id}, ""));
        QVERIFY(rejected({tracks[1].id, "unknown"}, ""));
        QVERIFY(rejected(selected, "unknown"));
        QVERIFY(player.remoteCommand(move));
        const auto moved = player.remoteState(0);
        QCOMPARE(moved.value("active").toString(), tracks[3].id);
        QCOMPARE(moved.value("revision").toString().toULongLong(), revision.toULongLong() + 1);
        QVERIFY(!player.remoteCommand(move));

        QString error;
        const auto saved = store.load(error);
        QVERIFY2(saved.has_value(), qPrintable(error));
        QStringList actual;
        for (const auto& track : *saved) actual.append(track.id);
        QCOMPARE(actual, (QStringList{tracks[0].id, tracks[2].id, tracks[4].id, tracks[1].id, tracks[3].id}));
        move.insert("revision", moved.value("revision"));
        move.insert("before", tracks[3].id);
        QVERIFY(player.remoteCommand(move)); // Вставка внутрь уже собранного блока не меняет порядок.
        QCOMPARE(player.remoteState(0).value("revision"), moved.value("revision"));
    }

    void musicVolumeHasLogarithmicTaper() {
        QCOMPARE(mp3VolumeGain(0), 0.f);
        QCOMPARE(mp3VolumeGain(100), 1.f);
        QVERIFY(mp3VolumeGain(25) < 0.03f);
        QVERIFY(mp3VolumeGain(50) > 0.08f && mp3VolumeGain(50) < 0.1f);
        QVERIFY(mp3VolumeGain(75) > 0.28f && mp3VolumeGain(75) < 0.33f);
        for (int i = 1; i <= 100; ++i) QVERIFY(mp3VolumeGain(i) > mp3VolumeGain(i - 1));
    }

    void musicVolumeSlewSpans150msAndCanReverseMidRamp() {
        for (unsigned rate : {44100u, 48000u}) {
            const auto full = rate * Mp3VolumeSlew::FullScaleMs / 1000;
            Mp3VolumeSlew volume(rate, 0.f);
            QVERIFY(volume.muted());
            QVERIFY(volume.setTarget(1.f));
            QCOMPARE(volume.gainAt(), 0.f);
            QCOMPARE(volume.gainAt(full / 4), mp3LogGain(float(full / 4) / full));
            QVERIFY(volume.gainAt(full - 1) < 1.f);
            QCOMPARE(volume.gainAt(full), 1.f);
            QCOMPARE(volume.gainAt(full + 1), 1.f);
            const unsigned cut = full / 2;
            for (unsigned i = 0; i < cut; ++i) QCOMPARE(volume.nextGain(), mp3LogGain(float(i) / full));
            const auto beforeChange = volume.gainAt();
            QVERIFY(!volume.setTarget(1.f));
            QCOMPARE(volume.gainAt(), beforeChange);
            QVERIFY(volume.setTarget(0.f));
            QCOMPARE(volume.gainAt(), beforeChange); // Новый жест не скачет к старой цели.
            for (unsigned i = 0; i < cut; ++i) QCOMPARE(volume.nextGain(), mp3LogGain(float(cut - i) / full));
            QVERIFY(volume.muted());

            QVERIFY(volume.setTarget(mp3VolumeGain(25)));
            const auto quarter = (full + 3) / 4;
            QVERIFY(volume.gainAt(quarter - 1) < mp3VolumeGain(25));
            QCOMPARE(volume.gainAt(quarter + 1), mp3VolumeGain(25)); // С точностью до одного кадра PCM.
            volume.settle();
            QCOMPARE(volume.nextGain(), mp3VolumeGain(25));
            QVERIFY(!volume.moving());
        }
    }

    void remoteSliderPreviewsSeekWithoutRestartingNetwork() {
        QTemporaryDir directory; QVERIFY(directory.isValid());
        Mp3PlaylistStore store(directory.path(), GroupA);
        const auto tracks = populate(store, {makeTrack(directory.path(), "one.mp3")});
        QCOMPARE(tracks.size(), 1);
        Mp3PlayerWindow player;
        player.showGroup(directory.path(), GroupA, "One");
        const auto id = tracks[0].id;
        QVERIFY(player.remoteCommand({{"op", "play"}, {"id", id}}));
        QVERIFY(player.remoteCommand({{"op", "toggle"}}));
        QSignalSpy commit(&player, &Mp3PlayerWindow::seekCommitted);
        QSignalSpy playback(&player, &Mp3PlayerWindow::networkPlayback);

        auto* sound = SoundManager::instance();
        SoundManager::MusicPosition position;
        for (const int value : {2000, 4200, 4200}) {
            QVERIFY(player.remoteCommand({{"op", "seekPreview"}, {"id", id}, {"value", value}}));
            QVERIFY(sound->musicPosition(position));
            QCOMPARE(position.frame, uint64_t(qRound64(double(tracks[0].frames) * value / 10000)));
            QCOMPARE(player.remoteState(0).value("position").toInt(), value);
        }
        QCOMPARE(commit.size(), 0);
        QCOMPARE(playback.size(), 0);
        QVERIFY(player.remoteCommand({{"op", "volumePreview"}, {"value", 29}}));
        QCOMPARE(player.remoteState(0).value("volume").toInt(), 29);
        QVERIFY(!player.remoteCommand({{"op", "seekPreview"}, {"id", "previous-track"}, {"value", 1200}}));
        QVERIFY(player.remoteCommand({{"op", "seek"}, {"id", id}, {"value", 4200}}));
        QCOMPARE(commit.size(), 1);
        QCOMPARE(playback.size(), 1);
        QVERIFY(player.remoteCommand({{"op", "seekPreview"}, {"id", id}, {"value", 5300}}));
        QTRY_COMPARE(commit.size(), 2); // Телефон не прислал UP: жест закрывается по таймауту.
        QCOMPARE(playback.size(), 2);
    }

    void decoderEndSkipsMissingTracks() {
#ifndef UTUN_TEST_MP3_NULL_AUDIO
        QSKIP("Timed playback requires the null backend wrapper");
#else
        QTemporaryDir directory; QVERIFY(directory.isValid());
        Mp3PlaylistStore store(directory.path(), GroupA);
        const auto tracks = populate(store, { makeTrack(directory.path(), "begin.mp3"), makeTrack(directory.path(), "missing.mp3"),
                                              makeTrack(directory.path(), "last.mp3") });
        QCOMPARE(tracks.size(), 3);
        QVERIFY(QFile::remove(store.path(tracks[1])));
        Mp3PlayerWindow player;
        player.showGroup(directory.path(), GroupA, "One");
        QVERIFY(player.remoteCommand({{"op", "mode"}, {"value", 2}}));
        auto* list = player.findChild<QListWidget*>("mp3Playlist"); QVERIFY(list);
        auto* title = player.findChild<QLabel*>("mp3Track"); QVERIFY(title);
        auto* status = player.findChild<QLabel*>("mp3Status"); QVERIFY(status);
        QTest::keyClick(list, Qt::Key_Return); QCOMPARE(title->text(), QString("begin.mp3"));
        QTest::keyClick(list, Qt::Key_Right);
        QTRY_COMPARE(title->text(), QString("last.mp3"));
        QVERIFY(status->text().contains("missing.mp3"));
        QTest::keyClick(list, Qt::Key_Right);
        QTRY_COMPARE(title->text(), QString("begin.mp3"));
#endif
    }

    void timelineWheelSeeksTwoSecondsPerNotch() {
        QTemporaryDir directory; QVERIFY(directory.isValid());
        Mp3PlaylistStore store(directory.path(), GroupA);
        const auto tracks = populate(store, {makeTrack(directory.path(), "current.mp3")});
        QCOMPARE(tracks.size(), 1);
        const auto& track = tracks[0];
        const auto rate = uint64_t(track.rate), end = uint64_t(track.frames);
        QVERIFY(end > 4 * rate && end < 6 * rate);
        Mp3PlayerWindow player;
        player.showGroup(directory.path(), GroupA, "One");
        auto* slider = player.findChild<QSlider*>("mp3Position"); QVERIFY(slider);
        auto* list = player.findChild<QListWidget*>("mp3Playlist"); QVERIFY(list);
        auto* play = player.findChild<QToolButton*>("mp3Play"); QVERIFY(play);
        QTRY_VERIFY(list->hasFocus());
        play->click(); play->click();
        QTest::keyClick(list, Qt::Key_Left);
        QSignalSpy commit(&player, &Mp3PlayerWindow::seekCommitted);
        auto* sound = SoundManager::instance();
        const auto frame = [&] {
            SoundManager::MusicPosition position;
            return sound->musicPosition(position) ? position.frame : UINT64_MAX;
        };
        const auto wheel = [&](QPoint angles) {
            const auto center = slider->rect().center();
            QWheelEvent event(QPointF(center), QPointF(slider->mapToGlobal(center)), {}, angles,
                              Qt::NoButton, Qt::NoModifier, Qt::NoScrollPhase, false);
            QCoreApplication::sendEvent(slider, &event);
        };

        QCOMPARE(frame(), uint64_t(0));
        wheel({0, 120}); QCOMPARE(frame(), 2 * rate);
        QCOMPARE(commit.size(), 1);
        QCOMPARE(commit.first().at(2).toULongLong(), 2 * rate);
        wheel({120, 0}); QCOMPARE(frame(), 2 * rate);
        wheel({0, 60}); QCOMPARE(frame(), 2 * rate);
        QCOMPARE(commit.size(), 1);
        wheel({0, 60}); QCOMPARE(frame(), 4 * rate);
        wheel({0, -120}); QCOMPARE(frame(), 2 * rate);
        wheel({0, -240}); QCOMPARE(frame(), uint64_t(0));
        wheel({0, 360}); QCOMPARE(frame(), end);
        QCOMPARE(commit.size(), 5);
        QVERIFY(list->hasFocus());
        QCOMPARE(play->accessibleName(), QString("Play"));
    }

    void scrubPlaysBeforeReleaseAndCommitsOnce() {
        QTemporaryDir directory; QVERIFY(directory.isValid());
        Mp3PlaylistStore store(directory.path(), GroupA);
        const auto tracks = populate(store, {makeTrack(directory.path(), "current.mp3"), makeTrack(directory.path(), "next.mp3")});
        QCOMPARE(tracks.size(), 2);
        Mp3PlayerWindow player;
        player.showGroup(directory.path(), GroupA, "One");
        auto* slider = player.findChild<QSlider*>("mp3Position"); QVERIFY(slider);
        auto* list = player.findChild<QListWidget*>("mp3Playlist"); QVERIFY(list);
        auto* play = player.findChild<QToolButton*>("mp3Play"); QVERIFY(play);
        auto* title = player.findChild<QLabel*>("mp3Track"); QVERIFY(title);
        QSignalSpy commit(&player, &Mp3PlayerWindow::seekCommitted);
        play->click();
        QCOMPARE(title->text(), QString("current.mp3"));
        QTRY_VERIFY(list->hasFocus());
        auto* sound = SoundManager::instance();
        SoundManager::MusicPosition cursor;
        const QPoint quarter(slider->width() / 4, slider->height() / 2);
        const QPoint threeQuarters(3 * slider->width() / 4, quarter.y());
        auto move = [&](const QPoint& point) {
            QMouseEvent event(QEvent::MouseMove, QPointF(point), QPointF(slider->mapToGlobal(point)),
                              Qt::NoButton, Qt::LeftButton, Qt::NoModifier);
            QCoreApplication::sendEvent(slider, &event);
        };
        auto expected = [&] { return qRound64(double(tracks[0].frames) * slider->value() / slider->maximum()); };
        QTest::mousePress(slider, Qt::LeftButton, Qt::NoModifier, quarter);
        QVERIFY(slider->isSliderDown());
        QVERIFY(list->hasFocus());
        QVERIFY(slider->value() > 2000 && slider->value() < 3000);
        QVERIFY(sound->musicPosition(cursor));
        QVERIFY(qAbs(qint64(cursor.frame) - expected()) < tracks[0].rate / 8);
        QCOMPARE(commit.size(), 0);
#ifdef UTUN_TEST_MP3_NULL_AUDIO
        const uint64_t pressedAt = cursor.frame;
        QTRY_VERIFY(sound->musicPosition(cursor) && cursor.frame > pressedAt + 500);
#endif
        move(threeQuarters);
        QVERIFY(slider->value() > 7000 && slider->value() < 8000);
        QVERIFY(sound->musicPosition(cursor));
        QVERIFY(qAbs(qint64(cursor.frame) - expected()) < tracks[0].rate / 8);
        move(quarter);
        QVERIFY(slider->value() > 2000 && slider->value() < 3000);
        QVERIFY(sound->musicPosition(cursor));
        QVERIFY(qAbs(qint64(cursor.frame) - expected()) < tracks[0].rate / 8);
        QCOMPARE(commit.size(), 0);
        QCOMPARE(play->accessibleName(), QString("Pause"));
#ifdef UTUN_TEST_MP3_NULL_AUDIO
        const uint64_t movedAt = cursor.frame;
        QTRY_VERIFY(sound->musicPosition(cursor) && cursor.frame > movedAt + 500);
#endif
        QTest::mouseRelease(slider, Qt::LeftButton, Qt::NoModifier, quarter);
        QVERIFY(!slider->isSliderDown());
        QCOMPARE(commit.size(), 1);
        QCOMPARE(commit.at(0).at(0).toString(), GroupA);
        QCOMPARE(commit.at(0).at(1).toString(), tracks[0].id);
        QVERIFY(commit.at(0).at(2).toULongLong() >= cursor.frame);
        QCOMPARE(commit.at(0).at(3).toInt(), tracks[0].rate);

#ifdef UTUN_TEST_MP3_NULL_AUDIO
        const QPoint nearEnd(98 * slider->width() / 100, quarter.y());
        QTest::mousePress(slider, Qt::LeftButton, Qt::NoModifier, nearEnd);
        QTRY_VERIFY(sound->musicPosition(cursor) && cursor.ended);
        QCOMPARE(title->text(), QString("current.mp3"));
        move(quarter);
        QTRY_VERIFY(sound->musicPosition(cursor) && !cursor.ended && cursor.frame > uint64_t(expected() + 500));
        QCOMPARE(title->text(), QString("current.mp3"));
        QTest::mouseRelease(slider, Qt::LeftButton, Qt::NoModifier, quarter);
        QCOMPARE(commit.size(), 2);
#endif
    }

    void preparedSeekKeepsOldSoundAndOnlyPlaysLatestTarget() {
#ifndef UTUN_TEST_MP3_NULL_AUDIO
        QSKIP("Timed playback requires the null backend wrapper");
#else
        auto* sound = SoundManager::instance();
        constexpr uint64_t Rate = 48000, First = 48000, Last = 144000;
        QVERIFY(sound->playMusic(Fixture, 5 * Rate, Rate, 0.6f));
        QVERIFY(sound->seekMusic(First));
        SoundManager::MusicPosition position;
        QTRY_VERIFY(sound->musicPosition(position) && !position.seekPending && position.playingFrame > First);
        const auto firstPlaying = position.playingFrame;
        QVERIFY(firstPlaying < First + Rate / 10);
        QVERIFY(sound->seekMusic(2 * Rate));
        QVERIFY(sound->seekMusic(Last));
        QVERIFY(sound->musicPosition(position));
        QVERIFY(position.seekPending);
        QCOMPARE(position.frame, Last);
        QVERIFY(position.playingFrame >= firstPlaying && position.playingFrame < First + Rate / 10);

        // Пока резерв готовится или ждёт 100 мс, активный узел продолжает выдавать именно старый участок.
        QElapsedTimer wait; wait.start();
        uint64_t lastOld = position.playingFrame;
        while (position.seekPending && wait.elapsed() < 2000) {
            QVERIFY(position.playingFrame >= First && position.playingFrame < 2 * Rate);
            lastOld = position.playingFrame;
            QTest::qWait(2);
            QVERIFY(sound->musicPosition(position));
        }
        QVERIFY(!position.seekPending);
        QVERIFY(lastOld > firstPlaying);
        // Проверка опрашивает между 10-мс блоками и может не увидеть последний старый блок.
        QVERIFY(lastOld >= First + Rate * 8 / 100);
        QVERIFY(position.playingFrame >= Last && position.playingFrame < Last + Rate);
#endif
    }

    void volumeKeysAdjustPlayerSlider() {
        QTemporaryDir directory; QVERIFY(directory.isValid());
        Mp3PlayerWindow player;
        player.showGroup(directory.path(), GroupA, "One");
        auto* list = player.findChild<QListWidget*>("mp3Playlist"); QVERIFY(list);
        auto* volume = player.findChild<QSlider*>("mp3Volume"); QVERIFY(volume);
        QTRY_VERIFY(list->hasFocus());
        QCOMPARE(volume->value(), 70);
        QTest::keyClick(list, Qt::Key_Plus, Qt::ShiftModifier);
        QCOMPARE(volume->value(), 75);
        QTest::keyClick(list, Qt::Key_Plus, Qt::KeypadModifier);
        QCOMPARE(volume->value(), 80);
        QTest::keyClick(list, Qt::Key_Minus, Qt::KeypadModifier);
        QCOMPARE(volume->value(), 75);
        QTest::keyClick(list, Qt::Key_Minus);
        QCOMPARE(volume->value(), 70);
        QTest::keyClick(list, Qt::Key_Minus, Qt::ControlModifier);
        QCOMPARE(volume->value(), 70);

        volume->setValue(97);
        QTest::keyClick(list, Qt::Key_Plus);
        QCOMPARE(volume->value(), volume->maximum());
        volume->setValue(3);
        QTest::keyClick(list, Qt::Key_Minus);
        QCOMPARE(volume->value(), volume->minimum());
        QCOMPARE(player.remoteState(0).value("volume").toInt(), 0);
        QVERIFY(list->hasFocus());
    }

    void volumeJumpsAndTracksMouse() {
        QTemporaryDir directory; QVERIFY(directory.isValid());
        Mp3PlayerWindow player;
        player.showGroup(directory.path(), GroupA, "One");
        auto* volume = player.findChild<QSlider*>("mp3Volume"); QVERIFY(volume);
        auto* list = player.findChild<QListWidget*>("mp3Playlist"); QVERIFY(list);
        QTRY_VERIFY(list->hasFocus());
        verifyVolumeMouse(volume);
        QVERIFY(list->hasFocus());
    }

    void indexedBackwardSeekMatchesDecoder() {
        ma_engine engine{};
        auto config = ma_engine_config_init();
        config.noDevice = MA_TRUE; config.channels = 2; config.sampleRate = 44100;
        QCOMPARE(ma_engine_init(&config, &engine), MA_SUCCESS);
        const auto closeEngine = qScopeGuard([&] { ma_engine_uninit(&engine); });
        const auto path = QFileInfo(Fixture).dir().filePath("call_busy.mp3").toStdWString();
        ma_sound sound{};
        QCOMPARE(ma_sound_init_from_file_w(&engine, path.c_str(), MA_SOUND_FLAG_STREAM | MA_SOUND_FLAG_UNKNOWN_LENGTH,
                                           nullptr, nullptr, &sound), MA_SUCCESS);
        const auto closeStream = qScopeGuard([&] { chatgui_mp3_index_cancel(&sound); ma_sound_uninit(&sound); });

        ma_decoder reference{};
        const auto decoding = ma_decoder_config_init(ma_format_f32, 0, 44100);
        QCOMPARE(ma_decoder_init_file_w(path.c_str(), &decoding, &reference), MA_SUCCESS);
        const auto closeReference = qScopeGuard([&] { ma_decoder_uninit(&reference); });
        ma_uint64 total = 0;
        QCOMPARE(ma_decoder_get_length_in_pcm_frames(&reference, &total), MA_SUCCESS);
        QCOMPARE(chatgui_mp3_index_start(&sound, path.c_str(), total), MA_SUCCESS);
        auto* indexed = ma_sound_get_data_source(&sound);
        ma_uint32 channels = 0;
        QCOMPARE(ma_sound_get_data_format(&sound, nullptr, &channels, nullptr, nullptr, 0), MA_SUCCESS);
        QVERIFY(channels == 1 || channels == 2);
        std::array<float, 1024> actual{}, expected{};
        for (const ma_uint64 target : {total * 4 / 5, total / 2, total / 3}) {
            QCOMPARE(ma_data_source_seek_to_pcm_frame(indexed, target), MA_SUCCESS);
            QTRY_VERIFY(!chatgui_mp3_seek_busy(&sound));
            QCOMPARE(ma_decoder_seek_to_pcm_frame(&reference, 0), MA_SUCCESS);
            ma_uint64 skipped = 0;
            QCOMPARE(ma_decoder_read_pcm_frames(&reference, nullptr, target, &skipped), MA_SUCCESS);
            QCOMPARE(skipped, target);
            ma_uint64 got = 0, wanted = 0;
            QCOMPARE(ma_data_source_read_pcm_frames(indexed, actual.data(), 512, &got), MA_SUCCESS);
            QCOMPARE(ma_decoder_read_pcm_frames(&reference, expected.data(), 512, &wanted), MA_SUCCESS);
            QCOMPARE(got, wanted); QCOMPARE(got, ma_uint64(512));
            float delta = 0;
            for (size_t sample = 0; sample < got * channels; ++sample) delta = qMax(delta, qAbs(actual[sample] - expected[sample]));
            if (delta >= 0.003f) {
                constexpr int Search = 4096;
                std::vector<float> around(size_t(2 * Search + got) * channels);
                QCOMPARE(ma_decoder_seek_to_pcm_frame(&reference, 0), MA_SUCCESS);
                QCOMPARE(ma_decoder_read_pcm_frames(&reference, nullptr, target - Search, &skipped), MA_SUCCESS);
                ma_uint64 scanned = 0;
                QCOMPARE(ma_decoder_read_pcm_frames(&reference, around.data(), 2 * Search + got, &scanned), MA_SUCCESS);
                float nearest = 1e6f;
                int shift = 0;
                for (ma_uint64 step = 0; step + got <= scanned; ++step) {
                    float error = 0;
                    for (size_t sample = 0; sample < got * channels; ++sample)
                        error += qAbs(around[step * channels + sample] - actual[sample]);
                    if (error < nearest) { nearest = error; shift = int(step) - Search; }
                }
                QFAIL(qPrintable(QString("target=%1 max_sample_delta=%2 nearest_shift=%3 nearest_total_delta=%4")
                    .arg(target).arg(delta).arg(shift).arg(nearest)));
            }
        }
    }

    void nativeMultiDrag() {
        if (QGuiApplication::platformName() != "xcb" || QStandardPaths::findExecutable("xdotool").isEmpty())
            QSKIP("Native pointer drag requires X11 and xdotool");
        QTemporaryDir directory; QVERIFY(directory.isValid());
        Mp3PlaylistStore store(directory.path(), GroupA);
        const auto tracks = populate(store, {makeTrack(directory.path(), "a.mp3"), makeTrack(directory.path(), "b.mp3"),
            makeTrack(directory.path(), "c.mp3"), makeTrack(directory.path(), "d.mp3")});
        QCOMPARE(tracks.size(), 4);
        Mp3PlayerWindow player;
        player.showGroup(directory.path(), GroupA, "One");
        QVERIFY(QTest::qWaitForWindowExposed(&player));
        auto* list = player.findChild<QListWidget*>("mp3Playlist"); QVERIFY(list);
        list->setCurrentRow(0, QItemSelectionModel::ClearAndSelect);
        QTest::keyClick(list, Qt::Key_Return);
        auto* title = player.findChild<QLabel*>("mp3Track"); QVERIFY(title);
        QCOMPARE(title->text(), QString("a.mp3"));
#ifdef UTUN_TEST_MP3_NULL_AUDIO
        // Qt 5 без оптимизации может занять несколько сотен мс первым кадром спектра и склеить два MouseMove.
        SoundManager::MusicPosition position;
        QTRY_VERIFY(SoundManager::instance()->musicPosition(position) && position.playingFrame >= uint64_t(tracks[0].rate / 3));
#endif
        list->item(2)->setSelected(true);
        const QPoint origin = list->viewport()->mapToGlobal(list->visualItemRect(list->item(0)).center());
        const QPoint destination = list->viewport()->mapToGlobal(list->visualItemRect(list->item(3)).bottomLeft() + QPoint(24, 2));
        QCOMPARE(list->itemAt(list->viewport()->mapFromGlobal(origin)), list->item(0));
        QProcess drag;
        drag.start("xdotool", {"mousemove", QString::number(origin.x()), QString::number(origin.y()), "mousedown", "1",
            "sleep", "0.1", "mousemove", QString::number(origin.x() + 16), QString::number(origin.y() + 12), "sleep", "0.1",
            "mousemove", QString::number(destination.x()), QString::number(destination.y()), "sleep", "0.1", "mouseup", "1"});
        QTRY_COMPARE(drag.state(), QProcess::NotRunning); QCOMPARE(drag.exitCode(), 0);
        QTRY_COMPARE(list->item(0)->text(), QString("b.mp3"));
        QCOMPARE(list->item(1)->text(), QString("d.mp3")); QCOMPARE(list->item(2)->text(), QString("a.mp3"));
        QCOMPARE(list->item(3)->text(), QString("c.mp3")); QCOMPARE(list->selectedItems().size(), 2);
        QCOMPARE(title->text(), QString("a.mp3")); QVERIFY(!list->item(2)->icon().isNull());
        QString error;
        const auto saved = store.load(error); QVERIFY(saved);
        QCOMPARE(trackIds(*saved), (QStringList{tracks[1].id, tracks[3].id, tracks[0].id, tracks[2].id}));
    }

    void listenerVadOnlyAttenuatesMusic() {
        using namespace Mp3NetworkAudio;
        QThreadPool pool;
        Source source(pool, Fixture, 0, Rate * 5, 0);
        QTRY_VERIFY(!source.block(8).isEmpty() || source.failed());
        QVERIFY(!source.failed());
        Sink reference, ducked;
        reference.setVadDuck(0, 0); ducked.setVadDuck(10, 0);
        for (auto* sink : {&reference, &ducked}) {
            sink->setVolume(1.f); sink->begin({1, 0, Rate * 5, 0, PreSkip}, 0);
            for (unsigned index = 0; index <= 8; ++index) QVERIFY(sink->push(1, index, encodedView(source.block(index))));
        }
        struct ClearVad { ~ClearVad() { stream_playback_audio_source_vad(0, stream_latency_now()); } } clear;
        constexpr unsigned Chunk = 960;
        constexpr float otherMixInput = .125f;
        int64_t time = 0;
        double energy = 0;
        for (unsigned block = 0; block < 22; ++block) {
            const bool active = block < 6;
            stream_playback_audio_source_vad(active, stream_latency_now());
            std::array<float, Chunk * 2> plain{}, mixed;
            mixed.fill(otherMixInput);
            reference.mix(plain.data(), Chunk, time, time, 1);
            ducked.mix(mixed.data(), Chunk, time, time, 1);
            for (unsigned i = 0; i < Chunk; ++i) {
                const unsigned frame = (active ? block : block - 6) * Chunk + i + 1;
                const double amount = active ? std::min(frame / 4800.0, 1.0) : std::max(1.0 - frame / 14400.0, 0.0);
                const double gain = std::pow(10.0, -.5 * amount);
                for (unsigned ch = 0; ch < 2; ++ch) {
                    const auto p = plain[2 * i + ch];
                    energy += p * p;
                    QVERIFY(std::abs(mixed[2 * i + ch] - (otherMixInput + p * gain)) < 1e-6);
                }
            }
            time += Chunk * 1000000 / Rate;
        }
        QVERIFY(energy > 1);
    }
};

QTEST_MAIN(Mp3PlayerTest)
#include "test_mp3_player.moc"
