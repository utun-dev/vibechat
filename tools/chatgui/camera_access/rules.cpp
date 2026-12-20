#include "rules.h"
#include "posix_io.h"

#include <algorithm>
#include <cstdio>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>

namespace CameraAccess {
namespace {
constexpr std::string_view MatchUsb = "ACTION==\"add\", SUBSYSTEM==\"usb\", ENV{DEVTYPE}==\"usb_device\"";
constexpr size_t MaxRuleBytes = 1024 * 1024;

std::string model(const Rule& rule) {
    char vidPid[80];
    std::snprintf(vidPid, sizeof(vidPid), ", ATTR{idVendor}==\"%04x\", ATTR{idProduct}==\"%04x\"",
        unsigned(rule.vendor), unsigned(rule.product));
    return std::string(MatchUsb) + vidPid;
}

class RuleDirectory {
public:
    RuleDirectory(const std::filesystem::path& path, bool optional) : fd(open(path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW)) {
        if (!fd && (!optional || errno != ENOENT)) ioError("Открыть " + path.string());
        if (!fd) return;
        while (flock(fd.get(), LOCK_EX) < 0) {
            if (errno != EINTR) ioError("Заблокировать " + path.string());
        }
    }
    Fd fd; // flock живёт до закрытия открытого каталога.
};

// Под блокировкой каталога. Пустая строка означает отсутствие файла, но не чужой пустой файл.
std::string readRules(int dir, const std::string& path) {
    Fd file(openat(dir, RuleFile, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
    if (!file && errno == ENOENT) return {};
    if (!file) ioError("Открыть " + path);
    struct stat status{};
    if (fstat(file.get(), &status) < 0) ioError("Проверить " + path);
    if (!S_ISREG(status.st_mode)) throw std::runtime_error(path + ": это не обычный файл");
    const auto content = readAll(file.get(), MaxRuleBytes, "Прочитать " + path);
    if (!content.starts_with(RuleMarker)) throw std::runtime_error(path + ": нет метки утилиты, файл не изменён");
    return content;
}

bool hasLine(const std::string& content, const std::string& line) {
    return content.find("\n" + line + "\n") != std::string::npos;
}
}

bool literal(std::string_view value) {
    return !value.empty() && value.size() <= 255 && std::all_of(value.begin(), value.end(), [](unsigned char ch) {
        return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') ||
            ch == '_' || ch == '-' || ch == '.' || ch == ':' || ch == '+';
    });
}

std::string ruleLine(const Rule& rule) {
    if (!rule.uid || rule.uid == uid_t(-1) || !literal(rule.selector.value))
        throw std::runtime_error("Недопустимый UID или идентификатор USB-камеры для udev");
    const char* field = rule.selector.serial ? "ATTR{serial}" : "ENV{ID_PATH}";
    return model(rule) + ", " + field + "==\"" + rule.selector.value +
        "\", RUN+=\"/usr/bin/setfacl -m u:" + std::to_string(rule.uid) + ":rw -- $devnode\"";
}

bool saveRule(const std::filesystem::path& directory, const Rule& rule) {
    const auto line = ruleLine(rule);
    RuleDirectory dir(directory, false);
    const auto path = (directory / RuleFile).string();
    auto content = readRules(dir.fd.get(), path);
    if (hasLine(content, line)) return false;
    if (content.empty()) content = RuleMarker;
    if (content.back() != '\n') content += '\n';
    if (!rule.selector.serial) {
        const auto import = model(rule) + ", ENV{ID_PATH}==\"\", IMPORT{builtin}=\"path_id\"";
        if (!hasLine(content, import)) content += import + '\n';
    }
    content += line + '\n';
    if (content.size() > MaxRuleBytes) throw std::runtime_error(path + ": превышен размер файла правил");
    auto temporary = (directory / ".vibechat-camera-access.XXXXXX").string();
    Fd file(mkostemp(temporary.data(), O_CLOEXEC));
    if (!file) ioError("Создать временный файл для " + path);
    try {
        if (fchmod(file.get(), 0644) < 0) ioError("Установить права временного файла");
        writeAll(file.get(), content, "Записать " + path);
        if (fsync(file.get()) < 0) ioError("Сохранить " + path);
        if (renameat(AT_FDCWD, temporary.c_str(), dir.fd.get(), RuleFile) < 0) ioError("Заменить " + path);
    } catch (...) {
        if (unlink(temporary.c_str()) < 0)
            std::fprintf(stderr, "Не удалось удалить временный файл %s: %s\n", temporary.c_str(), std::generic_category().message(errno).c_str());
        throw;
    }
    return true;
}

bool resetRules(const std::filesystem::path& directory) {
    RuleDirectory dir(directory, true);
    const auto path = (directory / RuleFile).string();
    if (!dir.fd || readRules(dir.fd.get(), path).empty()) return false;
    if (unlinkat(dir.fd.get(), RuleFile, 0) < 0) ioError("Удалить " + path);
    return true;
}
}
