#include "live_video_encoder.h"
#include "video_codec_log.h"
#include <QElapsedTimer>
#include <QStringList>
#include <QThread>
#include <algorithm>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <deque>
#ifdef HAVE_FFMPEG
#include "live_video_pixels.h"
#include "stream_software_decoder.h"
#endif
extern "C" {
#include "../../../src/stream/stream_media.h"
#include "../../../src/call/call_video_bitstream.h"
#include "../../../src/video/video.h"
#ifdef HAVE_FFMPEG
#include <libavcodec/avcodec.h>
#include <libavcodec/bsf.h>
#include <libavutil/hwcontext.h>
#include <libavutil/cpu.h>
#include <libavutil/imgutils.h>
#include <libavutil/opt.h>
#include <libavutil/pixdesc.h>
#include <libswscale/swscale.h>
#endif
}

struct LiveVideoEncoder::Impl {
    QString error, name;
    QByteArray packetConfiguration; // AV1/libaom: конфигурация первого packet сохраняется для последующих KEY.
    LiveVideoConfig config;
    int64_t submittedFrames = 0;
    bool forcedKeys = true;
    bool mapPts = false;
    bool asyncStrips = false; // Полосы AMF с отдельным опросом выхода в StreamEncoder.
    std::deque<std::pair<int64_t, uint64_t>> timestamps; // Codec PTS -> исходный capture PTS; максимум восемь входов.
    QElapsedTimer reportTimer;
    unsigned inputs = 0, outputs = 0, keys = 0;
    bool slowReported = false;
    qint64 prepareMax = 0, submitMax = 0, drainMax = 0, receiveMax = 0, keyMax = 0, deltaMax = 0;
    qint64 rgbFitMax = 0, rgbWritableMax = 0, rgbConvertMax = 0;
#ifdef HAVE_FFMPEG
    AVCodecContext* codec = nullptr;
    AVBSFContext* filter = nullptr;
    AVBSFContext* headers = nullptr; // Только чтение заголовков KEY при video=trace, исходный пакет не меняется.
    bool headersAttempted = false;
    AVFrame* frame = nullptr;
    AVBufferRef* device = nullptr;
    SwsContext* scale = nullptr; // Вход NV12 и резервная конвертация RGB.
    unsigned rgbLibyuv = 0, rgbSwscale = 0, rgbResized = 0;
    bool rgbFastFailed = false;
    QByteArray nv12ScaleUv; // Только для ресайза NV12 → I420. Y пишется прямо в encoder frame.
    unsigned nv12Scaled = 0;
    // У RX 480 после проверки двух IDR остаётся принятый кадр. Дожидаемся EOF до освобождения сессии AMF.
    void drainAmf() {
        if (!codec || !submittedFrames || !name.endsWith("_amf")) return;
        if (!codec->hw_frames_ctx && !asyncStrips && config.profile != LiveVideoProfile::H264ConstrainedBaseline) return;
        DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "AMF encoder finishing size=%dx%d fps=%d submitted=%lld pending=%zu",
                    config.width, config.height, config.fps, (long long)submittedFrames, timestamps.size());
        AVPacket* packet = av_packet_alloc();
        int result = packet ? 0 : AVERROR(ENOMEM);
        bool endSent = false;
        QElapsedTimer drainTime; drainTime.start();
        unsigned discarded = 0;
        while (result == 0) {
            result = avcodec_receive_packet(codec, packet);
            if (result == 0) { ++discarded; av_packet_unref(packet); }
            else if (result == AVERROR(EAGAIN) && !endSent) {
                result = avcodec_send_frame(codec, nullptr);
                endSent = result == 0 || result == AVERROR_EOF;
                if (result == AVERROR_EOF) result = 0; // Ранее начатый drain тоже дочитываем до EOF от receive_packet.
            }
            if (result == AVERROR(EAGAIN) && drainTime.elapsed() < 500) { QThread::usleep(100); result = 0; }
        }
        av_packet_free(&packet);
        if (result != AVERROR_EOF) {
            char error[AV_ERROR_MAX_STRING_SIZE]; av_strerror(result, error, sizeof(error));
            DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "AMF encoder drain failed size=%dx%d fps=%d submitted=%lld discarded=%u: %s",
                       config.width, config.height, config.fps, (long long)submittedFrames, discarded, error);
        } else {
            DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "AMF encoder drained size=%dx%d fps=%d submitted=%lld discarded=%u",
                        config.width, config.height, config.fps, (long long)submittedFrames, discarded);
        }
    }
    ~Impl() {
        drainAmf();
        av_bsf_free(&headers); av_bsf_free(&filter); avcodec_free_context(&codec); av_frame_free(&frame);
        av_buffer_unref(&device); sws_freeContext(scale);
    }
#endif
};
LiveVideoEncoder::LiveVideoEncoder() : m(std::make_unique<Impl>()) {}
LiveVideoEncoder::~LiveVideoEncoder() = default;
void LiveVideoEncoder::close() { m = std::make_unique<Impl>(); }
QString LiveVideoEncoder::error() const { return m->error; }
QString LiveVideoEncoder::name() const { return m->name; }
unsigned LiveVideoEncoder::pendingFrames() const { return static_cast<unsigned>(m->timestamps.size()); }
bool LiveVideoEncoder::asyncStripeOutput() const { return m->asyncStrips; }
QString LiveVideoEncoder::codecName(int codec) {
    static const char* names[] = {"", "H.264", "H.265", "VP9", "AV1", "H.266"};
    return codec >= 1 && codec <= 5 ? QString::fromLatin1(names[codec]) : QString();
}

#ifdef HAVE_FFMPEG
namespace {
QString ffError(int result) { char text[AV_ERROR_MAX_STRING_SIZE]; av_strerror(result, text, sizeof(text)); return QString::fromUtf8(text); }
QList<QByteArray> encoders(int codec) {
    switch (codec) {
    case STREAM_MEDIA_H264: return {"h264_nvenc", "h264_qsv", "h264_amf", "h264_vaapi", "libx264", "libopenh264"};
    case STREAM_MEDIA_H265: return {"hevc_nvenc", "hevc_qsv", "hevc_amf", "hevc_vaapi", "libx265"};
    case STREAM_MEDIA_VP9: return {"vp9_qsv", "vp9_vaapi", "libvpx-vp9"};
    // FFmpeg/SVT не принимает произвольный KEY при GOP>1; libaom поддерживает нужный live-контракт.
    case STREAM_MEDIA_AV1: return {"av1_nvenc", "av1_qsv", "av1_amf", "av1_vaapi", "libaom-av1"};
    case STREAM_MEDIA_H266: return {"libvvenc"};
    default: return {};
    }
}
bool matchesBackend(const QByteArray& name, LiveVideoEncoder::Backend backend) {
    bool hardware = name.endsWith("_nvenc") || name.endsWith("_qsv") || name.endsWith("_amf") || name.endsWith("_vaapi");
    return backend == LiveVideoEncoder::Backend::Automatic || hardware == (backend == LiveVideoEncoder::Backend::HardwareOnly);
}
AVPixelFormat softwareFormat(const AVCodec* codec, bool hardware = false) {
    const AVPixelFormat* formats = nullptr;
#if LIBAVCODEC_VERSION_MAJOR >= 61
    avcodec_get_supported_config(nullptr, codec, AV_CODEC_CONFIG_PIX_FORMAT, 0, reinterpret_cast<const void**>(&formats), nullptr);
#else
    formats = codec->pix_fmts;
#endif
    for (auto preferred : {hardware ? AV_PIX_FMT_NV12 : AV_PIX_FMT_YUV420P,
                           hardware ? AV_PIX_FMT_YUV420P : AV_PIX_FMT_NV12, AV_PIX_FMT_YUV420P10LE}) {
        if (!formats) return preferred;
        for (auto f = formats; *f != AV_PIX_FMT_NONE; f++) if (*f == preferred) return preferred;
    }
    return AV_PIX_FMT_NONE;
}

// AVC/HEVC передаются в Annex B. У VP9/AV1 проверяем контейнер KEY, содержимое проверяет декодер при пробе.
bool validStripePicture(const LiveEncodedFrame& encoded, int codec) {
    const auto* frame = reinterpret_cast<const uint8_t*>(encoded.data.constData());
    size_t frameSize = encoded.data.size();
    if (encoded.key) {
        const uint8_t* header; size_t headerSize;
        if (stream_media_key_parse(frame, frameSize, &header, &headerSize, &frame, &frameSize) != STREAM_OK) return false;
    }
    if (codec == STREAM_MEDIA_VP9 || codec == STREAM_MEDIA_AV1) return frameSize != 0;
    const bool hevc = codec == STREAM_MEDIA_H265;
    bool found = false;
    for (size_t i = 0; i + 4 < frameSize; ++i) {
        const auto* p = frame + i;
        const unsigned prefix = p[0] == 0 && p[1] == 0 ? (p[2] == 1 ? 3 : p[2] == 0 && p[3] == 1 ? 4 : 0) : 0;
        if (!prefix) continue;
        const unsigned type = hevc ? (p[prefix] >> 1) & 63 : p[prefix] & 31;
        if (hevc ? type >= 32 : type == 0 || type > 5) continue;
        if (hevc && !encoded.key && type >= 16) return false;
        if ((hevc ? type == 19 || type == 20 : type == 5) != encoded.key) return false;
        found = true;
    }
    return found;
}

// Проверяем произвольный вход в VP9/AV1 после нескольких дельт. Нужен вывод сразу, без drain.
bool independentStripeKey(const LiveVideoConfig& config, const LiveEncodedFrame& unit) {
    const auto id = config.codec == STREAM_MEDIA_AV1 ? AV_CODEC_ID_AV1 : AV_CODEC_ID_VP9;
    const auto* codec = streamSoftwareDecoder(id);
    if (!codec) return false;
    const uint8_t *header, *data;
    size_t headerSize, size;
    if (stream_media_key_parse(reinterpret_cast<const uint8_t*>(unit.data.constData()), unit.data.size(),
                               &header, &headerSize, &data, &size) != STREAM_OK) return false;
    auto* decoder = avcodec_alloc_context3(codec);
    auto* packet = av_packet_alloc();
    auto* frame = av_frame_alloc();
    bool ok = decoder && packet && frame;
    if (ok) {
        decoder->thread_count = 1;
        decoder->flags |= AV_CODEC_FLAG_LOW_DELAY;
        if (headerSize) {
            decoder->extradata = static_cast<uint8_t*>(av_mallocz(headerSize + AV_INPUT_BUFFER_PADDING_SIZE));
            if (decoder->extradata) {
                std::memcpy(decoder->extradata, header, headerSize);
                decoder->extradata_size = int(headerSize);
            } else ok = false;
        }
    }
    if (ok && avcodec_open2(decoder, codec, nullptr) >= 0 && av_new_packet(packet, int(size)) >= 0) {
        std::memcpy(packet->data, data, size);
        packet->pts = packet->dts = int64_t(unit.pts);
        ok = avcodec_send_packet(decoder, packet) == 0 && avcodec_receive_frame(decoder, frame) == 0
            && frame->width == config.width && frame->height == config.height && frame->best_effort_timestamp == int64_t(unit.pts)
            && !(frame->flags & AV_FRAME_FLAG_CORRUPT);
    } else ok = false;
    av_frame_free(&frame); av_packet_free(&packet); avcodec_free_context(&decoder);
    return ok;
}

bool verifiedProfile(const LiveVideoConfig& config, const QList<LiveEncodedFrame>& output) {
    if (output.size() != 1 || !output.front().key) return false;
    const auto& data = output.front().data;
    call_video_format format{1, uint16_t(config.width), uint16_t(config.height), uint16_t(config.fps),
        uint16_t(config.rotation), uint8_t(config.codec), uint8_t(config.level), uint32_t(config.bitrate),
        uint8_t(config.codec == STREAM_MEDIA_H264 ? CALL_VIDEO_CONSTRAINED_BASELINE : CALL_VIDEO_MAIN)};
    if (call_video_check_key(&format, reinterpret_cast<const uint8_t*>(data.constData()), data.size())) {
        CODEC_LOG(DEBUG_LEVEL_ERROR, DEBUG_CATEGORY_VIDEO, "live call KEY verification failed codec=%d size=%dx%d level=%d bytes=%lld",
            config.codec, config.width, config.height, config.level, (long long)data.size());
        return false;
    }
    const uint8_t *header, *frame; size_t headerSize, frameSize;
    if (stream_media_key_parse(reinterpret_cast<const uint8_t*>(data.constData()), data.size(),
                               &header, &headerSize, &frame, &frameSize) != STREAM_OK) return false;
    QByteArray annex(reinterpret_cast<const char*>(header), headerSize); annex.append(reinterpret_cast<const char*>(frame), frameSize);
    bool idr = false, mainTier = config.codec == STREAM_MEDIA_H264;
    for (qsizetype i = 0; i + 4 < annex.size(); i++) {
        const auto* p = reinterpret_cast<const uint8_t*>(annex.constData() + i);
        int prefix = p[0] == 0 && p[1] == 0 ? (p[2] == 1 ? 3 : p[2] == 0 && p[3] == 1 ? 4 : 0) : 0;
        if (!prefix || i + prefix >= annex.size()) continue;
        int type = config.codec == STREAM_MEDIA_H264 ? p[prefix] & 31 : (p[prefix] >> 1) & 63;
        idr |= config.codec == STREAM_MEDIA_H264 ? type == 5 : type == 19 || type == 20;
        if (config.codec == STREAM_MEDIA_H265 && type == 33 && i + prefix + 3 < annex.size())
            mainTier = (p[prefix + 3] & 0x20) == 0;
    }
    const AVCodec* codec = avcodec_find_decoder(config.codec == STREAM_MEDIA_H264 ? AV_CODEC_ID_H264 : AV_CODEC_ID_HEVC);
    AVCodecContext* decoder = codec ? avcodec_alloc_context3(codec) : nullptr;
    AVPacket* packet = av_packet_alloc(); AVFrame* decoded = av_frame_alloc();
    int result = decoder && packet && decoded ? 0 : AVERROR(ENOMEM);
    if (result >= 0) { decoder->thread_count = 1; result = avcodec_open2(decoder, codec, nullptr); }
    if (result >= 0) result = av_new_packet(packet, annex.size());
    if (result >= 0) { memcpy(packet->data, annex.constData(), annex.size()); result = avcodec_send_packet(decoder, packet); }
    if (result >= 0) result = avcodec_receive_frame(decoder, decoded);
    int profile = config.codec == STREAM_MEDIA_H264 ? AV_PROFILE_H264_CONSTRAINED_BASELINE : AV_PROFILE_HEVC_MAIN;
    bool valid = result >= 0 && idr && mainTier && decoder->profile == profile && decoder->level == config.level
        && !decoder->has_b_frames && decoded->format == AV_PIX_FMT_YUV420P
        && decoded->width == config.width && decoded->height == config.height;
    if (!valid) CODEC_LOG(DEBUG_LEVEL_ERROR, DEBUG_CATEGORY_VIDEO,
        "live profile verification failed codec=%d result=%d idr=%d main_tier=%d profile=%d/%d level=%d/%d pixel=%d B=%d",
        config.codec, result, idr, mainTier, decoder ? decoder->profile : -1, profile,
        decoder ? decoder->level : -1, config.level, decoded ? decoded->format : -1, decoder ? decoder->has_b_frames : -1);
    av_frame_free(&decoded); av_packet_free(&packet); avcodec_free_context(&decoder); return valid;
}
}
#endif

bool LiveVideoEncoder::open(const LiveVideoConfig& config, Backend backend, AVBufferRef* inputFrames) {
    close();
    bool constrained = config.profile != LiveVideoProfile::Automatic;
    if (config.width < 16 || config.height < 16 || config.width > 4096 || config.height > 4096
        || config.width % 2 || config.height % 2 || config.fps < 1 || config.fps > 60
        || config.bitrate < 64000 || config.bitrate > 16000000 || config.codec < 1 || config.codec > 5
        || config.vbvBits < 0 || config.vbvBits > 16000000 || config.references < 0 || config.references > 16
        || config.maxQp < -1 || config.maxQp > 51 || (config.maxQp >= 0 && (constrained || config.codec > STREAM_MEDIA_H265))
        || (config.manualKeyframes && (constrained || config.codec > STREAM_MEDIA_AV1))
        || (constrained && (config.level <= 0 || config.level > 255 || config.references != 1 || !config.vbvBits
            || !((config.codec == 1 && config.profile == LiveVideoProfile::H264ConstrainedBaseline)
                || (config.codec == 2 && config.profile == LiveVideoProfile::H265Main))))) {
        m->error = "Invalid video configuration"; CODEC_LOG(DEBUG_LEVEL_ERROR, DEBUG_CATEGORY_VIDEO,
            "desktop encoder invalid configuration"); return false;
    }
#ifdef HAVE_FFMPEG
    video_ffmpeg_init();
    QStringList failures;
    for (const auto& name : encoders(config.codec)) {
        if (!matchesBackend(name, backend)) continue;
        if (!config.backend.isEmpty() && name != config.backend.toLatin1()) continue;
        if (config.manualKeyframes && name == "libopenh264") continue;
        const AVCodec* encoder = avcodec_find_encoder_by_name(name.constData());
        if (!encoder) continue;
        const bool qsv = name.endsWith("_qsv");
        VideoCodecErrors diagnostics;
        // Проба не оставляет references/PTS в live-контексте: после двух KEY encoder открывается заново.
        bool probing = true;
        bool amfLowLatency = !constrained && config.codec == STREAM_MEDIA_H265;
        for (;;) {
            close(); m->config = config; m->name = QString::fromLatin1(name);
            m->codec = avcodec_alloc_context3(encoder);
            if (!m->codec) { m->error = "Video encoder allocation failed"; break; }
            auto* c = m->codec;
            const bool canPoll = name.endsWith("_amf") && av_opt_find(c->priv_data, "utun_async_output", nullptr, 0, 0);
            // Поверхности HEVC уже опрашивает USB worker, его PTS остаются исходными.
            const bool asyncStrips = config.manualKeyframes && canPoll && (!inputFrames || name == "h264_amf");
            m->asyncStrips = asyncStrips;
            const bool asyncAmf = canPoll && (asyncStrips || inputFrames);
            c->width = config.width; c->height = config.height; c->time_base = {1, 1000000}; c->framerate = {config.fps, 1};
            m->mapPts = constrained || asyncStrips || (qsv && config.manualKeyframes);
            if (m->mapPts && qsv) c->time_base = {1, 90000};
            c->bit_rate = config.bitrate; c->rc_max_rate = config.bitrate;
            if (config.maxQp >= 0) { c->qmin = 0; c->qmax = config.maxQp; }
            c->rc_buffer_size = config.vbvBits ? config.vbvBits : config.bitrate / 4;
            // FFmpeg принимает GOP как int, QSV передаёт его драйверу в 16 битах.
            c->gop_size = (constrained || config.manualKeyframes) ? (qsv ? UINT16_MAX : INT_MAX) : config.fps;
            c->max_b_frames = 0; c->thread_count = 4;
            if (config.references) c->refs = config.references;
            c->flags |= AV_CODEC_FLAG_GLOBAL_HEADER | AV_CODEC_FLAG_CLOSED_GOP;
            // Без LOW_DELAY FFmpeg AMF удерживает один лишний кадр даже при нулевом max_b_frames.
            if (config.manualKeyframes || (inputFrames && name.endsWith("_amf"))) c->flags |= AV_CODEC_FLAG_LOW_DELAY;
            if (constrained) {
                c->flags |= AV_CODEC_FLAG_LOW_DELAY;
                c->level = name.endsWith("_qsv") && config.codec == STREAM_MEDIA_H265 ? config.level / 3 : config.level;
            }
            c->color_range = AVCOL_RANGE_MPEG; c->colorspace = AVCOL_SPC_BT709;
            c->color_primaries = AVCOL_PRI_BT709; c->color_trc = AVCOL_TRC_BT709;
            AVPixelFormat sw = softwareFormat(encoder, !matchesBackend(name, Backend::SoftwareOnly));
            int result = 0;
            if (inputFrames) {
                auto* frames = reinterpret_cast<const AVHWFramesContext*>(inputFrames->data);
                const bool compatible = (name.endsWith("_vaapi") && frames->format == AV_PIX_FMT_VAAPI)
                    || (qsv && frames->format == AV_PIX_FMT_QSV) || (name.endsWith("_amf") && frames->format == AV_PIX_FMT_D3D11);
                if (!compatible || frames->sw_format != AV_PIX_FMT_NV12 || frames->width < c->width || frames->height < c->height) {
                    m->error = QStringLiteral("Incompatible GPU surface pool format=%1 sw=%2 size=%3x%4").arg(frames->format)
                        .arg(frames->sw_format).arg(frames->width).arg(frames->height);
                    DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "encoder surface pool rejected name=%s: %s", name.constData(), qPrintable(m->error));
                    break;
                }
                sw = AV_PIX_FMT_NV12; c->pix_fmt = frames->format;
                c->hw_frames_ctx = av_buffer_ref(inputFrames);
                if (!c->hw_frames_ctx) result = AVERROR(ENOMEM);
            } else if (name.endsWith("_vaapi")) {
                sw = AV_PIX_FMT_NV12; c->pix_fmt = AV_PIX_FMT_VAAPI;
                result = av_hwdevice_ctx_create(&m->device, AV_HWDEVICE_TYPE_VAAPI, nullptr, nullptr, 0);
                if (result >= 0) {
                    c->hw_frames_ctx = av_hwframe_ctx_alloc(m->device);
                    if (!c->hw_frames_ctx) result = AVERROR(ENOMEM);
                    else {
                        auto* frames = reinterpret_cast<AVHWFramesContext*>(c->hw_frames_ctx->data);
                        frames->format = c->pix_fmt; frames->sw_format = sw; frames->width = c->width; frames->height = c->height;
                        frames->initial_pool_size = 4; result = av_hwframe_ctx_init(c->hw_frames_ctx);
                    }
                }
            } else c->pix_fmt = sw;
            if (sw == AV_PIX_FMT_NONE) result = AVERROR(ENOSYS);
            AVDictionary* options = nullptr;
            if (name == "libx264" || name == "libx265") {
                av_dict_set(&options, "preset", "ultrafast", 0); av_dict_set(&options, "tune", "zerolatency", 0);
                av_dict_set(&options, "forced-idr", "1", 0);
                // В HEVC 1080p x265 выигрывает от восьми потоков WPP. У коротких полос отдельные пулы, их не расширяем.
                const int cpuCount = av_cpu_count();
                const int workers = name == "libx265" && config.manualKeyframes && config.height >= 1080 ? std::clamp(cpuCount, 4, 8) : 4;
                QByteArray params = name == "libx264" ? "threads=4:sliced-threads=1:scenecut=0:open-gop=0:repeat-headers=0"
                    : "bframes=0:rc-lookahead=0:open-gop=0:frame-threads=1:wpp=1:log-level=error:pools=" + QByteArray::number(workers);
                if (config.manualKeyframes) params += name == "libx264" ? ":keyint=infinite" : ":keyint=-1:scenecut=0";
                CODEC_LOG(DEBUG_LEVEL_INFO, DEBUG_CATEGORY_VIDEO, "live CPU parallelism encoder=%s workers=%d mode=%s cpu_count=%d size=%dx%d",
                    name.constData(), workers, name == "libx264" ? "sliced" : "wpp/frame-threads=1", cpuCount, config.width, config.height);
                if (constrained) {
                    av_dict_set(&options, "profile", name == "libx264" ? "baseline" : "main", 0);
                    // Оба encoder принимают level × 10 целым: дробный разбор зависит от LC_NUMERIC.
                    QByteArray level = QByteArray::number(name == "libx264" ? config.level : config.level / 3);
                    params += ":ref=1:";
                    if (name == "libx264") params += "level=" + level + ":keyint=infinite";
                    else params += "level-idc=" + level + ":high-tier=0:hrd=0:info=0:scenecut=0:keyint=-1";
                    DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "live encoder level name=%s contract=%d parameter=%s",
                        name.constData(), config.level, level.constData());
                }
                av_dict_set(&options, name == "libx264" ? "x264-params" : "x265-params", params.constData(), 0);
            } else if (name.endsWith("_nvenc")) {
                av_dict_set(&options, "preset", "p1", 0); av_dict_set(&options, "tune", "ull", 0);
                av_dict_set(&options, "zerolatency", "1", 0); av_dict_set(&options, "rc-lookahead", "0", 0);
                av_dict_set(&options, "forced-idr", "1", 0);
                if (constrained || config.manualKeyframes) {
                    av_dict_set(&options, "delay", "0", 0); av_dict_set(&options, "no-scenecut", "1", 0);
                }
                if (constrained) {
                    av_dict_set(&options, "rc", "cbr", 0);
                    av_dict_set(&options, "profile", config.codec == STREAM_MEDIA_H264 ? "baseline" : "main", 0);
                    av_dict_set_int(&options, "level", config.level, 0);
                    if (config.codec == STREAM_MEDIA_H265) av_dict_set(&options, "tier", "main", 0);
                }
            } else if (name.endsWith("_amf")) {
                const char* usage = amfLowLatency ? "lowlatency" : "ultralowlatency";
                av_dict_set(&options, "usage", usage, 0);
                av_dict_set(&options, "quality", "speed", 0);
                bool asyncDepth = av_opt_find(c->priv_data, "async_depth", nullptr, 0, 0);
                if (asyncDepth) av_dict_set(&options, "async_depth", "1", 0);
                const bool forceIdr = config.codec == STREAM_MEDIA_H264 || config.codec == STREAM_MEDIA_H265
                    || (config.manualKeyframes && config.codec == STREAM_MEDIA_AV1);
                bool forceIdrOption = forceIdr && av_opt_find(c->priv_data, "forced_idr", nullptr, 0, 0);
                if (config.manualKeyframes && (!forceIdrOption || (name == "h264_amf" && !canPoll))) {
                    m->error = "AMF lacks forced KEY or required asynchronous output for stripes";
                    av_dict_free(&options); break;
                }
                if (asyncAmf) av_dict_set(&options, "utun_async_output", "1", 0);
                // Для звонка проба обязана подтвердить принудительный IDR и на старом FFmpeg без этой опции.
                m->forcedKeys = constrained || forceIdrOption;
                if (forceIdrOption) av_dict_set(&options, "forced_idr", "1", 0);
                if (constrained || asyncStrips) av_dict_set(&options, "skip_frame", "0", 0);
                if (constrained) {
                    av_dict_set(&options, "rc", "cbr", 0);
                    av_dict_set(&options, "profile", config.codec == STREAM_MEDIA_H264 ? "constrained_baseline" : "main", 0);
                    if (config.codec == STREAM_MEDIA_H265) av_dict_set(&options, "profile_tier", "main", 0);
                }
                CODEC_LOG(DEBUG_LEVEL_INFO, DEBUG_CATEGORY_VIDEO,
                    "desktop AMF low latency settings name=%s usage=%s quality=speed async_depth=%s forced_idr=%d async_output=%d",
                    name.constData(), usage, asyncDepth ? "1" : "driver", m->forcedKeys, asyncAmf);
            } else if (name == "libvpx-vp9" || name == "libaom-av1") {
                av_dict_set(&options, name == "libvpx-vp9" ? "deadline" : "usage", "realtime", 0);
                av_dict_set(&options, "cpu-used", "8", 0);
                av_dict_set(&options, "lag-in-frames", "0", 0); av_dict_set(&options, "row-mt", "1", 0);
            } else if (name.endsWith("_qsv")) {
                av_dict_set(&options, "async_depth", "1", 0); av_dict_set(&options, "look_ahead", "0", 0);
                if (constrained || (config.manualKeyframes && av_opt_find(c->priv_data, "forced_idr", nullptr, 0, 0)))
                    av_dict_set(&options, "forced_idr", "1", 0);
                if (constrained || config.manualKeyframes) av_dict_set(&options, "adaptive_i", "0", 0);
                if (constrained) {
                    av_dict_set(&options, "preset", "veryfast", 0);
                    av_dict_set(&options, "profile", config.codec == STREAM_MEDIA_H264 ? "baseline" : "main", 0);
                    if (config.codec == STREAM_MEDIA_H265) av_dict_set(&options, "tier", "main", 0);
                }
            } else if (name.endsWith("_vaapi")) {
                av_dict_set(&options, "async_depth", "1", 0);
                if (constrained) {
                    c->profile = config.codec == STREAM_MEDIA_H264 ? AV_PROFILE_H264_CONSTRAINED_BASELINE : AV_PROFILE_HEVC_MAIN;
                    av_dict_set(&options, "rc_mode", "CBR", 0);
                }
            } else if (name == "libvvenc") av_dict_set(&options, "preset", "fast", 0);
            if (result >= 0) {
                result = avcodec_open2(c, encoder, &options);
                // RX 480 с Adrenalin 26.1.1 отклоняет AVC ultra-low latency на Init.
                // Повторяем всю пробу с чистым контекстом, затем открываем рабочий с тем же usage.
                if (result < 0 && probing && name == "h264_amf" && !amfLowLatency && result != AVERROR(ENOMEM)) {
                    CODEC_LOG(DEBUG_LEVEL_WARN, DEBUG_CATEGORY_VIDEO,
                        "desktop h264_amf rejected usage=ultralowlatency size=%dx%d rc=%d retry_usage=lowlatency",
                        config.width, config.height, result);
                    amfLowLatency = true;
                    av_dict_free(&options);
                    continue;
                }
            }
            av_dict_free(&options);
            if (result >= 0) {
                m->frame = av_frame_alloc();
                if (!m->frame) result = AVERROR(ENOMEM);
                else {
                    m->frame->format = sw; m->frame->width = c->width; m->frame->height = c->height;
                    m->frame->color_range = c->color_range; m->frame->colorspace = c->colorspace;
                    if (!inputFrames || probing) result = av_frame_get_buffer(m->frame, 32);
                }
            }
            const char* filter = config.codec == STREAM_MEDIA_H264 ? "h264_mp4toannexb"
                : config.codec == STREAM_MEDIA_H265 ? "hevc_mp4toannexb" : config.codec == STREAM_MEDIA_H266 ? "vvc_mp4toannexb" : nullptr;
            if (result >= 0 && filter) {
                auto* bsf = av_bsf_get_by_name(filter);
                result = bsf ? av_bsf_alloc(bsf, &m->filter) : AVERROR(ENOSYS);
                if (result >= 0) result = avcodec_parameters_from_context(m->filter->par_in, c);
                if (result >= 0) { m->filter->time_base_in = c->time_base; result = av_bsf_init(m->filter); }
            }
            if (result < 0) {
                m->error = ffError(result);
                DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "desktop encoder unavailable name=%s size=%dx%d error=%s",
                    name.constData(), config.width, config.height, qPrintable(m->error)); break;
            }
            if (probing) {
                probing = false;
                QImage probe(config.width, config.height, QImage::Format_RGB32); probe.fill(Qt::black);
                // В асинхронном AMF выход может появиться без следующего входа. На пробе ждём только указанный предел.
                const auto submitProbe = [&](uint64_t pts, bool key, QList<LiveEncodedFrame>& output, qint64 timeoutUs) {
                    if (!encode(probe, pts, key, output)) return false;
                    if (asyncAmf && output.isEmpty()) {
                        QElapsedTimer wait; wait.start();
                        while (output.isEmpty() && wait.nsecsElapsed() / 1000 < timeoutUs) {
                            QThread::msleep(1);
                            if (!encode({}, 0, false, output)) return false;
                        }
                    }
                    return true;
                };
                const auto keyAt = [](unsigned i) { return i == 0 || i == 3 || i == 4; };
                if (asyncStrips) {
                    const auto ptsAt = [&](unsigned i) { return 1000000ull * i / config.fps + i; };
                    constexpr unsigned samples = 6;
                    unsigned submitted = 0, received = 0;
                    const auto verify = [&](const QList<LiveEncodedFrame>& output) {
                        for (const auto& frame : output) {
                            if (received >= submitted || frame.pts != ptsAt(received) || frame.key != keyAt(received)) {
                                m->error = QStringLiteral("Asynchronous AMF output does not match the requested PTS or IDR");
                                return false;
                            }
                            ++received;
                        }
                        return true;
                    };
                    // Драйвер может долго прогревать отдельные кадры. Продлеваем ожидание только после проверенного выхода.
                    constexpr qint64 maxIdleMs = 250;
                    QElapsedTimer timer; timer.start();
                    qint64 lastOutputMs = 0;
                    bool ok = true;
                    while (ok && received < samples && timer.elapsed() - lastOutputMs < maxIdleMs) {
                        QList<LiveEncodedFrame> output;
                        if (submitted < samples && pendingFrames() < AsyncStripeFrames) {
                            const auto i = submitted++;
                            probe.fill(i & 1 ? Qt::white : Qt::black);
                            ok = encode(probe, ptsAt(i), keyAt(i), output);
                        } else {
                            ok = encode({}, 0, false, output);
                            if (ok && output.isEmpty()) QThread::msleep(1);
                        }
                        ok = ok && verify(output);
                        if (ok && !output.isEmpty()) lastOutputMs = timer.elapsed();
                    }
                    const qint64 elapsed = timer.elapsed();
                    if (ok && received == samples) {
                        CODEC_LOG(DEBUG_LEVEL_DEBUG, DEBUG_CATEGORY_VIDEO,
                            "desktop async AMF probe passed name=%s size=%dx%d frames=%u elapsed_ms=%lld",
                            name.constData(), config.width, config.height, received, (long long)elapsed);
                        continue;
                    }
                    if (ok) m->error = QStringLiteral("AMF probe timed out after %1 ms without output (%2/%3 frames received)")
                        .arg(elapsed - lastOutputMs).arg(received).arg(samples);
                    CODEC_LOG(DEBUG_LEVEL_WARN, DEBUG_CATEGORY_VIDEO,
                        "desktop async AMF probe failed name=%s size=%dx%d submitted=%u received=%u elapsed_ms=%lld idle_ms=%lld: %s",
                        name.constData(), config.width, config.height, submitted, received, (long long)elapsed,
                        (long long)(elapsed - lastOutputMs), qPrintable(m->error));
                    break;
                }
                if (config.manualKeyframes) {
                    const char* mode = "Manual stripe KEY";
                    bool immediate = true;
                    for (unsigned i = 0; i < 6; ++i) {
                        const uint64_t pts = 1000000ull * i / config.fps + i;
                        const bool expectedKey = keyAt(i);
                        probe.fill(i & 1 ? Qt::white : Qt::black);
                        QList<LiveEncodedFrame> output;
                        if (submitProbe(pts, expectedKey, output, 100000) && output.size() == 1
                            && output.front().pts == pts && output.front().key == expectedKey) {
                            if (i != 3 || config.codec <= STREAM_MEDIA_H265 || independentStripeKey(config, output.front())) continue;
                            m->error = "Forced KEY cannot be decoded independently";
                        }
                        CODEC_LOG(DEBUG_LEVEL_WARN, DEBUG_CATEGORY_VIDEO,
                            "%s probe failed encoder=%s size=%dx%d input=%u pts=%llu units=%d output_pts=%llu key=%d expected_key=%d error=%s",
                            mode, name.constData(), config.width, config.height, i, (unsigned long long)pts, int(output.size()),
                            (unsigned long long)(output.isEmpty() ? 0 : output.front().pts), !output.isEmpty() && output.front().key,
                            expectedKey, qPrintable(m->error));
                        m->error = QStringLiteral("%1 did not immediately return one %2 with the input timestamp")
                            .arg(QString::fromLatin1(mode), expectedKey ? QStringLiteral("KEY") : QStringLiteral("delta picture"));
                        immediate = false; break;
                    }
                    if (!immediate) break;
                    continue;
                }
                constexpr int maxDelayFrames = 4;
                auto probeKey = [&](uint64_t pts, QList<LiveEncodedFrame>& verified) {
                    const uint64_t frameDuration = 1000000 / config.fps;
                    QList<LiveEncodedFrame> output;
                    int received = 0;
                    for (int attempt = 0; attempt <= maxDelayFrames; attempt++) {
                        if (!submitProbe(pts + frameDuration * attempt, attempt == 0, output, qint64(frameDuration))) return false;
                        received += static_cast<int>(output.size());
                        for (const auto& frame : output) {
                            if (frame.pts != pts) continue;
                            if (!frame.key) {
                                m->error = "Encoder did not honor the requested key frame";
                                CODEC_LOG(DEBUG_LEVEL_WARN, DEBUG_CATEGORY_VIDEO,
                                    "desktop encoder probe returned non-key name=%s pts=%llu attempt=%d received=%d",
                                    name.constData(), (unsigned long long)pts, attempt, received);
                                return false;
                            }
                            verified = {frame};
                            if (constrained && !verifiedProfile(config, verified)) {
                                m->error = "Encoder output violates the call bitstream contract";
                                CODEC_LOG(DEBUG_LEVEL_WARN, DEBUG_CATEGORY_VIDEO, "call GPU probe rejected KEY name=%s pts=%llu attempt=%d",
                                    name.constData(), (unsigned long long)pts, attempt);
                                return false;
                            }
                            if (constrained) DEBUG_TRACE(DEBUG_CATEGORY_VIDEO,
                                "call GPU probe name=%s pts=%llu pipeline_frames=%d time_base=%d/%d",
                                name.constData(), (unsigned long long)pts, attempt, c->time_base.num, c->time_base.den);
                            return true;
                        }
                        output.clear();
                    }
                    m->error = "Encoder did not produce a key frame within the startup probe limit";
                    CODEC_LOG(DEBUG_LEVEL_WARN, DEBUG_CATEGORY_VIDEO,
                        "desktop encoder probe key delayed beyond limit name=%s pts=%llu max_delay_frames=%d received=%d",
                        name.constData(), (unsigned long long)pts, maxDelayFrames, received);
                    return false;
                };
                QList<LiveEncodedFrame> output;
                if (!probeKey(0, output)) {
                    CODEC_LOG(DEBUG_LEVEL_WARN, DEBUG_CATEGORY_VIDEO, "desktop encoder initial KEY probe failed name=%s error=%s",
                        name.constData(), qPrintable(m->error));
                    break;
                }
                if (!m->forcedKeys) {
                    CODEC_LOG(DEBUG_LEVEL_INFO, DEBUG_CATEGORY_VIDEO,
                        "desktop AMF uses periodic IDR name=%s gop_frames=%d forced_key_requests=disabled",
                        name.constData(), c->gop_size);
                } else {
                    output.clear();
                    const uint64_t forcedKeyPts = (1000000 / config.fps) * (maxDelayFrames + 2);
                    if (!probeKey(forcedKeyPts, output)) {
                        CODEC_LOG(DEBUG_LEVEL_WARN, DEBUG_CATEGORY_VIDEO, "desktop encoder forced KEY probe failed name=%s error=%s",
                            name.constData(), qPrintable(m->error));
                        break;
                    }
                }
                continue;
            }
            if (name.endsWith("_amf")) {
                QByteArray settings;
                for (const char* option : {"usage", "rc", "quality", "enforce_hrd", "filler_data", "skip_frame",
                                           "min_qp_i", "max_qp_i", "min_qp_p", "max_qp_p"}) {
                    int64_t value = 0;
                    int result = av_opt_get_int(c->priv_data, option, 0, &value);
                    if (!settings.isEmpty()) settings += ' ';
                    settings += QByteArray(option) + '=' + (result >= 0 ? QByteArray::number(value) : QByteArray("unavailable"));
                }
                CODEC_LOG(DEBUG_LEVEL_INFO, DEBUG_CATEGORY_VIDEO,
                    "AMF effective settings encoder=%s %s target_bps=%lld max_bps=%lld vbv_bits=%d qmin=%d qmax=%d "
                    "time_base=%d/%d framerate=%d/%d; driver trace requires video=trace",
                    name.constData(), settings.constData(), (long long)c->bit_rate, (long long)c->rc_max_rate, c->rc_buffer_size,
                    c->qmin, c->qmax, c->time_base.num, c->time_base.den, c->framerate.num, c->framerate.den);
            }
            CODEC_LOG(DEBUG_LEVEL_INFO, DEBUG_CATEGORY_VIDEO,
                "desktop encoder ready name=%s codec=%d size=%dx%d fps=%d bitrate=%d level=%d refs=%d vbv=%d profile_verified=%d "
                "forced_keys=%d gop_frames=%d manual_keys=%d max_qp=%d dynamic_qp=%d threads=%d thread_type=%d",
                name.constData(), config.codec, config.width, config.height, config.fps, config.bitrate,
                config.level, config.references, c->rc_buffer_size, constrained, m->forcedKeys, c->gop_size, config.manualKeyframes, config.maxQp, canSetMaxQp(),
                c->thread_count, c->active_thread_type);
            return true;
        }
        QString reason = m->error;
        const QString details = QString::fromUtf8(diagnostics.text()).trimmed();
        if (!details.isEmpty() && details != reason) reason += '\n' + details;
        failures.append(QString::fromLatin1(name) + ": " + reason);
        CODEC_LOG(DEBUG_LEVEL_WARN, DEBUG_CATEGORY_VIDEO, "desktop encoder attempt failed name=%s reason=%s",
            name.constData(), qPrintable(reason));
    }
    if (!failures.isEmpty()) m->error = failures.join("\n\n");
    if (m->error.isEmpty()) m->error = "No working encoder for " + codecName(config.codec);
#else
    m->error = "FFmpeg is unavailable";
#endif
    CODEC_LOG(DEBUG_LEVEL_ERROR, DEBUG_CATEGORY_VIDEO, "desktop encoder open failed codec=%d backend=%d: %s",
        config.codec, int(backend), qPrintable(m->error)); return false;
}

bool LiveVideoEncoder::encode(const QImage& image, uint64_t pts, bool key, QList<LiveEncodedFrame>& output, bool finish) {
    return encodeInput(image, nullptr, nullptr, pts, key, output, finish);
}

bool LiveVideoEncoder::encodeSurface(const AVFrame& frame, uint64_t pts, bool key, QList<LiveEncodedFrame>& output) {
    return encodeInput({}, nullptr, &frame, pts, key, output, false);
}

bool LiveVideoEncoder::encodeNv12(const LiveNv12Frame& frame, uint64_t pts, bool key, QList<LiveEncodedFrame>& output) {
    return encodeInput({}, &frame, nullptr, pts, key, output, false);
}

QImage LiveVideoEncoder::previewNv12(const LiveNv12Frame& frame) {
#ifdef HAVE_FFMPEG
    const auto w = frame.size.width(), h = frame.size.height();
    if (w < 16 || h < 16 || w > 4096 || h > 4096 || w % 2 || h % 2 || frame.pixels.size() < w * h * 3 / 2) return {};
    QImage image(frame.size.scaled(320, 180, Qt::KeepAspectRatio), QImage::Format_RGB32);
    if (image.isNull()) { DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "OBS preview image allocation failed"); return {}; }
    auto* scale = sws_getContext(w, h, AV_PIX_FMT_NV12, image.width(), image.height(), AV_PIX_FMT_RGB32,
        SWS_FAST_BILINEAR, nullptr, nullptr, nullptr);
    if (!scale) { DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "OBS preview scaler allocation failed"); return {}; }
    const auto* coefficients = sws_getCoefficients(SWS_CS_ITU709);
    sws_setColorspaceDetails(scale, coefficients, 0, coefficients, 1, 0, 1 << 16, 1 << 16);
    const auto* src = reinterpret_cast<const uint8_t*>(frame.pixels.constData());
    const uint8_t* srcPlanes[]{src, src + w * h, nullptr, nullptr}; const int srcStride[]{w, w, 0, 0};
    uint8_t* dstPlanes[]{image.bits(), nullptr, nullptr, nullptr}; const int dstStride[]{int(image.bytesPerLine()), 0, 0, 0};
    const int result = sws_scale(scale, srcPlanes, srcStride, 0, h, dstPlanes, dstStride);
    sws_freeContext(scale);
    if (result > 0) return image;
    DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "OBS preview scaling failed result=%d", result);
#else
    Q_UNUSED(frame);
#endif
    return {};
}

#ifdef HAVE_FFMPEG
static int prepareNv12(SwsContext*& scale, const LiveNv12Frame& input, AVFrame* output, QByteArray* uvScratch, unsigned& fastFrames) {
    const auto w = input.size.width(), h = input.size.height();
    if (w < 16 || h < 16 || w > 4096 || h > 4096 || w % 2 || h % 2 || input.pixels.size() < w * h * 3 / 2) return AVERROR(EINVAL);
    int result = av_frame_make_writable(output);
    if (result < 0) return result;
    const auto format = AVPixelFormat(output->format);
    const auto* desc = av_pix_fmt_desc_get(format);
    if (!desc || desc->log2_chroma_w != 1 || desc->log2_chroma_h != 1) return AVERROR(EINVAL);
    auto fitted = input.size.scaled(output->width, output->height, Qt::KeepAspectRatio);
    const int width = std::max(2, fitted.width() & ~1), height = std::max(2, fitted.height() & ~1);
    const int x = (output->width - width) / 2 & ~1, y = (output->height - height) / 2 & ~1;
    if (width != output->width || height != output->height) {
        const ptrdiff_t lines[]{output->linesize[0], output->linesize[1], output->linesize[2], output->linesize[3]};
        result = av_image_fill_black(output->data, lines, format, AVCOL_RANGE_MPEG, output->width, output->height);
        if (result < 0) return result;
    }
    if (uvScratch && (w != width || h != height)) {
        result = scaleLiveNv12(input, *output, QRect(x, y, width, height), *uvScratch);
        if (result > 0) { ++fastFrames; return result; }
        if (result < 0) DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "libyuv NV12 scale failed src=%dx%d dst=%dx%d pixel=%d result=%d; using swscale",
            w, h, width, height, format, result);
    }
    scale = sws_getCachedContext(scale, w, h, AV_PIX_FMT_NV12, width, height, format, SWS_FAST_BILINEAR, nullptr, nullptr, nullptr);
    if (!scale) return AVERROR(ENOMEM);
    const auto* coefficients = sws_getCoefficients(SWS_CS_ITU709);
    sws_setColorspaceDetails(scale, coefficients, 0, coefficients, 0, 0, 1 << 16, 1 << 16);
    const auto* src = reinterpret_cast<const uint8_t*>(input.pixels.constData());
    const uint8_t* srcPlanes[]{src, src + w * h, nullptr, nullptr}; const int srcStride[]{w, w, 0, 0};
    uint8_t* dstPlanes[]{output->data[0] + y * output->linesize[0] + x * desc->comp[0].step,
        output->data[1] + y / 2 * output->linesize[1] + x / 2 * desc->comp[1].step,
        output->data[2] ? output->data[2] + y / 2 * output->linesize[2] + x / 2 * desc->comp[2].step : nullptr, nullptr};
    return sws_scale(scale, srcPlanes, srcStride, 0, h, dstPlanes, output->linesize);
}

static int scaleRgb(SwsContext*& scale, const QImage& image, AVFrame& dst) {
    scale = sws_getCachedContext(scale, image.width(), image.height(), AV_PIX_FMT_RGB32,
        dst.width, dst.height, AVPixelFormat(dst.format), SWS_FAST_BILINEAR, nullptr, nullptr, nullptr);
    if (!scale) return AVERROR(ENOMEM);
    const int* coefficients = sws_getCoefficients(SWS_CS_ITU709);
    const int result = sws_setColorspaceDetails(scale, coefficients, 1, coefficients, 0, 0, 1 << 16, 1 << 16);
    if (result < 0) return result;
    const uint8_t* src[4]{image.constBits()};
    const int stride[4]{int(image.bytesPerLine())};
    return sws_scale(scale, src, stride, 0, image.height(), dst.data, dst.linesize);
}
#endif

bool LiveVideoEncoder::encodeInput(const QImage& image, const LiveNv12Frame* nv12, const AVFrame* surface, uint64_t pts, bool key,
                                   QList<LiveEncodedFrame>& output, bool finish) {
#ifdef HAVE_FFMPEG
    const bool input = surface || nv12 || !image.isNull();
    if (!m->codec || !m->frame || pts > INT64_MAX || (finish && input)) {
        m->error = "Invalid video frame"; CODEC_LOG(DEBUG_LEVEL_ERROR, DEBUG_CATEGORY_VIDEO, "desktop encode invalid frame/state"); return false;
    }
    QElapsedTimer timer; timer.start();
    if (!m->reportTimer.isValid()) m->reportTimer.start();
    const auto outputBase = output.size();
    int result = 0;
    qint64 preparedUs = 0, submittedUs = 0, rgbFitUs = 0, rgbWritableUs = 0, rgbConvertUs = 0;
    if (input) {
        if (!surface && !m->frame->buf[0]) {
            result = av_frame_get_buffer(m->frame, 32);
            if (result < 0) { m->error = ffError(result); CODEC_LOG(DEBUG_LEVEL_ERROR, DEBUG_CATEGORY_VIDEO, "CPU staging buffer: %s", qPrintable(m->error)); return false; }
        }
        if (surface) {
            if (!surface->hw_frames_ctx || !m->codec->hw_frames_ctx || surface->hw_frames_ctx->data != m->codec->hw_frames_ctx->data
                || surface->format != m->codec->pix_fmt || surface->width != m->codec->width || surface->height != m->codec->height) {
                m->error = "GPU surface pool or geometry changed";
                CODEC_LOG(DEBUG_LEVEL_ERROR, DEBUG_CATEGORY_VIDEO, "encoder %s rejected surface format=%d size=%dx%d",
                    qPrintable(m->name), surface->format, surface->width, surface->height);
                return false;
            }
        } else if (nv12) result = prepareNv12(m->scale, *nv12, m->frame, m->config.fastPixelPreparation ? &m->nv12ScaleUv : nullptr, m->nv12Scaled);
        else {
            const QSize size(m->config.width, m->config.height);
            if (image.size() != size) ++m->rgbResized;
            const QImage canvas = fitLiveRgb32(image, size, m->config.fastPixelPreparation);
            rgbFitUs = timer.nsecsElapsed() / 1000;
            result = canvas.isNull() ? AVERROR(ENOMEM) : av_frame_make_writable(m->frame);
            const auto writableAt = timer.nsecsElapsed() / 1000;
            rgbWritableUs = writableAt - rgbFitUs;
            if (result >= 0) {
                if (m->config.fastPixelPreparation && !m->rgbFastFailed) {
                    result = liveRgbTo420(canvas, *m->frame);
                    if (result < 0) {
                        DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "libyuv RGB conversion failed size=%dx%d pixel=%d result=%d; using swscale",
                            size.width(), size.height(), m->frame->format, result);
                        m->rgbFastFailed = true;
                    }
                }
                if (result > 0) ++m->rgbLibyuv;
                else {
                    result = scaleRgb(m->scale, canvas, *m->frame);
                    if (result >= 0) ++m->rgbSwscale;
                }
                rgbConvertUs = timer.nsecsElapsed() / 1000 - writableAt;
            }
        }
        if (!surface && result >= 0 && m->reportTimer.elapsed() >= 1000 && debug_should_output(DEBUG_LEVEL_TRACE, DEBUG_CATEGORY_VIDEO)
            && (m->frame->format == AV_PIX_FMT_NV12 || m->frame->format == AV_PIX_FMT_YUV420P)) {
            uint64_t edges = 0, samples = 0;
            int minimum = 255, maximum = 0;
            for (int y = 0; y + 1 < m->frame->height; y += 16) {
                const uint8_t* row = m->frame->data[0] + y * m->frame->linesize[0];
                for (int x = 0; x + 1 < m->frame->width; x += 16) {
                    int value = row[x]; minimum = std::min(minimum, value); maximum = std::max(maximum, value);
                    edges += std::abs(value - row[x + 1]) + std::abs(value - row[x + m->frame->linesize[0]]); samples += 2;
                }
            }
            DEBUG_TRACE(DEBUG_CATEGORY_VIDEO,
                "video encoder input name=%s pts=%llu source=%dx%d encoded=%dx%d pixel=%d luma_min=%d luma_max=%d edge_x1000=%llu",
                qPrintable(m->name), (unsigned long long)pts, nv12 ? nv12->size.width() : image.width(),
                nv12 ? nv12->size.height() : image.height(), m->frame->width, m->frame->height,
                m->frame->format, minimum, maximum, (unsigned long long)(samples ? edges * 1000 / samples : 0));
        }
        if (m->mapPts && m->timestamps.size() >= 8) {
            m->error = "GPU encoder exceeded the bounded input pipeline";
            CODEC_LOG(DEBUG_LEVEL_ERROR, DEBUG_CATEGORY_VIDEO, "live encoder stalled name=%s pending=%zu pts=%llu",
                qPrintable(m->name), m->timestamps.size(), (unsigned long long)pts); return false;
        }
        bool forceKey = key && (m->forcedKeys || m->submittedFrames == 0);
        // Для rate control пропуск raw не добавляет длительность следующему кадру. Capture PTS хранится отдельно.
        m->frame->pts = m->mapPts ? av_rescale_q(m->submittedFrames, AVRational{1, m->config.fps}, m->codec->time_base)
                                  : av_rescale_q(static_cast<int64_t>(pts), AVRational{1, 1000000}, m->codec->time_base);
        m->frame->pict_type = forceKey ? AV_PICTURE_TYPE_I : AV_PICTURE_TYPE_NONE;
        if (forceKey) m->frame->flags |= AV_FRAME_FLAG_KEY; else m->frame->flags &= ~AV_FRAME_FLAG_KEY;
        AVFrame* hardware = nullptr;
        if (surface) {
            hardware = av_frame_clone(surface); // Ссылка на те же пиксели, собственные PTS/KEY для энкодера.
            if (hardware) {
                hardware->pts = m->frame->pts; hardware->pict_type = m->frame->pict_type;
                hardware->flags = (hardware->flags & ~AV_FRAME_FLAG_KEY) | (m->frame->flags & AV_FRAME_FLAG_KEY);
                hardware->color_range = m->codec->color_range; hardware->colorspace = m->codec->colorspace;
                hardware->color_primaries = m->codec->color_primaries; hardware->color_trc = m->codec->color_trc;
            } else result = AVERROR(ENOMEM);
        } else if (result >= 0 && m->codec->hw_frames_ctx) {
            hardware = av_frame_alloc();
            result = hardware ? av_hwframe_get_buffer(m->codec->hw_frames_ctx, hardware, 0) : AVERROR(ENOMEM);
            if (result >= 0) result = av_hwframe_transfer_data(hardware, m->frame, 0);
            if (result >= 0) result = av_frame_copy_props(hardware, m->frame);
        }
        preparedUs = timer.nsecsElapsed() / 1000;
        if (result >= 0) result = avcodec_send_frame(m->codec, hardware ? hardware : m->frame);
        submittedUs = timer.nsecsElapsed() / 1000;
        if (result >= 0) {
            m->submittedFrames++;
            if (m->mapPts) m->timestamps.emplace_back(m->frame->pts, pts);
        }
        av_frame_free(&hardware);
    } else if (finish) result = avcodec_send_frame(m->codec, nullptr);
    AVPacket* packet = av_packet_alloc();
    if (!packet) result = AVERROR(ENOMEM);
    qint64 receiveUs = 0;
    while (result >= 0) {
        const auto receiveAt = timer.nsecsElapsed();
        result = avcodec_receive_packet(m->codec, packet);
        receiveUs += (timer.nsecsElapsed() - receiveAt) / 1000;
        if (result < 0) break;
        if (m->filter) {
            result = av_bsf_send_packet(m->filter, packet);
            if (result >= 0) result = av_bsf_receive_packet(m->filter, packet);
            if (result < 0) break;
        }
        if (m->config.codec == STREAM_MEDIA_H265 && !m->config.manualKeyframes && (packet->flags & AV_PKT_FLAG_KEY)
            && debug_should_output(DEBUG_LEVEL_TRACE, DEBUG_CATEGORY_VIDEO)) {
            int diagnostic = 0;
            if (!m->headersAttempted) {
                m->headersAttempted = true;
                const auto* trace = av_bsf_get_by_name("trace_headers");
                diagnostic = trace ? av_bsf_alloc(trace, &m->headers) : AVERROR(ENOSYS);
                if (diagnostic >= 0) diagnostic = m->filter ? avcodec_parameters_copy(m->headers->par_in, m->filter->par_out)
                    : avcodec_parameters_from_context(m->headers->par_in, m->codec);
                if (diagnostic >= 0) {
                    m->headers->time_base_in = m->codec->time_base;
                    diagnostic = av_bsf_init(m->headers);
                }
                if (diagnostic >= 0) CODEC_LOG(DEBUG_LEVEL_INFO, DEBUG_CATEGORY_VIDEO,
                    "HEVC KEY header diagnostics enabled name=%s; slice_QP=26+init_qp_minus26+slice_qp_delta",
                    qPrintable(m->name));
            }
            if (m->headers && diagnostic >= 0) {
                AVPacket* copy = av_packet_clone(packet);
                diagnostic = copy ? av_bsf_send_packet(m->headers, copy) : AVERROR(ENOMEM);
                if (diagnostic >= 0) diagnostic = av_bsf_receive_packet(m->headers, copy);
                av_packet_free(&copy);
            }
            if (diagnostic < 0) {
                CODEC_LOG(DEBUG_LEVEL_WARN, DEBUG_CATEGORY_VIDEO, "HEVC header diagnostics disabled name=%s pts=%lld error=%s",
                    qPrintable(m->name), (long long)packet->pts, qPrintable(ffError(diagnostic)));
                av_bsf_free(&m->headers);
            }
        }
        LiveEncodedFrame encoded; encoded.key = (packet->flags & AV_PKT_FLAG_KEY) != 0;
        encoded.pts = packet->pts >= 0 ? static_cast<uint64_t>(packet->pts) : pts;
        if (m->mapPts) {
            if (m->timestamps.empty() || packet->pts != m->timestamps.front().first) {
                CODEC_LOG(DEBUG_LEVEL_ERROR, DEBUG_CATEGORY_VIDEO, "live encoder output PTS mismatch name=%s packet=%lld expected=%lld pending=%zu",
                    qPrintable(m->name), (long long)packet->pts,
                    (long long)(m->timestamps.empty() ? -1 : m->timestamps.front().first), m->timestamps.size());
                result = AVERROR_INVALIDDATA; break;
            }
            encoded.pts = m->timestamps.front().second; m->timestamps.pop_front();
        }
        if (key && (encoded.key || m->forcedKeys)) DEBUG_TRACE(DEBUG_CATEGORY_VIDEO,
            "desktop requested KEY name=%s input_PTS=%llu output_PTS=%llu key=%d flags=%x bytes=%d",
            qPrintable(m->name), (unsigned long long)pts, (unsigned long long)encoded.pts, encoded.key, packet->flags, packet->size);
        if (encoded.key) {
            const uint8_t* config = m->filter ? m->filter->par_out->extradata : m->codec->extradata;
            int length = m->filter ? m->filter->par_out->extradata_size : m->codec->extradata_size;
            // AV1/libaom может сообщить конфигурацию только вместе с первым packet.
            size_t sideLength = 0;
            const auto* side = av_packet_get_side_data(packet, AV_PKT_DATA_NEW_EXTRADATA, &sideLength);
            if (!length && side && sideLength <= STREAM_MEDIA_MAX_CONFIG)
                m->packetConfiguration = QByteArray(reinterpret_cast<const char*>(side), static_cast<int>(sideLength));
            if (!length && !m->packetConfiguration.isEmpty()) {
                config = reinterpret_cast<const uint8_t*>(m->packetConfiguration.constData()); length = m->packetConfiguration.size();
            }
            DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "desktop KEY configuration codec=%d context_bytes=%d packet_bytes=%zu selected_bytes=%d",
                m->config.codec, m->codec->extradata_size, sideLength, length);
            if (length < 0 || length > static_cast<int>(STREAM_MEDIA_MAX_CONFIG)) { result = AVERROR(EINVAL); break; }
            encoded.data.resize(4 + length); stream_write_be(reinterpret_cast<uint8_t*>(encoded.data.data()), length, 4);
            if (length) memcpy(encoded.data.data() + 4, config, static_cast<size_t>(length));
        }
        encoded.data.append(reinterpret_cast<const char*>(packet->data), packet->size);
        if (encoded.data.size() > STREAM_MEDIA_MAX_FRAME) { result = AVERROR(EOVERFLOW); break; }
        if (m->config.manualKeyframes && !validStripePicture(encoded, m->config.codec)) {
            m->error = "Strip encoder returned a coded picture that does not match the KEY flag or mode";
            CODEC_LOG(DEBUG_LEVEL_ERROR, DEBUG_CATEGORY_VIDEO, "stripe encoder invalid output name=%s size=%dx%d pts=%llu key=%d: %s",
                qPrintable(m->name), m->config.width, m->config.height, (unsigned long long)encoded.pts, encoded.key, qPrintable(m->error));
            av_packet_free(&packet); return false;
        }
        output.push_back(std::move(encoded)); av_packet_unref(packet);
    }
    av_packet_free(&packet);
    if (result == AVERROR(EAGAIN) || result == AVERROR_EOF) {
        // Сводка по этапам отличает конвертацию, синхронный encoder и получение/упаковку пакета.
        const qint64 totalUs = timer.nsecsElapsed() / 1000;
        if (input) ++m->inputs;
        m->outputs += output.size() - outputBase;
        bool producedKey = false;
        for (auto i = outputBase; i < output.size(); ++i) if (output[i].key) { ++m->keys; producedKey = true; }
        m->prepareMax = std::max(m->prepareMax, preparedUs);
        m->rgbFitMax = std::max(m->rgbFitMax, rgbFitUs);
        m->rgbWritableMax = std::max(m->rgbWritableMax, rgbWritableUs);
        m->rgbConvertMax = std::max(m->rgbConvertMax, rgbConvertUs);
        m->submitMax = std::max(m->submitMax, submittedUs - preparedUs);
        m->drainMax = std::max(m->drainMax, totalUs - submittedUs);
        m->receiveMax = std::max(m->receiveMax, receiveUs);
        auto& frameMax = producedKey ? m->keyMax : m->deltaMax;
        frameMax = std::max(frameMax, totalUs);
        if (totalUs > 100000 && !m->slowReported) {
            CODEC_LOG(DEBUG_LEVEL_WARN, DEBUG_CATEGORY_VIDEO,
                "video encoder slow frame name=%s size=%dx%d pts=%llu key=%d requested_key=%d "
                "total_us=%lld prepare_us=%lld submit_us=%lld drain_us=%lld receive_packet_us=%lld input=%d bitrate=%d",
                qPrintable(m->name), m->config.width, m->config.height, (unsigned long long)pts, producedKey, key,
                (long long)totalUs, (long long)preparedUs, (long long)(submittedUs - preparedUs), (long long)(totalUs - submittedUs),
                (long long)receiveUs, input, m->config.bitrate);
            m->slowReported = true;
        }
        if (m->reportTimer.elapsed() >= 1000) {
            DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO,
                "video encoder flow name=%s size=%dx%d bitrate=%d interval_us=%lld inputs=%u outputs=%u keys=%u "
                "prepare_max_us=%lld submit_max_us=%lld drain_max_us=%lld key_max_us=%lld delta_max_us=%lld pending=%zu pts=%llu "
                "nv12_scaled=%u rgb_libyuv=%u rgb_swscale=%u rgb_resized=%u "
                "rgb_fit_max_us=%lld rgb_writable_max_us=%lld rgb_convert_max_us=%lld receive_packet_max_us=%lld",
                qPrintable(m->name), m->config.width, m->config.height, m->config.bitrate,
                (long long)(m->reportTimer.nsecsElapsed() / 1000), m->inputs, m->outputs, m->keys,
                (long long)m->prepareMax, (long long)m->submitMax, (long long)m->drainMax,
                (long long)m->keyMax, (long long)m->deltaMax, m->timestamps.size(), (unsigned long long)pts,
                m->nv12Scaled, m->rgbLibyuv, m->rgbSwscale, m->rgbResized,
                (long long)m->rgbFitMax, (long long)m->rgbWritableMax, (long long)m->rgbConvertMax, (long long)m->receiveMax);
            m->reportTimer.restart(); m->inputs = m->outputs = m->keys = 0;
            m->nv12Scaled = m->rgbLibyuv = m->rgbSwscale = m->rgbResized = 0;
            m->slowReported = false;
            m->prepareMax = m->submitMax = m->drainMax = m->receiveMax = m->keyMax = m->deltaMax = 0;
            m->rgbFitMax = m->rgbWritableMax = m->rgbConvertMax = 0;
        }
        if (key && output.isEmpty()) DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "desktop requested KEY buffered name=%s PTS=%llu",
            qPrintable(m->name), (unsigned long long)pts);
        if (finish && !m->timestamps.empty()) {
            m->error = "Encoder did not drain all accepted inputs";
            CODEC_LOG(DEBUG_LEVEL_ERROR, DEBUG_CATEGORY_VIDEO, "call encoder drain incomplete name=%s pending=%zu",
                qPrintable(m->name), m->timestamps.size()); return false;
        }
        return true;
    }
    if (result < 0) { m->error = ffError(result); CODEC_LOG(DEBUG_LEVEL_ERROR, DEBUG_CATEGORY_VIDEO, "desktop encode failed name=%s PTS=%llu: %s",
        qPrintable(m->name), (unsigned long long)pts, qPrintable(m->error)); return false; }
    return true;
#else
    Q_UNUSED(image); Q_UNUSED(nv12); Q_UNUSED(pts); Q_UNUSED(key); Q_UNUSED(output); Q_UNUSED(finish); return false;
#endif
}

bool LiveVideoEncoder::hasEncoder(const char* name) {
#ifdef HAVE_FFMPEG
    return avcodec_find_encoder_by_name(name) != nullptr;
#else
    Q_UNUSED(name); return false;
#endif
}

QList<int> LiveVideoEncoder::available(Backend backend) {
    QList<int> result;
    for (int codec = 1; codec <= 5; codec++)
        if (!registeredEncoders(codec, backend).isEmpty()) result.push_back(codec);
    return result;
}

QStringList LiveVideoEncoder::registeredEncoders(int codec, Backend backend) {
    QStringList result;
#ifdef HAVE_FFMPEG
    for (const auto& name : encoders(codec))
        if (matchesBackend(name, backend) && avcodec_find_encoder_by_name(name.constData())) result.push_back(QString::fromLatin1(name));
#else
    Q_UNUSED(codec); Q_UNUSED(backend);
#endif
    return result;
}

bool LiveVideoEncoder::setBitrate(int bitrate) {
    if (bitrate < 64000 || bitrate > 16000000) { CODEC_LOG(DEBUG_LEVEL_ERROR, DEBUG_CATEGORY_VIDEO,
        "desktop live bitrate invalid value=%d", bitrate); return false; }
#ifdef HAVE_FFMPEG
    // libx264 перечитывает эти три значения через reconfig_encoder при подаче следующего кадра.
    if (m->codec && m->name == "libx264" && m->config.profile == LiveVideoProfile::Automatic) {
        m->codec->bit_rate = m->codec->rc_max_rate = bitrate;
        m->codec->rc_buffer_size = m->config.vbvBits ? m->config.vbvBits : bitrate / 4; m->config.bitrate = bitrate;
        CODEC_LOG(DEBUG_LEVEL_INFO, DEBUG_CATEGORY_VIDEO, "desktop encoder bitrate updated in place name=libx264 bitrate=%d", bitrate); return true;
    }
#endif
    DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "desktop bitrate needs encoder replacement name=%s", qPrintable(m->name)); return false;
}

bool LiveVideoEncoder::canSetMaxQp() const {
#ifdef HAVE_FFMPEG
    if (!m->codec || m->config.profile != LiveVideoProfile::Automatic || m->config.codec > STREAM_MEDIA_H265) return false;
    return m->name.endsWith("_qsv") || (m->name.endsWith("_amf")
        && av_opt_find(m->codec->priv_data, "utun_qp_max", nullptr, 0, 0));
#else
    return false;
#endif
}

bool LiveVideoEncoder::setMaxQp(int qp) {
    if (qp < 0 || qp > 51 || !canSetMaxQp()) {
        m->error = "Live QP adjustment is unavailable";
        CODEC_LOG(DEBUG_LEVEL_ERROR, DEBUG_CATEGORY_VIDEO,
            "desktop live QP ceiling unavailable name=%s qp=%d", qPrintable(m->name), qp); return false;
    }
#ifdef HAVE_FFMPEG
    int result = m->name.endsWith("_amf") ? av_opt_set_int(m->codec->priv_data, "utun_qp_max", qp, 0) : 0;
    if (result < 0) {
        m->error = ffError(result);
        CODEC_LOG(DEBUG_LEVEL_ERROR, DEBUG_CATEGORY_VIDEO, "desktop live QP ceiling failed name=%s qp=%d error=%s",
            qPrintable(m->name), qp, qPrintable(m->error)); return false;
    }
    m->codec->qmin = 0; m->codec->qmax = qp;
    DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "desktop live QP ceiling requested name=%s qp=%d", qPrintable(m->name), qp);
    return true;
#else
    return false;
#endif
}
