/* Хранилище помеченных правил автодоступа к USB Direct. Чужие правила не читаются и не меняются. */
#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <sys/types.h>

namespace CameraAccess {
inline constexpr char RuleFile[] = "99-vibechat-camera-access.rules";
inline constexpr char RuleMarker[] = "# Managed by vibechat-camera-access v1\n";

struct Selector {
    bool serial = false; // true: ATTR{serial}, false: ENV{ID_PATH}.
    std::string value;
};

struct Rule {
    uint16_t vendor, product; // VID/PID USB-устройства.
    Selector selector; // Дополнительный точный идентификатор выбранной камеры или порта.
    uid_t uid; // UID получателя именованного ACL.
};

// Допустимое литеральное значение udev без кавычек, glob и подстановок.
bool literal(std::string_view value);

// Строка udev, выдающая ACL при добавлении USB-устройства. Некорректное правило вызывает исключение.
std::string ruleLine(const Rule& rule);

// Добавить правило в directory/RuleFile атомарно; false, если та же запись уже есть.
// Непомеченный, нетипичный или недоступный для записи файл вызывает исключение.
bool saveRule(const std::filesystem::path& directory, const Rule& rule);

// Удалить только помеченный файл в directory; false, если его не было. ACL узлов не меняются.
bool resetRules(const std::filesystem::path& directory);
}
