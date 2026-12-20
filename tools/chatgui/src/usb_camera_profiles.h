/* Внутренние UVC-профили. Каталог и захват используют один разбор дескрипторов libusb. */
#pragma once

#include "usb_camera_catalog.h"
#include <libusb.h>

namespace UsbCamera {
struct Alt {
    unsigned index, bytes, packets; // Alternate setting, размер пакета и число пакетов в миллисекунду.
};
struct Profile {
    Mode mode;
    unsigned control, stream, uvc, format, frame, endpoint; // Интерфейсы и индексы дескрипторов UVC.
    uint32_t interval, frameBytes; // Интервал в 100 нс и максимальный размер кадра.
    std::vector<Alt> alts;
    uint8_t terminal = 0, processor = 0; // Единственные Camera Terminal и Processing Unit, 0 при неоднозначности.
    uint32_t cameraControls = 0, processingControls = 0; // Младшие 24 бита bmControls из дескрипторов UVC.
};

// Стабильный ID источника для данного USB-порта, пустой, если libusb не определил порт.
std::string deviceId(libusb_device* device, const libusb_device_descriptor& descriptor);

// Совместимые MJPEG-профили активной конфигурации High-Speed устройства.
std::vector<Profile> profiles(libusb_device* device);
}
