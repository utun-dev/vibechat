#include "video_dxgi.h"
#include "video_frame_image.h"
#include <QPalette>
#include "video_preview.h"
#include <QApplication>
#include <QElapsedTimer>
#include <QScopeGuard>
#include <QWidget>
#include <winsock2.h>
#include <d3d11.h>
#include <d3d10.h>
#include <d3dcompiler.h>
#include <dxgi1_3.h>
#include <dcomp.h>
#include <wrl/client.h>
#include <cmath>
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext_d3d11va.h>
}
#include <libyuv/convert_argb.h>

using Microsoft::WRL::ComPtr;
using Texture = ComPtr<ID3D11Texture2D>;
using View = ComPtr<ID3D11ShaderResourceView>;

class VideoDevice {
public:
    AVBufferRef* ref = nullptr;
    ID3D11Device* device = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    ~VideoDevice() { av_buffer_unref(&ref); }
};

class VideoNv12 {
public:
    Texture staging;
    QSize size;
    bool hd = false, full = false;
};

static bool checked(HRESULT hr, const char* operation) {
    if (SUCCEEDED(hr)) return true;
    DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "Video DXGI: %s failed HRESULT=%#lx", operation, (unsigned long)hr);
    return false;
}

#define DX(call) if (!checked((call), #call)) return false

void videoEnableDecode(AVCodecContext* decoder, const std::shared_ptr<VideoDevice>& device) {
    if (!device || decoder->codec_id != AV_CODEC_ID_H264 || decoder->pix_fmt != AV_PIX_FMT_YUV420P ||
        decoder->width % 2 || decoder->height % 2) return;
    decoder->hw_device_ctx = av_buffer_ref(device->ref);
    if (!decoder->hw_device_ctx) {
        DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "Video DXGI: decoder device reference failed, using software");
        return;
    }
    decoder->thread_count = 1;
    decoder->get_format = [](AVCodecContext* codec, const AVPixelFormat* choices) {
        for (auto* p = choices; *p != AV_PIX_FMT_NONE; ++p) {
            if (*p != AV_PIX_FMT_D3D11) continue;
            DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "Video DXGI: H.264 D3D11VA %dx%d, NV12 staging cache", codec->width, codec->height);
            return *p;
        }
        DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "Video DXGI: D3D11VA unavailable, selecting software H.264");
        for (auto* p = choices; *p != AV_PIX_FMT_NONE; ++p) if (*p == AV_PIX_FMT_YUV420P) return *p;
        return AV_PIX_FMT_NONE;
    };
}

std::shared_ptr<VideoNv12> videoStage(const AVFrame* frame, size_t& bytes) {
    auto* tex = reinterpret_cast<ID3D11Texture2D*>(frame->data[0]);
    D3D11_TEXTURE2D_DESC desc{};
    tex->GetDesc(&desc);
    if (desc.Format != DXGI_FORMAT_NV12 || frame->width > int(desc.Width) || frame->height > int(desc.Height)) {
        DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "Video DXGI: invalid surface format=%u %ux%u for %dx%d",
                    unsigned(desc.Format), desc.Width, desc.Height, frame->width, frame->height);
        return {};
    }
    auto saved = std::make_shared<VideoNv12>();
    saved->size = QSize(frame->width, frame->height);
    saved->hd = frame->colorspace == AVCOL_SPC_BT709;
    saved->full = frame->color_range == AVCOL_RANGE_JPEG;
    auto* pool = reinterpret_cast<AVHWFramesContext*>(frame->hw_frames_ctx->data);
    auto* hw = static_cast<AVD3D11VADeviceContext*>(pool->device_ctx->hwctx);
    desc.ArraySize = 1;
    desc.BindFlags = desc.MiscFlags = 0;
    desc.Usage = D3D11_USAGE_STAGING;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ | D3D11_CPU_ACCESS_WRITE;
    if (!checked(hw->device->CreateTexture2D(&desc, nullptr, &saved->staging), "allocate NV12 staging")) return {};
    hw->device_context->CopySubresourceRegion(saved->staging.Get(), 0, 0, 0, 0, tex, UINT(uintptr_t(frame->data[1])), nullptr);
    // Map для измерения stride остановил бы конвейер. В бюджете учитываем выравнивание строк и страниц.
    bytes += ((size_t((desc.Width + 255) & ~255u) * desc.Height * 3 / 2 + 65535) & ~size_t(65535));
    return saved;
}

static bool readPixels(const VideoNv12& frame, uchar* dst, int stride, bool rgb24) {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> ctx;
    frame.staging->GetDevice(&device);
    device->GetImmediateContext(&ctx);
    D3D11_TEXTURE2D_DESC desc{};
    frame.staging->GetDesc(&desc);
    D3D11_MAPPED_SUBRESOURCE map{};
    if (!checked(ctx->Map(frame.staging.Get(), 0, D3D11_MAP_READ, 0, &map), "map NV12 for RGB")) return false;
    auto unmap = qScopeGuard([&] { ctx->Unmap(frame.staging.Get(), 0); });
    const int w = frame.size.width(), h = frame.size.height();
    const auto* y = static_cast<const uint8_t*>(map.pData);
    const auto* uv = y + desc.Height * map.RowPitch;
    const int pitch = int(map.RowPitch);
    // В libyuv RGB24 означает BGR. Как в NV12ToRAWMatrix, меняем местами U/V и используем зеркальную матрицу.
    const auto& rgb = frame.hd ? (frame.full ? libyuv::kYvuF709Constants : libyuv::kYvuH709Constants)
                               : (frame.full ? libyuv::kYvuJPEGConstants : libyuv::kYvuI601Constants);
    const auto& bgra = frame.hd ? (frame.full ? libyuv::kYuvF709Constants : libyuv::kYuvH709Constants)
                                : (frame.full ? libyuv::kYuvJPEGConstants : libyuv::kYuvI601Constants);
    const int result = rgb24 ? libyuv::NV21ToRGB24Matrix(y, pitch, uv, pitch, dst, stride, &rgb, w, h)
                             : libyuv::NV12ToARGBMatrix(y, pitch, uv, pitch, dst, stride, &bgra, w, h);
    if (result) DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "Video DXGI: libyuv NV12 conversion failed size=%dx%d rc=%d", w, h, result);
    DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "Video DXGI: libyuv NV12 to %s %dx%d", rgb24 ? "RIFE RGB24" : "Qt BGRA", w, h);
    return !result;
}

QImage videoSnapshot(const VideoNv12& frame) {
    auto image = video_frame_image(frame.size.width(), frame.size.height(), true);
    if (image.isNull() || !readPixels(frame, image.bits(), int(image.bytesPerLine()), false)) return {};
    return image;
}

bool videoCopyRgb24(const VideoNv12& frame, QSize size, uchar* slot) {
    if (size != frame.size || !slot) {
        DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "Video DXGI: invalid RIFE slot %dx%d for %dx%d", size.width(), size.height(),
                    frame.size.width(), frame.size.height());
        return false;
    }
    return readPixels(frame, slot, size.width() * 3, true);
}

namespace {
// Координаты центра пикселя из SV_Position. У NV12 видимая область может быть меньше поверхности декодера.
constexpr char shader[] = R"(
Texture2D base : register(t0);
Texture2D chroma : register(t1);
Texture2D panel : register(t2);
Texture2D poster : register(t3);
SamplerState linearClamp : register(s0);
cbuffer Params {
    float4 rect;
    float4 transform;
    float4 limits;
    float4 flags;
    float4 bounds;
    float4 shape;
    float4 posterUV;
};
float4 vs(uint id : SV_VertexID) : SV_Position {
    return float4(id == 2 ? 3 : -1, id == 1 ? 3 : -1, 0, 1);
}
float4 ps(float4 pos : SV_Position) : SV_Target {
    float2 delta = (pos.xy - rect.xy) * rect.zw;
    float2 uv = float2(dot(delta, transform.xy), dot(delta, transform.zw)) + 0.5;
    float3 color = float3(2, 4, 9) / 255.0;
    if (flags.x > 0 && all(uv >= 0) && all(uv <= 1)) {
        float2 coord = min(uv * limits.xy, limits.zw);
        float4 texel = base.SampleLevel(linearClamp, coord, 0);
        color = texel.rgb;
        if (flags.x == 2) {
            float y = flags.y ? texel.r : (texel.r * 255 - 16) / 219;
            float2 c = (chroma.SampleLevel(linearClamp, coord, 0).rg * 255 - 128) / (flags.y ? 255 : 224);
            float3 u = flags.z ? float3(0, -0.187324, 1.8556) : float3(0, -0.344136, 1.772);
            float3 v = flags.z ? float3(1.5748, -0.468124, 0) : float3(1.402, -0.714136, 0);
            color = saturate(y + c.x * u + c.y * v);
        }
    }
    float4 ui = flags.w ? panel.Load(int3(pos.xy, 0)) : 0;
    if (bounds.z > 0) {
        float2 p = (pos.xy - rect.xy) * posterUV.xy + 0.5;
        if (shape.w < 1 && all(p >= 0) && all(p <= 1))
            color = lerp(poster.SampleLevel(linearClamp, p, 0).rgb, color, shape.w);
        float2 d = abs(pos.xy - bounds.xy) - bounds.zw + shape.x;
        float dist = length(max(d, 0)) + min(max(d.x, d.y), 0) - shape.x;
        color = lerp(color, 1, shape.y * saturate(1.5 + dist));
        float a = shape.z * saturate(0.5 - dist);
        return float4((ui.rgb + color * (1 - ui.a)) * a, a);
    }
    return float4(ui.rgb + color * (1 - ui.a), 1);
}
)";
struct Params {
    float rect[4], transform[4], limits[4], flags[4], bounds[4]{}, shape[4]{}, posterUV[4]{};
};

bool compile(const char* entry, const char* target, ComPtr<ID3DBlob>& code) {
    ComPtr<ID3DBlob> error;
    auto hr = D3DCompile(shader, sizeof(shader) - 1, nullptr, nullptr, nullptr, entry, target, 0, 0, &code, &error);
    if (SUCCEEDED(hr)) return true;
    DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "Video DXGI: shader %s failed %#lx %s", entry, (unsigned long)hr,
               error ? static_cast<char*>(error->GetBufferPointer()) : "");
    return false;
}
}

struct VideoDxgi::Impl {
    std::shared_ptr<VideoDevice> hw = std::make_shared<VideoDevice>();
    ComPtr<IDXGIFactory2> factory;
    struct Output {
        ComPtr<IDXGISwapChain1> swap;
        ComPtr<ID3D11RenderTargetView> target;
        HWND hwnd = nullptr;
        QSize size;
    } player, layer;
    ComPtr<IDCompositionDevice> compositor;
    ComPtr<IDCompositionTarget> composition;
    ComPtr<IDCompositionVisual> visual;
    qint64 posterKey = 0;
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    ComPtr<ID3D11SamplerState> sampler;
    ComPtr<ID3D11Buffer> params;
    struct Image {
        Texture tex;
        View base, chroma;
        QSize size;
        bool nv12 = false;

        bool allocate(ID3D11Device* device, QSize pixels, bool planar, bool clearable = false) {
            if (base && pixels == size && planar == nv12) return true;
            *this = {};
            size = pixels;
            nv12 = planar;
            D3D11_TEXTURE2D_DESC desc{UINT(size.width()), UINT(size.height()), 1, 1,
                nv12 ? DXGI_FORMAT_NV12 : DXGI_FORMAT_B8G8R8A8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0};
            if (clearable) desc.BindFlags |= D3D11_BIND_RENDER_TARGET;
            DX(device->CreateTexture2D(&desc, nullptr, &tex));
            D3D11_SHADER_RESOURCE_VIEW_DESC view{};
            view.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            view.Texture2D.MipLevels = 1;
            view.Format = nv12 ? DXGI_FORMAT_R8_UNORM : desc.Format;
            DX(device->CreateShaderResourceView(tex.Get(), &view, &base));
            if (nv12) {
                view.Format = DXGI_FORMAT_R8G8_UNORM;
                DX(device->CreateShaderResourceView(tex.Get(), &view, &chroma));
            }
            return true;
        }
    } video[2], overlay, poster;
    ComPtr<ID3D11RenderTargetView> overlayTarget;
    bool layerPanel = false;
    bool clearPanel = true; // При смене поверхности очищаем старые кнопки одной командой GPU.
    bool preparePanel(QSize pixels) {
        if (overlayTarget && overlay.size.width() >= pixels.width() && overlay.size.height() >= pixels.height()) return true;
        overlayTarget.Reset();
        if (!overlay.allocate(hw->device, pixels, false, true)) return false;
        DX(hw->device->CreateRenderTargetView(overlay.tex.Get(), nullptr, &overlayTarget));
        clearPanel = true;
        return true;
    }
    int slot = 0;
    std::shared_ptr<VideoNv12> last;
    qint64 key = 0;
    unsigned presented = 0, uploads = 0;
    unsigned layerFrames = 0, busy = 0; // На занятый композитор не ставим в очередь устаревшие положения.
    unsigned samples = 0;
    qint64 overlayNs = 0, renderNs = 0, swapNs = 0, peak = 0;
    QElapsedTimer stats;

    bool init() {
        const int rc = av_hwdevice_ctx_create(&hw->ref, AV_HWDEVICE_TYPE_D3D11VA, nullptr, nullptr, 0);
        if (rc < 0) {
            DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "Video DXGI: D3D11VA device unavailable rc=%d", rc);
            return false;
        }
        auto* raw = reinterpret_cast<AVHWDeviceContext*>(hw->ref->data);
        auto* va = static_cast<AVD3D11VADeviceContext*>(raw->hwctx);
        auto* d = hw->device = va->device;
        hw->ctx = va->device_context;
        ComPtr<ID3D10Multithread> threads;
        DX(d->QueryInterface(IID_PPV_ARGS(&threads)));
        threads->SetMultithreadProtected(TRUE);
        ComPtr<IDXGIDevice> dxgi;
        ComPtr<IDXGIAdapter> adapter;
        DX(d->QueryInterface(IID_PPV_ARGS(&dxgi)));
        DX(dxgi->GetAdapter(&adapter));
        DX(adapter->GetParent(IID_PPV_ARGS(&factory)));
        DXGI_ADAPTER_DESC desc{};
        DX(adapter->GetDesc(&desc));
        if (desc.VendorId == 0x1414) {
            DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "Video DXGI: software adapter, using Qt");
            return false;
        }
        Image probe;
        if (!probe.allocate(d, QSize(128, 128), true)) return false;
        ComPtr<ID3DBlob> vertex, pixel;
        if (!compile("vs", "vs_4_0", vertex) || !compile("ps", "ps_4_0", pixel)) return false;
        DX(d->CreateVertexShader(vertex->GetBufferPointer(), vertex->GetBufferSize(), nullptr, &vs));
        DX(d->CreatePixelShader(pixel->GetBufferPointer(), pixel->GetBufferSize(), nullptr, &ps));
        D3D11_BUFFER_DESC cb{sizeof(Params), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        DX(d->CreateBuffer(&cb, nullptr, &params));
        D3D11_SAMPLER_DESC s{};
        s.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
        s.AddressU = s.AddressV = s.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        s.ComparisonFunc = D3D11_COMPARISON_NEVER;
        DX(d->CreateSamplerState(&s, &sampler));
        DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "Video DXGI: direct output on %s", qPrintable(QString::fromWCharArray(desc.Description)));
        return true;
    }

    bool resize(Output& output, HWND handle, QSize pixels) {
        auto& [swap, target, hwnd, size] = output;
        if (hwnd == handle && size == pixels && target) return true;
        hw->ctx->OMSetRenderTargets(0, nullptr, nullptr);
        target.Reset();
        if (hwnd != handle) {
            swap.Reset();
            hwnd = handle;
        }
        size = pixels;
        if (swap) {
            DX(swap->ResizeBuffers(0, size.width(), size.height(), DXGI_FORMAT_UNKNOWN, 0));
        } else {
            DXGI_SWAP_CHAIN_DESC1 desc{};
            desc.Width = size.width();
            desc.Height = size.height();
            desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            desc.SampleDesc.Count = 1;
            desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
            desc.BufferCount = &output == &layer ? 3 : 2;
            if (&output == &layer) {
                desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
                desc.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;
                DX(factory->CreateSwapChainForComposition(hw->device, &desc, nullptr, &swap));
                if (!compositor) {
                    ComPtr<IDXGIDevice> device;
                    DX(hw->device->QueryInterface(IID_PPV_ARGS(&device)));
                    DX(DCompositionCreateDevice(device.Get(), IID_PPV_ARGS(&compositor)));
                }
                DX(compositor->CreateTargetForHwnd(hwnd, TRUE, &composition));
                DX(compositor->CreateVisual(&visual));
                DX(visual->SetContent(swap.Get()));
                DX(composition->SetRoot(visual.Get()));
                DX(compositor->Commit());
            } else {
                desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
                DX(factory->CreateSwapChainForHwnd(hw->device, hwnd, &desc, nullptr, nullptr, &swap));
                DX(factory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER));
            }
        }
        Texture back;
        DX(swap->GetBuffer(0, IID_PPV_ARGS(&back)));
        DX(hw->device->CreateRenderTargetView(back.Get(), nullptr, &target));
        DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "Video DXGI: swap chain %dx%d", size.width(), size.height());
        return true;
    }

    bool draw(const VideoPicture& picture, QRectF box, int rotation, const QImage& panel, const QRegion& dirty,
              qint64 panelNs, const VideoTransition* transition, qreal scale, Output& output) {
        auto& [swap, target, hwnd, size] = output;
        QElapsedTimer timer;
        timer.start();
        if (!stats.isValid()) stats.start();
        auto* ctx = hw->ctx;
        auto& frame = picture.nv12;
        const auto id = frame ? 0 : picture.rgb.cacheKey();
        if (last != frame || key != id) {
            last = frame;
            key = id;
            slot ^= 1;
            auto& dst = video[slot];
            if (frame) {
                D3D11_TEXTURE2D_DESC desc{};
                frame->staging->GetDesc(&desc);
                if (!dst.allocate(hw->device, QSize(desc.Width, desc.Height), true)) return false;
                ctx->CopyResource(dst.tex.Get(), frame->staging.Get());
            } else if (id) {
                const auto rgb = picture.rgb.convertToFormat(QImage::Format_RGB32);
                if (rgb.isNull() || !dst.allocate(hw->device, rgb.size(), false)) return false;
                ctx->UpdateSubresource(dst.tex.Get(), 0, nullptr, rgb.constBits(), UINT(rgb.bytesPerLine()), 0);
            }
            ++uploads;
        }
        const auto uploaded = timer.nsecsElapsed();
        if (!panel.isNull()) {
            if (!preparePanel(panel.size())) return false;
            if (clearPanel) {
                const float zero[4]{};
                ctx->ClearRenderTargetView(overlayTarget.Get(), zero);
                clearPanel = false;
            }
            for (const auto& r : dirty) {
                D3D11_BOX area{UINT(r.x()), UINT(r.y()), 0, UINT(r.x() + r.width()), UINT(r.y() + r.height()), 1};
                const auto* data = panel.constScanLine(r.y()) + r.x() * 4;
                ctx->UpdateSubresource(overlay.tex.Get(), 0, &area, data, UINT(panel.bytesPerLine()), 0);
            }
        }
        const auto controls = timer.nsecsElapsed();
        const auto& src = video[slot];
        QSizeF visible = frame ? frame->size : picture.rgb.size();
        if (visible.isEmpty()) visible = QSizeF(1, 1);
        if (box.isEmpty()) box = QRectF(0, 0, 1, 1);
        const auto oriented = VideoPreview::displaySize(visible, rotation);
        const auto radians = rotation * 0.017453292519943295;
        const double c = std::cos(radians), s = std::sin(radians);
        const double w = visible.width(), h = visible.height();
        const double tw = qMax(1, src.size.width()), th = qMax(1, src.size.height());
        Params data{{float(box.center().x()), float(box.center().y()), float(oriented.width()/box.width()), float(oriented.height()/box.height())},
                    {float(c/w), float(s/w), float(-s/h), float(c/h)},
                    {float(w/tw), float(h/th), float((w-.5)/tw), float((h-.5)/th)},
                    {frame ? 2.f : id ? 1.f : 0.f, float(frame && frame->full), float(frame && frame->hd), float(!panel.isNull())}};
        if (transition) {
            const auto& t = *transition;
            data.bounds[0] = float(t.bounds.center().x() * scale);
            data.bounds[1] = float(t.bounds.center().y() * scale);
            data.bounds[2] = float(t.bounds.width() * scale * .5);
            data.bounds[3] = float(t.bounds.height() * scale * .5);
            data.shape[0] = float(t.radius * scale);
            data.shape[1] = float(t.edge * (34. / 255));
            data.shape[2] = float(t.opacity);
            data.shape[3] = t.poster.isNull() ? 1.f : float(t.blend);
            data.posterUV[0] = float(1. / box.width());
            data.posterUV[1] = float(1. / box.height());
            if (data.shape[3] < 1 && posterKey != t.poster.cacheKey()) {
                const auto rgb = t.poster.convertToFormat(QImage::Format_RGB32);
                if (rgb.isNull() || !poster.allocate(hw->device, rgb.size(), false)) return false;
                ctx->UpdateSubresource(poster.tex.Get(), 0, nullptr, rgb.constBits(), UINT(rgb.bytesPerLine()), 0);
                posterKey = t.poster.cacheKey();
            }
        }
        ctx->UpdateSubresource(params.Get(), 0, nullptr, &data, 0, 0);
        D3D11_VIEWPORT viewport{0, 0, float(size.width()), float(size.height()), 0, 1};
        ctx->RSSetViewports(1, &viewport);
        ctx->OMSetRenderTargets(1, target.GetAddressOf(), nullptr);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->VSSetShader(vs.Get(), nullptr, 0);
        ctx->PSSetShader(ps.Get(), nullptr, 0);
        ctx->PSSetConstantBuffers(0, 1, params.GetAddressOf());
        ctx->PSSetSamplers(0, 1, sampler.GetAddressOf());
        ID3D11ShaderResourceView* views[] = {src.base.Get(), src.chroma.Get(), overlay.base.Get(), poster.base.Get()};
        ctx->PSSetShaderResources(0, 4, views);
        ctx->Draw(3, 0);
        ID3D11ShaderResourceView* empty[4]{};
        ctx->PSSetShaderResources(0, 4, empty);
        const auto rendered = timer.nsecsElapsed();
        // Первый кадр подтверждает передачу между окнами. Промежуточные положения заменит следующий тик.
        const bool moving = &output == &layer;
        const auto hr = swap->Present(moving ? 0 : 1, moving && layerFrames ? DXGI_PRESENT_DO_NOT_WAIT : 0);
        if (moving && hr == DXGI_ERROR_WAS_STILL_DRAWING) {
            ++busy;
            DEBUG_TRACE(DEBUG_CATEGORY_VIDEO, "Video DXGI: composition queue full, skipped=%u", busy);
            return true;
        }
        if (!checked(hr, "Present")) return false;
        if (moving) ++layerFrames;
        const auto end = timer.nsecsElapsed();
        if (end + panelNs > 12000000 && peak <= 12000000)
            DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "Video DXGI: slow frame %dx%d layer=%d ms panel=%.2f video=%.2f ui=%.2f draw=%.2f present=%.2f",
                        size.width(), size.height(), int(&output == &layer), panelNs / 1e6, uploaded / 1e6,
                        (controls - uploaded) / 1e6, (rendered - controls) / 1e6, (end - rendered) / 1e6);
        ++presented;
        ++samples;
        overlayNs += panelNs;
        renderNs += rendered;
        swapNs += end - rendered;
        peak = qMax(peak, end + panelNs);
        if (stats.elapsed() >= 2000) {
            const auto scale = 1e-6 / samples;
            DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "Video DXGI: frames=%u elapsed=%lldms mean_ms panel=%.3f draw=%.3f present=%.3f max_total=%.3f",
                        samples, (long long)stats.elapsed(), overlayNs * scale, renderNs * scale, swapNs * scale, peak * 1e-6);
            samples = 0;
            overlayNs = renderNs = swapNs = peak = 0;
            stats.restart();
        }
        return true;
    }
};

VideoDxgi::VideoDxgi() : m(std::make_unique<Impl>()) {}
VideoDxgi::~VideoDxgi() {
    DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "Video DXGI: submitted=%u uploads=%u", m->presented, m->uploads);
}

std::unique_ptr<VideoDxgi> VideoDxgi::create() {
    const auto choice = qgetenv("VIBECHAT_VIDEO_GPU");
    if (QApplication::platformName() != "windows" || choice == "0" || choice == "gl") return {};
    auto output = std::unique_ptr<VideoDxgi>(new VideoDxgi);
    if (!output->m->init()) return {};
    return output;
}

std::shared_ptr<VideoDevice> VideoDxgi::device() const { return m->hw; }

bool VideoDxgi::present(QWidget* window, const VideoPicture& picture, QRectF target, int rotation,
                        const QImage& overlay, const QRegion& dirty, qint64 panelNs, const VideoTransition* transition) {
    const auto scale = window->devicePixelRatioF();
    const auto hwnd = reinterpret_cast<HWND>(window->winId());
    auto& output = hwnd == m->layer.hwnd ? m->layer : m->player;
    const bool layer = &output == &m->layer;
    if (m->layerPanel != layer || output.size != window->size() * scale) m->clearPanel = true;
    m->layerPanel = layer;
    if (!m->resize(output, hwnd, window->size() * scale)) return false;
    return m->draw(picture, QRectF(target.topLeft() * scale, target.size() * scale), rotation, overlay, dirty,
                   panelNs, transition, scale, output);
}

bool VideoDxgi::attachLayer(QWidget* window) {
    const auto hwnd = reinterpret_cast<HWND>(window->winId());
    const auto pixels = window->size() * window->devicePixelRatioF();
    m->clearPanel = true;
    if (!m->resize(m->layer, hwnd, pixels) || !m->preparePanel(pixels)) {
        releaseLayer();
        return false;
    }
    DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "Video DXGI: DirectComposition layer %dx%d", window->width(), window->height());
    return true;
}

void VideoDxgi::releaseLayer() {
    if (m->composition) {
        DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "Video DXGI: transition submitted=%u busy=%u", m->layerFrames, m->busy);
        m->layerFrames = m->busy = 0;
        checked(m->composition->SetRoot(nullptr), "detach composition tree");
        checked(m->compositor->Commit(), "release composition tree");
    }
    m->visual.Reset();
    m->composition.Reset();
    m->layer = {};
}
