#include "usb_jpeg_bands.h"
#include <algorithm>
#include <cstring>
#include <numeric>

namespace UsbCamera {
namespace {
// UVC допускает отсутствие DHT. Добавляем только отсутствующие стандартные таблицы.
void appendTable(std::vector<uint8_t>& header, unsigned selector, const JHUFF_TBL& table) {
    unsigned symbols = 0;
    for (unsigned i = 1; i <= 16; ++i) symbols += table.bits[i];
    const unsigned size = 19 + symbols;
    header.insert(header.end(), {0xff, 0xc4, uint8_t(size >> 8), uint8_t(size), uint8_t(selector)});
    header.insert(header.end(), table.bits + 1, table.bits + 17);
    header.insert(header.end(), table.huffval, table.huffval + symbols);
}
}

bool JpegBands::open(jpeg_decompress_struct& jpeg, const std::vector<uint8_t>& input, size_t scan,
                     const jpeg_compress_struct& defaults, unsigned parts, const std::array<int, 3>& boundaries) {
    if (!parts || parts > bottoms.size() || scan > input.size() || jpeg.data_precision != 8 || jpeg.num_components != 3
        || jpeg.comps_in_scan != jpeg.num_components || jpeg.arith_code || jpeg.progressive_mode) return false;
    unsigned hSampling = 1, vSampling = 1;
    for (int i = 0; i < jpeg.num_components; ++i) {
        hSampling = std::max(hSampling, unsigned(jpeg.comp_info[i].h_samp_factor));
        vSampling = std::max(vSampling, unsigned(jpeg.comp_info[i].v_samp_factor));
    }
    const unsigned rows = DCTSIZE * vSampling;
    const unsigned columns = (jpeg.image_width + DCTSIZE * hSampling - 1) / (DCTSIZE * hSampling);
    const unsigned dri = jpeg.restart_interval;
    count = parts; index = restarts = localRestarts = 0; ended = false; start = cursor = scan; marker = 0;
    // Для целого кадра выбираем ближайший к середине RST между полными MCU-строками и оставляем хотя бы 32 строки с каждой стороны.
    if (parts == 1 && dri) {
        const unsigned step = std::lcm(rows * (dri / std::gcd(columns, dri)), 16u);
        const unsigned split = (jpeg.image_height / 2 + step / 2 - 1) / step * step;
        if (split >= 32 && split + 32 <= jpeg.image_height) { count = 2; bottoms[0] = int(split); }
    }
    for (unsigned i = 0; i + 1 < count; ++i) {
        const int y = parts == 1 ? bottoms[i] : boundaries[i];
        if (y <= (i ? bottoms[i - 1] : 0) || unsigned(y) >= jpeg.image_height || y % rows || !dri || (y / rows * columns) % dri)
            return false;
        bottoms[i] = y; intervals[i] = y / rows * columns / dri;
    }
    bottoms[count - 1] = int(jpeg.image_height);
    expected = dri ? (columns * ((jpeg.image_height + rows - 1) / rows) - 1) / dri : 0;
    heightOffset = 0;
    size_t sos = 0;
    // libjpeg уже принял заголовок; сохраняем APP/COM/DQT и пользовательские DHT байт в байт.
    for (size_t i = 2; i < scan;) {
        if (input[i++] != 0xff) return false;
        while (i < scan && input[i] == 0xff) ++i;
        if (scan - i < 3) return false;
        const unsigned tag = input[i++], size = unsigned(input[i]) * 256 + input[i + 1];
        if (size < 2 || size > scan - i) return false;
        if (tag == 0xc0) heightOffset = i + 3;
        if (tag == 0xda) sos = i - 2;
        i += size;
    }
    if (!heightOffset || !sos || heightOffset + 2 > sos) return false;
    header.assign(input.begin(), input.begin() + sos);
    for (unsigned i = 0; i < 2; ++i) {
        if (!jpeg.dc_huff_tbl_ptrs[i]) appendTable(header, i, *defaults.dc_huff_tbl_ptrs[i]);
        if (!jpeg.ac_huff_tbl_ptrs[i]) appendTable(header, 16 + i, *defaults.ac_huff_tbl_ptrs[i]);
    }
    header.insert(header.end(), input.begin() + sos, input.begin() + scan);
    part = header;
    return true;
}

void JpegBands::finish(Frame frame, const Output::JpegPart& send) {
    const int top = index ? bottoms[index - 1] : 0;
    const int height = bottoms[index++] - top;
    part[heightOffset] = uint8_t(height >> 8); part[heightOffset + 1] = uint8_t(height);
    part.insert(part.end(), {0xff, 0xd9});
    send(frame, top, height, std::move(part));
    if (index < count) part = header;
    localRestarts = 0;
}

const char* JpegBands::consume(const std::vector<uint8_t>& input, bool eof, Frame frame, const Output::JpegPart& send) {
    while (!ended && cursor < input.size()) {
        if (!marker) {
            const auto* found = static_cast<const uint8_t*>(std::memchr(input.data() + cursor, 0xff, input.size() - cursor));
            if (!found) { cursor = input.size(); break; }
            marker = size_t(found - input.data()); cursor = marker + 1;
        }
        while (cursor < input.size() && input[cursor] == 0xff) ++cursor;
        if (cursor == input.size()) break;
        const unsigned tag = input[cursor++];
        if (!tag) { marker = 0; continue; } // Экранированный FF — часть сжатых данных.
        part.insert(part.end(), input.begin() + start, input.begin() + marker);
        marker = 0; start = cursor;
        if (tag == 0xd9) {
            if (index + 1 != count || restarts != expected) return "JPEG EOI before all restart intervals";
            ended = true;
        } else {
            if (tag != 0xd0 + restarts % 8 || restarts == expected) return "unexpected JPEG restart marker";
            ++restarts;
            if (index + 1 < count && restarts == intervals[index]) finish(frame, send);
            else { part.insert(part.end(), {0xff, uint8_t(0xd0 + localRestarts % 8)}); ++localRestarts; }
        }
    }
    if (eof) {
        if (!ended) return "UVC EOF before JPEG EOI";
        finish(frame, send);
    }
    return nullptr;
}
}
