#include "spectrogram.h"

#include <QApplication>
#include <QPainter>

using namespace aec_test;

int main(int argc, char** argv) {
    QApplication app(argc, argv);
    Spectrogram display(nullptr);
    display.resize(600, 450);
    display.reset(4000, 480);
    auto render = [&] {
        QImage canvas(display.size(), QImage::Format_RGB32);
        QPainter painter(&canvas);
        display.render(&painter);
        painter.end();
        return canvas;
    };
    const auto empty = render();
    SpectrumColumn col;
    col.alignment.automatic = true;
    col.attenuation[2] = 9;
    for (unsigned bus = 0; bus < col.level.size(); ++bus) col.level[bus].fill(uint8_t(100 + 50 * bus));
    for (unsigned i = 0; i < 50; ++i) { col.step = i; display.append(col); }
    const auto bright = render();
    if (empty == bright) return 1;
    // Прыжок больше длины истории должен очистить старые колонки.
    col.step = 1800;
    for (auto& level : col.level) level.fill(0);
    col.attenuation = {};
    display.append(col);
    if (empty != render()) return 2;
    display.reset(6500, 240);
    const auto shortHop = render();
    if (empty == shortHop) return 3;
    return 0;
}
