/* События профилирования чата. В диагностической сборке UTUN_CHAT_PROFILE
 * CHAT_PROFILE(category, "event key=value", ...) пишет время BOOTTIME в мкс,
 * сопоставимое с Android elapsedRealtimeNanos. Без флага аргументы не вычисляются.
 * Не передавать ссылки приглашений, текст сообщений, пути и секреты. */
#ifndef UTUN_CHAT_TIMING_H
#define UTUN_CHAT_TIMING_H
#include <stdint.h>

/* Вернуть hex UUID вложения, записав строку в буфер вызывающего. */
static inline const char* chat_profile_uuid(const uint8_t id[16], char out[33]) {
    const char* hex = "0123456789abcdef";
    for (unsigned i = 0; i < 16; i++) {
        out[i * 2] = hex[id[i] >> 4];
        out[i * 2 + 1] = hex[id[i] & 15];
    }
    out[32] = 0;
    return out;
}
#define PROFILE_UUID(id) chat_profile_uuid(id, (char[33]){0})
#ifdef UTUN_CHAT_PROFILE
#include "debug_config.h"
#include "u_async.h"
#define CHAT_PROFILE(category, fmt, ...) \
    DEBUG_INFO(category, "CHATPROF t=%llu " fmt, (unsigned long long)get_time_us(), ##__VA_ARGS__)
#else
#define CHAT_PROFILE(...) ((void)0)
#endif
#endif
