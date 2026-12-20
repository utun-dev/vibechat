/* Аппаратная проверка: целый JPEG и потоковые полосы -> GPU NV12 -> энкодер.
 * Параметр — DRM render node или индекс DXGI. В память CPU читаем пиксели только для сравнения. */
#include "../src/usb_camera.h"
#include "../src/usb_gpu_video.h"
#ifdef Q_OS_WIN
#include "../src/usb_publish_worker.h"
#include "../../../src/call/call_video_playout.h"
#include <d3d11.h>
#include <wrl/client.h>
#else
#include <va/va.h>
#endif
#include "../src/live_video_encoder.h"
#include "../src/live_video_pixels.h"
#include "../src/stream_video_stripes.h"
#include "../../../src/stream/stream_media.h"
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QThread>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <future>
#include <jpeglib.h>
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
#ifndef Q_OS_WIN
#include <libavutil/hwcontext_vaapi.h>
#endif
#include <libavutil/frame.h>
}
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s\n", __LINE__, #x); std::exit(1); } } while (0)
#ifdef Q_OS_WIN
// Скрываем настоящий выход первой полосы, пока декодер не начнёт выделять поверхность второй.
// Однопоточный worker здесь упрётся в таймаут. Пробы энкодеров выполняются до включения барьера.
enum class Gate { Off, Armed, AwaitDecode, Decoding };
static std::atomic<Gate> gate{Gate::Off};
extern "C" int __real_avcodec_receive_packet(AVCodecContext*, AVPacket*);
extern "C" int __wrap_avcodec_receive_packet(AVCodecContext* codec, AVPacket* output) {
    if (gate == Gate::Armed) gate = Gate::AwaitDecode;
    if (gate == Gate::AwaitDecode) return AVERROR(EAGAIN);
    return __real_avcodec_receive_packet(codec, output);
}
extern "C" int __real_av_hwframe_get_buffer(AVBufferRef*, AVFrame*, int);
extern "C" int __wrap_av_hwframe_get_buffer(AVBufferRef* pool, AVFrame* frame, int flags) {
    if (gate == Gate::AwaitDecode) {
        gate = Gate::Decoding;
        QElapsedTimer wait; wait.start();
        while (gate == Gate::Decoding && wait.elapsed() < 2000) QThread::msleep(1);
        CHECK(gate == Gate::Off);
    }
    return __real_av_hwframe_get_buffer(pool, frame, flags);
}
#endif
namespace {
constexpr int W = 1920, H = 1080;
struct Band { int top, height; std::vector<uint8_t> jpeg; };
// Постоянные участки RGB и соответствующие Y,Cb,Cr в BT.709 limited.
struct Patch { std::array<uint8_t, 3> rgb, nv12; };
constexpr std::array<Patch, 5> patches{{
    {{0, 0, 0}, {16, 128, 128}}, {{255, 255, 255}, {235, 128, 128}},
    {{255, 0, 0}, {63, 102, 240}}, {{0, 255, 0}, {173, 42, 26}}, {{0, 0, 255}, {32, 240, 118}}
}};
std::vector<uint8_t> makeJpeg() {
    jpeg_compress_struct c{}; jpeg_error_mgr errors;
    c.err = jpeg_std_error(&errors); jpeg_create_compress(&c);
    unsigned char* data = nullptr; unsigned long size = 0;
    jpeg_mem_dest(&c, &data, &size); c.image_width = W; c.image_height = H;
    c.input_components = 3; c.in_color_space = JCS_RGB;
    jpeg_set_defaults(&c); c.comp_info[0].v_samp_factor = 1; c.restart_in_rows = 1;
    jpeg_start_compress(&c, TRUE);
    std::array<uint8_t, W * 3> row{};
    while (c.next_scanline < H) {
        for (int x = 0; x < W; ++x) {
            row[x * 3] = uint8_t(x / 8 + c.next_scanline);
            row[x * 3 + 1] = uint8_t(x / 2 - c.next_scanline / 6);
            row[x * 3 + 2] = uint8_t(c.next_scanline / 2 + x / 2);
            if (c.next_scanline < 48 && size_t(x / 64) < patches.size())
                std::copy_n(patches[x / 64].rgb.begin(), 3, &row[x * 3]);
        }
        JSAMPROW ptr = row.data(); CHECK(jpeg_write_scanlines(&c, &ptr, 1) == 1);
    }
    jpeg_finish_compress(&c);
    std::vector<uint8_t> bytes(data, data + size);
    free(data); jpeg_destroy_compress(&c); return bytes;
}
// Измеряем задержку JPEG до готового NV12. Барьер только в тесте, без копирования изображения на CPU.
void measureJpeg(UsbGpuVideo& gpu, const std::vector<uint8_t>& jpeg, const std::vector<Band>& bands, AVFrame& target) {
#ifdef Q_OS_WIN
    using Microsoft::WRL::ComPtr;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<ID3D11Query> done;
    CHECK(target.format == AV_PIX_FMT_D3D11);
    reinterpret_cast<ID3D11Texture2D*>(target.data[0])->GetDevice(&device);
    device->GetImmediateContext(&context);
    D3D11_QUERY_DESC query{D3D11_QUERY_EVENT, 0};
    CHECK(SUCCEEDED(device->CreateQuery(&query, &done)));
    auto sync = [&] {
        context->End(done.Get());
        context->Flush();
        HRESULT rc;
        QElapsedTimer wait; wait.start();
        do {
            rc = context->GetData(done.Get(), nullptr, 0, D3D11_ASYNC_GETDATA_DONOTFLUSH);
        } while (rc == S_FALSE && wait.elapsed() < 2000);
        CHECK(rc == S_OK);
    };
#else
    CHECK(target.format == AV_PIX_FMT_VAAPI);
    const auto* pool = reinterpret_cast<AVHWFramesContext*>(target.hw_frames_ctx->data);
    const auto display = static_cast<AVVAAPIDeviceContext*>(pool->device_ctx->hwctx)->display;
    auto sync = [&] { CHECK(vaSyncSurface(display, VASurfaceID(uintptr_t(target.data[3]))) == VA_STATUS_SUCCESS); };
#endif
    constexpr int samples = 500;
    for (unsigned parts : {1u, 4u}) {
        if (parts == 1 && jpeg.empty()) continue;
        size_t bytes = 0;
        if (parts == 1) bytes = jpeg.size();
        else for (const auto& band : bands) bytes += band.jpeg.size();
        std::array<qint64, samples> submitted{}, ready{};
        for (int i = -40; i < samples; ++i) {
            QElapsedTimer clock; clock.start();
            if (parts == 1) CHECK(gpu.write(jpeg, W, H, target, 0));
            else for (const auto& band : bands) CHECK(gpu.write(band.jpeg, W, band.height, target, band.top));
            const auto sent = clock.nsecsElapsed();
            sync();
            if (i < 0) continue;
            ready[i] = clock.nsecsElapsed()/1000;
            submitted[i] = sent/1000;
        }
        std::sort(ready.begin(), ready.end());
        std::sort(submitted.begin(), submitted.end());
        fprintf(stderr, "JPEG_NV12 size=%dx%d bytes=%zu parts=%u frames=%d submit_us(p50/p95)=%lld/%lld ready_us(p50/p95/max)=%lld/%lld/%lld\n",
            W, H, bytes, parts, samples, (long long)submitted[samples/2], (long long)submitted[samples*95/100],
            (long long)ready[samples/2], (long long)ready[samples*95/100], (long long)ready.back());
    }
}

// Не сохраняем изображение. Берём один полный набор JPEG после прогрева и закрываем камеру до измерения.
std::vector<Band> cameraSample(const QByteArray& id, int fps) {
    std::vector<Band> sample;
    std::promise<void> ready;
    auto done = ready.get_future();
    UsbCamera::Output output;
    output.acquire = [](UsbCamera::Frame) -> uint8_t* { return nullptr; };
    output.jpeg = [&](UsbCamera::Frame, int y, int h, std::vector<uint8_t> data) {
        if (sample.size() == 4) return;
        if (!y) sample.clear();
        sample.push_back({y, h, std::move(data)});
    };
    bool complete = false;
    output.finish = [&](UsbCamera::Frame f, UsbCamera::FrameResult result) {
        if (complete) return;
        if (f.number < 30 || result != UsbCamera::FrameResult::Complete || sample.size() != 4) { sample.clear(); return; }
        complete = true;
        ready.set_value();
    };
    UsbCamera::Capture camera;
    const auto error = camera.start(id.toStdString(), {W,H,fps}, 4, {272,544,816}, std::move(output),
        [](const std::string& reason) { fprintf(stderr, "camera sample: %s\n", reason.c_str()); });
    if (!error.empty()) fprintf(stderr, "camera sample: %s\n", error.c_str());
    CHECK(error.empty());
    const auto status = done.wait_for(std::chrono::seconds(5));
    camera.stop();
    CHECK(status == std::future_status::ready);
    return sample;
}

void checkColors(AVFrame& surface) {
    AVFrame* cpu = av_frame_alloc();
    CHECK(cpu && av_hwframe_transfer_data(cpu, &surface, 0) >= 0 && cpu->format == AV_PIX_FMT_NV12);
    for (size_t i = 0; i < patches.size(); ++i) {
        const int x = int(i) * 64 + 32;
        const uint8_t* uv = cpu->data[1] + 8 * cpu->linesize[1] + x;
        std::array<int, 3> sample{cpu->data[0][16 * cpu->linesize[0] + x], uv[0], uv[1]};
        fprintf(stderr, "BT.709 patch=%zu YUV=%d/%d/%d expected=%d/%d/%d\n", i, sample[0], sample[1], sample[2],
            patches[i].nv12[0], patches[i].nv12[1], patches[i].nv12[2]);
        for (size_t k = 0; k < sample.size(); ++k) CHECK(std::abs(sample[k] - patches[i].nv12[k]) <= 4);
    }
    av_frame_free(&cpu);
}
void compare(AVFrame& original, AVFrame& band, int top) {
    AVFrame *a = av_frame_alloc(), *b = av_frame_alloc();
    CHECK(a && b && av_hwframe_transfer_data(a, &original, 0) >= 0 && av_hwframe_transfer_data(b, &band, 0) >= 0);
    CHECK(a->format == AV_PIX_FMT_NV12 && b->format == a->format);
    for (int plane = 0; plane < 2; ++plane) {
        size_t different = 0;
        for (int r = 0; r < (band.height >> plane); ++r) {
            const auto* expected = a->data[plane] + ((top >> plane) + r) * a->linesize[plane];
            const auto* actual = b->data[plane] + r * b->linesize[plane];
            for (int x = 0; x < W; ++x) different += expected[x] != actual[x];
        }
        fprintf(stderr, "GPU compare y=%d height=%d plane=%d unequal_bytes=%zu\n", top, band.height, plane, different);
        CHECK(!different);
    }
    av_frame_free(&a); av_frame_free(&b);
}
// Так же как получатель, начинаем новый декодер только с переданного KEY, без соседних полос или предыдущих кадров.
void decodeKey(const LiveEncodedFrame& key, int codec, int top, int height) {
    const uint8_t *header, *access;
    size_t headerBytes, accessBytes;
    CHECK(stream_media_key_parse(reinterpret_cast<const uint8_t*>(key.data.constData()), key.data.size(),
        &header, &headerBytes, &access, &accessBytes) == STREAM_OK);
    auto* decoder = avcodec_alloc_context3(avcodec_find_decoder(codec == 1 ? AV_CODEC_ID_H264 : AV_CODEC_ID_HEVC));
    AVFrame* frame = av_frame_alloc();
    AVPacket* packet = av_packet_alloc();
    CHECK(decoder && frame && packet);
    decoder->thread_count = 1;
    CHECK(avcodec_open2(decoder, decoder->codec, nullptr) == 0 && av_new_packet(packet, int(headerBytes + accessBytes)) == 0);
    if (headerBytes) memcpy(packet->data, header, headerBytes);
    memcpy(packet->data + headerBytes, access, accessBytes);
    CHECK(avcodec_send_packet(decoder, packet) == 0 && avcodec_receive_frame(decoder, frame) == 0);
    CHECK(!frame->decode_error_flags && frame->width == W && frame->height == height && frame->pict_type == AV_PICTURE_TYPE_I);
    if (!top) {
        const auto* row = frame->data[0] + 16 * frame->linesize[0];
        CHECK(row[24] <= 28 && row[88] >= 223);
    }
    av_packet_free(&packet); av_frame_free(&frame); avcodec_free_context(&decoder);
}

LiveVideoConfig encoderConfig(int codec, int height) {
    LiveVideoConfig config;
    config.width = W; config.height = height; config.fps = 60; config.codec = codec;
    config.bitrate = 12000000LL * height / H;
#ifdef Q_OS_WIN
    config.backend = codec == 1 ? "h264_amf" : "hevc_amf";
#else
    config.backend = codec == 1 ? "h264_vaapi" : "hevc_vaapi";
#endif
    return config;
}

#ifdef Q_OS_WIN
// Скорость AMF без камеры и JPEG. Те же независимые полосы и предел в два незавершённых кадра, что в эфире.
void measureAmf(std::span<AVFrame* const> surfaces) {
    std::array<LiveVideoEncoder, 4> encoders;
    std::array<unsigned, 4> received{};
    const unsigned count = unsigned(surfaces.size());
    int top = 0;
    for (unsigned i = 0; i < count; ++i) {
        auto config = encoderConfig(STREAM_MEDIA_H265, H);
        StreamVideoStripes::configure(config, count, top, top + surfaces[i]->height);
        CHECK(encoders[i].open(config, LiveVideoEncoder::Backend::HardwareOnly, surfaces[i]->hw_frames_ctx));
        top += surfaces[i]->height;
    }
    CHECK(top == H);
    auto key = [count](unsigned i, unsigned n) {
        const auto step = 60 / count;
        return !n || (!(n % step) && (n / step - 1) % count == i);
    };
    auto process = [&](unsigned i, unsigned sent, bool submit) {
        QList<LiveEncodedFrame> output;
        if (submit) CHECK(encoders[i].encodeSurface(*surfaces[i], 1000000 + sent * 16667, key(i, sent), output));
        else CHECK(encoders[i].encode({}, 0, false, output));
        for (const auto& unit : output) {
            CHECK(unit.key == key(i, received[i]) && !unit.data.isEmpty() && unit.pts == 1000000 + received[i] * 16667);
            ++received[i];
        }
    };
    auto run = [&](unsigned from, unsigned end) {
        unsigned sent = from;
        QElapsedTimer time; time.start();
        while (true) {
            const auto oldest = *std::min_element(received.begin(), received.begin() + count);
            if (oldest == end) return time.nsecsElapsed();
            CHECK(time.elapsed() < 15000);
            const bool submit = sent < end && sent - oldest < 2;
            for (unsigned i = 0; i < count; ++i) if (submit || received[i] < sent) process(i, sent, submit);
            if (submit) ++sent;
            else QThread::usleep(100);
        }
    };
    run(0, 30);
    const double seconds = run(30, 330) * 1e-9;
    fprintf(stderr, "NV12_HEVC staggered_keys=1 size=%dx%d stripes=%u frames=300 fps=%.2f mean_interval_ms=%.3f\n",
        W, H, count, 300 / seconds, seconds * 1000 / 300);
}

void checkParallelOutput(const std::vector<Band>& bands) {
    auto link = std::make_shared<UsbPublishLink>();
    const auto origin = call_video_playout_now_us();
    CHECK(link->create(encoderConfig(1, H), origin, false, false));
    UsbPublishWorker worker(link, 4, {272,544,816}, {});
    QElapsedTimer wait; wait.start();
    while (link->state() == UsbPublishLink::Opening && wait.elapsed() < 10000) link->wait();
    CHECK(link->state() == UsbPublishLink::Hardware);
    for (unsigned n = 1; n <= 3; ++n) {
        const UsbCamera::Frame frame{n, origin + n*16667};
        const bool interrupt = n == 2;
        if (interrupt) gate = Gate::Armed;
        for (unsigned i = 0; i < (interrupt ? 2u : 4u); ++i)
            worker.part(frame, bands[i].top, bands[i].height, bands[i].jpeg);
        for (unsigned i = 0; i < (interrupt ? 1u : 4u); ++i) {
            UsbPublishLink::Unit unit;
            wait.restart();
            while (!link->take(unit) && wait.elapsed() < 1500) link->wait();
            CHECK(unit.index == i && unit.frame.pts == n*16667 && !unit.frame.data.isEmpty());
            CHECK(unit.frame.key == (n == 1) && unit.fullKey == (n == 1));
        }
        if (interrupt) {
            CHECK(gate == Gate::Decoding);
            worker.cancel(frame, UsbCamera::FrameResult::UsbError);
            gate = Gate::Off;
        }
    }
    const auto counts = link->counts();
    CHECK(counts.usbErrors == 1 && !counts.dropped && counts.encoded == 2);
    fprintf(stderr, "USB AMF output during JPEG wait verified, cancelled stripe discarded, next frame P on all stripes\n");

    // Второй запрос приходит сразу после первого KEY, когда ещё закрываются сессии предыдущего комплекта.
    unsigned n = 3, epoch = 1;
    for (const int bitrate : {12200000, 12000000}) {
        link->setBitrate(bitrate);
        const auto request = link->target().request;
        QElapsedTimer change; change.start();
        bool applied = false;
        while (!applied && change.elapsed() < 5000) {
            ++n;
            const UsbCamera::Frame frame{n, origin + n*16667};
            for (const auto& band : bands) worker.part(frame, band.top, band.height, band.jpeg);
            for (unsigned i = 0; i < bands.size(); ++i) {
                UsbPublishLink::Unit unit;
                wait.restart();
                while (!link->take(unit) && wait.elapsed() < 1500) link->wait();
                CHECK(unit.index == i && unit.frame.pts == n*16667 && !unit.frame.data.isEmpty());
                if (!i) applied = unit.rate.request == request;
                CHECK(unit.epoch == epoch + applied && unit.rate.request == unit.epoch);
                if (applied) CHECK(unit.rate.bitrate == bitrate && unit.fullKey && unit.frame.key);
            }
        }
        CHECK(applied && link->counts().dropped == 0);
        ++epoch;
        fprintf(stderr, "USB AMF consecutive bitrate request=%u bitrate=%d full KEY confirmed\n", request, bitrate);
    }
}
#endif

// Подаём данные до последнего USB-пакета, затем получаем настоящий битстрим для каждой готовой полосы.
void encodeBands(UsbGpuVideo& gpu, const std::vector<uint8_t>& jpeg, int codec, unsigned count) {
    std::array<int, 3> cuts{};
    std::array<LiveVideoEncoder, 4> encoders;
    int previous = 0;
    for (unsigned i = 0; i < count; ++i) {
        const int bottom = i + 1 == count ? H : int((H * (i + 1) / count + 8) / 16 * 16);
        if (i + 1 < count) cuts[i] = bottom;
        auto config = encoderConfig(codec, bottom - previous);
        config.manualKeyframes = true;
        if (!encoders[i].open(config, LiveVideoEncoder::Backend::HardwareOnly, gpu.pool({W, config.height}))) {
            fprintf(stderr, "strip encoder rejected codec=%d count=%u index=%u size=%dx%d error=%s\n",
                codec, count, i, W, config.height, qPrintable(encoders[i].error()));
            std::exit(1);
        }
        previous = bottom;
    }
    unsigned index = 0;
    bool eof = false;
    UsbCamera::Output output;
    output.acquire = [](UsbCamera::Frame) -> uint8_t* { CHECK(false); return nullptr; };
    output.finish = [&](UsbCamera::Frame, UsbCamera::FrameResult r) { CHECK(r == UsbCamera::FrameResult::Complete); };
    output.jpeg = [&](UsbCamera::Frame f, int top, int height, std::vector<uint8_t> data) {
        CHECK((index + 1 == count) == eof && top == (index ? cuts[index - 1] : 0));
        auto* surface = gpu.allocate({W, height});
        CHECK(surface && gpu.write(data, W, height, *surface, 0));
        QList<LiveEncodedFrame> access;
        CHECK(encoders[index].encodeSurface(*surface, f.pts, true, access));
        av_frame_free(&surface);
        QElapsedTimer wait;
        wait.start();
        while (access.isEmpty() && wait.elapsed() < 250) {
            QThread::usleep(100);
            CHECK(encoders[index].encode({}, 0, false, access));
        }
        CHECK(access.size() == 1 && access[0].key && access[0].pts == uint64_t(f.pts) && !access[0].data.isEmpty());
        decodeKey(access[0], codec, top, height);
        fprintf(stderr, "USB stripe KEY codec=%d %u/%u before EOF=%d decoded=%dx%d bytes=%lld\n",
            codec, index + 1, count, !eof, W, height, (long long)access[0].data.size());
        ++index;
    };
    UsbCamera::FrameReader reader({W,H,60}, count, cuts, std::move(output));
    for (size_t i = 0; i < jpeg.size();) {
        uint8_t packet[1026] = {2, 0};
        const size_t n = std::min(sizeof(packet)-2, jpeg.size()-i);
        memcpy(packet+2, jpeg.data()+i, n); reader.packet(packet, unsigned(n+2), 1000+i); i+=n;
    }
    CHECK(index + 1 == count);
    eof = true;
    const uint8_t last[] = {2,2};
    reader.packet(last, sizeof(last), 1000000);
    CHECK(index == count);
}

}
int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    if (argc != 2) { fprintf(stderr, "usage: test_usb_gpu_video adapter\n"); return 2; }
    UsbGpuVideo gpu;
    CHECK(gpu.open(argv[1], {W,H}).isEmpty());
    auto jpeg = makeJpeg();
    auto* whole = gpu.allocate({W,H}); auto* assembled = gpu.allocate({W,H});
    CHECK(whole && assembled && gpu.write(jpeg, W, H, *whole, 0));
    checkColors(*whole);
    UsbGpuPreview preview;
    QImage reference(W,H,QImage::Format_RGB32), stripPreview(W,H,QImage::Format_RGB32);
    AVFrame* cpu = av_frame_alloc();
    CHECK(cpu && av_hwframe_transfer_data(cpu,whole,0) >= 0 && av_frame_copy_props(cpu,whole) >= 0);
    LiveVideoRgbConverter rgb;
    CHECK(rgb.convert(*cpu, reference) == 0);
    av_frame_free(&cpu);
    const AVFrame* single[]{whole};
    CHECK(preview.paint(single,stripPreview) == 0 && reference == stripPreview);
    QImage small(W/2,H/2,QImage::Format_RGB32), smallBands(W/2,H/2,QImage::Format_RGB32);
    CHECK(preview.paint(single,small) == 0);
    std::array<AVFrame*,4> previewBands{};
    smallBands.fill(Qt::magenta);
    stripPreview.fill(Qt::black);
    for (size_t i = 0; i < patches.size(); ++i) {
        const auto color = reference.pixelColor(int(i)*64 + 32,16);
        const auto half = small.pixelColor(int(i)*32 + 16,8);
        CHECK(std::abs(half.red()-color.red()) <= 3 && std::abs(half.green()-color.green()) <= 3 && std::abs(half.blue()-color.blue()) <= 3);
        const auto rgb = patches[i].rgb;
        fprintf(stderr, "RGB preview patch=%zu value=%d/%d/%d expected=%d/%d/%d\n", i, color.red(), color.green(), color.blue(), rgb[0],rgb[1],rgb[2]);
    }
    UsbCamera::Output output;
    std::vector<Band> bands;
    unsigned parts = 0; bool eof = false, complete = false;
    output.acquire = [](UsbCamera::Frame) -> uint8_t* { CHECK(false); return nullptr; };
    output.finish = [&](UsbCamera::Frame, UsbCamera::FrameResult r) { CHECK(r == UsbCamera::FrameResult::Complete); complete = true; };
    output.jpeg = [&](UsbCamera::Frame, int top, int height, std::vector<uint8_t> data) {
        auto* band = gpu.allocate({W,height});
        CHECK(band && gpu.write(data, W, height, *band, 0));
        CHECK(gpu.write(data, W, height, *assembled, top));
        CHECK((top + height == H) == eof);
        compare(*whole, *band, top);
        CHECK(parts < previewBands.size());
        previewBands[parts++] = band;
        bands.push_back({top, height, std::move(data)});
    };
    UsbCamera::FrameReader reader({W,H,60}, 4, {272,544,816}, std::move(output));
    for (size_t i = 0; i < jpeg.size();) {
        uint8_t packet[1026] = {2,0};
        size_t n = std::min(sizeof(packet)-2, jpeg.size()-i);
        memcpy(packet+2, jpeg.data()+i, n); reader.packet(packet, unsigned(n+2), 1000+i); i+=n;
    }
    CHECK(parts == 3 && !complete);
    eof = true; const uint8_t last[] = {2,2}; reader.packet(last, sizeof(last), 1000000);
    CHECK(parts == 4 && complete);
    CHECK(preview.paint({previewBands.data(), 3}, smallBands) == AVERROR(EINVAL));
    CHECK(preview.paint(previewBands, stripPreview) == 0 && reference == stripPreview);
    CHECK(preview.paint(previewBands, smallBands) == 0);
#ifdef Q_OS_WIN
    measureAmf({&whole, 1});
    measureAmf(previewBands);
#endif
    for (auto*& band : previewBands) av_frame_free(&band);
    // На краях VPP может ограничить фильтр границей полосы. Проверяем каждую строку по средней ошибке RGB.
    int maxError = 0;
    for (int y = 0; y < small.height(); ++y) {
        int error = 0;
        for (int x = 0; x < small.width(); ++x) {
            const auto a = small.pixelColor(x,y), b = smallBands.pixelColor(x,y);
            error += std::abs(a.red()-b.red()) + std::abs(a.green()-b.green()) + std::abs(a.blue()-b.blue());
        }
        maxError = std::max(maxError, error/(3*small.width()));
    }
    fprintf(stderr, "GPU preview 960x540 whole vs four stripes max_row_mean_error=%d\n", maxError);
    CHECK(maxError <= 5);
    compare(*whole, *assembled, 0);
    measureJpeg(gpu, jpeg, bands, *assembled);
    if (const auto source = qgetenv("UTUN_TEST_USB_SOURCE"); !source.isEmpty()) {
        const int fps = qEnvironmentVariableIntValue("UTUN_TEST_USB_FPS");
        auto sample = cameraSample(source, fps > 0 ? fps : 60);
        fprintf(stderr, "USB camera sample\n");
        measureJpeg(gpu, {}, sample, *assembled);
    }
#ifdef Q_OS_WIN
    checkParallelOutput(bands);
#endif
    for (int codec : {1,2}) {
        const auto config = encoderConfig(codec, H);
        constexpr unsigned BenchFrames = 180;
        for (bool split : {false,true}) {
            LiveVideoEncoder encoder;
            CHECK(encoder.open(config, LiveVideoEncoder::Backend::HardwareOnly, gpu.pool({W,H})));
            std::vector<qint64> elapsed;
            QList<LiveEncodedFrame> output;
            unsigned encoded = 0;
            const auto collect = [&] {
                for (const auto& frame : output) {
                    CHECK(frame.pts == 1000000 + encoded*16667 && !frame.data.isEmpty());
                    if (!encoded) {
                        CHECK(frame.key);
                        decodeKey(frame, codec, 0, H);
                        fprintf(stderr, "GPU encoded name=%s decoded=%dx%d key_bytes=%lld\n",
                            qPrintable(encoder.name()), W, H, (long long)frame.data.size());
                    }
                    ++encoded;
                }
                output.clear();
            };
            const auto pollUntil = [&](unsigned target) {
                QElapsedTimer wait; wait.start();
                while (encoded < target && wait.elapsed() < 500) {
                    CHECK(encoder.encode({}, 0, false, output));
                    collect();
                    if (encoded < target) QThread::usleep(100);
                }
                CHECK(encoded >= target);
            };
            QElapsedTimer batch;
            batch.start();
            for (unsigned i = 0; i < BenchFrames; ++i) {
                QElapsedTimer frameTimer;
                frameTimer.start();
                // Такой же предел незавершённых кадров, как в рабочем процессе USB.
                if (i - encoded >= LiveVideoEncoder::AsyncStripeFrames) pollUntil(i - LiveVideoEncoder::AsyncStripeFrames + 1);
                auto* surface = gpu.allocate({W,H});
                CHECK(surface);
                if (split) {
                    for (const auto& band : bands) CHECK(gpu.write(band.jpeg, W, band.height, *surface, band.top));
                } else CHECK(gpu.write(jpeg, W, H, *surface, 0));
                CHECK(encoder.encodeSurface(*surface, 1000000 + i*16667, !i, output));
                av_frame_free(&surface);
                collect();
                elapsed.push_back(frameTimer.nsecsElapsed() / 1000);
            }
            CHECK(encoder.encode({}, 0, false, output, true));
            collect();
            pollUntil(BenchFrames);
            const double seconds = batch.nsecsElapsed() * 1e-9;
            std::sort(elapsed.begin(), elapsed.end());
            fprintf(stderr, "JPEG + VPP + %s 1080p internal_parts=%d inputs=%u outputs=%u fps=%.1f p50_us=%lld p95_us=%lld max_us=%lld\n",
                qPrintable(encoder.name()), split ? 4 : 1, BenchFrames, encoded, BenchFrames / seconds,
                (long long)elapsed[BenchFrames/2], (long long)elapsed[BenchFrames*95/100], (long long)elapsed.back());
        }
    }
    for (int codec : {1, 2}) for (unsigned count : {2, 3, 4}) encodeBands(gpu, jpeg, codec, count);
    av_frame_free(&whole); av_frame_free(&assembled);
}
