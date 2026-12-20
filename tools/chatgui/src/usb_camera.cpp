#ifdef _WIN32
#include "platform_compat.h"
#include <avrt.h>
#endif
#include "usb_camera.h"
#include "usb_camera_controls.h"
#include "usb_camera_modes.h"
#include "usb_camera_profiles.h"
#include "usb_iso_queue.h"
#include "debug_config.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <iterator>
#include <mutex>
#include <thread>

extern "C" {
#include "../../../src/call/call_video_playout.h"
}

namespace UsbCamera {
namespace {
#ifdef _WIN32
// Каждая заявка покрывает 1 мс. При паузах 74–75 мс на wh 64 заявки исчерпывались, из 128 оставалось не менее 53.
constexpr unsigned TransferCount = 128;
constexpr unsigned DecodeDepth = 64; // По 1 мс. На Windows возраст URB перед декодированием доходил до 39 мс.
#else
constexpr unsigned TransferCount = 8;
constexpr unsigned DecodeDepth = 8;
#endif

// Время работы и ошибки приёма измеряет USB-поток, пишет в лог декодер.
struct IsoHealth {
    int64_t maxGapUs = 0;
    unsigned minPending = TransferCount, peakDepth = 0, overruns = 0, badTransfers = 0, badPackets = 0;
    int lastStatus = 0;

    void merge(const IsoHealth& sample) {
        maxGapUs = std::max(maxGapUs, sample.maxGapUs);
        minPending = std::min(minPending, sample.minPending); peakDepth = std::max(peakDepth, sample.peakDepth);
        overruns += sample.overruns; badTransfers += sample.badTransfers; badPackets += sample.badPackets;
        if (sample.lastStatus) lastStatus = sample.lastStatus;
    }
    void log(int64_t maxDecodeLagUs, int64_t maxWorkUs, int64_t totalWorkUs, unsigned batches) const {
        // libusb отмечает завершения в callback. Пока поток не запланирован, счётчик pending может завышать запас WinUSB.
        const bool late = maxGapUs >= TransferCount * 1000;
        const auto level = overruns || badTransfers || badPackets || !minPending || late ? DEBUG_LEVEL_WARN : DEBUG_LEVEL_DEBUG;
        if (debug_should_output(level, DEBUG_CATEGORY_VIDEO)) debug_output(level, DEBUG_CATEGORY_VIDEO, __func__, __FILE__, __LINE__,
            "USB iso min_libusb_pending=%u/%u max_submit_gap_us=%lld bad_transfers=%u bad_packets=%u last_status=%d "
            "decode_queue_peak=%u/%u decode_overrun_urbs=%u max_decode_lag_us=%lld batch_work_us(avg/max)=%lld/%lld batches=%u",
            minPending, TransferCount, (long long)maxGapUs, badTransfers, badPackets, lastStatus,
            peakDepth, DecodeDepth, overruns, (long long)maxDecodeLagUs, (long long)(totalWorkUs / batches), (long long)maxWorkUs, batches);
    }
};

struct IsoBatch {
    std::vector<uint8_t> data;
    std::array<int, 8> lengths{}; // -1 означает ошибку USB, 0 — пустой пакет.
    uint64_t seq = 0;
    int64_t arrival = 0;
    IsoHealth health;
};

#ifdef _WIN32
struct CapturePriority {
    HANDLE task = nullptr;
    CapturePriority() {
        DWORD index = 0;
        task = AvSetMmThreadCharacteristicsW(L"Capture", &index);
        if (task) {
            if (AvSetMmThreadPriority(task, AVRT_PRIORITY_HIGH))
                DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "USB receive scheduler=MMCSS task=Capture priority=high");
            else {
                const auto error = GetLastError();
                DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "USB receive scheduler=MMCSS task=Capture default priority, SetMmThreadPriority error=%lu",
                    (unsigned long)error);
            }
            return;
        }
        const auto error = GetLastError();
        if (SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST))
            DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "USB receive fallback scheduler priority=highest, MMCSS Capture error=%lu", (unsigned long)error);
        else DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "USB receive default priority, MMCSS Capture error=%lu SetThreadPriority error=%lu",
            (unsigned long)error, (unsigned long)GetLastError());
    }
    ~CapturePriority() {
        if (task && !AvRevertMmThreadCharacteristics(task))
            DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "USB receive MMCSS revert failed error=%lu", (unsigned long)GetLastError());
    }
};
#endif

unsigned le16(const uint8_t* p) { return p[0] | (unsigned(p[1]) << 8); }
uint32_t le32(const uint8_t* p) { return le16(p) | (uint32_t(le16(p + 2)) << 16); }
void write32(uint8_t* p, uint32_t value) {
    for (unsigned i = 0; i < 4; ++i) p[i] = uint8_t(value >> (i * 8));
}

}

struct Capture::Impl {
    struct Transfer {
        Impl* owner = nullptr;
        libusb_transfer* request = nullptr;
        std::vector<uint8_t> data;
        uint64_t seq = 0;
        int64_t arrival = 0;
        bool pending = false, ready = false;
    };

    libusb_context* context = nullptr;
    libusb_device_handle* handle = nullptr;
    Profile profile{};
    Controls controls;
    std::mutex controlLock; // Проверка RYS в декодере не пересекается с диалогом и остановкой.
    bool prioritizeFps = false;
    QString settingsPath; // Файл профиля устройства, выбранного при open.
    Alt alt{};
    bool controlClaimed = false, streamClaimed = false, controlDetached = false, streamDetached = false, altSet = false;
    std::atomic<bool> running{false};
    std::thread usbThread, decoderThread;
    std::mutex completions; // libusb может выполнить ISO callback в потоке синхронного запроса настроек.
    std::array<Transfer, TransferCount> transfers;
    uint64_t submitted = 0, consumed = 0;
    unsigned pending = 0;
    int64_t lastSubmitAt = 0;
    IsoHealth health;
    std::unique_ptr<IsoQueue<IsoBatch, DecodeDepth>> queue;
    std::mutex readerLock; // Смена получателя на границе пачки USB, независимо от controlLock.
    std::unique_ptr<FrameReader> reader;
    std::function<void(std::string)> failed;
    int ioError = 0;

    int claim(unsigned number, bool& detached, bool& claimed) {
#ifndef _WIN32
        int active = libusb_kernel_driver_active(handle, number);
        if (active < 0) return active;
        if (active) {
            int result = libusb_detach_kernel_driver(handle, number);
            if (result < 0) return result;
            detached = true;
        }
#else
        (void)detached;
#endif
        const int result = libusb_claim_interface(handle, number);
        claimed = result == 0;
        return result;
    }

    void stop() {
        // Пока VC доступен, возвращаем настройки до потенциально долгой отмены ISO и завершения декодера.
        {
            std::lock_guard guard(controlLock);
            running = false;
            if (controlClaimed) controls.restore();
        }
        if (usbThread.joinable()) usbThread.join();
        if (queue) queue->close();
        if (decoderThread.joinable()) decoderThread.join();
        reader.reset(); queue.reset();
        for (auto& entry : transfers) {
            if (entry.request) libusb_free_transfer(entry.request);
            entry = {};
        }
        if (handle) {
            auto check = [&](const char* operation, int result) {
                if (result < 0 && result != LIBUSB_ERROR_NO_DEVICE)
                    DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "USB camera stop stage=%s error=%s", operation, libusb_error_name(result));
            };
            if (altSet) check("alt=0", libusb_set_interface_alt_setting(handle, profile.stream, 0));
            if (streamClaimed) check("release VS", libusb_release_interface(handle, profile.stream));
            if (controlClaimed) check("release VC", libusb_release_interface(handle, profile.control));
#ifndef _WIN32
            // uvcvideo привязывает связанные streaming interfaces при повторном probe VideoControl.
            if (controlDetached) check("restore VC", libusb_attach_kernel_driver(handle, profile.control));
            else if (streamDetached) check("restore VS", libusb_attach_kernel_driver(handle, profile.stream));
#endif
            libusb_close(handle);
        }
        if (context) libusb_exit(context);
        handle = nullptr; context = nullptr;
        controlClaimed = streamClaimed = controlDetached = streamDetached = altSet = false;
        submitted = consumed = 0; pending = 0; lastSubmitAt = 0; health = {};
    }

    std::string failStart(const std::string& id, const char* stage, int result) {
        DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "USB camera open id=%s stage=%s error=%s", id.c_str(), stage, libusb_error_name(result));
        stop();
        return std::string(stage) + ": " + libusb_error_name(result);
    }

    int negotiate(bool& formatChanged) {
        const uint16_t size = profile.uvc < 0x0110 ? 26 : profile.uvc < 0x0150 ? 34 : 48;
        std::array<uint8_t, 48> probe{};
        auto control = [&](int request, int selector) {
            const int result = libusb_control_transfer(handle, request == 0x81 ? 0xa1 : 0x21,
                request, selector << 8, profile.stream, probe.data(), size, 800);
            return result == size ? 0 : result < 0 ? result : LIBUSB_ERROR_IO;
        };
        int result = control(0x81, 1);
        if (result < 0) return result;
        formatChanged = probe[2] != profile.format || probe[3] != profile.frame;
        DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "USB UVC probe format=%u->%u frame=%u->%u interval=%u->%u",
            unsigned(probe[2]), profile.format, unsigned(probe[3]), profile.frame, le32(probe.data() + 4), profile.interval);
        probe[0] |= 1; probe[2] = profile.format; probe[3] = profile.frame;
        write32(probe.data() + 4, profile.interval);
        write32(probe.data() + 18, profile.frameBytes);
        if ((result = control(1, 1)) < 0 || (result = control(0x81, 1)) < 0) return result;
        if (probe[2] != profile.format || probe[3] != profile.frame || le32(probe.data() + 4) != profile.interval) {
            DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "USB UVC mode changed during PROBE format=%u/%u frame=%u/%u interval=%u/%u",
                profile.format, unsigned(probe[2]), profile.frame, unsigned(probe[3]), profile.interval, le32(probe.data() + 4));
            return LIBUSB_ERROR_NOT_SUPPORTED;
        }
        const auto payload = le32(probe.data() + 22);
        for (const auto& candidate : profile.alts) {
            if (candidate.bytes >= payload && (!alt.bytes || candidate.bytes < alt.bytes)) alt = candidate;
        }
        if (!payload || !alt.bytes) return LIBUSB_ERROR_OVERFLOW;
        if ((result = control(1, 2)) < 0) return result;
        result = libusb_set_interface_alt_setting(handle, profile.stream, alt.index);
        altSet = result == 0;
        if (!result) DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "USB UVC committed size=%dx%d fps=%d interval=%u VS=%u ep=0x%02x alt=%u packet=%u urb_packets=%u",
            profile.mode.width, profile.mode.height, profile.mode.fps, profile.interval, profile.stream, profile.endpoint, alt.index, alt.bytes, alt.packets);
        return result;
    }

    void submit(Transfer& entry) {
        entry.seq = submitted;
        // WinUSB записывает в length длину последнего полученного пакета. Для новой подачи восстанавливаем контракт libusb.
        libusb_set_iso_packet_lengths(entry.request, alt.bytes);
        const int result = libusb_submit_transfer(entry.request);
        if (result < 0) { ioError = result; running = false; return; }
        ++submitted; ++pending; entry.pending = true; entry.ready = false;
        const auto now = call_video_playout_now_us();
        if (lastSubmitAt) health.maxGapUs = std::max(health.maxGapUs, now - lastSubmitAt);
        lastSubmitAt = now;
    }

    static void LIBUSB_CALL complete(libusb_transfer* request) {
        auto& entry = *static_cast<Transfer*>(request->user_data);
        auto& self = *entry.owner;
        std::lock_guard guard(self.completions);
        entry.pending = false; entry.ready = true;
        entry.arrival = call_video_playout_now_us();
        self.health.minPending = std::min(self.health.minPending, --self.pending);
        if (request->status == LIBUSB_TRANSFER_NO_DEVICE) { self.ioError = LIBUSB_ERROR_NO_DEVICE; self.running = false; }
    }

    int prepareTransfers() {
        for (auto& entry : transfers) {
            entry.owner = this;
            entry.request = libusb_alloc_transfer(alt.packets);
            if (!entry.request) return LIBUSB_ERROR_NO_MEM;
            entry.data.resize(alt.packets * alt.bytes);
            libusb_fill_iso_transfer(entry.request, handle, profile.endpoint, entry.data.data(), int(entry.data.size()),
                alt.packets, complete, &entry, 0);
        }
        return 0;
    }

    void receive(Transfer& entry) {
        unsigned depth = 0;
        auto* batch = queue->reserve(depth);
        if (batch) { batch->seq = entry.seq; batch->arrival = entry.arrival; }
        else ++health.overruns;
        health.peakDepth = std::max(health.peakDepth, depth + unsigned(batch != nullptr));
        if (entry.request->status != LIBUSB_TRANSFER_COMPLETED) {
            ++health.badTransfers; health.lastStatus = entry.request->status;
            if (batch) batch->lengths.fill(-1);
        } else {
            for (unsigned i = 0; i < alt.packets; ++i) {
                const auto& packet = entry.request->iso_packet_desc[i];
                int length = -1;
                if (packet.status != LIBUSB_TRANSFER_COMPLETED || packet.actual_length > alt.bytes) {
                    ++health.badPackets;
                    health.lastStatus = packet.status == LIBUSB_TRANSFER_COMPLETED ? LIBUSB_TRANSFER_OVERFLOW : packet.status;
                } else length = int(packet.actual_length);
                if (batch) {
                    batch->lengths[i] = length;
                    if (length > 0) std::memcpy(batch->data.data() + i * alt.bytes, entry.data.data() + i * alt.bytes, size_t(length));
                }
            }
        }
        // Сначала возвращаем URB драйверу. Только затем будим декодер, не передавая ему буфер libusb.
        submit(entry);
        if (batch) { batch->health = health; health = {}; queue->publish(); }
    }

    void decode() {
#ifdef _WIN32
        DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "USB MJPEG decoder thread tid=%lu", (unsigned long)GetCurrentThreadId());
#endif
        uint64_t nextSeq = 0;
        int64_t reportAt = call_video_playout_now_us(), maxLagUs = 0, maxWorkUs = 0, totalWorkUs = 0;
        unsigned batches = 0;
        IsoHealth report;
        while (const auto* batch = queue->wait()) {
            if (!running) { queue->release(); continue; }
            const auto arrival = batch->arrival;
            const auto started = call_video_playout_now_us();
            maxLagUs = std::max(maxLagUs, started - arrival);
            {
                std::lock_guard guard(readerLock);
                if (batch->seq != nextSeq) reader->decodeOverrun();
                nextSeq = batch->seq + 1;
                for (unsigned i = 0; i < alt.packets; ++i) {
                    const int length = batch->lengths[i];
                    if (length < 0) reader->lost();
                    else if (length) reader->packet(batch->data.data() + i * alt.bytes, unsigned(length), arrival);
                }
            }
            report.merge(batch->health);
            queue->release();
            const auto workUs = call_video_playout_now_us() - started;
            maxWorkUs = std::max(maxWorkUs, workUs); totalWorkUs += workUs; ++batches;
            if (arrival - reportAt >= 1000000) {
                report.log(maxLagUs, maxWorkUs, totalWorkUs, batches);
                report = {}; maxLagUs = maxWorkUs = totalWorkUs = 0; batches = 0; reportAt = arrival;
            }
        }
        if (ioError) failed(std::string("USB capture stopped: ") + libusb_error_name(ioError));
    }

    void run() {
#ifdef _WIN32
        CapturePriority priority;
        DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "USB receive thread tid=%lu", (unsigned long)GetCurrentThreadId());
#endif
        const unsigned urbBytes = alt.packets * alt.bytes;
        DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "USB receive start pending_urbs=%u decode_queue_urbs=%u bytes_per_urb=%u pending_bytes=%u decode_queue_bytes=%u",
            TransferCount, DecodeDepth, urbBytes, TransferCount * urbBytes, DecodeDepth * urbBytes);
        std::unique_lock guard(completions);
        for (auto& entry : transfers) {
            if (!running) break;
            submit(entry);
        }
        health = {};
        while (running) {
            timeval limit{0, 10000};
            guard.unlock();
            const int status = libusb_handle_events_timeout_completed(context, &limit, nullptr);
            guard.lock();
            if (status == LIBUSB_ERROR_INTERRUPTED) continue;
            if (status < 0) { ioError = status; break; }
            for (; running; ++consumed) {
                // Первичная подача и повторный submit идут в одном порядке, callbacks могут завершаться вне очереди.
                auto& entry = transfers[consumed % transfers.size()];
                if (!entry.ready || entry.seq != consumed) break;
                receive(entry);
            }
        }
        running = false;
        for (auto& entry : transfers) if (entry.pending) {
            const int status = libusb_cancel_transfer(entry.request);
            if (status < 0 && status != LIBUSB_ERROR_NOT_FOUND)
                DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "USB transfer cancellation: %s", libusb_error_name(status));
        }
        while (std::any_of(transfers.begin(), transfers.end(), [](const auto& entry) { return entry.pending; })) {
            timeval limit{0, 10000};
            guard.unlock();
            libusb_handle_events_timeout_completed(context, &limit, nullptr);
            guard.lock();
        }
        guard.unlock();
        if (ioError) {
            DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "USB receive stopped sent=%llu received=%llu error=%s",
                (unsigned long long)submitted, (unsigned long long)consumed, libusb_error_name(ioError));
        }
        queue->close();
    }
};

CameraControlResult Input::controls(uint32_t, int32_t) { return {{}, QStringLiteral("Camera controls are unavailable.")}; }
Capture::Capture(Backup backup, bool prioritizeFps) : impl(std::make_unique<Impl>()) {
    impl->prioritizeFps = prioritizeFps;
    if (backup) impl->controls.backup = [this, backup = std::move(backup)](ExposureBackup saved) {
        backup(libusb_get_device_address(libusb_get_device(impl->handle)), saved);
    };
}
Capture::~Capture() { stop(); }

CameraControlResult Capture::controls(uint32_t id, int32_t value) {
    std::lock_guard guard(impl->controlLock);
    if (!impl->running) return Input::controls(id, value);
    const auto at = call_video_playout_now_us();
    auto result = impl->controls.request(id, value);
    DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "USB control request id=%u count=%lld elapsed_us=%lld", id, (long long)result.controls.size(),
        (long long)(call_video_playout_now_us() - at));
    return result;
}

std::string Capture::open(const std::string& id, const Mode* mode, uint8_t address) {
    auto& s = *impl;
    s.stop(); s.alt = {}; s.ioError = 0;
    int result = libusb_init(&s.context);
    if (result < 0) return s.failStart(id, "libusb init", result);
    libusb_device** list = nullptr;
    auto length = libusb_get_device_list(s.context, &list);
    if (length < 0) return s.failStart(id, "USB device list", int(length));
    result = LIBUSB_ERROR_NO_DEVICE;
    libusb_device_descriptor info{};
    for (decltype(length) i = 0; i < length; ++i) {
        if (libusb_get_device_descriptor(list[i], &info) < 0 || deviceId(list[i], info) != id) continue;
        if (!mode && libusb_get_device_address(list[i]) != address) continue;
        const auto supported = profiles(list[i]);
        const auto selected = std::find_if(supported.begin(), supported.end(), [&](const auto& p) {
            return !mode || (p.mode.width == mode->width && p.mode.height == mode->height && p.mode.fps == mode->fps);
        });
        if (selected == supported.end()) { result = LIBUSB_ERROR_NOT_SUPPORTED; break; }
        s.profile = *selected; result = libusb_open(list[i], &s.handle); break;
    }
    libusb_free_device_list(list, 1);
    if (result < 0) return s.failStart(id, "Open USB camera", result);
    if ((result = s.claim(s.profile.control, s.controlDetached, s.controlClaimed)) < 0) return s.failStart(id, "Claim UVC control", result);
    s.controls.transfer = [&s](uint8_t unit, uint8_t selector, uint8_t request, uint8_t bytes, int32_t& value) {
        uint8_t data[4]{};
        const bool read = (request & 0x80) != 0;
        if (!read) write32(data, uint32_t(value));
        const int size = libusb_control_transfer(s.handle, read ? 0xa1 : 0x21, request, selector << 8,
            (unit << 8) | s.profile.control, data, bytes, 120);
        if (size != bytes) {
            DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "USB control unit=%u selector=%u request=%#x bytes=%d/%u error=%s",
                unit, selector, request, size, bytes, size < 0 ? libusb_error_name(size) : "short transfer");
            return false;
        }
        if (read) value = int32_t(le32(data));
        DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "USB control unit=%u selector=%u request=%#x value=%d", unit, selector, request, value);
        return true;
    };
    if (!mode) return {};
    if ((result = s.claim(s.profile.stream, s.streamDetached, s.streamClaimed)) < 0) return s.failStart(id, "Claim UVC streaming", result);
    s.controls.resetsExposure = info.idVendor == 0x15aa && info.idProduct == 0x1555;
    QByteArray serial;
    if (info.iSerialNumber) {
        unsigned char data[256];
        const int size = libusb_get_string_descriptor_ascii(s.handle, info.iSerialNumber, data, sizeof(data));
        if (size > 0) serial = QByteArray(reinterpret_cast<const char*>(data), size).trimmed();
        else DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "USB serial unavailable id=%s status=%d, using port", id.c_str(), size);
    }
    s.settingsPath = settingsFile(QByteArray::fromStdString(id), serial);
    DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "USB camera id=%s settings_by=%s file=%s", id.c_str(),
        serial.isEmpty() ? "port" : "serial", qUtf8Printable(s.settingsPath));
    return {};
}

bool Capture::recover(const std::string& id, uint8_t address, ExposureBackup backup) {
    Capture capture;
    if (!capture.open(id, nullptr, address).empty()) return false;
    auto& s = *capture.impl;
    return s.controls.recover(s.profile.terminal, s.profile.cameraControls, backup);
}

std::string Capture::start(const std::string& id, Mode mode, unsigned count, std::array<int, 3> boundaries,
                           Output output, std::function<void(std::string)> failed) {
    auto& s = *impl;
    const auto started = call_video_playout_now_us();
    if (auto error = open(id, &mode, 0); !error.empty()) return error;
    const auto opened = call_video_playout_now_us();
    const auto& p = s.profile;
    const auto interval = exposureInterval(p.interval, output.outputFps);
    s.controls.activate(p.terminal, p.cameraControls, p.processor, p.processingControls, interval, s.prioritizeFps, s.settingsPath);
    const auto configured = call_video_playout_now_us();
    bool formatChanged = false;
    int result = s.negotiate(formatChanged);
    if (result < 0) return s.failStart(id, "UVC PROBE/COMMIT or alternate setting", result);
    const auto committed = call_video_playout_now_us();
    if (s.controls.resetsExposure) {
        // На первом JPEG RYS сбрасывает AE. Первые 50 мс GET_CUR блокирует декодер на время перезапуска сенсора.
        // После возврата AE у 15aa:1555 яркость стабилизируется за 6 кадров, при смене разрешения — до 20.
        const int settlingFrames = formatChanged && s.controls.autoExposure() ? 20 : 6;
        output.warmingUp = [&s, settlingFrames, frames = 0, first = int64_t(0)](int64_t pts) mutable {
            if (!first) first = pts;
            if (pts - first < 60000) return true;
            if (!frames || frames == settlingFrames) {
                std::lock_guard guard(s.controlLock);
                if (!s.running) return true;
                const auto started = call_video_playout_now_us();
                if (!s.controls.keepExposure(0)) DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "USB sensor startup exposure check failed");
                else DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "USB sensor exposure verified before first frame settled=%d/%d elapsed_us=%lld",
                    frames, settlingFrames, (long long)(call_video_playout_now_us() - started));
            }
            return ++frames <= settlingFrames;
        };
    }
    try {
        s.queue = std::make_unique<IsoQueue<IsoBatch, DecodeDepth>>([&](auto& batch) { batch.data.resize(s.alt.bytes * s.alt.packets); });
        s.reader = std::make_unique<FrameReader>(mode, count, boundaries, std::move(output));
        if ((result = s.prepareTransfers()) < 0) return s.failStart(id, "Allocate USB transfers", result);
    } catch (const std::bad_alloc&) { return s.failStart(id, "Allocate USB capture buffers", LIBUSB_ERROR_NO_MEM); }
    catch (const std::system_error& error) {
        DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "USB decoder setup: %s", error.what());
        return s.failStart(id, "Set up USB decode queue", LIBUSB_ERROR_OTHER);
    }
    s.failed = std::move(failed);
    s.running = true;
    DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "USB startup open_us=%lld controls_us=%lld negotiate_us=%lld buffers_us=%lld",
        (long long)(opened - started), (long long)(configured - opened), (long long)(committed - configured),
        (long long)(call_video_playout_now_us() - committed));
    try {
        s.decoderThread = std::thread([&s] { s.decode(); });
        s.usbThread = std::thread([&s] { s.run(); });
    } catch (const std::system_error& error) {
        DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "USB capture thread start: %s", error.what());
        return s.failStart(id, "Start USB capture threads", LIBUSB_ERROR_OTHER);
    }
    return {};
}

void Capture::redirect(unsigned count, std::array<int, 3> boundaries, Output output) {
    std::lock_guard guard(impl->readerLock);
    impl->reader->redirect(count, boundaries, std::move(output));
}

void Capture::stop() { impl->stop(); }
}
