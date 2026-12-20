/* Служебный код кадра для измерения вывода Windows. Читаются только центры ячеек,
 * контраст проверяется по двум эталонным ячейкам. Номер 0 зарезервирован. */
#pragma once
#include <QRect>
#include <QtGlobal>
#include <array>

namespace CameraLatency {
constexpr int TagCells = 26, TagCellWidth = 3, TagHeight = 8;
inline QRect tagRect(QSize widget) {
    return {4, widget.height() - TagHeight - 4, TagCells * TagCellWidth, TagHeight};
}

inline quint8 tagCheck(quint16 value) {
    quint8 crc = 0x7d;
    for (int i = 0; i < 16; ++i) {
        const bool flip = ((crc >> 7) ^ (value >> i)) & 1;
        crc = quint8((crc << 1) ^ (flip ? 0x07 : 0));
    }
    return crc;
}

inline bool tagBit(quint16 id, int cell) {
    if (cell < 2) return cell == 1;
    const quint32 bits = quint32(id) | quint32(tagCheck(id)) << 16;
    return (bits >> (cell - 2)) & 1;
}

inline quint16 readTag(const std::array<unsigned, TagCells>& gray) {
    if (gray[0] + 80 > gray[1]) return 0;
    const unsigned half = (gray[0] + gray[1]) / 2;
    quint32 bits = 0;
    for (int i = 2; i < TagCells; ++i) if (gray[i] > half) bits |= 1U << (i - 2);
    const auto id = quint16(bits);
    return tagCheck(id) == (bits >> 16) ? id : 0;
}
}
