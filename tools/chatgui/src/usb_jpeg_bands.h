/* Сборка самостоятельных JPEG без декодирования коэффициентов. После jpeg_read_header вызывается open;
 * consume принимает нарастающий вход до EOF, вызывает Output::jpeg для готовых частей и проверяет порядок RST.
 * Индексы и смещения сохраняются при перевыделении входного вектора. */
#pragma once
#include "usb_camera.h"
#include <cstdio>
#include <jpeglib.h>

namespace UsbCamera {
class JpegBands {
public:
    // false: геометрия скана не допускает заданного разбиения. Для целого кадра допускается один JPEG без RST.
    bool open(jpeg_decompress_struct& jpeg, const std::vector<uint8_t>& input, size_t scan,
              const jpeg_compress_struct& defaults, unsigned count, const std::array<int, 3>& boundaries);
    // nullptr при успехе/ожидании данных; иначе причина отмены кадра для лога вызывающего.
    const char* consume(const std::vector<uint8_t>& input, bool eof, Frame frame, const Output::JpegPart& send);
private:
    std::array<int, 4> bottoms{}; // Нижняя граница каждой полосы, включая невыровненный низ кадра.
    std::array<unsigned, 4> intervals{}; // Сколько полных restart-интервалов к каждой внутренней границе.
    std::vector<uint8_t> header, part;
    size_t heightOffset = 0, cursor = 0, start = 0; // SOF.height, позиция поиска маркера, начало оставшихся входных байтов.
    size_t marker = 0; // Первый FF незавершённого маркера, 0 при поиске следующего.
    unsigned count = 0, index = 0, restarts = 0, localRestarts = 0, expected = 0;
    bool ended = false;
    void finish(Frame frame, const Output::JpegPart& send);
};
}
