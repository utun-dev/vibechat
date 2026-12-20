#include "usb_camera.h"
#include "usb_jpeg_bands.h"
#include "call_video_cadence.h"
#include "debug_config.h"

#include <algorithm>
#include <csetjmp>
#include <cstdio>
#include <cstring>
#include <jpeglib.h>

extern "C" {
#include "../../../src/call/call_video_playout.h"
}

namespace UsbCamera {
namespace {
constexpr size_t MaxJpegBytes = 32u * 1024u * 1024u;

struct JpegError {
    jpeg_error_mgr manager{};
    std::jmp_buf jump;
    char message[JMSG_LENGTH_MAX]{};
    bool warned = false;
    static void fail(j_common_ptr jpeg) {
        auto& error = *reinterpret_cast<JpegError*>(jpeg->err);
        jpeg->err->format_message(jpeg, error.message);
        std::longjmp(error.jump, 1);
    }
    static void emitMessage(j_common_ptr jpeg, int level) {
        if (level >= 0) return;
        auto& error = *reinterpret_cast<JpegError*>(jpeg->err);
        error.warned = true;
        jpeg->err->format_message(jpeg, error.message);
    }
};

struct JpegSource {
    jpeg_source_mgr manager{};
    size_t skip = 0;
    JpegSource() {
        manager.init_source = manager.term_source = [](j_decompress_ptr) {};
        manager.fill_input_buffer = [](j_decompress_ptr) -> boolean { return FALSE; };
        manager.resync_to_restart = jpeg_resync_to_restart;
        manager.skip_input_data = [](j_decompress_ptr jpeg, long bytes) {
            if (bytes <= 0) return;
            auto& source = *static_cast<JpegSource*>(jpeg->client_data);
            const size_t available = source.manager.bytes_in_buffer;
            const size_t taken = std::min(size_t(bytes), available);
            source.skip = size_t(bytes) - taken;
            source.manager.next_input_byte += taken;
            source.manager.bytes_in_buffer -= taken;
        };
    }
};
}

struct FrameReader::Impl {
    Mode mode;
    unsigned count;
    std::array<int, 3> boundaries;
    Output output;
    CallVideoCadence cadence;
    JpegError error;
    JpegSource source;
    jpeg_decompress_struct jpeg{};
    jpeg_compress_struct defaults{};
    std::vector<uint8_t> input;
    JpegBands bands;
    Frame frame{};
    const int64_t opened = call_video_playout_now_us();
    bool waitingForJpeg = true;
    int64_t soiAt = 0;
    uint8_t* pixels = nullptr;
    int fid = -1;
    unsigned stage = 0, emitted = 0;
    bool active = false, compressed = false, offerCompressed = false;
    int lastPath = -1;
    bool sealed = false, initialized = false;

    Impl(Mode selected, unsigned parts, std::array<int, 3> rows, Output callbacks)
        : mode(selected), count(parts), boundaries(rows), output(std::move(callbacks)), cadence(output.outputFps) {
        jpeg.err = jpeg_std_error(&error.manager);
        error.manager.error_exit = JpegError::fail; error.manager.emit_message = JpegError::emitMessage;
        defaults.err = jpeg.err;
        if (setjmp(error.jump)) {
            DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "USB JPEG initialization failed: %s", error.message); return;
        }
        jpeg_create_decompress(&jpeg);
        jpeg_create_compress(&defaults);
        defaults.in_color_space = JCS_YCbCr; defaults.input_components = 3;
        jpeg_set_defaults(&defaults);
        initialized = true;
    }

    ~Impl() {
        end(FrameResult::Cancelled);
        jpeg_destroy_compress(&defaults);
        jpeg_destroy_decompress(&jpeg);
    }

    void end(FrameResult result) {
        if (!active) return;
        active = false; pixels = nullptr;
        output.finish(frame, result);
    }

    void discard(const char* reason, FrameResult result = FrameResult::UsbError) {
        if (active) DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "USB frame dropped frame=%llu rows=%u strips=%u reason=%s",
            (unsigned long long)frame.number, jpeg.output_scanline, emitted, reason);
        end(result); sealed = true; soiAt = 0;
    }

    void begin(int64_t arrival) {
        if (waitingForJpeg) {
            waitingForJpeg = false;
            DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "USB first JPEG after reader setup wait_us=%lld decode_queue_us=%lld warmup=%d",
                (long long)(arrival - opened), (long long)(call_video_playout_now_us() - arrival), bool(output.warmingUp));
        }
        if (output.warmingUp) {
            if (output.warmingUp(arrival)) { sealed = true; return; }
            output.warmingUp = {};
        }
        if (!output.acquire && !output.jpeg) { sealed = true; return; }
        frame = {frame.number + 1, arrival};
        if (mode.fps > output.outputFps && !cadence.accept(arrival)) {
            sealed = true;
            DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "USB frame paced before JPEG frame=%llu pts=%lld", (unsigned long long)frame.number, (long long)arrival);
            if (output.paced) output.paced(frame);
            return;
        }
        active = true; compressed = false;
        offerCompressed = output.jpeg && (!output.useJpeg || output.useJpeg());
        if (!offerCompressed) {
            pixels = output.acquire(frame);
            if (!pixels) { active = false; sealed = true; return; }
        }
        if (setjmp(error.jump)) { discard(error.message); return; }
        // MJPEG может переиспользовать таблицы, но потерянный кадр здесь не меняет таблицы следующего.
        jpeg_destroy_decompress(&jpeg);
        jpeg.err = &error.manager;
        jpeg_create_decompress(&jpeg);
        input.clear(); source = {};
        jpeg.client_data = &source; jpeg.src = &source.manager;
        error.warned = false; error.message[0] = 0; stage = emitted = 0;
    }

    void standardTables() {
        for (unsigned i = 0; i < 2; ++i) {
            if (!jpeg.dc_huff_tbl_ptrs[i]) {
                jpeg.dc_huff_tbl_ptrs[i] = jpeg_alloc_huff_table(reinterpret_cast<j_common_ptr>(&jpeg));
                *jpeg.dc_huff_tbl_ptrs[i] = *defaults.dc_huff_tbl_ptrs[i];
            }
            if (!jpeg.ac_huff_tbl_ptrs[i]) {
                jpeg.ac_huff_tbl_ptrs[i] = jpeg_alloc_huff_table(reinterpret_cast<j_common_ptr>(&jpeg));
                *jpeg.ac_huff_tbl_ptrs[i] = *defaults.ac_huff_tbl_ptrs[i];
            }
        }
    }

    bool decode() {
        if (setjmp(error.jump)) return false;
        if (stage == 0) {
            if (jpeg_read_header(&jpeg, TRUE) == JPEG_SUSPENDED) return true;
            // Повреждение заголовка пробного кадра не говорит о возможностях всех следующих JPEG.
            if (error.warned) return false;
            if (jpeg.image_width != unsigned(mode.width) || jpeg.image_height != unsigned(mode.height)
                || jpeg.progressive_mode || jpeg_has_multiple_scans(&jpeg)) return false;
            if (offerCompressed) {
                const size_t scan = size_t(source.manager.next_input_byte - input.data());
                compressed = bands.open(jpeg, input, scan, defaults, count, boundaries);
                if (int(compressed) != lastPath) {
                    DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "USB JPEG delivery=%s size=%ux%u restart_mcus=%u output_parts=%u",
                        compressed ? "compressed" : "CPU scanlines", jpeg.image_width, jpeg.image_height, jpeg.restart_interval, count);
                    lastPath = int(compressed);
                }
                if (compressed) return true;
                pixels = output.acquire(frame);
                if (!pixels) { active = false; sealed = true; return true; }
            }
            standardTables();
            jpeg.out_color_space = JCS_EXT_BGRA; stage = 1;
        }
        if (stage == 1) {
            if (!jpeg_start_decompress(&jpeg)) return true;
            stage = 2;
        }
        while (stage == 2 && jpeg.output_scanline < jpeg.output_height) {
            JSAMPROW line = pixels + size_t(jpeg.output_scanline) * mode.width * 4;
            if (!jpeg_read_scanlines(&jpeg, &line, 1)) return true;
        }
        if (stage == 2) stage = 3;
        if (stage == 3 && jpeg_finish_decompress(&jpeg)) stage = 4;
        return !error.warned;
    }

    void feed(const uint8_t* data, unsigned size, bool eof) {
        if (size > MaxJpegBytes - input.size()) { discard("JPEG too large"); return; }
        if (size && stage < 4) {
            const size_t used = input.empty() ? 0 : size_t(source.manager.next_input_byte - input.data());
            input.insert(input.end(), data, data + size);
            const size_t skip = std::min(source.skip, input.size() - used);
            source.skip -= skip;
            source.manager.next_input_byte = input.data() + used + skip;
            source.manager.bytes_in_buffer = input.size() - used - skip;
            if (!compressed && !decode()) { discard(error.message[0] ? error.message : "unsupported JPEG geometry or scan"); return; }
        }
        if (!active) return;
        if (compressed) {
            if (const char* why = bands.consume(input, eof, frame, output.jpeg)) discard(why);
            else if (eof) { sealed = true; end(FrameResult::Complete); }
            return;
        }
        while (emitted + 1 < count && jpeg.output_scanline >= unsigned(boundaries[emitted])) output.ready(frame, emitted++);
        if (!eof) return;
        sealed = true;
        if (stage != 4) { discard("UVC EOF before JPEG EOI"); return; }
        output.ready(frame, emitted);
        end(FrameResult::Complete);
    }
};

FrameReader::FrameReader(Mode mode, unsigned count, std::array<int, 3> boundaries, Output output)
    : impl(std::make_unique<Impl>(mode, count, boundaries, std::move(output))) {}
FrameReader::~FrameReader() = default;

void FrameReader::redirect(unsigned count, std::array<int, 3> boundaries, Output output) {
    auto& s = *impl;
    s.end(FrameResult::Cancelled);
    s.sealed = true; s.soiAt = 0;
    s.count = count; s.boundaries = boundaries; s.lastPath = -1;
    output.warmingUp = std::move(s.output.warmingUp);
    output.outputFps = s.output.outputFps;
    s.output = std::move(output);
    DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "USB output changed after frame=%llu enabled=%d parts=%u jpeg=%d",
        (unsigned long long)s.frame.number, bool(s.output.acquire), count, bool(s.output.jpeg));
}

void FrameReader::packet(const uint8_t* data, unsigned size, int64_t arrival) {
    auto& s = *impl;
    if (!s.initialized) return;
    if (size < 2 || data[0] < 2 || data[0] > size) { lost(); return; }
    const unsigned flags = data[1], header = data[0];
    if (int(flags & 1) != s.fid) {
        s.discard("FID changed before EOF");
        s.fid = flags & 1; s.sealed = false;
    }
    if (flags & 0x40) { s.discard("UVC ERR"); return; }
    if (s.sealed) return;
    data += header; size -= header;
    if (!s.active && size) {
        if (s.soiAt) {
            if (data[0] != 0xd8) { s.discard("incomplete JPEG start marker"); return; }
            const uint8_t marker[] = {0xff, 0xd8};
            s.begin(s.soiAt); s.soiAt = 0;
            if (!s.active) return;
            s.feed(marker, sizeof(marker), false);
            ++data; --size;
        } else if (size == 1 && data[0] == 0xff && !(flags & 2)) {
            s.soiAt = arrival; return;
        } else {
            if (size < 2 || data[0] != 0xff || data[1] != 0xd8) { s.sealed = true; return; }
            s.begin(arrival);
        }
    }
    if (s.active) {
        if (flags & 2) DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "USB EOF packet frame=%llu pts=%lld arrival_us=%lld",
            (unsigned long long)s.frame.number, (long long)s.frame.pts, (long long)arrival);
        s.feed(data, size, flags & 2);
    }
}

void FrameReader::lost() { impl->discard("missing isochronous packet"); }
void FrameReader::decodeOverrun() {
    impl->discard("decode queue overrun", FrameResult::DecodeOverrun);
    impl->fid = -1; // Могли потеряться оба перехода FID. Новый JPEG всё равно должен начаться с SOI.
}
}
