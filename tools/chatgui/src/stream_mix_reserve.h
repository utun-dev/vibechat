/* Запас PCM трансляции перед общим микшером. Декодер сразу складывает в FIFO столько полученного звука,
 * сколько помещается. Микшер берёт очередной квант, как только наступил его срок. Ждать заполнения всех 80 мс не нужно.
 * На Windows/Realtek при настройках 0–20 мс в замерах пустел FIFO декодера. При 40 мс два прогона по 14 с прошли
 * без такого недобора. Подготовка вперёд страхует от паузы декодера, пока есть полученные пакеты.
 * Догону оставляем рабочий минимум и в истории PCM. На повторе одной 14-секундной подачи с паузами до 22 мс
 * число недоборов при 0/10 мс снизилось с 59/55 до 3/2. Ровная подача прошла без недоборов в обоих режимах.
 * Для старта и догона считаем заданную задержку воспроизведения. Очередь устройства учитываем в ней один раз. */
#pragma once
#include "audio_path.h"
#include "stream_mix_timing.h"
#include "../../../src/stream/stream_playback_audio.h"
#include <algorithm>
#include <cstdint>

namespace stream_mix_reserve {
// Рабочая граница для прямого устройства. Два кванта оставляют время для пополнения при крупном запросе.
inline unsigned hardwareFloor(StreamMixOutput output, unsigned quantum) {
    return std::max(output == StreamMixOutput::Alsa ? StreamMixBuffer::DefaultReserve : 192u, 2 * quantum);
}

// Порог готового PCM Low Latency. ALSA читает часть пакета, округление 144 до 180 здесь исказило бы цель догона.
inline unsigned liveFloor(StreamMixOutput output, unsigned quantum, unsigned packet, unsigned safety) {
    if (!quantum || !packet) return 0;
    const auto requested = audio_path::reserve();
    if (output == StreamMixOutput::Alsa) return std::max({packet, requested, hardwareFloor(output, quantum) + safety});
    // WaveRT: сохраняем проверенный порог старта. Короткий недобор не включает повторное накопление.
    const unsigned base = output == StreamMixOutput::WaveRt ? hardwareFloor(output, quantum) : std::max(packet == 960 ? 1920u : 1536u, 2 * quantum);
    return (std::max(base + safety, requested) + packet - 1) / packet * packet;
}

inline unsigned pcmFrames(unsigned selectedMs, unsigned floor, int64_t deviceUs) {
    const int64_t us = std::max<int64_t>(0, int64_t(selectedMs) * 1000 - std::max<int64_t>(0, deviceUs));
    return std::max(floor, (unsigned)((us * 48 + 999) / 1000));
}

// Сколько уже полученного звука декодировать вперёд. Старт, refill и догон используют свою цель playoutFrames.
inline unsigned prepareLimit(unsigned playoutFrames) { return std::max(80u * 48, playoutFrames); }

// При отставании после паузы или снижения цели декодируем уже полученный звук до границы кольца.
// Иначе полное окно 80 мс выглядит как нехватка PCM после снятия всего 80 мс минус рабочий минимум
// за 2 с истории. Не сужаем окно при колебаниях края, пока не догнали обычный запас.
// Предел не участвует в решениях о старте, пополнении и темпе. При смене сессии сбросить через {}.
struct Preparation {
    unsigned selected = 0, previous = 0, held = 0; // Предыдущая цель, штатный предел и временно разрешённый предел в кадрах.

    // lag — отставание сыгранного PTS от эфира, lead — часть в устройстве вне normal (оба в мкс).
    unsigned update(unsigned goal, unsigned normal, int64_t lag, int64_t lead = 0) {
        if (goal != selected) held = goal < selected && previous > normal ? previous : 0;
        selected = goal;
        previous = normal;
        const int64_t availableUs = std::max<int64_t>(0, lag) - std::max<int64_t>(0, lead);
        if (availableUs <= int64_t(normal) * 1000 / 48) held = 0;
        else {
            const auto backlog = std::min<int64_t>(availableUs, STREAM_PLAYBACK_DIRECT_FRAMES * 1000 / 48);
            held = std::max(held, unsigned((backlog * 48 + 999) / 1000));
        }
        return std::max(held, normal);
    }
};

/* Не гадаем по live edge, что PCM уже декодирован. При EOF выдаём короткий остаток. */
inline bool canResume(unsigned frames, unsigned goal, int64_t reserveUs, int64_t targetUs, bool ended) {
    return ended || (frames >= goal && reserveUs >= targetUs);
}

/* Один спад и один подъём 5 мс. Спад начинается с последнего реального отсчёта, история не повторяется. */
struct Edge {
    static constexpr unsigned ramp = 240;
    float last[2]{}, fade[2]{};
    unsigned age = ramp, duration = ramp, nextRamp = ramp;
    bool media = false;
    // Устройство уже проиграло разрыв. Устаревший последний отсчёт нельзя подмешивать в новый участок.
    void resumeFromSilence(unsigned frames) { *this = {}; nextRamp = std::clamp(frames, 2u, ramp); }

    void add(float* out, const int16_t* in, unsigned count, unsigned frames, float volume) {
        for (unsigned i = 0; i < frames; ++i) {
            const bool available = i < count;
            if (available != media) {
                media = available; age = 0; duration = nextRamp; nextRamp = ramp;
                fade[0] = last[0]; fade[1] = last[1];
            }
            const float t = float(age) / (duration - 1);
            for (unsigned ch = 0; ch < 2; ++ch) {
                const float source = available ? in[2 * i + ch] * volume : 0.0f;
                last[ch] = age < duration ? fade[ch] + t * (source - fade[ch]) : source;
                out[2 * i + ch] += last[ch];
            }
            if (age < duration) ++age;
        }
    }
};
}
