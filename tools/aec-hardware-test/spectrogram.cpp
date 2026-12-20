#include "spectrogram.h"

#include <algorithm>
#include <cmath>

#include <QPainter>

#include "timed_aec.h"

namespace aec_test {
namespace {

QColor heat(float f) {
    // Единая шкала: чернильный фон → фиолетовый → красный → тёплый белый.
    return QColor(int(15 + 240 * std::clamp(f * 1.65f - .15f, 0.f, 1.f)),
                  int(11 + 244 * std::clamp(f * 2.2f - 1.2f, 0.f, 1.f)),
                  int(27 + 120 * (1 - std::abs(2 * f - 1)) + 95 * std::max(0.f, 3 * f - 2)));
}

} // namespace

Spectrogram::Spectrogram(QWidget* parent) : QWidget(parent, Qt::Window) {
    setWindowTitle(tr("AEC · спектрограммы эксперимента ВЧ"));
    resize(920, 600);
    setMinimumSize(550, 395);
    reset(4000, 480);
}

void Spectrogram::reset(int startHz, unsigned hop) {
    m_startHz = startHz;
    m_columns = int(8u * Rate / hop);
    m_write = 0; m_next = 0; m_attenuation = {}; m_alignment = {0, 0, true, false};
    QVector<QRgb> colors;
    for (int i = 0; i < 256; ++i) colors.push_back(heat(i / 255.f).rgb());
    for (auto& image : m_image) {
        image = QImage(m_columns, SpectrumBins, QImage::Format_Indexed8);
        image.setColorTable(colors);
        image.fill(0);
    }
    update();
}

void Spectrogram::write(const SpectrumColumn* column) {
    for (unsigned s = 0; s < m_image.size(); ++s)
        for (unsigned k = 0; k < SpectrumBins; ++k)
            m_image[s].scanLine(SpectrumBins - k - 1)[m_write] = column ? column->level[s][k] : 0;
    m_write = (m_write + 1) % m_columns;
}

void Spectrogram::append(const SpectrumColumn& column) {
    if (column.step < m_next) return;
    if (column.step - m_next >= unsigned(m_columns)) {
        for (auto& image : m_image) image.fill(0);
        m_write = int(column.step % unsigned(m_columns));
    } else for (uint64_t gap = m_next; gap < column.step; ++gap) write(nullptr);
    write(&column);
    m_attenuation = column.attenuation; m_next = column.step + 1; m_alignment = column.alignment;
}

void Spectrogram::paintEvent(QPaintEvent*) {
    QPainter painter(this);
    painter.fillRect(rect(), QColor(20, 21, 31));
    painter.setRenderHint(QPainter::SmoothPixmapTransform, false);
    const int left = 60, right = 54, widthPx = width() - left - right - 16;
    const int panel = (height() - 69) / 3, plotHeight = panel - 28;
    const std::array titles{tr("Референс · стерео, совмещён с эхом"), tr("Микрофон после AEC · до ВЧ"),
                            tr("RTLA · фактически поставлено в очередь")};
    const QColor text(212, 219, 234);
    for (unsigned s = 0; s < m_image.size(); ++s) {
        const int y = 22 + int(s) * panel;
        painter.setPen(text);
        painter.drawText(left, y - 5, titles[s]);
        const int tail = m_columns - m_write;
        const int widthTail = widthPx * tail / m_columns;
        painter.drawImage(QRect(left, y, widthTail, plotHeight), m_image[s], QRect(m_write, 0, tail, SpectrumBins));
        if (m_write)
            painter.drawImage(QRect(left + widthTail, y, widthPx - widthTail, plotHeight), m_image[s], QRect(0, 0, m_write, SpectrumBins));

        auto at = [&](double hz) { return y + int(std::round(plotHeight * (1 - hz / (Rate / 2.)))); };
        const double band = (Rate / 2. - m_startHz) / HihatBands;
        for (unsigned i = 0; i < HihatBands; ++i) {
            const int py = at(m_startHz + i * band);
            painter.setPen(i ? QPen(QColor(193, 200, 230, 115), 1, Qt::DotLine) : QPen(QColor(104, 221, 217)));
            painter.drawLine(left, py, left + widthPx, py);
        }
        painter.setPen(text);
        painter.drawText(QRect(0, y - 8, left - 6, 18), Qt::AlignRight, tr("24 кГц"));
        painter.drawText(QRect(0, at(m_startHz) - 8, left - 6, 18), Qt::AlignRight, tr("%1 кГц").arg(m_startHz / 1000., 0, 'g', 3));
        painter.drawText(QRect(0, y + plotHeight - 10, left - 6, 18), Qt::AlignRight, tr("0"));
        for (int x = 0; x <= 8; x += 2) {
            const int px = left + x * widthPx / 8;
            painter.setPen(QColor(255, 255, 255, 50));
            painter.drawLine(px, y, px, y + plotHeight);
            if (s == 2) {
                painter.setPen(text);
                painter.drawText(QRect(px - 25, y + plotHeight + 3, 50, 16), Qt::AlignHCenter, tr("%1 с").arg(x - 8));
            }
        }
        if (!s) {
            for (int j = 0; j < plotHeight; ++j) {
                painter.setPen(heat(1.f - float(j) / plotHeight));
                painter.drawLine(left + widthPx + 12, y + j, left + widthPx + 22, y + j);
            }
            painter.setPen(text);
            painter.drawText(left + widthPx + 27, y + 10, QStringLiteral("0"));
            painter.drawText(left + widthPx + 27, y + plotHeight - 2, QStringLiteral("−100"));
            painter.drawText(left + widthPx + 14, y + plotHeight + 16, QStringLiteral("dBFS"));
        }
    }

    painter.setPen(text);
    const auto& a = m_alignment;
    const auto timing = a.automatic && !a.locked ? tr("Поиск задержки эха · фильтр ждёт")
        : (a.automatic ? tr("Авто · эхо %1 мс · corr %2").arg(a.lagSamples * 1000 / Rate, 0, 'f', 2).arg(a.correlation, 0, 'f', 2)
                       : tr("Ручное эхо · %1 мс").arg(a.lagSamples * 1000 / Rate, 0, 'f', 2));
    painter.drawText(QRect(left, height() - 54, widthPx, 18), Qt::AlignRight | Qt::AlignVCenter, timing);
    painter.drawText(left, height() - 38, tr("Приглушение по полосам, дБ"));
    const int cell = widthPx / HihatBands;
    for (unsigned i = 0; i < HihatBands; ++i) {
        const QRect box(left + int(i) * cell, height() - 30, cell - 3, 22);
        painter.fillRect(box, heat(std::clamp(m_attenuation[i] / 24.f, 0.f, .75f)));
        painter.setPen(Qt::white);
        painter.drawText(box, Qt::AlignCenter, QStringLiteral("%1 · %2").arg(i + 1).arg(m_attenuation[i], 0, 'f', 1));
    }
}

} // namespace aec_test
