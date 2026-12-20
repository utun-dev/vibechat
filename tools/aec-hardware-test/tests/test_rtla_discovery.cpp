#include "tx_panel.h"
#include "test_support.h"

#include <QApplication>

using namespace rtla_test;

int main(int argc, char** argv) {
    QApplication app(argc, argv);
#ifdef _WIN32
    WSADATA wsa{};
    CHECK(WSAStartup(MAKEWORD(2, 2), &wsa) == 0);
#endif
    {
        Udp discoveryPort, firstReceiver, secondReceiver;
        const auto discovery = discoveryPort.key().port;
        discoveryPort.close();
        TxPanel panel(QStringLiteral("AEC test"), nullptr, discovery);
        CHECK(panel.firstDiscovered().isEmpty());
        Discovery first(discovery), second(discovery);
        first.start();
        first.setListener(firstReceiver.key());
        const auto firstAddress = QString::fromStdString(endpointText(firstReceiver.key()));
        CHECK(waitFor([&] { return panel.firstDiscovered() == firstAddress; }));
        second.start();
        second.setListener(secondReceiver.key());
        panel.setDestination(firstAddress);
        CHECK(panel.firstDiscovered() == firstAddress);
        CHECK(panel.destination() == firstAddress);
        first.stop();
        const auto secondAddress = QString::fromStdString(endpointText(secondReceiver.key()));
        CHECK(waitFor([&] { return panel.firstDiscovered() == secondAddress; }));
        CHECK(panel.destination() == firstAddress); // Смена списка не переключает уже выбранный TX.
    }
#ifdef _WIN32
    WSACleanup();
#endif
    std::puts("RTLA auto-selection uses the first discovered receiver and does not replace the selected address: PASS");
}
