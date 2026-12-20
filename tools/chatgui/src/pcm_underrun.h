/* Локальная подмена недостающего стерео PCM 48 кГц. Один экземпляр на дорожку.
 * Создать до подключения, уничтожить после отключения. Только consumer вызывает методы.
 * Компонент не двигает часы, не меняет очередь и не выбирает темп воспроизведения. */
#pragma once

#include <cstdint>
#include <memory>

class PcmUnderrun {
public:
    enum class Mode { Silence, PaulStretch };
    struct Stats {
        uint64_t mirror = 0, stretch = 0, silence = 0; // Принятые кадры по способу заполнения, включая склейку.
        uint64_t episodes = 0, late = 0; // Число провалов и опозданий фонового расчёта до полного затухания.
        uint64_t missing() const { return mirror + stretch + silence; }
    };

    // fade — длительность спуска к нулю и склейки при возврате, в кадрах.
    explicit PcmUnderrun(Mode mode = Mode::Silence, unsigned fade = 48);
    ~PcmUnderrun();
    void reset(bool newSession = false); // Отменить подмену без ожидания FFT. В новом сеансе также обнулить статистику.
    bool active() const { return offset != 0; }
    const Stats& stats() const { return totals; }

    // Push: склеить сэмпл настоящего PCM в исходных единицах s16, затем учесть принятый исходный PCM.
    float media(int16_t value, unsigned frame, unsigned channel) const;
    void commitMedia(const int16_t* pcm, unsigned frames);

    // Push: подготовить максимум frames локальных кадров в stereo float [-1,1]. Возвращает длину порции.
    // quantum — период выдачи. commitLocal учитывает принятый префикс, повторное чтение необязательно.
    unsigned peekLocal(float* out, unsigned frames, unsigned quantum);
    void commitLocal(const float* out, unsigned frames);

    // Pull: учесть и сгладить настоящий PCM, заполнить только недостающий суффикс до frames.
    void render(int16_t* pcm, unsigned real, unsigned frames, unsigned quantum);
    // Вариант для кольца float. Каждый вызов добавляет к миксу либо реальные кадры, либо локальные.
    void mixMedia(float* out, const float* pcm, unsigned frames);
    void mixLocal(float* out, unsigned frames);

private:
    struct Async;
    std::unique_ptr<Async> async; // Только в режиме PaulStretch. Снимки не ссылаются на FIFO источника.
    const unsigned fade;
    Stats totals{};
    float last[2]{}, from[2]{}; // Последний выданный кадр и начало текущего перехода в нормированных единицах.
    float fall[2]{}; // Отдельно от from: неподтверждённая запись подмены не прерывает подъём PCM.
    unsigned offset = 0, rise = 0, mirror = 0; // Состояние до следующего подтверждения.
    unsigned dspAt = 0, fadeAt = 0; // Позиции переходов в пределах текущего недобора.
    bool pending = false; // Включая подготовленный, но ещё не принятый блок.
    float blend(float value, unsigned frame, unsigned channel) const;
    void resume(unsigned frames);
};
