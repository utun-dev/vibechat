/* Сборка постраничного хвоста административного журнала. Контекст принадлежит
 * одному проходу сверки и содержимое проверяется в worker перед публикацией. */
#ifndef UTUN_ADMIN_LOG_RECEIVE_H
#define UTUN_ADMIN_LOG_RECEIVE_H
#include "admin_log.h"

struct admin_log_receive;

/* Зафиксировать две границы загрузки. Одинаковые головы обозначают пустой хвост. */
int admin_log_receive_begin(const uint8_t group[32], const struct admin_log_head* base, const struct admin_log_head* tip,
    struct admin_log_receive** out);

/* Принять следующую страницу. При ошибке отбросить проход. next задаёт следующий запрос. */
int admin_log_receive_page(struct admin_log_receive* receive, const uint8_t* page, size_t size, struct admin_log_cursor* next);

/* Применить полностью полученный хвост в открытой WRITE. Изменившаяся локальная база даёт SQLITE_BUSY. */
int admin_log_receive_commit(sqlite3* db, struct admin_log_receive* receive, int* changed);

/* В открытой WRITE принять хвост, подтверждающий действующее вступление точной попытки.
 * expected — номер и подпись user_join из ответа пригласившего. При отказе хвост откатывается. */
int admin_log_receive_join(sqlite3* db, struct admin_log_receive* receive, const uint8_t inviter[32], const uint8_t guest[32],
    uint64_t attempt, const struct admin_log_head* expected, int* changed);

void admin_log_receive_free(struct admin_log_receive* receive);

#endif
