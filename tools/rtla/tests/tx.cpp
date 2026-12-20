#include "test_support.h"
#include "tx_sender.h"

#include <cmath>

using namespace rtla_test;

int main() {
#ifdef _WIN32
    WSADATA wsa{};
    CHECK(WSAStartup(MAKEWORD(2, 2), &wsa) == 0);
#endif
    Udp wire, freePort;
    const auto destination = freePort.key();
    freePort.close();
    Engine rx(0);
    Config cfg;
    cfg.listen = destination; cfg.passthru = false; cfg.minMs = 30;
    CHECK(rx.setConfig(cfg).empty());
    CHECK(rx.start(48000, 1, 960));
    rx.setProcessing(true);
    std::array<float, 960> out{};
    float* channel[] = {out.data()};
    rx.process(nullptr, 1, channel, 960, true);
    CHECK(waitFor([&] { return rx.audioStatus().listenState == ListenState::open; }));

    TxConfig txCfg;
    TxSender tx;
    CHECK(!tx.start(txCfg, 48000, 1, 960).empty());
    txCfg.to[0] = {{0, 0, 0, 0}, 1234};
    CHECK(!tx.start(txCfg, 48000, 1, 960).empty());
    txCfg.to = {wire.key(), destination, {}};
    CHECK(parseName("Standalone TX", txCfg.name));
    CHECK(tx.start(txCfg, 48000, 1, 960).empty());
    CHECK(waitFor([&] { return tx.status().state == TxState::ready; }));
    CHECK(tx.status().packetFrames == 120);
    CHECK(tx.submit(nullptr, 960) == TxSubmit::invalid);
    std::array<float, 960> mic{};
    mic.fill(.25f);
    bool received = false;
    auto tick = steady_clock::now();
    for (unsigned i = 0; i < 16; ++i) {
        CHECK(tx.submit(mic.data(), 960) == TxSubmit::queued);
        std::this_thread::sleep_until(tick += milliseconds(20));
        rx.process(nullptr, 1, channel, 960, true);
        received |= std::count_if(out.begin(), out.end(), [](float s) { return std::abs(s - .25f) < .02f; }) > 700;
    }
    CHECK(received);
    CHECK(tx.status().datagrams > 20);
    CHECK(tx.status().sendErrors == 0 && tx.status().droppedFrames == 0);
    tx.stop();
    CHECK(tx.status().state == TxState::off);
    CHECK(tx.submit(mic.data(), 960) == TxSubmit::notReady);

    std::array<uint8_t, maxDatagram> data{};
    sockaddr_in peer{};
    while (wire.take(data.data(), peer, 0) > 0) {}
    CHECK(wire.take(data.data(), peer, 30) == 0);
    CHECK(tx.start(txCfg, 48000, 1, 960).empty());
    CHECK(waitFor([&] { return tx.status().state == TxState::ready; }));
    mic.fill(-.5f);
    const auto submitted = steady_clock::now();
    CHECK(tx.submit(mic.data(), 960) == TxSubmit::queued);
    const auto bytes = wire.take(data.data(), peer, 200);
    CHECK(bytes > 0);
    Packet packet;
    CHECK(!parsePacket(data.data(), size_t(bytes), packet));
    CHECK(packet.channels == 1 && packet.seq == 0 && packet.frames == 120);
    std::array<float, maxSamples> decoded{};
    CHECK(decodeBlock(packet, packet.current, decoded.data()) == 0);
    CHECK(std::all_of(decoded.begin(), decoded.begin() + packet.frames, [](float s) { return s == -.5f; }));
    for (unsigned seq = 1; seq < 8; ++seq) {
        const auto n = wire.take(data.data(), peer, 200);
        CHECK(n > 0 && !parsePacket(data.data(), size_t(n), packet));
        CHECK(packet.seq == seq && packet.frames == 120);
    }
    const auto span = duration_cast<microseconds>(steady_clock::now() - submitted);
    std::printf("Standalone TX 960 PCM frames over 8 UDP packets: %.2f ms from submit to final packet\n", span.count() / 1000.);
    CHECK(span >= milliseconds(15)); // 7 межпакетных интервалов по 2,5 мс, а не мгновенная пачка.

    // После настоящего простоя старый курсор RX уже ушёл вперёд. Новый порт создаёт новую шкалу PCM.
    const auto oldPort = peer.sin_port;
    std::this_thread::sleep_for(milliseconds(80));
    mic.fill(.125f);
    CHECK(tx.submit(mic.data(), 960) == TxSubmit::queued);
    const auto resumed = wire.take(data.data(), peer, 200);
    CHECK(resumed > 0 && !parsePacket(data.data(), size_t(resumed), packet));
    CHECK(peer.sin_port != oldPort && packet.seq == 0);
    CHECK(decodeBlock(packet, packet.current, decoded.data()) == 0);
    CHECK(decoded.front() == .125f);
    tx.stop(); rx.stop(); wire.close();
#ifdef _WIN32
    WSACleanup();
#endif
    std::puts("Standalone RTLA TX: validation, existing receiver, stop/restart: PASS");
}
