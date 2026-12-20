/* Адресные пробы для выдачи приглашения через участника в LAN получателя.
 * Только uasync. Использует подписанные адреса допущенных узлов, не меняет состояние BGP. */
#ifndef CHAT_INVITE_LAN_H
#define CHAT_INVITE_LAN_H

#include "invite_link.h"

struct invite_lan;
struct TOPO_GROUP;
struct UTUN_INSTANCE;
struct invite_node {
    uint8_t ed[32];  /* Ed25519 допущенного участника */
    int usable;      /* Есть адрес подключения с ненулевым портом */
    int direct;      /* Есть ADDR_TYPE_DIRECT */
    int priority;    /* Общий приоритет, 0 исключает узел из автоподбора */
};

/* Завершение после возврата start. ed/addr заимствованы до возврата callback, оба NULL при отсутствии ответа. */
typedef void (*invite_lan_done_fn)(void* arg, const uint8_t ed[32], const struct InviteAddr* addr, uint32_t ifindex);

/* Проверить кандидатов из nodes[count] через интерфейсы обнаружения recipient. Аргументы копируются кроме arg.
 * NULL — нет проб, callback не будет. Иначе handle до callback либо cancel. */
struct invite_lan* invite_lan_start(struct TOPO_GROUP* group, const uint8_t recipient[32], const struct invite_node* nodes,
    size_t count, invite_lan_done_fn done, void* arg);

/* Отменить пробы без callback и освободить handle. NULL допустим. */
void invite_lan_cancel(struct invite_lan* lan);

/* Проверить, что получатель ещё виден на ifindex в сети адреса посредника. */
int invite_lan_present(struct UTUN_INSTANCE* inst, const uint8_t recipient[32], uint32_t ifindex, const struct InviteAddr* addr);
#endif
