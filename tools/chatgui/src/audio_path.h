/* Общие регуляторы звукового тракта desktop. GUI публикует по одному значению,
 * каждый обработчик читает его без блокировок перед следующим блоком PCM. */
#pragma once
#include <atomic>
#include <algorithm>

namespace audio_path {
struct Control {
    const char* key; // Ключ ui_state.
    int initial, low, high;
    std::atomic<int> value{initial};
    int get() const { return value.load(std::memory_order_relaxed); }
    void set(int v) { value.store(std::clamp(v, low, high), std::memory_order_relaxed); }
};

inline Control queue{"stream_pcm_reserve_ms", 3, 0, 80}; // Нижняя граница PCM только для трансляции.
inline Control lc3{"stream_lc3_kbps", 256, 256, 384};
inline constexpr int streamOpusRates[] = {64, 96, 128, 160, 192, 256};
inline Control streamOpus{"stream_opus_kbps", 128, 64, 256};
inline Control gain{"mic_live_gain_db", 20, 1, 60}, rise{"mic_live_rise", 2, 1, 100};
#ifdef _WIN32
inline Control dma{"wavert_target_frames", 96, 96, 288};
#else
inline Control dma{"alsa_target_frames", 120, 96, 288};
#endif
inline unsigned reserve() { return unsigned(queue.get()) * 48; }

// Минимум и максимум заполнения перед вычиткой либо после записи полного кванта, в кадрах устройства.
struct QueueRange {
    int low = -1, high = -1; // До появления двух измерений диапазона нет.
    bool valid() const { return low >= 0 && high >= low; }
    int spread() const { return valid() ? high - low : 0; }
};

// Снимок драйвера на GUI-потоке. Нулевые размеры и отрицательное заполнение — данных нет.
struct Device {
    const char* name = nullptr; // Статическая метка backend.
    unsigned ring = 0, period = 0; // Ёмкость и аппаратный период в кадрах устройства.
    unsigned chunk = 0, rate = 48000; // Последняя порция PCM 48 кГц, частота устройства.
    int queued = -1; // Кадры в кольце прямого вывода.
    unsigned target = 0; // Текущая цель прямого вывода с учётом адаптации.
    unsigned pollFrames = 0; // Шаг таймера в кадрах, если он независим от аппаратного периода.
    QueueRange jitter{}; // Колебания заполнения ALSA за последние 2 с, только для активного прямого устройства.
};
}
