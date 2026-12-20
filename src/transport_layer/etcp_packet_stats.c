#include "etcp_packet_stats.h"
#include "etcp.h"
#include "../utun_instance.h"
#include "../../lib/debug_config.h"
#include "../../lib/u_async.h"
#include <string.h>

void etcp_packet_sizes_add(struct etcp_packet_size_history* history, uint64_t now_us, enum etcp_packet_direction direction, size_t bytes) {
    if ((unsigned)direction >= ETCP_PACKET_DIRECTIONS) {
        DEBUG_ERROR(DEBUG_CATEGORY_ETCP, "packet sizes: invalid direction=%d bytes=%zu", direction, bytes); return;
    }
    uint64_t second = now_us / 1000000;
    struct etcp_packet_size_window* window = &history->windows[second % 2];
    if (window->second_plus_one != second + 1) {
        memset(&window->sizes, 0, sizeof(window->sizes)); window->second_plus_one = second + 1;
    }
    if (bytes > ETCP_PACKET_SIZE_MAX) window->sizes.overflow[direction]++;
    else {
        size_t bin = bytes == ETCP_PACKET_SIZE_MAX ? ETCP_PACKET_SIZE_BINS - 1 : bytes / ETCP_PACKET_SIZE_STEP;
        window->sizes.bins[direction][bin]++;
    }
}

void etcp_packet_sizes_snapshot(const struct etcp_packet_size_history* history, uint64_t now_us, struct etcp_packet_sizes* out) {
    uint64_t second = now_us / 1000000;
    if (second) {
        const struct etcp_packet_size_window* window = &history->windows[(second - 1) % 2];
        if (window->second_plus_one == second) { *out = window->sizes; return; }
    }
    memset(out, 0, sizeof(*out));
}

void etcp_wire_record(struct ETCP_LINK* link, enum etcp_packet_direction direction, size_t bytes) {
    struct ETCP_CONN* conn = link->etcp;
    if (direction == ETCP_PACKET_TX) {
        link->diagnostic_wire_tx_bytes += bytes; conn->diagnostic_wire_tx_bytes += bytes;
    } else if (direction == ETCP_PACKET_RX) {
        link->diagnostic_wire_rx_bytes += bytes; conn->diagnostic_wire_rx_bytes += bytes;
    } else { DEBUG_ERROR(DEBUG_CATEGORY_ETCP, "wire stats: invalid direction=%d bytes=%zu", direction, bytes); return; }
    etcp_packet_sizes_add(&conn->instance->packet_size_history, get_time_us(), direction, bytes);
}
