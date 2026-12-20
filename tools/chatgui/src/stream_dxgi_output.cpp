#include "stream_gpu_output.h"
#include "video_zoom_geometry.h"
#include "../../../lib/debug_config.h"
#include "../../../src/stream/stream_latency.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dcomp.h>
#include <dxgi1_3.h>
#include <wrl/client.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>

using Microsoft::WRL::ComPtr;

namespace {
constexpr DWORD HighResolutionTimer = 0x00000002;
constexpr char shader[] = R"(
cbuffer View : register(b0) { float4 rect; uint rotation; };
Texture2D image : register(t0);
SamplerState filtering : register(s0);
struct Vertex { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };
Vertex vs(uint id : SV_VertexID) {
    float2 uv = float2(id & 1, id >> 1);
    Vertex v;
    v.pos = float4(lerp(rect.xy, rect.zw, uv), 0, 1);
    v.uv = rotation == 90 ? float2(uv.y, 1 - uv.x) :
           rotation == 180 ? 1 - uv :
           rotation == 270 ? float2(1 - uv.y, uv.x) : uv;
    return v;
}
float4 ps(Vertex v) : SV_TARGET { return float4(image.Sample(filtering, v.uv).rgb, 1); }
)";
struct ViewConstants {
    float left, top, right, bottom;
    uint32_t rotation, padding[3];
};
}

struct StreamGpuWake::Handles {
    HANDLE event = nullptr, timer = nullptr;
};

StreamGpuWake::StreamGpuWake() : m(std::make_unique<Handles>()) {
    m->event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!m->event) DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "stream DXGI CreateEvent failed error=%lu", GetLastError());
    m->timer = CreateWaitableTimerExW(nullptr, nullptr, HighResolutionTimer, TIMER_ALL_ACCESS);
    if (!m->timer) {
        DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "stream DXGI high-resolution timer unavailable error=%lu", GetLastError());
        m->timer = CreateWaitableTimerW(nullptr, FALSE, nullptr);
        if (!m->timer) DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "stream DXGI CreateWaitableTimer failed error=%lu", GetLastError());
    }
}

StreamGpuWake::~StreamGpuWake() {
    if (m->timer) CloseHandle(m->timer);
    if (m->event) CloseHandle(m->event);
}

bool StreamGpuWake::valid() const { return m->event && m->timer; }

void StreamGpuWake::signal() {
    if (m->event && !SetEvent(m->event)) DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "stream DXGI SetEvent failed error=%lu", GetLastError());
}

StreamVideoOutput StreamGpuOutput::stage() { return StreamVideoOutput::DxgiSubmit; }
const char* StreamGpuOutput::name() { return "d3d11"; }

struct StreamGpuOutput::Impl {
    struct Image {
        ComPtr<ID3D11Texture2D> texture;
        ComPtr<ID3D11ShaderResourceView> resource;
        int width = 0, height = 0;
        unsigned rotation = 0;
    };

    uint64_t id;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<IDXGIFactory2> factory;
    ComPtr<IDCompositionDevice> compositor;
    ComPtr<IDCompositionTarget> target;
    ComPtr<IDCompositionVisual> visual;
    ComPtr<IDXGISwapChain2> swap;
    ComPtr<IDXGISwapChainMedia> media;
    struct Display {
        struct Submission { UINT serial; uint64_t frame; int64_t before; };
        std::array<Submission, 8> sent{};
        UINT last = 0, refresh = 0;
        int64_t sync = 0, period = 0, candidate = 0, report = 0, peak = 0, total = 0;
        int64_t call = 0, returned = 0, slowReport = 0;
        unsigned matched = 0;
        int64_t retryAt = 0;
    } display;
    ComPtr<ID3D11RenderTargetView> back;
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    ComPtr<ID3D11Buffer> constants;
    ComPtr<ID3D11SamplerState> filter;
    ComPtr<ID3D11RasterizerState> raster;
    HANDLE latency = nullptr;
    HWND window = nullptr;
    int width = 0, height = 0, current = -1;
    bool permit = false;
    std::array<Image, 2> images;

    explicit Impl(uint64_t value) : id(value) {}
    ~Impl() { detach(); }
    bool check(HRESULT hr, const char* stage) const {
        if (SUCCEEDED(hr)) return true;
        DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "stream DXGI failed id=%llu stage=%s hr=0x%08lx device=0x%08lx",
            (unsigned long long)id, stage, (unsigned long)hr, (unsigned long)(device ? device->GetDeviceRemovedReason() : 0));
        return false;
    }
    void detach() {
        if (context) context->ClearState();
        if (target) {
            check(target->SetRoot(nullptr), "detach visual");
            check(compositor->Commit(), "detach commit");
        }
        visual.Reset(); target.Reset(); back.Reset(); media.Reset(); swap.Reset();
        if (latency) CloseHandle(latency);
        latency = nullptr; permit = false; window = nullptr; width = height = 0;
    }
    bool init() {
        D3D_FEATURE_LEVEL level{};
        if (!check(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
            nullptr, 0, D3D11_SDK_VERSION, &device, &level, &context), "hardware device")) return false;
        ComPtr<IDXGIDevice> dxgi;
        ComPtr<IDXGIAdapter> adapter;
        if (!check(device.As(&dxgi), "IDXGIDevice") || !check(dxgi->GetAdapter(&adapter), "adapter")
            || !check(adapter->GetParent(IID_PPV_ARGS(&factory)), "factory")
            || !check(DCompositionCreateDevice(dxgi.Get(), IID_PPV_ARGS(&compositor)), "DirectComposition")) return false;
        DXGI_ADAPTER_DESC desc{};
        if (!check(adapter->GetDesc(&desc), "adapter description")) return false;
        DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "stream DXGI hardware id=%llu vendor=%04x device=%04x level=%x",
            (unsigned long long)id, desc.VendorId, desc.DeviceId, unsigned(level));

        auto compile = [&](const char* entry, const char* profile, ComPtr<ID3DBlob>& code) {
            ComPtr<ID3DBlob> errors;
            HRESULT hr = D3DCompile(shader, sizeof(shader) - 1, "stream", nullptr, nullptr, entry, profile, 0, 0, &code, &errors);
            if (FAILED(hr) && errors) DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "stream DXGI shader %s: %s", entry, (char*)errors->GetBufferPointer());
            return check(hr, entry);
        };
        ComPtr<ID3DBlob> vc, pc;
        if (!compile("vs", "vs_4_0", vc) || !compile("ps", "ps_4_0", pc)
            || !check(device->CreateVertexShader(vc->GetBufferPointer(), vc->GetBufferSize(), nullptr, &vs), "vertex shader")
            || !check(device->CreatePixelShader(pc->GetBufferPointer(), pc->GetBufferSize(), nullptr, &ps), "pixel shader")) return false;
        D3D11_BUFFER_DESC cb{};
        cb.ByteWidth = sizeof(ViewConstants); cb.Usage = D3D11_USAGE_DEFAULT; cb.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        D3D11_SAMPLER_DESC sampler{};
        sampler.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
        sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sampler.ComparisonFunc = D3D11_COMPARISON_NEVER; sampler.MaxLOD = D3D11_FLOAT32_MAX;
        D3D11_RASTERIZER_DESC rs{};
        rs.FillMode = D3D11_FILL_SOLID; rs.CullMode = D3D11_CULL_NONE; rs.DepthClipEnable = TRUE;
        return check(device->CreateBuffer(&cb, nullptr, &constants), "view constants")
            && check(device->CreateSamplerState(&sampler, &filter), "texture sampler")
            && check(device->CreateRasterizerState(&rs, &raster), "rasterizer");
    }
};

StreamGpuOutput::StreamGpuOutput(uint64_t id) : m(std::make_unique<Impl>(id)) {}
StreamGpuOutput::~StreamGpuOutput() = default;

StreamGpuOutput::Surface StreamGpuOutput::configure(const StreamGpuViewport& view) {
    auto& p = *m;
    const auto window = reinterpret_cast<HWND>(view.window);
    if (!window || view.width <= 0 || view.height <= 0) return Surface::Pending;
    if (p.window == window && p.width == view.width && p.height == view.height) return Surface::Ready;
    if (!p.device && !p.init()) return Surface::Error;
    constexpr UINT flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
    if (p.window != window) {
        p.detach();
        DXGI_SWAP_CHAIN_DESC1 desc{};
        desc.Width = view.width; desc.Height = view.height; desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        desc.SampleDesc.Count = 1; desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; desc.BufferCount = 2;
        desc.Scaling = DXGI_SCALING_STRETCH; desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
        desc.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED; desc.Flags = flags;
        ComPtr<IDXGISwapChain1> swap;
        if (!p.check(p.factory->CreateSwapChainForComposition(p.device.Get(), &desc, nullptr, &swap), "composition swap chain")
            || !p.check(swap.As(&p.swap), "IDXGISwapChain2")
            || !p.check(p.swap->SetMaximumFrameLatency(1), "frame latency")
            || !p.check(p.compositor->CreateTargetForHwnd(window, FALSE, &p.target), "window visual target")
            || !p.check(p.compositor->CreateVisual(&p.visual), "visual")
            || !p.check(p.visual->SetContent(p.swap.Get()), "visual content")
            || !p.check(p.target->SetRoot(p.visual.Get()), "root visual")
            || !p.check(p.compositor->Commit(), "attach commit")) return Surface::Error;
        p.latency = p.swap->GetFrameLatencyWaitableObject();
        if (!p.latency) { p.check(E_FAIL, "frame latency handle"); return Surface::Error; }
    } else {
        p.context->OMSetRenderTargets(0, nullptr, nullptr); p.back.Reset();
        if (!p.check(p.swap->ResizeBuffers(0, view.width, view.height, DXGI_FORMAT_UNKNOWN, flags), "resize swap chain")) return Surface::Error;
    }
    ComPtr<ID3D11Texture2D> back;
    if (!p.check(p.swap->GetBuffer(0, IID_PPV_ARGS(&back)), "back buffer")
        || !p.check(p.device->CreateRenderTargetView(back.Get(), nullptr, &p.back), "back buffer view")) return Surface::Error;
    p.window = window; p.width = view.width; p.height = view.height;
    p.display = {};
    DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "stream DXGI surface id=%llu hwnd=%p size=%dx%d", (unsigned long long)p.id, window, p.width, p.height);
    return Surface::Ready;
}

bool StreamGpuOutput::upload(const uint8_t* data, int width, int height, int stride, unsigned rotation) {
    auto& p = *m;
    if (!p.device || !data || width <= 0 || height <= 0 || stride < width * 4) return p.check(E_INVALIDARG, "BGRA upload");
    auto& img = p.images[p.current == 0 ? 1 : 0];
    if (img.width != width || img.height != height) {
        img = {};
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = width; desc.Height = height; desc.MipLevels = desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM; desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT; desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        if (!p.check(p.device->CreateTexture2D(&desc, nullptr, &img.texture), "frame texture")
            || !p.check(p.device->CreateShaderResourceView(img.texture.Get(), nullptr, &img.resource), "frame texture view")) return false;
        img.width = width; img.height = height;
    }
    img.rotation = rotation;
    p.context->UpdateSubresource(img.texture.Get(), 0, nullptr, data, stride, 0);
    return true;
}

bool StreamGpuOutput::hasImage() const { return m->current >= 0; }
bool StreamGpuOutput::needsRedraw() const { return false; }

bool StreamGpuOutput::ready() {
    return m->permit || (m->permit = m->latency && WaitForSingleObject(m->latency, 0) == WAIT_OBJECT_0);
}

bool StreamGpuOutput::healthy() const { return m->device && m->check(m->device->GetDeviceRemovedReason(), "blocked frame latency"); }

StreamGpuOutput::Result StreamGpuOutput::present(const StreamGpuViewport& view, bool newFrame) {
    auto& p = *m;
    const int index = newFrame ? (p.current == 0 ? 1 : 0) : p.current;
    if (index < 0 || !p.images[index].resource || !p.permit) {
        p.check(E_UNEXPECTED, "present without texture or permit"); return Result::Error;
    }
    const auto& img = p.images[index];
    const bool rotated = img.rotation == 90 || img.rotation == 270;
    const int w = rotated ? img.height : img.width, h = rotated ? img.width : img.height;
    const auto scale = video_zoom::limits(p.width, p.height, w, h, view.upscaleToFit).scale(view.zoom);
    const auto x = video_zoom::axis(p.width, w, scale, view.panX), y = video_zoom::axis(p.height, h, scale, view.panY);
    ViewConstants c{float(2 * x.origin / p.width - 1), float(1 - 2 * y.origin / p.height),
        float(2 * (x.origin + x.size) / p.width - 1), float(1 - 2 * (y.origin + y.size) / p.height), img.rotation, {}};
    if (view.mirrored) std::swap(c.left, c.right);
    auto* ctx = p.context.Get();
    const D3D11_VIEWPORT viewport{0, 0, float(p.width), float(p.height), 0, 1};
    const float black[]{0, 0, 0, 1};
    ctx->OMSetRenderTargets(1, p.back.GetAddressOf(), nullptr); ctx->ClearRenderTargetView(p.back.Get(), black);
    ctx->UpdateSubresource(p.constants.Get(), 0, nullptr, &c, 0, 0);
    ctx->RSSetState(p.raster.Get()); ctx->RSSetViewports(1, &viewport);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    ctx->VSSetShader(p.vs.Get(), nullptr, 0); ctx->VSSetConstantBuffers(0, 1, p.constants.GetAddressOf());
    ctx->PSSetShader(p.ps.Get(), nullptr, 0); ctx->PSSetSamplers(0, 1, p.filter.GetAddressOf());
    ctx->PSSetShaderResources(0, 1, img.resource.GetAddressOf());
    ctx->Draw(4, 0);
    p.display.call = stream_latency_now();
    const HRESULT hr = p.swap->Present(1, DXGI_PRESENT_DO_NOT_WAIT);
    p.display.returned = stream_latency_now();
    if (hr == DXGI_ERROR_WAS_STILL_DRAWING || hr == DXGI_STATUS_OCCLUDED) return Result::Busy;
    if (!p.check(hr, "Present")) return Result::Error;
    p.permit = false; // При Busy DXGI ничего не принял, разрешение на текущий back buffer остаётся у нас.
    if (newFrame) p.current = index;
    return Result::Submitted;
}

int64_t StreamGpuOutput::observeDisplay(uint64_t frame, int64_t before) {
    auto& p = *m;
    auto& d = p.display;
    const bool slow = d.returned - before >= (d.period ? d.period : 10000);
    if (debug_should_output(DEBUG_LEVEL_TRACE, DEBUG_CATEGORY_VIDEO) || (slow && before >= d.slowReport)) {
        DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "stream DXGI submission id=%llu frame=%llu draw_us=%lld swap_present_us=%lld slow=%d",
            (unsigned long long)p.id, (unsigned long long)frame, (long long)(d.call - before), (long long)(d.returned - d.call), slow);
        if (slow) d.slowReport = before + 1000000;
    }
    if (before < d.retryAt) return 0;
    UINT serial = 0;
    DXGI_FRAME_STATISTICS_MEDIA stats{};
    HRESULT hr = p.media ? S_OK : p.swap.As(&p.media);
    if (SUCCEEDED(hr)) hr = p.swap->GetLastPresentCount(&serial);
    if (SUCCEEDED(hr)) hr = p.media->GetFrameStatisticsMedia(&stats);
    if (hr == DXGI_ERROR_FRAME_STATISTICS_DISJOINT) {
        d = {};
        DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "stream DXGI refresh clock reset id=%llu", (unsigned long long)p.id);
        return 0;
    }
    if (FAILED(hr)) {
        // DWM может ещё не показать первый кадр. Повторяем опрос, не блокируя Present.
        if (!d.retryAt) DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "stream DXGI display statistics unavailable id=%llu hr=0x%08lx",
            (unsigned long long)p.id, (unsigned long)hr);
        d.retryAt = before + (hr == E_FAIL && !d.retryAt ? 100000 : 5000000);
        d.period = d.candidate = d.sync = 0;
        return 0;
    }
    d.retryAt = 0;
    d.sent[serial % d.sent.size()] = {serial, frame, before};
    if (stats.CompositionMode != DXGI_FRAME_PRESENTATION_MODE_COMPOSED || !stats.SyncQPCTime.QuadPart) {
        d.period = d.candidate = d.sync = 0;
        return 0;
    }
    if (stats.PresentCount == d.last) return d.period;
    d.last = stats.PresentCount;
    LARGE_INTEGER hz{};
    QueryPerformanceFrequency(&hz);
    const auto ticks = stats.SyncQPCTime.QuadPart;
    const auto sync = ticks / hz.QuadPart * 1000000 + ticks % hz.QuadPart * 1000000 / hz.QuadPart;
    const auto steps = stats.SyncRefreshCount - d.refresh;
    const auto period = d.sync && steps && steps <= 120 && sync > d.sync ? (sync - d.sync) / steps : 0;
    // После долгого Present DXGI иногда сообщает разовый скачок. Смена частоты требует двух близких замеров.
    if (period < 1000 || period > 50000) d.period = d.candidate = 0;
    else {
        if (std::abs(period - d.candidate) <= period / 20) d.period = period;
        else if (d.period && std::abs(period - d.period) > d.period / 20)
            DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "stream DXGI refresh outlier id=%llu measured_us=%lld stable_us=%lld",
                (unsigned long long)p.id, (long long)period, (long long)d.period);
        d.candidate = period;
    }
    d.sync = sync; d.refresh = stats.SyncRefreshCount;
    const auto& sent = d.sent[d.last % d.sent.size()];
    if (!d.period || sent.serial != d.last || !sent.before) return d.period;
    const auto age = sync + int64_t(int32_t(stats.PresentRefreshCount - d.refresh)) * d.period - sent.before;
    if (age < 0 || age > 1000000) {
        d.period = 0;
        DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "stream DXGI inconsistent timing serial=%u age_us=%lld", d.last, (long long)age);
        return 0;
    }
    ++d.matched; d.total += age; d.peak = std::max(d.peak, int64_t(age));
    DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "stream DXGI displayed id=%llu frame=%llu serial=%u refresh=%u period_us=%lld present_to_display_us=%lld",
        (unsigned long long)p.id, (unsigned long long)sent.frame, d.last, stats.PresentRefreshCount, (long long)d.period, (long long)age);
    if (before - d.report >= 1000000) {
        DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "stream DXGI composed id=%llu period_us=%lld matched=%u present_to_display_us(mean/max)=%lld/%lld",
            (unsigned long long)p.id, (long long)d.period, d.matched, (long long)(d.total / d.matched), (long long)d.peak);
        d.report = before; d.matched = 0; d.total = d.peak = 0;
    }
    return d.period;
}

bool StreamGpuOutput::wait(StreamGpuWake& wake, int64_t delayUs, bool gpu) {
    auto& p = *m;
    if (delayUs == 0) return true;
    HANDLE handles[]{wake.m->event, nullptr, nullptr};
    DWORD count = 1, gpuIndex = MAXDWORD;
    if (gpu && p.latency && !p.permit) { gpuIndex = count; handles[count++] = p.latency; }
    if (delayUs > 0) {
        LARGE_INTEGER due{};
        due.QuadPart = -std::min<int64_t>(delayUs, 10000000) * 10;
        if (!SetWaitableTimer(wake.m->timer, &due, 0, nullptr, nullptr, FALSE))
            return p.check(HRESULT_FROM_WIN32(GetLastError()), "set deadline");
        handles[count++] = wake.m->timer;
    }
    const DWORD result = WaitForMultipleObjects(count, handles, FALSE, INFINITE);
    if (result == WAIT_FAILED) return p.check(HRESULT_FROM_WIN32(GetLastError()), "wait deadline");
    if (gpuIndex != MAXDWORD && result == WAIT_OBJECT_0 + gpuIndex) p.permit = true;
    return true;
}
