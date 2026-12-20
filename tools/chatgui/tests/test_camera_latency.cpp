/* Синтетическая оптическая петля: обе независимые метки в тестовом поле.
 * PTS и приход в GUI разведены, кадр может меняться по экспозиции и видеть лишнюю копию в превью. */
#include <QtTest>
#include <QPainter>
#include <algorithm>
#include <deque>
#include "../src/camera_latency_measure.h"
#include "../src/camera_latency_tag.h"
#include "debug_config.h"

using namespace CameraLatency;
namespace {
struct OpticalLoop {
    const QSize image{320, 240};
    const Time period;
    const bool mirrored;
    Time feedback, now = 10000000, firstMeasure = 0, firstResult = 0;
    const Time inputAge;
    quint32 parity = 0;
    Measure measure{451};
    bool missing = false, moved = false, exposure = false, echo = false;
    std::deque<std::pair<Time, Pattern>> history{{0, {}}};

    OpticalLoop(Time period, Time delay, bool mirror = false)
        : period(period), mirrored(mirror), feedback(delay), inputAge(std::min<Time>(55000, delay / 2)) {
        measure.start(image, period, 6944, now);
    }
    void remember() {
        const auto pattern = measure.pattern();
        if (pattern != history.back().second) history.emplace_back(now, pattern);
    }
    Pattern emitted(Time when) const {
        for (auto i = history.rbegin(); i != history.rend(); ++i) if (i->first <= when) return i->second;
        return {};
    }
    QRect marker(QRect rect) const {
        if (mirrored) rect.moveLeft(image.width() - rect.x() - rect.width());
        return rect;
    }
    void step() {
        now += period; measure.tick(now); remember();
        const Time pts = now - inputAge;
        const auto direct = emitted(pts - 12000); // Время до физического появления метки.
        const auto shown = emitted(pts - std::max<Time>(0, feedback - inputAge));
        const bool returned = !direct.driveFeedback ? direct.rightLight : !missing && (feedback ? shown.rightLight : direct.leftLight);
        const auto a = marker({32, 77, 52, 48}), b = marker({131 + (moved ? 12 : 0), 86, 47, 42});
        const int offset = exposure && (direct.leftLight != returned) ? 96 : 0;
        const int neutral = exposure ? 70 + offset : 105;
        QImage frame(image, QImage::Format_RGB32); frame.fill(QColor(neutral, neutral, neutral));
        {
            QPainter p(&frame);
            const auto fill = [&](QRect rect, int y) { p.fillRect(rect, QColor(y, y, y)); };
            fill(a, exposure ? (direct.leftLight ? 115 : 28) + offset : direct.leftLight ? 248 : 35);
            fill(b, exposure ? (returned ? 121 : 26) + offset : returned ? 240 : 70);
            if (echo) {
                const auto preview = emitted(pts - 12000 - 85000);
                // Это более поздняя копия метки в настоящем превью. Никаких подсказок координат тесту не передаём.
                const bool previewLight = direct.leftLight ? preview.leftLight : preview.rightLight;
                fill(marker({220, 81, 47, 42}), previewLight ? 245 : neutral);
            }
        }
        if (++parity % 13) measure.frame(frame, pts, now); // Пропуски кадров не диктуют длину серии.
        remember();
        const auto stats = measure.report();
        if (stats.state == State::Measuring && !firstMeasure) firstMeasure = now;
        if (stats.accepted && !firstResult) firstResult = now;
    }
    Report until(State goal) {
        const auto limit = now + 45000000;
        while (now < limit && measure.report().state != goal && measure.report().state != State::Retry
            && measure.report().state != State::Finished) step();
        return measure.report();
    }
};
}

class CameraLatencyTest : public QObject {
    Q_OBJECT
private slots:
    void initTestCase() { debug_config_init(); debug_set_level(DEBUG_LEVEL_INFO); }

    void pipeline_data() {
        QTest::addColumn<bool>("mirror");
        QTest::newRow("normal") << false;
        QTest::newRow("mirrored") << true;
    }
    void pipeline() {
        QFETCH(bool, mirror);
        OpticalLoop loop(16667, 53000, mirror);
        const auto report = loop.until(State::Finished);
        QCOMPARE(report.state, State::Finished);
        QCOMPARE(report.accepted, Transitions); QCOMPARE(report.skipped, 0);
        QVERIFY(std::abs(report.median - loop.feedback) <= 2 * loop.period);
        QVERIFY(report.p95 >= report.median);
        QVERIFY(report.latest >= report.lower && report.latest <= report.upper);
        QVERIFY(loop.firstResult > loop.firstMeasure && loop.firstResult < loop.firstMeasure + 400000);
        QVERIFY(loop.now - loop.firstMeasure < 5000000);
        Time shortest = 1000000, longest = 0, previous = 0;
        for (const auto& event : loop.history) if (event.first >= loop.firstMeasure) {
            if (previous) { shortest = std::min(shortest, event.first - previous); longest = std::max(longest, event.first - previous); }
            previous = event.first;
        }
        QVERIFY(shortest < longest && shortest < 200000); // Jitter и адаптация видны в расписании.
    }

    void varyingExposureWithLivePreview() {
        OpticalLoop loop(20000, 104000);
        loop.exposure = true; loop.echo = true;
        const auto report = loop.until(State::Finished);
        QCOMPARE(report.state, State::Finished);
        QCOMPARE(report.accepted, Transitions);
        QVERIFY(std::abs(report.median - loop.feedback) <= 2 * loop.period);
    }

    void feedbackBounds() {
        OpticalLoop zero(10000, 0);
        auto report = zero.until(State::Finished);
        QCOMPARE(report.state, State::Retry); QCOMPARE(report.failure, Failure::NoFeedback); QCOMPARE(report.accepted, 0);

        OpticalLoop allowed(10000, 790000);
        report = allowed.until(State::Finished);
        QCOMPARE(report.state, State::Finished); QVERIFY(report.accepted >= 15);
        QVERIFY(report.median >= 770000 && report.median <= MaximumUs);

        OpticalLoop tooSlow(10000, 860000);
        report = tooSlow.until(State::Finished);
        QCOMPARE(report.state, State::Retry); QCOMPARE(report.accepted, 0);
    }

    void lossAfterCalibration() {
        OpticalLoop loop(20000, 65000);
        QCOMPARE(loop.until(State::Measuring).state, State::Measuring);
        while (!loop.measure.report().accepted) loop.step();
        loop.missing = true;
        const auto report = loop.until(State::Finished);
        QCOMPARE(report.state, State::Retry);
        QVERIFY(report.accepted > 0 && report.skipped > 0);
        QCOMPARE(report.p95, -1);
    }

    void movement() {
        OpticalLoop loop(20000, 65000);
        QCOMPARE(loop.until(State::Measuring).state, State::Measuring);
        loop.moved = true;
        const auto report = loop.until(State::Finished);
        QCOMPARE(report.state, State::Retry);
        QVERIFY(report.failure == Failure::Moving || report.failure == Failure::NoFeedback);
    }

    void tag() {
        std::array<unsigned, TagCells> gray{};
        for (quint16 id : {1, 23, 1000, 0x7fff, 0xffff}) {
            for (int i = 0; i < TagCells; ++i) gray[i] = tagBit(id, i) ? 231 : 13;
            QCOMPARE(readTag(gray), id);
            gray[10] = gray[10] > 128 ? 13 : 231;
            QCOMPARE(readTag(gray), 0);
        }
        gray.fill(200);
        QCOMPARE(readTag(gray), 0);
    }
};

QTEST_APPLESS_MAIN(CameraLatencyTest)
#include "test_camera_latency.moc"
