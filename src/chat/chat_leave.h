/* Выход из CHAT-группы. Подписанный self-leave хранится в SQLite до подтверждения
 * действующего участника. Запрос и ответ идут по аутентифицированному прямому ETCP. */
#ifndef UTUN_CHAT_LEAVE_H
#define UTUN_CHAT_LEAVE_H
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct UTUN_INSTANCE;
struct ETCP_CONN;

enum chat_leave_status { CHAT_LEAVE_PENDING = 1, CHAT_LEAVE_CONFIRMED, CHAT_LEAVE_ERROR };
struct chat_leave_request { struct UTUN_INSTANCE* inst; char channel[65]; };

/* Запустить восстановление очереди, 0/-1. Остановить таймеры и транспорт при stop. */
int chat_leave_init(struct UTUN_INSTANCE* inst);
void chat_leave_destroy(struct UTUN_INSTANCE* inst);

/* Uasync: запросить выход. Результат приходит через CHAT_EVT_GROUP_LEAVE. */
void chat_leave_submit(struct UTUN_INSTANCE* inst, const char* channel);

/* Владеет запросом, выделенным u_malloc/u_calloc. */
void chat_leave_trampoline(void* request);

/* Принять запрос выхода или подтверждение по authenticated ETCP. Буфер заимствован. */
void chat_leave_receive(struct ETCP_CONN* conn, const uint8_t group[32], uint8_t type, const uint8_t* wire, size_t size);

#ifdef __cplusplus
}
#endif
#endif
