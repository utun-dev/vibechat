/* RTLA TX с реальным UDP и общим с плагином форматом пакетов. */
#pragma once

#include "protocol.h"
#include <QUdpSocket>
#include <atomic>
#include <chrono>
#include <cmath>
#include <thread>

inline bool rtlaTestPortFree(quint16 port) {
    QUdpSocket probe; return probe.bind(QHostAddress::LocalHost, port, QUdpSocket::DontShareAddress);
}

class RtlaSenderFixture {
public:
    RtlaSenderFixture(quint16 port, bool mono, std::string label = "Test DAW") : m_worker([this, port, mono, label = std::move(label)] {
        QUdpSocket socket;
        rtla::Packet packet;
        packet.rateIndex = mono ? 0 : 1; packet.channels = mono ? 1 : 2;
        packet.frames = mono ? 220 : 128; packet.float32 = !mono; packet.redundant = mono;
        const auto period = std::chrono::microseconds(packet.frames * 1000000 / rtla::rates[packet.rateIndex]);
        auto next = std::chrono::steady_clock::now();
        unsigned samples = 0;
        std::array<float, rtla::maxSamples> pcm{}, previous{};
        std::array<uint8_t, rtla::maxDatagram> bytes;
        while (!m_stop.load()) {
            for (unsigned i = 0; i < packet.frames; ++i) {
                const float tone = std::sin(6.283185307 * 440.0 * samples++ / rtla::rates[packet.rateIndex]);
                pcm[i * packet.channels] = .6f * tone;
                if (!mono) pcm[i * 2 + 1] = .03f * tone;
            }
            if (packet.seq % 80 == 0) packet.name = std::string_view(label); else packet.name.reset();
            const auto length = rtla::writePacket(bytes.data(), packet, pcm.data(), previous.data());
            // Сетевой пропуск должен восстанавливаться из следующего пакета и учитываться в RX.
            if (packet.seq != 12 || !mono)
                socket.writeDatagram(reinterpret_cast<const char*>(bytes.data()), length, QHostAddress::LocalHost, port);
            pcm.swap(previous); ++packet.seq;
            next += period; std::this_thread::sleep_until(next);
        }
    }) {}

    ~RtlaSenderFixture() { m_stop = true; m_worker.join(); }
private:
    std::atomic<bool> m_stop{false};
    std::thread m_worker;
};
