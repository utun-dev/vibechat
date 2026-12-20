/* Спектр речи рации, один экземпляр на аудиодвижок. GUI выбирает приём или передачу и читает уровни
 * из updateLevels() по таймеру видимой панели. Аудиопотоки только передают копию PCM в ограниченную очередь.
 * До уничтожения остановить оба источника. Пропуски не склеиваются с предыдущим окном FFT. */
#pragma once

#include <array>
#include <cstdint>
#include <memory>

class RadioSpectrum {
public:
    static constexpr int Rate = 48000, Window = 1920, Hop = Window * 3 / 10; // 40 мс и ровно 12 мс между окнами.
    static constexpr int Bars = 35, LowHz = 100, HighHz = 8000; // Диапазон речи, высокие полосы шире низких.
    using Levels = std::array<float, Bars>; // От низких частот к высоким, диапазон высоты 0..1.

    RadioSpectrum(); // План FFT и буферы выделяются в GUI один раз.
    ~RadioSpectrum();
    static int64_t nowUs(); // Монотонные микросекунды для push() и updateLevels().

    void watch(bool visible); // GUI: парные вызовы при показе и скрытии каждого индикатора, включая уничтожение.
    void setTransmitting(bool tx); // GUI: при смене направления начинаем с пустого окна.
    void reset(); // GUI: инвалидирует очередь и сбрасывает огибающие, не останавливая производителей.
    bool accepts(bool tx) const; // Любой поток: есть видимая панель и совпадает направление.

    /* RX или TX: заимствованный interleaved S16, 1..960 кадров по 1 или 2 канала.
     * Без ожиданий, выделения памяти, логов и FFT. При переполнении пропуск учитывается в GUI. */
    void push(bool tx, const int16_t* pcm, unsigned frames, int channels, int64_t now);
    const Levels& updateLevels(int64_t now); // GUI: обработать накопившиеся окна, при отсутствии звука плавно погасить индикатор.
    uint64_t windows() const; // GUI: число полных FFT-окон с момента последнего сброса.
private:
    struct Impl;
    std::unique_ptr<Impl> m; // Включает очередь и рабочую память KissFFT. Время жизни совпадает с аудиодвижком.
};
