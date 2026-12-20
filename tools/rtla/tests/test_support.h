#pragma once

#include "engine.h"

#ifdef _WIN32
#include <winsock2.h>
#else
#include "../../../lib/socket_compat.h"
#endif

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <thread>

#define CHECK(expr) do { if (!(expr)) { std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #expr); std::exit(1); } } while (0)

namespace rtla_test {
using namespace rtla;
using namespace std::chrono;

struct Udp {
#ifdef _WIN32
    using Socket = SOCKET;
    using Len = int;
    static constexpr Socket invalid = INVALID_SOCKET;
#else
    using Socket = socket_t;
    using Len = socklen_t;
    static constexpr Socket invalid = SOCKET_INVALID;
#endif
    Socket fd = invalid;
    sockaddr_in local{};

    Udp() {
        fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        CHECK(fd != invalid);
        local.sin_family = AF_INET; local.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        CHECK(bind(fd, reinterpret_cast<sockaddr*>(&local), sizeof(local)) == 0);
        Len size = sizeof(local);
        CHECK(getsockname(fd, reinterpret_cast<sockaddr*>(&local), &size) == 0);
    }
    Udp(const Udp&) = delete;
    Udp& operator=(const Udp&) = delete;
    ~Udp() { close(); }

    Endpoint key() const { return {{127, 0, 0, 1}, ntohs(local.sin_port)}; }
    void close() {
        if (fd == invalid) return;
#ifdef _WIN32
        closesocket(fd);
#else
        socket_close_owned(fd);
#endif
        fd = invalid;
    }

    void push(const sockaddr_in& destination, const Packet& p, const float* current, const float* previous) {
        std::array<uint8_t, maxDatagram> data{};
        const auto n = int(writePacket(data.data(), p, current, previous));
        CHECK(sendto(fd, reinterpret_cast<const char*>(data.data()), n, 0, reinterpret_cast<const sockaddr*>(&destination), sizeof(destination)) == n);
    }

    int take(uint8_t* data, sockaddr_in& from, unsigned waitMs) {
        fd_set read; FD_ZERO(&read); FD_SET(fd, &read);
        timeval timeout{long(waitMs / 1000), long(waitMs % 1000 * 1000)};
#ifdef _WIN32
        const int ready = select(0, &read, nullptr, nullptr, &timeout);
#else
        const int ready = select(fd + 1, &read, nullptr, nullptr, &timeout);
#endif
        if (ready <= 0) return ready;
        Len size = sizeof(from);
        return int(recvfrom(fd, reinterpret_cast<char*>(data), maxDatagram, 0, reinterpret_cast<sockaddr*>(&from), &size));
    }
};

inline SourceStats source(const Engine& rx, const Endpoint& peer) {
    const auto stats = rx.sourceStats();
    const auto it = std::find_if(stats.begin(), stats.end(), [&](const auto& s) { return s.peer == peer; });
    return it != stats.end() ? *it : SourceStats{};
}

template<class Ready>
bool waitFor(Ready ready, milliseconds timeout = milliseconds(200)) {
    const auto deadline = steady_clock::now() + timeout;
    do {
        if (ready()) return true;
        std::this_thread::sleep_for(milliseconds(2));
    } while (steady_clock::now() < deadline);
    return ready();
}

} // namespace rtla_test
