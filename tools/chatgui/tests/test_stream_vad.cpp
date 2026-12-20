#include "../src/stream_compressor_vad.h"
#include "silero_vad.h"

#include <cassert>

namespace {
std::atomic<float> probability{0.75f};
std::atomic<unsigned> calls{0};
std::atomic<bool> blocked{false};

template<class Ready> void waitFor(Ready ready) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (!ready()) {
        assert(std::chrono::steady_clock::now() < deadline);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

void check(unsigned frames, unsigned channels) {
    StreamCompressorVad detector(1, "test");
    const std::array<int16_t, 1920> pcm{};
    auto block = [&] {
        for (unsigned i = 0; i < 960; i += frames) detector.submit(pcm.data(), frames, channels);
    };
    auto is = [&](int percent, bool speech) {
        const auto reading = detector.reading(60, 50);
        return reading && reading->percent == percent && reading->speech == speech;
    };

    probability = 0.75f;
    block();
    assert(!detector.reading(60, 50));
    block(); waitFor([&] { return is(75, true); });
    probability = 0.55f;
    block();
    // Промежуточный блок 40–60 мс не завершает окно. Дать worker его прочитать,
    // как при подаче с микрофона, чтобы не создать искусственное отставание.
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    block(); waitFor([&] { return is(55, true); });
    probability = 0.20f;
    block(); waitFor([&] { return is(20, false); });
    probability = 0.55f;
    block(); block(); waitFor([&] { return is(55, false); });

    detector.reset();
    assert(!detector.reading(60, 50));
    blocked = true;
    const auto before = calls.load();
    block(); block();
    waitFor([&] { return calls.load() > before; });
    for (unsigned i = 0; i < 5; ++i) block(); // Модель зависла, submit и reading не ждут.
    assert(!detector.reading(60, 50)); // Старый результат не переживает reset/переполнение.
    blocked = false; blocked.notify_all();
}
}

extern "C" silero_vad_t* __wrap_silero_vad_create_default() { return reinterpret_cast<silero_vad_t*>(1); }
extern "C" void __wrap_silero_vad_destroy(silero_vad_t*) {}
extern "C" void __wrap_silero_vad_reset(silero_vad_t*) {}
extern "C" int __wrap_silero_vad_process(silero_vad_t*, const float*, float* result) {
    ++calls;
    blocked.wait(true);
    *result = probability.load();
    return 0;
}

int main() {
    check(960, 2);
    check(60, 2);
    check(480, 1);
}
