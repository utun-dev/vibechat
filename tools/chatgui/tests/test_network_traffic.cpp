/* Снимок uasync → GUI, динамика панелей/поколений, общий переключатель и реальные пиксели трёх графиков. */
#include "../src/networktrafficwindow.h"
#include "../src/connmonitorwindow.h"
#include "../transport/gui_bridge.h"
#include "../../../src/chat/chat_network_stats.h"
#include "../../../src/chat/chat_event.h"
#include "../../../src/utun_instance.h"
#include "../../../src/transport_layer/etcp.h"
#include "../../../src/transport_layer/etcp_connections.h"
#include "../../../lib/u_async.h"
#include "../../../lib/mem.h"
#include "../../../lib/debug_config.h"
#include <QtTest>
#include <QHelpEvent>
#include <QImage>
#include <QLocale>
#include <QPointer>
#include <QToolButton>
#include <QToolTip>
#include <QTimer>
#include <cstring>

static QByteArray lastSnapshot;
static uint64_t lastRequest;
static void forward(UTUN_INSTANCE*, int type, const uint8_t* data, int len) {
    if (type != CHAT_EVT_NETWORK_STATS) return;
    lastSnapshot = QByteArray(reinterpret_cast<const char*>(data), len);
    chat_network_stats_header header; memcpy(&header, data, sizeof(header)); lastRequest = header.request_id;
    gui_bridge_post(type, data, len);
}

struct TestCore {
    UASYNC* ua = uasync_create();
    UTUN_INSTANCE instance{};
    char queueName[16] = "traffic_test";
    TestCore() {
        instance.ua = ua; instance.connections = queue_new(ua, 0, 0, 0, queueName);
        chat_event_set_handler(&instance, forward);
        uasync_mark_running(ua); gui_bridge_set_uasync(ua); gui_bridge_set_inst(&instance);
    }
    ~TestCore() {
        gui_bridge_set_inst(nullptr); gui_bridge_set_uasync(nullptr);
        queue_clear(instance.connections); queue_free(instance.connections);
        uasync_mark_stopped(ua); uasync_destroy(ua, 0);
    }
    void poll() { uasync_poll(ua, 0); QCoreApplication::processEvents(); }
};
struct WindowGuard {
    QPointer<NetworkTrafficWindow> window = NetworkTrafficWindow::showMonitor();
    WindowGuard() { window->findChild<QTimer*>()->stop(); }
    ~WindowGuard() { delete window.data(); }
};
struct TestConnection { chat_network_stats_conn value{}; QList<chat_network_stats_link> links; };

static TestConnection connection(quint64 id, unsigned sample = 0) {
    TestConnection result;
    result.value.id = id; result.value.peer_id = id + 100; result.value.up = 1;
    result.value.tx_bytes = result.value.rx_bytes = sample * 1250; strcpy(result.value.name, "Test peer");
    for (unsigned index = 1; index <= 2; ++index) {
        chat_network_stats_link link{}; link.id = index; link.description.id = index; link.description.status = 1;
        strcpy(link.description.protocol, index == 1 ? "UDP" : "TCP+REALITY");
        link.tx_bytes = sample * (index == 1 ? 250 : 1000); link.rx_bytes = sample * (index == 1 ? 500 : 750);
        link.rx_repaired = sample * index; link.rx_unrepaired = sample * (3 - index);
        result.value.rx_repaired += link.rx_repaired; result.value.rx_unrepaired += link.rx_unrepaired;
        link.inflight = index == 1 ? 1000 : 3000; result.links.append(link);
    }
    return result;
}
static QByteArray snapshot(uint64_t at, const QList<TestConnection>& connections, const etcp_packet_sizes& sizes = {}) {
    chat_network_stats_header header{}; header.at_ms = at; header.request_id = lastRequest; header.count = connections.size();
    QByteArray bytes(reinterpret_cast<const char*>(&header), sizeof(header));
    bytes.append(reinterpret_cast<const char*>(&sizes), sizeof(sizes));
    for (auto conn : connections) {
        conn.value.link_count = conn.links.size(); bytes.append(reinterpret_cast<const char*>(&conn.value), sizeof(conn.value));
        for (const auto& link : conn.links) bytes.append(reinterpret_cast<const char*>(&link), sizeof(link));
    }
    return bytes;
}
static void apply(NetworkTrafficWindow* window, const QByteArray& bytes) {
    window->onSnapshot(reinterpret_cast<const uint8_t*>(bytes.constData()), bytes.size());
    QCoreApplication::processEvents();
}
static QWidget* panel(NetworkTrafficWindow* window, quint64 id = 17) {
    return window->findChild<QWidget*>(QStringLiteral("trafficConnection_%1").arg(id, 0, 16));
}
static QImage render(QWidget* canvas) {
    QImage image(canvas->size(), QImage::Format_ARGB32_Premultiplied); image.fill(Qt::transparent); canvas->render(&image); return image;
}
static int coloredPixels(const QImage& image, const QColor& color, int row, double* averageY = nullptr) {
    int count = 0; double sum = 0;
    for (int y = row * 122 + 23; y < row * 122 + 102; ++y) for (int x = 80; x < image.width() - 18; ++x) {
        QColor pixel = image.pixelColor(x, y);
        if (qAbs(pixel.red() - color.red()) + qAbs(pixel.green() - color.green()) + qAbs(pixel.blue() - color.blue()) > 35) continue;
        ++count; sum += y;
    }
    if (averageY) *averageY = count ? sum / count : -1;
    return count;
}

class NetworkTrafficTest : public QObject {
    Q_OBJECT
private slots:
    void initTestCase() { debug_config_init(); debug_set_level(DEBUG_LEVEL_DEBUG); gui_bridge_init(); }

    void nativeSnapshotCopiesCountersAndPhysicalInflight() {
        TestCore core; QVERIFY(core.ua); QVERIFY(core.instance.connections);
        ETCP_CONN conn{}; ETCP_LINK first{}, second{}; char name[] = "pending transport";
        bbr model{}; bbr_init(&model); model.mode = BBR_PROBE_BW; model.cycle_idx = BBR_BW_PROBE_CRUISE;
        model.inflight_hi = 530409; model.diag_seq = 1;
        model.diag_history[0].at_tb = get_time_tb(); model.diag_history[0].from = BBR_DIAG_UP;
        model.diag_history[0].to = BBR_DIAG_CRUISE; model.diag_history[0].reason = BBR_DIAG_FLAT_BW;
        conn.instance = &core.instance; conn.name = name; conn.diagnostic_id = 123;
        conn.diagnostic_wire_tx_bytes = 1234567890123ULL; conn.diagnostic_wire_rx_bytes = 2345678901234ULL;
        conn.diagnostic_rx_repaired = 19; conn.diagnostic_rx_unrepaired = 45; // Включает статистику закрытых линков.
        first.etcp = second.etcp = &conn; first.next = &second; conn.links = &first;
        first.local_link_id = 1; first.diagnostic_id = 4; first.inflight_bytes = 100;
        first.bbr = &model; first.inflight_lim_bytes = 451677;
        second.local_link_id = 2; second.diagnostic_id = 9; second.inflight_bytes = 300;
        first.diagnostic_wire_tx_bytes = 77; second.diagnostic_wire_rx_bytes = 88;
        first.diagnostic_rx_repaired = 7; first.diagnostic_rx_unrepaired = 12;
        auto* entry = queue_entry_new(sizeof(conn_queue_entry)); QVERIFY(entry);
        auto* record = reinterpret_cast<conn_queue_entry*>(entry->data); record->conn = &conn;
        QCOMPARE(queue_data_put(core.instance.connections, entry), 0);
        uint64_t id = 0; QCOMPARE(gui_bridge_request_network_stats(&id), 1);
        const uint64_t current = get_time_us() / 1000000;
        for (auto second : {current - 1, current}) {
            etcp_packet_sizes_add(&core.instance.packet_size_history, second * 1000000, ETCP_PACKET_TX, 1500);
            etcp_packet_sizes_add(&core.instance.packet_size_history, second * 1000000, ETCP_PACKET_RX, 1501);
        }
        QCOMPARE(gui_bridge_request_network_stats(&id), 2); core.poll();
        QCOMPARE(lastSnapshot.size(), qsizetype(sizeof(chat_network_stats_header) + sizeof(etcp_packet_sizes) + sizeof(chat_network_stats_conn) +
            2 * sizeof(chat_network_stats_link)));
        chat_network_stats_header header; memcpy(&header, lastSnapshot.constData(), sizeof(header));
        QCOMPARE(header.count, 1u); QCOMPARE(header.failed, 0u); QCOMPARE(header.request_id, id);
        auto* recordBytes = lastSnapshot.constData() + sizeof(header);
        etcp_packet_sizes sizes; memcpy(&sizes, recordBytes, sizeof(sizes)); recordBytes += sizeof(sizes);
        QCOMPARE(sizes.bins[ETCP_PACKET_TX][ETCP_PACKET_SIZE_BINS - 1], uint64_t(1));
        QCOMPARE(sizes.overflow[ETCP_PACKET_RX], uint64_t(1));
        chat_network_stats_conn copied; memcpy(&copied, recordBytes, sizeof(copied));
        QCOMPARE(copied.id, conn.diagnostic_id); QCOMPARE(copied.peer_id, uint64_t(0));
        QCOMPARE(copied.tx_bytes, conn.diagnostic_wire_tx_bytes); QCOMPARE(copied.rx_bytes, conn.diagnostic_wire_rx_bytes);
        QCOMPARE(copied.rx_repaired, uint64_t(19)); QCOMPARE(copied.rx_unrepaired, uint64_t(45));
        chat_network_stats_link link;
        memcpy(&link, recordBytes + sizeof(copied), sizeof(link));
        QCOMPARE(link.id, first.diagnostic_id); QCOMPARE(link.tx_bytes, uint64_t(77)); QCOMPARE(link.inflight, uint64_t(100));
        QCOMPARE(link.rx_repaired, uint64_t(7)); QCOMPARE(link.rx_unrepaired, uint64_t(12));
        QCOMPARE(link.cwnd, 451677u); QCOMPARE(link.inflight_hi, 530409u); QCOMPARE(link.bbr_phase, uint8_t(BBR_DIAG_CRUISE));
        QCOMPARE(link.bbr_event_seq, uint64_t(1)); QCOMPARE(link.bbr_events[0].at_tb, model.diag_history[0].at_tb);
        QCOMPARE(link.bbr_events[0].reason, uint8_t(BBR_DIAG_FLAT_BW));
        QVERIFY(core.ua->posted_tasks_head == nullptr);
    }

    void packetSizeHistogramUsesCompletedSecondsAndIgnoresLinkFilters() {
        TestCore core; WindowGuard guard; core.poll(); QVERIFY(lastRequest);
        auto* window = guard.window.data();
        auto* chart = window->findChild<QWidget*>("packetSizeHistogram"); QVERIFY(chart);
        const QList<TestConnection> connections{connection(17), connection(18)};
        const uint64_t start = (get_time_us() / 1000000 + 1) * 1000; // Позже настоящего пустого ответа из core.poll().
        etcp_packet_sizes sizes{};
        sizes.bins[ETCP_PACKET_TX][0] = 4;
        sizes.bins[ETCP_PACKET_TX][ETCP_PACKET_SIZE_BINS - 1] = 9;
        sizes.bins[ETCP_PACKET_RX][ETCP_PACKET_SIZE_BINS - 1] = 3;
        sizes.overflow[ETCP_PACKET_RX] = 5;
        apply(window, snapshot(start, connections, sizes));
        QCOMPARE(window->findChildren<QWidget*>("packetSizeHistogram").size(), 1);
        const QImage populated = render(chart);
        const QColor tx("#2f77ce"), rx("#d99232");
        auto hasBar = [](const QImage& image, const QColor& color, int left, int right) {
            for (int y = 45; y < 135; ++y) for (int x = left; x < right; ++x)
                if (image.pixelColor(x, y) == color) return true;
            return false;
        };
        QVERIFY(hasBar(populated, tx, 30, 50));
        QVERIFY(hasBar(populated, tx, chart->width() - 50, chart->width() - 30));
        QVERIFY(hasBar(populated, rx, chart->width() - 50, chart->width() - 30));
        QVERIFY(!hasBar(populated, rx, 30, 50));

        auto* toggle = panel(window)->findChild<QToolButton*>("trafficSeries_0"); QVERIFY(toggle);
        QTest::mouseClick(toggle, Qt::LeftButton);
        QCOMPARE(render(chart), populated);
        apply(window, snapshot(start + 750, connections));
        QCOMPARE(render(chart), populated); // Новый опрос, но ещё не новая секунда.
        auto truncated = snapshot(start + 1000, {}); truncated.chop(1); apply(window, truncated);
        QCOMPARE(render(chart), populated);

        const QPoint point(chart->width() - 33, 75);
        QHelpEvent tip(QEvent::ToolTip, point, chart->mapToGlobal(point)); QApplication::sendEvent(chart, &tip);
        QCOMPARE(QToolTip::text(), QString("%1–%2 B · TX 9 · RX 3").arg(QLocale().toString(1475), QLocale().toString(1500)));
        QToolTip::hideText();
        if (qEnvironmentVariableIsSet("UTUN_PACKET_SIZE_PREVIEW")) window->grab().save(qEnvironmentVariable("UTUN_PACKET_SIZE_PREVIEW"));

        // Удаление панелей само по себе не сбрасывает предыдущую завершённую секунду ядра.
        apply(window, snapshot(start + 1000, {}, sizes));
        QVERIFY(!panel(window)); QCOMPARE(render(chart), populated);
        apply(window, snapshot(start + 2000, {}));
        const QImage empty = render(chart);
        QVERIFY(!hasBar(empty, tx, 0, chart->width())); QVERIFY(!hasBar(empty, rx, 0, chart->width()));
        gui_bridge_set_inst(nullptr);
        QVERIFY(QMetaObject::invokeMethod(window->findChild<QTimer*>(), "timeout", Qt::DirectConnection));
        QVERIFY(render(chart) != empty); // Нет ядра — нет измерения, это не нулевой замер.
    }

    void combinedRatesAndLossBarsUseSharedScalesAndLegend() {
        TestCore core; WindowGuard guard; core.poll(); QVERIFY(lastRequest);
        auto* window = guard.window.data();
        for (unsigned i = 0; i <= 120; ++i) apply(window, snapshot(100000 + i * 250, {connection(17, i)}));
        auto* row = panel(window); QVERIFY(row);
        auto* canvas = row->findChild<QWidget*>("trafficCanvas"); QVERIFY(canvas);
        auto* total = row->findChild<QToolButton*>("trafficSeries_0"); QVERIFY(total);
        auto* first = row->findChild<QToolButton*>("trafficSeries_1"); QVERIFY(first);
        auto* second = row->findChild<QToolButton*>("trafficSeries_2"); QVERIFY(second);
        const QColor color = QColor::fromHsv(35, 190, 210);
        const QColor rxColor = color.lighter(126), repaired("#2ca36b"), unrepaired("#dc5258");
        QImage before = render(canvas);
        window->grab().save("/tmp/network-traffic-preview.png");
        // Inflight=1000/5000, TX=1000/5000 B/s, RX=2000/5000 B/s. Обе скорости на оси второй строки.
        for (int graph = 0; graph < 2; ++graph) {
            double average = 0; int pixels = coloredPixels(before, color, graph, &average);
            QVERIFY2(pixels > 200, qPrintable(QString("row=%1 pixels=%2").arg(graph).arg(pixels)));
            double expected = graph * 122 + 100 - 76 * .2;
            QVERIFY2(qAbs(average - expected) < 1.5, qPrintable(QString("row=%1 actual=%2 expected=%3").arg(graph).arg(average).arg(expected)));
        }
        double rxY = 0; QVERIFY(coloredPixels(before, rxColor, 1, &rxY) > 100); QVERIFY(qAbs(rxY - (222 - 76 * .4)) < 1.5);
        QCOMPARE(coloredPixels(before, color, 2), 0);
        // 3+3 за такт при верхней границе 10, зелёный и красный лежат в одном X-столбике.
        double greenY = 0, redY = 0;
        QVERIFY(coloredPixels(before, repaired, 2, &greenY) > 1000);
        QVERIFY(coloredPixels(before, unrepaired, 2, &redY) > 1000);
        QVERIFY(qAbs(greenY - (344 - 76 * .15)) < 1.5); QVERIFY(qAbs(redY - (344 - 76 * .45)) < 1.5);
        int x = before.width() - 19;
        QCOMPARE(before.pixelColor(x, qRound(greenY)), repaired); QCOMPARE(before.pixelColor(x, qRound(redY)), unrepaired);
        QTest::mouseClick(first, Qt::LeftButton); QVERIFY(!first->isChecked()); QVERIFY(total->isChecked());
        QImage hidden = render(canvas);
        for (int graph = 0; graph < 2; ++graph) QCOMPARE(coloredPixels(hidden, color, graph), 0);
        QCOMPARE(coloredPixels(hidden, repaired, 2), coloredPixels(before, repaired, 2));
        apply(window, snapshot(130250, {connection(17, 121)})); QVERIFY(!first->isChecked());
        QTest::mouseClick(first, Qt::LeftButton); QVERIFY(first->isChecked());
        QImage restored = render(canvas);
        for (int graph = 0; graph < 2; ++graph) QVERIFY(coloredPixels(restored, color, graph) > 200);
        QTest::mouseClick(total, Qt::LeftButton); QVERIFY(!total->isChecked()); QVERIFY(first->isChecked());
        QTest::mouseClick(second, Qt::LeftButton);
        QImage firstOnly = render(canvas);
        QVERIFY(coloredPixels(firstOnly, repaired, 2, &greenY) > 1000);
        QVERIFY(coloredPixels(firstOnly, unrepaired, 2, &redY) > 1000);
        QVERIFY(qAbs(greenY - (344 - 76 * .1)) < 1.5); QVERIFY(qAbs(redY - (344 - 76 * .4)) < 1.5);
        QTest::mouseClick(first, Qt::LeftButton);
        QImage noSeries = render(canvas);
        QCOMPARE(coloredPixels(noSeries, repaired, 2), 0); QCOMPARE(coloredPixels(noSeries, unrepaired, 2), 0);
    }

    void dynamicConnectionsAndReusedLinkNumberKeepSeparateHistory() {
        TestCore core; WindowGuard guard; core.poll(); auto* window = guard.window.data();
        apply(window, snapshot(100000, {connection(17), connection(18)}));
        QPointer<QWidget> firstPanel = panel(window), removed = panel(window, 18); QVERIFY(firstPanel); QVERIFY(removed);
        auto* button = firstPanel->findChild<QToolButton*>("trafficSeries_1"); QVERIFY(button);
        QTest::mouseClick(button, Qt::LeftButton); QPointer<QToolButton> old = button;
        auto updated = connection(17, 1); updated.links[0].id = 500; // LINK1 с новым поколением.
        apply(window, snapshot(100250, {updated}));
        QVERIFY(!removed); QVERIFY(!old); QCOMPARE(panel(window), firstPanel.data());
        auto* replacement = firstPanel->findChild<QToolButton*>("trafficSeries_500"); QVERIFY(replacement);
        QVERIFY(replacement->isChecked()); QCOMPARE(replacement->accessibleName(), QString("LINK1"));
        auto* other = firstPanel->findChild<QToolButton*>("trafficSeries_2"); QVERIFY(other);
        QVERIFY(replacement->x() < other->x()); // Порядок по номеру линка, независимо от поколения.
        updated.value.up = 0; apply(window, snapshot(100500, {updated})); QCOMPARE(panel(window), firstPanel.data());
        auto malformed = snapshot(100750, {}); malformed.append('x'); apply(window, malformed); QVERIFY(firstPanel);
        malformed = snapshot(100750, {updated}); malformed.chop(1); apply(window, malformed); QVERIFY(firstPanel);
        apply(window, snapshot(101000, {})); QVERIFY(!firstPanel);
    }

    void bbrBoundsAndSubTickProbeMarkerUseLinkHistory() {
        TestCore core; WindowGuard guard; core.poll(); auto* window = guard.window.data();
        for (unsigned i = 0; i <= 120; ++i) {
            auto next = connection(17, i); auto& link = next.links[0];
            link.bbr_phase = BBR_DIAG_CRUISE; link.cwnd = 3800; link.inflight_hi = 4500;
            if (i >= 60) {
                link.bbr_event_seq = 2;
                auto& enter = link.bbr_events[0]; enter.at_tb = 1148000; enter.from = BBR_DIAG_REFILL; enter.to = BBR_DIAG_UP;
                auto& exit = link.bbr_events[1]; exit.at_tb = 1149400; exit.from = BBR_DIAG_UP; exit.to = BBR_DIAG_DOWN;
                exit.reason = BBR_DIAG_FLAT_BW; exit.hi_before = 4480; exit.hi_after = 4500;
                exit.probe.started_tb = enter.at_tb; exit.probe.hi_start = enter.hi_before = 4480;
                exit.probe.acked_bytes = 3800; exit.probe.limited_bytes = exit.probe.at_hi_bytes = 2400;
            }
            apply(window, snapshot(100000 + i * 250, {next}));
        }
        auto* row = panel(window); QVERIFY(row);
        auto* canvas = row->findChild<QWidget*>("trafficCanvas"); QVERIFY(canvas);
        auto* toggle = row->findChild<QToolButton*>("trafficSeries_1"); QVERIFY(toggle);
        QImage image = render(canvas); QCOMPARE(image.height(), 430);
        if (qEnvironmentVariableIsSet("UTUN_TRAFFIC_PREVIEW")) image.save(qEnvironmentVariable("UTUN_TRAFFIC_PREVIEW"));
        const QColor linkColor = QColor::fromHsv(35, 190, 210);
        auto coloredAroundY = [&](int y) {
            int count = 0;
            for (int dy = -2; dy <= 2; ++dy) for (int x = 95; x < image.width() - 25; ++x) {
                QColor pixel = image.pixelColor(x, y + dy);
                if (qAbs(pixel.hue() - linkColor.hue()) < 4 && pixel.saturation() > 70) ++count;
            }
            return count;
        };
        QVERIFY(coloredAroundY(qRound(100 - 76 * .76)) > 100); // cwnd
        QVERIFY(coloredAroundY(qRound(100 - 76 * .9)) > 100); // hi
        const QPoint point(qRound(canvas->width() - 16 - (130000 - 114940) / 30000.0 * (canvas->width() - 94)), 420);
        QCOMPARE(image.pixelColor(point), QColor("#d18841"));
        QHelpEvent tooltip(QEvent::ToolTip, point, canvas->mapToGlobal(point)); QApplication::sendEvent(canvas, &tooltip);
        QVERIFY(QToolTip::text().contains("Delivery rate stopped growing"));
        QVERIFY(QToolTip::text().contains("4480 → 4500 B"));
        QVERIFY(QToolTip::text().contains("At hi 2400"));
        QToolTip::hideText();
        QTest::mouseClick(toggle, Qt::LeftButton);
        QCOMPARE(render(canvas).height(), 386);
    }

    void hideCloseDetachAndConnectionMonitorDoNotStealCallbacks() {
        TestCore core; WindowGuard first; core.poll(); auto* window = first.window.data();
        QPointer<ConnMonitorWindow> monitor = ConnMonitorWindow::showMonitor(); monitor->findChild<QTimer*>()->stop();
        apply(window, snapshot(100000, {connection(17)})); QVERIFY(panel(window));
        window->hide(); QVERIFY(!window->findChild<QTimer*>()->isActive());
        apply(window, snapshot(100250, {})); QVERIFY(panel(window));
        QCOMPARE(NetworkTrafficWindow::showMonitor(), window); window->findChild<QTimer*>()->stop(); core.poll();
        QVERIFY(!panel(window));
        window->close(); WindowGuard second;
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete); QVERIFY(!first.window);
        core.poll(); apply(second.window, snapshot(101000, {connection(17)})); QVERIFY(panel(second.window));
        delete monitor.data();
        uint64_t id = 0; QCOMPARE(gui_bridge_request_network_stats(&id), 1);
        gui_bridge_set_inst(nullptr); QCOMPARE(gui_bridge_request_network_stats(&id), 0);
        gui_bridge_set_inst(&core.instance); QCOMPARE(gui_bridge_request_network_stats(&id), 1); core.poll();
    }
};

QTEST_MAIN(NetworkTrafficTest)
#include "test_network_traffic.moc"
