/* Измерительный APK: после успешного UDP sendto ищет начало stream DATA в незашифрованной копии
 * того же задания. Для сопоставления с AVC берутся только полные заголовки начала одного кадра,
 * отправленные прямо источником. Лог содержит эпоху, peer, PTS и CLOCK_MONOTONIC в мкс. */
#pragma once
#include "../../src/stream/stream_wire.h"
#include "../../src/transport_layer/etcp_api.h"
#include <android/log.h>
#include <time.h>

static void probe_udp_sent(const struct packet_job *job) {
    struct timespec sent;
    clock_gettime(CLOCK_MONOTONIC, &sent);
    const size_t path_size = 1 + SC_PUBKEY_SIZE;
    const size_t headers = STREAM_WIRE_HEADER + path_size + STREAM_DATA_HEAD_SIZE + STREAM_FRAME_TIMING_SIZE;
    for (size_t i = 0; i + headers <= job->input_size; i++) {
        const uint8_t *p = job->input + i;
        if (p[0] != ETCP_ID_STREAM || p[1] != STREAM_WIRE_VERSION || p[2] != STREAM_CMD_DATA ||
            p[STREAM_WIRE_HEADER] != 1 || memcmp(p + 36, p + STREAM_WIRE_HEADER + 1, SC_PUBKEY_SIZE)) continue;
        const uint8_t *t = p + headers - STREAM_FRAME_TIMING_SIZE;
        if (t[44] != 3 || stream_read_be(t + 36, 4) != 1 || memcmp(t, t + 8, 8)) continue;
        __android_log_print(ANDROID_LOG_DEBUG, "camera-udp", "epoch=%llx peer=%llx frame=%llu pts=%llu sub=%u sendUs=%llu",
            (unsigned long long)stream_read_be(p + 68, 8), (unsigned long long)job->event.tag.peer_id,
            (unsigned long long)stream_read_be(t, 8), (unsigned long long)stream_read_be(t + 16, 8), p[3],
            (unsigned long long)sent.tv_sec * 1000000 + sent.tv_nsec / 1000);
    }
}
