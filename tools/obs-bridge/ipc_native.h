/* Native transport for the OBS worker. No Qt or OBS dependency. Calls never run in a raw callback. */
#pragma once
#include "protocol.h"
#include <algorithm>
#include <chrono>
#include <cstring>
#ifndef _WIN32
#include <cerrno>
#include <fcntl.h>
#include <poll.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#endif

namespace obsipc {
class Socket {
#ifdef _WIN32
    HANDLE m_fd = INVALID_HANDLE_VALUE;
    HANDLE m_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    int transfer(void* data, unsigned length, bool write) {
        OVERLAPPED operation{}; operation.hEvent = m_event; ResetEvent(m_event);
        DWORD done = 0;
        const auto ok = write ? WriteFile(m_fd, data, length, &done, &operation) : ReadFile(m_fd, data, length, &done, &operation);
        if (ok) return int(done);
        if (GetLastError() != ERROR_IO_PENDING) return -1;
        if (WaitForSingleObject(m_event, 150) != WAIT_OBJECT_0) {
            CancelIoEx(m_fd, &operation); GetOverlappedResult(m_fd, &operation, &done, TRUE); return -1;
        }
        return GetOverlappedResult(m_fd, &operation, &done, FALSE) ? int(done) : -1;
    }
#else
    int m_fd = -1;
#endif
public:
    Socket() = default;
    Socket(const Socket&) = delete;
    Socket& operator=(const Socket&) = delete;
    ~Socket() {
        close();
#ifdef _WIN32
        if (m_event) CloseHandle(m_event);
#endif
    }
    void close() {
#ifdef _WIN32
        if (m_fd != INVALID_HANDLE_VALUE) CloseHandle(m_fd);
        m_fd = INVALID_HANDLE_VALUE;
#else
        if (m_fd >= 0) ::close(m_fd);
        m_fd = -1;
#endif
    }
    bool connect() {
        close(); const auto name = endpoint();
#ifdef _WIN32
        if (name.empty() || !m_event) return false;
        m_fd = CreateFileW((L"\\\\.\\pipe\\" + name).c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
            FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
        return m_fd != INVALID_HANDLE_VALUE;
#else
        sockaddr_un address{}; address.sun_family = AF_UNIX;
        if (name.size() >= sizeof(address.sun_path)) return false;
        std::memcpy(address.sun_path, name.c_str(), name.size() + 1);
        m_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
        if (m_fd < 0) return false;
        struct ucred peer{}; socklen_t length = sizeof(peer);
        if (::connect(m_fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0
            || getsockopt(m_fd, SOL_SOCKET, SO_PEERCRED, &peer, &length) != 0 || peer.uid != geteuid()) { close(); return false; }
        return true;
#endif
    }
    // 0 означает нет байтов, -1 — разрыв/ошибка.
    int read(void* data, unsigned length) {
#ifdef _WIN32
        DWORD avail = 0;
        if (!PeekNamedPipe(m_fd, nullptr, 0, nullptr, &avail, nullptr)) return -1;
        return !avail ? 0 : transfer(data, std::min(unsigned(avail), length), false);
#else
        const auto n = recv(m_fd, data, length, 0);
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return 0;
        return n > 0 ? int(n) : -1;
#endif
    }
    bool write(const void* data, unsigned length) {
        auto* p = static_cast<const uint8_t*>(data);
        const auto limit = std::chrono::steady_clock::now() + std::chrono::milliseconds(150);
        while (length) {
            if (std::chrono::steady_clock::now() >= limit) return false;
#ifdef _WIN32
            const auto n = transfer(const_cast<uint8_t*>(p), length, true);
#else
            const auto n = send(m_fd, p, length, MSG_NOSIGNAL);
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
                pollfd fd{m_fd, POLLOUT, 0};
                const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(limit - std::chrono::steady_clock::now());
                if (poll(&fd, 1, std::max(0, int(remaining.count()))) == 1 && (fd.revents & POLLOUT)) continue;
            }
#endif
            if (n <= 0) return false;
            p += n; length -= unsigned(n);
        }
        return true;
    }
};

class Mapping {
    uint8_t* m_data = nullptr;
public:
    Mapping() = default;
    Mapping(const Mapping&) = delete;
    Mapping& operator=(const Mapping&) = delete;
    ~Mapping() { close(); }
    uint8_t* data() const { return m_data; }
    bool open(const std::string& name) {
        close();
        if (name.empty() || name.find('\0') != std::string::npos) return false;
#ifdef _WIN32
        const int chars = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, name.c_str(), -1, nullptr, 0);
        if (!chars) return false;
        std::wstring wide(chars, L'\0'); MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, name.c_str(), -1, wide.data(), chars);
        if (wide.rfind(L"Local\\vibechat-obs-", 0) != 0) return false;
        auto mapping = OpenFileMappingW(FILE_MAP_WRITE, FALSE, wide.c_str());
        if (!mapping) return false;
        m_data = static_cast<uint8_t*>(MapViewOfFile(mapping, FILE_MAP_WRITE, 0, 0, MapBytes)); CloseHandle(mapping);
#else
        const int fd = ::open(name.c_str(), O_RDWR | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
        if (fd < 0) return false;
        struct stat st{};
        if (!fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_uid == geteuid() && !(st.st_mode & 077) && st.st_size == MapBytes) {
            void* p = mmap(nullptr, MapBytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
            if (p != MAP_FAILED) m_data = static_cast<uint8_t*>(p);
        }
        ::close(fd);
#endif
        return m_data;
    }
    void close() {
        if (!m_data) return;
#ifdef _WIN32
        UnmapViewOfFile(m_data);
#else
        munmap(m_data, MapBytes);
#endif
        m_data = nullptr;
    }
};
}
