/* Общий декодер для плеера и анализа движения. Вызывать из одного video worker.
 * StreamDecodeDevice живёт дольше декодеров. StreamStripeDecoder пишет в указанные строки QImage,
 * один синхронный access unit на полосу, результат 0 либо ошибка FFmpeg. */
#pragma once
#include "live_video_pixels.h"
#include "stream_software_decoder.h"
#include "../transport/stream_bridge.h"
#include <cstring>
#include <utility>
extern "C" {
#include "../../../lib/debug_config.h"
#include "../../../src/stream/stream.h"
#include "../../../src/video/video.h"
#include <libavutil/hwcontext.h>
#include <libavutil/pixdesc.h>
}
// Один аппаратный контекст на video worker, включая независимые декодеры полос.
class StreamDecodeDevice {
    AVBufferRef* device = nullptr;
    int error = 0;
public:
#if defined(_WIN32)
    static constexpr auto type = AV_HWDEVICE_TYPE_D3D11VA;
#elif defined(__APPLE__)
    static constexpr auto type = AV_HWDEVICE_TYPE_VIDEOTOOLBOX;
#else
    static constexpr auto type = AV_HWDEVICE_TYPE_VAAPI;
#endif
    StreamDecodeDevice() = default;
    StreamDecodeDevice(const StreamDecodeDevice&) = delete;
    StreamDecodeDevice& operator=(const StreamDecodeDevice&) = delete;
    ~StreamDecodeDevice() { av_buffer_unref(&device); }
    int attach(AVCodecContext* context) {
        if (!device && !error) error = av_hwdevice_ctx_create(&device, type, nullptr, nullptr, 0);
        if (error < 0) return error;
        context->hw_device_ctx = av_buffer_ref(device);
        return context->hw_device_ctx ? 0 : AVERROR(ENOMEM);
    }
};

class StreamVideoDecoder {
    AVCodecContext* context = nullptr;
    AVFrame* staging = nullptr;
    AVPixelFormat hardwareFormat = AV_PIX_FMT_NONE;
    uint64_t viewer = 0;
    uint32_t revision = 0, cpuRevision = 0;
    int stripe = -1;
    bool firstFrame = true;
    bool mapNv12 = false, mapLogged = false;

    static AVPixelFormat chooseFormat(AVCodecContext* context, const AVPixelFormat* formats) {
        const auto desired = static_cast<StreamVideoDecoder*>(context->opaque)->hardwareFormat;
        for (auto p = formats; *p != AV_PIX_FMT_NONE; ++p) if (*p == desired) return desired;
        return AV_PIX_FMT_NONE; // Не позволяем FFmpeg молча выбрать CPU в GPU-контексте.
    }
    static AVCodecID codecId(unsigned codec) {
        switch (codec) {
            case STREAM_MEDIA_H264: return AV_CODEC_ID_H264;
            case STREAM_MEDIA_H265: return AV_CODEC_ID_HEVC;
            case STREAM_MEDIA_VP9: return AV_CODEC_ID_VP9;
            case STREAM_MEDIA_AV1: return AV_CODEC_ID_AV1;
            case STREAM_MEDIA_H266: {
                const auto* descriptor = avcodec_descriptor_get_by_name("vvc");
                return descriptor ? descriptor->id : AV_CODEC_ID_NONE;
            }
            default: return AV_CODEC_ID_NONE;
        }
    }
    static AVPixelFormat hardwarePixel(const AVCodec* codec) {
        for (int i = 0; const auto* candidate = avcodec_get_hw_config(codec, i); ++i) {
            if (candidate->device_type == StreamDecodeDevice::type && (candidate->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX))
                return candidate->pix_fmt;
        }
        return AV_PIX_FMT_NONE;
    }
    const char* backend() const { return hardware() ? av_hwdevice_get_type_name(StreamDecodeDevice::type) : "cpu"; }
    void logFallback(const char* stage, int error) {
        char reason[AV_ERROR_MAX_STRING_SIZE]; av_strerror(error, reason, sizeof(reason));
        DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "stream decoder fallback to CPU id=%llu revision=%u stripe=%d backend=%s profile=%d stage=%s result=%d: %s",
            (unsigned long long)viewer, revision, stripe, av_hwdevice_get_type_name(StreamDecodeDevice::type),
            context ? context->profile : AV_PROFILE_UNKNOWN, stage, error, reason);
        cpuRevision = revision;
        reset();
    }

public:
    StreamVideoDecoder() = default;
    StreamVideoDecoder(const StreamVideoDecoder&) = delete;
    StreamVideoDecoder& operator=(const StreamVideoDecoder&) = delete;
    ~StreamVideoDecoder() { reset(); av_frame_free(&staging); }
    explicit operator bool() const { return context != nullptr; }
    bool hardware() const { return hardwareFormat != AV_PIX_FMT_NONE; }
    void reset() {
        avcodec_free_context(&context);
        if (staging) av_frame_unref(staging);
        hardwareFormat = AV_PIX_FMT_NONE; firstFrame = true; mapNv12 = mapLogged = false;
    }
    bool fallBack(const char* stage, int error) {
        if (!hardware()) return false;
        logFallback(stage, error); return true;
    }
    // nullptr — явно выбранный CPU, без создания аппаратного контекста и изменения cpuRevision.
    int open(StreamDecodeDevice* device, uint64_t id, const stream_media_format& format, const uint8_t* config, size_t size,
             int stripeIndex = -1, int64_t maxPixels = 0) {
        video_ffmpeg_init();
        viewer = id; revision = format.revision; stripe = stripeIndex;
        const auto idCodec = codecId(format.video_codec);
        const auto* software = streamSoftwareDecoder(idCodec);
        if (!software) return AVERROR_DECODER_NOT_FOUND;
        const AVCodec* codec = software;
        const char* stage = "allocate";
        auto start = [&](bool gpu) {
            if (gpu) {
                stage = "configuration";
                hardwareFormat = hardwarePixel(codec);
                // Например, libdav1d — CPU-декодер по умолчанию, а системный GPU поддерживает нативный av1.
                for (void* it = nullptr; !hardware();) {
                    const auto* alternative = av_codec_iterate(&it);
                    if (!alternative) return AVERROR(ENOSYS);
                    if (alternative->id != idCodec || !av_codec_is_decoder(alternative)) continue;
                    hardwareFormat = hardwarePixel(alternative);
                    if (hardware()) codec = alternative;
                }
            }
            stage = "allocate";
            context = avcodec_alloc_context3(codec);
            if (!context) return AVERROR(ENOMEM);
            context->thread_count = gpu || stripe >= 0 ? 1 : 4; context->thread_type = FF_THREAD_SLICE;
            context->flags |= AV_CODEC_FLAG_LOW_DELAY; context->pkt_timebase = AVRational{1, 1000000};
            if (maxPixels) context->max_pixels = maxPixels;
            if (size) {
                context->extradata = static_cast<uint8_t*>(av_mallocz(size + AV_INPUT_BUFFER_PADDING_SIZE));
                if (!context->extradata) return AVERROR(ENOMEM);
                std::memcpy(context->extradata, config, size); context->extradata_size = int(size);
            }
            if (gpu) {
                mapNv12 = hardwareFormat == AV_PIX_FMT_VAAPI && stripe >= 0;
                stage = "device";
                const int result = device->attach(context);
                if (result < 0) return result;
                context->opaque = this; context->get_format = chooseFormat;
            }
            stage = "open"; return avcodec_open2(context, codec, nullptr);
        };
        const bool gpu = device && cpuRevision != revision;
        int result = start(gpu);
        if (result < 0 && gpu) { logFallback(stage, result); codec = software; result = start(false); }
        if (result < 0) { reset(); return result; }
        DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "stream decoder opened id=%llu codec=%s revision=%u stripe=%d backend=%s threads=%d thread_type=%d",
            (unsigned long long)viewer, codec->name, revision, stripe, backend(), context->thread_count, context->active_thread_type);
        return 0;
    }
    int send(const AVPacket* packet) { return avcodec_send_packet(context, packet); }
    int receive(AVFrame* frame) {
        const int result = avcodec_receive_frame(context, frame);
        if (result < 0) return result;
        if (hardware() && (frame->format != hardwareFormat || !frame->hw_frames_ctx)) return AVERROR_INVALIDDATA;
        if (firstFrame) {
            const char* pixel = av_get_pix_fmt_name(static_cast<AVPixelFormat>(frame->format));
            DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "stream decoder first frame id=%llu revision=%u stripe=%d backend=%s profile=%d pixel=%s size=%dx%d pts=%lld",
                (unsigned long long)viewer, revision, stripe, backend(), context->profile, pixel ? pixel : "unknown",
                frame->width, frame->height, (long long)frame->best_effort_timestamp);
            firstFrame = false;
        }
        return 0;
    }
    int download(AVFrame* frame) {
        if (!hardware()) return 0;
        if (!staging) staging = av_frame_alloc();
        if (!staging) return AVERROR(ENOMEM);
        // libyuv читает NV12 прямо из отображённой поверхности, пока convert удерживает AVFrame.
        int result = AVERROR(ENOSYS);
        if (mapNv12) {
            const auto* pool = reinterpret_cast<const AVHWFramesContext*>(frame->hw_frames_ctx->data);
            if (pool->sw_format != AV_PIX_FMT_NV12) mapNv12 = false;
        }
        if (mapNv12) {
            staging->format = AV_PIX_FMT_NV12;
            result = av_hwframe_map(staging, frame, AV_HWFRAME_MAP_READ);
            if (result < 0) {
                DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "VAAPI NV12 map failed id=%llu stripe=%d result=%d, using transfer",
                    (unsigned long long)viewer, stripe, result);
                av_frame_unref(staging);
                mapNv12 = false;
            } else if (!mapLogged) {
                DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "VAAPI stripe mapped id=%llu stripe=%d NV12=%dx%d",
                    (unsigned long long)viewer, stripe, staging->width, staging->height);
                mapLogged = true;
            }
        }
        if (!mapNv12) result = av_hwframe_transfer_data(staging, frame, 0);
        if (result >= 0) result = av_frame_copy_props(staging, frame);
        if (result >= 0) { av_frame_unref(frame); av_frame_move_ref(frame, staging); }
        else av_frame_unref(staging);
        return result;
    }
};

class StreamStripeDecoder {
    StreamVideoDecoder decoder;
    LiveVideoRgbConverter converter;
    AVFrame* pending = nullptr; // Откладываем чтение поверхности до подачи доступных полос этого кадра.
    StreamRecord saved; // Для KEY возможен повтор на CPU при ошибке чтения.
    int savedTop = 0;
public:
    ~StreamStripeDecoder() { av_frame_free(&pending); }
    void discard() {
        if (pending) av_frame_unref(pending);
        saved = {};
    }
    void reset() {
        discard();
        decoder.reset();
        converter.reset();
    }
    bool usesCpu() const { return decoder && !decoder.hardware(); }
    bool deferred() const { return pending && pending->buf[0]; }
    bool fallBack(const char* stage, int error) { return decoder.fallBack(stage, error); }
    // Один access unit даёт одну полосу без накопления следующих кадров.
    int decode(StreamDecodeDevice* device, uint64_t id, const StreamRecord& input, AVPacket* packet, AVFrame* frame, QImage& image,
               int top, int height, uint64_t* decodedAt, bool defer = false) {
        const auto* data = reinterpret_cast<const uint8_t*>(input.data.constData());
        const uint8_t* config = nullptr;
        size_t size = input.data.size(), configSize = 0;
        const bool key = input.flags & STREAM_MEDIA_KEY;
        if (key && stream_media_key_parse(data, size, &config, &configSize, &data, &size) != STREAM_OK) return AVERROR_INVALIDDATA;
        auto open = [&] {
            // Допускаем выравнивание внутренних буферов FFmpeg; фактическая геометрия проверяется ниже.
            const auto maxPixels = int64_t(image.width() + 128) * (height + 128);
            return decoder.open(device, id, input.format, config, configSize, input.stripe, maxPixels);
        };
        if (!decoder) {
            if (!key) return AVERROR_INVALIDDATA;
            const int result = open();
            if (result < 0) return result;
        }
        int result = av_new_packet(packet, int(size));
        if (result < 0) return result;
        std::memcpy(packet->data, data, size); packet->pts = packet->dts = int64_t(input.pts);
        const bool trace = debug_should_output(DEBUG_LEVEL_TRACE, DEBUG_CATEGORY_VIDEO);
        const auto start = trace ? int64_t(stream_latency_now()) : 0;
        int64_t received = 0;
        auto decodePacket = [&] {
            int rc = decoder.send(packet);
            if (rc >= 0) rc = decoder.receive(frame);
            if (rc < 0) return rc;
            if (frame->width != image.width() || frame->height != height || frame->best_effort_timestamp != int64_t(input.pts)
                || (frame->flags & AV_FRAME_FLAG_CORRUPT)) return AVERROR_INVALIDDATA;
            if (decodedAt) *decodedAt = stream_latency_now();
            if (trace) received = int64_t(stream_latency_now());
            if (defer && decoder.hardware()) {
                if (!pending) pending = av_frame_alloc();
                if (!pending) return AVERROR(ENOMEM);
                av_frame_move_ref(pending, frame);
                saved = input; savedTop = top;
                return 0;
            }
            return decoder.download(frame);
        };
        result = decodePacket();
        if (result < 0 && key && decoder.fallBack("stripe KEY", result)) {
            av_frame_unref(frame);
            result = open();
            if (result >= 0) result = decodePacket();
        }
        av_packet_unref(packet);
        if (result < 0) { av_frame_unref(frame); return result; }
        if (pending && pending->buf[0]) {
            DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "desktop stripe queued frame=%llu stripe=%u send_receive_us=%lld",
                (unsigned long long)input.frameId, input.stripe, (long long)(received - start));
            return 0;
        }
        const auto downloaded = trace ? int64_t(stream_latency_now()) : 0;
        result = converter.convert(*frame, image, top);
        if (trace) DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "desktop stripe stages id=%llu frame=%llu stripe=%u gpu=%d "
            "send_receive_us=%lld download_us=%lld rgb_us=%lld result=%d",
            (unsigned long long)id, (unsigned long long)input.frameId, input.stripe, int(decoder.hardware()),
            (long long)(received - start), (long long)(downloaded - received), (long long)(int64_t(stream_latency_now()) - downloaded), result);
        av_frame_unref(frame); return result;
    }
    // Видеопоток. FFmpeg ждёт GPU внутри download. К моменту первого ожидания уже поданы доступные полосы.
    int finish(uint64_t id, AVPacket* packet, AVFrame* frame, QImage& image) {
        if (!pending || !pending->buf[0]) return 0;
        auto input = std::exchange(saved, {});
        av_frame_move_ref(frame, pending);
        const auto begin = int64_t(stream_latency_now());
        const int height = frame->height;
        int rc = decoder.download(frame);
        const auto downloaded = int64_t(stream_latency_now());
        if (rc < 0) {
            av_frame_unref(frame);
            if (!(input.flags & STREAM_MEDIA_KEY) || !decoder.fallBack("stripe download", rc)) return rc;
            return decode(nullptr, id, input, packet, frame, image, savedTop, height, nullptr);
        }
        rc = converter.convert(*frame, image, savedTop);
        av_frame_unref(frame);
        DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "desktop stripe readback frame=%llu stripe=%u download_us=%lld rgb_us=%lld result=%d",
            (unsigned long long)input.frameId, input.stripe, (long long)(downloaded - begin), (long long)(int64_t(stream_latency_now()) - downloaded), rc);
        return rc;
    }
};
