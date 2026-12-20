#include "../src/music_analyzer/music_models.h"
#include "../src/music_analyzer/music_analysis.h"
#include "../src/music_analyzer/music_chart.h"
#include <QApplication>
#include <QtTest>
#include "debug_config.h"
#include <QElapsedTimer>
#include <QFile>
#include <cmath>
#include <cstdio>

class AnalyzerTest final : public QObject {
    Q_OBJECT
private:
    static std::array<float, 480> tone(double frequency, double amplitude, int step = 0) {
        std::array<float, 480> x{};
        for (int i = 0; i < 240; ++i)
            x[2*i] = x[2*i+1] = float(amplitude * std::sin((step * 240 + i) * frequency * 2 * 3.14159265359 / 48000));
        return x;
    }
private slots:
    void drumChannels() {
        auto kick = tone(90, .5), snare = tone(1800, .35), hat = tone(11000, .2);
        for (const auto& sample : {kick, snare, hat}) {
            Music::Percussion detector;
            const auto frame = detector.feed(sample.data());
            QCOMPARE(frame.probability[0] > .5f, sample == kick);
            QCOMPARE(frame.probability[1] > .5f, sample == snare);
            QCOMPARE(frame.probability[2] > .5f, sample == hat);
        }
        Music::Percussion detector;
        for (size_t i = 0; i < kick.size(); ++i) kick[i] += hat[i];
        const auto together = detector.feed(kick.data());
        QVERIFY(together.probability[0] > .5f && together.probability[2] > .5f);
        QCOMPARE(together.events[0].start, 0);
        QCOMPARE(together.events[2].start, 0);
        const auto next = detector.feed(snare.data());
        QCOMPARE(next.events[1].start, 1);
        auto all = detector.take();
        for (int row = 0; row < 3; ++row)
            QCOMPARE(all.probabilities[row], std::max(together.probability[row], next.probability[row]));
        QVERIFY(detector.take().probabilities == Music::DrumProbabilities{});
        for (int i = 0; i < 100; ++i) {
            const auto frame = detector.feed(snare.data());
            if (i > 75) QVERIFY(frame.probability[1] < .01f && frame.events[1].start < 0);
        }
    }
    void probabilityIsContinuous() {
        Music::Percussion detector;
        auto silence = tone(0, 0);
        for (int i = 0; i < 10; ++i) QVERIFY(detector.feed(silence.data()).probability == Music::DrumProbabilities{});
        auto weak = detector.feed(tone(1800, .004).data());
        QVERIFY(weak.probability[1] > 0 && weak.probability[1] < .35f);
        QVERIFY(weak.events[1].start < 0);
        const auto strong = detector.feed(tone(1800, .2).data());
        QVERIFY(strong.probability[1] > .85f);
        const auto tail = detector.feed(silence.data());
        QVERIFY(tail.probability[1] > 0 && tail.probability[1] < strong.probability[1]);
    }
    void overlappingTails() {
        Music::Percussion detector;
        std::array<float, 480> block{};
        for (int i = 0; i < 20; ++i) {
            block.fill(0);
            if (i == 0 || i == 6) {
                const auto kick = tone(90, .5);
                block = tone(11000, .2);
                for (size_t j = 0; j < block.size(); ++j) block[j] += kick[j];
            }
            const auto frame = detector.feed(block.data(), 3000000 + 5000*i);
            if (i == 6) {
                QVERIFY(frame.probability[2] > .8f);
                QCOMPARE(frame.events[2].start, 0);
            }
            if (i == 8) QVERIFY(frame.events[2].final);
            if (i == 17) {
                QVERIFY(frame.events[0].final);
                QCOMPARE(frame.events[0].atUs, 3000000);
            }
        }
    }
    void attackAndTail() {
        Music::Chart chart;
        Music::Percussion fading, muted, quieter;
        for (int i = 0; i < 16; ++i) {
            const double level = .45 * std::exp(-.08*i);
            const auto a = fading.feed(tone(1800, level, i).data(), 1000000 + i * 5010);
            const auto b = muted.feed(tone(1800, i == 0 ? level : 0, i).data());
            const auto c = quieter.feed(tone(1800, .1 * level, i).data());
            chart.appendDrums(a);
            const auto& hit = a.events[1];
            QCOMPARE(hit.start, 0);
            QCOMPARE(hit.atUs, 1000000);
            QCOMPARE(hit.final, i == 15);
            QCOMPARE(chart.drumsAt(0)->events[1].strength, hit.strength);
            if (i > 0) QCOMPARE(chart.drumsAt(i)->events[1].start, -1);
            if (i == 0) QCOMPARE(hit.probability, b.events[1].probability);
            if (i == 15) {
                QVERIFY(hit.probability > b.events[1].probability + .1f);
                QVERIFY(hit.strength > b.events[1].strength);
                QVERIFY(hit.strength > c.events[1].strength + .25f);
                QVERIFY(std::abs(hit.probability - c.events[1].probability) < .02f);
            }
        }
        chart.clear();
        QVERIFY(!chart.drumsAt(0));
    }
    void microphoneImmediateAttackAndGap() {
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        auto stream = std::make_unique<Music::Stream>(directory.path());
        std::array<int16_t, 240> mono{};
        for (int i = 0; i < 240; ++i) mono[i] = int16_t(12000 * std::sin(i * .02));
        int segments = 0;
        std::vector<Music::DrumFrame> hits;
        auto drain = [&] { stream->drain([&] { ++segments; }, [&](auto a) { hits.push_back(a); }, [](const auto&) {}); };
        stream->microphone(mono.data(), 96, 1, 1000000, 1, false);
        drain();
        QVERIFY(hits.empty());
        stream->microphone(mono.data()+96, 144, 1, 1002000, 1, false);
        drain();
        QCOMPARE(hits.size(), size_t(1));
        QVERIFY(hits.front().probability[0] > .5f);
        QCOMPARE(hits.front().atUs, 1000000);
        QCOMPARE(hits.front().index, 0);
        stream->microphone(mono.data(), 240, 1, 1010000, 1, true);
        drain();
        QCOMPARE(segments, 2);
        QCOMPARE(hits.size(), size_t(2));
        QCOMPARE(hits.back().atUs, 1010000);
        QCOMPARE(hits.back().events[0].atUs, 1010000);
        mono.fill(0);
        stream->microphone(mono.data(), 240, 1, 2000000, 2, true);
        drain();
        QCOMPARE(segments, 3);
        QCOMPARE(hits.size(), size_t(3));
        QVERIFY(hits.back().probability == Music::DrumProbabilities{});
        QCOMPARE(hits.back().events[0].start, -1);
    }
    void backlogPreservesPulse() {
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        Music::Models models(directory.path());
        auto engine = std::make_unique<Music::Processor>(models);
        Music::Result r;
        std::array<float, 1920> data{};
        Music::Features f;
        f.power = .1f;
        f.bassAttack = .65f;
        for (int i = 0; i <= 294; ++i) {
            f.attack = i % 25 == 0 ? 1.f : 0.f;
            const bool stale = i > 259 && i <= 287;
            const bool ready = engine->feed(data.data(), f, r, stale);
            if (stale) QVERIFY(!ready);
            if (i == 259 || i == 294) {
                QVERIFY(ready);
                QCOMPARE(r.index, i - 7);
                QVERIFY(std::abs(r.grid.period - .5) < .001);
                QVERIFY(r.columns.back().motion.drive > 20);
            }
        }
        QCOMPARE(r.grid.last, 5.5);
    }
    void electronicTempos() {
        for (int bpm : {72, 128, 144, 174}) {
            Music::Tracker tracker;
            for (int i = 0; i < 80; ++i) tracker.add({i * 60. / bpm, i % 4 == 0});
            QVERIFY(std::abs(60 / tracker.grid().period - bpm) < .1);
        }
    }
    void steadyGridAndDropout() {
        Music::Tracker tracker;
        for (int i = 0; i < 180; ++i) tracker.add({i * 60./144 + ((i % 3)-1)*.008, i%4==0});
        auto g = tracker.grid();
        QVERIFY(std::abs(60 / g.period - 144) < .2);
        QVERIFY(g.bar >= 0);
        const double t = 320 * 60./144;
        QVERIFY(std::abs(std::remainder(t - g.zero, g.period)) < .03);
        tracker.add({t, true});
        QVERIFY(std::abs(tracker.grid().last - t) < .001);
    }
    void driveIsRelative() {
        Music::Dynamics a, b;
        bool sawBreak = false, sawDip = false, sawReturn = false;
        for (int i = 0; i < 800; ++i) {
            const bool dip = (i >= 300 && i < 550);
            Music::Features f;
            f.attack = f.bassAttack = (!dip && i % 10 == 0) ? .91f : 0;
            f.power = .1f;
            Music::Levels levels{dip ? .000001f : .03f, .05f, 0, 0};
            auto v = a.update(f, &levels, .42);
            f.power *= .01f;
            for (float& x : levels) x *= .01f;
            auto scaled = b.update(f, &levels, .42);
            QVERIFY(std::abs(scaled.drive - v.drive) < .01f);
            QVERIFY(scaled.phase == v.phase);
            sawBreak |= v.phase == Music::Phase::Break;
            sawDip |= v.phase == Music::Phase::Dip;
            sawReturn |= v.phase == Music::Phase::Return;
            if (i == 500) QVERIFY(v.drive < 10);
            if (i == 760) QVERIFY(v.drive > 60);
        }
        QVERIFY(sawBreak && sawDip && sawReturn);
    }
    void neuralDriveKeepsSectionTiming() {
        Music::Dynamics soft, strong, rhythm;
        Music::Features f;
        Music::Levels levels{};
        for (int i = 0; i < 800; ++i) {
            f.power = i < 660 ? .1f : 0;
            levels[0] = i < 250 ? .05f : 0;
            f.attack = f.bassAttack = (i < 250 && i % 10 == 0) ? .91f : 0;
            f.arousal = 0;
            const auto base = rhythm.update(f, &levels, .42);
            f.arousal = 1;
            const auto a = soft.update(f, &levels, .42);
            f.arousal = 9;
            const auto b = strong.update(f, &levels, .42);
            QVERIFY(a.phase == base.phase && b.phase == base.phase);
            QCOMPARE(b.arousal, 9.f);
            if (i == 200) {
                QVERIFY(std::abs(a.drive - .7f * base.drive) < .01f);
                QVERIFY(std::abs(b.drive - a.drive - 30.f) < .01f);
            }
            if (i == 510) QVERIFY(b.phase == Music::Phase::Dip);
            if (i == 799) QVERIFY(b.drive < .01f && b.phase == Music::Phase::Quiet);
        }
    }
    void repeatedPhraseChange() {
        Music::Chart chart;
        chart.setBars(4);
        Music::Result r;
        r.grid = {0, .5, 0, 0};
        for (int i = 0; i < 1000; i += 7) {
            r.index = i;
            for (int j = 0; j < 7; ++j) {
                const auto bar = (i+j) / 100;
                r.columns[j].power.fill(bar >= 2 && bar < 6 ? .05f : .002f);
            }
            chart.append(r);
        }
        chart.setTime(20.1);
        QVERIFY(chart.position().contains("1/4"));
        chart.anchor(18.);
        QVERIFY(chart.position().contains("2/4"));
    }
    void chartControls() {
        Music::Chart chart;
        Music::Result r;
        r.grid = {0, .5, 0, 0};
        chart.append(r);
        chart.setTime(5);
        QCOMPARE(chart.historySeconds(), 8.);
        chart.setHistory(1.);
        QCOMPARE(chart.historySeconds(), 16.);
        chart.setHistory(.5);
        QCOMPARE(chart.bpm(), 120.);
        chart.setBars(4); chart.anchor(4.99);
        QVERIFY(chart.manual());
        QVERIFY(chart.position().contains("1/4"));
        chart.changeTempo(-1); QCOMPARE(chart.bpm(), 60.);
        chart.changeTempo(0); QVERIFY(!chart.manual()); QCOMPARE(chart.bpm(), 120.);
        chart.clear(); QCOMPARE(chart.bpm(), 0.);
    }
};

int main(int argc, char** argv) {
    QApplication app(argc, argv);
    debug_config_init();
    const auto command = argc == 3 ? QString::fromLocal8Bit(argv[1]) : QString();
    if (command != "--pcm" && command != "--probe" && command != "--hits" && command != "--drums") {
        AnalyzerTest test;
        return QTest::qExec(&test, argc, argv);
    }
    QFile raw(QString::fromLocal8Bit(argv[2]));
    if (!raw.open(QIODevice::ReadOnly)) {
        qCritical() << raw.fileName() << raw.errorString();
        return 2;
    }
    if (command == "--hits" || command == "--drums") {
        Music::Percussion detector;
        std::array<float, 480> data;
        const bool events = command == "--hits";
        printf("%s\n", events ? "onset_seconds,drum,probability,strength,final,reported_seconds" : "seconds,kick,snare,hihat");
        while (raw.read(reinterpret_cast<char*>(data.data()), sizeof(data)) == sizeof(data)) {
            const auto frame = detector.feed(data.data());
            const auto& p = frame.probability;
            if (!events) printf("%.3f,%.6f,%.6f,%.6f\n", frame.index * .005, p[0], p[1], p[2]);
            else for (int j = 0; j < 3; ++j) {
                constexpr const char* names[] = {"kick", "snare", "hihat"};
                const auto& hit = frame.events[j];
                if (hit.start == frame.index || hit.final)
                    printf("%.3f,%s,%.5f,%.5f,%d,%.3f\n", hit.start * .005, names[j], hit.probability,
                           hit.strength, hit.final, (frame.index + 1) * .005);
            }
            if ((frame.index + 1) % Music::Steps == 0) detector.take();
        }
        if (raw.error() != QFileDevice::NoError) { qCritical() << raw.errorString(); return 2; }
        return 0;
    }
    Music::Models models(QCoreApplication::applicationDirPath() + "/music_models");
    if (command == "--pcm") {
        Music::Processor engine(models);
        Music::Percussion percussion;
        Music::Result r;
        const bool stems = models.hasStems();
        printf("seconds,drive,phase,%s,bpm,bar,compute_ms,attack,kick,snare,hihat,arousal\n", stems ? "drums,bass,vocals,other" : "low,low_mids,high_mids,high");
        std::array<float, 1920> data;
        QElapsedTimer timer;
        std::deque<Music::Features> attacks;
        while (raw.read(reinterpret_cast<char*>(data.data()), sizeof(data)) == sizeof(data)) {
            for (int i = 0; i < 4; ++i) percussion.feed(data.data() + 480 * i);
            auto mix = percussion.take();
            attacks.push_back(mix);
            timer.start();
            if (!engine.feed(data.data(), mix, r)) continue;
            const double ms = timer.nsecsElapsed() / 1e6;
            if (r.stems != stems) {
                qCritical("Instrument separation failed at %.2f s", r.index * .02);
                return 1;
            }
            for (int j = 0; j < 7; ++j) {
                auto& col = r.columns[j];
                printf("%.3f,%.2f,%d", (r.index + j) * .02, col.motion.drive, int(col.motion.phase));
                for (auto e : col.power) printf(",%.2f", 10 * std::log10(1e-12f + e));
                const auto& f = attacks.front();
                printf(",%.2f,%d,%.1f,%.3f,%.3f,%.3f,%.3f,%.5f\n", r.grid.period ? 60 / r.grid.period : 0, r.grid.bar, ms,
                       f.attack, f.probabilities[0], f.probabilities[1], f.probabilities[2], col.motion.arousal);
                attacks.pop_front();
            }
            fflush(stdout);
        }
        if (raw.error() != QFileDevice::NoError) { qCritical() << raw.errorString(); return 2; }
    } else {
        auto input = raw.readAll();
        if (input.size() != 26460 * 2 * sizeof(float)) { qCritical("Probe needs 26460 frames of planar float stereo"); return 3; }
        for (int i = 0; i < 10; ++i) {
            Music::Stems result;
            QElapsedTimer timer;
            timer.start();
            if (!models.separate(reinterpret_cast<const float*>(input.constData()), result)) {
                qCritical("xumx unavailable for probe");
                return 1;
            }
            printf("time=%.1f ms\n", timer.nsecsElapsed() / 1e6);
            if (!i) for (auto& s : result) printf("%g %g %g %g\n", s[0], s[1], s[2], s[3]);
        }
    }
    return 0;
}
#include "test_music_analyzer.moc"
