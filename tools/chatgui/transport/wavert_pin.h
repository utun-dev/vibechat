/* Отображённое кольцо одного Windows KS WaveRT pin. Вызовы принадлежат диспетчеру. */
#pragma once
#ifdef _WIN32

#include "../../../lib/platform_compat.h"
#include <climits>
#include <cstdint>
#include <string>

enum class WaveRtOpenFailure;

class WaveRtPin {
public:
    // Разрешает выбранный MMDevice или default в точный KS pin и отображает два пакета stereo/48 kHz.
    WaveRtPin() = default;
    ~WaveRtPin();
    WaveRtPin(const WaveRtPin&) = delete;
    WaveRtPin& operator=(const WaveRtPin&) = delete;
    // failure — необязательный результат для выбора сообщения при fallback.
    bool open(const std::wstring& endpoint, bool capture, unsigned period, WaveRtOpenFailure* failure = nullptr, bool cyclic = false);
    void close();
    bool run();

    HANDLE event() const { return m_event; }

    unsigned frames() const { return m_frames; }

    unsigned ringFrames() const { return m_ringFrames; }

    unsigned fifoFrames() const { return m_frameBytes ? m_fifoBytes / m_frameBytes : 0; }

    bool cyclic() const { return m_cyclic; }

    bool packetCount(uint32_t& packet) const;
    bool readPacket(uint32_t& packet, int64_t& qpc, bool& more) const;
    bool position(unsigned& audio, unsigned& transfer) const; // Позиции внутри кольца в кадрах.

    // Циклический вывод. Сверяет регистр со свойством KS на движущемся pin, затем читает его без системного вызова.
    bool renderPosition(unsigned& play, unsigned& transfer);

    // При недостоверном регистре возвращает true один раз и переключает этот pin на позиции KS.
    bool disablePositionRegister(const char* reason);
    bool submit(uint32_t packet, const int16_t* pcm); // memcpy/конверсия и публикация записи, если её поддерживает pin.
    void writeRange(uint64_t first, unsigned frames, const int16_t* pcm); // Проверенный диспетчером диапазон. nullptr записывает нули.
    void read(unsigned half, int16_t* pcm) const;
    void readRange(unsigned first, unsigned count, int16_t* pcm) const; // Непрерывный участок, границы проверяет WaveRtCaptureDrain.
    uint64_t tail(unsigned half) const; // Последний стереокадр половины для первоначальной привязки legacy capture.

    const std::wstring& adapter() const { return m_adapter; }

    bool testedFastAdapter() const;
private:
    void mapPositionRegister();
    bool state(unsigned state);
    void barrier() const;
    HANDLE m_pin = nullptr, m_event = nullptr;
    unsigned char* m_ring = nullptr;
    const volatile ULONG* m_positionRegister = nullptr; // Отображение принадлежит pin до close.
    unsigned m_probePlay = UINT_MAX; // Первая совпавшая позиция KS, ждём подтверждения на другом кадре.
    bool m_registerVerified = false;
    unsigned m_frames = 0, m_ringFrames = 0, m_frameBytes = 0, m_fifoBytes = 0;
    std::wstring m_adapter; // Часть KS ID до GUID интерфейса, общая для входа и выхода одного адаптера.
    bool m_capture = false, m_barrier = false, m_packetCount = false, m_submit = false, m_registered = false, m_running = false;
    bool m_cyclic = false;
};

// Возвращает полный выбранный MMDevice ID. Вызывается с инициализированным COM.
std::wstring wavert_endpoint(const wchar_t* id, bool capture);
#endif
