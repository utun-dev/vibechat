/* CPU-инференс LocalVQE v1.3 в одном DSP-потоке. Мост преобразует native PCM
 * 48 кГц / 10 мс в 16 кГц / 16 мс и обратно без изменения такта RTLA. */
#pragma once

#include <memory>

#include "mumble_echo.h"

namespace aec_test {

struct LocalVqeStats {
    uint64_t hops = 0;
    double lastMs = 0, maxMs = 0;
};

class LocalVqeEcho {
public:
    explicit LocalVqeEcho(const char* modelPath);
    ~LocalVqeEcho();
    LocalVqeEcho(const LocalVqeEcho&) = delete;
    LocalVqeEcho& operator=(const LocalVqeEcho&) = delete;

    static bool available();
    // Модель выдаёт предыдущий 256-семпловый hop, FIFO добавляет 48 мс для неизменного такта.
    static constexpr unsigned captureDelayFrames() { return 768 + 2304; }
    bool valid() const;
    bool reset();
    // stereo содержит 2*MumbleFrame отсчётов. Стереовоспроизведение не меняется.
    bool process(const MumbleMicFrame& mic, const int16_t* stereo, int16_t* clean);
    LocalVqeStats stats() const;

private:
    struct Impl;
    std::unique_ptr<Impl> m;
};

} // namespace aec_test
