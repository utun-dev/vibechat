#include "posix_io.h"
#include "rules.h"
#include "workflow.h"
#include "../src/usb_camera_catalog.h"
#include "debug_config.h"

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <fstream>
#include <grp.h>
#include <iostream>
#include <pwd.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>

namespace {
using namespace CameraAccess;
const std::filesystem::path RulesDirectory = "/etc/udev/rules.d";
constexpr char Getfacl[] = "/usr/bin/getfacl", Setfacl[] = "/usr/bin/setfacl", Udevadm[] = "/usr/bin/udevadm";

struct Account {
    uid_t uid;
    gid_t gid;
    std::string name;
};

struct Camera {
    UsbCamera::Device usb;
    std::string node, sysfs, name, serial;
    Fd fd; // Фиксирует inode выбранного узла, даже если USB-адрес будет занят другим устройством.
    struct stat status;
};

unsigned waitChild(pid_t child) {
    int status;
    while (waitpid(child, &status, 0) < 0) {
        if (errno != EINTR) ioError("Дождаться завершения процесса");
    }
    return WIFEXITED(status) ? unsigned(WEXITSTATUS(status)) : 128u + WTERMSIG(status);
}

[[noreturn]] void childError(const char* stage) {
    std::perror(stage); _exit(1);
}

std::string runTool(std::initializer_list<std::string> args, int inherit = -1, bool capture = false) {
    std::vector<char*> argv;
    for (const auto& arg : args) argv.push_back(const_cast<char*>(arg.c_str()));
    argv.push_back(nullptr);
    Fd reader, writer;
    if (capture) {
        int ends[2];
        if (pipe2(ends, O_CLOEXEC) < 0) ioError("Создать канал для " + *args.begin());
        reader = Fd(ends[0]); writer = Fd(ends[1]);
    }
    std::cout.flush();
    const auto pid = fork();
    if (pid < 0) ioError("Запустить " + *args.begin());
    if (!pid) {
        if (capture && dup2(writer.get(), STDOUT_FILENO) < 0) childError("dup2");
        if (inherit >= 0 && fcntl(inherit, F_SETFD, 0) < 0) childError("fcntl");
        execv(argv[0], argv.data()); childError(argv[0]);
    }
    writer = Fd();
    std::string result;
    try {
        if (capture) result = readAll(reader.get(), 64 * 1024, "Прочитать вывод " + *args.begin());
    } catch (...) {
        reader = Fd(); waitChild(pid); throw;
    }
    const auto code = waitChild(pid);
    if (code) throw std::runtime_error(*args.begin() + ": код завершения " + std::to_string(code));
    return result;
}

Account account(const char* login) {
    const auto* entry = getpwnam(login);
    if (!entry || !entry->pw_uid || entry->pw_uid == uid_t(-1))
        throw std::runtime_error("Укажите существующего пользователя, отличного от root (UID 0)");
    return {entry->pw_uid, entry->pw_gid, entry->pw_name};
}

Account chooseAccount(const char* login) {
    if (login) return account(login);
    if (const char* sudoUid = std::getenv("SUDO_UID")) {
        const auto value = std::string_view(sudoUid);
        const auto end = value.data() + value.size();
        uid_t uid = 0;
        const auto parsed = std::from_chars(value.data(), end, uid);
        if (parsed.ec == std::errc{} && parsed.ptr == end && uid && uid != uid_t(-1)) {
            if (const auto* entry = getpwuid(uid)) return {entry->pw_uid, entry->pw_gid, entry->pw_name};
        }
        std::cerr << "Не удалось определить пользователя из SUDO_UID.\n";
    }
    std::cout << "Логин пользователя, которому нужен доступ: " << std::flush;
    std::string requested;
    if (!std::getline(std::cin, requested)) throw std::runtime_error("Логин не указан");
    return account(requested.c_str());
}

std::string attribute(const std::string& sysfs, const char* name) {
    std::ifstream file(sysfs + '/' + name);
    std::string value;
    std::getline(file, value);
    return value;
}

std::string usbId(const UsbCamera::Device& usb) {
    char text[10];
    std::snprintf(text, sizeof(text), "%04x:%04x", unsigned(usb.vendor), unsigned(usb.product));
    return text;
}

bool sameNode(const struct stat& a, const struct stat& b) {
    return S_ISCHR(b.st_mode) && a.st_dev == b.st_dev && a.st_ino == b.st_ino && a.st_rdev == b.st_rdev;
}

bool current(const Camera& camera) {
    struct stat status{};
    if (lstat(camera.node.c_str(), &status) < 0) {
        if (errno == ENOENT) return false;
        ioError("Проверить " + camera.node);
    }
    return sameNode(camera.status, status);
}

Camera identify(UsbCamera::Device usb) {
    char node[40];
    std::snprintf(node, sizeof(node), "/dev/bus/usb/%03u/%03u", unsigned(usb.bus), unsigned(usb.address));
    Fd fd(open(node, O_PATH | O_NOFOLLOW | O_CLOEXEC));
    if (!fd) ioError(std::string("Открыть ") + node);
    struct stat status{};
    if (fstat(fd.get(), &status) < 0) ioError(std::string("Проверить ") + node);
    if (!S_ISCHR(status.st_mode)) throw std::runtime_error(std::string(node) + ": не символьное устройство");
    const auto sysLink = "/sys/dev/char/" + std::to_string(major(status.st_rdev)) + ':' + std::to_string(minor(status.st_rdev));
    const auto sysfs = std::filesystem::canonical(sysLink).string();
    if (std::filesystem::path(sysfs).filename() != usb.port ||
        attribute(sysfs, "idVendor") + ':' + attribute(sysfs, "idProduct") != usbId(usb) ||
        attribute(sysfs, "busnum") != std::to_string(usb.bus) || attribute(sysfs, "devnum") != std::to_string(usb.address))
        throw std::runtime_error(std::string(node) + ": USB-устройство изменилось при перечислении");
    auto name = attribute(sysfs, "product");
    if (name.empty()) name = usb.name;
    for (char& ch : name) if (unsigned(ch) < 32 || unsigned(ch) > 126) ch = '?';
    const auto serial = attribute(sysfs, "serial");
    return {std::move(usb), node, sysfs, std::move(name), serial, std::move(fd), status};
}

bool grant(const Camera& camera, const Account& user) {
    if (!current(camera)) return false;
    const auto boundPath = "/proc/self/fd/" + std::to_string(camera.fd.get());
    const auto entry = "u:" + std::to_string(user.uid) + ":rw";
    const auto readAcl = [&] {
        return runTool({Getfacl, "--absolute-names", "--omit-header", "--numeric", "--all-effective", "--", boundPath},
            camera.fd.get(), true);
    };
    std::cout << "Камера " << camera.name << " [" << usbId(camera.usb) << ", порт " << camera.usb.port << "]\n"
              << "Узел " << camera.node << ", пользователь " << user.name << " (UID " << user.uid << ").\n";
    const auto before = readAcl();
    std::cout << "ACL до изменения:\n" << before;
    if (!current(camera)) return false;
    runTool({Setfacl, "-m", entry, "--", boundPath}, camera.fd.get());
    std::cout << "Запись " << entry << " применена к " << camera.node << ".\n";
    const auto after = readAcl();
    if (after == before) std::cout << "ACL не изменился, эта запись уже была установлена.\n";
    else std::cout << "ACL после изменения:\n" << after;
    if (!current(camera)) return false;
    std::cout.flush();
    const auto pid = fork();
    if (pid < 0) ioError("Запустить проверку доступа пользователя");
    if (!pid) {
        if (initgroups(user.name.c_str(), user.gid) < 0 || setgid(user.gid) < 0 || setuid(user.uid) < 0)
            childError("Переключиться на указанного пользователя");
        Fd opened(open(camera.node.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW));
        if (!opened) childError("Открыть USB-узел от имени пользователя");
        struct stat status{};
        if (fstat(opened.get(), &status) < 0) childError("Проверить открытый USB-узел");
        _exit(sameNode(camera.status, status) ? 0 : 2);
    }
    const auto verified = waitChild(pid);
    if (!current(camera) || verified == 2) return false;
    if (verified) throw std::runtime_error("ACL изменён, но открыть узел от имени " + user.name + " не удалось");
    std::cout << "Проверено: " << user.name << " открывает " << camera.node << " на чтение и запись.\n";
    return true;
}

std::string property(std::string_view text, std::string_view key) {
    while (!text.empty()) {
        const auto newline = text.find('\n');
        const auto line = text.substr(0, newline);
        if (line.starts_with(key)) return std::string(line.substr(key.size()));
        if (newline == std::string_view::npos) break;
        text.remove_prefix(newline + 1);
    }
    return {};
}

Selector selector(const Camera& camera, const std::vector<Camera>& cameras) {
    const bool ambiguous = std::count_if(cameras.begin(), cameras.end(), [&](const auto& other) {
        return other.usb.vendor == camera.usb.vendor && other.usb.product == camera.usb.product && other.serial == camera.serial;
    }) > 1;
    if (!ambiguous && literal(camera.serial)) return {true, camera.serial};
    auto path = property(runTool({Udevadm, "info", "--query=property", "--path", camera.sysfs}, -1, true), "ID_PATH=");
    if (path.empty()) path = property(runTool({Udevadm, "test-builtin", "path_id", camera.sysfs}, -1, true), "ID_PATH=");
    if (!literal(path)) throw std::runtime_error("Не удалось определить точный физический порт для правила udev");
    return {false, std::move(path)};
}

void reloadRules() {
    try {
        runTool({Udevadm, "control", "--reload-rules"});
    } catch (const std::exception& error) {
        throw std::runtime_error(std::string("Не удалось перечитать udev. Проверьте udev и повторите udevadm control --reload-rules: ") + error.what());
    }
    std::cout << "udev перечитал правила. Подключённые устройства не перезапускались.\n";
}

void persist(const Camera& camera, const Account& user, const std::vector<Camera>& cameras) {
    if (!current(camera)) throw std::runtime_error("Камера отключилась, правило udev не изменено");
    const Rule rule{camera.usb.vendor, camera.usb.product, selector(camera, cameras), user.uid};
    if (!current(camera)) throw std::runtime_error("Камера сменилась, правило udev не изменено");
    const auto path = RulesDirectory / RuleFile;
    const bool changed = saveRule(RulesDirectory, rule);
    std::cout << (changed ? "Записано правило в " : "Такое правило уже есть в ") << path.string() << ":\n"
              << ruleLine(rule) << '\n';
    if (!rule.selector.serial) std::cout << "Автодоступ привязан к физическому порту " << rule.selector.value << ".\n";
    reloadRules();
}

int reset() {
    const auto path = (RulesDirectory / RuleFile).string();
    if (resetRules(RulesDirectory)) {
        std::cout << "Удалены все правила утилиты из " << path << ".\n";
        std::cout << "Сторонние правила и ACL подключённых устройств не менялись.\n";
        reloadRules();
        std::cout << "Переподключите камеру для пересчёта прав.\n";
    } else std::cout << "Правил утилиты нет: " << path << ". Изменений нет.\n";
    return 0;
}

void usage(std::ostream& out) {
    out << "sudo vibechat-camera-access [--user ЛОГИН]\n"
           "sudo vibechat-camera-access --reset\n"
           "Выдаёт пользователю доступ к выбранной камере USB (direct) и предлагает сохранить правило udev.\n"
           "--reset удаляет только правила этой утилиты, не меняя ACL подключённых камер.\n";
}
}

int main(int argc, char** argv) {
    if (argc == 2 && std::string_view(argv[1]) == "--help") { usage(std::cout); return 0; }
    const bool clear = argc == 2 && std::string_view(argv[1]) == "--reset";
    const bool withUser = argc == 3 && std::string_view(argv[1]) == "--user";
    if (argc != 1 && !clear && !withUser) { usage(std::cerr); return 2; }
    if (geteuid() != 0) { std::cerr << "Утилита меняет права устройств. Запустите её через sudo или от root.\n"; return 1; }
    debug_config_init();
    debug_set_level(DEBUG_LEVEL_WARN);
    try {
        if (clear) return reset();
        const auto user = chooseAccount(withUser ? argv[2] : nullptr);
        std::cout << "Получатель доступа: " << user.name << " (UID " << user.uid << ").\n";
        std::vector<Camera> cameras;
        const Actions actions{
            [&] {
                cameras.clear();
                for (auto& usb : UsbCamera::devices()) {
                    try {
                        cameras.push_back(identify(std::move(usb)));
                    } catch (const std::runtime_error& error) {
                        std::cerr << "USB-каталог: " << error.what() << '\n';
                    }
                }
                std::vector<std::string> labels;
                for (const auto& camera : cameras)
                    labels.push_back(camera.name + " [" + usbId(camera.usb) + ", порт " + camera.usb.port + "]  " + camera.node);
                return labels;
            },
            [&](size_t index) { return grant(cameras[index], user); },
            [&](size_t index) { persist(cameras[index], user, cameras); }
        };
        return chooseAndGrant(std::cin, std::cout, actions);
    } catch (const std::exception& error) {
        std::cerr << "Ошибка: " << error.what() << '\n';
        return 1;
    }
}
