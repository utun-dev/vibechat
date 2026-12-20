#include "live_video_pixels.h"
#include "live_video_encoder.h"
#include "debug_config.h"
#include <QPainter>
#include <libyuv/convert.h>
#include <libyuv/convert_argb.h>
#include <libyuv/convert_from_argb.h>
#include <libyuv/planar_functions.h>
#include <libyuv/scale_argb.h>
extern "C" {
#include <libavutil/frame.h>
#include <libavutil/pixdesc.h>
#include <libswscale/swscale.h>
}

QImage fitLiveRgb32(const QImage& image, QSize size, bool fast) {
    const bool rgb32 = image.format() == QImage::Format_RGB32;
    if (image.size() == size && rgb32) return image;
    QImage canvas(size, QImage::Format_RGB32);
    if (canvas.isNull()) return {};
    const QSize fitted = image.size().scaled(size, Qt::KeepAspectRatio);
    const QRect rect(QPoint((size.width() - fitted.width()) / 2, (size.height() - fitted.height()) / 2), fitted);
    if (fast && rgb32 && !fitted.isEmpty() && image.width() <= 32768 && image.height() <= 32768) {
        // Заполняем чёрным только при наличии полей. ARGBScale пишет непосредственно внутрь canvas.
        if (fitted != size) canvas.fill(Qt::black);
        const int result = libyuv::ARGBScale(image.constBits(), int(image.bytesPerLine()), image.width(), image.height(),
            canvas.scanLine(rect.y()) + rect.x() * 4, int(canvas.bytesPerLine()), fitted.width(), fitted.height(), libyuv::kFilterNone);
        if (result == 0) return canvas;
        DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "libyuv RGB scale failed src=%dx%d dst=%dx%d result=%d; using Qt",
            image.width(), image.height(), size.width(), size.height(), result);
    }
    canvas.fill(Qt::black);
    {
        QPainter painter(&canvas);
        painter.drawImage(rect, image);
    }
    return canvas;
}

int liveRgbTo420(const QImage& image, AVFrame& dst) {
    if (Q_BYTE_ORDER != Q_LITTLE_ENDIAN || image.format() != QImage::Format_RGB32
        || image.size() != QSize(dst.width, dst.height) || ((dst.width | dst.height) & 1)) return 0;
    // В little-endian QImage::Format_RGB32 и libyuv ARGB хранят байты в порядке B, G, R, X.
    const bool bt601 = dst.colorspace == AVCOL_SPC_SMPTE170M || dst.colorspace == AVCOL_SPC_BT470BG;
    const auto* matrix = bt601 ? &libyuv::kArgbI601Constants : &libyuv::kArgbH709Constants;
    const int stride = int(image.bytesPerLine());
    int result;
    if (dst.format == AV_PIX_FMT_NV12) {
        result = libyuv::ARGBToNV12Matrix(image.constBits(), stride, dst.data[0], dst.linesize[0],
            dst.data[1], dst.linesize[1], matrix, dst.width, dst.height);
    } else if (dst.format == AV_PIX_FMT_YUV420P) {
        result = libyuv::ARGBToI420Matrix(image.constBits(), stride, dst.data[0], dst.linesize[0],
            dst.data[1], dst.linesize[1], dst.data[2], dst.linesize[2], matrix, dst.width, dst.height);
    } else return 0;
    return result == 0 ? dst.height : AVERROR(EIO);
}

int scaleLiveNv12(const LiveNv12Frame& input, AVFrame& dst, QRect target, QByteArray& uvScratch) {
    const bool planar = dst.format == AV_PIX_FMT_YUV420P;
    if (!planar && dst.format != AV_PIX_FMT_NV12) return 0;
    const int w = input.size.width(), h = input.size.height();
    const int x = target.x(), y = target.y(), width = target.width(), height = target.height();
    const auto* src = reinterpret_cast<const uint8_t*>(input.pixels.constData());
    auto* outY = dst.data[0] + y * dst.linesize[0] + x;
    auto* outUV = dst.data[1] + y / 2 * dst.linesize[1] + (planar ? x / 2 : x);
    if (planar) uvScratch.resize(width * height / 2);
    auto* uv = planar ? reinterpret_cast<uint8_t*>(uvScratch.data()) : outUV;
    const int uvStride = planar ? width : dst.linesize[1];
    const int result = libyuv::NV12Scale(src, w, src + w * h, w, w, h, outY, dst.linesize[0],
        uv, uvStride, width, height, libyuv::kFilterBilinear);
    if (result != 0) return AVERROR(EIO);
    if (planar) {
        auto* outV = dst.data[2] + y / 2 * dst.linesize[2] + x / 2;
        libyuv::SplitUVPlane(uv, uvStride, outUV, dst.linesize[1], outV, dst.linesize[2], width / 2, height / 2);
    }
    return height;
}

namespace {
const libyuv::YuvConstants* liveNv12Matrix(const AVFrame& frame) {
    if (frame.color_trc == AVCOL_TRC_SMPTE2084 || frame.color_trc == AVCOL_TRC_ARIB_STD_B67) return nullptr;
    if (frame.color_range != AVCOL_RANGE_UNSPECIFIED && frame.color_range != AVCOL_RANGE_MPEG && frame.color_range != AVCOL_RANGE_JPEG)
        return nullptr;
    const bool full = frame.color_range == AVCOL_RANGE_JPEG;
    switch (frame.colorspace) {
        case AVCOL_SPC_BT709: return full ? &libyuv::kYuvF709Constants : &libyuv::kYuvH709Constants;
        case AVCOL_SPC_BT470BG:
        case AVCOL_SPC_SMPTE170M:
        case AVCOL_SPC_UNSPECIFIED: return full ? &libyuv::kYuvJPEGConstants : &libyuv::kYuvI601Constants;
        default: return nullptr;
    }
}

int liveSwsMatrix(AVColorSpace matrix) {
    switch (matrix) {
        case AVCOL_SPC_BT709: return SWS_CS_ITU709;
        case AVCOL_SPC_FCC: return SWS_CS_FCC;
        case AVCOL_SPC_BT470BG:
        case AVCOL_SPC_SMPTE170M: return SWS_CS_ITU601;
        case AVCOL_SPC_SMPTE240M: return SWS_CS_SMPTE240M;
        case AVCOL_SPC_BT2020_NCL: return SWS_CS_BT2020;
        default: return -1;
    }
}
}

LiveVideoRgbConverter::~LiveVideoRgbConverter() { reset(); }

void LiveVideoRgbConverter::reset() {
    sws_freeContext(scale); scale = nullptr;
    format = {}; fastLogged = fastFailed = false;
}

int LiveVideoRgbConverter::convert(const AVFrame& frame, QImage& image, int top) {
    const bool bgra = useRgb32 && image.format() == QImage::Format_RGB32;
    if ((!bgra && image.format() != QImage::Format_RGB888) || !image.isDetached() || frame.width != image.width()
        || frame.height <= 0 || top < 0 || top > image.height() || frame.height > image.height() - top || !frame.data[0]) {
        DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "stream RGB invalid buffer src=%dx%d dst=%dx%d format=%d top=%d detached=%d",
            frame.width, frame.height, image.width(), image.height(), int(image.format()), top, image.isDetached());
        return AVERROR(EINVAL);
    }
    const Format next{frame.width, frame.height, frame.format, bgra ? AV_PIX_FMT_BGRA : AV_PIX_FMT_RGB24,
        frame.colorspace, frame.color_range, frame.color_trc};
    if (!(next == format)) { reset(); format = next; }
    auto* pixels = image.scanLine(top);
    const int stride = int(image.bytesPerLine());
    if (!fastFailed && bgra && frame.format == AV_PIX_FMT_NV12 && !((frame.width | frame.height) & 1)
        && frame.data[1] && frame.linesize[0] >= frame.width && frame.linesize[1] >= frame.width) {
        if (const auto* matrix = liveNv12Matrix(frame)) {
            const int result = libyuv::NV12ToARGBMatrix(frame.data[0], frame.linesize[0], frame.data[1], frame.linesize[1],
                pixels, stride, matrix, frame.width, frame.height);
            if (!result) {
                if (!fastLogged) DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "stream RGB backend=libyuv input=nv12 output=bgra size=%dx%d matrix=%d range=%d",
                    frame.width, frame.height, frame.colorspace, frame.color_range);
                fastLogged = true; return 0;
            }
            DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "stream RGB libyuv failed size=%dx%d result=%d, using swscale", frame.width, frame.height, result);
            fastFailed = true;
        }
    }
    if (!scale) {
        const auto src = static_cast<AVPixelFormat>(format.source), dst = static_cast<AVPixelFormat>(format.output);
        auto createScale = [&] {
            return sws_getContext(frame.width, frame.height, src, frame.width, frame.height, dst, SWS_BILINEAR, nullptr, nullptr, nullptr);
        };
        scale = createScale();
        if (!scale) {
            DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "stream RGB swscale cannot open input=%d output=%d size=%dx%d",
                format.source, format.output, frame.width, frame.height);
            return AVERROR(EINVAL);
        }
        const int matrix = liveSwsMatrix(frame.colorspace);
        const auto* description = av_pix_fmt_desc_get(src);
        if (description && !(description->flags & AV_PIX_FMT_FLAG_RGB) && (matrix >= 0 || frame.color_range != AVCOL_RANGE_UNSPECIFIED)) {
            int *in = nullptr, *out = nullptr, srcRange = 0, dstRange = 0, light = 0, contrast = 0, saturation = 0;
            int result = sws_getColorspaceDetails(scale, &in, &srcRange, &out, &dstRange, &light, &contrast, &saturation);
            if (result >= 0) {
                if (frame.color_range == AVCOL_RANGE_JPEG) srcRange = 1;
                else if (frame.color_range == AVCOL_RANGE_MPEG) srcRange = 0;
                const int* coefficients = sws_getCoefficients(matrix >= 0 ? matrix : SWS_CS_DEFAULT);
                result = sws_setColorspaceDetails(scale, coefficients, srcRange, coefficients, dstRange, light, contrast, saturation);
            }
            if (result < 0) {
                DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "stream RGB swscale color setup failed, using defaults input=%d matrix=%d range=%d result=%d",
                    format.source, frame.colorspace, frame.color_range, result);
                sws_freeContext(scale); scale = createScale();
                if (!scale) {
                    DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "stream RGB swscale default setup failed input=%d output=%d size=%dx%d",
                        format.source, format.output, frame.width, frame.height);
                    return result;
                }
            }
        }
        DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "stream RGB backend=swscale input=%d output=%d size=%dx%d matrix=%d range=%d transfer=%d",
            format.source, format.output, frame.width, frame.height, frame.colorspace, frame.color_range, frame.color_trc);
    }
    uint8_t* output[] = {pixels, nullptr, nullptr, nullptr}; int strides[] = {stride, 0, 0, 0};
    const int result = sws_scale(scale, frame.data, frame.linesize, 0, frame.height, output, strides);
    if (result == frame.height) return 0;
    DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "stream RGB swscale failed size=%dx%d result=%d", frame.width, frame.height, result);
    return result < 0 ? result : AVERROR(EIO);
}
