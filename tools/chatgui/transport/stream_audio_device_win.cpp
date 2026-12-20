#ifdef _WIN32
#include "platform_compat.h"
#include "stream_audio_device.h"
#include "wavert_audio.h"
#include "../../../lib/debug_config.h"
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <ksmedia.h>
#include <algorithm>
#include <atomic>
#include <cstring>
#include <new>

#include "win_default_audio_events.h"

struct stream_audio_device {
    std::unique_ptr<WaveRtAudio> waveRt;
    IMMDeviceEnumerator* enumerator = nullptr;
    WinDefaultAudioEvents* notification = nullptr;
    unsigned defaultGeneration = 0;
    IMMDevice* endpoint = nullptr;
    IAudioClient* audio = nullptr;
    IAudioRenderClient* render = nullptr;
    IAudioClock* clock = nullptr;
    HANDLE wake = nullptr, ready = nullptr;
    UINT32 capacity = 0, period = 0;
    UINT64 frequency = 0;
    char route[256]{};
    ULONGLONG routeCheckAt = 0;
    bool followDefault = false;
    bool started = false, com = false;
};

static void endpointName(IMMDevice* endpoint, char (&name)[256]) {
    LPWSTR id = nullptr;
    if (SUCCEEDED(endpoint->GetId(&id))) {
        WideCharToMultiByte(CP_UTF8, 0, id, -1, name, sizeof(name), nullptr, nullptr);
        CoTaskMemFree(id);
    }
}

struct stream_audio_device* stream_audio_device_open(ma_backend backend, const ma_device_id* id,
                                                     unsigned target, intptr_t wake) {
    (void)target;
    if (backend != ma_backend_wasapi) return nullptr;
    auto* out = new (std::nothrow) struct stream_audio_device;
    if (!out) { DEBUG_ERROR(DEBUG_CATEGORY_STREAM, "direct audio WASAPI allocation failed"); return nullptr; }
    out->wake = reinterpret_cast<HANDLE>(wake);
    out->followDefault = id == nullptr;
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (SUCCEEDED(hr)) out->com = true;
    if (SUCCEEDED(hr) && wavert_enabled()) {
        out->waveRt = WaveRtAudio::open(id ? id->wasapi : nullptr);
        if (out->waveRt) {
            std::strcpy(out->route, "WaveRT");
            out->ready = reinterpret_cast<HANDLE>(out->waveRt->event());
            return out;
        }
        DEBUG_INFO(DEBUG_CATEGORY_STREAM, "direct audio WaveRT unavailable, trying WASAPI selected=%d", id != nullptr);
    }
    if (SUCCEEDED(hr)) hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator),
                                              reinterpret_cast<void**>(&out->enumerator));
    if (SUCCEEDED(hr) && out->followDefault) {
        out->notification = WinDefaultAudioEvents::subscribe(out->enumerator);
        if (out->notification) out->defaultGeneration = out->notification->generation(false);
    }
    if (SUCCEEDED(hr)) {
        hr = id ? out->enumerator->GetDevice(id->wasapi, &out->endpoint)
                : out->enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &out->endpoint);
    }
    if (SUCCEEDED(hr)) {
        endpointName(out->endpoint, out->route);
        hr = out->endpoint->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(&out->audio));
    }
    WAVEFORMATEX pcm = {WAVE_FORMAT_PCM, 2, 48000, 48000 * 4, 4, 16, 0};
    if (SUCCEEDED(hr)) {
        constexpr DWORD autoConvertPcm = 0x80000000u, defaultSampleRateConversion = 0x08000000u;
        constexpr DWORD flags = AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_NOPERSIST | autoConvertPcm | defaultSampleRateConversion;
        hr = out->audio->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, 0, 0, &pcm, nullptr);
    }
    if (SUCCEEDED(hr)) {
        out->ready = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        hr = out->ready ? out->audio->SetEventHandle(out->ready) : HRESULT_FROM_WIN32(GetLastError());
    }
    if (SUCCEEDED(hr)) hr = out->audio->GetBufferSize(&out->capacity);
    REFERENCE_TIME period = 0;
    if (SUCCEEDED(hr)) hr = out->audio->GetDevicePeriod(&period, nullptr);
    if (SUCCEEDED(hr)) out->period = std::max(1u, (unsigned)((period * 48 + 9999) / 10000));
    if (SUCCEEDED(hr)) hr = out->audio->GetService(__uuidof(IAudioRenderClient), reinterpret_cast<void**>(&out->render));
    if (SUCCEEDED(hr)) hr = out->audio->GetService(__uuidof(IAudioClock), reinterpret_cast<void**>(&out->clock));
    if (SUCCEEDED(hr)) hr = out->clock->GetFrequency(&out->frequency);
    if (SUCCEEDED(hr) && out->capacity && out->frequency) return out;
    DEBUG_WARN(DEBUG_CATEGORY_STREAM, "direct audio WASAPI open selected=%d HRESULT=0x%08lx", id != nullptr, (unsigned long)hr);
    stream_audio_device_close(out);
    return nullptr;
}

void stream_audio_device_close(struct stream_audio_device* out) {
    if (!out) return;
    if (out->notification) out->notification->unsubscribe(out->enumerator);
    if (out->waveRt) {
        out->waveRt.reset();
        out->ready = nullptr;
    }
    if (out->started && out->audio) {
        HRESULT hr = out->audio->Stop();
        if (FAILED(hr)) DEBUG_WARN(DEBUG_CATEGORY_STREAM, "direct audio WASAPI stop HRESULT=0x%08lx", (unsigned long)hr);
    }
    if (out->clock) out->clock->Release();
    if (out->render) out->render->Release();
    if (out->audio) out->audio->Release();
    if (out->ready) CloseHandle(out->ready);
    if (out->endpoint) out->endpoint->Release();
    if (out->enumerator) out->enumerator->Release();
    if (out->com) CoUninitialize();
    delete out;
}

struct stream_audio_device_state stream_audio_device_state(struct stream_audio_device* out) {
    struct stream_audio_device_state s = {};
    s.capacity = out->capacity; s.period = out->period; s.played = -1; s.route = out->route;
    if (out->notification && out->notification->generation(false) != out->defaultGeneration) {
        DEBUG_INFO(DEBUG_CATEGORY_STREAM, "direct audio default render changed route=%s", out->route);
        s.error = (int)AUDCLNT_E_DEVICE_INVALIDATED;
        return s;
    }
    if (out->waveRt) {
        auto state = out->waveRt->state();
        s.capacity = state.capacity; s.period = state.period;
        s.queued = state.queued; s.writable = state.writable;
        s.played = state.played; s.underrun = state.underrun; s.queue_known = 1; s.mixed = 1;
        if (!state.healthy || !wavert_enabled() || out->waveRt->defaultChanged()) s.error = (int)AUDCLNT_E_DEVICE_INVALIDATED;
        return s;
    }
    if (out->followDefault && !out->notification && GetTickCount64() >= out->routeCheckAt) {
        out->routeCheckAt = GetTickCount64() + 1000;
        IMMDevice* current = nullptr;
        HRESULT hr = out->enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &current);
        if (FAILED(hr)) { s.error = (int)hr; return s; }
        char route[256]{};
        endpointName(current, route);
        current->Release();
        if (std::strcmp(out->route, route)) { s.error = (int)AUDCLNT_E_DEVICE_INVALIDATED; return s; }
    }
    UINT32 padding = 0;
    HRESULT hr = out->audio->GetCurrentPadding(&padding);
    if (FAILED(hr)) { s.error = (int)hr; return s; }
    s.queued = std::min(padding, out->capacity); s.writable = out->capacity - s.queued;
    s.wasapi_shared = 1;
    s.queue_known = 1;
    UINT64 position = 0;
    hr = out->clock->GetPosition(&position, nullptr);
    if (SUCCEEDED(hr)) s.played = (int64_t)((long double)position * 48000 / out->frequency);
    else s.error = (int)hr;
    return s;
}

int stream_audio_device_start(struct stream_audio_device* out) {
    if (out->started) return 0;
    if (out->waveRt) {
        out->started = out->waveRt->start();
        return out->started ? 0 : (int)AUDCLNT_E_DEVICE_INVALIDATED;
    }
    HRESULT hr = out->audio->Start();
    if (FAILED(hr)) return (int)hr;
    out->started = true;
    return 0;
}

int stream_audio_device_write(struct stream_audio_device* out, const int16_t* pcm, unsigned frames) {
    if (out->waveRt) return (int)out->waveRt->write(pcm, frames);
    BYTE* buffer = nullptr;
    HRESULT hr = out->render->GetBuffer(frames, &buffer);
    if (hr == AUDCLNT_E_BUFFER_TOO_LARGE || hr == AUDCLNT_E_BUFFER_ERROR) return 0;
    if (FAILED(hr)) return (int)hr;
    std::memcpy(buffer, pcm, frames * 4);
    hr = out->render->ReleaseBuffer(frames, 0);
    return FAILED(hr) ? (int)hr : (int)frames;
}

int stream_audio_device_drain(struct stream_audio_device*) { return 1; }

void stream_audio_device_wait(struct stream_audio_device* out, unsigned ms, int watch_device) {
    HANDLE events[] = {out->wake, out->ready};
    if (WaitForMultipleObjects(watch_device ? 2 : 1, events, FALSE, ms) == WAIT_FAILED)
        DEBUG_WARN(DEBUG_CATEGORY_STREAM, "direct audio WASAPI wait error=%lu", GetLastError());
}
#elif !defined(__linux__)
#include "stream_audio_device.h"
struct stream_audio_device* stream_audio_device_open(ma_backend, const ma_device_id*, unsigned, intptr_t) { return nullptr; }
void stream_audio_device_close(struct stream_audio_device*) {}
struct stream_audio_device_state stream_audio_device_state(struct stream_audio_device*) { return {}; }
int stream_audio_device_start(struct stream_audio_device*) { return -1; }
int stream_audio_device_write(struct stream_audio_device*, const int16_t*, unsigned) { return -1; }
int stream_audio_device_drain(struct stream_audio_device*) { return 1; }
void stream_audio_device_wait(struct stream_audio_device*, unsigned, int) {}
#endif
