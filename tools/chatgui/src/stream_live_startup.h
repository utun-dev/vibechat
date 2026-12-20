/* Прогрев live: проверяем очередь последнего DATA-хопа, скорость декодирования и готовность звука.
 * Все замеры одного запуска под общим Playback::lock. Время и PTS в микросекундах. */
#pragma once
#include "../../../src/stream/stream_media_buffer.h"

// Сетка сравнивает только декодеры с измеренным отставанием. Вес — эвристика выбора
// между ними, а не предположение о совместном использовании аппаратного блока.
struct StreamStartupLoad {
    uint64_t cost = 0; // Пиксели кадра с поправкой на кодек. Ноль у здоровой или уже играющей плитки.
    unsigned windows = 0; // Одно окно позволяет дождаться проверки более тяжёлой плитки, два — остановить её.

    static StreamStartupLoad from(const stream_media_format& format, unsigned slowWindows) {
        if (!slowWindows) return {};
        const auto codec = format.video_codec;
        const unsigned weight = codec == STREAM_MEDIA_H264 ? 1 : codec == STREAM_MEDIA_H266 ? 4 : codec == STREAM_MEDIA_AV1 ? 3 : 2;
        return {uint64_t(format.width) * format.height * weight, slowWindows};
    }

    // При равном весе предпочтение подтверждённой перегрузке. При полном равенстве сохраняем порядок сетки.
    bool heavierThan(StreamStartupLoad other) const {
        return cost > other.cost || (cost == other.cost && windows > other.windows);
    }
};

struct StreamStartupDecode {
    static constexpr int64_t windowUs = 1000000, minLagUs = 100000;
    int64_t since = -1, firstPts = -1, firstLag = 0; // Начало окна по готовому кадру, его PTS и отставание.
    int64_t work = 0; // Занятость декодера без ожидания входных данных и свободного слота.
    unsigned frames = 0, slowWindows = 0; // Кадры в текущем окне и последовательные подтверждения.

    // Видеопоток вызывает один раз на готовый кадр, независимо от количества полос.
    void frame(int64_t busyUs) { work += busyUs; ++frames; }

    struct Sample {
        int64_t elapsed, busy, ptsAdvance, lagBefore, lag; // Интервал замера, работа и изменение позиции.
        unsigned count; // Число межкадровых интервалов для расчёта частоты по PTS и по часам.
    };

    // Reader после проверки сети и звука. true — готов секундный отчёт, slowWindows == 2 — остановить запуск.
    bool observe(int64_t readyAt, int64_t pts, int64_t cutoff, Sample& sample) {
        const auto lag = cutoff - pts;
        if (lag <= minLagUs) { *this = {}; return false; }
        if (!frames) return false;
        const auto elapsed = readyAt - since;
        if (since >= 0 && elapsed < windowUs) return false;
        const bool measured = since >= 0 && pts > firstPts;
        if (measured) {
            sample = {elapsed, work, pts - firstPts, firstLag, lag, frames};
            // Допускаем 10 мс дрожания границы за секунду. При разборе накопленной сетевой
            // очереди PTS может расти быстрее реального времени даже при растущем отставании.
            const bool slow = work * 10 >= elapsed * 9 && lag + 10000 >= firstLag && sample.ptsAdvance <= elapsed + 10000;
            slowWindows = slow ? slowWindows + 1 : 0;
        } else slowWindows = 0;
        since = readyAt; firstPts = pts; firstLag = lag;
        work = 0; frames = 0;
        return measured;
    }
};

struct StreamLiveStartup {
    static constexpr unsigned maxSenderFrames = STREAM_STARTUP_MAX_SENDER_FRAMES;
    static constexpr int64_t audioWaitUs = 500000;
    stream_startup_queue hop{};
    uint64_t sinceMs = 0;
    bool seenSmall = false;
    int64_t audioDeadline = -1; // От готовности видео к старту, не сбрасывается при повторном audio seek.
    int64_t reportAt = -1;      // Периодическое объяснение, какой буфер ещё не готов.
    StreamStartupDecode decode; // Новое окно при смене формата, ветвей CPU/GPU или числа полос.

    bool audioTimedOut(int64_t now, bool videoReady) {
        if (videoReady && audioDeadline < 0) audioDeadline = now + audioWaitUs;
        return audioDeadline >= 0 && now >= audioDeadline;
    }

    bool sameHop(const stream_startup_queue& sample) const {
        return sample.handle == hop.handle && sample.peer_epoch == hop.peer_epoch && sample.local_epoch == hop.local_epoch
            && stream_address_equal(sample.peer, hop.peer);
    }

    // Потеря свежести и рост очереди не снимают отметку. Другой DATA handle не наследует её.
    bool observe(const stream_startup_queue& sample) {
        if (!sample.handle) return false;
        if (!sameHop(sample)) { hop = sample; seenSmall = false; }
        if (sample.known && sample.sampled_ms >= sinceMs && sample.frames <= maxSenderFrames) seenSmall = true;
        return seenSmall;
    }

    bool observe(const stream_startup_delivery& delivery) {
        if (delivery.single.handle || hop.handle) return observe(delivery.single);
        if (delivery.drained_ms && delivery.drained_ms >= sinceMs) seenSmall = true;
        return seenSmall;
    }

    // Следующий известный кадр за границей доказывает, что выбран последний пригодный.
    static bool atCutoff(int64_t decoded, int64_t cutoff, int64_t indexed, int64_t next, bool inDecode) {
        return !inDecode && decoded >= 0 && decoded <= cutoff &&
            (decoded == cutoff || decoded >= indexed || next > cutoff);
    }
};
