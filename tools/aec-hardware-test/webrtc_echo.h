/* Обёртка WebRTC APM для параметров стенда. Один DSP-поток подаёт согласованные
 * 10-мс блоки @48 кГц, stereo s16 render и mono s16 capture. */
#pragma once

#include <memory>
#include <optional>

#include "mumble_echo.h"

namespace aec_test {

struct WebRtcEchoStats {
    std::optional<int> delayMs;
    std::optional<double> erlDb, erleDb;
};

class WebRtcEcho {
public:
    explicit WebRtcEcho(bool agc);
    ~WebRtcEcho();
    WebRtcEcho(const WebRtcEcho&) = delete;
    WebRtcEcho& operator=(const WebRtcEcho&) = delete;

    static bool available(); // false для сборки без скачиваемого APM.
    // Измеренный сдвиг PCM AEC3+NS на 48 кГц у закреплённой версии 2.1.
    // Нужен для совмещения сухого сигнала/референса; не задержка, которую оценивает AEC3.
    static constexpr unsigned captureDelayFrames() { return 718; }
    bool valid() const;
    bool reset(); // Сброс AEC3 и постобработки при разрыве PCM.
    // stereo содержит 2*MumbleFrame отсчётов, clean вмещает MumbleFrame.
    // Обрабатывает текущий блок захвата после передачи его референса в APM.
    bool process(const MumbleMicFrame& mic, const int16_t* stereo, int16_t* clean);
    WebRtcEchoStats stats() const;

private:
    struct Impl;
    std::unique_ptr<Impl> m;
};

} // namespace aec_test
