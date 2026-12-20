#include "usb_camera_profiles.h"
#include "usb_camera_modes.h"
#include "debug_config.h"

#include <algorithm>
#include <cstdio>
#include <memory>

namespace UsbCamera {
namespace {
unsigned le16(const uint8_t* p) { return p[0] | (unsigned(p[1]) << 8); }
uint32_t le32(const uint8_t* p) { return le16(p) | (uint32_t(le16(p + 2)) << 16); }
}

// Указываем порт, а не меняющийся devnum, чтобы сохранить выбор после rebind и переподключения.
std::string deviceId(libusb_device* device, const libusb_device_descriptor& d) {
    char base[40];
    std::snprintf(base, sizeof(base), "uvc-usb:%04x:%04x:%u", d.idVendor, d.idProduct, libusb_get_bus_number(device));
    unsigned char ports[8];
    const int count = libusb_get_port_numbers(device, ports, sizeof(ports));
    if (count < 1) return {};
    std::string id = base;
    for (int i = 0; i < count; i++) id += "." + std::to_string(ports[i]);
    return id;
}

template<class Visitor>
void descriptors(const libusb_interface_descriptor& iface, Visitor visit) {
    for (int pos = 0; pos + 3 <= iface.extra_length; ) {
        const auto* p = iface.extra + pos;
        if (p[0] < 3 || p[0] > iface.extra_length - pos) break;
        if (p[1] == 0x24) visit(p, p[0]);
        pos += p[0];
    }
}

std::vector<Profile> profiles(libusb_device* device) {
    if (libusb_get_device_speed(device) != LIBUSB_SPEED_HIGH) return {};
    libusb_config_descriptor* raw = nullptr;
    if (libusb_get_active_config_descriptor(device, &raw) < 0) return {};
    std::unique_ptr<libusb_config_descriptor, decltype(&libusb_free_config_descriptor)> config(raw, libusb_free_config_descriptor);
    std::vector<Profile> result;
    for (unsigned i = 0; i < config->bNumInterfaces; ++i) {
        const auto& control = config->interface[i];
        if (!control.num_altsetting) continue;
        const auto& vc = control.altsetting[0];
        if (vc.bInterfaceClass != 14 || vc.bInterfaceSubClass != 1) continue;
        uint8_t terminal = 0, processor = 0;
        uint32_t cameraControls = 0, processingControls = 0;
        unsigned cameras = 0, processors = 0;
        descriptors(vc, [&](const uint8_t* p, unsigned bytes) {
            auto mask = [&](unsigned offset) {
                uint32_t result = 0;
                if (bytes > offset && p[offset] < bytes - offset)
                    for (unsigned i = 0; i < p[offset] && i < 3; ++i) result |= uint32_t(p[offset + 1 + i]) << (8 * i);
                return result;
            };
            if (p[2] == 2 && bytes >= 6 && le16(p + 4) == 0x0201) {
                ++cameras; terminal = p[3]; cameraControls = mask(14);
            } else if (p[2] == 5 && bytes >= 8) {
                ++processors; processor = p[3]; processingControls = mask(7);
            }
        });
        if (cameras != 1) terminal = 0; // При нескольких сенсорах не угадываем, какой из них активен.
        if (processors != 1) processor = 0;
        descriptors(vc, [&](const uint8_t* header, unsigned size) {
            if (header[2] != 1 || size < 12 || header[11] > size - 12) return;
            for (unsigned j = 0; j < config->bNumInterfaces; ++j) {
                const auto& stream = config->interface[j];
                if (!stream.num_altsetting) continue;
                const auto& vs = stream.altsetting[0];
                if (vs.bInterfaceClass != 14 || vs.bInterfaceSubClass != 2
                    || std::find(header + 12, header + 12 + header[11], vs.bInterfaceNumber) == header + 12 + header[11]) continue;
                unsigned endpoint = 0, mjpeg = 0;
                std::vector<Alt> alts;
                descriptors(vs, [&](const uint8_t* p, unsigned bytes) {
                    if (p[2] == 1 && bytes >= 7 && (p[6] & 0x80)) {
                        endpoint = p[6];
                        for (int a = 0; a < stream.num_altsetting; ++a) {
                            const auto& alt = stream.altsetting[a];
                            for (unsigned e = 0; e < alt.bNumEndpoints; ++e) {
                                const auto& ep = alt.endpoint[e];
                                if (ep.bEndpointAddress != endpoint || (ep.bmAttributes & 3) != LIBUSB_TRANSFER_TYPE_ISOCHRONOUS
                                    || ep.bInterval < 1 || ep.bInterval > 4) continue;
                                const unsigned max = (ep.wMaxPacketSize & 0x7ff) * (1 + ((ep.wMaxPacketSize >> 11) & 3));
                                if (max && max <= 3072) alts.push_back({alt.bAlternateSetting, max, 8u >> (ep.bInterval - 1)});
                            }
                        }
                    } else if (p[2] == 4 || p[2] == 6 || p[2] == 0x10) {
                        mjpeg = p[2] == 6 && bytes >= 4 ? p[3] : 0;
                    } else if (p[2] == 7 && mjpeg && !alts.empty() && bytes >= 26) {
                        const int w = le16(p + 5), h = le16(p + 7);
                        if (w < 16 || h < 16 || w > 4096 || h > 4096 || ((w | h) & 1) || uint64_t(w) * h * 8 > 64u * 1024 * 1024) return;
                        const unsigned intervals = p[25] ? p[25] : 3;
                        if (intervals > (bytes - 26) / 4) return;
                        auto add = [&](uint32_t interval) {
                            const int fps = nominalFps(interval);
                            if (fps < 1 || fps > VideoCaptureRate::High) return;
                            result.push_back({{w, h, fps}, vc.bInterfaceNumber, vs.bInterfaceNumber, le16(header + 3),
                                mjpeg, p[3], endpoint, interval, le32(p + 17), alts, terminal, processor, cameraControls, processingControls});
                        };
                        if (p[25]) for (unsigned index = 0; index < intervals; ++index) add(le32(p + 26 + index * 4));
                        else for (uint32_t interval : continuousIntervals(le32(p + 21), le32(p + 26), le32(p + 30), le32(p + 34))) add(interval);
                    }
                });
            }
        });
    }
    return result;
}

std::vector<Device> devices([[maybe_unused]] const std::string& openId) {
    libusb_context* context = nullptr;
    int result = libusb_init(&context);
    if (result < 0) {
        DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "USB camera enumeration init: %s", libusb_error_name(result)); return {};
    }
    libusb_device** list = nullptr;
    auto count = libusb_get_device_list(context, &list);
    std::vector<Device> found;
    if (count < 0) DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "USB camera list: %s", libusb_error_name(int(count)));
    for (decltype(count) i = 0; i < count; ++i) {
        libusb_device_descriptor info{};
        if (libusb_get_device_descriptor(list[i], &info) < 0) continue;
        const auto supported = profiles(list[i]);
        if (supported.empty()) continue;
        auto id = deviceId(list[i], info);
        if (id.empty()) continue;
#ifdef _WIN32
        // Камера Windows с usbvideo.sys не может быть открыта через WinUSB.
        if (id != openId) {
            libusb_device_handle* access = nullptr;
            const int opened = libusb_open(list[i], &access);
            if (opened < 0) {
                DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "USB Direct source unavailable id=%s libusb_open=%s", id.c_str(), libusb_error_name(opened));
                continue;
            }
            libusb_close(access);
        }
#endif
        char product[48];
        std::snprintf(product, sizeof(product), "USB %04x:%04x (direct)", info.idVendor, info.idProduct);
        auto port = id.substr(id.rfind(':') + 1);
        port[port.find('.')] = '-';
        Device d{std::move(id), product, {}, info.idVendor, info.idProduct,
            libusb_get_bus_number(list[i]), libusb_get_device_address(list[i]), std::move(port)};
        for (const auto& profile : supported) {
            const auto& mode = profile.mode;
            if (std::none_of(d.modes.begin(), d.modes.end(), [&](const Mode& m) {
                return m.width == mode.width && m.height == mode.height && m.fps == mode.fps;
            })) d.modes.push_back(mode);
        }
        found.push_back(std::move(d));
    }
    if (list) libusb_free_device_list(list, 1);
    libusb_exit(context);
    return found;
}

}
