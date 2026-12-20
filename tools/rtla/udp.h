/* Общие IPv4-сокеты RTLA. Роли разделяют эксклюзивный аудио RX и общий порт обнаружения. */
#pragma once

#include "engine.h"

#ifdef _WIN32
#include <winsock2.h>
#include <windows.h>
#else
#include "../../lib/socket_compat.h"
#endif

#include <cstring>

namespace rtla {

#ifdef _WIN32
using Sock = SOCKET;
using SockLen = int;
constexpr Sock badSock = INVALID_SOCKET;
inline int ioError() { return WSAGetLastError(); }
inline bool again(int err) { return err == WSAEWOULDBLOCK || err == WSAEINTR; }
inline void closeSocket(Sock s) { if (s != badSock) closesocket(s); }
#else
using Sock = socket_t;
using SockLen = socklen_t;
constexpr Sock badSock = SOCKET_INVALID;
inline int ioError() { return socket_get_error(); }
inline bool again(int err) { return err == EAGAIN || err == EWOULDBLOCK || err == EINTR; }
inline void closeSocket(Sock s) { if (s != badSock) socket_close_owned(s); }
#endif

inline sockaddr_in address(const Endpoint& e) {
    sockaddr_in a{}; a.sin_family = AF_INET; a.sin_port = htons(e.port);
    std::memcpy(&a.sin_addr, e.ip.data(), e.ip.size());
    return a;
}

inline Endpoint endpoint(const sockaddr_in& a) {
    Endpoint e; e.port = ntohs(a.sin_port);
    std::memcpy(e.ip.data(), &a.sin_addr, e.ip.size());
    return e;
}

enum class UdpRole { audioRx, audioTx, discoveryRx, broadcastTx };

// Привязывает неблокирующий сокет. port=0 получает выделенный ОС порт; при ошибке сокет уже закрыт.
inline Sock openUdp(const Endpoint& e, UdpRole role, int& error) {
    const Sock s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == badSock) { error = ioError(); return s; }
    const int enabled = 1;
    const auto set = [&](int option) { return setsockopt(s, SOL_SOCKET, option, reinterpret_cast<const char*>(&enabled), sizeof(enabled)) == 0; };
#ifdef _WIN32
    u_long mode = 1;
    bool ok = ioctlsocket(s, FIONBIO, &mode) == 0;
    if (ok && role == UdpRole::audioRx) ok = set(SO_EXCLUSIVEADDRUSE);
#else
    bool ok = fcntl(s, F_SETFL, O_NONBLOCK) == 0;
#endif
    if (ok && role == UdpRole::discoveryRx) ok = set(SO_REUSEADDR);
    if (ok && role == UdpRole::broadcastTx) ok = set(SO_BROADCAST);
    if (ok && (role == UdpRole::audioRx || role == UdpRole::audioTx)) {
        const int buffer = 512 * 1024;
        if (setsockopt(s, SOL_SOCKET, role == UdpRole::audioRx ? SO_RCVBUF : SO_SNDBUF,
                reinterpret_cast<const char*>(&buffer), sizeof(buffer)) != 0)
            log("WARN", "audio UDP buffer rx=%d os_error=%d", int(role == UdpRole::audioRx), ioError());
    }
    const auto a = address(e);
    if (ok && bind(s, reinterpret_cast<const sockaddr*>(&a), sizeof(a)) == 0) { error = 0; return s; }
    error = ioError(); closeSocket(s); return badSock;
}

} // namespace rtla
