/* Локальное подтверждение собственных действий, полученных по сети. SQL-решения
 * долговечны и относятся к конкретному Ed25519-ключу. Команды GUI идут через uasync. */
#ifndef UTUN_CHAT_RECOVERY_H
#define UTUN_CHAT_RECOVERY_H

#include <sqlite3.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct UTUN_INSTANCE;
struct member_log_record;
enum { CHAT_REVIEW_REFRESH, CHAT_REVIEW_CONFIRM, CHAT_REVIEW_REJECT, CHAT_REVIEW_KEEP_KEY };
struct chat_review_request {
    struct UTUN_INSTANCE* inst;
    char channel[65];        /* Канал и границы показанной страницы для решения. */
    uint64_t first, last;
    int action;
};

/* В WRITE удаления сохранить номер и хеш локальной цепочки до каскада. При JOIN (joining=1)
 * запретить подпись даже при отсутствии старой цепочки до первой сверки CHAT_LOG. Возвращает код SQLite. */
int chat_recovery_checkpoint(sqlite3* db, const char* channel, int joining);

/* После обработки своего хвоста в WRITE сверки снять запрет только при совпадении контрольного блока.
 * status — разрешение записи после COMMIT. Возвращает 1, если пора показать диалог, 0 при успехе, <0 при ошибке SQLite. */
int chat_recovery_checked(sqlite3* db, const char* channel, int* status);

/* Проверенное доказательство нарушения цепочки участника. Для своего ключа сохранить запрет и запрос решения.
 * Возвращает 1 для нового конфликта, 0 если решение не нужно, <0 при ошибке SQLite. */
int chat_recovery_conflict(sqlite3* db, const char* channel, const uint8_t member[32], uint64_t seq);

/* В том же WRITE, что и принятый сетевой блок. 1 — записано для проверки, 0 — чужой или уже известный блок, <0 — SQLite. */
int chat_recovery_note(sqlite3* db, const struct member_log_record* block);

/* Запрет подписи до сверки и подтверждения, при конфликте либо компрометации. Возвращает код SQLite. */
int chat_recovery_write_allowed(sqlite3* db, const char* channel, const uint8_t member[32]);

/* Проверка при запуске: SQLITE_AUTH для заблокированного ключа. */
int chat_recovery_check_key(sqlite3* db, const uint8_t member[32]);

/* Uasync: отправить снимок после commit. Команда принимает выделенный через u_malloc запрос. */
void chat_recovery_publish(struct UTUN_INSTANCE* inst);
void chat_recovery_trampoline(void* request);

#ifdef __cplusplus
}
#endif
#endif
