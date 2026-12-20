// CRC-32 IEEE, отражённый полином 0xEDB88320.
#include "crc32.h"

// В строке k — вклад байта, после которого идут k нулевых байтов. Для каждого бита
// известен его вклад. XOR всех подмножеств даёт таблицу 0..255 при компиляции.
#define CRC2(x,a) ((x)), ((x) ^ (a))
#define CRC4(x,a,b) CRC2(x,a), CRC2((x)^(b),a)
#define CRC8(x,a,b,c) CRC4(x,a,b), CRC4((x)^(c),a,b)
#define CRC16(x,a,b,c,d) CRC8(x,a,b,c), CRC8((x)^(d),a,b,c)
#define CRC32_VALUES(x,a,b,c,d,e) CRC16(x,a,b,c,d), CRC16((x)^(e),a,b,c,d)
#define CRC64_VALUES(x,a,b,c,d,e,f) CRC32_VALUES(x,a,b,c,d,e), CRC32_VALUES((x)^(f),a,b,c,d,e)
#define CRC128_VALUES(x,a,b,c,d,e,f,g) CRC64_VALUES(x,a,b,c,d,e,f), CRC64_VALUES((x)^(g),a,b,c,d,e,f)
#define CRC_ROW(a,b,c,d,e,f,g,h) {CRC128_VALUES(0,a,b,c,d,e,f,g), CRC128_VALUES(h,a,b,c,d,e,f,g)}

static const uint32_t crc_table[4][256] = {
    CRC_ROW(0x77073096u, 0xee0e612cu, 0x076dc419u, 0x0edb8832u, 0x1db71064u, 0x3b6e20c8u, 0x76dc4190u, 0xedb88320u),
    CRC_ROW(0x191b3141u, 0x32366282u, 0x646cc504u, 0xc8d98a08u, 0x4ac21251u, 0x958424a2u, 0xf0794f05u, 0x3b83984bu),
    CRC_ROW(0x01c26a37u, 0x0384d46eu, 0x0709a8dcu, 0x0e1351b8u, 0x1c26a370u, 0x384d46e0u, 0x709a8dc0u, 0xe1351b80u),
    CRC_ROW(0xb8bc6765u, 0xaa09c88bu, 0x8f629757u, 0xc5b428efu, 0x5019579fu, 0xa032af3eu, 0x9b14583du, 0xed59b63bu),
};

void crc32_init(void) {}

// Читаем по байтам, чтобы результат не зависел от выравнивания и порядка байтов процессора.
uint32_t crc32_calc_ex(const uint8_t *data, size_t len, uint32_t state) {
    if (!data) return state;
    while (len >= 4) {
        state = crc_table[3][(uint8_t)(state ^ data[0])] ^ crc_table[2][(uint8_t)((state >> 8) ^ data[1])] ^
                crc_table[1][(uint8_t)((state >> 16) ^ data[2])] ^ crc_table[0][(state >> 24) ^ data[3]];
        data += 4;
        len -= 4;
    }
    for (size_t i = 0; i < len; i++) state = (state >> 8) ^ crc_table[0][(uint8_t)(state ^ data[i])];
    return state;
}

uint32_t crc32_calc(const uint8_t *data, size_t len) {
    return data && len ? ~crc32_calc_ex(data, len, UINT32_MAX) : UINT32_MAX;
}

uint32_t crc32_update(uint32_t crc, const uint8_t *data, size_t len) {
    return crc32_calc_ex(data, len, crc);
}
