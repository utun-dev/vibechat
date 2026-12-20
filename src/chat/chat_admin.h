/*
 * chat_admin.h — передача канального приватного ключа (прав админа) другому узлу
 *
 * Владелец канала (имеющий ed25519_privkey + x25519_privkey) может передать оба ключа
 * выбранному узлу. Передача идёт через сервисный пакет etcp_router с
 * ROUTE_CRYPTO_SIGN | ROUTE_CRYPTO_ENCRYPT: X25519 ECDH + AES-128-CCM и Ed25519-подпись.
 * Получатель сверяет выведенные публичные ключи с уже известными ключами канала,
 * сохраняет оба privkey и собственную подписанную admin-роль одной worker WRITE.
 * После durable commit uasync публикует права/MEMBERS и CHAT_EVT_ADMIN_KEY_RECEIVED.
 * Ошибка SQL/crypto сохраняет прежнюю пару без события успеха; корректный повтор допустим.
 * Исходящая передача читает ключи/допуск одной worker READ, затем повторно проверяет runtime-допуск.
 * Запросы копируют пакет и секреты; stop/rejoin отменяет queued работу и позднюю публикацию.
 * Модуль включается/отключается chat_sync; публичные вызовы/callbacks — в uasync, SQL только в worker.
 */

#ifndef CHAT_ADMIN_H
#define CHAT_ADMIN_H

#define CHAT_ADMIN_KEY_PAYLOAD_SIZE 64 /* Ed25519 seed и X25519 private key по 32 байта. */

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct UTUN_INSTANCE;
struct sqlite3;
struct member_sync_write_context;
struct group_policy_update;
struct chat_msg_submit;

enum chat_admin_member_flag {
    CHAT_ADMIN_VERIFIED = 1, CHAT_ADMIN_SUPERNODE = 2, CHAT_ADMIN_STORAGE = 4
};

/* Снимок формы из победившей ветки. Маски grant/revoke содержат редактируемые права. */
struct chat_admin_member_view {
    uint8_t join[64];
    unsigned rights, grant, revoke, flags, editable_flags;
    int active, can_exclude;
};

/* Прочитать форму для локального пользователя. NOTFOUND до подтверждённого главного журнала CHAT. */
int chat_admin_member_read(struct sqlite3* db, const char* channel, const uint8_t member[32], struct chat_admin_member_view* view);

/* Выполнить admin_action формы в WRITE. Проверяет снимок JOIN, полномочия и прежние значения. */
int chat_admin_member_write(struct sqlite3* db, struct member_sync_write_context* context, const char* channel,
    const uint8_t member[32], const char* nickname, const char* json, const char* action, struct group_policy_update** admission);

/* Читает ADMIN_RIGHT_EDIT_MESSAGE/DELETE_MESSAGE локального участника из победившей ветки. */
int chat_admin_moderation_read(struct sqlite3* db, const char* channel, unsigned* rights);

/* Причина доступности нового сообщения в локальной чат-группе. */
enum chat_post_access {
    CHAT_POST_UNAVAILABLE, CHAT_POST_ALLOWED, CHAT_POST_VERIFIED_ONLY, CHAT_POST_NOT_MEMBER,
    CHAT_POST_JOINING, CHAT_POST_REVIEW, CHAT_POST_DENIED, CHAT_POST_SYNCING, CHAT_POST_CONFLICT
};
/* SQL READ: использует текущий допуск, grant записи и очередь восстановления. Возвращает SQLite-код. */
int chat_admin_post_access_read(struct sqlite3* db, const char* channel, enum chat_post_access* access);

/* Caller WRITE: проверить права, автора и видимую ревизию запроса, затем подписать и применить действие. */
int chat_admin_message_write(struct sqlite3* db, const struct chat_msg_submit* request, const uint8_t actor[32],
    const uint8_t actor_seed[32], uint64_t timestamp, int* journal_changed, int* history_changed);

/* Зарегистрировать ETCP_RT_ID_ADMIN_KEY; 0/-1. inst обязателен, повтор заменяет callback. */
int  chat_admin_init(struct UTUN_INSTANCE* inst);

/* Снять обработчик; NULL допустим, отсутствие регистрации логирует router. */
void chat_admin_destroy(struct UTUN_INSTANCE* inst);

#ifdef __cplusplus
}
#endif
#endif /* CHAT_ADMIN_H */
