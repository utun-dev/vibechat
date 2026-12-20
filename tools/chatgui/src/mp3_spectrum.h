/* Спектр MP3 в двух октавах и верхнем диапазоне 3–15 кГц. DSP принимает PCM 48 кГц вне аудиопотока. */
#pragma once

#include "../../cgathui_common/mp3/mp3_spectrum_tap.h"
#include <QWidget>
#include <functional>
#include <memory>

class Mp3Spectrum {
public:
    static constexpr int HighZone = 2, Zones = HighZone + 1, BarsPerZone = 12;
    inline static constexpr std::array<int, HighZone> FirstNote{28, 60}; // MIDI: E1, C4.
    inline static constexpr auto FftSize = Mp3SpectrumTap::Sizes;
    using Levels = std::array<float, Zones * BarsPerZone>; // 0..1 по фиксированной шкале дБ.
    struct FrequencyRange {
        double low, high; // Левая и правая границы столбика в Гц.
    };

    Mp3Spectrum();
    ~Mp3Spectrum();
    static double noteFrequency(int midi); // Центральная частота MIDI-ноты, A4 = 440 Гц.
    static FrequencyRange frequencyRange(int zone, int bar); // Границы для 0 <= zone < Zones и 0 <= bar < BarsPerZone.

    // Интерполировать соседние FFT-окна в момент window.frame, переиспользуя результаты внутри поколения.
    void analyze(const Mp3SpectrumTap::Window& window, Levels& levels);

    // Уровни для экрана. В басу и середине вычитается утечка из явно выделяющегося столбика в соседние ноты.
    void display(const Mp3SpectrumTap::Window& window, Levels& levels);
    void fadeDisplay(Levels& levels, double elapsedMs); // Когда PCM больше не поступает, погасить текущий кадр по времени GUI.

private:
    void analyzeWindow(const Mp3SpectrumTap::Window& window, Levels& levels, bool compensate);
    struct State;
    std::unique_ptr<State> m;
};

class Mp3SpectrumWidget final : public QWidget {
    Q_OBJECT
public:
    using ReadWindow = std::function<Mp3SpectrumTap::Status(int64_t, Mp3SpectrumTap::Window&)>;
    // Один виджет на tap. read копирует PCM под блокировкой владельца, tap и read живут до закрытия окна.
    Mp3SpectrumWidget(Mp3SpectrumTap& tap, ReadWindow read, QWidget* parent);
    ~Mp3SpectrumWidget() override;

protected:
    void showEvent(QShowEvent*) override;
    void hideEvent(QHideEvent*) override;
    void paintEvent(QPaintEvent*) override;
    bool event(QEvent*) override;

private:
    void refresh();
    struct State;
    std::unique_ptr<State> m;
};
