/* Low Latency до общего микшера. Worker публикует управление готовым декодером,
 * один аудиопоток вызывает render; состояние часов забирают через read под lock плеера.
 * Перед уничтожением декодера вызвать retire из управляющего потока. */
#pragma once
#include "pcm_underrun.h"
#include "stream_mix_reserve.h"
#include "stream_audio_reserve_history.h"
#include "stream_mix_timing.h"
#include "../../../src/stream/stream_playback_audio.h"
#include <atomic>

class StreamMixedAudio {
public:
    explicit StreamMixedAudio(PcmUnderrun::Mode mode = PcmUnderrun::Mode::PaulStretch) : m_gap(mode) {}
    struct Control {
        stream_playback_audio* sound = nullptr; // Ссылка защищена retire до выхода из текущего render.
        uint64_t session = 0, device = 0, route = 0; // Поколение декодера и привязанного к нему устройства.
        int64_t edge = -1, fed = -1; // Индексированная граница и PTS последнего принятого пакета, мкс.
        unsigned targetMs = 0, floor = 0;
        bool play = false, initialRefill = false, ended = false, finished = false;
        int64_t holdUs = 0; // Дополнительный запас, который нельзя расходовать при ускорении.
    };
    struct Gap {
        uint64_t count = 0, missing = 0; // Эпизоды и полная длина всех подмен, включая продолжение.
        PcmUnderrun::Stats fill{};
        int64_t at = 0, callbackUs = 0, edge = -1, pts = -1, targetUs = 0;
        int64_t minimumFrames = 0; // Минимум после выдачи кванта с поправкой на текущую задержку.
        unsigned protectedFrames = 0; // Сколько кадров нужно сохранить сверх кванта.
        unsigned request = 0, media = 0, before = 0, after = 0, demand = 0;
    };
    struct Status {
        StreamMixTiming device{};
        uint64_t route = 0;
        uint64_t session = 0, played = 0, end = UINT64_MAX;
        uint64_t missed = 0; // Пропуски устройства или разрывы часов ЦАП в кадрах, с начала поколения.
        int64_t dacAt = 0, lead = 0, pts = -1;
        unsigned safety = 0, dropped = 0, historyFrames = 0; // Допустимое сокращение PCM по истории у курсора записи.
        bool refill = false, resync = false;
        Gap gap{};
    };
    struct Render : stream_playback_audio_render {
        uint64_t missedBefore = 0; // Аппаратно потерянные кадры до этого блока после начала воспроизведения.
        bool gapAfterMedia = false; // Недобор PCM внутри блока, не начальное накопление и не EOF.
    };

    // Управляющая сторона, сериализована lock плеера. Последнее состояние заменяет предыдущее.
    void publish(const Control& control) { m_control.put(control); }

    void retire(); // Отзывает указатель и дожидается только уже начатого кванта.
    bool read(Status& status); // Забирает свежие часы и накопительные счётчики, если они изменились.

    // Обработка обычного плеера под его lock. Один consumer, взаимоисключающе с render.
    void resetGap() { m_gap.reset(); }
    PcmUnderrun::Stats bufferedStats() const { return m_gap.stats(); }
    int buffered(stream_playback_audio* audio, int16_t* pcm, unsigned frames, bool expect, stream_playback_audio_render& result);

    // Один consumer. Добавляет до 960 stereo frames к out; возвращает метку первого отмеченного PCM.
    Render render(float* out, unsigned frames, const StreamMixTiming& device, uint64_t route, int64_t now, float volume);

private:
    Render renderPcm(const Control& control, int16_t* pcm, unsigned frames, int64_t now, int64_t callbackGap);
    void noteLocalGap(const StreamMixTiming& device, int64_t now);

    // Три слота SPSC: writer, reader и обменный слот. Ни одна сторона не ждёт другую.
    template<class T> struct Latest {
        T slots_[3]{};
        unsigned writer = 0, reader = 2;
        std::atomic<unsigned> middle{1};
        static constexpr unsigned dirty = 4;
        void put(const T& value) {
            slots_[writer] = value;
            writer = middle.exchange(writer | dirty) & ~dirty;
        }

        bool update() {
            if (!(middle.load() & dirty)) return false;
            reader = middle.exchange(reader) & ~dirty;
            return true;
        }

        const T& get() const { return slots_[reader]; }
    };
    Latest<Control> m_control;
    Latest<Status> m_status;
    std::atomic<uint64_t> m_pass{0}; // Нечётное значение — render может использовать прежний указатель.
    Status m_rt{}; // Ниже только consumer.
    StreamAudioReserveHistory m_history;
    uint64_t m_frameStart = 0;
    bool m_waitFresh = false; // После полного списания просроченного пакета до первого нового PCM сверяемся только с PTS.
    uint64_t m_expired = 0; // Просроченный PCM этого эфира, включая время тишины в ожидании свежих пакетов.
    int64_t m_callbackAt = 0, m_localGapAt = 0;
    unsigned m_localGaps = 0, m_targetMs = 0;
    PcmUnderrun m_gap; // Единственное место подмены PCM в этом источнике.
    stream_mix_reserve::Edge m_edge; // Только запуск, остановка и аппаратное восстановление.
    float m_volume = 0;
};
