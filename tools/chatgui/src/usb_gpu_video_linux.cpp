#include "usb_gpu_video.h"
#include "live_video_pixels.h"
#include "debug_config.h"
#include <QDir>
#include <va/va.h>
#include <va/va_vpp.h>
#include <algorithm>
#include <cstring>
#include <map>
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_vaapi.h>
}

namespace {
using Dimensions = std::pair<int, int>;
QString ffError(int rc) { char text[AV_ERROR_MAX_STRING_SIZE]; av_strerror(rc, text, sizeof(text)); return QString::fromUtf8(text); }

AVPixelFormat selectVaapi(AVCodecContext*, const AVPixelFormat* choices) {
    for (; *choices != AV_PIX_FMT_NONE; ++choices) if (*choices == AV_PIX_FMT_VAAPI) return *choices;
    DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "USB JPEG decoder did not offer a VA surface");
    return AV_PIX_FMT_NONE;
}

// Декодер и предпросмотр работают на одном устройстве, но у каждого свой контекст VPP и свои пулы.
struct VaProcessor {
    AVBufferRef* device = nullptr;
    VADisplay display = nullptr;
    VAContextID vpp = VA_INVALID_ID;
    VAConfigID config = VA_INVALID_ID;
    std::map<Dimensions, AVBufferRef*> pools;
    QString error;
    ~VaProcessor() {
        if (vpp != VA_INVALID_ID) vaDestroyContext(display, vpp);
        if (config != VA_INVALID_ID) vaDestroyConfig(display, config);
        for (auto& item : pools) av_buffer_unref(&item.second);
        av_buffer_unref(&device);
    }
    bool fail(const char* stage, const QString& reason) {
        error = QString::fromLatin1(stage) + QStringLiteral(": ") + reason;
        DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "USB GPU stage=%s error=%s", stage, qPrintable(reason)); return false;
    }
    bool va(const char* stage, VAStatus rc) { return rc == VA_STATUS_SUCCESS || fail(stage, QString::fromLatin1(vaErrorStr(rc))); }
    bool initialize(QSize size) {
        return va("create VPP config", vaCreateConfig(display, VAProfileNone, VAEntrypointVideoProc, nullptr, 0, &config))
            && va("create VPP context", vaCreateContext(display, config, size.width(), size.height(), VA_PROGRESSIVE, nullptr, 0, &vpp));
    }
    AVBufferRef* pool(QSize size);
    AVFrame* allocate(QSize size);
    bool blit(const AVFrame& source, AVFrame& target, int top, int height);
};
}

struct UsbGpuVideo::Impl : VaProcessor {
    std::map<Dimensions, AVCodecContext*> decoders;
    ~Impl() { for (auto& item : decoders) avcodec_free_context(&item.second); }
    AVCodecContext* decoder(int w, int h) {
        auto& ctx = decoders[{w, h}];
        if (ctx) return ctx;
        const AVCodec* codec = avcodec_find_decoder(AV_CODEC_ID_MJPEG);
        ctx = codec ? avcodec_alloc_context3(codec) : nullptr;
        if (!ctx) { fail("allocate MJPEG decoder", "MJPEG decoder or memory unavailable"); return nullptr; }
        ctx->get_format = selectVaapi; ctx->hw_device_ctx = av_buffer_ref(device);
        ctx->width = w; ctx->height = h; ctx->thread_count = 1; ctx->pkt_timebase = {1, 1000000};
        const int rc = ctx->hw_device_ctx ? avcodec_open2(ctx, codec, nullptr) : AVERROR(ENOMEM);
        if (rc < 0) { fail("open MJPEG decoder", ffError(rc)); avcodec_free_context(&ctx); }
        return ctx;
    }
};

UsbGpuVideo::UsbGpuVideo() : m(std::make_unique<Impl>()) {}
UsbGpuVideo::~UsbGpuVideo() = default;
QString UsbGpuVideo::error() const { return m->error; }

QStringList UsbGpuVideo::adapters() {
    QDir drm(QStringLiteral("/dev/dri"));
    QStringList result;
    for (const auto& name : drm.entryList({QStringLiteral("renderD*")}, QDir::System | QDir::Files, QDir::Name))
        result.append(drm.absoluteFilePath(name));
    return result;
}

QString UsbGpuVideo::open(const QByteArray& adapter, QSize size) {
    m = std::make_unique<Impl>();
    const int rc = av_hwdevice_ctx_create(&m->device, AV_HWDEVICE_TYPE_VAAPI, adapter.constData(), nullptr, 0);
    if (rc < 0) { m->fail("open DRM adapter", ffError(rc)); return m->error; }
    auto* hw = reinterpret_cast<AVHWDeviceContext*>(m->device->data);
    m->display = static_cast<AVVAAPIDeviceContext*>(hw->hwctx)->display;
    VAConfigAttrib formats{VAConfigAttribRTFormat, 0};
    if (!m->va("query baseline JPEG decoding", vaGetConfigAttributes(m->display, VAProfileJPEGBaseline, VAEntrypointVLD, &formats, 1))) return m->error;
    if (formats.value == VA_ATTRIB_NOT_SUPPORTED || !formats.value) {
        m->fail("query baseline JPEG decoding", QStringLiteral("adapter has no JPEG output format")); return m->error;
    }
    if (!m->initialize(size)) return m->error;
    DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "USB JPEG hardware device=%s driver=%s size=%dx%d",
        adapter.constData(), vaQueryVendorString(m->display), size.width(), size.height());
    return {};
}

AVBufferRef* UsbGpuVideo::pool(QSize size) { return m->pool(size); }
AVFrame* UsbGpuVideo::allocate(QSize size) { return m->allocate(size); }

AVBufferRef* VaProcessor::pool(QSize size) {
    auto& pool = pools[{size.width(), size.height()}];
    if (pool) return pool;
    pool = av_hwframe_ctx_alloc(device);
    if (!pool) { fail("allocate NV12 pool", "out of memory"); return nullptr; }
    auto* ctx = reinterpret_cast<AVHWFramesContext*>(pool->data);
    ctx->format = AV_PIX_FMT_VAAPI; ctx->sw_format = AV_PIX_FMT_NV12;
    ctx->width = size.width(); ctx->height = size.height();
    const int rc = av_hwframe_ctx_init(pool);
    if (rc < 0) { fail("initialize NV12 pool", ffError(rc)); av_buffer_unref(&pool); }
    return pool;
}

AVFrame* VaProcessor::allocate(QSize size) {
    auto* frames = pool(size);
    if (!frames) return nullptr;
    AVFrame* target = av_frame_alloc();
    const int rc = target ? av_hwframe_get_buffer(frames, target, 0) : AVERROR(ENOMEM);
    if (rc < 0) { fail("allocate GPU surface", ffError(rc)); av_frame_free(&target); return nullptr; }
    target->colorspace = AVCOL_SPC_BT709; target->color_range = AVCOL_RANGE_MPEG;
    target->color_primaries = AVCOL_PRI_BT709; target->color_trc = AVCOL_TRC_BT709;
    return target;
}

bool UsbGpuVideo::write(const std::vector<uint8_t>& jpeg, int width, int height, AVFrame& target, int top) {
    if (target.format != AV_PIX_FMT_VAAPI || width != target.width || height < 1 || top < 0 || top + height > target.height)
        return m->fail("JPEG output rectangle", "invalid VA surface geometry");
    auto* decoder = m->decoder(width, height);
    if (!decoder) return false;
    AVPacket* packet = av_packet_alloc();
    AVFrame* decoded = av_frame_alloc();
    int rc = packet && decoded ? av_new_packet(packet, int(jpeg.size())) : AVERROR(ENOMEM);
    if (rc >= 0) {
        std::memcpy(packet->data, jpeg.data(), jpeg.size());
        rc = avcodec_send_packet(decoder, packet);
    }
    if (rc >= 0) rc = avcodec_receive_frame(decoder, decoded);
    av_packet_free(&packet);
    if (rc < 0 || decoded->format != AV_PIX_FMT_VAAPI || decoded->width != width || decoded->height != height || decoded->decode_error_flags) {
        av_frame_free(&decoded); return m->fail("decode MJPEG to VA surface", rc < 0 ? ffError(rc) : QStringLiteral("invalid output"));
    }
    // JPEG full-range BT.601 -> NV12 limited BT.709, с сохранением уже заполненных строк назначения.
    const bool ok = m->blit(*decoded, target, top, height);
    av_frame_free(&decoded);
    return ok;
}

bool VaProcessor::blit(const AVFrame& source, AVFrame& target, int top, int height) {
    VARectangle from{0, 0, uint16_t(source.width), uint16_t(source.height)};
    VARectangle to{0, int16_t(top), uint16_t(target.width), uint16_t(height)};
    VAProcPipelineParameterBuffer pipe{};
    pipe.surface = VASurfaceID(uintptr_t(source.data[3]));
    pipe.surface_region = &from; pipe.output_region = &to;
    pipe.surface_color_standard = source.colorspace == AVCOL_SPC_BT709 ? VAProcColorStandardBT709 : VAProcColorStandardBT601;
    pipe.output_color_standard = VAProcColorStandardBT709;
    pipe.input_color_properties.color_range = source.color_range == AVCOL_RANGE_MPEG ? VA_SOURCE_RANGE_REDUCED : VA_SOURCE_RANGE_FULL;
    pipe.output_color_properties.color_range = VA_SOURCE_RANGE_REDUCED;
    VABufferID params = VA_INVALID_ID;
    const bool created = va("VPP parameters", vaCreateBuffer(display, vpp, VAProcPipelineParameterBufferType, sizeof(pipe), 1, &pipe, &params));
    bool ok = created && va("VPP begin", vaBeginPicture(display, vpp, VASurfaceID(uintptr_t(target.data[3]))));
    if (ok) {
        ok = va("VPP render", vaRenderPicture(display, vpp, &params, 1));
        const bool ended = va("VPP end", vaEndPicture(display, vpp));
        ok = ok && ended;
    }
    if (created) vaDestroyBuffer(display, params);
    return ok;
}

struct UsbGpuPreview::Impl {
    VaProcessor scale;
    std::map<Dimensions, LiveVideoRgbConverter> converters;
    int download(const AVFrame& input, QImage& image, int top) {
        AVFrame* pixels = av_frame_alloc();
        int rc = pixels ? av_hwframe_transfer_data(pixels, &input, 0) : AVERROR(ENOMEM);
        if (rc >= 0) rc = av_frame_copy_props(pixels, &input);
        if (rc >= 0) rc = converters[{input.width, input.height}].convert(*pixels, image, top);
        av_frame_free(&pixels);
        return rc;
    }
};
UsbGpuPreview::UsbGpuPreview() : m(std::make_unique<Impl>()) {}
UsbGpuPreview::~UsbGpuPreview() = default;
int UsbGpuPreview::readback(std::span<const AVFrame* const> parts, QImage& image, bool reduce) {
    int top = 0;
    if (!reduce) {
        for (const auto* part : parts) {
            const int rc = m->download(*part, image, top);
            if (rc < 0) return rc;
            top += part->height;
        }
        return 0;
    }
    auto& scale = m->scale;
    if (!scale.device) {
        auto* frames = reinterpret_cast<AVHWFramesContext*>(parts.front()->hw_frames_ctx->data);
        scale.device = av_buffer_ref(frames->device_ref);
        if (!scale.device) return AVERROR(ENOMEM);
        scale.display = static_cast<AVVAAPIDeviceContext*>(frames->device_ctx->hwctx)->display;
        if (!scale.initialize(image.size())) return AVERROR_EXTERNAL;
    }
    AVFrame* scaled = scale.allocate(image.size());
    if (!scaled) return AVERROR_EXTERNAL;
    for (const auto* part : parts) {
        if (!scale.blit(*part, *scaled, top, part->height/2)) { av_frame_free(&scaled); return AVERROR_EXTERNAL; }
        top += part->height/2;
    }
    const int rc = m->download(*scaled, image, 0);
    av_frame_free(&scaled);
    return rc;
}
