/* Управляемый conn_mgr для стендов без сетевого ядра. Событие UP приходит через
 * uasync, закрытие реального handle отменяет отложенный callback. Для ручной
 * подачи события установить cm_hold до запуска операции, затем вызвать cm_emit. */
#ifndef MEDIA_CM_FIXTURE_H
#define MEDIA_CM_FIXTURE_H
#include "../src/utun_instance.h"
#include "../lib/mem.h"
#include "../src/routing_layer/conn_mgr.h"
#include "../src/routing_layer/conn_mgr_priv.h"
/* В изолированных тестах получателя вторая сторона сразу согласна на всю маску.
 * Тесты потерь и перестановок передают GRANTED через настоящий обработчик. */
#include "../src/media_delivery/media_download.h"
static int cm_raw_reservation;
static int cm_grant(struct UTUN_INSTANCE* inst, uint64_t group, const uint8_t peer[32], const uint8_t* data, size_t len) {
    if (cm_raw_reservation || len != MEDIA_BLOCK_REQ_SIZE || data[0] != MEDIA_SUBCMD_RESERVE) return 0;
    struct media_pkt_block_req grant;
    memcpy(&grant,data,len);
    grant.subcmd = MEDIA_SUBCMD_GRANTED;
    memcpy(grant.slot,grant.transfer_id,16);
    media_download_granted(inst,group,peer,&grant);
    return 1;
}
static int cm_hold, cm_fail;
static struct CONN_MGR_HANDLE* cm_last;
static unsigned cm_opens;

static void cm_emit(struct CONN_MGR_HANDLE* h, enum conn_mgr_event event) {
    h->cb(h,h->ed,h->group_id,event,h->cb_arg);
}

static void cm_up(void* arg) {
    struct CONN_MGR_HANDLE* h = arg;
    h->deliver_up_token = NULL;
    cm_emit(h,CONN_EVENT_UP);
}

int __wrap_conn_mgr_open(struct UTUN_INSTANCE* inst, uint64_t group, const uint8_t peer[32], conn_mgr_cb_t cb, void* arg,
                         struct CONN_MGR_HANDLE** out) {
    *out = NULL;
    if (cm_fail) return -1;
    struct CONN_MGR_HANDLE* h = u_calloc(1,sizeof(*h));
    if (!h) return -1;
    h->ua = inst->ua; h->group_id = group; h->cb = cb; h->cb_arg = arg;
    memcpy(h->ed,peer,32);
    if (!cm_hold && !(h->deliver_up_token = uasync_call_soon(h->ua,h,cm_up))) { u_free(h); return -1; }
    cm_opens++;
    cm_last = *out = h;
    return 0;
}
#endif
