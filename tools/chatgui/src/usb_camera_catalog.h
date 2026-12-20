/* Каталог камер, поддерживаемых прямым USB-захватом. Перечисление не захватывает интерфейсы. */
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace UsbCamera {
struct Mode {
    int width = 0, height = 0, fps = 0;
};
struct Device {
    std::string id, name; // ID источника VibeChat и название в GUI.
    std::vector<Mode> modes;
    uint16_t vendor = 0, product = 0; // USB VID/PID.
    uint8_t bus = 0, address = 0; // Текущие номера для /dev/bus/usb, address меняется при переподключении.
    std::string port; // Физическая цепочка портов в формате sysfs, например 3-1.2.
};

// Вернуть совместимые устройства и их режимы. openId — уже открытая здесь камера, повторная проба WinUSB не нужна.
std::vector<Device> devices(const std::string& openId = {});
}
