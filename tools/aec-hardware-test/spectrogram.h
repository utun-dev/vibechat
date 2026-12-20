/* Живые спектрограммы стенда. Все изображения и отрисовка принадлежат Qt-потоку. */
#pragma once

#include <QImage>
#include <QWidget>

#include "hihat_filter.h"

namespace aec_test {

class Spectrogram : public QWidget {
public:
    explicit Spectrogram(QWidget* parent);
    void reset(int startHz, unsigned hop);
    void append(const SpectrumColumn& column); // update() вызывается один раз после пачки колонок.

protected:
    void paintEvent(QPaintEvent*) override;

private:
    void write(const SpectrumColumn* column);
    std::array<QImage, 3> m_image;
    std::array<float, HihatBands> m_attenuation{};
    int m_write = 0, m_columns = 0, m_startHz = 4000;
    uint64_t m_next = 0;
    HihatAlignmentStatus m_alignment{0, 0, true, false};
};

} // namespace aec_test
