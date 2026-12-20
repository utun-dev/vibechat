#include "usb_gpu_video.h"
#include "live_video_pixels.h"
#include "debug_config.h"
#include <QElapsedTimer>
#include <QThread>
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <AMF/core/Factory.h>
#include <AMF/components/Component.h>
#include <AMF/components/ComponentCaps.h>
#include <AMF/components/VideoDecoderUVD.h>
#include <cstring>
#include <map>
extern "C" {
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_d3d11va.h>
#include <libavutil/frame.h>
}
using Microsoft::WRL::ComPtr;
using namespace amf;
namespace {
using Dimensions = std::pair<int, int>;
// Одна незавершённая проба под DX11 lock. EVENT измеряет видимость результата для CPU,
// три TIMESTAMP — интервалы команд GPU. Не вызываем Flush и не ждём результатов.
struct GpuCompletion {
    ComPtr<ID3D11Query> done, frequency, beforeCopy, afterCopy, afterConvert;
    QElapsedTimer clock;
    qint64 lastPending = 0, sumPending = 0, sumReady = 0, maxPending = 0;
    double copyUs = 0, convertUs = 0;
    unsigned samples = 0, timed = 0, invalid = 0;
    bool pending = false;
    void open(ID3D11Device* device) {
        const auto create = [&](D3D11_QUERY type, ComPtr<ID3D11Query>& query) {
            D3D11_QUERY_DESC desc{type, 0};
            const HRESULT rc = device->CreateQuery(&desc, &query);
            if (FAILED(rc)) DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "USB GPU query unavailable type=%d HRESULT=%#lx", int(type), (unsigned long)rc);
            return SUCCEEDED(rc);
        };
        if (!create(D3D11_QUERY_EVENT, done)) return;
        if (create(D3D11_QUERY_TIMESTAMP, beforeCopy) && create(D3D11_QUERY_TIMESTAMP, afterCopy)
            && create(D3D11_QUERY_TIMESTAMP, afterConvert)) create(D3D11_QUERY_TIMESTAMP_DISJOINT, frequency);
    }
    void readTimes(ID3D11DeviceContext* ctx) {
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT rate{};
        UINT64 a = 0, b = 0, c = 0;
        const auto read = [&](ID3D11Query* query, auto& value) {
            const HRESULT rc = ctx->GetData(query, &value, sizeof(value), D3D11_ASYNC_GETDATA_DONOTFLUSH);
            if (FAILED(rc)) {
                DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "USB GPU timestamps disabled HRESULT=%#lx", (unsigned long)rc);
                frequency.Reset();
            }
            return rc == S_OK;
        };
        if (!read(frequency.Get(), rate) || rate.Disjoint || !rate.Frequency || !read(beforeCopy.Get(), a)
            || !read(afterCopy.Get(), b) || !read(afterConvert.Get(), c) || a > b || b > c) {
            ++invalid;
            return;
        }
        ++timed;
        copyUs += (b-a)*1000000.0/rate.Frequency;
        convertUs += (c-b)*1000000.0/rate.Frequency;
    }
    bool begin(ID3D11DeviceContext* ctx) {
        if (!done) return false;
        if (pending) {
            const auto before = clock.nsecsElapsed()/1000;
            const HRESULT rc = ctx->GetData(done.Get(), nullptr, 0, D3D11_ASYNC_GETDATA_DONOTFLUSH);
            if (rc == S_FALSE) { lastPending = before; return false; }
            if (FAILED(rc)) {
                DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "USB GPU completion timing disabled HRESULT=%#lx", (unsigned long)rc);
                done.Reset(); return false;
            }
            ++samples; sumPending += lastPending; sumReady += clock.nsecsElapsed()/1000;
            maxPending = std::max(maxPending, lastPending);
            pending = false;
            if (frequency) readTimes(ctx);
        }
        if (clock.isValid() && clock.elapsed() < 40) return false;
        if (frequency) { ctx->Begin(frequency.Get()); ctx->End(beforeCopy.Get()); }
        return true;
    }
    void end(ID3D11DeviceContext* ctx) {
        if (frequency) { ctx->End(afterConvert.Get()); ctx->End(frequency.Get()); }
        lastPending = 0; clock.start(); ctx->End(done.Get()); pending = true;
    }
    void report() {
        if (!samples) return;
        if (invalid) DEBUG_WARN(DEBUG_CATEGORY_VIDEO,"USB GPU unusable timestamps discarded=%u samples=%u", invalid, samples);
        DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "USB GPU NV12 completion samples=%u event_avg_us(last_pending/first_ready)=%lld/%lld "
            "max_observed_pending_us=%lld timed=%u gpu_avg_us(copy/convert)=%.1f/%.1f",
            samples, (long long)(sumPending/samples), (long long)(sumReady/samples), (long long)maxPending,
            timed, timed ? copyUs/timed : 0, timed ? convertUs/timed : 0);
        samples = timed = invalid = 0; sumPending = sumReady = maxPending = 0; copyUs = convertUs = 0;
    }
};
QString ffError(int rc) { char text[AV_ERROR_MAX_STRING_SIZE]; av_strerror(rc, text, sizeof(text)); return QString::fromUtf8(text); }
struct Nv12Input {
    ComPtr<ID3D11Texture2D> texture;
    ComPtr<ID3D11ShaderResourceView> luma, chroma;
    HRESULT create(ID3D11Device* device, int width, int height) {
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = width; desc.Height = height; desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
        desc.Format = DXGI_FORMAT_NV12; desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        D3D11_SHADER_RESOURCE_VIEW_DESC view{};
        view.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D; view.Texture2D.MipLevels = 1;
        view.Format = DXGI_FORMAT_R8_UNORM;
        HRESULT rc = device->CreateTexture2D(&desc, nullptr, &texture);
        if (SUCCEEDED(rc)) rc = device->CreateShaderResourceView(texture.Get(), &view, &luma);
        view.Format = DXGI_FORMAT_R8G8_UNORM;
        if (SUCCEEDED(rc)) rc = device->CreateShaderResourceView(texture.Get(), &view, &chroma);
        return rc;
    }
};
struct BandDecoder : Nv12Input {
    AMFComponentPtr decoder;
};
struct Nv12Output {
    ComPtr<ID3D11UnorderedAccessView> luma, chroma;
    HRESULT bind(ID3D11Device* device, ID3D11Texture2D* dest) {
        D3D11_UNORDERED_ACCESS_VIEW_DESC view{};
        view.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
        view.Format = DXGI_FORMAT_R8_UNORM;
        HRESULT rc = device->CreateUnorderedAccessView(dest, &view, &luma);
        view.Format = DXGI_FORMAT_R8G8_UNORM;
        if (SUCCEEDED(rc)) rc = device->CreateUnorderedAccessView(dest, &view, &chroma);
        return rc;
    }
    // Поток уже владеет immediate context. Обе операции работают группами 8×8.
    void dispatch(ID3D11DeviceContext* ctx, ID3D11ComputeShader* shader, const Nv12Input& input, int w, int h) const {
        ID3D11ShaderResourceView* read[]{input.luma.Get(), input.chroma.Get()};
        ID3D11UnorderedAccessView* write[]{luma.Get(), chroma.Get()};
        ctx->CSSetShader(shader, nullptr, 0);
        ctx->CSSetShaderResources(0, 2, read);
        ctx->CSSetUnorderedAccessViews(0, 2, write, nullptr);
        ctx->Dispatch((w+7)/8, (h+7)/8, 1);
        read[0] = read[1] = nullptr; write[0] = write[1] = nullptr;
        ctx->CSSetShaderResources(0, 2, read); ctx->CSSetUnorderedAccessViews(0, 2, write, nullptr);
    }
};
}

struct UsbGpuVideo::Impl {
    AVBufferRef* device = nullptr;
    AVD3D11VADeviceContext* dx = nullptr;
    HMODULE library = nullptr;
    AMFFactory* factory = nullptr;
    AMFContextPtr context;
    AMFComponentPtr firstDecoder; // Проверен при выборе адаптера, переходит первому размеру полосы.
    ComPtr<ID3D11ComputeShader> convert;
    ComPtr<ID3D11Buffer> constants;
    HANDLE queryTimer = nullptr;
    QElapsedTimer report;
    GpuCompletion completion;
    unsigned parts = 0, polls = 0;
    qint64 submitUs = 0, queryUs = 0, sleepUs = 0, sleepMax = 0, lockUs = 0;
    qint64 prepareMax = 0, submitMax = 0, queryMax = 0;
    std::map<Dimensions,BandDecoder> decoders;
    std::map<Dimensions,AVBufferRef*> pools;
    QString error;
    ~Impl() {
        if (queryTimer) CloseHandle(queryTimer);
        decoders.clear(); firstDecoder = nullptr;
        if (context) { context->Terminate(); context = nullptr; }
        if (library) FreeLibrary(library);
        for (auto& item : pools) av_buffer_unref(&item.second);
        av_buffer_unref(&device);
    }
    bool fail(const char* stage, QString reason) {
        error = QString::fromLatin1(stage) + QStringLiteral(": ") + reason;
        DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "USB GPU stage=%s error=%s", stage, qPrintable(reason)); return false;
    }
    bool amf(const char* stage, AMF_RESULT rc) { return rc == AMF_OK || fail(stage, QString::number(int(rc))); }
    void waitForDecoder() {
        if (queryTimer) {
            LARGE_INTEGER due; due.QuadPart = -1000; // 100 мкс, без округления Sleep до системного тика Windows.
            if (SetWaitableTimer(queryTimer, &due, 0, nullptr, nullptr, FALSE) && WaitForSingleObject(queryTimer, INFINITE) == WAIT_OBJECT_0) return;
            DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "USB GPU JPEG poll timer failed error=%lu", GetLastError());
            CloseHandle(queryTimer); queryTimer = nullptr;
        }
        QThread::usleep(100);
    }
    bool hr(const char* stage, HRESULT rc) { return SUCCEEDED(rc) || fail(stage, QStringLiteral("HRESULT 0x%1").arg(uint32_t(rc), 8, 16, QLatin1Char('0'))); }
    BandDecoder* decoder(int width, int height) {
        auto [it, fresh] = decoders.try_emplace({width,height});
        auto& d = it->second;
        if (!fresh) return &d;
        d.decoder = firstDecoder; firstDecoder = nullptr;
        bool ok = d.decoder || amf("create MJPEG decoder", factory->CreateComponent(context, AMFVideoDecoderUVD_MJPEG, &d.decoder));
        if (ok) ok = amf("MJPEG low latency", d.decoder->SetProperty(AMF_VIDEO_DECODER_LOW_LATENCY, true))
            && amf("open MJPEG decoder", d.decoder->Init(AMF_SURFACE_NV12, width, height));
        if (ok) ok = hr("prepare JPEG input texture", d.create(dx->device, width, height));
        if (!ok) { decoders.erase(it); return nullptr; }
        DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "USB AMF MJPEG decoder opened size=%dx%d low_latency=1 decoders=%zu", width, height, decoders.size());
        return &d;
    }
};

UsbGpuVideo::UsbGpuVideo() : m(std::make_unique<Impl>()) {}
UsbGpuVideo::~UsbGpuVideo() = default;
QString UsbGpuVideo::error() const { return m->error; }

QStringList UsbGpuVideo::adapters() {
    ComPtr<IDXGIFactory1> factory;
    HRESULT rc = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    QStringList result;
    if (SUCCEEDED(rc)) for (UINT i = 0;; ++i) {
        ComPtr<IDXGIAdapter1> adapter;
        rc = factory->EnumAdapters1(i, &adapter);
        if (rc == DXGI_ERROR_NOT_FOUND) return result;
        if (FAILED(rc)) break;
        DXGI_ADAPTER_DESC1 desc{};
        if (SUCCEEDED(adapter->GetDesc1(&desc)) && desc.VendorId == 0x1002 && !(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE))
            result.append(QString::number(i));
    }
    DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "USB GPU DXGI enumeration failed HRESULT=%#lx", (unsigned long)rc);
    return result;
}

QString UsbGpuVideo::open(const QByteArray& adapter, QSize size) {
    m = std::make_unique<Impl>();
    const int rc = av_hwdevice_ctx_create(&m->device, AV_HWDEVICE_TYPE_D3D11VA, adapter.constData(), nullptr, 0);
    if (rc < 0) { m->fail("open DXGI adapter", ffError(rc)); return m->error; }
    m->dx = static_cast<AVD3D11VADeviceContext*>(reinterpret_cast<AVHWDeviceContext*>(m->device->data)->hwctx);
    // Одна группа пикселей 2x2 использует одну пару CbCr NV12. Граница полосы не меняет цвет нижней строки.
    static constexpr char shader[] = R"(
        cbuffer Region : register(b0) { uint width, height, top, reserved; };
        Texture2D<float> inputY : register(t0);
        Texture2D<float2> inputUV : register(t1);
        RWTexture2D<float> outputY : register(u0);
        RWTexture2D<float2> outputUV : register(u1);
        [numthreads(8,8,1)] void main(uint3 id : SV_DispatchThreadID) {
            uint2 pixel = id.xy * 2;
            if (pixel.x >= width || pixel.y >= height) return;
            float2 uv = (inputUV.Load(int3(id.xy, 0)) * 255 - 128) / 255.0;
            float kr = 0.299;
            float kb = 0.114;
            float r = 2 * (1-kr) * uv.y, b = 2 * (1-kb) * uv.x, g = -(kr*r + kb*b)/(1-kr-kb);
            float dy = 0.2126*r + 0.7152*g + 0.0722*b;
            for (uint j = 0; j < 2; ++j) for (uint i = 0; i < 2; ++i) {
                uint2 p = pixel + uint2(i,j);
                float y = inputY.Load(int3(p, 0));
                outputY[p + uint2(0,top)] = (16 + 219*saturate(y+dy)) / 255;
            }
            outputUV[id.xy + uint2(0,top/2)] = (128 + 224 * clamp(float2((b-dy)/1.8556, (r-dy)/1.5748), -0.5, 0.5)) / 255;
        })";
    ComPtr<ID3DBlob> binary, messages;
    HRESULT compile = D3DCompile(shader, sizeof(shader)-1, nullptr, nullptr, nullptr, "main", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3,
        0, &binary, &messages);
    if (!m->hr("compile NV12 color conversion", compile)) {
        if (messages) DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "USB NV12 shader: %s", static_cast<const char*>(messages->GetBufferPointer()));
        return m->error;
    }
    D3D11_BUFFER_DESC cb{}; cb.ByteWidth = 16; cb.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    if (!m->hr("create NV12 color conversion", m->dx->device->CreateComputeShader(binary->GetBufferPointer(), binary->GetBufferSize(), nullptr, &m->convert))
        || !m->hr("allocate NV12 conversion parameters", m->dx->device->CreateBuffer(&cb, nullptr, &m->constants))) return m->error;
    m->library = LoadLibraryExW(L"amfrt64.dll",nullptr,LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!m->library) { m->fail("load AMF runtime", QString::number(GetLastError())); return m->error; }
    auto version = reinterpret_cast<AMFQueryVersion_Fn>(GetProcAddress(m->library,AMF_QUERY_VERSION_FUNCTION_NAME));
    auto init = reinterpret_cast<AMFInit_Fn>(GetProcAddress(m->library,AMF_INIT_FUNCTION_NAME));
    if (!version || !init) { m->fail("locate AMF runtime API", QString::number(GetLastError())); return m->error; }
    amf_uint64 installed = 0;
    if (!m->amf("AMF version",version(&installed)) || !m->amf("AMF init",init(installed,&m->factory))
        || !m->amf("AMF create context",m->factory->CreateContext(&m->context))
        || !m->amf("AMF bind DX11",m->context->InitDX11(m->dx->device))) return m->error;
    AMFCapsPtr caps;
    if (!m->amf("create MJPEG decoder", m->factory->CreateComponent(m->context, AMFVideoDecoderUVD_MJPEG, &m->firstDecoder))
        || !m->amf("query MJPEG acceleration", m->firstDecoder->GetCaps(&caps))) return m->error;
    if (!caps || caps->GetAccelerationType() != AMF_ACCEL_HARDWARE) {
        m->fail("MJPEG acceleration", QStringLiteral("hardware decoder unavailable")); return m->error;
    }
    m->queryTimer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_MODIFY_STATE | SYNCHRONIZE);
    if (!m->queryTimer) DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "USB GPU JPEG high resolution timer unavailable error=%lu", GetLastError());
    if (debug_should_output(DEBUG_LEVEL_DEBUG, DEBUG_CATEGORY_VIDEO)) m->completion.open(m->dx->device);
    m->report.start();
    DEBUG_INFO(DEBUG_CATEGORY_VIDEO,"USB JPEG hardware DXGI adapter=%s AMF=%llx size=%dx%d",
        adapter.constData(), (unsigned long long)installed, size.width(),size.height());
    return {};
}

AVBufferRef* UsbGpuVideo::pool(QSize size) {
    auto& pool = m->pools[{size.width(),size.height()}];
    if (pool) return pool;
    pool = av_hwframe_ctx_alloc(m->device);
    if (!pool) { m->fail("allocate D3D11 pool","out of memory"); return nullptr; }
    auto* ctx = reinterpret_cast<AVHWFramesContext*>(pool->data);
    ctx->format = AV_PIX_FMT_D3D11; ctx->sw_format = AV_PIX_FMT_NV12;
    ctx->width = size.width(); ctx->height = size.height();
    static_cast<AVD3D11VAFramesContext*>(ctx->hwctx)->BindFlags = D3D11_BIND_UNORDERED_ACCESS;
    const int rc = av_hwframe_ctx_init(pool);
    if (rc < 0) { m->fail("initialize D3D11 pool",ffError(rc)); av_buffer_unref(&pool); }
    return pool;
}

AVFrame* UsbGpuVideo::allocate(QSize size) {
    auto* frames = pool(size);
    if (!frames) return nullptr;
    AVFrame* target = av_frame_alloc();
    const int rc = target ? av_hwframe_get_buffer(frames,target,0) : AVERROR(ENOMEM);
    if (rc < 0) { m->fail("allocate GPU surface",ffError(rc)); av_frame_free(&target); return nullptr; }
    target->colorspace = AVCOL_SPC_BT709; target->color_range = AVCOL_RANGE_MPEG;
    target->color_primaries = AVCOL_PRI_BT709; target->color_trc = AVCOL_TRC_BT709;
    return target;
}

void UsbGpuVideo::resetJpegDecoders() {
    DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "USB AMF releasing JPEG decoders count=%zu", m->decoders.size());
    m->decoders.clear();
}

bool UsbGpuVideo::write(const std::vector<uint8_t>& jpeg, int width, int height, AVFrame& target, int top) {
    if (target.format != AV_PIX_FMT_D3D11 || target.width != width || height < 1 || ((width | height | top) & 1) || top < 0 || top + height > target.height)
        return m->fail("JPEG output rectangle","invalid D3D11 surface geometry");
    auto* d = m->decoder(width,height);
    if (!d) return false;
    const bool measure = debug_should_output(DEBUG_LEVEL_DEBUG, DEBUG_CATEGORY_VIDEO);
    QElapsedTimer elapsed; elapsed.start();
    AMFBufferPtr input;
    if (!m->amf("allocate JPEG input",m->context->AllocBuffer(AMF_MEMORY_HOST,jpeg.size(),&input))) return false;
    std::memcpy(input->GetNative(),jpeg.data(),jpeg.size());
    const qint64 prepared = measure ? elapsed.nsecsElapsed() / 1000 : 0;
    if (!m->amf("submit JPEG",d->decoder->SubmitInput(input))) return false;
    const qint64 submitted = elapsed.nsecsElapsed() / 1000;
    AMFDataPtr data;
    QElapsedTimer wait; wait.start();
    do {
        const auto rc = d->decoder->QueryOutput(&data);
        if (rc != AMF_OK && rc != AMF_REPEAT) return m->amf("receive JPEG surface",rc);
        if (!data) {
            const auto before = measure ? elapsed.nsecsElapsed() : 0;
            m->waitForDecoder();
            if (measure) {
                const auto us = (elapsed.nsecsElapsed() - before) / 1000;
                ++m->polls; m->sleepUs += us; m->sleepMax = std::max(m->sleepMax, us);
            }
        }
    } while (!data && wait.elapsed() < 250);
    const qint64 received = elapsed.nsecsElapsed() / 1000;
    AMFSurfacePtr decoded(data);
    if (!decoded || decoded->GetMemoryType() != AMF_MEMORY_DX11 || decoded->GetFormat() != AMF_SURFACE_NV12)
        return m->fail("receive GPU JPEG surface","timeout or unexpected output type");
    auto* plane = decoded->GetPlaneAt(0);
    if (!plane || plane->GetWidth()!=width || plane->GetHeight()!=height) return m->fail("JPEG output","unexpected visible dimensions");
    auto* texture = static_cast<ID3D11Texture2D*>(plane->GetNative());
    D3D11_TEXTURE2D_DESC desc{};
    texture->GetDesc(&desc);
    if (desc.ArraySize != 1) return m->fail("JPEG output","unsupported decoder texture array");
    ID3D11Texture2D* dest = reinterpret_cast<ID3D11Texture2D*>(target.data[0]);
    Nv12Output output;
    if (!m->hr("bind NV12 output", output.bind(m->dx->device, dest))) return false;
    // UVC baseline JPEG использует full-range YCbCr BT.601. На RX 480 AMF помечает эти отсчёты как studio.
    const UINT params[]{UINT(width), UINT(height), UINT(top), 0};
    const D3D11_BOX box{0,0,0,UINT(width),UINT(height),1};
    auto* ctx = m->dx->device_context;
    const auto waitAt = measure ? elapsed.nsecsElapsed() : 0;
    m->dx->lock(m->dx->lock_ctx);
    if (measure) m->lockUs += (elapsed.nsecsElapsed()-waitAt)/1000;
    const bool sample = measure && m->completion.begin(ctx);
    ctx->CopySubresourceRegion(d->texture.Get(), 0, 0, 0, 0, texture, 0, &box);
    if (sample && m->completion.frequency) ctx->End(m->completion.afterCopy.Get());
    ctx->UpdateSubresource(m->constants.Get(), 0, nullptr, params, 0, 0);
    ctx->CSSetConstantBuffers(0, 1, m->constants.GetAddressOf());
    output.dispatch(ctx, m->convert.Get(), *d, width/2, height/2);
    if (sample) m->completion.end(ctx);
    m->dx->unlock(m->dx->lock_ctx);
    if (measure) {
        ++m->parts; m->submitUs += submitted; m->queryUs += received-submitted;
        m->prepareMax = std::max(m->prepareMax, prepared);
        m->submitMax = std::max(m->submitMax, submitted-prepared);
        m->queryMax = std::max(m->queryMax, received-submitted);
        if (m->report.elapsed() >= 1000) {
            m->completion.report();
            DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "USB AMF JPEG parts=%u submit_avg_us=%lld output_avg_us=%lld polls=%u "
                "sleep_us(avg/max)=%lld/%lld dx_lock_avg_us=%lld max_us(prepare/submit/output)=%lld/%lld/%lld",
                m->parts, (long long)(m->submitUs/m->parts), (long long)(m->queryUs/m->parts), m->polls,
                (long long)(m->polls ? m->sleepUs/m->polls : 0), (long long)m->sleepMax, (long long)(m->lockUs/m->parts),
                (long long)m->prepareMax, (long long)m->submitMax, (long long)m->queryMax);
            m->report.restart(); m->parts = m->polls = 0; m->submitUs = m->queryUs = m->sleepUs = m->sleepMax = m->lockUs = 0;
            m->prepareMax = m->submitMax = m->queryMax = 0;
        }
    }
    return true;
}

struct UsbGpuPreview::Impl {
    struct Readback {
        LiveVideoRgbConverter rgb;
        ComPtr<ID3D11Texture2D> staging, scaled;
        Nv12Input input;
        Nv12Output output;
    };
    std::map<Dimensions, Readback> full, reduced;
    ComPtr<ID3D11ComputeShader> downsample;

    HRESULT prepareScale(ID3D11Device* device, Readback& size, D3D11_TEXTURE2D_DESC desc) {
        if (!downsample) {
            // Усредняем по 2×2 внутри каждой плоскости NV12. В чтение CPU попадёт четверть пикселей.
            static constexpr char shader[] = R"(
                Texture2D<float> inputY : register(t0);
                Texture2D<float2> inputUV : register(t1);
                RWTexture2D<float> outputY : register(u0);
                RWTexture2D<float2> outputUV : register(u1);
                [numthreads(8,8,1)] void main(uint3 id : SV_DispatchThreadID) {
                    uint w,h;
                    outputY.GetDimensions(w,h);
                    if (id.x >= w || id.y >= h) return;
                    uint2 p = id.xy * 2;
                    outputY[id.xy] = (inputY[p] + inputY[p+uint2(1,0)] + inputY[p+uint2(0,1)] + inputY[p+uint2(1,1)]) * 0.25;
                    if (id.x >= w/2 || id.y >= h/2) return;
                    outputUV[id.xy] = (inputUV[p] + inputUV[p+uint2(1,0)] + inputUV[p+uint2(0,1)] + inputUV[p+uint2(1,1)]) * 0.25;
                })";
            ComPtr<ID3DBlob> binary, messages;
            HRESULT rc = D3DCompile(shader, sizeof(shader)-1, nullptr, nullptr, nullptr, "main", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3,
                0, &binary, &messages);
            if (FAILED(rc)) {
                if (messages) DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "USB preview shader: %s", static_cast<const char*>(messages->GetBufferPointer()));
                return rc;
            }
            rc = device->CreateComputeShader(binary->GetBufferPointer(), binary->GetBufferSize(), nullptr, &downsample);
            if (FAILED(rc)) return rc;
        }
        desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
        HRESULT rc = size.input.create(device, desc.Width*2, desc.Height*2);
        if (SUCCEEDED(rc)) rc = device->CreateTexture2D(&desc, nullptr, &size.scaled);
        if (SUCCEEDED(rc)) rc = size.output.bind(device, size.scaled.Get());
        return rc;
    }
};
UsbGpuPreview::UsbGpuPreview() : m(std::make_unique<Impl>()) {}
UsbGpuPreview::~UsbGpuPreview() = default;
int UsbGpuPreview::readback(std::span<const AVFrame* const> parts, QImage& image, bool reduce) {
    const auto& surface = *parts.front();
    auto* frames = reinterpret_cast<AVHWFramesContext*>(surface.hw_frames_ctx->data);
    auto* dx = static_cast<AVD3D11VADeviceContext*>(frames->device_ctx->hwctx);
    const int width = image.width(), height = image.height();
    auto& size = (reduce ? m->reduced : m->full)[{width, height}];
    auto& staging = size.staging;
    if (!staging) {
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = width; desc.Height = height; desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
        desc.Format = DXGI_FORMAT_NV12;
        if (reduce) {
            const HRESULT rc = m->prepareScale(dx->device, size, desc);
            if (FAILED(rc)) return int(rc);
        }
        desc.Usage = D3D11_USAGE_STAGING; desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        const HRESULT rc = dx->device->CreateTexture2D(&desc, nullptr, &staging);
        if (FAILED(rc)) return int(rc);
    }
    auto* ctx = dx->device_context;
    dx->lock(dx->lock_ctx);
    // Все полосы уже поданы энкодерам. Отправляем копии одним пакетом, затем одно ожидание Map на весь preview.
    auto* dest = reduce ? size.input.texture.Get() : staging.Get();
    UINT y = 0;
    for (const auto* part : parts) {
        const D3D11_BOX box{0,0,0,UINT(part->width),UINT(part->height),1};
        ctx->CopySubresourceRegion(dest, 0, 0, y, 0, reinterpret_cast<ID3D11Texture2D*>(part->data[0]), UINT(uintptr_t(part->data[1])), &box);
        y += part->height;
    }
    if (reduce) {
        size.output.dispatch(ctx, m->downsample.Get(), size.input, width, height);
        ctx->CopyResource(staging.Get(), size.scaled.Get());
    }
    ctx->Flush();
    dx->unlock(dx->lock_ctx);
    D3D11_MAPPED_SUBRESOURCE mapped{};
    QElapsedTimer wait; wait.start();
    HRESULT rc;
    do {
        dx->lock(dx->lock_ctx);
        rc = ctx->Map(staging.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
        dx->unlock(dx->lock_ctx);
        if (rc != DXGI_ERROR_WAS_STILL_DRAWING) break;
        QThread::msleep(1); // Драйвер завершает копию, потоку публикации доступен immediate context.
    } while (wait.elapsed() < 100);
    if (FAILED(rc)) return int(rc);
    AVFrame pixels{};
    pixels.format = AV_PIX_FMT_NV12; pixels.width = width; pixels.height = height;
    pixels.colorspace = surface.colorspace; pixels.color_range = surface.color_range; pixels.color_trc = surface.color_trc;
    pixels.linesize[0] = pixels.linesize[1] = int(mapped.RowPitch);
    pixels.data[0] = static_cast<uint8_t*>(mapped.pData);
    pixels.data[1] = pixels.data[0] + size_t(mapped.RowPitch)*height;
    const int converted = size.rgb.convert(pixels, image);
    dx->lock(dx->lock_ctx); ctx->Unmap(staging.Get(), 0); dx->unlock(dx->lock_ctx);
    return converted;
}
