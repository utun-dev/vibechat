/* Текущее состояние административного журнала. Права проверяются на ветке,
 * которую применяет SQL-owner. Опубликованный снимок строится после COMMIT. */
#ifndef UTUN_ADMIN_STATE_H
#define UTUN_ADMIN_STATE_H
#include "admin_log.h"

#define ADMIN_LEAVE_WIRE_SIZE (ADMIN_LOG_HEADER_SIZE + 139u + ADMIN_LOG_SIGNATURE_SIZE)

enum admin_right {
    ADMIN_RIGHT_INVITE = 1u << 0,
    ADMIN_RIGHT_EXCLUDE = 1u << 1,
    ADMIN_RIGHT_VERIFY = 1u << 2,
    ADMIN_RIGHT_INFRASTRUCTURE = 1u << 3,
    ADMIN_RIGHT_ADD_ADMIN = 1u << 4,
    ADMIN_RIGHT_REMOVE_ADMIN = 1u << 5,
    ADMIN_RIGHT_EDIT_MESSAGE = 1u << 6,
    ADMIN_RIGHT_DELETE_MESSAGE = 1u << 7,
    ADMIN_RIGHT_ALL = (1u << 8) - 1
};

enum admin_policy_flag {
    ADMIN_POLICY_VERIFIED_INVITE = 1u << 0,
    ADMIN_POLICY_VERIFIED_WRITE = 1u << 1,
    ADMIN_POLICY_EDIT_OWN = 1u << 2,
    ADMIN_POLICY_DELETE_OWN = 1u << 3,
    ADMIN_POLICY_CONTENT = ADMIN_POLICY_VERIFIED_WRITE | ADMIN_POLICY_EDIT_OWN | ADMIN_POLICY_DELETE_OWN,
    ADMIN_POLICY_ALL = (1u << 4) - 1
};
enum admin_chat_right {
    ADMIN_CHAT_WRITE = 1,
    ADMIN_CHAT_EDIT = 2,
    ADMIN_CHAT_DELETE = 4
};

struct admin_member_state {
    uint8_t join[64]; /* admin_sig текущего user_join, включая вступление создателя. */
    unsigned owner_rights, delegated_rights, denied;
    int active, verified, supernode, storage, banned;
    uint64_t invalid_from; /* Первый недействительный личный блок при доказанном нарушении. */
};

/* Согласие вступающего на одну попытку у конкретного пригласившего. */
struct admin_join_consent {
    uint64_t attempt;
    uint8_t signature[64];
};

/* Подписать согласие ключом вступающего. Возвращает код SQLite. */
int admin_join_consent_sign(const uint8_t group[32], const uint8_t inviter[32], const uint8_t guest[32],
    const uint8_t guest_seed[32], struct admin_join_consent* consent);

/* Проверить согласие для точной группы, пары участников и попытки. Возвращает код SQLite. */
int admin_join_consent_verify(const uint8_t group[32], const uint8_t inviter[32], const uint8_t guest[32],
    const struct admin_join_consent* consent);

/* Записать новое вступление в открытой WRITE. Повтор действующей попытки возвращает ту же запись и changed=0. */
int admin_state_join_write(sqlite3* db, const uint8_t group[32], const uint8_t inviter[32], const uint8_t inviter_seed[32],
    const uint8_t guest[32], const struct admin_join_consent* consent, uint64_t timestamp, struct admin_log_head* join, int* changed);

/* Прочитать запись действующего вступления для точной попытки. SQLITE_AUTH при отсутствии, замене или исключении. */
int admin_state_join_read(sqlite3* db, const uint8_t group[32], const uint8_t inviter[32], const uint8_t guest[32],
    uint64_t attempt, struct admin_log_head* join);

/* Право действующего участника приглашать на текущей ветке. SQLITE_AUTH при отказе. */
int admin_state_invite_read(sqlite3* db, const uint8_t group[32], const uint8_t member[32]);

/* Изменить право приглашать подписью ключа группы в открытой WRITE. changed=0 при прежнем значении. */
int admin_state_invite_write(sqlite3* db, const uint8_t group[32], const uint8_t seed[32], const uint8_t member[32],
    uint64_t timestamp, int enabled, int* changed);

/* Подписать выход из текущего user_join на позиции личной цепочки внутри снимка caller. */
int admin_state_leave_sign(sqlite3* db, const uint8_t group[32], const uint8_t member[32], const uint8_t seed[32],
    uint64_t timestamp, uint8_t wire[ADMIN_LEAVE_WIRE_SIZE]);

/* Сохранить исходный self-leave в WRITE либо перенести его подпись на текущую голову.
 * origin подтверждён транспортом. По ранее сохранённой исходной подписи changed=0. */
int admin_state_leave_write(sqlite3* db, const uint8_t group[32], const uint8_t origin[32], const uint8_t signer[32],
    const uint8_t seed[32], uint64_t timestamp, const uint8_t wire[ADMIN_LEAVE_WIRE_SIZE], int* changed);

/* Прочитать состояние по полному Ed25519. Отсутствующая запись даёт нулевое состояние. */
int admin_state_member(sqlite3* db, const uint8_t group[32], const uint8_t subject[32], struct admin_member_state* out);

/* Маска прав личного ключа с учётом допуска и отзыва ключом группы. */
unsigned admin_state_member_rights(const struct admin_member_state* member);

/* Прочитать флаги подтверждённой группы. До genesis возвращает SQLITE_NOTFOUND. */
int admin_state_policy(sqlite3* db, const uint8_t group[32], unsigned* flags);

/* Сохранить полный набор флагов CHAT, подписью ключа группы в WRITE.
 * Изменение прав на личные действия включает точные границы затронутых авторов одной транзакцией.
 * changed=0 при прежних флагах. Возвращает SQLite-код. */
int admin_state_policy_write(sqlite3* db, const uint8_t group[32], const uint8_t seed[32],
    uint64_t timestamp, unsigned flags, int* changed);
struct member_log_head;
/* Закрыть указанный JOIN после cutoff. Подписывает ключ группы или уполномоченного участника, caller WRITE. */
int admin_state_exclude_write(sqlite3* db, const uint8_t group[32], const uint8_t signer[32], const uint8_t seed[32],
    const uint8_t member[32], uint64_t timestamp, const uint8_t join[64], const struct member_log_head* cutoff, int* changed);

/* Опубликовать одно сохранённое доказательство личной подписью допущенного свидетеля в WRITE.
 * channel получает изменённую группу или пустую строку. Возвращает SQLite-код. */
int admin_state_publish_pending_proof(sqlite3* db, const uint8_t signer[32], const uint8_t seed[32], uint64_t timestamp, char channel[65]);

/* Выдать или отозвать права в главном журнале. Маски не пересекаются, caller WRITE. */
int admin_state_rights_write(sqlite3* db, const uint8_t group[32], const uint8_t signer[32], const uint8_t seed[32],
    const uint8_t member[32], uint64_t timestamp, unsigned grant, unsigned revoke, int* changed);

/* Изменить свойства участника подписью уполномоченного ключа в открытой WRITE. Значение -1 оставляет свойство прежним.
 * При смене права записи подписывает точную границу личного журнала. changed сообщает об изменении. SQLite-код. */
int admin_state_chat_member_flags_write(sqlite3* db, const uint8_t group[32], const uint8_t signer[32], const uint8_t seed[32], const uint8_t member[32],
    uint64_t timestamp, int verified, int supernode, int storage, int* changed);

/* Текущее право CHAT. Возвращает SQLite-код, SQLITE_AUTH при отсутствии права или якоря. */
int admin_state_chat_grant(sqlite3* db, const char* channel, const uint8_t member[32], unsigned right, uint8_t grant[32]);

/* Право на сохранённое действие. 1/0, 2 — ожидается точный личный блок, <0 — ошибка SQLite. */
int admin_state_chat_authorized(sqlite3* db, const char* channel, const uint8_t member[32], unsigned right, uint64_t seq,
    const uint8_t grant[32]);

/* Добавить правку (text) или удаление (text=NULL) в главном журнале. Caller WRITE, author/id берутся из проверенного сообщения. */
int admin_state_moderation_write(sqlite3* db, const uint8_t group[32], const uint8_t signer[32], const uint8_t seed[32],
    uint64_t timestamp, const uint8_t author[32], const uint8_t message[32], const char* text, int* changed);

/* Модерация существующего сообщения. action=0 при отсутствии, text освобождается sqlite3_free. */
int admin_state_moderation(sqlite3* db, const char* channel, const uint8_t author[32], const uint8_t message[32],
    int* action, uint8_t signature[64], char** text);

/* Проверить и применить ветку вместе с проекцией. Контракт транзакции как у admin_log_update. */
int admin_state_update(sqlite3* db, const uint8_t group[32], uint64_t common_seq,
    const struct admin_log_frame* frames, size_t count, int* changed);

/* Обработать очередь после применения победившей ветки в той же WRITE. Неактивный signer оставляет очередь. */
int admin_state_replay(sqlite3* db, const uint8_t group[32], const uint8_t signer[32], const uint8_t seed[32],
    uint64_t timestamp, int* appended);

/* Создать первую запись группы в открытой WRITE. initial содержит уже проверенное описание.
 * join_sig — подпись создателя над удостоверением JOIN.
 * initial_policy — выбранные флаги CHAT; NULL оставляет тело без поля политики. */
int admin_state_create(sqlite3* db, const uint8_t group[32], const uint8_t group_seed[32], const uint8_t founder[32],
    const uint8_t join_sig[64], uint64_t timestamp, const char* initial, const unsigned* initial_policy);

#endif
