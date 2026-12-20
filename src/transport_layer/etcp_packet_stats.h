/* Размеры физических ETCP-кадров в диагностике TX/RX. Ядро хранит два секундных окна,
 * запись и чтение выполняются только в его uasync-потоке. Чтение не сбрасывает счётчики. */
#ifndef ETCP_PACKET_STATS_H
#define ETCP_PACKET_STATS_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum etcp_packet_direction { ETCP_PACKET_TX, ETCP_PACKET_RX, ETCP_PACKET_DIRECTIONS };
enum { ETCP_PACKET_SIZE_STEP = 25, ETCP_PACKET_SIZE_MAX = 1500, ETCP_PACKET_SIZE_BINS = ETCP_PACKET_SIZE_MAX / ETCP_PACKET_SIZE_STEP };

struct etcp_packet_sizes {
    uint64_t bins[ETCP_PACKET_DIRECTIONS][ETCP_PACKET_SIZE_BINS]; /* Последний интервал включает ровно 1500 Б. */
    uint64_t overflow[ETCP_PACKET_DIRECTIONS]; /* Кадры больше 1500 Б. */
};
struct etcp_packet_size_window {
    uint64_t second_plus_one; /* Ноль — слот ещё не использовался. */
    struct etcp_packet_sizes sizes;
};
struct etcp_packet_size_history {
    struct etcp_packet_size_window windows[2]; /* Чередующиеся слоты текущей и предыдущей секунд. */
};

struct ETCP_LINK;
/* Учесть один кадр размера bytes в окне now_us (монотонные мкс). История изначально нулевая. */
void etcp_packet_sizes_add(struct etcp_packet_size_history* history, uint64_t now_us, enum etcp_packet_direction direction, size_t bytes);

/* Скопировать последнюю завершённую секунду перед now_us; если кадров не было, заполнить out нулями. */
void etcp_packet_sizes_snapshot(const struct etcp_packet_size_history* history, uint64_t now_us, struct etcp_packet_sizes* out);

/* Учесть ETCP-кадр в диагностике линка, подключения и секундной гистограмме его ядра. */
void etcp_wire_record(struct ETCP_LINK* link, enum etcp_packet_direction direction, size_t bytes);

#ifdef __cplusplus
}
#endif
#endif
