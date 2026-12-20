/* Источник USB-пакетов 1080p60 для проверки настоящего capture worker и publisher без захвата физической камеры. */
#pragma once
#include "../src/video_capture_source.h"
#include "../src/stream_publish_engine.h"
#include <QtTest/QTest>
#include "debug_config.h"
#include "../../../src/call/call_video_playout.h"
#include <atomic>
#include <chrono>
#include <thread>
#include <mutex>
#include <cstdio>
#include <jpeglib.h>

class UsbPublishCameraFixture : public VideoCaptureSource {
    class Input final : public UsbCamera::Input {
        std::atomic_bool stop{false};
        std::thread producer;
        std::mutex lock;
        std::unique_ptr<UsbCamera::FrameReader> reader;
    public:
        ~Input() override { stop = true; if (producer.joinable()) producer.join(); }
        void redirect(unsigned count, std::array<int,3> cuts, UsbCamera::Output output) override {
            std::lock_guard guard(lock);
            reader->redirect(count, cuts, std::move(output));
        }
        std::string start(const std::string&, UsbCamera::Mode mode, unsigned count, std::array<int,3> cuts,
                          UsbCamera::Output output, std::function<void(std::string)>) override {
            static unsigned opens = 0;
            if (++opens > 1 && qEnvironmentVariableIsSet("UTUN_TEST_USB_SINGLE_OPEN")) return "Unexpected USB camera reopen";
            jpeg_compress_struct jpeg{};
            jpeg_error_mgr errors;
            jpeg.err = jpeg_std_error(&errors); jpeg_create_compress(&jpeg);
            unsigned char* compressed = nullptr; unsigned long size = 0;
            jpeg_mem_dest(&jpeg, &compressed, &size); jpeg.image_width = mode.width; jpeg.image_height = mode.height;
            jpeg.input_components = 3; jpeg.in_color_space = JCS_RGB; jpeg_set_defaults(&jpeg);
            jpeg.comp_info[0].v_samp_factor = 1;
            jpeg.restart_in_rows = qEnvironmentVariableIsSet("UTUN_TEST_JPEG_NO_RESTART") ? 0 : 1;
            jpeg_start_compress(&jpeg, TRUE);
            std::vector<uint8_t> rgb(size_t(mode.width) * 3);
            while (jpeg.next_scanline < jpeg.image_height) {
                for (int x = 0; x < mode.width; ++x) {
                    rgb[x*3] = uint8_t(x/8 + jpeg.next_scanline); rgb[x*3+1] = uint8_t(x/2 - jpeg.next_scanline/6);
                    rgb[x*3+2] = uint8_t(jpeg.next_scanline/2 + x/2);
                }
                JSAMPROW row = rgb.data(); jpeg_write_scanlines(&jpeg, &row, 1);
            }
            jpeg_finish_compress(&jpeg); jpeg_destroy_compress(&jpeg);
            std::vector<uint8_t> bytes(compressed, compressed+size); free(compressed);
            const bool jpegOutput = bool(output.jpeg);
            reader = std::make_unique<UsbCamera::FrameReader>(mode, count, cuts, std::move(output));
            producer = std::thread([this, mode, bytes = std::move(bytes), jpegOutput]() {
                const bool crash = jpegOutput && qEnvironmentVariableIsSet("UTUN_TEST_JPEG_CRASH");
                const bool gaps = jpegOutput && qEnvironmentVariableIsSet("UTUN_TEST_USB_GAPS");
                const bool backlog = jpegOutput && qEnvironmentVariableIsSet("UTUN_TEST_USB_BACKLOG");
                auto at = std::chrono::steady_clock::now();
                const auto firstPts = call_video_playout_now_us();
                const std::chrono::microseconds period(1000000 / mode.fps);
                uint8_t fid = 0;
                unsigned frame = 0, rebases = 0;
                int64_t shiftedUs = 0;
                for (; !stop; ++frame) {
                    if (crash && frame == 90) std::_Exit(15);
                    for (unsigned burst=1; burst<=8 && !stop; ++burst) {
                        auto i = bytes.size()*(burst-1)/8, end = bytes.size()*burst/8;
                        // Имитируем пачку готовых USB-запросов после задержки обработки.
                        if (!backlog || frame < 90 || frame >= 114) std::this_thread::sleep_until(at + period*(burst-1)/8);
                        if (gaps && (frame == 120 || frame == 168) && burst == 8) {
                            // Издатель должен успеть принять верхнюю полосу до потери нижней.
                            std::this_thread::sleep_for(std::chrono::milliseconds(80));
                            if (frame == 120) { std::lock_guard guard(lock); reader->lost(); break; }
                        }
                        std::lock_guard guard(lock);
                        while (i < end) {
                            uint8_t packet[1026]{2,fid};
                            const size_t n = std::min(sizeof(packet)-2, end-i);
                            memcpy(packet+2, bytes.data()+i, n); i+=n;
                            if (i == bytes.size()) {
                                packet[1] |= 2;
                                if (gaps && frame == 168) packet[n+1] = 0xd0; // Лишний RST вместо EOI.
                            }
                            reader->packet(packet,unsigned(n+2),gaps ? firstPts + frame*period.count() : call_video_playout_now_us());
                        }
                    }
                    if (stop) break;
                    if (gaps && frame == 90) {
                        // Новая ошибка сразу после EOF исправного кадра, выход которого ещё в работе.
                        fid ^= 1;
                        const uint8_t head[]{2, fid, 0xff, 0xd8};
                        std::lock_guard guard(lock);
                        reader->packet(head, sizeof(head), call_video_playout_now_us()); reader->lost();
                    }
                    if ((gaps || backlog) && frame == 60)
                        DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "USB test fault sequence started frame=%u backlog=%d", frame, backlog);
                    if ((gaps && frame == 238) || (backlog && frame == 140))
                        DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "USB test fault sequence completed frame=%u backlog=%d", frame, backlog);
                    at += period; fid ^= 1;
                    const auto now = std::chrono::steady_clock::now();
                    if (at < now - period) {
                        ++rebases; shiftedUs += std::chrono::duration_cast<std::chrono::microseconds>(now-at).count();
                        at = now;
                    }
                }
                DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "USB test input frames=%u schedule_rebases=%u schedule_shift_us=%lld", frame, rebases, (long long)shiftedUs);
            });
            return {};
        }
    };
public:
    // У QTest при выходе через QVERIFY нет aboutToQuit. Ждём возврата экспозиции и при ошибке теста.
    static void releaseAfterFailure(StreamPublishEngine& engine) {
        engine.setPreview(false); engine.stop();
        QElapsedTimer wait; wait.start();
        while (!engine.captureReleased() && wait.elapsed() < 6000) QTest::qWait(10);
        if (!engine.captureReleased()) qWarning("USB test capture release timeout");
    }
    VideoCaptureDevices devices(bool) override {
        return {{QStringLiteral("Fixture UVC MJPEG"), QByteArray("uvc-usb:fixture-jpeg"), {{{1920,1080},60}}}};
    }
    std::unique_ptr<UsbCamera::Input> usbInput() override { return std::make_unique<Input>(); }
    bool start(const VideoCaptureConfig&) override { return false; }
    void stop() override {}
};
