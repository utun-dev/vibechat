#include "../pose/sync.h"
#include <QtTest>
using namespace Pose;

class TestPoseSync : public QObject {
    Q_OBJECT
    static Frame at(qint64 us) {
        Frame f; f.time=us; f.size={16,16}; f.pixels="frame"; return f;
    }
private slots:
    void relativeLimit() {
        Sync s; Bundle frames;
        s.push(0,at(1000000)); s.push(1,at(1000000));
        s.push(0,at(1300000));
        QVERIFY(s.take(2000000,frames));
        QCOMPARE(frames[0].time,1000000);
        QCOMPARE(frames[1].time,1000000);
        QVERIFY(!s.inputs[1].excluded);
        QVERIFY(!s.take(2100000,frames));
        s.push(0,at(1300001));
        QVERIFY(s.take(2100000,frames));
        QVERIFY(s.inputs[1].excluded);
        QCOMPARE(frames[0].time,1300001);
        QCOMPARE(frames[1].time,-1);
        for (int i=1;i<=3;++i) {
            const auto time=1300001+i*33000;
            s.push(0,at(time)); s.push(1,at(time));
            QVERIFY(s.take(time,frames));
            QCOMPARE(frames[1].time,i==3 ? time : -1LL);
        }
    }
    void stableLagAndSettings() {
        Sync s; Bundle frames;
        for (int i=0;i<20;++i) {
            s.push(0,at(1000000+i*30000)); s.push(1,at(1450000+i*30000));
            QVERIFY(s.take(2000000+i*30000,frames));
            QCOMPARE(frames[0].time,-1);
            QVERIFY(s.inputs[0].excluded);
        }
        s.spreadMs=500;
        for (int i=20;i<40;++i) {
            s.push(0,at(1000000+i*30000)); s.push(1,at(1450000+i*30000));
            s.take(2000000+i*30000,frames);
        }
        QVERIFY(!s.inputs[0].excluded);
        QCOMPARE(frames[0].time,frames[1].time);
        s.spreadMs=0;
        s.update();
        QVERIFY(s.inputs[0].excluded);
    }
    void manualDelayAndDrop() {
        Sync s; Bundle frames;
        s.inputs[0].delayMs=100;
        for (int i=0;i<=12;++i) {
            s.push(0,at(1000000+i*25000)); s.push(1,at(1000000+i*25000));
        }
        QVERIFY(s.take(1300000,frames));
        QCOMPARE(frames[0].time,1200000);
        QCOMPARE(frames[1].time,1300000);
        QVERIFY(!s.take(1400000,frames));
        QVERIFY(s.inputs[0].dropped>0);
        QVERIFY(s.inputs[1].dropped>0);
    }
    void captureClock() {
        stream_latency_wire wire{};
        wire.present=1; wire.packed_unix=10000000;
        wire.wait=3000; wire.capture=10000; wire.process=5000; wire.pack=2000;
        SourceClock clock;
        auto a=clock.stamp(100000,wire,1000000,10080000,40000);
        QCOMPARE(a.time,900000);
        QVERIFY(!a.estimated);
        wire.packed_unix+=33000;
        auto b=clock.stamp(133000,wire,1433000,10513000,40000);
        QCOMPARE(b.delivery,480000);
        QCOMPARE(b.time,933000);
        QVERIFY(clock.stamp(133000,wire,1433000,10513000,40000).time<0);
        auto c=clock.stamp(166000,{},1500000,0,80000);
        QCOMPARE(c.time,966000);
        SourceClock estimated;
        a=estimated.stamp(200000,{},1000000,0,40000);
        b=estimated.stamp(233000,{},1433000,0,40000);
        QVERIFY(a.estimated && b.estimated);
        QCOMPARE(a.time,960000);
        QCOMPARE(b.time,993000);
    }
    void simultaneousFrames() {
        Sync s; Bundle frames;
        s.spreadMs=0;
        s.push(0,at(1000000)); s.push(1,at(999999));
        QVERIFY(s.take(1000000,frames));
        QVERIFY(s.inputs[1].excluded);
        for (int i=1;i<=3;++i) {
            const auto time=1000000+i*33000;
            s.push(0,at(time)); s.push(1,at(time));
            QVERIFY(s.take(time,frames));
        }
        QCOMPARE(frames[0].time,frames[1].time);
        SourceClock clock;
        QVERIFY(clock.stamp(INT64_MAX,{},1000000,0,-1).time<0);
    }
    void boundedQueue() {
        Sync s;
        s.spreadMs=2000; s.inputs[0].delayMs=2000;
        for (int i=0;i<2000;++i) s.push(0,at(1000000+i*5000));
        QVERIFY(s.inputs[0].history.size()<=244);
    }
};
QTEST_GUILESS_MAIN(TestPoseSync)
#include "test_pose_sync.moc"
