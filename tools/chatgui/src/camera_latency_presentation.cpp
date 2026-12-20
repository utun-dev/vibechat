#include "camera_latency_presentation.h"
#include "camera_latency_tag.h"
#include "debug_config.h"
#include "../../../src/call/call_video_playout.h"
#include <QWidget>
#include <QWindow>
#include <array>
#include <atomic>
#include <thread>

#ifdef Q_OS_WIN
#include <qt_windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>

namespace {
struct Release {
    template<class T> void operator()(T* object) const { if (object) object->Release(); }
};
template<class T> using Com = std::unique_ptr<T, Release>;

template<class T, class Method> HRESULT create(Com<T>& value, Method method) {
    T* raw = nullptr;
    const HRESULT rc = method(&raw); value.reset(raw);
    return rc;
}

using TagPoints = std::array<QPoint, CameraLatency::TagCells>;
QPoint surfacePoint(QPoint p, const DXGI_OUTPUT_DESC& display) {
    const auto& r = display.DesktopCoordinates;
    const int x = p.x() - r.left, y = p.y() - r.top, w = r.right - r.left, h = r.bottom - r.top;
    switch (display.Rotation) {
    case DXGI_MODE_ROTATION_ROTATE90: return {y, w - 1 - x};
    case DXGI_MODE_ROTATION_ROTATE180: return {w - 1 - x, h - 1 - y};
    case DXGI_MODE_ROTATION_ROTATE270: return {h - 1 - y, x};
    default: return {x, y};
    }
}
}
#endif

struct CameraLatencyPresentation::Watch {
    std::atomic<bool> stop{false};
    std::atomic<Status> status{Starting};
    std::atomic<quint64> displayed{0}, coalesced{0};
    std::atomic<qint64> lastTag{0};
    std::atomic<quint16> lastPainted{0};

#ifdef Q_OS_WIN
    void run(HMONITOR monitor, TagPoints points) {
        const auto error = [this](const char* stage, HRESULT rc) {
            if (!stop.load()) DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "camera preview DXGI unavailable stage=%s hr=0x%08lx", stage, (unsigned long)rc);
            status = Unavailable;
        };

        Com<IDXGIFactory1> factory;
        HRESULT rc = create(factory, [](IDXGIFactory1** out) { return CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(out)); });
        if (FAILED(rc)) { error("factory", rc); return; }
        Com<IDXGIAdapter1> adapter;
        Com<IDXGIOutput> output;
        DXGI_OUTPUT_DESC display{};
        for (UINT a = 0; !stop.load() && !output; ++a) {
            rc = create(adapter, [&](IDXGIAdapter1** out) { return factory->EnumAdapters1(a, out); });
            if (FAILED(rc)) break;
            for (UINT o = 0; !stop.load(); ++o) {
                rc = create(output, [&](IDXGIOutput** out) { return adapter->EnumOutputs(o, out); });
                if (FAILED(rc)) break;
                if (SUCCEEDED(output->GetDesc(&display)) && display.Monitor == monitor) break;
                output.reset();
            }
        }
        if (stop.load()) return;
        if (!output) { error("window monitor", DXGI_ERROR_NOT_FOUND); return; }
        for (auto& p : points) {
            const auto& r = display.DesktopCoordinates;
            if (p.x() < r.left || p.x() >= r.right || p.y() < r.top || p.y() >= r.bottom) {
                error("tag outside monitor", E_INVALIDARG); return;
            }
            p = surfacePoint(p, display);
        }

        Com<ID3D11Device> device;
        Com<ID3D11DeviceContext> context;
        ID3D11DeviceContext* rawContext = nullptr;
        rc = create(device, [&](ID3D11Device** out) {
            return D3D11CreateDevice(adapter.get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION,
                out, nullptr, &rawContext);
        });
        context.reset(rawContext);
        if (FAILED(rc)) { error("device", rc); return; }
        Com<IDXGIOutput1> output1;
        rc = create(output1, [&](IDXGIOutput1** out) { return output->QueryInterface(__uuidof(IDXGIOutput1), reinterpret_cast<void**>(out)); });
        if (FAILED(rc)) { error("output interface", rc); return; }
        Com<IDXGIOutputDuplication> duplication;
        rc = create(duplication, [&](IDXGIOutputDuplication** out) { return output1->DuplicateOutput(device.get(), out); });
        if (FAILED(rc)) { error("duplicate output", rc); return; }
        DXGI_OUTDUPL_DESC description{};
        duplication->GetDesc(&description);
        QRect area;
        for (const auto& p : points) area |= QRect(p, QSize(1, 1));
        const auto& mode = description.ModeDesc;
        if (area.left() < 0 || area.top() < 0 || UINT(area.right()) >= mode.Width || UINT(area.bottom()) >= mode.Height
            || mode.Format != DXGI_FORMAT_B8G8R8A8_UNORM) { error("tag surface bounds or format", DXGI_ERROR_UNSUPPORTED); return; }

        D3D11_TEXTURE2D_DESC stagingDesc{};
        stagingDesc.Width = UINT(area.width()); stagingDesc.Height = UINT(area.height());
        stagingDesc.MipLevels = stagingDesc.ArraySize = stagingDesc.SampleDesc.Count = 1;
        stagingDesc.Format = mode.Format; stagingDesc.Usage = D3D11_USAGE_STAGING; stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        Com<ID3D11Texture2D> staging;
        rc = create(staging, [&](ID3D11Texture2D** out) { return device->CreateTexture2D(&stagingDesc, nullptr, out); });
        if (FAILED(rc)) { error("small tag readback", rc); return; }
        const D3D11_BOX src{UINT(area.left()), UINT(area.top()), 0, UINT(area.right() + 1), UINT(area.bottom() + 1), 1};
        DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "camera preview DXGI watching output tag=%dx%d rotation=%u", area.width(), area.height(), unsigned(display.Rotation));
        status = Ready;
        quint16 lastId = 0;
        while (!stop.load()) {
            DXGI_OUTDUPL_FRAME_INFO info{};
            Com<IDXGIResource> desktop;
            rc = create(desktop, [&](IDXGIResource** out) { return duplication->AcquireNextFrame(25, &info, out); });
            if (rc == DXGI_ERROR_WAIT_TIMEOUT) continue;
            if (FAILED(rc)) { error("acquire", rc); return; }
            if (info.LastPresentTime.QuadPart) {
                Com<ID3D11Texture2D> image;
                rc = create(image, [&](ID3D11Texture2D** out) { return desktop->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(out)); });
                if (SUCCEEDED(rc)) {
                    // Полный кадр рабочего стола остаётся на GPU, считываем только полосу с номером.
                    context->CopySubresourceRegion(staging.get(), 0, 0, 0, 0, image.get(), 0, &src);
                    D3D11_MAPPED_SUBRESOURCE mapped{};
                    rc = context->Map(staging.get(), 0, D3D11_MAP_READ, 0, &mapped);
                    if (SUCCEEDED(rc)) {
                        std::array<unsigned, CameraLatency::TagCells> gray{};
                        for (unsigned i = 0; i < points.size(); ++i) {
                            const QPoint p = points[i] - area.topLeft();
                            const auto* px = static_cast<const uint8_t*>(mapped.pData) + size_t(p.y()) * mapped.RowPitch + p.x() * 4;
                            gray[i] = (unsigned(px[0]) + px[1] + px[2]) / 3;
                        }
                        context->Unmap(staging.get(), 0);
                        const auto id = CameraLatency::readTag(gray);
                        const auto painted = lastPainted.load();
                        // Не засчитываем случайный код другого окна и не возвращаемся к старым кадрам.
                        if (id && painted && quint16(painted - id) <= 64 && (!lastId || quint16(id - lastId) < 32768)) {
                            lastTag = call_video_playout_now_us();
                            if (id != lastId) { ++displayed; lastId = id; }
                        }
                    }
                }
                if (info.AccumulatedFrames > 1) coalesced += info.AccumulatedFrames - 1;
            }
            desktop.reset();
            const auto release = duplication->ReleaseFrame();
            if (FAILED(rc) || FAILED(release)) { error("tag readback or release", FAILED(rc) ? rc : release); return; }
        }
        DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "camera preview DXGI stopped displayed=%llu coalesced=%llu",
            (unsigned long long)displayed.load(), (unsigned long long)coalesced.load());
    }
#endif
};
CameraLatencyPresentation::~CameraLatencyPresentation() { stop(); }

void CameraLatencyPresentation::start(const QWidget& preview) {
    stop();
#ifdef Q_OS_WIN
    const auto* top = preview.window();
    if (!top || !top->windowHandle()) return;
    const auto hwnd = reinterpret_cast<HWND>(top->winId());
    POINT origin{};
    const auto monitor = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONULL);
    const auto tag = CameraLatency::tagRect(preview.size());
    if (!monitor || !ClientToScreen(hwnd, &origin) || !preview.rect().contains(tag)) {
        DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "camera preview DXGI cannot map tag into the window's monitor"); return;
    }
    const auto topLeft = preview.mapTo(top, tag.topLeft());
    const auto dpr = top->windowHandle()->devicePixelRatio();
    TagPoints points;
    for (unsigned i = 0; i < points.size(); ++i) {
        points[i] = {int(origin.x) + qRound((topLeft.x() + (i + 0.5) * CameraLatency::TagCellWidth) * dpr),
            int(origin.y) + qRound((topLeft.y() + CameraLatency::TagHeight / 2.0) * dpr)};
    }
    auto watch = std::make_shared<Watch>();
    try {
        std::thread([watch, monitor, points] { watch->run(monitor, points); }).detach();
        m_watch = std::move(watch);
    } catch (const std::system_error& error) {
        DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "camera preview DXGI cannot start watcher: %s", error.what());
    }
#else
    Q_UNUSED(preview);
#endif
}

void CameraLatencyPresentation::notePainted(quint16 id) {
    if (m_watch) m_watch->lastPainted = id;
}
void CameraLatencyPresentation::stop() {
    if (m_watch) m_watch->stop = true;
    m_watch.reset();
}
CameraLatencyPresentation::Snapshot CameraLatencyPresentation::read() const {
    if (!m_watch) return {};
    return {m_watch->status.load(), m_watch->displayed.load(), m_watch->coalesced.load(), m_watch->lastTag.load()};
}
