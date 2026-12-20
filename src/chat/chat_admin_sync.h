/* Сверка административного журнала через защищённый router CHAT.
 * Все вызовы выполняются в uasync, работа со снимками и запись идут через SQL-owner. */
#ifndef UTUN_CHAT_ADMIN_SYNC_H
#define UTUN_CHAT_ADMIN_SYNC_H

#include <stdint.h>
#include <stddef.h>

struct UTUN_INSTANCE;
struct chat_join_path;

typedef void (*chat_admin_join_done_fn)(void* arg, const char* channel, int sqlite_code);

/* Зарегистрировать сервис в контексте общих групп. Возвращает 0 или -1. */
int chat_admin_sync_init(struct UTUN_INSTANCE* inst);

/* Снять регистрацию и отменить незавершённые проходы. */
void chat_admin_sync_destroy(struct UTUN_INSTANCE* inst);

/* Начать один проход с допущенным пиром на готовом маршруте группы. */
void chat_admin_sync_peer_ready(struct UTUN_INSTANCE* inst, uint64_t group, const uint8_t peer[32]);

/* Отбросить неподтверждённый хвост при потере маршрута или допуска. */
void chat_admin_sync_peer_down(struct UTUN_INSTANCE* inst, uint64_t group, const uint8_t peer[32]);

/* После успешного COMMIT предложить READY-пирам сверить свои головы. */
void chat_admin_sync_changed(struct UTUN_INSTANCE* inst, uint64_t group);

/* Первая сверка через E2E JOIN. attempt — попытка, для которой был записан user_join.
 * done вызывается один раз для принятой сверки. Отмена по path снимает callback. */
int chat_admin_sync_join_start(struct UTUN_INSTANCE* inst, uint64_t group, const struct chat_join_path* path,
    uint64_t attempt, chat_admin_join_done_fn done, void* arg);

void chat_admin_sync_join_cancel(struct UTUN_INSTANCE* inst, const struct chat_join_path* path);

/* Принять кадр расшифрованного сквозного JOIN. На проводе group[32], attempt:u64BE, кадр журнала. */
void chat_admin_sync_join_receive(struct UTUN_INSTANCE* inst, const struct chat_join_path* path, const uint8_t* data, size_t size);

#endif
