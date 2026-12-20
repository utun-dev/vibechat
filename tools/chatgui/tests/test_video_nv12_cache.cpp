/* Аппаратная проба RX 480. На входе testsrc2 H.264 720p25, запуск описан в doc/video_jog.md.
 * Один поток выдаёт D3D11 команды. Кеш живёт отдельно от пула декодера, CPU не отображает его в адресное пространство. */
#include <winsock2.h>
#include <d3d11.h>
#include <dxgi1_4.h>
#include <wrl/client.h>
#include <QElapsedTimer>
#include <QGuiApplication>
#include <QImage>
#include <QOffscreenSurface>
#include <QOpenGLContext>
#include <QOpenGLFramebufferObject>
#include <QOpenGLFunctions>
#include <QOpenGLTextureBlitter>
#include <QScopeGuard>
#include <QScreen>
#include <QPixmap>
#include <QWindow>
#include <algorithm>
#include <array>
extern "C" {
#include "debug_config.h"
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext_d3d11va.h>
}

using Microsoft::WRL::ComPtr;
namespace {
constexpr int W = 1280, H = 720, Count = 100;
using Texture = ComPtr<ID3D11Texture2D>;

void check(bool ok, const char* stage, long status = 0) {
    if (ok) return;
    DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "NV12: %s failed status=%ld (%#lx)", stage, status, (unsigned long)status);
    throw stage;
}
#define DX(call) do { HRESULT hr = (call); check(SUCCEEDED(hr), #call, hr); } while (0)
#define AV(call) do { int rc = (call); check(rc >= 0, #call, rc); } while (0)

double cpuMs(bool main = false) {
    FILETIME start, end, kernel, user;
    if (main) check(GetThreadTimes(GetCurrentThread(), &start, &end, &kernel, &user), "GetThreadTimes");
    else check(GetProcessTimes(GetCurrentProcess(), &start, &end, &kernel, &user), "GetProcessTimes");
    auto ticks = [](FILETIME t) { return (UINT64(t.dwHighDateTime) << 32) + t.dwLowDateTime; };
    return (ticks(kernel) + ticks(user)) / 10000.;
}

// GetProcessTimes округляется до системного тика. Для коротких серий сравниваем и циклы без пересчёта в секунды.
ULONG64 cycles(bool main) {
    ULONG64 value = 0;
    if (main) check(QueryThreadCycleTime(GetCurrentThread(), &value), "QueryThreadCycleTime");
    else check(QueryProcessCycleTime(GetCurrentProcess(), &value), "QueryProcessCycleTime");
    return value;
}

struct Batch {
    QElapsedTimer timer;
    double cpu = cpuMs(), thread = cpuMs(true);
    ULONG64 processCycles = cycles(false), mainCycles = cycles(true);
    Batch() { timer.start(); }
    void report(const char* stage, int frames) {
        const double elapsed = timer.nsecsElapsed() / 1e6;
        const double used = cpuMs() - cpu;
        double total = (cycles(false) - processCycles) / (1e6 * frames);
        double primary = (cycles(true) - mainCycles) / (1e6 * frames);
        DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "NV12: %s frames=%d wall_ms=%.2f fps=%.1f cpu_ms=%.2f main_ms=%.2f cpu_ms/frame=%.3f cores=%.3f "
                   "Mcycles/frame process=%.3f main=%.3f",
                   stage, frames, elapsed, frames * 1000 / elapsed, used, cpuMs(true) - thread, used / frames, used / elapsed, total, primary);
    }
};

// Поток D3D11 единственный. После пакета команд ждём один EVENT со сном, без активного опроса на каждом кадре.
struct Pipeline {
    ID3D11Device* device;
    ID3D11DeviceContext* ctx;
    ComPtr<IDXGIAdapter3> adapter;
    ComPtr<ID3D11VideoDevice> video;
    ComPtr<ID3D11VideoContext> context;
    ComPtr<ID3D11VideoProcessorEnumerator> formats;
    ComPtr<ID3D11VideoProcessor> processor;
    ComPtr<ID3D11Query> done;
    struct Slot {
        Texture input, output;
        ComPtr<ID3D11VideoProcessorInputView> source;
        ComPtr<ID3D11VideoProcessorOutputView> target;
    };
    Slot buffers[2];
    std::array<Texture, Count> cache;

    Texture texture(DXGI_FORMAT format, UINT flags) {
        D3D11_TEXTURE2D_DESC desc{W, H, 1, 1, format, {1, 0}, D3D11_USAGE_DEFAULT, flags, 0, 0};
        if (!flags) {
            desc.Usage = D3D11_USAGE_STAGING;
            desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ | D3D11_CPU_ACCESS_WRITE;
        }
        Texture t;
        DX(device->CreateTexture2D(&desc, nullptr, &t));
        return t;
    }

    ComPtr<ID3D11VideoProcessorInputView> view(ID3D11Texture2D* tex, UINT slice) {
        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC desc{};
        desc.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
        desc.Texture2D.ArraySlice = slice;
        ComPtr<ID3D11VideoProcessorInputView> result;
        DX(video->CreateVideoProcessorInputView(tex, formats.Get(), &desc, &result));
        return result;
    }

    explicit Pipeline(AVD3D11VADeviceContext* hw) : device(hw->device), ctx(hw->device_context) {
        ComPtr<IDXGIDevice> dxgi;
        ComPtr<IDXGIAdapter> base;
        DX(device->QueryInterface(IID_PPV_ARGS(&dxgi)));
        DX(dxgi->GetAdapter(&base));
        DX(base.As(&adapter));
        DX(device->QueryInterface(IID_PPV_ARGS(&video)));
        DX(ctx->QueryInterface(IID_PPV_ARGS(&context)));
        D3D11_QUERY_DESC query{D3D11_QUERY_EVENT, 0};
        DX(device->CreateQuery(&query, &done));
        D3D11_VIDEO_PROCESSOR_CONTENT_DESC desc{D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE, {25, 1}, W, H, {25, 1}, W, H,
                                                D3D11_VIDEO_USAGE_PLAYBACK_NORMAL};
        DX(video->CreateVideoProcessorEnumerator(&desc, &formats));
        DX(video->CreateVideoProcessor(formats.Get(), 0, &processor));
        context->VideoProcessorSetStreamAutoProcessingMode(processor.Get(), 0, FALSE);
        for (auto& b : buffers) {
            b.input = texture(DXGI_FORMAT_NV12, D3D11_BIND_DECODER);
            b.output = texture(DXGI_FORMAT_B8G8R8A8_UNORM, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
            b.source = view(b.input.Get(), 0);
            D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC out{};
            out.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
            DX(video->CreateVideoProcessorOutputView(b.output.Get(), formats.Get(), &out, &b.target));
        }
    }

    void convert(ID3D11VideoProcessorOutputView* target, ID3D11VideoProcessorInputView* src) {
        D3D11_VIDEO_PROCESSOR_STREAM stream{};
        stream.Enable = TRUE;
        stream.pInputSurface = src;
        DX(context->VideoProcessorBlt(processor.Get(), target, 0, 1, &stream));
    }

    void finish() {
        ctx->End(done.Get());
        ctx->Flush();
        QElapsedTimer wait;
        wait.start();
        HRESULT hr;
        while ((hr = ctx->GetData(done.Get(), nullptr, 0, D3D11_ASYNC_GETDATA_DONOTFLUSH)) == S_FALSE) {
            check(wait.elapsed() < 5000, "D3D11 completion timeout", device->GetDeviceRemovedReason());
            Sleep(1);
        }
        check(SUCCEEDED(hr), "GetData", hr);
        DX(device->GetDeviceRemovedReason());
    }

    void memory(const char* stage) {
        DXGI_QUERY_VIDEO_MEMORY_INFO local{}, shared{};
        DX(adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &local));
        DX(adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &shared));
        DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "NV12: %s local_MiB=%.2f nonlocal_MiB=%.2f", stage,
                   local.CurrentUsage / 1048576., shared.CurrentUsage / 1048576.);
    }
};

// D3D11 и GL по очереди владеют BGRA-текстурой. Чтение пикселей разрешено только в проверке вне замеров.
void measure(Pipeline& gpu, AVFrame* last, bool present) {
    auto* gl = QOpenGLContext::currentContext()->functions();
    auto proc = [](const char* name) {
        auto p = QOpenGLContext::currentContext()->getProcAddress(name);
        check(p != nullptr, name);
        return p;
    };
    using Open = HANDLE (WINAPI*)(void*);
    using Close = BOOL (WINAPI*)(HANDLE);
    using Register = HANDLE (WINAPI*)(HANDLE, void*, GLuint, GLenum, GLenum);
    using Unregister = BOOL (WINAPI*)(HANDLE, HANDLE);
    using Acquire = BOOL (WINAPI*)(HANDLE, GLint, HANDLE*);
    auto open = reinterpret_cast<Open>(proc("wglDXOpenDeviceNV"));
    auto close = reinterpret_cast<Close>(proc("wglDXCloseDeviceNV"));
    auto attach = reinterpret_cast<Register>(proc("wglDXRegisterObjectNV"));
    auto detach = reinterpret_cast<Unregister>(proc("wglDXUnregisterObjectNV"));
    auto lock = reinterpret_cast<Acquire>(proc("wglDXLockObjectsNV"));
    auto unlock = reinterpret_cast<Acquire>(proc("wglDXUnlockObjectsNV"));
    HANDLE device = open(gpu.device);
    if (!device) check(false, "wglDXOpenDeviceNV", GetLastError());
    HANDLE shared[2]{};
    GLuint textures[2]{};
    gl->glGenTextures(2, textures);
    auto cleanup = qScopeGuard([&] {
        for (auto object : shared) if (object && !detach(device, object))
            DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "NV12: WGL detach error=%lu", GetLastError());
        gl->glDeleteTextures(2, textures);
        if (!close(device)) DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "NV12: WGL close error=%lu", GetLastError());
    });
    for (int i = 0; i < 2; ++i) {
        shared[i] = attach(device, gpu.buffers[i].output.Get(), textures[i], GL_TEXTURE_2D, 0 /* WGL_ACCESS_READ_ONLY_NV */);
        if (!shared[i]) check(false, "wglDXRegisterObjectNV", GetLastError());
    }
    QOpenGLFramebufferObject screen(W, H);
    QOpenGLTextureBlitter blit;
    check(screen.bind() && blit.create(), "OpenGL framebuffer/blitter");
    blit.bind();
    gl->glViewport(0, 0, W, H);
    qint64 lockNs = 0, blitNs = 0, unlockNs = 0;
    const auto draw = [&](int slot) {
        QElapsedTimer watch;
        watch.start();
        if (!lock(device, 1, &shared[slot])) check(false, "wglDXLockObjectsNV", GetLastError());
        const auto locked = watch.nsecsElapsed();
        blit.blit(textures[slot], QMatrix4x4(), QOpenGLTextureBlitter::OriginTopLeft);
        const auto drawn = watch.nsecsElapsed();
        if (!unlock(device, 1, &shared[slot])) check(false, "wglDXUnlockObjectsNV", GetLastError());
        lockNs += locked;
        blitNs += drawn - locked;
        unlockNs += watch.nsecsElapsed() - drawn;
    };
    const auto upload = [&](int slot, int frame, ID3D11VideoProcessorOutputView* back = nullptr) {
        auto& b = gpu.buffers[slot];
        gpu.ctx->CopyResource(b.input.Get(), gpu.cache[frame].Get());
        gpu.convert(back ? back : b.target.Get(), b.source.Get());
    };
    auto direct = gpu.view(reinterpret_cast<ID3D11Texture2D*>(last->data[0]), UINT(uintptr_t(last->data[1])));
    gpu.convert(gpu.buffers[0].target.Get(), direct.Get());
    draw(0);
    const auto reference = screen.toImage();
    check(!reference.isNull() && reference.pixelColor(W / 12, H / 3).red() > 160, "testsrc2 red stripe");
    screen.bind();
    blit.bind();
    upload(1, Count - 1);
    draw(1);
    check(reference == screen.toImage(), "cached frame differs from direct output");
    screen.bind();
    blit.bind();
    upload(0, 0);
    draw(0);
    check(reference != screen.toImage(), "first frame identical to last");
    DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "NV12: direct and cached BGRA identical, first and last differ");
    screen.bind();
    blit.bind();
    constexpr int frames = 1000;
    for (int mode = 0; mode < 4; ++mode) {
        Batch batch;
        for (int i = 0; i < frames; ++i) {
            const int slot = i % 2, frame = Count - 1 - i % Count;
            auto& b = gpu.buffers[slot];
            if (mode == 0) gpu.ctx->CopyResource(b.input.Get(), gpu.cache[frame].Get());
            else if (mode == 1) gpu.convert(b.target.Get(), direct.Get());
            else upload(slot, frame);
            if (mode == 3) draw(slot);
        }
        gl->glFinish();
        gpu.finish();
        check(gl->glGetError() == GL_NO_ERROR, "OpenGL draw");
        const char* names[] = {"upload", "direct-convert", "upload-convert", "upload-convert-GL"};
        batch.report(names[mode], frames);
    }
    // Сравниваем ожидание свежей текстуры, вывод предыдущей и контроль без смены владельца.
    HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (!timer) check(false, "CreateWaitableTimerEx", GetLastError());
    auto stop = qScopeGuard([&] { CloseHandle(timer); });
    constexpr int ticks = 432;
    enum Mode { D3D, Current, Previous, StaticGL, FinishGL, Display };
    const char* names[] = {"paced-D3D", "paced-GL", "paced-GL-previous", "paced-static-GL", "paced-finish-GL", "paced-DXGI"};
    for (int mode = D3D; mode <= (present ? Display : FinishGL); ++mode) {
        QWindow window;
        ComPtr<IDXGISwapChain1> swap;
        ComPtr<ID3D11VideoProcessorOutputView> target;
        HANDLE ready = nullptr;
        auto release = qScopeGuard([&] { if (ready) CloseHandle(ready); });
        upload(1, Count - 1);
        gpu.finish();
        if (mode == StaticGL && !lock(device, 1, &shared[1])) check(false, "static GL lock", GetLastError());
        auto unlockStatic = qScopeGuard([&] {
            if (mode == StaticGL && !unlock(device, 1, &shared[1]))
                DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "NV12: static GL unlock error=%lu", GetLastError());
        });
        if (mode == Display) {
            window.setFlags(Qt::Tool | Qt::WindowDoesNotAcceptFocus | Qt::FramelessWindowHint);
            window.setTitle("NV12 DXGI test");
            window.resize(W, H);
            window.show();
            QCoreApplication::processEvents();
            ComPtr<IDXGIFactory2> factory;
            DX(gpu.adapter->GetParent(IID_PPV_ARGS(&factory)));
            DXGI_SWAP_CHAIN_DESC1 desc{};
            desc.Width = W;
            desc.Height = H;
            desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            desc.SampleDesc.Count = 1;
            desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
            desc.BufferCount = 2;
            desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
            desc.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
            const auto hwnd = reinterpret_cast<HWND>(window.winId());
            DX(factory->CreateSwapChainForHwnd(gpu.device, hwnd, &desc, nullptr, nullptr, &swap));
            ComPtr<IDXGISwapChain2> latency;
            DX(swap.As(&latency));
            DX(latency->SetMaximumFrameLatency(1));
            ready = latency->GetFrameLatencyWaitableObject();
            check(ready, "DXGI latency handle");
            Texture back;
            DX(swap->GetBuffer(0, IID_PPV_ARGS(&back)));
            // Пишем результат обработки сразу в задний буфер окна без промежуточного BGRA.
            D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC out{};
            out.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
            DX(gpu.video->CreateVideoProcessorOutputView(back.Get(), gpu.formats.Get(), &out, &target));
        }
        std::array<double, ticks> times{};
        int gaps = 0;
        qint64 previous = 0, uploadNs = 0, outputNs = 0;
        lockNs = blitNs = unlockNs = 0;
        Batch batch;
        for (int i = 0; i < ticks; ++i) {
            const auto remaining = (i + 1LL) * 1000000000 / 144 - batch.timer.nsecsElapsed();
            if (ready) {
                check(WaitForSingleObject(ready, 1000) == WAIT_OBJECT_0, "DXGI frame latency wait");
            } else if (remaining > 0) {
                LARGE_INTEGER due{};
                due.QuadPart = -((remaining + 99) / 100);
                if (!SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) check(false, "SetWaitableTimer", GetLastError());
                check(WaitForSingleObject(timer, 1000) == WAIT_OBJECT_0, "timer wait");
            }
            const auto start = batch.timer.nsecsElapsed();
            const int slot = i % 2;
            // Как в тесте джога: 25 кадров/с при 10x, с разворотом на границах кеша.
            const int frame = std::abs((i + 1) * 250 / 144 % (2 * (Count - 1)) - (Count - 1));
            if (mode != StaticGL) upload(slot, frame, target.Get());
            if (mode == D3D || mode == Previous) gpu.ctx->Flush();
            const auto uploaded = batch.timer.nsecsElapsed();
            uploadNs += uploaded - start;
            if (mode == Display) {
                DX(swap->Present(1, 0));
                QCoreApplication::processEvents();
            } else if (mode != D3D) {
                if (mode == StaticGL) blit.blit(textures[1], QMatrix4x4(), QOpenGLTextureBlitter::OriginTopLeft);
                else draw(mode == Previous ? 1 - slot : slot);
                if (mode == FinishGL) gl->glFinish();
                else gl->glFlush();
            }
            const auto end = batch.timer.nsecsElapsed();
            outputNs += end - uploaded;
            times[i] = (end - start) / 1e6;
            if (i && end - previous > 1500000000 / 144) ++gaps;
            previous = end;
        }
        gl->glFinish();
        gpu.finish();
        check(gl->glGetError() == GL_NO_ERROR, "paced GL draw");
        batch.report(names[mode], ticks);
        constexpr double ms = 1e-6 / ticks;
        DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "NV12: %s mean_ms prepare=%.3f output=%.3f includes_WGL_lock=%.3f blit=%.3f unlock=%.3f",
                   names[mode], uploadNs * ms, outputNs * ms, lockNs * ms, blitNs * ms, unlockNs * ms);
        std::sort(times.begin(), times.end());
        DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "NV12: %s submit_ms median=%.3f p95=%.3f max=%.3f gaps=%d",
                   names[mode], times[ticks / 2], times[ticks * 95 / 100], times.back(), gaps);
        if (mode == Display) {
            // Захват только после замера. На экране должны быть красная и синяя полосы testsrc2.
            Sleep(80);
            const auto row = window.screen()->grabWindow(window.winId(), 0, H / 3, W, 2).toImage();
            check(!row.isNull(), "DXGI window capture");
            const auto red = row.pixelColor(row.width() / 12, 0);
            const auto blue = row.pixelColor(row.width() * 7 / 12, 0);
            DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "NV12: DXGI stripes rgb=%06x,%06x", red.rgb() & 0xffffff, blue.rgb() & 0xffffff);
            check(red.red() > 160 && red.blue() < 80 && blue.blue() > 160 && blue.red() < 80, "DXGI testsrc2 stripes");
        }
    }
    blit.release();
    blit.destroy();
}

void run(const char* path, bool present) {
    AVFormatContext* format = nullptr;
    AVCodecContext* decoder = nullptr;
    AVPacket* packet = av_packet_alloc();
    AVFrame* frame = av_frame_alloc();
    auto cleanup = qScopeGuard([&] {
        av_frame_free(&frame);
        av_packet_free(&packet);
        avcodec_free_context(&decoder);
        avformat_close_input(&format);
    });
    check(frame && packet, "AVFrame/AVPacket allocation");
    AV(avformat_open_input(&format, path, nullptr, nullptr));
    AV(avformat_find_stream_info(format, nullptr));
    const AVCodec* codec = nullptr;
    const int stream = av_find_best_stream(format, AVMEDIA_TYPE_VIDEO, -1, -1, &codec, 0);
    AV(stream);
    decoder = avcodec_alloc_context3(codec);
    check(decoder, "avcodec_alloc_context3");
    AV(avcodec_parameters_to_context(decoder, format->streams[stream]->codecpar));
    check(codec->id == AV_CODEC_ID_H264 && decoder->width == W && decoder->height == H, "expected H.264 1280x720");
    AV(av_hwdevice_ctx_create(&decoder->hw_device_ctx, AV_HWDEVICE_TYPE_D3D11VA, nullptr, nullptr, 0));
    decoder->get_format = [](AVCodecContext*, const AVPixelFormat* choices) {
        for (; *choices != AV_PIX_FMT_NONE; ++choices) if (*choices == AV_PIX_FMT_D3D11) return *choices;
        return AV_PIX_FMT_NONE;
    };
    decoder->thread_count = 1;
    AV(avcodec_open2(decoder, codec, nullptr));
    auto* hw = reinterpret_cast<AVHWDeviceContext*>(decoder->hw_device_ctx->data);
    Pipeline gpu(static_cast<AVD3D11VADeviceContext*>(hw->hwctx));
    auto next = [&] {
        int result;
        while ((result = avcodec_receive_frame(decoder, frame)) == AVERROR(EAGAIN)) {
            do {
                av_packet_unref(packet);
                AV(av_read_frame(format, packet));
            } while (packet->stream_index != stream);
            AV(avcodec_send_packet(decoder, packet));
        }
        AV(result);
        check(frame->format == AV_PIX_FMT_D3D11 && frame->width == W && frame->height == H, "D3D11 frame");
        auto* tex = reinterpret_cast<ID3D11Texture2D*>(frame->data[0]);
        D3D11_TEXTURE2D_DESC desc{};
        tex->GetDesc(&desc);
        check(desc.Format == DXGI_FORMAT_NV12 && desc.Width == W && desc.Height == H, "NV12 decoder surface");
        return tex;
    };
    // Одинаковая последовательность после прогрева и возврата к первому ключу.
    next();
    for (int pass = 0; pass < 2; ++pass) {
        AV(av_seek_frame(format, stream, 0, AVSEEK_FLAG_BACKWARD));
        avcodec_flush_buffers(decoder);
        gpu.finish();
        if (pass) {
            gpu.memory("before-cache");
            for (auto& t : gpu.cache) t = gpu.texture(DXGI_FORMAT_NV12, 0);
        }
        Batch batch;
        for (int i = 0; i < Count; ++i) {
            auto* tex = next();
            if (pass) gpu.ctx->CopySubresourceRegion(gpu.cache[i].Get(), 0, 0, 0, 0, tex, UINT(uintptr_t(frame->data[1])), nullptr);
        }
        gpu.finish();
        batch.report(pass ? "decode-cache" : "decode", Count);
    }
    gpu.memory("full-cache");
    measure(gpu, frame, present);
}
} // namespace

int main(int argc, char** argv) {
    QGuiApplication app(argc, argv);
    debug_config_init();
    debug_set_level(DEBUG_LEVEL_INFO);
    try {
        const bool present = argc == 3 && QByteArray(argv[2]) == "--present";
        check(argc == 2 || present, "usage: test_video_nv12_cache testsrc2.mp4 [--present]");
        QOpenGLContext gl;
        check(gl.create(), "OpenGL context");
        QOffscreenSurface surface;
        surface.setFormat(gl.format());
        surface.create();
        check(gl.makeCurrent(&surface), "OpenGL makeCurrent");
        DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "NV12: renderer=%s", gl.functions()->glGetString(GL_RENDERER));
        run(argv[1], present);
        gl.doneCurrent();
        return 0;
    } catch (const char*) {
        return 1;
    }
}
