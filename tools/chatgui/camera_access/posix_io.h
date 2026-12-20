/* Владение файловым дескриптором и синхронное чтение/запись Linux CLI. Ошибки возвращаются исключением. */
#pragma once

#include <cerrno>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <unistd.h>

namespace CameraAccess {
class Fd {
public:
    explicit Fd(int fd = -1) : m_fd(fd) {}

    ~Fd() { if (m_fd >= 0) close(m_fd); }

    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
    Fd(Fd&& other) noexcept : m_fd(std::exchange(other.m_fd, -1)) {}
    Fd& operator=(Fd&& other) noexcept {
        std::swap(m_fd, other.m_fd);
        return *this;
    }
    int get() const { return m_fd; }
    explicit operator bool() const { return m_fd >= 0; }
private:
    int m_fd;
};

[[noreturn]] inline void ioError(const std::string& context) {
    throw std::system_error(errno, std::generic_category(), context);
}

// Прочитать до EOF, не принимая больше limit байтов.
inline std::string readAll(int fd, size_t limit, const std::string& context) {
    std::string result;
    char buffer[4096];
    for (;;) {
        const auto count = read(fd, buffer, sizeof(buffer));
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) ioError(context);
        if (!count) return result;
        if (size_t(count) > limit - result.size()) throw std::runtime_error(context + ": слишком много данных");
        result.append(buffer, size_t(count));
    }
}

// Записать всё сообщение, включая случай частичной записи или EINTR.
inline void writeAll(int fd, std::string_view data, const std::string& context) {
    while (!data.empty()) {
        const auto count = write(fd, data.data(), data.size());
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) ioError(context);
        if (!count) throw std::runtime_error(context + ": запись не продвинулась");
        data.remove_prefix(size_t(count));
    }
}
}
