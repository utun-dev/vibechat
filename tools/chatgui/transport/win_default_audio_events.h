/* Изменения устройства Windows по умолчанию. Снимите generation до выбора endpoint.
 * Новый номер означает, что систему надо перепроверить. Вход и выход учитываются отдельно. */
#pragma once
#ifdef _WIN32
#include <mmdeviceapi.h>
#include <atomic>
#include <new>
#include "../../../lib/debug_config.h"

// Оповещение COM только выставляет флаг. Переоткрытие выполняет поток выхода.
class WinDefaultAudioEvents final : public IMMNotificationClient {
public:
    unsigned generation(bool capture) const { return m_generation[capture].load(std::memory_order_relaxed); }

    // Владелец регистрирует и снимает подписку на своём COM-потоке. Callback только увеличивает счётчик.
    static WinDefaultAudioEvents* subscribe(IMMDeviceEnumerator* enumerator) {
        auto* events = new (std::nothrow) WinDefaultAudioEvents;
        if (!events) { DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "audio: default endpoint notification allocation failed"); return nullptr; }
        const HRESULT hr = enumerator->RegisterEndpointNotificationCallback(events);
        if (FAILED(hr)) {
            DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "audio: default endpoint notifications unavailable HRESULT=0x%08lx", (unsigned long)hr);
            events->Release();
            return nullptr;
        }
        DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "audio: subscribed to Windows default endpoint changes");
        return events;
    }

    void unsubscribe(IMMDeviceEnumerator* enumerator) {
        const HRESULT hr = enumerator->UnregisterEndpointNotificationCallback(this);
        if (FAILED(hr)) DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "audio: default notification removal HRESULT=0x%08lx", (unsigned long)hr);
        // Если регистрация могла сохраниться, Windows ещё может вызвать этот независимый от плеера объект.
        if (SUCCEEDED(hr) || hr == HRESULT_FROM_WIN32(ERROR_NOT_FOUND)) Release();
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** object) override {
        if (!object) return E_POINTER;
        *object = nullptr;
        if (iid != __uuidof(IUnknown) && iid != __uuidof(IMMNotificationClient)) return E_NOINTERFACE;
        *object = static_cast<IMMNotificationClient*>(this);
        AddRef();
        return S_OK;
    }

    ULONG STDMETHODCALLTYPE AddRef() override { return ++m_refs; }

    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG refs = --m_refs;
        if (!refs) delete this;
        return refs;
    }

    HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow flow, ERole role, LPCWSTR) override {
        if (role == eConsole && (flow == eRender || flow == eCapture))
            m_generation[flow == eCapture].fetch_add(1, std::memory_order_relaxed);
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR, DWORD) override { return S_OK; }

    HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR) override { return S_OK; }

    HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR) override { return S_OK; }

    HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) override { return S_OK; }

private:
    std::atomic<ULONG> m_refs{1};
    std::atomic<unsigned> m_generation[2]{{0}, {0}};
};
#endif
