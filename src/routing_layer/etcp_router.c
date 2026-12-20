// etcp_router.c — Сервисный слой маршрутизации поверх ETCP
// Упрощённый TCP: восстановление порядка (recv_q), дедупликация, ретрансмиты (inflight_q)
// ACK: встречные DATA несут rx_seq, отдельный таймер ограничивает время ожидания ответа.
// Inflight контроль через send_q: при переполнении — очередь + retry-таймер, без дропов
// Подпись/шифрование — в route_crypto.c (encode при отправке, decode до изменения состояния приёма)
//
// Поток сервисной кодограммы:
//   in -> {send_q} -> {inflight_q / etcp_send} -> ... -> {incoming_q} -> {recv_q} -> сервис
//   ack возвращается по обратному пути; (pause) — backpressure при заполнении очередей.


/*
           /----- ack                                          ack <-- id
           |(pause)                                                     |
in ---> {Q} -> [src, etcp] --> ... --> [dst,etcp] -> {asm_q} -> {buf q} ---> out

*/

#include "etcp_router.h"
#include "route_workers.h"
#include "pkt_normalizer.h"
#include "etcp.h"
#include "utun_instance.h"
#include "topo_group.h"
#include "topo_node_sqlite.h"
#include "../chat/group_policy.h"
#include "conn_mgr.h"
#include "../lib/debug_config.h"
#include "../lib/mem.h"
#include "../lib/ll_queue.h"
#include "../lib/u_async.h"
#include <limits.h>
#include <stdlib.h>
#include <string.h>

// ====================================================================
// Внутренние forward declarations
// ====================================================================
static int router_queue_packet(struct ETCP_CONN* link, struct ll_entry* entry, int mode, unsigned* rx_pending);
static void router_cancel_jobs(struct UTUN_INSTANCE* inst, struct ETCP_CONN* link, const uint64_t* group, const uint8_t* peer, int svc);
static void router_ack_timer_cb(void* arg);
static void router_send_ack(struct ETCP_ROUTER_CONN* rconn);
static void router_schedule_ack(struct ETCP_ROUTER_CONN* rconn, int short_request);
static void router_try_assembly(struct ETCP_ROUTER_CONN* rconn, struct ETCP_CONN* conn);
static void router_send_ctrl(struct ETCP_ROUTER_CONN* rconn, uint8_t flag_bits);
static void router_handshake_timer_cb(void* arg);
static void router_handshake_start(struct ETCP_ROUTER_CONN* rconn);
static void router_cancel_send_waiter(struct ETCP_ROUTER_CONN* rconn);
static struct ETCP_CONN* router_send_conn(struct ETCP_ROUTER_CONN* rconn);
static void router_send_kick(struct ETCP_ROUTER_CONN* rconn);
static void router_send_drain_cb(struct ll_queue* q, void* arg);
static void router_send_watchdog_cb(void* arg);
static void router_send_watchdog_arm(struct ETCP_ROUTER_CONN* rconn);
static void router_send_watchdog_disarm(struct ETCP_ROUTER_CONN* rconn);
static void router_no_route_retry_cb(void* arg);
static uint64_t router_no_ack_timeout(const struct ETCP_ROUTER_CONN* rconn);
static void router_send_close_to_service(struct ETCP_ROUTER_CONN* rconn);
static void router_close_and_notify(struct ETCP_ROUTER_CONN* rconn);
static void router_close_finalize(void* arg);
static void router_conn_free_queues(struct ETCP_ROUTER_CONN* rconn);
static int router_conn_reset(struct ETCP_ROUTER_CONN* rconn);
static void free_entry(struct ll_entry* e) { queue_dgram_free(e); queue_entry_free(e); }
static void router_handle_ack(struct UTUN_INSTANCE* inst, struct ETCP_ROUTER_CONN* rconn, uint32_t seq,
                              uint64_t src_node_id, uint16_t ack_ts, int receive_busy, uint32_t path_bytes);
static void router_forward_transit(struct UTUN_INSTANCE* inst, struct ll_entry* entry, struct ETCP_CONN* next, struct ETCP_CONN* from);
static void router_pressure_check(struct TRANSIT_QUEUE* tq);
static void router_pressure_forget(struct ETCP_CONN* conn);
static int router_retransmit_one(struct ETCP_ROUTER_CONN* rconn, struct ROUTER_INFLIGHT* inf);
static uint64_t router_retrans_rto(const struct ETCP_ROUTER_CONN* rconn);
static uint64_t router_retrans_interval(const struct ETCP_ROUTER_CONN* rconn);
static void router_retrans_schedule(struct ETCP_ROUTER_CONN* rconn);
static void router_retrans_timer_cb(void* arg);
static void router_incoming_q_cb(struct ll_queue* q, void* arg);
static void router_track_inflight_state(struct ETCP_ROUTER_CONN* rconn);
static uint32_t router_effective_max_inflight(struct ETCP_ROUTER_CONN* rconn);
static void router_update_inflight_limit(struct ETCP_ROUTER_CONN* rconn);
static void router_update_minrtt(struct ETCP_ROUTER_CONN* rconn);
static uint16_t router_start_rtt(struct ETCP_ROUTER_CONN* rconn, struct ETCP_CONN* conn);
static void router_pair_detach(struct ETCP_ROUTER_CONN* c);
static void router_pair_lost(struct ETCP_ROUTER_CONN* c, struct ETCP_CONN* conn);

/* Тип берём локально; неизвестная группа не может запросить незащищённый формат UTUN. */
static enum route_crypto_format router_crypto_format(struct UTUN_INSTANCE* inst, uint64_t group_id) {
    struct TOPO_GROUP* group = inst->topo_groups ? topo_groups_find(inst->topo_groups, group_id) : NULL;
    int utun = group ? group->group_type == TOPO_GROUP_TYPE_UTUN : group_id == TOPO_GROUP_UTUN;
    return utun ? ROUTE_CRYPTO_UTUN : ROUTE_CRYPTO_CHAT;
}

/* Общий service ID может ограничивать только CHAT; неизвестная группа не получает обход проверки. */
static int router_policy_applies(struct UTUN_INSTANCE* inst, uint64_t group_id, uint8_t svc) {
    if (!inst->router_bindings.chat_policy[svc]) return 1;
    struct TOPO_GROUP* group = inst->topo_groups ? topo_groups_find(inst->topo_groups, group_id) : NULL;
    return !group || group->group_type != TOPO_GROUP_TYPE_UTUN;
}

/* Политика не изменяет router; отказ не закрывает канал из чужого стека отправки. */
static int router_allowed(struct UTUN_INSTANCE* inst, uint64_t group, const uint8_t peer[32], uint8_t svc) {
    if (!router_policy_applies(inst, group, svc)) return 1;
    int (*authorize)(struct UTUN_INSTANCE*, uint64_t, const uint8_t[32]) = inst->router_bindings.authorize[svc];
    if (!authorize || authorize(inst, group, peer) == 1) return 1;
    DEBUG_WARN(DEBUG_CATEGORY_ETCPROUTE, "router access denied: group=%016llx peer=%s svc=%u",
               (unsigned long long)group, sc_public_key_hex(peer, (char[65]){0}), svc);
    return 0;
}

/* CHAT доверяет только составу своей группы; прежний источник ключей UTUN сохранён. */
static int router_peer_keys(struct UTUN_INSTANCE* inst, uint64_t group_id, uint64_t peer, const uint8_t expected[32], uint8_t x[32], uint8_t ed[32]) {
    if (router_crypto_format(inst, group_id) == ROUTE_CRYPTO_UTUN) {
        if (sc_identity_public_x("SVC_ROUTE", expected, x) != SC_OK) return -1;
        struct TOPO_NODE* node = topo_node_registry_lookup(inst->topo_groups, peer, x);
        if (node && !memcmp(expected, node->ed25519_public_key, 32)) { memcpy(ed, expected, 32); return 0; }
    } else {
        const char* channel = topo_groups_channel(inst->topo_groups, group_id);
        if (group_policy_member_ed_allowed(inst, channel, expected, x)) {
            memcpy(ed, expected, 32); return 0;
        }
    }
    DEBUG_WARN(DEBUG_CATEGORY_ETCPROUTE, "router keys unavailable group=%016llx peer=%016llx",
        (unsigned long long)group_id, (unsigned long long)peer); return -1;
}

static int router_group_address(struct UTUN_INSTANCE* inst, struct SVC_ROUTE_HDR* h) {
    if (h->group_id == TOPO_GROUP_UTUN) {
        topo_group_utun_wire_id(h->group_key, TOPO_GROUP_UTUN);
        return 0;
    }
    const uint8_t* key = topo_group_wire_id(topo_groups_find(inst->topo_groups, h->group_id));
    if (!key) {
        DEBUG_WARN(DEBUG_CATEGORY_ETCPROUTE, "router group has no verified address group=%016llx svc=%u",
            (unsigned long long)h->group_id, h->svc_id); return -1;
    }
    memcpy(h->group_key, key, 32); return 0;
}

/* В очередях каноническое тело содержит полные адреса, за ним идут ключи пути и счётчик.
 * На соединение ETCP передаются фиксированные поля, src, dst, count, visited, тело. */
static void router_replace_packet(struct ll_entry* e, uint8_t* bytes, size_t size) {
    queue_dgram_free(e); e->dgram_pool = NULL; e->dgram_free_fn = NULL;
    e->dgram = bytes; e->len = size; e->memlen = size;
}

static size_t router_crypto_overhead(uint8_t flags) {
    return (flags & ROUTER_FLAG_SIGNED ? SC_SIGN_SIZE : 0) + (flags & ROUTER_FLAG_ENCRYPTED ? ROUTER_ENCRYPTION_OVERHEAD : 0);
}

/* У DGRAM есть payload, но нет окна и обратного канала. */
static int router_datagram_allowed(struct UTUN_INSTANCE* inst, const struct SVC_ROUTE_HDR* h, int rx) {
    uint8_t svc = h->svc_id;
    const uint8_t* peer = rx ? h->src_ed : h->dst_ed;
    uint8_t required = router_policy_applies(inst, h->group_id, svc) ? inst->router_bindings.required_crypto[svc] : 0;
    if ((rx && !inst->router_bindings.datagrams[svc]) || (h->flags & required) != required ||
        (router_crypto_format(inst,h->group_id) == ROUTE_CRYPTO_CHAT && !topo_group_chat_key_allowed(inst,h->group_id,peer))) {
        DEBUG_WARN(DEBUG_CATEGORY_ETCPROUTE, "router DGRAM denied rx=%d group=%llx svc=%u flags=%02x required=%02x bound=%d",
                   rx, (unsigned long long)h->group_id, svc, h->flags, required, !!inst->router_bindings.datagrams[svc]);
        return 0;
    }
    return router_allowed(inst,h->group_id,peer,svc);
}

static int router_wire_control(const struct SVC_ROUTE_HDR* h, size_t body) {
    return (h->flags & ~(ROUTER_FLAG_SIGNED | ROUTER_FLAG_ENCRYPTED | ROUTER_FLAG_DATA_ACK)) || body <= router_crypto_overhead(h->flags);
}

/* Только стенд media. Идентификатор канала и seq видны на транзите без расшифровки.
 * tx — передача в ETCP, rx — выход из ETCP. Для повторов сохраняем все отметки. */
static void router_media_trace(struct ETCP_CONN* link, const struct SVC_ROUTE_HDR* h, const char* stage, unsigned depth) {
    if (h->svc_id != ETCP_RT_ID_MEDIA_DELIVERY || !link->instance->md.trace_routes) return;
    DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "MD_ROUTE t=%llu stage=%s epoch=%llx seq=%u peer=%s depth=%u "
                "link_q=%d unacked=%u budget=%u rtt_tb=%u handshake=%u remote=%llx",
                (unsigned long long)get_time_us(),stage,(unsigned long long)(h->flags & ROUTER_FLAG_DGRAM ? h->src_node_id : h->reset_id),h->seq,
                sc_public_key_hex(link->peer_ed25519_pubkey,(char[65]){0}),depth,
                link->send_input_q ? queue_entry_count(link->send_input_q) : -1,
                link->unacked_bytes,link->optimal_inflight,link->max_link_rtt_tb,
                h->flags & (ROUTER_FLAG_START | ROUTER_FLAG_RST),(unsigned long long)h->peer_reset_id);
}

static int router_protected(uint8_t svc) {
    return svc == ETCP_RT_ID_CALL || svc == ETCP_RT_ID_CALL_AUDIO || svc == ETCP_RT_ID_CALL_VIDEO ||
           svc == ETCP_RT_ID_CALL_VIDEO_CONTROL || svc == ETCP_RT_ID_CONN_MGR || svc == ETCP_RT_ID_JOIN;
}

// Перераспределять можно лишь измеренную выдачу всё ещё требовательных пар.
// Остальной расход выхода (включая голос и служебные пакеты) остаётся занятым.
static uint64_t router_start_share(struct ETCP_CONN* conn, const struct SVC_ROUTE_HDR* h, uint64_t capacity) {
    uint64_t fixed = conn->router_used_Bps;
    unsigned sources = 1, destinations = 1;
    struct ll_entry* head = conn->transit_queues ? conn->transit_queues->head : NULL;
    for (struct ll_entry* e = head; e; e = e->next) {
        struct TRANSIT_QUEUE* tq = (void*)e;
        if (!tq->bulk_Bps || tq->payload_bytes < 4096) continue;
        fixed -= tq->bulk_Bps < fixed ? tq->bulk_Bps : fixed;
        if (!memcmp(tq->src_ed, h->src_ed, 32)) {
            if (tq->group_id != h->group_id || memcmp(tq->dst_ed, h->dst_ed, 32)) ++destinations;
            continue;
        }
        struct ll_entry* i = head;
        for (; i != e; i = i->next) {
            struct TRANSIT_QUEUE* other = (void*)i;
            if (other->bulk_Bps && other->payload_bytes >= 4096 && !memcmp(other->src_ed, tq->src_ed, 32)) break;
        }
        if (i == e) ++sources;
    }
    return capacity > fixed ? (capacity - fixed) / sources / destinations : 0;
}

/* Трафик всех сервисов соединения. Счётчик читаем при выдаче, без фонового таймера.
 * Рабочую оценку BBR читаем только на пути START и CHALLENGE. */
static uint32_t router_start_capacity(struct ETCP_CONN* conn, const struct SVC_ROUTE_HDR* h, unsigned hops) {
    uint64_t now = get_time_us(), dt = now - conn->router_sample_us;
    if (dt >= 100000 || !conn->router_sample_us) {
        uint64_t bytes = conn->diagnostic_wire_tx_bytes;
        conn->router_used_Bps = conn->router_sample_us && dt && bytes >= conn->router_sample_bytes ?
            (bytes - conn->router_sample_bytes) * 1000000 / dt : 0;
        for (struct ll_entry* i = conn->transit_queues ? conn->transit_queues->head : NULL; i; i = i->next) {
            struct TRANSIT_QUEUE* tq = (void*)i;
            tq->bulk_Bps = dt ? tq->bulk_sent * 1000000 / dt : 0;
            tq->bulk_sent = 0;
        }
        conn->router_sample_bytes = bytes;
        conn->router_sample_us = now;
    }
    unsigned kind = h->flags & (ROUTER_FLAG_START | ROUTER_FLAG_RST);
    if (kind != ROUTER_FLAG_START && kind != ROUTER_FLAG_RST) return h->path_metric;
    uint64_t capacity = 0;
    for (struct ETCP_LINK* l = conn->links; l; l = l->next) {
        if (!l->initialized || !l->link_status || l->closing || l->policy_retiring || l->tx_stalled || !l->bbr) continue;
        const struct bbr* b = l->bbr;
        uint32_t bw = b->bw_hi[0] > b->bw_hi[1] ? b->bw_hi[0] : b->bw_hi[1];
        uint32_t rate = l->adaptive ? b->udp.safe_rate : bbr_bw_bytes_per_sec32(bw < b->bw_lo ? bw : b->bw_lo);
        if (rate > l->bbr_pacing_rate) rate = l->bbr_pacing_rate;
        capacity += rate;
    }
    uint64_t spare = router_start_share(conn, h, capacity);
    if (hops > 1 && spare > h->path_metric) spare = h->path_metric;
    DEBUG_TRACE(DEBUG_CATEGORY_ETCPROUTE, "router start hop=%u capacity_Bps=%llu used_Bps=%llu spare_Bps=%llu",
                hops, (unsigned long long)capacity, (unsigned long long)conn->router_used_Bps, (unsigned long long)spare);
    return spare > UINT32_MAX ? UINT32_MAX : (uint32_t)spare;
}

static int router_is_challenge(const struct SVC_ROUTE_HDR* h) {
    return (h->flags & (ROUTER_FLAG_START | ROUTER_FLAG_RST)) == ROUTER_FLAG_RST;
}

/* Кодирует адреса по текущей таблице перед каждой физической отправкой. */
static int router_wire_send(struct ETCP_CONN* conn, struct ll_entry* e, int force_full) {
    struct SVC_ROUTE_HDR* h = (struct SVC_ROUTE_HDR*)e->dgram;
    const struct TOPO_GROUP* group = topo_groups_find(conn->instance->topo_groups, h->group_id);
    if (e->len <= SVC_ROUTE_HDR_SIZE) {
        DEBUG_WARN(DEBUG_CATEGORY_ETCPROUTE, "router encode: missing path bytes=%u", e->len); return -1;
    }
    uint8_t trailer = e->dgram[e->len - 1], count = trailer & 0x7f;
    force_full |= !!(trailer & 0x80);
    if (!count || count > ROUTER_MAX_VISITED || e->len < SVC_ROUTE_HDR_SIZE + count * SC_PUBKEY_SIZE + 1) {
        DEBUG_WARN(DEBUG_CATEGORY_ETCPROUTE, "router encode: invalid path count=%u bytes=%u", count, e->len); return -1;
    }
    size_t body = e->len - SVC_ROUTE_HDR_SIZE - count * SC_PUBKEY_SIZE - 1;
    uint32_t metric = router_start_capacity(conn, h, count);
    size_t extra = (router_is_challenge(h) ? sizeof(h->echo) : 0) + (metric ? sizeof(metric) : 0);
    size_t capacity = ROUTER_FIXED_FIELDS + (count + 2u) * ROUTER_FULL_ADDRESS_SIZE + 1 + extra + body;
    if (capacity > PKTNORM_MAX_DGRAM_SIZE) {
        DEBUG_WARN(DEBUG_CATEGORY_ETCPROUTE, "router encode: invalid path count=%u body=%zu", count, body); return -1;
    }
    uint8_t* wire = u_malloc(capacity);
    if (!wire) { DEBUG_ERROR(DEBUG_CATEGORY_ETCPROUTE, "router wire allocation failed size=%zu", capacity); return -1; }
    memcpy(wire, h, ROUTER_FIXED_FIELDS);
    size_t pos = ROUTER_FIXED_FIELDS;
    int control = router_wire_control(h, body);
    enum topo_address_format path = force_full || control ? TOPO_ADDRESS_FULL : TOPO_ADDRESS_COMPACT;
    enum topo_address_format endpoints = h->flags & ROUTER_FLAG_ENCRYPTED ? path : TOPO_ADDRESS_FULL;
    for (unsigned i = 0; i < count + 2u; i++) {
        if (i == 2) wire[pos++] = count | (metric ? 0x80 : 0);
        const uint8_t* ed = i == 0 ? h->src_ed : i == 1 ? h->dst_ed : e->dgram + SVC_ROUTE_HDR_SIZE + body + (i - 2u) * SC_PUBKEY_SIZE;
        /* Независимый контроль выхода, включая отложенную отправку на изменившийся маршрут. */
        if (i >= 2 && !memcmp(ed, conn->peer_ed25519_pubkey, SC_PUBKEY_SIZE)) {
            conn->instance->router_unsafe_tx++;
            DEBUG_ERROR(DEBUG_CATEGORY_ETCPROUTE, "router unsafe next hop=%016llx svc=%u seq=%u visited=%u/%u",
                        (unsigned long long)conn->peer_node_id, h->svc_id, h->seq, i - 2, count);
            u_free(wire); return -1;
        }
        int n = topo_address_write(wire + pos, capacity - pos, group, ed, i < 2 ? endpoints : path);
        if (n < 0) { u_free(wire); return -1; }
        pos += (size_t)n;
    }
    if (router_is_challenge(h)) { memcpy(wire + pos, &h->echo, sizeof(h->echo)); pos += sizeof(h->echo); }
    if (metric) { memcpy(wire + pos, &metric, sizeof(metric)); pos += sizeof(metric); }
    memcpy(wire + pos, e->dgram + SVC_ROUTE_HDR_SIZE, body);
    DEBUG_TRACE(DEBUG_CATEGORY_ETCPROUTE, "router wire TX group=%016llx hops=%u body=%zu bytes=%zu control=%d full_retry=%d "
                "t_us=%llu out=%016llx src=%016llx dst=%016llx svc=%u epoch=%016llx seq=%u flags=%02x input=%d",
                (unsigned long long)h->group_id, count, body, pos + body, control, force_full,
                (unsigned long long)get_time_us(), (unsigned long long)conn->peer_node_id, (unsigned long long)h->src_node_id,
                (unsigned long long)h->dst_node_id, h->svc_id, (unsigned long long)h->reset_id, h->seq, h->flags,
                queue_entry_count(conn->send_input_q));
    if (body <= 1024 && (!control || (h->flags & (ROUTER_FLAG_START | ROUTER_FLAG_RST | ROUTER_FLAG_DGRAM))))
        router_media_trace(conn,h,"tx",count);
    router_replace_packet(e, wire, pos + body);
    return etcp_send(conn, e);
}

static int router_path_append(struct ll_entry* e, const uint8_t ed[SC_PUBKEY_SIZE], uint8_t count) {
    uint8_t full = count & 0x80; count &= 0x7f;
    size_t kept = e->len - (count ? 1u : 0u), size = kept + SC_PUBKEY_SIZE + 1;
    if (count >= ROUTER_MAX_VISITED || size > UINT16_MAX) {
        DEBUG_WARN(DEBUG_CATEGORY_ETCPROUTE, "router path limit: count=%u len=%u", count, e->len); return -1;
    }
    uint8_t* wire = u_malloc(size);
    if (!wire) { DEBUG_ERROR(DEBUG_CATEGORY_ETCPROUTE, "router path allocation failed size=%zu", size); return -1; }
    memcpy(wire, e->dgram, kept); memcpy(wire + kept, ed, SC_PUBKEY_SIZE); wire[size - 1] = full | (count + 1);
    router_replace_packet(e, wire, size); return 0;
}

static int router_read_address(const uint8_t* data, size_t len, struct TOPO_GROUP* group, enum topo_address_format format,
                               uint8_t ed[SC_PUBKEY_SIZE], uint64_t* id) {
    struct topo_wire_address a;
    int n = topo_address_read(data, len, format, &a);
    if (n < 0) return -1;
    if (!a.ed) {
        struct TOPO_GROUP_NODE* node = topo_address_find(group, a.short31, NULL);
        /* Нет однозначной привязки после WITHDRAW или при коллизии. Ждём обычный повтор полным адресом. */
        if (!node) return -2;
        memcpy(ed, node->ed25519, SC_PUBKEY_SIZE);
        if (id) *id = node->node_id;
    } else {
        memcpy(ed, a.ed, SC_PUBKEY_SIZE);
        if (id) {
            uint8_t x[SC_PUBKEY_SIZE];
            if (sc_identity_public_x("router endpoint", ed, x) != SC_OK) return -1;
            *id = sc_derive_node_id_from_pubkey(x);
        }
    }
    return n;
}

/* Разобрать весь маршрут до выбора сервиса/создания канала. */
static size_t router_wire_read(struct ETCP_CONN* conn, struct ll_entry* e) {
    struct UTUN_INSTANCE* inst = conn->instance;
    struct SVC_ROUTE_HDR h = {0};
    if (e->len < ROUTER_FIXED_FIELDS || e->len > PKTNORM_MAX_DGRAM_SIZE) goto malformed;
    memcpy(&h, e->dgram, ROUTER_FIXED_FIELDS);
    if (h.cmd != ETCP_ID_SVC_ROUTE) goto malformed;
    struct TOPO_GROUP* group = topo_groups_find_wire(inst->topo_groups, h.group_key);
    uint8_t utun[32]; topo_group_utun_wire_id(utun, TOPO_GROUP_UTUN);
    if (group) h.group_id = group->group_id;
    else if (!memcmp(h.group_key, utun, 32)) h.group_id = TOPO_GROUP_UTUN;
    else goto malformed;
    size_t pos = ROUTER_FIXED_FIELDS;
    enum topo_address_format ep = h.flags & ROUTER_FLAG_ENCRYPTED ? TOPO_ADDRESS_COMPACT : TOPO_ADDRESS_FULL;
    uint64_t src, dst;
    const char* field = "source";
    int n = router_read_address(e->dgram + pos, e->len - pos, group, ep, h.src_ed, &src);
    if (n == -2) goto unresolved;
    if (n < 0) goto malformed;
    int compact = n == 4;
    pos += n;
    field = "destination";
    n = router_read_address(e->dgram + pos, e->len - pos, group, ep, h.dst_ed, &dst);
    if (n == -2) goto unresolved;
    if (n < 0) goto malformed;
    compact |= n == 4; pos += n;
    if (pos >= e->len) goto malformed;
    h.src_node_id = src; h.dst_node_id = dst;
    uint8_t descriptor = e->dgram[pos++];
    uint8_t count = descriptor & 0x7f, visited[ROUTER_MAX_VISITED][SC_PUBKEY_SIZE];
    if (!count || count > ROUTER_MAX_VISITED) goto malformed;
    field = "visited";
    for (unsigned i = 0; i < count; i++) {
        n = router_read_address(e->dgram + pos, e->len - pos, group, TOPO_ADDRESS_COMPACT, visited[i], NULL);
        if (n == -2) goto unresolved;
        if (n < 0) goto malformed;
        compact |= n == 4; pos += n;
        for (unsigned j = 0; j < i; j++) if (!memcmp(visited[j], visited[i], SC_PUBKEY_SIZE)) goto malformed;
        if (!memcmp(visited[i], inst->my_ed25519_pubkey, SC_PUBKEY_SIZE)) {
            inst->router_loop_drops++;
            DEBUG_WARN(DEBUG_CATEGORY_ETCPROUTE, "router loop group=%016llx peer=%016llx hop=%u count=%u",
                       (unsigned long long)h.group_id, (unsigned long long)conn->peer_node_id, i, count); return 0;
        }
    }
    if (router_is_challenge(&h)) {
        if (e->len - pos < sizeof(h.echo)) goto malformed;
        memcpy(&h.echo, e->dgram + pos, sizeof(h.echo)); pos += sizeof(h.echo);
    }
    if (descriptor & 0x80) {
        if (e->len - pos < sizeof(h.path_metric)) goto malformed;
        memcpy(&h.path_metric, e->dgram + pos, sizeof(h.path_metric)); pos += sizeof(h.path_metric);
    }
    size_t body = e->len - pos;
    if ((h.flags & ROUTER_FLAG_DGRAM) && ((h.flags & ~(ROUTER_FLAG_DGRAM | ROUTER_FLAG_SIGNED | ROUTER_FLAG_ENCRYPTED)) ||
        h.reset_id || h.peer_reset_id || h.challenge || (descriptor & 0x80) || body <= router_crypto_overhead(h.flags))) goto malformed;
    if (memcmp(visited[0], h.src_ed, SC_PUBKEY_SIZE) ||
        sc_identity_check("router previous hop", conn->crypto_ctx.peer_public_key, visited[count-1]) != SC_OK ||
        body > ROUTER_MAX_ENCODED_BODY || (compact && router_wire_control(&h, body))) goto malformed;
    size_t head_body = SVC_ROUTE_HDR_SIZE + body, size = head_body + count * SC_PUBKEY_SIZE + 1;
    uint8_t* canonical = u_malloc(size);
    if (!canonical) { DEBUG_ERROR(DEBUG_CATEGORY_ETCPROUTE, "router decode allocation failed size=%zu", size); return 0; }
    memcpy(canonical, &h, sizeof(h)); memcpy(canonical + sizeof(h), e->dgram + pos, body);
    memcpy(canonical + head_body, visited, count * SC_PUBKEY_SIZE); canonical[size - 1] = compact ? count : (0x80 | count);
    router_replace_packet(e, canonical, size); return head_body;
unresolved:
    inst->router_short_misses++;
    DEBUG_WARN(DEBUG_CATEGORY_ETCPROUTE, "router unresolved short address group=%016llx peer=%016llx field=%s short=%02x%02x%02x%02x "
               "svc=%u epoch=%016llx seq=%u", (unsigned long long)h.group_id, (unsigned long long)conn->peer_node_id, field,
               e->dgram[pos], e->dgram[pos+1], e->dgram[pos+2], e->dgram[pos+3], h.svc_id, (unsigned long long)h.reset_id, h.seq);
    return 0;
malformed:
    inst->router_path_errors++;
    DEBUG_WARN(DEBUG_CATEGORY_ETCPROUTE, "router malformed packet peer=%016llx group=%s bytes=%u failures=%llu",
               (unsigned long long)conn->peer_node_id, sc_public_key_hex(h.group_key, (char[65]){0}), e->len, (unsigned long long)inst->router_path_errors);
    return 0;
}

/* 0 — принято ETCP, 1 — control принят в очередь шифрования, -1 — entry остаётся у вызывающего. */
static int router_source_send(struct ETCP_CONN* conn, struct ll_entry* e, int retry) {
    struct UTUN_INSTANCE* inst = conn->instance;
    struct SVC_ROUTE_HDR* header = (struct SVC_ROUTE_HDR*)e->dgram;
    if (e->len == SVC_ROUTE_HDR_SIZE && router_group_address(inst, header)) return -1;
    if (!router_allowed(inst, header->group_id, header->dst_ed, header->svc_id)) return -1;
    if ((header->flags & ROUTER_FLAG_DGRAM) && (!conn->send_input_q || conn->send_input_q->count >= ROUTER_MAX_SEND_Q_PACKETS ||
        conn->send_input_q->total_bytes + e->len > 256u * 1024)) {
        DEBUG_WARN(DEBUG_CATEGORY_ETCPROUTE, "router DGRAM link busy svc=%u seq=%u", header->svc_id, header->seq);
        return -1;
    }
    enum route_crypto_format format = router_crypto_format(inst, header->group_id);
    int control_crypto = format == ROUTE_CRYPTO_CHAT ? ROUTE_CRYPTO_SIGN | ROUTE_CRYPTO_ENCRYPT :
        router_policy_applies(inst, header->group_id, header->svc_id) ?
        inst->router_bindings.required_crypto[header->svc_id] & ROUTER_FLAG_SIGNED : 0;
    if (e->len == SVC_ROUTE_HDR_SIZE && control_crypto)
        return router_queue_packet(conn, e, control_crypto, NULL) ? -1 : 1;
    if (router_path_append(e, inst->my_ed25519_pubkey, 0) < 0) return -1;
    const struct SVC_ROUTE_HDR* h = (const struct SVC_ROUTE_HDR*)e->dgram;
    DEBUG_TRACE(DEBUG_CATEGORY_TRAFFIC, "route TX conn=%s svc=%u flags=%02x seq=%u len=%u src=%016llx dst=%016llx group=%016llx epoch=%016llx",
                conn->log_name, h->svc_id, h->flags, h->seq, e->len,
                (unsigned long long)h->src_node_id, (unsigned long long)h->dst_node_id,
                (unsigned long long)h->group_id, (unsigned long long)h->reset_id);
    return router_wire_send(conn, e, retry);
}


static void router_cancel_send_waiter(struct ETCP_ROUTER_CONN* rconn) {
    if (rconn->send_waiter_q) queue_waiter_cancel(rconn->send_waiter_q, &rconn->send_waiter);
    rconn->send_waiter_q = NULL;
}

// ====================================================================
// Транзитные очереди — per (group_id, src_node_id, dst_node_id) pair, backpressure через waiter на send_input_q
// ====================================================================

// Найти транзитную очередь для пары (group_id, src, dst) на conn (NULL если не создана).
static struct TRANSIT_QUEUE* transit_queue_find(struct ETCP_CONN* conn,
                                                 const struct SVC_ROUTE_HDR* h) {
    if (!conn->transit_queues) return NULL;
    uint8_t key[8 + 2 * SC_PUBKEY_SIZE];
    memcpy(key, &h->group_id, 8);
    memcpy(key + 8, h->src_ed, 32);
    memcpy(key + 40, h->dst_ed, 32);
    return (struct TRANSIT_QUEUE*)queue_find_data_by_index(conn->transit_queues, key);
}

// Найти транзитную очередь, при отсутствии — создать (реестр транзитных очередей живёт на conn).
static struct TRANSIT_QUEUE* transit_queue_get_or_create(struct ETCP_CONN* conn,
                                                          const struct SVC_ROUTE_HDR* h) {
    if (!conn->transit_queues) {
        struct UASYNC* ua = conn->instance ? conn->instance->ua : NULL;
        if (!ua) { DEBUG_ERROR(DEBUG_CATEGORY_ETCPROUTE, "transit_queue_get_or_create: no ua"); return NULL; }
        conn->transit_queues = queue_new(ua, TRANSIT_QUEUE_HASH, 0, 8 + 2 * SC_PUBKEY_SIZE, "transit_q_reg");
        if (!conn->transit_queues) { DEBUG_ERROR(DEBUG_CATEGORY_ETCPROUTE, "transit_queue_get_or_create: queue_new failed"); return NULL; }
    }
    struct TRANSIT_QUEUE* tq = transit_queue_find(conn, h);
    if (tq) return tq;
    size_t data_size = sizeof(struct TRANSIT_QUEUE) - sizeof(struct ll_entry);
    tq = (struct TRANSIT_QUEUE*)queue_entry_new(data_size);
    if (!tq) {
        DEBUG_ERROR(DEBUG_CATEGORY_ETCPROUTE, "transit_queue_get_or_create: queue_entry_new failed");
        return NULL;
    }
    memset(tq->ll.data, 0, data_size);
    tq->group_id = h->group_id;
    tq->src_node_id = h->src_node_id;
    tq->dst_node_id = h->dst_node_id;
    tq->conn = conn;
    tq->q = queue_new(conn->instance->ua, 0, 0, 0, "transit_pair_q");
    if (!tq->q) {
        DEBUG_ERROR(DEBUG_CATEGORY_ETCPROUTE, "transit pair queue allocation failed");
        queue_entry_free(&tq->ll);
        return NULL;
    }
    memcpy(tq->src_ed, h->src_ed, 32); memcpy(tq->dst_ed, h->dst_ed, 32);
    // Новая пара начинает с текущего уровня, без права наверстать всю историю.
    uint64_t floor = UINT64_MAX;
    for (struct ll_entry* i = conn->transit_queues->head; i; i = i->next) {
        struct TRANSIT_QUEUE* other = (void*)i;
        if (!memcmp(other->src_ed, tq->src_ed, 32)) {
            tq->source_served = other->source_served;
            if (!tq->pair_served || other->pair_served < tq->pair_served) tq->pair_served = other->pair_served;
        }
        if (other->source_served < floor) floor = other->source_served;
    }
    if (!tq->source_served && floor != UINT64_MAX) tq->source_served = floor;
    queue_data_put_with_index(conn->transit_queues, &tq->ll);
    DEBUG_TRACE(DEBUG_CATEGORY_ETCPROUTE, "transit_q: new group=%016llx src=%016llx dst=%016llx",
                (unsigned long long)h->group_id, (unsigned long long)h->src_node_id, (unsigned long long)h->dst_node_id);
    return tq;
}

/* entry связывает события одного пребывания в FIFO даже при повторах того же seq.
 * input — очередь на входе транспорта. Подтверждений и inflight здесь нет. */
static void transit_trace(const struct TRANSIT_QUEUE* tq, const struct ll_entry* e, const char* action) {
    const struct SVC_ROUTE_HDR* h = (const void*)e->dgram;
    const struct ll_queue* input = tq->conn->send_input_q;
    DEBUG_TRACE(DEBUG_CATEGORY_ETCPROUTE, "router transit queue action=%s t_us=%llu entry=%p out=%016llx group=%016llx "
                "src=%016llx dst=%016llx svc=%u epoch=%016llx seq=%u flags=%02x depth=%d payload=%llu bytes=%zu "
                "pairs=%d input=%d input_bytes=%zu source_served=%llu pair_served=%llu",
                action, (unsigned long long)get_time_us(), (const void*)e, (unsigned long long)tq->conn->peer_node_id,
                (unsigned long long)h->group_id, (unsigned long long)h->src_node_id, (unsigned long long)h->dst_node_id,
                h->svc_id, (unsigned long long)h->reset_id, h->seq, h->flags, tq->q->count, (unsigned long long)tq->payload_bytes,
                tq->q->total_bytes, tq->conn->transit_queues->count, input ? input->count : 0, input ? input->total_bytes : 0,
                (unsigned long long)tq->source_served, (unsigned long long)tq->pair_served);
}

// Уничтожить транзитную очередь: снять waiter, дропнуть оставшиеся пакеты, удалить из реестра conn.
static void transit_queue_destroy(struct ETCP_CONN* conn, struct TRANSIT_QUEUE* tq) {
    if (tq->route_timer) uasync_cancel_timeout(conn->instance->ua, tq->route_timer);
    if (conn->send_input_q) queue_waiter_cancel(conn->send_input_q, &tq->waiter);
    int dropped = 0;
    struct ll_entry* e;
    while ((e = queue_data_get(tq->q)) != NULL) { free_entry(e); dropped++; }
    if (dropped > 0)
        DEBUG_WARN(DEBUG_CATEGORY_ETCPROUTE, "transit_q: destroyed with %d pending pkts src=%016llx dst=%016llx",
                   dropped, (unsigned long long)tq->src_node_id, (unsigned long long)tq->dst_node_id);
    queue_free(tq->q);
    queue_remove_data(conn->transit_queues, &tq->ll);
    queue_entry_free(&tq->ll);
}

// Данными окна считаются только исходные байты сервисов. В каноническом буфере
// после тела ещё лежат visited и count, в самом теле могут быть подпись и шифрование.
static uint32_t transit_payload(const struct ll_entry* e) {
    const struct SVC_ROUTE_HDR* h = (const struct SVC_ROUTE_HDR*)e->dgram;
    size_t body = e->len - SVC_ROUTE_HDR_SIZE - (e->dgram[e->len-1] & 0x7f) * SC_PUBKEY_SIZE - 1;
    return router_wire_control(h, body) ? 0 : (uint32_t)(body - router_crypto_overhead(h->flags));
}

// Повтор той же стадии не занимает второе место в FIFO. Сравниваем и путь,
// чтобы не отбросить пакет, пришедший через другого соседа после смены маршрута.
static int transit_repeat(struct TRANSIT_QUEUE* tq, struct ll_entry* e) {
    const struct SVC_ROUTE_HDR* h = (const struct SVC_ROUTE_HDR*)e->dgram;
    if (!(h->flags & (ROUTER_FLAG_START | ROUTER_FLAG_RST))) return 0;
    size_t path = 1 + (e->dgram[e->len-1] & 0x7f) * SC_PUBKEY_SIZE;
    for (struct ll_entry* item = tq->q->tail; item; item = item->prev) {
        const struct SVC_ROUTE_HDR* prior = (const struct SVC_ROUTE_HDR*)item->dgram;
        if (prior->flags != h->flags || prior->svc_id != h->svc_id || prior->reset_id != h->reset_id ||
            prior->peer_reset_id != h->peer_reset_id || prior->challenge != h->challenge || prior->echo != h->echo ||
            item->len != e->len || memcmp(item->dgram + item->len - path, e->dgram + e->len - path, path)) continue;
        DEBUG_DEBUG(DEBUG_CATEGORY_ETCPROUTE, "router merge pending handshake svc=%u epoch=%llx flags=%02x",
                    h->svc_id, (unsigned long long)h->reset_id, h->flags);
        return 1;
    }
    return 0;
}

// Waiter-коллбэк транзитной очереди: send_input_q освободился → шлём один пакет,
// при непустой очереди снова встаём в waiter, иначе уничтожаем очередь.
static void transit_queue_drain_cb(struct ll_queue* q, void* arg);
static void transit_queue_retry(void* arg) {
    struct TRANSIT_QUEUE* tq = arg;
    tq->route_timer = NULL;
    if (tq->conn->send_input_q->count) router_pressure_check(tq);
    transit_queue_drain_cb(tq->conn->send_input_q, tq);
}

static void transit_queue_wait(struct TRANSIT_QUEUE* tq) {
    if (!tq->route_timer)
        tq->route_timer = uasync_set_timeout(tq->conn->instance->ua, ROUTER_NO_ROUTE_RETRY_TB, tq, transit_queue_retry, "transit_route");
    int waiting = tq->waiter.internal || tq->waiter.call_soon_id;
    if (!tq->route_timer || (!waiting && queue_waiter_wait(tq->conn->send_input_q, &tq->waiter, transit_queue_drain_cb, tq) < 0)) {
        DEBUG_ERROR(DEBUG_CATEGORY_ETCPROUTE, "transit wait failed dst=%016llx", (unsigned long long)tq->dst_node_id);
        transit_queue_destroy(tq->conn, tq);
    }
}

/* В таблицах двух соседей могут ещё оставаться встречные пути до прихода WITHDRAW.
 * Проверяем канонический путь конкретного пакета, в том числе при выходе из очереди. */
static struct ETCP_CONN* router_group_next(struct UTUN_INSTANCE* inst, const struct ll_entry* e, const struct ETCP_CONN* queued) {
    const struct SVC_ROUTE_HDR* h = (const struct SVC_ROUTE_HDR*)e->dgram;
    const struct TOPO_GROUP* group = topo_groups_find(inst->topo_groups, h->group_id);
    const struct TOPO_GROUP_NODE* node = topo_node_find_by_ed(group, h->dst_ed);
    const struct TOPO_NODEPATH* best = topo_node_best_path(node);
    if (!best) {
        DEBUG_WARN(DEBUG_CATEGORY_ETCPROUTE, "router transit no route group=%016llx src=%016llx dst=%016llx svc=%u seq=%u queued=%d",
                   (unsigned long long)h->group_id, (unsigned long long)h->src_node_id, (unsigned long long)h->dst_node_id,
                   h->svc_id, h->seq, queued != NULL);
        return NULL;
    }
    unsigned count = e->dgram[e->len - 1] & 0x7f;
    const uint8_t* visited = e->dgram + e->len - 1 - count * SC_PUBKEY_SIZE;
    for (unsigned i = 0; i < count; i++) {
        if (memcmp(visited + i * SC_PUBKEY_SIZE, best->conn->peer_ed25519_pubkey, SC_PUBKEY_SIZE)) continue;
        const struct TOPO_NODEPATH* alt = topo_node_unvisited_path(node, visited, count);
        if (alt && alt->conn == queued) return alt->conn;
        if (alt) inst->router_loop_detours++;
        else inst->router_loop_prevented++;
        DEBUG_DEBUG(DEBUG_CATEGORY_ETCPROUTE, "router transit %s group=%016llx src=%016llx dst=%016llx svc=%u epoch=%016llx seq=%u "
                    "visited=%016llx hop=%u/%u next=%016llx queued=%d",
                    alt ? "detour" : "loop prevented", (unsigned long long)h->group_id, (unsigned long long)h->src_node_id,
                    (unsigned long long)h->dst_node_id, h->svc_id, (unsigned long long)h->reset_id, h->seq,
                    (unsigned long long)best->conn->peer_node_id, i, count, (unsigned long long)(alt ? alt->conn->peer_node_id : 0),
                    queued != NULL);
        return alt ? alt->conn : NULL;
    }
    return best->conn;
}

// Все ожидающие пары одного ETCP делят его по байтам. Право на освободившееся
// место получает наименее обслуженный источник, внутри него — пара.
static struct TRANSIT_QUEUE* transit_choose(struct TRANSIT_QUEUE* best) {
    for (struct ll_entry* i = best->conn->transit_queues->head; i; i = i->next) {
        struct TRANSIT_QUEUE* other = (void*)i;
        if (!other->q->head) continue;
        if (other->source_served < best->source_served ||
            (other->source_served == best->source_served && other->pair_served < best->pair_served)) best = other;
    }
    return best;
}

static void transit_queue_drain_cb(struct ll_queue* q, void* arg) {
    struct TRANSIT_QUEUE* tq = arg;
    if (!queue_entry_count(q) && tq->conn->transit_queues->count > 1) tq = transit_choose(tq);
    struct ETCP_CONN* conn = tq->conn;
    // Обслуживаем голос и управление перед bulk, сохраняя порядок каждого сервиса.
    struct ll_entry* e = tq->q->head;
    if (tq->payload_bytes && e && e->next) {
        for (struct ll_entry* i = e; i; i = i->next) {
            if (router_protected(((struct SVC_ROUTE_HDR*)i->dgram)->svc_id)) { e = i; break; }
        }
    }
    if (!e) { transit_queue_destroy(conn, tq); return; }
    struct ETCP_CONN* next = router_group_next(conn->instance, e, conn);
    if (next == conn && queue_entry_count(q)) {
        transit_trace(tq, e, "busy");
        transit_queue_wait(tq);
        return;
    }
    transit_trace(tq, e, next != conn ? "reroute" : arg != tq ? "chosen" : "send");
    queue_waiter_cancel(conn->send_input_q, &tq->waiter);
    queue_remove_data(tq->q, e);
    uint32_t payload = transit_payload(e);
    tq->payload_bytes -= payload;
    tq->head_since_tb = get_time_tb();
    struct SVC_ROUTE_HDR* h = (struct SVC_ROUTE_HDR*)e->dgram;
    if (next == conn) {
        tq->pair_served += e->len;
        for (struct ll_entry* i = conn->transit_queues->head; i; i = i->next) {
            struct TRANSIT_QUEUE* other = (void*)i;
            if (!memcmp(other->src_ed, tq->src_ed, 32)) other->source_served += e->len;
        }
        if (payload >= 1024 && !router_protected(h->svc_id)) tq->bulk_sent += payload;
    }
    if (payload && next == conn) {
        uint64_t sum = tq->payload_bytes + h->path_metric;
        h->path_metric = sum > UINT32_MAX ? UINT32_MAX : (uint32_t)sum;
        DEBUG_TRACE(DEBUG_CATEGORY_ETCPROUTE, "router drain src=%llx dst=%llx svc=%u seq=%u pair_bytes=%llu path_bytes=%u",
                    (unsigned long long)tq->src_node_id, (unsigned long long)tq->dst_node_id, h->svc_id, h->seq,
                    (unsigned long long)tq->payload_bytes, h->path_metric);
    }
    int ret = 0;
    if (next != conn) {
        DEBUG_DEBUG(DEBUG_CATEGORY_ETCPROUTE, "transit reroute: dst=%016llx old=%016llx new=%016llx",
                    (unsigned long long)tq->dst_node_id, (unsigned long long)conn->peer_node_id,
                    (unsigned long long)(next ? next->peer_node_id : 0));
        router_forward_transit(conn->instance, e, next, NULL);
    } else ret = router_wire_send(conn, e, 0);
    if (ret != 0) {
        DEBUG_ERROR(DEBUG_CATEGORY_ETCPROUTE, "transit_drain: etcp_send failed ret=%d src=%016llx dst=%016llx",
                    ret, (unsigned long long)tq->src_node_id, (unsigned long long)tq->dst_node_id);
        free_entry(e);
    }
    if (queue_entry_count(tq->q) > 0)
        transit_queue_wait(tq);
    else
        transit_queue_destroy(conn, tq);
    if (arg != tq) transit_queue_wait(arg);
}

// Удалить все транзитные очереди соединения (вызывается при закрытии ETCP_CONN).
void etcp_router_transit_queues_destroy(struct ETCP_CONN* conn) {
    if (!conn || !conn->transit_queues) return;
    int pairs = 0, dropped = 0;
    struct ll_entry* entry;
    while ((entry = queue_data_get(conn->transit_queues)) != NULL) {
        struct TRANSIT_QUEUE* tq = (struct TRANSIT_QUEUE*)entry;
        if (tq->route_timer) uasync_cancel_timeout(conn->instance->ua, tq->route_timer);
        if (conn->send_input_q) queue_waiter_cancel(conn->send_input_q, &tq->waiter);
        struct ll_entry* e;
        while ((e = queue_data_get(tq->q)) != NULL) { free_entry(e); dropped++; }
        queue_free(tq->q);
        queue_entry_free(&tq->ll);
        pairs++;
    }
    queue_free(conn->transit_queues);
    conn->transit_queues = NULL;
    if (dropped) DEBUG_WARN(DEBUG_CATEGORY_ETCPROUTE, "transit queues discarded packets: peer=%016llx pairs=%d discarded=%d",
                            (unsigned long long)conn->peer_node_id, pairs, dropped);
    else if (pairs) DEBUG_DEBUG(DEBUG_CATEGORY_ETCPROUTE, "transit queues released: peer=%016llx pairs=%d",
                                (unsigned long long)conn->peer_node_id, pairs);
}

// Сбросить recv_conn у всех ROUTER_CONN, ссылающихся на уничтожаемый ETCP_CONN.
// recv_conn — заимствованный указатель; без очистки он висит после u_free(conn) (UAF).
void etcp_router_conn_destroyed(struct ETCP_CONN* conn) {
    if (!conn || !conn->instance || !conn->instance->router_conns) return;
    router_pressure_forget(conn);
    router_cancel_jobs(conn->instance, conn, NULL, NULL, -1);
    struct ll_queue* q = conn->instance->router_conns;
    for (uint32_t slot = 0; slot < q->hash_size; slot++) {
        struct ll_entry* entry = q->hash_table[slot];
        while (entry) {
            struct ll_entry* next = entry->hash_next;
            struct ETCP_ROUTER_CONN* rconn = (struct ETCP_ROUTER_CONN*)entry;
            if (rconn->initial_link == conn) rconn->initial_link = NULL;
            if (rconn->pair) router_pair_lost(rconn, conn);
            if (rconn->crypto_link == conn) {
                conn->router_prepared -= rconn->preparing;
                rconn->crypto_link = NULL;
            }
            if (rconn->send_waiter_q == conn->send_input_q) router_cancel_send_waiter(rconn);
            if (rconn->recv_conn == conn) {
                DEBUG_DEBUG(DEBUG_CATEGORY_ETCPROUTE,
                            "router: clear recv_conn remote=%016llx svc_id=%u (conn destroyed)",
                            (unsigned long long)rconn->remote_node_id, rconn->svc_id);
                rconn->recv_conn = NULL;
            }
            entry = next;
        }
    }
}

// ====================================================================
// Управление ROUTER_CONN
// ====================================================================

#define ROUTER_CONN_KEY_SIZE (sizeof(uint64_t) + SC_PUBKEY_SIZE + 1)
_Static_assert(offsetof(struct ETCP_ROUTER_CONN, svc_id) + 1 - offsetof(struct ETCP_ROUTER_CONN, group_id) == ROUTER_CONN_KEY_SIZE,
               "router channel index layout");

struct ETCP_ROUTER_CONN* etcp_router_conn_lookup(struct UTUN_INSTANCE* inst, uint64_t group, const uint8_t ed[32], uint8_t svc) {
    if (!inst || !inst->router_conns || !ed) return NULL;
    uint8_t key[ROUTER_CONN_KEY_SIZE];
    memcpy(key, &group, sizeof(group)); memcpy(key + sizeof(group), ed, SC_PUBKEY_SIZE); key[sizeof(key) - 1] = svc;
    return (struct ETCP_ROUTER_CONN*)queue_find_data_by_index(inst->router_conns, key);
}

static struct ETCP_ROUTER_CONN* router_conn_find(struct UTUN_INSTANCE* inst, uint64_t group, uint64_t peer, uint8_t svc) {
    struct ETCP_ROUTER_CONN* found = NULL;
    for (struct ll_entry* e = inst && inst->router_conns ? inst->router_conns->head : NULL; e; e = e->next) {
        struct ETCP_ROUTER_CONN* c = (struct ETCP_ROUTER_CONN*)e;
        if (c->group_id != group || c->remote_node_id != peer || c->svc_id != svc) continue;
        if (found) {
            DEBUG_WARN(DEBUG_CATEGORY_ETCPROUTE, "router ambiguous channel group=%016llx peer=%016llx svc=%u",
                (unsigned long long)group, (unsigned long long)peer, svc); return NULL;
        }
        found = c;
    }
    return found;
}

// ====================================================================
// Отправка: build+encode при дренировании send_q, дренирование через waiter на send_input_q
// ====================================================================

// Найти ETCP_CONN для отправки (учитывая indirect-посредников). NULL = нет маршрута.
static struct ETCP_CONN* router_route_conn(struct UTUN_INSTANCE* inst, uint64_t group_id, uint64_t remote_node_id, uint8_t svc_id, const uint8_t* ed) {
    struct TOPO_GROUP* group = topo_groups_find(inst->topo_groups, group_id);
    struct ETCP_CONN* conn;
    if (group) {
        struct TOPO_GROUP_NODE* unique = ed ? NULL : topo_node_find_by_id(group, remote_node_id);
        const uint8_t* target_ed = ed ? ed : unique ? unique->ed25519 : NULL;
        conn = conn_mgr_route_conn(group->conn_mgr, target_ed, svc_id == ETCP_RT_ID_CONN_MGR);
        if (!conn) {
            // Балансируем только локальный MEDIA. Транзит и NODEINFO сохраняют общий порядок.
            struct TOPO_GROUP_NODE* node = ed ? topo_node_find_by_ed(group, ed) : unique;
            struct TOPO_NODEPATH* path = svc_id == ETCP_RT_ID_MEDIA_DELIVERY ? topo_node_pair_path(node, inst->node_id) : topo_node_best_path(node);
            conn = path ? path->conn : NULL;
        }
    } else {
        /* Без группы — глобальная маршрутизация: прямое соединение по node_id. */
        if (ed) {
            uint8_t x[32]; if (sc_identity_public_x("direct route", ed, x) != SC_OK) return NULL;
            conn = instance_find_conn_by_key(inst, x);
        } else conn = instance_find_conn(inst, remote_node_id);
    }
    if (inst->router_bindings.tx_policy[svc_id] && conn &&
        (!conn->links_up || conn->close_requested || conn->state == 2 || !conn->send_input_q)) return NULL;
    return conn;
}

// Тонкая обёртка над router_route_conn для rconn (next_hop для отправки).
static struct ETCP_CONN* router_send_conn(struct ETCP_ROUTER_CONN* rconn) {
    return router_route_conn(rconn->inst, rconn->group_id, rconn->remote_node_id, rconn->svc_id, rconn->remote_ed);
}

// Есть ли физический маршрут до узла (прямой/indirect/глобальный): 1 — есть, 0 — нет.
// Локальная доставка (dst == self) всегда возвращает 1.
int etcp_router_has_route(struct UTUN_INSTANCE* inst, uint64_t group_id, uint64_t dst_node_id) {
    if (!inst) return 0;
    if (dst_node_id == inst->node_id) return 1;
    return router_route_conn(inst, group_id, dst_node_id, 0, NULL) != NULL;
}

int etcp_router_peer_reachable(struct UTUN_INSTANCE* inst, uint64_t group, const uint8_t ed[32], uint8_t svc) {
    if (!inst || !ed) return 0;
    if (!memcmp(ed, inst->my_ed25519_pubkey, 32)) return 1;
    uint8_t x[32];
    return sc_identity_public_x("router reachability", ed, x) == SC_OK &&
        router_route_conn(inst, group, sc_derive_node_id_from_pubkey(x), svc, ed);
}

int etcp_router_group_peer_ready(struct UTUN_INSTANCE* inst, uint64_t group_id, const uint8_t ed[32], uint8_t svc) {
    if (!inst || !ed) return 0;
    struct TOPO_GROUP* group = topo_groups_find(inst->topo_groups, group_id);
    if (!group) return 0;
    /* В подписанной записи уже проверена привязка полного ключа к node_id.
     * Готовность маршрута и сессии проверяем заново при каждом обращении. */
    const struct TOPO_GROUP_NODE* member = topo_node_find_by_ed(group, ed);
    const struct TOPO_NODE* identity = member ? member->identity : NULL;
    uint64_t id;
    if (identity && identity->timestamp && !memcmp(identity->ed25519_public_key, ed, SC_PUBKEY_SIZE)) {
        id = identity->node_id;
    } else {
        uint8_t x[32];
        if (sc_identity_public_x("ready router path", ed, x) != SC_OK) return 0;
        id = sc_derive_node_id_from_pubkey(x);
    }
    struct ETCP_CONN* conn = router_route_conn(inst, group_id, id, svc, ed);
    return conn && topo_group_connection_ready(group, conn);
}

static struct ETCP_ROUTER_PATH router_get_path(struct UTUN_INSTANCE* inst, uint64_t group_id,
                                               uint64_t dst_node_id, const uint8_t* ed, uint8_t svc_id) {
    struct ETCP_ROUTER_PATH path = {0};
    if (!inst) { DEBUG_ERROR(DEBUG_CATEGORY_ETCPROUTE, "path snapshot without instance"); return path; }
    struct ETCP_CONN* conn = router_route_conn(inst, group_id, dst_node_id, svc_id, ed);
    const uint8_t* target = ed ? ed : conn && conn->peer_node_id == dst_node_id ? conn->peer_ed25519_pubkey : NULL;
    path.type = conn_mgr_connection_type(conn, target);
    if (path.type != CONN_TYPE_NONE) {
        path.next_hop_node_id = conn->peer_node_id;
        memcpy(path.next_hop_ed, conn->peer_ed25519_pubkey, sizeof(path.next_hop_ed));
        path.tx_epoch = conn->reset_id;
        path.wire_tx_bytes = conn->diagnostic_wire_tx_bytes;
    }
    return path;
}

struct ETCP_ROUTER_PATH etcp_router_get_path(struct UTUN_INSTANCE* inst, uint64_t group_id, uint64_t dst, uint8_t svc) {
    return router_get_path(inst, group_id, dst, NULL, svc);
}

struct ETCP_ROUTER_PATH etcp_router_get_path_key(struct UTUN_INSTANCE* inst, uint64_t group_id, const uint8_t ed[32], uint8_t svc) {
    uint8_t x[32];
    if (sc_identity_public_x("router path", ed, x) != SC_OK) return (struct ETCP_ROUTER_PATH){0};
    return router_get_path(inst, group_id, sc_derive_node_id_from_pubkey(x), ed, svc);
}

/* Локальные метаданные pending; время enqueue переживает переход в inflight и повторы. */
struct router_pending {
    uint64_t enqueued_us;
    uint32_t seq;
    uint8_t mode, started;
    uint8_t* encoded; // Только у готового пакета, до передачи в inflight.
    size_t encoded_len;
    uint64_t ready_us, head_us; // Получено из пула, доступно в голове send_q.
};

// Вычитаем ожидание ответа у получателя из RTT. Ноль означает отсутствие образца.
static uint16_t router_ack_echo(const struct ETCP_ROUTER_CONN* c) {
    if (!c->last_recv_updated) return 0;
    return (uint16_t)(c->last_recv_pkt_ts + get_time_tb() - c->last_recv_pkt_local_tb);
}

// Канонический заголовок и payload. Worker получает отдельный буфер, живущий до возврата в uasync.
static int router_build_packet(struct ETCP_ROUTER_CONN* rconn, struct ll_entry* pending,
                               uint8_t** out, size_t* out_len) {
    size_t len = SVC_ROUTE_HDR_SIZE + pending->len;
    uint8_t* base = u_calloc(1, len);
    if (!base) { DEBUG_ERROR(DEBUG_CATEGORY_ETCPROUTE, "router build: allocation failed"); return -1; }
    struct SVC_ROUTE_HDR* hdr = (struct SVC_ROUTE_HDR*)base;
    hdr->cmd = ETCP_ID_SVC_ROUTE;
    hdr->group_id = rconn->group_id;
    hdr->dst_node_id = rconn->remote_node_id;
    hdr->src_node_id = rconn->inst->node_id;
    memcpy(hdr->src_ed, rconn->inst->my_ed25519_pubkey, 32); memcpy(hdr->dst_ed, rconn->remote_ed, 32);
    hdr->seq = ((struct router_pending*)pending->data)->seq;
    hdr->svc_id = rconn->svc_id;
    hdr->reset_id = rconn->reset_id;
    hdr->peer_reset_id = rconn->peer_reset_id;
    hdr->challenge = rconn->confirm_nonce;
    // До первого ACK нужен ответ на CHALLENGE. BUSY и ненулевая очередь требуют самостоятельного ACK.
    if (!hdr->challenge && !rconn->receive_blocked && !rconn->rx_path_bytes && rconn->last_recv_updated &&
        rconn->rx_seq != rconn->last_sent_ack_seq) {
        hdr->flags |= ROUTER_FLAG_DATA_ACK;
        hdr->challenge = rconn->rx_seq | ((uint64_t)router_ack_echo(rconn) << 32);
    }
    hdr->timestamp = get_current_timestamp();
    if (router_group_address(rconn->inst, hdr)) { u_free(base); return -1; }
    memcpy(base + SVC_ROUTE_HDR_SIZE, pending->dgram, pending->len);
    *out = base; *out_len = len;
    return 0;
}

/* До запуска сохраняем RX в одном FIFO. Только input/output видны worker.
 * В active остаются максимум 2*N заданий в порядке запуска, включая готовые не по порядку. */
enum router_job_kind { ROUTER_DATAGRAM, ROUTER_DECODE, ROUTER_CONTROL, ROUTER_DATA };
struct router_job {
    struct route_task task;
    struct router_job* next;
    struct ll_entry* entry;
    struct ETCP_CONN* link;
    struct ETCP_ROUTER_CONN* channel;
    struct router_pending* pending;
    unsigned* rx_pending; // Счётчик занятого места. Доступен только uasync до применения либо отмены.
    uint64_t arrived_us, taken_us;
    uint32_t link_reset;
    enum router_job_kind kind;
    int cancelled;
};

struct router_jobs {
    struct router_job *head, *tail;
    size_t count, bytes;
};

// Короткий обратный след по случайной эпохе отправителя. При вытеснении теряем
// только внеочередную подсказку. Обычная обратная связь всегда идёт через DATA/ACK.
#define ROUTER_REVERSE_SLOTS 512
struct router_notice {
    uint64_t epoch;
    uint32_t seq, bytes;
};
struct router_reverse {
    struct ETCP_CONN *up, *down;
    uint64_t seen_tb, up_generation, down_generation;
    struct router_notice notice;
    uint8_t ttl;
};

struct router_pipeline {
    struct router_reverse reverse[ROUTER_REVERSE_SLOTS];
    void* notice_timer;
    struct UTUN_INSTANCE* inst;
    struct route_workers* workers;
    struct router_jobs rx, controls, active, datagrams;
    uint32_t datagram_seq;
    unsigned datagram_rx, prefer_datagram;
    struct ETCP_ROUTER_CONN *tx_head, *tx_tail;
    struct uasync_work pump;
    unsigned window, prefer_tx, stopping;
    unsigned rx_controls, rx_initial; // Отдельно ограничены служебные пакеты и DATA до создания канала.
    uint64_t rx_rejected, last_reject_us;
    struct router_pair* pairs;
    uint64_t serial; // Сквозная нумерация новых DATA для границ раундов общего окна.
    uint64_t since, arrivals, rx_done, tx_done, sign_us, verify_us, encrypt_us, decrypt_us;
    uint64_t delivery_us, reorder_us, order_max_us, max_rx_wait, max_transport_wait, tx_order_max_us, rx_peak;
    uint64_t rx_release_max_us, rx_apply_max_us, last_slow_rx_us;
};

static void router_receive_local(struct ETCP_CONN* conn, struct ll_entry* entry);
static void router_dispatch(void* arg);
static void router_results(void* arg, struct route_task* results);
static void router_pipeline_report(struct router_pipeline* p, uint64_t now);

static void router_jobs_push(struct router_jobs* q, struct router_job* job) {
    job->next = NULL;
    if (q->tail) q->tail->next = job;
    else q->head = job;
    q->tail = job; q->count++; q->bytes += job->task.input_len;
}

static struct router_job* router_jobs_remove(struct router_jobs* q, struct router_job* prev) {
    struct router_job* job = prev ? prev->next : q->head;
    if (prev) prev->next = job->next;
    else q->head = job->next;
    if (job == q->tail) q->tail = prev;
    q->count--; q->bytes -= job->task.input_len;
    return job;
}

static void router_release_rx(struct router_job* job) {
    if (!job->rx_pending) return;
    --*job->rx_pending;
    job->rx_pending = NULL;
}

static void router_job_free(struct router_job* job) {
    router_release_rx(job);
    if (job->entry) free_entry(job->entry);
    route_task_clear(&job->task);
    u_free(job);
}

static void router_schedule(struct router_pipeline* p) {
    if (!p->stopping && !p->pump.ua) uasync_schedule_work(p->inst->ua, &p->pump, router_dispatch, p);
}

static int router_workers_start(struct router_pipeline* p) {
    if (p->workers) return 0;
    p->workers = route_workers_create(p->inst, p->window / 2, router_results, p);
    return p->workers ? 0 : -1;
}

static void router_tx_wait(struct router_pipeline* p, struct ETCP_ROUTER_CONN* c) {
    if (c->crypto_waiting) return;
    if (p->tx_tail) p->tx_tail->crypto_next = c;
    else p->tx_head = c;
    p->tx_tail = c; c->crypto_next = NULL; c->crypto_waiting = 1;
}

static void router_tx_unlink(struct router_pipeline* p, struct ETCP_ROUTER_CONN* c, struct ETCP_ROUTER_CONN* prev) {
    if (prev) prev->crypto_next = c->crypto_next;
    else p->tx_head = c->crypto_next;
    if (p->tx_tail == c) p->tx_tail = prev;
    c->crypto_next = NULL; c->crypto_waiting = 0;
}

/* Кредит выхода возвращается только при передаче в ETCP либо при отмене. */
static void router_release_tx(struct ETCP_ROUTER_CONN* c, unsigned count) {
    if (c->crypto_link) c->crypto_link->router_prepared -= count;
    c->preparing -= count;
    if (!c->preparing) c->crypto_link = NULL;
    struct router_pipeline* p = c->inst->router_pipeline;
    if (p->tx_head) router_schedule(p);
}

static void router_forget_channel(struct ETCP_ROUTER_CONN* c) {
    struct router_pipeline* p = c->inst->router_pipeline;
    if (c->crypto_waiting) {
        struct ETCP_ROUTER_CONN* prev = NULL;
        for (struct ETCP_ROUTER_CONN* item = p->tx_head; item && item != c; item = item->crypto_next) prev = item;
        router_tx_unlink(p, c, prev);
    }
    if (c->preparing) router_release_tx(c, c->preparing);
    c->prepared_bytes = 0;
    for (struct router_job* j = p->active.head; j; j = j->next)
        if (j->channel == c) { j->cancelled = 1; j->channel = NULL; j->pending = NULL; }
}

/* Никаких ссылок на удалённый ETCP_CONN после возврата. Активным буферам нужен join или completion. */
static void router_cancel_jobs(struct UTUN_INSTANCE* inst, struct ETCP_CONN* link, const uint64_t* group,
                               const uint8_t* peer, int svc) {
    struct router_pipeline* p = inst->router_pipeline;
    if (!p) return;
    struct router_jobs* queues[] = {&p->rx, &p->controls, &p->active, &p->datagrams};
    for (unsigned i = 0; i < 4; ++i) {
        struct router_jobs* q = queues[i];
        struct router_job* prev = NULL;
        for (struct router_job* j = q->head; j;) {
            const struct SVC_ROUTE_HDR* h = (const struct SVC_ROUTE_HDR*)j->task.input;
            struct router_job* next = j->next;
            // Перезапуск конкретного надёжного канала не затрагивает датаграммы.
            if (!(j->kind == ROUTER_DATAGRAM && peer && svc >= 0) && j->kind != ROUTER_DATA && (!link || j->link == link) && (!group || h->group_id == *group)
                && (svc < 0 || h->svc_id == svc) && (!peer || !memcmp(j->task.rx ? h->src_ed : h->dst_ed, peer, 32))) {
                if (q != &p->active) { router_job_free(router_jobs_remove(q, prev)); j = next; continue; }
                router_release_rx(j);
                j->link = NULL; j->cancelled = 1;
            }
            prev = j; j = next;
        }
    }
}

static int router_is_ack(const struct SVC_ROUTE_HDR* h) {
    return !(h->flags & ~(ROUTER_FLAG_RECEIVE_BUSY | ROUTER_FLAG_SIGNED | ROUTER_FLAG_ENCRYPTED));
}

// 32 порции MEDIA по 8 КиБ сохраняют бюджет прежних 256 порций по 1 КиБ.
static unsigned router_default_window(uint8_t svc) {
    return svc == ETCP_RT_ID_MEDIA_DELIVERY ? 32 : ROUTER_MAX_INFLIGHT;
}

/* DATA занимают окно от входа в FIFO до выдачи сервису. До проверки подписи заголовок
 * позволяет лишь отказать в приёме. Ни создания канала, ни продвижения ACK здесь нет. */
static unsigned* router_rx_slot(struct router_pipeline* p, struct ETCP_ROUTER_CONN* c, const struct SVC_ROUTE_HDR* h, int control) {
    unsigned* pending = control ? &p->rx_controls : c ? &c->rx_decoding : &p->rx_initial;
    unsigned limit = control ? ROUTER_MAX_INFLIGHT : c ? c->max_inflight : router_default_window(h->svc_id);
    unsigned buffered = c && !control ? c->incoming_q->count + c->recv_q->count : 0;
    int current = c && !control && c->peer_reset_id && h->reset_id == c->peer_reset_id && h->peer_reset_id == c->reset_id;
    int outside = current && (int32_t)(h->seq - c->rx_seq) >= (int32_t)limit;
    if (!outside && *pending + buffered < limit) return pending;

    uint64_t now = get_time_us();
    p->rx_rejected++;
    if (!p->last_reject_us || now - p->last_reject_us >= 1000000) {
        DEBUG_WARN(DEBUG_CATEGORY_ETCPROUTE, "router RX window %s kind=%s peer=%016llx svc=%u seq=%u next=%u "
                   "decoding=%u buffered=%u limit=%u rejected=%llu", outside ? "exceeded" : "full",
                   control ? "control" : c ? "data" : "initial", (unsigned long long)h->src_node_id, h->svc_id, h->seq, c ? c->rx_seq : 0,
                   *pending, buffered, limit, (unsigned long long)p->rx_rejected);
        p->last_reject_us = now;
    }
    DEBUG_TRACE(DEBUG_CATEGORY_ETCPROUTE, "router RX rejected svc=%u seq=%u pending=%u buffered=%u limit=%u",
                h->svc_id, h->seq, *pending, buffered, limit);
    return NULL;
}

/* При успехе очередь получает entry и занимает место RX. Для исходящего control rx_pending = NULL. */
static int router_queue_packet(struct ETCP_CONN* link, struct ll_entry* entry, int mode, unsigned* rx_pending) {
    int rx = rx_pending != NULL;
    struct router_pipeline* p = link->instance->router_pipeline;
    if (!p || p->stopping || router_workers_start(p)) {
        DEBUG_WARN(DEBUG_CATEGORY_ETCPROUTE, "router crypto unavailable rx=%d", rx); return -1;
    }
    struct SVC_ROUTE_HDR* h = (struct SVC_ROUTE_HDR*)entry->dgram;
    int dgram = !!(h->flags & ROUTER_FLAG_DGRAM);
    if (dgram && (p->datagrams.count >= ROUTER_MAX_INFLIGHT || p->datagrams.bytes + entry->len > 256u * 1024)) {
        DEBUG_WARN(DEBUG_CATEGORY_ETCPROUTE, "router DGRAM queue full rx=%d count=%zu bytes=%zu", rx, p->datagrams.count, p->datagrams.bytes);
        return -1;
    }
    if (!rx && router_is_ack(h)) {
        for (struct router_job* old = p->controls.head; old; old = old->next) {
            struct SVC_ROUTE_HDR* prior = (struct SVC_ROUTE_HDR*)old->entry->dgram;
            if (router_is_ack(prior) && prior->reset_id == h->reset_id && prior->peer_reset_id == h->peer_reset_id &&
                prior->group_id == h->group_id && prior->svc_id == h->svc_id && !memcmp(prior->dst_ed, h->dst_ed, 32)) {
                uint32_t peak = prior->path_metric;
                *prior = *h;
                if (prior->path_metric < peak) prior->path_metric = peak;
                old->link = link; old->link_reset = link->reset_count;
                free_entry(entry); return 0;
            }
        }
    }
    struct router_job* j = u_calloc(1, sizeof(*j));
    if (!j) { DEBUG_ERROR(DEBUG_CATEGORY_ETCPROUTE, "router crypto queue allocation failed"); return -1; }
    j->kind = dgram ? ROUTER_DATAGRAM : rx ? ROUTER_DECODE : ROUTER_CONTROL;
    j->task.rx = rx; j->task.mode = mode; j->task.format = router_crypto_format(p->inst, h->group_id);
    j->task.input = entry->dgram; j->task.input_len = entry->len;
    j->entry = entry; j->link = link; j->link_reset = link->reset_count; j->arrived_us = get_time_us();
    router_jobs_push(dgram ? &p->datagrams : rx ? &p->rx : &p->controls, j);
    if (rx) {
        j->rx_pending = rx_pending;
        ++*rx_pending;
        p->arrivals++;
        if (p->rx.count > p->rx_peak) p->rx_peak = p->rx.count;
        router_pipeline_report(p, j->arrived_us);
    }
    DEBUG_TRACE(DEBUG_CATEGORY_ETCPROUTE, "router queued rx=%d svc=%u seq=%u size=%u backlog=%zu", rx, h->svc_id, h->seq, entry->len, p->rx.count);
    router_schedule(p);
    return 0;
}

static int router_dispatch_packet(struct router_pipeline* p, struct router_jobs* q) {
    struct router_job* j = q->head;
    struct route_task* t = &j->task;
    const struct SVC_ROUTE_HDR* h = (const struct SVC_ROUTE_HDR*)t->input;
    const uint8_t* ed = t->rx ? h->src_ed : h->dst_ed;
    uint64_t id = t->rx ? h->src_node_id : h->dst_node_id;
    int rc = 0;
    if (j->link->reset_count != j->link_reset || j->link->close_requested) rc = -1;
    else if ((t->rx || (t->mode & ROUTE_CRYPTO_ENCRYPT)) && router_peer_keys(p->inst, h->group_id, id, ed, t->peer_x, t->peer_ed)) rc = -1;
    else rc = route_workers_submit(p->workers, t);
    if (rc == -2) return 0;
    router_jobs_remove(q, NULL);
    if (rc) {
        struct ETCP_ROUTER_CONN* c = etcp_router_conn_lookup(p->inst, h->group_id, ed, h->svc_id);
        if (t->rx && c && j->kind != ROUTER_DATAGRAM) c->c_sign_fail++;
        DEBUG_WARN(DEBUG_CATEGORY_ETCPROUTE, "router crypto dispatch rejected rx=%u svc=%u seq=%u", t->rx, h->svc_id, h->seq);
        router_job_free(j);
    } else {
        router_jobs_push(&p->active, j);
        if (t->rx && t->queued_us - j->arrived_us > p->max_rx_wait) p->max_rx_wait = t->queued_us - j->arrived_us;
    }
    return 1;
}

/* У всех сервисов одной пары на одном маршруте общий лимит полезных байтов.
 * При смене выхода старые ACK продолжают освобождать место, но не регулируют новый путь.
 * Все структуры принадлежат uasync. Последний пользователь освобождает окно. */
struct router_pair {
    struct router_pair* next;
    struct ETCP_ROUTER_CONN* members;
    struct ETCP_CONN* link;
    uint64_t generation, window, through;
    uint32_t packet, queued;
    int limited, probing;
};

static uint64_t router_pair_bytes(const struct router_pair* p, int preparing) {
    uint64_t bytes = 0;
    for (struct ETCP_ROUTER_CONN* c = p->members; c; c = c->pair_next)
        bytes += c->inflight_q->total_bytes + (preparing ? c->prepared_bytes : 0);
    return bytes;
}

static void router_pair_resume(void* arg) {
    router_send_kick(arg);
}

// При отвязке не заходим в смену маршрута другого сервиса рекурсивно.
static void router_pair_wake(struct router_pair* p, struct ETCP_ROUTER_CONN* except) {
    struct ETCP_ROUTER_CONN* c = p->members;
    while (c) {
        struct ETCP_ROUTER_CONN* next = c->pair_next;
        if (c != except && c->send_blocked && !c->closed) {
            if (except) router_send_kick(c);
            else if (!c->pair_wake.ua) uasync_schedule_work(c->inst->ua, &c->pair_wake, router_pair_resume, c);
        }
        c = next;
    }
}

static void router_pair_detach(struct ETCP_ROUTER_CONN* c) {
    struct router_pair* p = c->pair;
    if (!p) return;
    struct ETCP_ROUTER_CONN** item = &p->members;
    while (*item != c) item = &(*item)->pair_next;
    *item = c->pair_next;
    c->pair = NULL; c->pair_next = NULL;
    for (struct ll_entry* i = c->inflight_q->head; i; i = i->next) ((struct ROUTER_INFLIGHT*)i)->pair_serial = 0;
    if (p->members) {
        if (!c->inst->router_pipeline->stopping && p->link) router_pair_wake(p, NULL);
        return;
    }
    struct router_pair** owner = &c->inst->router_pipeline->pairs;
    while (*owner != p) owner = &(*owner)->next;
    *owner = p->next;
    u_free(p);
}

static void router_pair_lost(struct ETCP_ROUTER_CONN* c, struct ETCP_CONN* conn) {
    if (c->pair->link == conn) c->pair->link = NULL;
}

static int router_pair_attach(struct ETCP_ROUTER_CONN* c, struct ETCP_CONN* link) {
    struct router_pipeline* pipeline = c->inst->router_pipeline;
    if (c->pair && c->pair->link == link && c->pair->generation == link->reset_count) return 1;
    router_pair_detach(c);
    struct router_pair* p = pipeline->pairs;
    for (; p; p = p->next)
        if (p->link == link && p->generation == link->reset_count && p->members->group_id == c->group_id &&
            !memcmp(p->members->remote_ed, c->remote_ed, SC_PUBKEY_SIZE)) break;
    if (!p) {
        p = u_calloc(1, sizeof(*p));
        if (!p) { DEBUG_ERROR(DEBUG_CATEGORY_ETCPROUTE, "router pair allocation failed"); return 0; }
        p->link = link; p->generation = link->reset_count;
        p->next = pipeline->pairs; pipeline->pairs = p;
        p->through = pipeline->serial;
        uint32_t rtt = router_start_rtt(c, link);
        if (c->initial_link != link || c->initial_generation != link->reset_count) c->initial_Bps = 0;
        p->window = (uint64_t)c->initial_Bps * rtt / 10000;
        if (p->window < 1500) p->window = 1500; // Одна полная датаграмма или несколько коротких сообщений.
        if (p->window > ROUTER_MAX_INFLIGHT * PKTNORM_MAX_DGRAM_SIZE) p->window = ROUTER_MAX_INFLIGHT * PKTNORM_MAX_DGRAM_SIZE;
        DEBUG_DEBUG(DEBUG_CATEGORY_ETCPROUTE, "router pair start group=%llx dst=%llx via=%llx rate_Bps=%u rtt_tb=%u window=%llu",
                    (unsigned long long)c->group_id, (unsigned long long)c->remote_node_id, (unsigned long long)link->peer_node_id,
                    c->initial_Bps, rtt, (unsigned long long)p->window);
    }
    c->initial_Bps = 0; c->initial_link = NULL;
    c->pair_next = p->members; p->members = c; c->pair = p;
    return 1;
}

// Подготовка резервирует байты до физической выдачи. Готовая голова конкурирует
// только с уже ушедшими DATA, иначе сокращение окна могло бы запереть всю FIFO.
static int router_pair_room(struct ETCP_ROUTER_CONN* c, uint32_t bytes, int preparing) {
    struct router_pair* p = c->pair;
    if (!p) return 1;
    if (bytes > p->packet) p->packet = bytes;
    if (p->window < p->packet) p->window = p->packet;
    uint64_t used = router_pair_bytes(p, preparing);
    if (used + bytes <= p->window) return 1;
    // Первую целую DATA разрешаем, если осталось место хотя бы для части
    // пакета. Иначе даже 36 застрявших байт соседнего сервиса запирают 8 КиБ.
    // Если все владельцы окна уже в BUSY или RTO, даём одну попытку прогресса.
    if (!c->inflight_q->count && (!preparing || !c->preparing)) {
        int progress = used < p->window || router_protected(c->svc_id) || bytes <= 512;
        if (!progress) {
            struct ETCP_ROUTER_CONN* i = p->members;
            for (; i; i = i->pair_next)
                if (i != c && !i->peer_receive_blocked && !i->no_ack_count &&
                    (i->inflight_q->count || (preparing && i->preparing))) break;
            progress = !i;
        }
        if (progress) {
            DEBUG_TRACE(DEBUG_CATEGORY_ETCPROUTE, "router pair first packet svc=%u used=%llu window=%llu need=%u",
                        c->svc_id, (unsigned long long)used, (unsigned long long)p->window, bytes);
            return 1;
        }
    }
    if (!c->send_blocked && !c->inflight_q->count) {
        DEBUG_DEBUG(DEBUG_CATEGORY_ETCPROUTE, "router pair wait group=%llx dst=%llx svc=%u need=%u used=%llu window=%llu prepare=%d",
                    (unsigned long long)c->group_id, (unsigned long long)c->remote_node_id, c->svc_id, bytes,
                    (unsigned long long)used, (unsigned long long)p->window, preparing);
        for (struct ETCP_ROUTER_CONN* i = p->members; i; i = i->pair_next)
            if (i != c && (i->inflight_q->count || i->preparing))
                DEBUG_DEBUG(DEBUG_CATEGORY_ETCPROUTE, "router pair owner svc=%u bytes=%zu prepared=%llu busy=%u retries=%u",
                            i->svc_id, i->inflight_q->total_bytes, (unsigned long long)i->prepared_bytes, i->peer_receive_blocked, i->no_ack_count);
    }
    p->limited = 1;
    c->send_blocked = 1;
    return 0;
}

// Один ACK нового раунда управляет всей парой. Снимки от уже летевших пакетов
// не вычитают одну очередь повторно. При её сокращении дожидаемся разгрузки.
static void router_pair_feedback(struct ETCP_ROUTER_CONN* c, uint64_t serial, uint32_t queued, int urgent) {
    struct router_pair* p = c->pair;
    if (!p || !p->link || p->link->reset_count != p->generation || !p->packet || serial <= p->through) return;
    uint64_t old = p->window;
    if (queued) p->probing = 1;
    if (queued > p->packet) {
        if (queued >= p->queued) {
            uint64_t excess = queued - p->packet;
            p->window -= excess < old / 4 ? excess : old / 4;
            if (p->window < p->packet) p->window = p->packet;
        }
    } else if (!urgent && p->limited) {
        uint64_t step = p->probing ? p->packet : old / 2;
        if (step < p->packet) step = p->packet;
        p->window += step;
        if (p->window > ROUTER_MAX_INFLIGHT * PKTNORM_MAX_DGRAM_SIZE) p->window = ROUTER_MAX_INFLIGHT * PKTNORM_MAX_DGRAM_SIZE;
    }
    p->through = c->inst->router_pipeline->serial;
    DEBUG_TRACE(DEBUG_CATEGORY_ETCPROUTE, "router pair feedback dst=%llx serial=%llu through=%llu q=%u prev=%u limited=%d",
                (unsigned long long)c->remote_node_id, (unsigned long long)serial, (unsigned long long)p->through, queued, p->queued, p->limited);
    if (old != p->window || urgent)
        DEBUG_DEBUG(DEBUG_CATEGORY_ETCPROUTE, "router window group=%llx dst=%llx svc=%u inflight=%llu queued=%u prev=%u bytes=%llu->%llu urgent=%d",
                    (unsigned long long)c->group_id, (unsigned long long)c->remote_node_id, c->svc_id,
                    (unsigned long long)router_pair_bytes(p, 0), queued, p->queued, (unsigned long long)old,
                    (unsigned long long)p->window, urgent);
    if (c->svc_id == ETCP_RT_ID_MEDIA_DELIVERY && c->inst->md.trace_routes)
        DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "MD_ROUTE t=%llu stage=window epoch=%llx peer=%s window=%llu inflight=%llu path_bytes=%u urgent=%d",
                    (unsigned long long)get_time_us(), (unsigned long long)c->reset_id, sc_public_key_hex(c->remote_ed,(char[65]){0}),
                    (unsigned long long)p->window, (unsigned long long)router_pair_bytes(p, 0), queued, urgent);
    p->queued = queued;
    p->limited = 0;
}

/* Отдельный сигнал нужен только при остановке головы FIFO. Сосед может
 * вернуть метку только по фактически использованному, ещё живому переходу.
 * 2 байта заголовка (команда, TTL), далее до 32 записей по 16 байт. */
static void router_pressure_forget(struct ETCP_CONN* conn) {
    struct router_pipeline* p = conn->instance->router_pipeline;
    if (!p) return;
    for (unsigned i = 0; i < ROUTER_REVERSE_SLOTS; i++) {
        struct router_reverse* r = &p->reverse[i];
        if (r->up == conn || r->down == conn) *r = (struct router_reverse){0};
    }
}

static int router_reverse_valid(const struct router_reverse* r, struct ETCP_CONN* down, uint64_t epoch) {
    return r->up && r->down == down && r->notice.epoch == epoch && get_time_tb() - r->seen_tb <= ROUTER_CHALLENGE_LIFETIME_TB &&
        !r->up->close_requested && r->up_generation == r->up->reset_count && r->down_generation == down->reset_count;
}

static void router_pressure_flush(void* arg) {
    struct router_pipeline* p = arg;
    p->notice_timer = NULL;
    for (unsigned i = 0; i < ROUTER_REVERSE_SLOTS; ++i) {
        struct router_reverse* first = &p->reverse[i];
        if (!first->ttl) continue;
        struct ETCP_CONN* up = first->up;
        uint8_t ttl = first->ttl;
        struct router_notice batch[32];
        unsigned count = 0;
        for (unsigned j = i; j < ROUTER_REVERSE_SLOTS && count < 32; ++j) {
            struct router_reverse* r = &p->reverse[j];
            if (r->up != up || r->ttl != ttl) continue;
            r->ttl = 0;
            if (router_reverse_valid(r, r->down, r->notice.epoch)) batch[count++] = r->notice;
        }
        if (!count) continue;
        size_t bytes = 2 + count * sizeof(*batch);
        struct ll_entry* e = ll_alloc_lldgram(bytes);
        if (!e) { DEBUG_ERROR(DEBUG_CATEGORY_ETCPROUTE, "router pressure allocation failed"); continue; }
        e->len = bytes; e->dgram[0] = ETCP_ID_ROUTE_PRESSURE; e->dgram[1] = ttl;
        memcpy(e->dgram + 2, batch, bytes - 2);
        DEBUG_DEBUG(DEBUG_CATEGORY_ETCPROUTE, "router pressure upstream=%llx samples=%u bytes=%zu ttl=%u",
                    (unsigned long long)up->peer_node_id, count, bytes, ttl);
        if (etcp_send(up, e)) { DEBUG_WARN(DEBUG_CATEGORY_ETCPROUTE, "router pressure send failed"); free_entry(e); }
    }
}

static void router_pressure_queue(struct router_pipeline* p, struct router_reverse* r, struct router_notice note, uint8_t ttl) {
    r->notice = note; r->ttl = ttl;
    if (p->notice_timer) return;
    p->notice_timer = uasync_set_timeout(p->inst->ua, 100, p, router_pressure_flush, "router_pressure");
    if (!p->notice_timer) DEBUG_ERROR(DEBUG_CATEGORY_ETCPROUTE, "router pressure timer failed");
}

static void router_pressure_check(struct TRANSIT_QUEUE* tq) {
    uint64_t now = get_time_tb();
    if (!tq->q->head || now - tq->head_since_tb < 2000) return;
    uint32_t bytes = tq->payload_bytes > UINT32_MAX ? UINT32_MAX : (uint32_t)tq->payload_bytes;
    int rising = bytes > tq->notified_bytes + tq->notified_bytes / 4ULL;
    if (tq->notified_tb && now - tq->notified_tb < (rising ? 2000 : 10000)) return;
    // Старый seq головы уже мог участвовать в предыдущем раунде. Берём свежую DATA,
    // либо ожидающий START, если очередь содержит только служебные сообщения.
    struct ll_entry* sample = tq->q->tail;
    for (; sample; sample = sample->prev) {
        const struct SVC_ROUTE_HDR* header = (const struct SVC_ROUTE_HDR*)sample->dgram;
        if (bytes ? transit_payload(sample) != 0 : (header->flags & (ROUTER_FLAG_START | ROUTER_FLAG_RST)) == ROUTER_FLAG_START) break;
    }
    // При одной DATA нет избытка, который мог бы снять регулятор.
    if (!sample || (bytes && bytes <= transit_payload(sample))) return;
    const struct SVC_ROUTE_HDR* h = (const struct SVC_ROUTE_HDR*)sample->dgram;
    struct router_pipeline* p = tq->conn->instance->router_pipeline;
    struct router_reverse* r = &p->reverse[h->reset_id % ROUTER_REVERSE_SLOTS];
    if (!router_reverse_valid(r, tq->conn, h->reset_id)) return;
    tq->notified_tb = now; tq->notified_bytes = bytes;
    router_pressure_queue(p, r, (struct router_notice){h->reset_id, h->seq, bytes}, ROUTER_MAX_VISITED);
}

static void router_pressure_recv(struct ETCP_CONN* link, struct ll_entry* e) {
    struct router_pipeline* p = link->instance->router_pipeline;
    if (e->len < 2 + sizeof(struct router_notice) || (e->len-2) % sizeof(struct router_notice) ||
        e->len > 2 + 32*sizeof(struct router_notice) || !e->dgram[1] || e->dgram[1] > ROUTER_MAX_VISITED) {
        DEBUG_WARN(DEBUG_CATEGORY_ETCPROUTE, "router pressure malformed len=%u", e->len);
        free_entry(e); return;
    }
    for (size_t pos = 2; pos < e->len; pos += sizeof(struct router_notice)) {
        struct router_notice note;
        memcpy(&note, e->dgram + pos, sizeof(note));
        struct router_reverse* r = &p->reverse[note.epoch % ROUTER_REVERSE_SLOTS];
        if (router_reverse_valid(r, link, note.epoch)) {
            if (e->dgram[1] > 1) router_pressure_queue(p, r, note, e->dgram[1]-1);
            continue;
        }
        for (struct ll_entry* i = p->inst->router_conns->head; i; i = i->next) {
            struct ETCP_ROUTER_CONN* c = (void*)i;
            if (c->reset_id != note.epoch || c->closed || router_send_conn(c) != link) continue;
            if (!c->peer_reset_id) c->pressure_until_tb = get_time_tb() + 10000;
            else if (c->pair && c->pair->link == link && note.bytes) {
                struct ROUTER_INFLIGHT* inf = (void*)queue_find_data_by_index(c->inflight_q, &note.seq);
                if (inf) router_pair_feedback(c, inf->pair_serial, note.bytes, 1);
            }
            break;
        }
    }
    free_entry(e);
}

static struct ll_entry* router_next_plain(struct ETCP_ROUTER_CONN* c) {
    struct ll_entry* e = c->send_q->head;
    while (e && ((struct router_pending*)e->data)->started) e = e->next;
    return e && ((struct router_pending*)e->data)->mode ? e : NULL;
}

static int router_can_prepare(struct ETCP_ROUTER_CONN* c) {
    if (c->closed || !c->peer_reset_id || c->peer_receive_blocked || c->no_route || c->retrans_seq != c->retrans_end ||
        c->inflight_q->count + c->preparing >= router_effective_max_inflight(c)) return 0;
    struct ll_entry* e = router_next_plain(c);
    return e && router_pair_room(c, e->len, 1);
}

/* Не копируем очередь TX перед пулом. За один проход по FIFO выдаём одному каналу одно место. */
static int router_dispatch_data(struct router_pipeline* p) {
    struct ETCP_ROUTER_CONN* last = p->tx_tail;
    while (p->tx_head) {
        struct ETCP_ROUTER_CONN* c = p->tx_head;
        router_tx_unlink(p, c, NULL);
        struct ETCP_CONN* link = router_send_conn(c);
        if (router_can_prepare(c) && link && !link->close_requested && link->state != 2 && link->send_input_q) {
            if (link->send_input_q->count && !c->preparing) {
                // С момента kick транспорт занял другой канал. Встать на настоящий waiter ETCP.
                router_send_kick(c);
            } else if (link->router_prepared >= p->window || link->send_input_q->count || (c->preparing && c->crypto_link != link)) {
                router_tx_wait(p, c);
            } else {
                struct ll_entry* e = router_next_plain(c);
                struct router_pending* pending = (struct router_pending*)e->data;
                struct router_job* j = u_calloc(1, sizeof(*j));
                if (!j || !(j->entry = queue_entry_new(0))) {
                    DEBUG_ERROR(DEBUG_CATEGORY_ETCPROUTE, "router TX task allocation failed svc=%u", c->svc_id);
                    u_free(j); router_close_and_notify(c); return 1;
                }
                struct route_task* t = &j->task;
                j->kind = ROUTER_DATA; j->channel = c; j->pending = pending;
                t->mode = pending->mode; t->format = router_crypto_format(p->inst, c->group_id);
                int rc = router_build_packet(c, e, &j->entry->dgram, &t->input_len);
                t->input = j->entry->dgram;
                if (!rc && (t->mode & ROUTE_CRYPTO_ENCRYPT))
                    rc = router_peer_keys(p->inst, c->group_id, c->remote_node_id, c->remote_ed, t->peer_x, t->peer_ed);
                if (!rc) rc = route_workers_submit(p->workers, t);
                if (rc) {
                    router_job_free(j);
                    if (rc == -2) { router_tx_wait(p, c); return 0; }
                    DEBUG_ERROR(DEBUG_CATEGORY_ETCPROUTE, "router TX preparation failed svc=%u seq=%u", c->svc_id, pending->seq);
                    router_close_and_notify(c); return 1;
                }
                pending->started = 1; c->prepared_bytes += e->len; c->preparing++; c->crypto_link = link; link->router_prepared++;
                router_jobs_push(&p->active, j);
                DEBUG_TRACE(DEBUG_CATEGORY_ETCPROUTE, "router TX preparation svc=%u seq=%u worker=%u window=%u/%u",
                            c->svc_id, pending->seq, t->worker, link->router_prepared, p->window);
                if (router_can_prepare(c)) router_tx_wait(p, c);
                return 1;
            }
        }
        if (c == last) break;
    }
    return 0;
}

static void router_dispatch(void* arg) {
    struct router_pipeline* p = arg;
    if (p->stopping) return;
    unsigned budget = p->window;
    while (p->active.count < p->window && budget--) {
        if (p->controls.head) {
            if (!router_dispatch_packet(p, &p->controls)) break;
            continue;
        } else if (p->prefer_datagram && p->datagrams.head) {
            if (!router_dispatch_packet(p, &p->datagrams)) break;
            p->prefer_datagram = 0;
            continue;
        } else if (p->prefer_tx && p->tx_head && router_dispatch_data(p)) {
            p->prefer_tx = 0;
        } else if (p->rx.head) {
            if (!router_dispatch_packet(p, &p->rx)) break;
            p->prefer_tx = 1;
        } else if (!p->prefer_tx && p->tx_head && router_dispatch_data(p)) {
            p->prefer_tx = 0;
        } else if (p->datagrams.head) {
            if (!router_dispatch_packet(p, &p->datagrams)) break;
            continue;
        } else break;
        p->prefer_datagram = 1;
    }
    if (!p->active.count && (p->rx.head || p->controls.head || p->datagrams.head)) router_schedule(p);
}

/* Список запуска задаёт локальный порядок, независимо от сетевого seq (включая START/ACK). */
static int router_order_ready(struct router_pipeline* p, struct router_job* j) {
    if (!j->taken_us) return 0;
    if (j->cancelled || j->kind == ROUTER_DATA || j->kind == ROUTER_DATAGRAM) return 1; // DATA выдаёт только голова send_q.
    const struct SVC_ROUTE_HDR* h = (const struct SVC_ROUTE_HDR*)j->task.input;
    for (struct router_job* prior = p->active.head; prior != j; prior = prior->next) {
        if (prior->kind != j->kind || prior->cancelled) continue;
        const struct SVC_ROUTE_HDR* older = (const struct SVC_ROUTE_HDR*)prior->task.input;
        if (h->group_id == older->group_id && h->svc_id == older->svc_id &&
            !memcmp(h->src_ed, older->src_ed, 32) && !memcmp(h->dst_ed, older->dst_ed, 32)) return 0;
    }
    return 1;
}

static void router_commit_job(struct router_pipeline* p, struct router_job* j) {
    if (j->cancelled) return;
    struct route_task* t = &j->task;
    const struct SVC_ROUTE_HDR* h = (const struct SVC_ROUTE_HDR*)t->input;
    uint64_t delay = get_time_us() - j->taken_us;
    p->reorder_us += delay;
    if (delay > p->order_max_us) p->order_max_us = delay;
    DEBUG_TRACE(DEBUG_CATEGORY_ETCPROUTE, "router crypto done kind=%d svc=%u seq=%u worker=%u rc=%d order_wait_us=%llu",
                j->kind, h->svc_id, h->seq, t->worker, t->status, (unsigned long long)delay);
    if (j->kind == ROUTER_DATA) {
        if (t->status) {
            DEBUG_ERROR(DEBUG_CATEGORY_ETCPROUTE, "router encode failed svc=%u seq=%u, closing channel", h->svc_id, h->seq);
            router_close_and_notify(j->channel); return;
        }
        j->pending->encoded = t->output; t->output = NULL;
        j->pending->encoded_len = t->output_len;
        j->pending->ready_us = j->taken_us;
        router_send_kick(j->channel);
        return;
    }
    struct ETCP_CONN* link = j->link;
    if (link->close_requested || link->reset_count != j->link_reset) {
        DEBUG_DEBUG(DEBUG_CATEGORY_ETCPROUTE, "router stale crypto result after transport reset svc=%u", h->svc_id); return;
    }
    const uint8_t* ed = t->rx ? h->src_ed : h->dst_ed;
    struct ETCP_ROUTER_CONN* c = etcp_router_conn_lookup(p->inst, h->group_id, ed, h->svc_id);
    if (t->status) {
        if (t->rx && c && j->kind != ROUTER_DATAGRAM) c->c_sign_fail++;
        DEBUG_WARN(DEBUG_CATEGORY_ETCPROUTE, "router crypto failed rx=%u svc=%u seq=%u", t->rx, h->svc_id, h->seq);
        return;
    }
    if (t->format != router_crypto_format(p->inst, h->group_id)) {
        DEBUG_WARN(DEBUG_CATEGORY_ETCPROUTE, "router group format changed during crypto svc=%u", h->svc_id); return;
    }
    uint8_t x[32], verified[32];
    if ((t->rx || (t->mode & ROUTE_CRYPTO_ENCRYPT)) &&
        (router_peer_keys(p->inst, h->group_id, t->rx ? h->src_node_id : h->dst_node_id, ed, x, verified) ||
         memcmp(x, t->peer_x, 32) || memcmp(verified, t->peer_ed, 32))) {
        DEBUG_WARN(DEBUG_CATEGORY_ETCPROUTE, "router peer keys changed during crypto svc=%u", h->svc_id); return;
    }
    struct ll_entry* entry = j->entry;
    uint64_t before_replace = get_time_us();
    router_replace_packet(entry, t->output, t->output_len); t->output = NULL;
    h = (const struct SVC_ROUTE_HDR*)entry->dgram;
    if (t->rx) {
        uint64_t before_apply = get_time_us();
        uint32_t seq = h->seq;
        uint8_t svc = h->svc_id;
        ((struct SVC_ROUTE_HDR*)entry->dgram)->flags |= t->flags;
        j->entry = NULL;
        link->callbacks_running++;
        router_receive_local(link, entry);
        link->callbacks_running--;
        uint64_t now = get_time_us(), release = before_apply - before_replace, apply = now - before_apply;
        if (release > p->rx_release_max_us) p->rx_release_max_us = release;
        if (apply > p->rx_apply_max_us) p->rx_apply_max_us = apply;
        if (release + apply >= 10000 && now - p->last_slow_rx_us >= 1000000) {
            p->last_slow_rx_us = now;
            DEBUG_WARN(DEBUG_CATEGORY_ETCPROUTE, "router slow RX svc=%u seq=%u release_wire_us=%llu apply_us=%llu pending=%zu",
                       svc, seq, (unsigned long long)release, (unsigned long long)apply, p->rx.count);
        }
        return;
    }
    if (j->kind == ROUTER_DATAGRAM) {
        if (!router_datagram_allowed(p->inst,h,0)) return;
        uint8_t svc = h->svc_id;
        uint32_t seq = h->seq;
        if (router_source_send(link, entry, 0)) {
            DEBUG_WARN(DEBUG_CATEGORY_ETCPROUTE, "router DGRAM send failed svc=%u seq=%u",svc,seq);
            return;
        }
        j->entry = NULL;
        return;
    }
    uint8_t flags = h->flags & ~(ROUTER_FLAG_ENCRYPTED | ROUTER_FLAG_SIGNED);
    if (flags == ROUTER_FLAG_CLOSE ? c != NULL : (!c || c->reset_id != h->reset_id)) return;
    // Пока шло шифрование, мог уже прийти ответ на предыдущее сообщение.
    if (flags == ROUTER_FLAG_START && (c->peer_reset_id || c->hello_nonce != h->challenge)) return;
    if (flags == ROUTER_FLAG_RST && c->pending_challenge != h->challenge) return;
    int ack = router_is_ack(h);
    if (ack && c->peer_reset_id != h->peer_reset_id) return;
    uint32_t seq = h->seq;
    uint64_t epoch = h->reset_id;
    if (router_source_send(link, entry, 0)) {
        DEBUG_WARN(DEBUG_CATEGORY_ETCPROUTE, "router control send failed flags=%02x seq=%u", flags, seq); return;
    }
    j->entry = NULL;
    if (ack && !c->closed && c->reset_id == epoch) {
        if ((int32_t)(seq - c->last_sent_ack_seq) > 0) c->last_sent_ack_seq = seq;
        c->last_ack_sent_tb = get_time_tb(); c->c_ack_sent++;
        if (seq != c->rx_seq) router_schedule_ack(c, 0);
    }
}

static void router_pipeline_report(struct router_pipeline* p, uint64_t now) {
    if (now - p->since < 1000000) return;
    double seconds = (now - p->since) * 1e-6;
    uint64_t oldest = p->rx.head ? now - p->rx.head->arrived_us : 0;
    if (oldest >= 1000000)
        DEBUG_WARN(DEBUG_CATEGORY_ETCPROUTE, "router decoder lag: pending=%zu bytes=%zu oldest_ms=%llu in=%.1f/s out=%.1f/s",
            p->rx.count, p->rx.bytes, (unsigned long long)(oldest / 1000), p->arrivals / seconds, p->rx_done / seconds);
    DEBUG_DEBUG(DEBUG_CATEGORY_ETCPROUTE, "router crypto: rx_pending=%zu bytes=%zu peak=%llu oldest_us=%llu wait_max_us=%llu "
        "in=%.1f/s decode=%.1f/s encode=%.1f/s active=%zu/%u sign_us=%llu verify_us=%llu encrypt_us=%llu decrypt_us=%llu "
        "uasync_wait_us=%llu reorder_us=%llu reorder_max_us=%llu tx_order_max_us=%llu tx_transport_max_us=%llu "
        "rx_release_max_us=%llu rx_apply_max_us=%llu rx_window_rejected_total=%llu",
        p->rx.count, p->rx.bytes, (unsigned long long)p->rx_peak, (unsigned long long)oldest, (unsigned long long)p->max_rx_wait,
        p->arrivals / seconds, p->rx_done / seconds, p->tx_done / seconds, p->active.count, p->window,
        (unsigned long long)p->sign_us, (unsigned long long)p->verify_us, (unsigned long long)p->encrypt_us,
        (unsigned long long)p->decrypt_us, (unsigned long long)p->delivery_us, (unsigned long long)p->reorder_us,
        (unsigned long long)p->order_max_us, (unsigned long long)p->tx_order_max_us, (unsigned long long)p->max_transport_wait,
        (unsigned long long)p->rx_release_max_us, (unsigned long long)p->rx_apply_max_us, (unsigned long long)p->rx_rejected);
    p->since = now; p->rx_peak = p->rx.count;
    p->arrivals = p->rx_done = p->tx_done = p->sign_us = p->verify_us = p->encrypt_us = p->decrypt_us = 0;
    p->delivery_us = p->reorder_us = p->order_max_us = p->max_rx_wait = p->tx_order_max_us = p->max_transport_wait = 0;
    p->rx_release_max_us = p->rx_apply_max_us = 0;
}

static void router_results(void* arg, struct route_task* results) {
    struct router_pipeline* p = arg;
    uint64_t now = get_time_us();
    for (struct route_task* t = results; t; t = t->completed_next) {
        struct router_job* j = (struct router_job*)t;
        j->taken_us = now;
        p->delivery_us += now - t->finished_us;
        if (t->rx) { p->rx_done++; p->verify_us += t->signature_us; p->decrypt_us += t->cipher_us; }
        else { p->tx_done++; p->sign_us += t->signature_us; p->encrypt_us += t->cipher_us; }
    }
    /* Обработчик сервиса может закрыть канал, отменить задания или добавить новые данные. */
    struct router_job* prev = NULL;
    struct router_job* j = p->active.head;
    while (j) {
        if (!router_order_ready(p, j)) { prev = j; j = j->next; continue; }
        router_jobs_remove(&p->active, prev);
        router_release_rx(j); // До передачи в incoming_q и до callback, который может закрыть канал.
        router_commit_job(p, j);
        router_job_free(j);
        j = prev ? prev->next : p->active.head;
    }
    router_pipeline_report(p, get_time_us());
    if (p->controls.head || p->rx.head || p->tx_head || p->datagrams.head) router_schedule(p);
}

size_t etcp_router_crypto_pending(const struct UTUN_INSTANCE* inst) {
    const struct router_pipeline* p = inst ? inst->router_pipeline : NULL;
    return p ? p->rx.count + p->controls.count + p->active.count + p->datagrams.count : 0;
}

static void router_stop_pipeline(struct router_pipeline* p) {
    p->stopping = 1;
    if (p->notice_timer) { uasync_cancel_timeout(p->inst->ua, p->notice_timer); p->notice_timer = NULL; }
    uasync_cancel_work(&p->pump);
    route_workers_destroy(p->workers);
    p->workers = NULL;
    DEBUG_INFO(DEBUG_CATEGORY_ETCPROUTE, "router stop: rx=%zu control=%zu active=%zu", p->rx.count, p->controls.count, p->active.count);
    while (p->datagrams.head) router_job_free(router_jobs_remove(&p->datagrams, NULL));
    while (p->rx.head) router_job_free(router_jobs_remove(&p->rx, NULL));
    while (p->controls.head) router_job_free(router_jobs_remove(&p->controls, NULL));
    while (p->active.head) router_job_free(router_jobs_remove(&p->active, NULL));
}

// Управляющие пакеты используют ту же пару идентификаторов, что DATA.
static void router_control(struct ETCP_ROUTER_CONN* rconn, struct ETCP_CONN* conn, uint8_t flags,
                           uint64_t peer_id, uint64_t challenge, uint64_t echo, uint32_t rate) {
    if (!conn) conn = router_send_conn(rconn);
    if (!conn) {
        DEBUG_DEBUG(DEBUG_CATEGORY_ETCPROUTE, "router control: no route svc=%u", rconn->svc_id); return;
    }
    struct ll_entry* e = ll_alloc_lldgram(SVC_ROUTE_HDR_SIZE);
    if (!e) { DEBUG_ERROR(DEBUG_CATEGORY_ETCPROUTE, "router control: allocation failed"); return; }
    struct SVC_ROUTE_HDR* h = (struct SVC_ROUTE_HDR*)e->dgram;
    memset(h, 0, sizeof(*h));
    h->cmd = ETCP_ID_SVC_ROUTE; h->group_id = rconn->group_id;
    h->src_node_id = rconn->inst->node_id; h->dst_node_id = rconn->remote_node_id; h->svc_id = rconn->svc_id;
    memcpy(h->src_ed, rconn->inst->my_ed25519_pubkey, 32); memcpy(h->dst_ed, rconn->remote_ed, 32);
    h->flags = flags; h->reset_id = rconn->reset_id; h->peer_reset_id = peer_id; h->challenge = challenge;
    h->echo = echo; h->seq = rate;
    if (!rconn->peer_reset_id && (flags == ROUTER_FLAG_START || flags == ROUTER_FLAG_RST)) {
        rconn->initial_link = conn;
        rconn->initial_generation = conn->reset_count;
    }
    e->len = SVC_ROUTE_HDR_SIZE;
    DEBUG_DEBUG(DEBUG_CATEGORY_ETCPROUTE,
                "router control: tx group=%016llx peer=%016llx svc=%u flags=%02x local=%016llx remote=%016llx challenge=%016llx",
                (unsigned long long)rconn->group_id, (unsigned long long)rconn->remote_node_id, rconn->svc_id, flags,
                (unsigned long long)h->reset_id, (unsigned long long)peer_id, (unsigned long long)challenge);
    if (router_source_send(conn, e, 0) < 0) { DEBUG_WARN(DEBUG_CATEGORY_ETCPROUTE, "router control: send failed"); free_entry(e); }
}

static void router_send_ctrl(struct ETCP_ROUTER_CONN* rconn, uint8_t flags) {
    if (rconn->peer_reset_id) router_control(rconn, NULL, flags, rconn->peer_reset_id, 0, 0, 0);
}

static int router_random_id(uint64_t* id) {
    if (random_bytes((uint8_t*)id, sizeof(*id)) != 0 || !*id) {
        DEBUG_ERROR(DEBUG_CATEGORY_ETCPROUTE, "router: failed to generate nonzero session nonce");
        return -1;
    }
    return 0;
}

// Для транзита RTT первого линка недостаточно. Учитываем только путь через выбранного посредника.
static uint16_t router_start_rtt(struct ETCP_ROUTER_CONN* rconn, struct ETCP_CONN* conn) {
    if (!conn) return 0;
    uint16_t rtt = conn->rtt_last;
    if (memcmp(conn->peer_ed25519_pubkey, rconn->remote_ed, 32)) {
        struct TOPO_GROUP* group = topo_groups_find(rconn->inst->topo_groups, rconn->group_id);
        struct TOPO_GROUP_NODE* node = group ? topo_node_find_by_ed(group, rconn->remote_ed) : NULL;
        struct TOPO_NODEPATH* path;
        if (rconn->svc_id == ETCP_RT_ID_MEDIA_DELIVERY) {
            // conn_mgr мог подтвердить и другого посредника. Путь ищем по фактическому первому линку.
            struct ll_entry* e = node && node->paths ? node->paths->head : NULL;
            while (e && ((struct TOPO_NODEPATH*)e)->conn != conn) e = e->next;
            path = (struct TOPO_NODEPATH*)e;
        } else path = topo_node_best_path(node);
        if (!path || path->conn != conn) return 0;
        rtt = topo_path_rtt(path);
    }
    return rtt == UINT16_MAX ? 0 : rtt;
}

static void router_handshake_start(struct ETCP_ROUTER_CONN* rconn) {
    if (rconn->closed || rconn->peer_reset_id || rconn->handshake_timer) return;
    struct ETCP_CONN* conn = router_send_conn(rconn);
    uint32_t base = rconn->handshake_interval_tb;
    uint32_t delay;
    if (!base) {
        uint16_t rtt = router_start_rtt(rconn, conn);
        base = rtt ? 2u * rtt : ROUTER_START_DEFAULT_TB;
        if (base < ROUTER_START_MIN_TB) base = ROUTER_START_MIN_TB;
        delay = base;
        DEBUG_DEBUG(DEBUG_CATEGORY_ETCPROUTE, "router START: peer=%016llx svc=%u rtt_tb=%u first_retry_tb=%u next=%016llx",
                    (unsigned long long)rconn->remote_node_id, rconn->svc_id, rtt, delay, (unsigned long long)(conn ? conn->peer_node_id : 0));
    } else {
        // Разносим повторы разных каналов. Если уже 2 RTT больше лимита, не сокращаем интервал.
        if (base < ROUTER_START_BACKOFF_LIMIT_TB) {
            base *= 2;
            if (base > ROUTER_START_BACKOFF_LIMIT_TB) base = ROUTER_START_BACKOFF_LIMIT_TB;
        }
        delay = base - base / 10 + rand() % (base / 5 + 1);
        if (base > ROUTER_START_BACKOFF_LIMIT_TB) delay = base;
        else if (delay > ROUTER_START_BACKOFF_LIMIT_TB) delay = ROUTER_START_BACKOFF_LIMIT_TB;
        DEBUG_DEBUG(DEBUG_CATEGORY_ETCPROUTE, "router START retry: peer=%016llx svc=%u route=%d base_tb=%u next_retry_tb=%u",
                    (unsigned long long)rconn->remote_node_id, rconn->svc_id, conn != NULL, base, delay);
    }
    uint64_t now = get_time_tb();
    if (!rconn->hello_nonce || now - rconn->hello_started_tb >= ROUTER_CHALLENGE_LIFETIME_TB) {
        if (router_random_id(&rconn->hello_nonce)) return;
        rconn->hello_started_tb = now;
    }
    if (rconn->pressure_until_tb > now) {
        delay = (uint32_t)(rconn->pressure_until_tb - now);
        DEBUG_DEBUG(DEBUG_CATEGORY_ETCPROUTE, "router START deferred svc=%u delay_ms=%u", rconn->svc_id, delay / 10);
    } else router_control(rconn, conn, ROUTER_FLAG_START, 0, rconn->hello_nonce, 0, 0);
    if (rconn->route_deadline_tb) {
        uint64_t remaining = rconn->route_deadline_tb > now ? rconn->route_deadline_tb - now : 1;
        if (remaining < delay) delay = (uint32_t)remaining;
    }
    rconn->handshake_interval_tb = base;
    rconn->handshake_timer = uasync_set_timeout(rconn->inst->ua, delay, rconn, router_handshake_timer_cb, "router_handshake");
    if (!rconn->handshake_timer) DEBUG_ERROR(DEBUG_CATEGORY_ETCPROUTE, "router START: failed to arm retry svc=%u", rconn->svc_id);
}

static void router_handshake_timer_cb(void* arg) {
    struct ETCP_ROUTER_CONN* rconn = arg;
    rconn->handshake_timer = NULL;
    if (rconn->closed || rconn->peer_reset_id) return;
    if (rconn->route_deadline_tb && get_time_tb() >= rconn->route_deadline_tb) {
        DEBUG_WARN(DEBUG_CATEGORY_ETCPROUTE, "router recovery handshake expired peer=%016llx svc=%u epoch=%016llx",
                   (unsigned long long)rconn->remote_node_id, rconn->svc_id, (unsigned long long)rconn->reset_id);
        router_close_and_notify(rconn);
        return;
    }
    router_handshake_start(rconn);
}

// Незнакомый идентификатор не сбрасывает рабочую сессию: сначала проверяем живость challenge/echo.
static void router_challenge_peer(struct ETCP_ROUTER_CONN* rconn, struct ETCP_CONN* conn, uint64_t peer_id,
                                  uint64_t echo, uint32_t rate) {
    uint64_t now = get_time_tb();
    if (rconn->pending_peer_id && now - rconn->challenge_sent_tb < ROUTER_CHALLENGE_INTERVAL_TB) return;
    int pending = rconn->pending_peer_id == peer_id && now - rconn->challenge_started_tb < ROUTER_CHALLENGE_LIFETIME_TB;
    if (!pending) {
        if (router_random_id(&rconn->pending_challenge) != 0) return;
        rconn->pending_peer_id = peer_id; rconn->challenge_started_tb = now;
    }
    rconn->challenge_sent_tb = now;
    DEBUG_DEBUG(DEBUG_CATEGORY_ETCPROUTE, "router challenge: peer=%016llx svc=%u candidate=%016llx nonce=%016llx "
        "repeat=%d age_ms=%llu lifetime_ms=%u",
        (unsigned long long)rconn->remote_node_id, rconn->svc_id, (unsigned long long)peer_id,
        (unsigned long long)rconn->pending_challenge, pending,
        (unsigned long long)((now - rconn->challenge_started_tb) / 10), ROUTER_CHALLENGE_LIFETIME_TB / 10);
    router_control(rconn, conn, ROUTER_FLAG_RST, peer_id, rconn->pending_challenge, echo, rate);
}

/* Вызывается после проверки собственного nonce. Смена встречной эпохи сохраняет локальный ID. */
static void router_install_peer(struct ETCP_ROUTER_CONN* rconn, const struct SVC_ROUTE_HDR* h, uint32_t initial_Bps) {
    uint64_t previous = rconn->peer_reset_id;
    uint64_t peer_id = h->reset_id;
    rconn->pending_peer_id = 0; rconn->pending_challenge = 0; rconn->challenge_started_tb = rconn->challenge_sent_tb = 0;
    if (previous == peer_id) return;
    if (previous && router_conn_reset(rconn) != 0) { router_close_and_notify(rconn); return; }
    rconn->handshake_interval_tb = 0;
    if (rconn->handshake_timer) { uasync_cancel_timeout(rconn->inst->ua, rconn->handshake_timer); rconn->handshake_timer = NULL; }
    rconn->peer_reset_id = peer_id;
    if (!rconn->no_route) rconn->route_deadline_tb = 0;
    rconn->hello_nonce = 0;
    rconn->initial_Bps = initial_Bps;
    if (rconn->svc_id == ETCP_RT_ID_MEDIA_DELIVERY && rconn->inst->md.trace_routes)
        DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "MD_ROUTE t=%llu stage=session epoch=%llx queued=%d",
                    (unsigned long long)get_time_us(),(unsigned long long)rconn->reset_id,queue_entry_count(rconn->send_q));
    DEBUG_INFO(DEBUG_CATEGORY_ETCPROUTE,
               "router session: group=%016llx peer=%016llx svc=%u local=%016llx remote=%016llx previous=%016llx",
               (unsigned long long)rconn->group_id, (unsigned long long)rconn->remote_node_id, rconn->svc_id,
               (unsigned long long)rconn->reset_id, (unsigned long long)peer_id, (unsigned long long)previous);
    if (previous) router_send_close_to_service(rconn);
    if (!rconn->closed) router_send_kick(rconn);
}

// Только ответ на наш свежий challenge разрешает сменить пару эпох. Свой id сохраняем:
// иначе два конца бесконечно перезапускали бы друг друга.
static void router_confirm_peer(struct ETCP_ROUTER_CONN* rconn, const struct SVC_ROUTE_HDR* h) {
    uint64_t age = get_time_tb() - rconn->challenge_started_tb;
    if (h->peer_reset_id != rconn->reset_id || !h->challenge || h->challenge != rconn->pending_challenge
        || h->reset_id != rconn->pending_peer_id || age >= ROUTER_CHALLENGE_LIFETIME_TB) {
        DEBUG_DEBUG(DEBUG_CATEGORY_ETCPROUTE, "router confirm: stale response peer=%016llx svc=%u "
            "received=%016llx/%016llx/%016llx expected=%016llx/%016llx/%016llx age_ms=%llu expired=%d",
            (unsigned long long)rconn->remote_node_id, rconn->svc_id,
            (unsigned long long)h->reset_id, (unsigned long long)h->peer_reset_id, (unsigned long long)h->challenge,
            (unsigned long long)rconn->pending_peer_id, (unsigned long long)rconn->reset_id,
            (unsigned long long)rconn->pending_challenge, (unsigned long long)(age / 10), age >= ROUTER_CHALLENGE_LIFETIME_TB);
        return;
    }
    router_install_peer(rconn, h, h->flags & ROUTER_FLAG_START ? h->seq : 0);
}

// Доставить локальному сервису событие закрытия conn (пустая кодограмма ROUTER_SVC_HDR_SIZE).
static void router_send_close_to_service(struct ETCP_ROUTER_CONN* rconn) {
    struct UTUN_INSTANCE* inst = rconn->inst;
    const struct router_tx_policy* policy = inst->router_bindings.tx_policy[rconn->svc_id];
    if (policy && policy->closed) policy->closed(inst, rconn->group_id, rconn->remote_ed);
    etcp_recv_fn cb = inst->router_bindings.callbacks[rconn->svc_id];
    if (!cb) return;
    struct ll_entry* e = queue_entry_new(0);
    if (!e) { DEBUG_ERROR(DEBUG_CATEGORY_ETCPROUTE, "router close notification allocation failed svc=%u", rconn->svc_id); return; }
    e->dgram = u_malloc(ROUTER_SVC_HDR_SIZE);
    if (!e->dgram) {
        DEBUG_ERROR(DEBUG_CATEGORY_ETCPROUTE, "router close notification payload allocation failed svc=%u", rconn->svc_id);
        queue_entry_free(e); return;
    }
    e->dgram[0] = rconn->svc_id;
    memcpy(e->dgram + ROUTER_SVC_SRC_ED_OFF, rconn->remote_ed, 32); memcpy(e->dgram + ROUTER_SVC_DST_ED_OFF, inst->my_ed25519_pubkey, 32);
    e->dgram[ROUTER_SVC_FLAGS_OFF] = 0;
    memcpy(e->dgram + ROUTER_SVC_GROUP_OFF, &rconn->group_id, 8);
    e->len = ROUTER_SVC_HDR_SIZE;
    DEBUG_INFO(DEBUG_CATEGORY_ETCPROUTE, "router_close_svc: svc_id=%u remote=%016llx",
               rconn->svc_id, (unsigned long long)rconn->remote_node_id);
    struct ETCP_CONN local = {.instance = inst, .peer_node_id = inst->node_id};
    cb(&local, e);
}

// Финальный шаг закрытия: освобождает ll entry (вызывается через uasync_call_soon, уже вне очередей).
static void router_close_finalize(void* arg) {
    struct ETCP_ROUTER_CONN* rconn = (struct ETCP_ROUTER_CONN*)arg;
    queue_entry_free(&rconn->ll);
}

static void router_send_queue_free(void* arg) { queue_free(arg); }

// Отменить таймеры/waiter и освободить все очереди rconn (общий код для close/restart).
static void router_conn_free_queues(struct ETCP_ROUTER_CONN* rconn) {
    struct UTUN_INSTANCE* inst = rconn->inst;
    // Подтверждение новой эпохи может сопровождаться уже принятыми DATA новой сессии.
    if (rconn->send_q && !rconn->closed) router_forget_channel(rconn);
    uasync_cancel_work(&rconn->pair_wake);
    router_pair_detach(rconn);
    if (rconn->send_request) etcp_router_cancel_request(rconn->send_request);
    if (rconn->receive_pump) { uasync_call_soon_cancel(inst->ua, rconn->receive_pump); rconn->receive_pump = NULL; }
    rconn->handshake_interval_tb = 0;
    if (rconn->handshake_timer) { uasync_cancel_timeout(inst->ua, rconn->handshake_timer); rconn->handshake_timer = NULL; }
    if (rconn->ack_timer)      { uasync_cancel_timeout(inst->ua, rconn->ack_timer); rconn->ack_timer = NULL; }
    if (rconn->watchdog_timer) { uasync_cancel_timeout(inst->ua, rconn->watchdog_timer); rconn->watchdog_timer = NULL; }
    if (rconn->no_route_timer) { uasync_cancel_timeout(inst->ua, rconn->no_route_timer); rconn->no_route_timer = NULL; }
    if (rconn->retrans_timer)  { uasync_cancel_timeout(inst->ua, rconn->retrans_timer); rconn->retrans_timer = NULL; }
    router_cancel_send_waiter(rconn);
    struct ll_entry* f;
    if (rconn->send_q) {
        // Освобождение очереди не должно запускать производителей новых данных.
        queue_set_threshold(rconn->send_q, -1, 0);
        while ((f = queue_data_get(rconn->send_q)) != NULL) {
            if (f->size >= sizeof(struct router_pending)) u_free(((struct router_pending*)f->data)->encoded);
            free_entry(f);
        }
        // Producer callback может закрыть/перезапустить rconn внутри queue_data_get(send_q).
        uasync_call_soon(inst->ua, rconn->send_q, router_send_queue_free); rconn->send_q = NULL;
    }
    if (rconn->recv_q) {
        while ((f = queue_data_get(rconn->recv_q)) != NULL) { queue_dgram_free(f); queue_entry_free(f); }
        queue_free(rconn->recv_q); rconn->recv_q = NULL;
    }
    if (rconn->inflight_q) {
        while ((f = queue_data_get(rconn->inflight_q)) != NULL) {
            struct ROUTER_INFLIGHT* inf = (struct ROUTER_INFLIGHT*)f;
            if (inf->dgram) u_free(inf->dgram);
            u_free(inf);
        }
        queue_free(rconn->inflight_q); rconn->inflight_q = NULL;
    }
    if (rconn->incoming_q) {
        while ((f = queue_data_get(rconn->incoming_q)) != NULL) { queue_dgram_free(f); queue_entry_free(f); }
        queue_resume_callback(rconn->incoming_q);
        queue_free(rconn->incoming_q); rconn->incoming_q = NULL;
    }
}

// Пересоздать очереди и сбросить всё состояние rconn (кроме identity: group/remote/svc/ll.data/inst/reset_id/last_dgram_ts).
static int router_conn_reset(struct ETCP_ROUTER_CONN* rconn) {
    router_conn_free_queues(rconn);

    rconn->send_q     = queue_new(rconn->inst->ua, 0, 0, 0, "router_send_q");
    rconn->recv_q     = queue_new(rconn->inst->ua, ROUTER_RECVQ_HASH_SIZE, 0, 4, "router_recv_q");
    rconn->inflight_q = queue_new(rconn->inst->ua, ROUTER_INFLIGHT_HASH_SIZE, 0, 4, "router_inflight_q");
    rconn->incoming_q = queue_new(rconn->inst->ua, 0, 0, 0, "router_incoming_q");
    if (!rconn->send_q || !rconn->recv_q || !rconn->inflight_q || !rconn->incoming_q) {
        DEBUG_ERROR(DEBUG_CATEGORY_ETCPROUTE, "router reset: queue allocation failed");
        router_conn_free_queues(rconn); return -1;
    }
    unsigned send_limit = ROUTER_MAX_SEND_Q_PACKETS;
    if (rconn->svc_id == ETCP_RT_ID_MEDIA_DELIVERY && rconn->inst->router_pipeline->window < send_limit)
        send_limit = rconn->inst->router_pipeline->window;
    queue_set_threshold(rconn->send_q, send_limit - 1, 0);
    queue_set_callback(rconn->incoming_q, router_incoming_q_cb, rconn);
    queue_set_threshold(rconn->incoming_q, 0, 0);
    rconn->receive_blocked = 0;
    rconn->peer_receive_blocked = 0;
    rconn->recv_conn = NULL;

    rconn->rtt = 0; rconn->rtt_jitter = 0; rconn->delivery_rtt_us = 0;
    rconn->max_inflight = router_default_window(rconn->svc_id);
    rconn->inflight_limit = rconn->max_inflight;
    rconn->minrtt = MINRTT_DEFAULT_TB;
    memset(rconn->minrtt_window, 0, sizeof(rconn->minrtt_window));
    memset(rconn->minrtt_window_tb, 0, sizeof(rconn->minrtt_window_tb));
    rconn->minrtt_window_idx = 0; rconn->minrtt_window_count = 0; rconn->minrtt_probe = 0;
    rconn->last_inflight_loaded_tb = 0; rconn->last_inflight_unloaded_tb = 0; rconn->inflight_was_loaded = 0;
    rconn->last_recv_pkt_ts = 0; rconn->last_recv_pkt_local_tb = 0; rconn->last_recv_updated = 0;

    rconn->tx_seq = 0; rconn->tx_sent = 0; rconn->rx_seq = 0; rconn->tx_acked = 0;
    rconn->retrans_seq = 0; rconn->retrans_end = 0;
    rconn->last_sent_ack_seq = 0; rconn->last_ack_sent_tb = 0;
    rconn->send_blocked = 0; rconn->start_sent = 0;
    rconn->peer_reset_id = 0;
    rconn->pending_peer_id = rconn->pending_challenge = rconn->challenge_started_tb = rconn->challenge_sent_tb = 0;
    rconn->hello_nonce = rconn->hello_started_tb = rconn->confirm_nonce = rconn->pressure_until_tb = 0;
    rconn->initial_Bps = rconn->rx_path_bytes = 0;
    rconn->route_deadline_tb = 0; rconn->no_route = 0; rconn->no_route_timer = NULL; rconn->no_ack_count = 0; rconn->closed = 0;
    rconn->c_pkts_sent = 0; rconn->c_pkts_send_err = 0; rconn->c_pkts_rcvd = 0;
    rconn->c_ack_sent = 0; rconn->c_ack_carried = 0; rconn->c_ack_recv = 0; rconn->c_retrans_done = 0;
    rconn->c_dup_dropped = 0; rconn->c_oob_dropped = 0; rconn->c_stale_ack = 0; rconn->c_sign_fail = 0;
    rconn->last_ack_changed_tb = 0;
    rconn->retrans_due_tb = 0; rconn->retrans_srtt_tb = 0; rconn->retrans_rttvar_tb = 0; rconn->retrans_started = 0;
    route_tx_meter_reset(&rconn->delivery, get_time_us());
    return 0;
}

// Снять канал с реестра, уведомить сервис/пира, очистить очереди/таймеры; само ll освободить через call_soon.
static void router_close_and_notify(struct ETCP_ROUTER_CONN* rconn) {
    if (!rconn || rconn->closed) return;
    struct UTUN_INSTANCE* inst = rconn->inst;
    rconn->closed = 1;
    router_forget_channel(rconn);
    router_cancel_jobs(inst, NULL, &rconn->group_id, rconn->remote_ed, rconn->svc_id);
    // Callback может закрыть группу или открыть новый канал с тем же ключом.
    if (inst->router_conns) queue_remove_data(inst->router_conns, &rconn->ll);
    router_send_close_to_service(rconn);
    // Отправляем CLOSE удалённой стороне + снимаем waiter отправки
    if (!inst->router_pipeline->stopping && router_send_conn(rconn)) router_send_ctrl(rconn, ROUTER_FLAG_CLOSE);
    router_conn_free_queues(rconn);
    DEBUG_INFO(DEBUG_CATEGORY_ETCPROUTE, "router_conn: closed group=%016llx remote=%016llx svc_id=%u",
               (unsigned long long)rconn->group_id, (unsigned long long)rconn->remote_node_id, rconn->svc_id);
    uasync_call_soon(inst->ua, rconn, router_close_finalize);
}

// Пометить отсутствие маршрута и взвести таймер повторных проверок (идемпотентно).
static void router_set_no_route(struct ETCP_ROUTER_CONN* rconn) {
    if (rconn->no_route) return;
    rconn->no_route = 1;
    DEBUG_WARN(DEBUG_CATEGORY_ETCPROUTE, "router: no route to %016llx svc_id=%u group=%016llx — send_q=%d queued, will retry",
               (unsigned long long)rconn->remote_node_id, rconn->svc_id,
               (unsigned long long)rconn->group_id, queue_entry_count(rconn->send_q));
    if (!rconn->no_route_timer)
        rconn->no_route_timer = uasync_set_timeout(rconn->inst->ua,
            ROUTER_NO_ROUTE_RETRY_TB, rconn, router_no_route_retry_cb, "router_no_route");
}

// Попытаться продвинуть отправку: зарегистрировать waiter на send_input_q, если есть что слать.
// Для занятой криптографии продолжение приходит через router_results, без опроса свободного транспорта.
static void router_send_kick(struct ETCP_ROUTER_CONN* rconn) {
    if (rconn->closed || rconn->no_route || rconn->send_producing) return;
    if (!rconn->peer_reset_id) {
        if (queue_entry_count(rconn->send_q) || rconn->send_request) {
            router_handshake_start(rconn);
        }
        return;
    }
    int retry = rconn->retrans_seq != rconn->retrans_end;
    if (rconn->peer_receive_blocked && !retry) return;
    if (!retry && queue_entry_count(rconn->send_q) == 0 && !rconn->send_request) return;
    if (!retry && queue_entry_count(rconn->inflight_q) >= (int)router_effective_max_inflight(rconn)) {
        rconn->send_blocked = 1;
        return;
    }
    struct ETCP_CONN* conn = router_send_conn(rconn);
    if (!conn || !conn->send_input_q || conn->state == 2) { router_cancel_send_waiter(rconn); router_set_no_route(rconn); return; }
    if (rconn->send_waiter_q != conn->send_input_q) router_cancel_send_waiter(rconn);
    if (!router_pair_attach(rconn, conn)) return;
    if (!retry && !router_pair_room(rconn, rconn->send_q->head ? rconn->send_q->head->len : 1, 0)) return;
    if (!retry && rconn->send_q->head) {
        struct router_pending* head = (struct router_pending*)rconn->send_q->head->data;
        if (head->mode && head->encoded && !head->head_us) {
            head->head_us = get_time_us();
            struct router_pipeline* p = rconn->inst->router_pipeline;
            uint64_t delay = head->head_us - head->ready_us;
            if (delay > p->tx_order_max_us) p->tx_order_max_us = delay;
        }
        if (head->mode && !head->encoded) {
            struct router_pipeline* p = rconn->inst->router_pipeline;
            if (p->stopping) return;
            if (head->started || !conn->send_input_q->count) {
                if (router_can_prepare(rconn)) {
                    router_tx_wait(p, rconn);
                    router_schedule(p);
                }
                return;
            }
        }
    }
    if (rconn->send_waiter.internal || rconn->send_waiter.call_soon_id) return;
    rconn->send_waiter_q = conn->send_input_q;
    if (queue_waiter_wait(conn->send_input_q, &rconn->send_waiter, router_send_drain_cb, rconn) < 0)
        DEBUG_ERROR(DEBUG_CATEGORY_ETCPROUTE, "router send: waiter registration failed svc=%u", rconn->svc_id);
}

// Waiter-коллбэк: send_input_q опустел → шлём один готовый пакет, при необходимости
// снова встаём в хвост (round-robin). Успешно отправленный пакет кладём в inflight_q для ретрансмита.
static void router_send_drain_cb(struct ll_queue* q, void* arg) {
    struct ETCP_ROUTER_CONN* rconn = arg;
    rconn->send_waiter_q = NULL;
    if (rconn->closed || rconn->no_route) return;
    if (!router_allowed(rconn->inst, rconn->group_id, rconn->remote_ed, rconn->svc_id)) {
        router_close_and_notify(rconn); return;
    }
    struct ETCP_CONN* conn = router_send_conn(rconn);
    if (!conn || conn->send_input_q != q) { router_send_kick(rconn); return; }
    if (!router_pair_attach(rconn, conn)) return;
    int retry_pending = rconn->retrans_seq != rconn->retrans_end;
    while (rconn->retrans_seq != rconn->retrans_end) {
        uint32_t seq = rconn->retrans_seq;
        struct ROUTER_INFLIGHT* inf = (struct ROUTER_INFLIGHT*)queue_find_data_by_index(rconn->inflight_q, &seq);
        if (!inf) { rconn->retrans_seq++; continue; }
        if (get_time_tb() - inf->last_sent_tb < router_retrans_rto(rconn)) { rconn->retrans_seq++; continue; }
        if (router_retransmit_one(rconn, inf) != 0) return;
        rconn->retrans_seq++;
        router_retrans_schedule(rconn);
        router_send_kick(rconn);
        return;
    }
    if (retry_pending) router_retrans_schedule(rconn);
    if (rconn->peer_receive_blocked) return;
    if (queue_entry_count(rconn->inflight_q) >= (int)router_effective_max_inflight(rconn)) {
        rconn->send_blocked = 1;
        return;
    }
    if (!rconn->send_q->head && rconn->send_request) {
        struct router_send_request *h = rconn->send_request;
        void (*ready)(struct ETCP_ROUTER_CONN*, void*) = h->ready;
        void *context = h->arg;
        uint64_t local = rconn->reset_id, peer = rconn->peer_reset_id;
        DEBUG_DEBUG(DEBUG_CATEGORY_ETCPROUTE, "router producer ready svc=%u waited_us=%llu inflight=%d/%u",
                    rconn->svc_id, (unsigned long long)(get_time_us() - h->since_us),
                    queue_entry_count(rconn->inflight_q), router_effective_max_inflight(rconn));
        rconn->send_request = NULL; memset(h, 0, sizeof(*h));
        rconn->send_producing = 1;
        ready(rconn, context);
        rconn->send_producing = 0;
        if (rconn->closed) return;
        if (rconn->reset_id != local || rconn->peer_reset_id != peer || router_send_conn(rconn) != conn) {
            router_send_kick(rconn); return;
        }
    }
    struct ll_entry* pending = rconn->send_q->head;
    if (!pending) { rconn->send_blocked = 0; router_send_watchdog_disarm(rconn); return; }
    if (!router_pair_room(rconn, pending->len, 0)) return;
    rconn->send_blocked = 0;
    struct router_pending* packet = (struct router_pending*)pending->data;
    if (packet->mode && !packet->encoded) { router_send_kick(rconn); return; }
    if (packet->mode && !packet->head_us) packet->head_us = get_time_us();
    if (packet->mode && router_crypto_format(rconn->inst, rconn->group_id) == ROUTE_CRYPTO_CHAT) {
        uint8_t x[32], ed[32];
        if (router_peer_keys(rconn->inst, rconn->group_id, rconn->remote_node_id, rconn->remote_ed, x, ed)) {
            router_close_and_notify(rconn); return;
        }
    }
    struct ll_entry* e = queue_entry_new(0);
    struct ROUTER_INFLIGHT* inf = u_calloc(1, sizeof(*inf));
    if (!e || !inf) {
        DEBUG_ERROR(DEBUG_CATEGORY_ETCPROUTE, "router send: allocation failed; packet retained");
        if (e) free_entry(e);
        u_free(inf);
        return;
    }
    size_t len;
    if (packet->mode) {
        len = packet->encoded_len;
        inf->dgram = packet->encoded;
    } else if (router_build_packet(rconn, pending, &inf->dgram, &len) != 0) { free_entry(e); u_free(inf); return; }
    e->dgram = u_malloc(len);
    if (!e->dgram) {
        DEBUG_ERROR(DEBUG_CATEGORY_ETCPROUTE, "router send: wire copy failed; packet retained");
        free_entry(e); if (!packet->mode) u_free(inf->dgram); u_free(inf); return;
    }
    memcpy(e->dgram, inf->dgram, len); e->len = len;
    inf->seq = ((struct router_pending*)pending->data)->seq; inf->ll.size = 4; inf->ll.len = pending->len;
    inf->enqueued_us = ((struct router_pending*)pending->data)->enqueued_us;
    inf->dgram_len = len; inf->last_sent_tb = get_time_tb(); inf->send_count = 1;
    inf->pair_serial = ++rconn->inst->router_pipeline->serial;
    uint32_t seq = inf->seq;
    queue_data_put_with_index(rconn->inflight_q, &inf->ll);
    rconn->tx_sent = seq + 1;
    // После перехода в inflight буфер принадлежит только inf. Синхронный callback может сбросить канал.
    uint64_t local_id = rconn->reset_id, peer_id = rconn->peer_reset_id;
    if (rconn->svc_id == ETCP_RT_ID_MEDIA_DELIVERY && rconn->inst->md.trace_routes && pending->len <= 512)
        DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "MD_ROUTE t=%llu stage=dispatch epoch=%llx seq=%u encoded_us=%llu head_us=%llu",
                    (unsigned long long)get_time_us(),(unsigned long long)local_id,seq,
                    (unsigned long long)packet->ready_us,(unsigned long long)packet->head_us);
    const struct SVC_ROUTE_HDR* hdr = (const struct SVC_ROUTE_HDR*)inf->dgram;
    int carries_ack = hdr->flags & ROUTER_FLAG_DATA_ACK;
    uint32_t carried_seq = (uint32_t)hdr->challenge;
    packet->encoded = NULL;
    int submitted = router_source_send(conn, e, 0);
    if (rconn->closed || rconn->reset_id != local_id || rconn->peer_reset_id != peer_id) {
        if (submitted) free_entry(e);
        return;
    }
    if (submitted) {
        DEBUG_WARN(DEBUG_CATEGORY_ETCPROUTE, "router send failed svc=%u seq=%u; packet retained", rconn->svc_id, seq);
        rconn->tx_sent = seq;
        queue_remove_data(rconn->inflight_q, &inf->ll);
        if (packet->mode) packet->encoded = inf->dgram;
        else u_free(inf->dgram);
        free_entry(e); u_free(inf); rconn->c_pkts_send_err++;
        return;
    }
    // Подготовка и шифрование могут ждать свободного окна. Таймер снимаем только после успешной отправки.
    if (carries_ack && (int32_t)(carried_seq - rconn->last_sent_ack_seq) > 0) {
        rconn->last_sent_ack_seq = carried_seq;
        rconn->last_ack_sent_tb = get_time_tb();
        rconn->c_ack_carried++;
        if (carried_seq == rconn->rx_seq && !rconn->receive_blocked) {
            rconn->last_recv_updated = 0;
            if (rconn->ack_timer) {
                uasync_cancel_timeout(rconn->inst->ua, rconn->ack_timer);
                rconn->ack_timer = NULL;
            }
        }
        DEBUG_TRACE(DEBUG_CATEGORY_TRAFFIC, "router ACK carried svc=%u seq=%u ack=%u peer=%016llx total=%u",
                    rconn->svc_id, seq, carried_seq, (unsigned long long)rconn->remote_node_id, rconn->c_ack_carried);
    }
    int first_inflight = queue_entry_count(rconn->inflight_q) == 1;
    if (first_inflight) {
        uint64_t now = get_time_tb();
        if (!rconn->inst->router_bindings.tx_policy[rconn->svc_id]) rconn->last_ack_changed_tb = now;
        rconn->no_ack_count = 0;
        rconn->retrans_due_tb = now + router_retrans_rto(rconn);
    }
    if (packet->mode) {
        struct router_pipeline* p = rconn->inst->router_pipeline;
        uint64_t wait = get_time_us() - packet->head_us;
        if (wait > p->max_transport_wait) p->max_transport_wait = wait;
        rconn->prepared_bytes -= pending->len;
        router_release_tx(rconn, 1);
    }
    free_entry(queue_data_get(rconn->send_q));
    if (rconn->closed || rconn->reset_id != local_id || rconn->peer_reset_id != peer_id) return;
    rconn->c_pkts_sent++;
    rconn->last_dgram_ts = get_current_timestamp();
    if (first_inflight || !rconn->retrans_timer) router_retrans_schedule(rconn);
    router_track_inflight_state(rconn);
    DEBUG_TRACE(DEBUG_CATEGORY_ETCPROUTE, "router sent: peer=%016llx svc=%u seq=%u acked=%u inflight=%d pending=%d",
                (unsigned long long)rconn->remote_node_id, rconn->svc_id, seq, rconn->tx_acked,
                queue_entry_count(rconn->inflight_q), queue_entry_count(rconn->send_q));
    router_send_kick(rconn);
}

// DEBUG-watchdog: медленная (500мс) проверка инварианта drain. Если send_q непуст,
// канал свободен, но waiter не зарегистрирован — инвариант нарушен: логируем и форсируем kick.
static void router_send_watchdog_cb(void* arg) {
    struct ETCP_ROUTER_CONN* rconn = (struct ETCP_ROUTER_CONN*)arg;
    rconn->watchdog_timer = NULL;
    if (rconn->closed) return;
    if (queue_entry_count(rconn->send_q) == 0 && !rconn->send_request) return;
    // Маршрут мог смениться, пока waiter остаётся на занятой очереди прежнего next hop.
    if (rconn->peer_reset_id && !rconn->no_route) router_send_kick(rconn);
    if ((queue_entry_count(rconn->send_q) > 0 || rconn->send_request) && !rconn->watchdog_timer)
        rconn->watchdog_timer = uasync_set_timeout(rconn->inst->ua,
            ROUTER_SEND_WATCHDOG_TB, rconn, router_send_watchdog_cb, "router_send_watchdog");
}

// Взвести watchdog пока send_q непуст (страховка от пропущенного re-arm).
static void router_send_watchdog_arm(struct ETCP_ROUTER_CONN* rconn) {
    if (rconn->watchdog_timer || (queue_entry_count(rconn->send_q) == 0 && !rconn->send_request)) return;
    rconn->watchdog_timer = uasync_set_timeout(rconn->inst->ua,
        ROUTER_SEND_WATCHDOG_TB, rconn, router_send_watchdog_cb, "router_send_watchdog");
}

// Снять watchdog когда send_q опустел.
static void router_send_watchdog_disarm(struct ETCP_ROUTER_CONN* rconn) {
    if (rconn->watchdog_timer) { uasync_cancel_timeout(rconn->inst->ua, rconn->watchdog_timer); rconn->watchdog_timer = NULL; }
}

// Таймер повторной проверки маршрута (20ms): при появлении — снять no_route и возобновить отправку.
static void router_no_route_retry_cb(void* arg) {
    struct ETCP_ROUTER_CONN* rconn = (struct ETCP_ROUTER_CONN*)arg;
    if (rconn->closed) return;
    rconn->no_route_timer = NULL;
    if (rconn->route_deadline_tb && get_time_tb() >= rconn->route_deadline_tb) {
        DEBUG_WARN(DEBUG_CATEGORY_ETCPROUTE, "router route recovery expired peer=%016llx svc=%u epoch=%016llx",
                   (unsigned long long)rconn->remote_node_id, rconn->svc_id, (unsigned long long)rconn->reset_id);
        router_close_and_notify(rconn);
        return;
    }
    struct ETCP_CONN* link = router_send_conn(rconn);
    if (link && !link->close_requested && link->state != 2 && link->send_input_q) {
        if (rconn->peer_reset_id || (!rconn->send_q->head && !rconn->send_request)) rconn->route_deadline_tb = 0;
        DEBUG_INFO(DEBUG_CATEGORY_ETCPROUTE, "router: route appeared for %016llx svc_id=%u, resuming send_q=%d",
                   (unsigned long long)rconn->remote_node_id, rconn->svc_id, queue_entry_count(rconn->send_q));
        rconn->no_route = 0;
        router_send_kick(rconn);
        return;
    }
    rconn->no_route_timer = uasync_set_timeout(rconn->inst->ua,
        ROUTER_NO_ROUTE_RETRY_TB, rconn, router_no_route_retry_cb, "router_no_route");
    if (!rconn->no_route_timer) {
        DEBUG_ERROR(DEBUG_CATEGORY_ETCPROUTE, "router: failed to rearm route recovery svc=%u", rconn->svc_id);
        router_close_and_notify(rconn);
    }
}

// ====================================================================
// Ретрансмиты
// ====================================================================

// Отправить повторно один inflight-пакет (финальный wire-пакет уже закодирован — шлём копию как есть).
static int router_retransmit_one(struct ETCP_ROUTER_CONN* rconn, struct ROUTER_INFLIGHT* inf) {
    struct ETCP_CONN* conn = router_send_conn(rconn);
    if (!conn) {
        DEBUG_WARN(DEBUG_CATEGORY_ETCPROUTE, "router_retransmit: no route to %016llx svc_id=%u",
                   (unsigned long long)rconn->remote_node_id, rconn->svc_id);
        rconn->c_pkts_send_err++; return -1;
    }
    // Финальный пакет уже закодирован (подпись/шифрование) — шлём как есть.
    struct ll_entry* entry = queue_entry_new(0);
    if (!entry) { DEBUG_ERROR(DEBUG_CATEGORY_ETCPROUTE, "router retransmit: allocation failed"); rconn->c_pkts_send_err++; return -1; }
    entry->dgram = u_malloc(inf->dgram_len);
    if (!entry->dgram) { DEBUG_ERROR(DEBUG_CATEGORY_ETCPROUTE, "router retransmit: payload allocation failed"); queue_entry_free(entry); rconn->c_pkts_send_err++; return -1; }
    memcpy(entry->dgram, inf->dgram, inf->dgram_len);
    entry->len = inf->dgram_len;

    rconn->last_dgram_ts = get_current_timestamp();
    DEBUG_TRACE(DEBUG_CATEGORY_ETCPROUTE, "RETRANS: svc_id=%u seq=%u attempt=%d → %016llx",
               rconn->svc_id, inf->seq, inf->send_count + 1, (unsigned long long)rconn->remote_node_id);
    int ret = router_source_send(conn, entry, 1);
    if (ret != 0) {
        queue_dgram_free(entry); queue_entry_free(entry);
        rconn->c_pkts_send_err++;
        DEBUG_WARN(DEBUG_CATEGORY_ETCPROUTE, "router retransmit: send failed seq=%u", inf->seq);
    } else {
        inf->last_sent_tb = get_time_tb();
        if (inf->send_count < UINT8_MAX) inf->send_count++;
        if (!rconn->retrans_started) {
            rconn->retrans_started = 1;
            if (rconn->no_ack_count < UINT8_MAX) rconn->no_ack_count++;
        }
        rconn->retrans_due_tb = inf->last_sent_tb + router_retrans_interval(rconn);
        DEBUG_DEBUG(DEBUG_CATEGORY_ETCPROUTE,
                    "router retry sent: peer=%016llx svc=%u seq=%u attempt=%u round=%u next_ms=%llu stalled_ms=%llu",
                    (unsigned long long)rconn->remote_node_id, rconn->svc_id, inf->seq, inf->send_count, rconn->no_ack_count,
                    (unsigned long long)(router_retrans_interval(rconn) / 10),
                    (unsigned long long)((inf->last_sent_tb - rconn->last_ack_changed_tb) / 10));
        rconn->c_retrans_done++;
        rconn->c_pkts_sent++;
    }
    return ret;
}

// Базовый RTO учитывает нижние очереди и разброс доставки, но не собственную send_q.
static uint64_t router_retrans_rto(const struct ETCP_ROUTER_CONN* rconn) {
    uint64_t rto = rconn->retrans_srtt_tb + 4 * rconn->retrans_rttvar_tb;
    return rto > ROUTER_RETRANS_MIN_TB ? rto : ROUTER_RETRANS_MIN_TB;
}

// Backoff растёт только после фактического повтора, с насыщением без переполнения сдвига.
static uint64_t router_retrans_interval(const struct ETCP_ROUTER_CONN* rconn) {
    uint64_t interval = router_retrans_rto(rconn);
    uint64_t limit = interval > ROUTER_RETRANS_BACKOFF_TB ? interval : ROUTER_RETRANS_BACKOFF_TB;
    for (unsigned i = 0; i < rconn->no_ack_count && interval < limit; i++)
        interval = interval > limit / 2 ? limit : interval * 2;
    return interval;
}

// Срок закрытия не зависит от числа повторов и не продлевается нашими отправками.
static uint64_t router_no_ack_timeout(const struct ETCP_ROUTER_CONN* rconn) {
    const struct router_tx_policy* policy = rconn->inst->router_bindings.tx_policy[rconn->svc_id];
    if (policy) return policy->ack_timeout_tb;
    int call = rconn->svc_id == ETCP_RT_ID_CALL || rconn->svc_id == ETCP_RT_ID_CALL_AUDIO
            || rconn->svc_id == ETCP_RT_ID_CALL_VIDEO || rconn->svc_id == ETCP_RT_ID_CALL_VIDEO_CONTROL;
    uint64_t timeout = call ? ROUTER_CALL_NO_ACK_TIMEOUT_TB : ROUTER_NO_ACK_TIMEOUT_TB;
    uint64_t adaptive = 4 * router_retrans_rto(rconn);
    return timeout > adaptive ? timeout : adaptive;
}

// Перевзвести на ближайший срок повтора/закрытия. Пока проход ждёт waiter, новый не назначается.
static void router_retrans_schedule(struct ETCP_ROUTER_CONN* rconn) {
    if (rconn->retrans_timer) {
        uasync_cancel_timeout(rconn->inst->ua, rconn->retrans_timer); rconn->retrans_timer = NULL;
    }
    if (rconn->closed) return;
    int inflight = queue_entry_count(rconn->inflight_q);
    if (!inflight && (!rconn->inst->router_bindings.tx_policy[rconn->svc_id] || !queue_entry_count(rconn->send_q))) return;
    uint64_t now = get_time_tb();
    uint64_t due = rconn->last_ack_changed_tb + router_no_ack_timeout(rconn);
    if (inflight && rconn->retrans_seq == rconn->retrans_end && rconn->retrans_due_tb < due) due = rconn->retrans_due_tb;
    uint64_t remaining = due > now ? due - now : 1;
    if (remaining > UINT32_MAX) remaining = UINT32_MAX;
    rconn->retrans_timer = uasync_set_timeout(rconn->inst->ua,
        (uint32_t)remaining, rconn, router_retrans_timer_cb, "router_retrans");
    if (!rconn->retrans_timer) DEBUG_ERROR(DEBUG_CATEGORY_ETCPROUTE, "router retransmit: timer allocation failed svc=%u", rconn->svc_id);
}

// Редкое восстановление окна при застое ACK. Занятость приёмника и ожидание очереди не являются попытками.
static void router_retrans_timer_cb(void* arg) {
    struct ETCP_ROUTER_CONN* rconn = (struct ETCP_ROUTER_CONN*)arg;
    if (rconn->closed) return;
    rconn->retrans_timer = NULL;
    int inflight = queue_entry_count(rconn->inflight_q);
    int queued = queue_entry_count(rconn->send_q);
    if (!inflight && (!queued || !rconn->inst->router_bindings.tx_policy[rconn->svc_id])) return;
    uint64_t now = get_time_tb();
    uint64_t elapsed = now - rconn->last_ack_changed_tb;

    if (elapsed >= router_no_ack_timeout(rconn)) {
        DEBUG_WARN(DEBUG_CATEGORY_ETCPROUTE,
                   "router ACK timeout: peer=%016llx svc=%u stalled_ms=%llu rto_ms=%llu rounds=%u inflight=%d queued=%d busy=%u no_route=%u",
                   (unsigned long long)rconn->remote_node_id, rconn->svc_id, (unsigned long long)(elapsed / 10),
                   (unsigned long long)(router_retrans_rto(rconn) / 10), rconn->no_ack_count,
                   inflight, queued, rconn->peer_receive_blocked, rconn->no_route);
        router_close_and_notify(rconn);
        return;
    }
    if (inflight && now >= rconn->retrans_due_tb && rconn->retrans_seq == rconn->retrans_end) {
        rconn->retrans_due_tb = now + router_retrans_interval(rconn);
        if (!rconn->peer_receive_blocked || elapsed >= router_retrans_rto(rconn)) {
            rconn->retrans_seq = rconn->tx_acked;
            // Если BUSY перестал обновляться, один дубликат запрашивает актуальное состояние/потерянный ACK.
            rconn->retrans_end = rconn->peer_receive_blocked ? rconn->tx_acked + 1 : rconn->tx_sent;
            rconn->retrans_started = 0;
            DEBUG_DEBUG(DEBUG_CATEGORY_ETCPROUTE,
                        "router retry scheduled: peer=%016llx svc=%u range=[%u,%u) rto_ms=%llu stalled_ms=%llu queued=%d busy_probe=%u",
                        (unsigned long long)rconn->remote_node_id, rconn->svc_id,
                        rconn->retrans_seq, rconn->retrans_end, (unsigned long long)(router_retrans_rto(rconn) / 10),
                        (unsigned long long)(elapsed / 10), queue_entry_count(rconn->send_q), rconn->peer_receive_blocked);
            router_send_kick(rconn);
        }
    }
    router_retrans_schedule(rconn);
}

size_t etcp_router_payload_limit(int mode) {
    size_t overhead = (mode & ROUTE_CRYPTO_SIGN) ? SC_SIGN_SIZE : 0;
    if (mode & ROUTE_CRYPTO_ENCRYPT) overhead += ROUTER_ENCRYPTION_OVERHEAD;
    return ROUTER_MAX_ENCODED_BODY - overhead;
}

// Скопировать plaintext и mode в send_q, выделить seq; кодирование выполняется при отправке после handshake.
static int router_enqueue_send(struct ETCP_ROUTER_CONN* rconn, const uint8_t* payload, size_t len, int force, int mode) {
    if (!router_allowed(rconn->inst, rconn->group_id, rconn->remote_ed, rconn->svc_id)) return -1;
    if (mode & ~(ROUTE_CRYPTO_SIGN | ROUTE_CRYPTO_ENCRYPT)) {
        DEBUG_ERROR(DEBUG_CATEGORY_ETCPROUTE, "router send: invalid crypto mode=%x", mode); return -1;
    }
    if (router_crypto_format(rconn->inst, rconn->group_id) == ROUTE_CRYPTO_CHAT) mode = ROUTE_CRYPTO_SIGN | ROUTE_CRYPTO_ENCRYPT;
    uint8_t required = router_policy_applies(rconn->inst, rconn->group_id, rconn->svc_id)
        ? rconn->inst->router_bindings.required_crypto[rconn->svc_id] : 0;
    if ((mode & required) != required) {
        DEBUG_ERROR(DEBUG_CATEGORY_ETCPROUTE, "router send: insufficient crypto svc=%u peer=%016llx flags=%02x required=%02x",
                    rconn->svc_id, (unsigned long long)rconn->remote_node_id, mode, required);
        return -1;
    }
    size_t limit = etcp_router_payload_limit(mode);
    if (rconn->closed || !payload || !len || len > limit) {
        DEBUG_ERROR(DEBUG_CATEGORY_ETCPROUTE, "router send: invalid payload len=%zu max=%zu mode=%x closed=%u", len, limit, mode, rconn->closed);
        return -1;
    }
    if (!force && !etcp_router_conn_send_q_has_room(rconn)) return -1;
    if (mode && (rconn->inst->router_pipeline->stopping || router_workers_start(rconn->inst->router_pipeline))) {
        DEBUG_ERROR(DEBUG_CATEGORY_ETCPROUTE, "router crypto unavailable for TX svc=%u", rconn->svc_id); return -1;
    }
    struct ll_entry* e = queue_entry_new(sizeof(struct router_pending));
    if (!e) { DEBUG_ERROR(DEBUG_CATEGORY_ETCPROUTE, "router enqueue: allocation failed"); return -1; }
    e->dgram = u_malloc(len);
    if (!e->dgram) { DEBUG_ERROR(DEBUG_CATEGORY_ETCPROUTE, "router enqueue: payload allocation failed"); queue_entry_free(e); return -1; }
    *(struct router_pending*)e->data = (struct router_pending){.enqueued_us = get_time_us(), .seq = rconn->tx_seq, .mode = (uint8_t)mode};
    memcpy(e->dgram, payload, len); e->len = len;
    DEBUG_TRACE(DEBUG_CATEGORY_TRAFFIC, "route enqueue peer=%016llx group=%016llx epoch=%016llx svc=%u seq=%u bytes=%zu "
                "queued=%d inflight=%d limit=%u ready=%u no_route=%u peer_busy=%u waiter=%u",
                (unsigned long long)rconn->remote_node_id, (unsigned long long)rconn->group_id,
                (unsigned long long)rconn->reset_id, rconn->svc_id, rconn->tx_seq, len,
                queue_entry_count(rconn->send_q), queue_entry_count(rconn->inflight_q), rconn->inflight_limit,
                rconn->peer_reset_id != 0, rconn->no_route, rconn->peer_receive_blocked, rconn->send_waiter_q != NULL);
    int start_ack_wait = rconn->inst->router_bindings.tx_policy[rconn->svc_id] &&
        !queue_entry_count(rconn->send_q) && !queue_entry_count(rconn->inflight_q);
    rconn->tx_seq++;
    queue_data_put(rconn->send_q, e);
    if (start_ack_wait) {
        rconn->last_ack_changed_tb = get_time_tb();
        router_retrans_schedule(rconn);
    }
    router_send_kick(rconn);
    router_send_watchdog_arm(rconn);
    return 0;
}

// ====================================================================
// minRTT helpers
// ====================================================================

// Эффективный лимит inflight для текущего режима (probe или обычный).
static uint32_t router_effective_max_inflight(struct ETCP_ROUTER_CONN* rconn) {
    return rconn->inflight_limit;
}

// Пересчитать inflight_limit (=MINRTT_PROBE_MAX_INFLIGHT в probe-режиме, иначе max_inflight) и
// скорректировать send_blocked / возобновить отправку при росте лимита.
static void router_update_inflight_limit(struct ETCP_ROUTER_CONN* rconn) {
    uint32_t new_limit = rconn->minrtt_probe ? MINRTT_PROBE_MAX_INFLIGHT : rconn->max_inflight;
    if (new_limit == rconn->inflight_limit) return;
    uint32_t old = rconn->inflight_limit;
    rconn->inflight_limit = new_limit;
    uint32_t inflight = (uint32_t)queue_entry_count(rconn->inflight_q);

    if (new_limit < old && inflight >= new_limit) {
        if (!rconn->send_blocked) rconn->send_blocked = 1;
    }
    if (new_limit > old && (rconn->send_blocked || queue_entry_count(rconn->send_q) > 0 || rconn->send_request)) {
        rconn->send_blocked = 0;
        router_send_kick(rconn);
    }
}

// При уменьшении окна дальние seq могут занять все места перед пропуском. ACK их ещё не подтвердил.
static void router_shrink_rx(struct ETCP_ROUTER_CONN* c, unsigned limit) {
    unsigned before = c->rx_decoding + c->incoming_q->count + c->recv_q->count;
    if (!before) return;
    struct ll_queue* queues[] = {c->recv_q, c->incoming_q};
    for (unsigned i = 0; i < 2; ++i) {
        for (struct ll_entry* e = queues[i]->head, *next; e; e = next) {
            next = e->next;
            if (*(uint32_t*)e->data - c->rx_seq < limit) continue;
            queue_remove_data(queues[i], e);
            free_entry(e);
        }
    }
    unsigned used = c->incoming_q->count + c->recv_q->count;
    struct router_pipeline* p = c->inst->router_pipeline;
    struct router_jobs* jobs[] = {&p->active, &p->rx};
    for (unsigned i = 0; i < 2 && c->rx_decoding; ++i) {
        struct router_job* prev = NULL;
        for (struct router_job* j = jobs[i]->head, *next; j; j = next) {
            next = j->next;
            if (j->rx_pending == &c->rx_decoding) {
                const struct SVC_ROUTE_HDR* h = (const struct SVC_ROUTE_HDR*)j->task.input;
                if (used < limit && h->seq - c->rx_seq < limit) used++;
                else if (jobs[i] == &p->rx) { router_job_free(router_jobs_remove(jobs[i], prev)); continue; }
                else { router_release_rx(j); j->cancelled = 1; }
            }
            prev = j;
        }
    }
    if (before > used)
        DEBUG_WARN(DEBUG_CATEGORY_ETCPROUTE, "router RX window reduced svc=%u next=%u limit=%u retained=%u unacked_discarded=%u",
                   c->svc_id, c->rx_seq, limit, used, before - used);
}

// Установить рабочий max_inflight (не ниже MINRTT_PROBE_MAX_INFLIGHT), пересчитать лимит и состояние канала.
void etcp_router_set_max_inflight(struct ETCP_ROUTER_CONN* rconn, uint16_t new_max) {
    if (!rconn || rconn->closed) return;
    if (new_max < MINRTT_PROBE_MAX_INFLIGHT) new_max = MINRTT_PROBE_MAX_INFLIGHT;
    if (new_max < rconn->max_inflight) router_shrink_rx(rconn, new_max);
    rconn->max_inflight = new_max;
    if (!rconn->minrtt_probe) router_update_inflight_limit(rconn);
    router_track_inflight_state(rconn);
}

// Отслеживать состояние загрузки канала: фиксирует моменты перехода loaded/unloaded
// (inflight >= max_inflight/2) для последующей оценки minRTT.
static void router_track_inflight_state(struct ETCP_ROUTER_CONN* rconn) {
    uint32_t inflight = (uint32_t)queue_entry_count(rconn->inflight_q);
    uint32_t threshold = rconn->max_inflight / 2;
    uint8_t is_loaded = (inflight >= threshold);
    if (is_loaded && !rconn->inflight_was_loaded) {
        rconn->last_inflight_loaded_tb = get_time_tb();
        rconn->inflight_was_loaded = 1;
    } else if (!is_loaded && rconn->inflight_was_loaded) {
        rconn->last_inflight_unloaded_tb = get_time_tb();
        rconn->inflight_was_loaded = 0;
    }
}

// Обновить minRTT: в probe-режиме (старые замеры > MINRTT_PROBE_TIMEOUT_TB) ограничить inflight,
// при разгруженном канале достаточно долго — добавить свежий замер rtt в окно и пересчитать среднее.
static void router_update_minrtt(struct ETCP_ROUTER_CONN* rconn) {
    uint64_t now = get_time_tb();
    uint16_t w_idx = rconn->minrtt_window_idx;
    uint8_t  w_cnt = rconn->minrtt_window_count;

    // Проверка probe: свежесть самого старого замера в окне
    uint8_t prev_probe = rconn->minrtt_probe;
    if (w_cnt > 0) {
        uint8_t oldest = (w_idx - w_cnt + MINRTT_WINDOW_SIZE) % MINRTT_WINDOW_SIZE;
        uint64_t oldest_age = now - rconn->minrtt_window_tb[oldest];
        if (w_cnt >= MINRTT_WINDOW_SIZE && oldest_age < MINRTT_PROBE_TIMEOUT_TB) {
            rconn->minrtt_probe = 0;
        } else if (oldest_age >= MINRTT_PROBE_TIMEOUT_TB) {
            rconn->minrtt_probe = 1;
        }
    }
    if (prev_probe != rconn->minrtt_probe) router_update_inflight_limit(rconn);

    // Обновить minRTT, если канал разгружен достаточно долго
    if (!rconn->inflight_was_loaded) {
        uint64_t unloaded_dur = now - rconn->last_inflight_unloaded_tb;
        uint64_t min_dur = (uint64_t)rconn->rtt * 2;
        if (min_dur < MINRTT_UNLOADED_MIN_TB) min_dur = MINRTT_UNLOADED_MIN_TB;
        if (unloaded_dur >= min_dur) {
            rconn->minrtt_window[w_idx] = rconn->rtt;
            rconn->minrtt_window_tb[w_idx] = now;
            rconn->minrtt_window_idx = (w_idx + 1) % MINRTT_WINDOW_SIZE;
            if (w_cnt < MINRTT_WINDOW_SIZE) w_cnt++;
            rconn->minrtt_window_count = w_cnt;
            uint32_t sum = 0, cnt = 0;
            for (int i = 0; i < MINRTT_WINDOW_SIZE; i++) {
                if (rconn->minrtt_window[i] > 0) { sum += rconn->minrtt_window[i]; cnt++; }
            }
            rconn->minrtt = cnt > 0 ? (uint16_t)(sum / cnt) : MINRTT_DEFAULT_TB;
            DEBUG_TRACE(DEBUG_CATEGORY_ETCPROUTE, "MINRTT_UPD: svc_id=%u minrtt=%u (rtt=%u cnt=%u probe=%d unloaded=%lu)",
                        rconn->svc_id, rconn->minrtt, rconn->rtt, cnt, rconn->minrtt_probe, (unsigned long)unloaded_dur);
        }
    }
}

// ====================================================================
// ACK timers
// ====================================================================

// Отправить ACK с текущим rx_seq (header-only пакет, seq=rx_seq, payload пуст).
// timestamp — эхо последнего data-пакета пира с поправкой на локальное время (для RTT).
static void router_send_ack(struct ETCP_ROUTER_CONN* rconn) {
    struct UTUN_INSTANCE* inst = rconn->inst;
    struct ETCP_CONN* conn = rconn->recv_conn;
    if (!conn) conn = router_send_conn(rconn);
    if (!conn) {
        DEBUG_WARN(DEBUG_CATEGORY_ETCPROUTE, "router_ack: no route to %016llx svc_id=%u",
                   (unsigned long long)rconn->remote_node_id, rconn->svc_id);
        rconn->last_ack_sent_tb = get_time_tb();
        return;
    }
    struct SVC_ROUTE_HDR* hdr = u_calloc(1, SVC_ROUTE_HDR_SIZE);
    if (!hdr) { DEBUG_ERROR(DEBUG_CATEGORY_ETCPROUTE, "router_ack: u_malloc failed"); return; }
    hdr->cmd         = ETCP_ID_SVC_ROUTE;
    hdr->group_id    = rconn->group_id;
    hdr->dst_node_id = rconn->remote_node_id;
    hdr->src_node_id = inst->node_id;
    memcpy(hdr->src_ed, inst->my_ed25519_pubkey, 32); memcpy(hdr->dst_ed, rconn->remote_ed, 32);
    hdr->seq         = rconn->rx_seq;
    hdr->svc_id      = rconn->svc_id;
    hdr->flags       = rconn->receive_blocked ? ROUTER_FLAG_RECEIVE_BUSY : 0;
    hdr->reset_id    = rconn->reset_id;
    hdr->peer_reset_id = rconn->peer_reset_id;
    hdr->challenge = 0;
    hdr->path_metric = rconn->rx_path_bytes;
    hdr->timestamp = router_ack_echo(rconn);

    struct ll_entry* entry = queue_entry_new(0);
    if (!entry) { DEBUG_ERROR(DEBUG_CATEGORY_ETCPROUTE, "router_ack: entry allocation failed"); u_free(hdr); return; }
    entry->dgram = (uint8_t*)hdr;
    entry->len   = SVC_ROUTE_HDR_SIZE;

    DEBUG_TRACE(DEBUG_CATEGORY_ETCPROUTE, "ACK_SEND: svc_id=%u rx_seq=%u → %016llx",
                rconn->svc_id, rconn->rx_seq, (unsigned long long)rconn->remote_node_id);
    int ret = router_source_send(conn, entry, 0);
    if (ret >= 0) { rconn->rx_path_bytes = 0; rconn->last_recv_updated = 0; }
    if (ret > 0) return; // Статистика ACK обновляется при отправке готового результата.
    if (ret != 0) {
        queue_dgram_free(entry); queue_entry_free(entry);
        DEBUG_ERROR(DEBUG_CATEGORY_ETCPROUTE, "router_ack: etcp_send failed ret=%d svc_id=%u rx_seq=%u", ret, rconn->svc_id, rconn->rx_seq);
        return;
    }
    rconn->c_ack_sent++;
    rconn->last_sent_ack_seq = rconn->rx_seq;
    rconn->last_ack_sent_tb  = get_time_tb();
}

static void router_arm_ack(struct ETCP_ROUTER_CONN* c, unsigned delay) {
    if (c->ack_timer) return;
    c->ack_timer = uasync_set_timeout(c->inst->ua, delay, c, router_ack_timer_cb, "router_ack");
    if (!c->ack_timer) {
        DEBUG_ERROR(DEBUG_CATEGORY_ETCPROUTE, "router ACK timer failed svc=%u delay_tb=%u", c->svc_id, delay);
        router_send_ack(c);
    }
}

// Отсчёт от первой неподтверждённой DATA. Следующие сообщения срок не сдвигают.
static void router_schedule_ack(struct ETCP_ROUTER_CONN* c, int short_request) {
    if (c->ack_timer || (c->rx_seq == c->last_sent_ack_seq && !c->receive_blocked)) return;
    // Ожидание имеет смысл для короткого запроса, если в ответе есть место для ACK.
    // Крупные DATA по-прежнему управляют окном без дополнительной задержки.
    if (!short_request || c->confirm_nonce || c->receive_blocked || c->rx_path_bytes || router_protected(c->svc_id)) {
        uint64_t elapsed = get_time_tb() - c->last_ack_sent_tb;
        if (elapsed < ROUTER_ACK_INTERVAL_TB) {
            router_arm_ack(c, ROUTER_ACK_INTERVAL_TB - (unsigned)elapsed);
            return;
        }
        router_send_ack(c);
        if (c->receive_blocked) router_arm_ack(c, ROUTER_ACK_BUSY_TB);
        return;
    }
    router_arm_ack(c, ROUTER_ACK_INTERVAL_TB);
}

static void router_ack_timer_cb(void* arg) {
    struct ETCP_ROUTER_CONN* c = arg;
    c->ack_timer = NULL;
    if (c->closed || (c->rx_seq == c->last_sent_ack_seq && !c->receive_blocked)) return;
    router_send_ack(c);
    if (c->receive_blocked) router_arm_ack(c, ROUTER_ACK_BUSY_TB);
    else if (c->rx_seq != c->last_sent_ack_seq) router_arm_ack(c, ROUTER_ACK_INTERVAL_TB);
}

// ====================================================================
// Reorder / assembly (аналог etcp_output_try_assembly)
// ====================================================================

// Доставка сервисной кодограммы в едином формате [svc_id][src][dst][rx_flags][group_id][payload].
// Для loopback (dst == self) src и dst оба = self, rx_flags = 0.
static int router_deliver_loopback(struct UTUN_INSTANCE* inst, uint64_t group_id, uint8_t svc_id, struct ll_entry* entry, int mode) {
    if (!router_allowed(inst, group_id, inst->my_ed25519_pubkey, svc_id)) { free_entry(entry); return -1; }
    size_t payload_len = entry->len - 1;
    if (!payload_len || payload_len > UINT16_MAX - ROUTER_SVC_HDR_SIZE || (mode & ~(ROUTE_CRYPTO_SIGN | ROUTE_CRYPTO_ENCRYPT))) {
        DEBUG_ERROR(DEBUG_CATEGORY_ETCPROUTE, "router loopback: invalid payload svc=%u bytes=%zu mode=%x", svc_id, payload_len, mode);
        free_entry(entry); return -1;
    }
    etcp_recv_fn cb = inst->router_bindings.callbacks[svc_id];
    if (!cb) {
        DEBUG_WARN(DEBUG_CATEGORY_ETCPROUTE, "router loopback: no handler svc=%u group=%016llx", svc_id, (unsigned long long)group_id);
        free_entry(entry); return -1;
    }
    struct ll_entry* e = queue_entry_new(0);
    if (!e) { DEBUG_ERROR(DEBUG_CATEGORY_ETCPROUTE, "router loopback: entry allocation failed svc=%u", svc_id); free_entry(entry); return -1; }
    e->dgram = u_malloc(ROUTER_SVC_HDR_SIZE + payload_len);
    if (!e->dgram) {
        DEBUG_ERROR(DEBUG_CATEGORY_ETCPROUTE, "router loopback: payload allocation failed svc=%u bytes=%zu", svc_id, payload_len);
        queue_entry_free(e); free_entry(entry); return -1;
    }
    e->dgram[0] = svc_id;
    memcpy(e->dgram + ROUTER_SVC_SRC_ED_OFF, inst->my_ed25519_pubkey, 32); memcpy(e->dgram + ROUTER_SVC_DST_ED_OFF, inst->my_ed25519_pubkey, 32);
    e->dgram[ROUTER_SVC_FLAGS_OFF] = 0;
    memcpy(e->dgram + ROUTER_SVC_GROUP_OFF, &group_id, 8);
    if (payload_len > 0) memcpy(e->dgram + ROUTER_SVC_PAYLOAD_OFF, entry->dgram + 1, payload_len);
    e->len = ROUTER_SVC_HDR_SIZE + payload_len;
    queue_dgram_free(entry); queue_entry_free(entry);
    struct ETCP_CONN local = {.instance = inst, .peer_node_id = inst->node_id};
    cb(&local, e);
    return 0;
}

// Забирает извлечённый из recv_q пакет. Заменяем заголовок на месте и отдаём тот же буфер сервису.
static int router_deliver(struct ETCP_ROUTER_CONN* rconn, struct ETCP_CONN* conn, struct ll_entry* entry) {
    struct UTUN_INSTANCE* inst = conn->instance;
    // Копируем поля до замены перекрывающихся заголовков. У DGRAM нет rconn.
    const struct SVC_ROUTE_HDR h = *(const struct SVC_ROUTE_HDR*)entry->dgram;
    etcp_recv_fn cb = rconn ? inst->router_bindings.callbacks[h.svc_id] : inst->router_bindings.datagrams[h.svc_id];
    if (!cb) {
        DEBUG_WARN(DEBUG_CATEGORY_ETCPROUTE, "router_deliver: no handler for svc_id=%u", h.svc_id);
        free_entry(entry); return -1;
    }
    _Static_assert(ROUTER_SVC_HDR_SIZE <= SVC_ROUTE_HDR_SIZE, "service header must fit in the router packet");
    size_t payload_len = entry->len - SVC_ROUTE_HDR_SIZE;
    entry->len = ROUTER_SVC_HDR_SIZE + payload_len;
    entry->dgram[0] = h.svc_id;
    memcpy(entry->dgram + ROUTER_SVC_SRC_ED_OFF, h.src_ed, 32);
    memcpy(entry->dgram + ROUTER_SVC_DST_ED_OFF, h.dst_ed, 32);
    entry->dgram[ROUTER_SVC_FLAGS_OFF] = h.flags & (ROUTER_FLAG_ENCRYPTED | ROUTER_FLAG_SIGNED);
    memcpy(entry->dgram + ROUTER_SVC_GROUP_OFF, &h.group_id, 8);
    memmove(entry->dgram + ROUTER_SVC_PAYLOAD_OFF, entry->dgram + SVC_ROUTE_HDR_SIZE, payload_len);
    DEBUG_TRACE(DEBUG_CATEGORY_ETCPROUTE, "router_deliver: svc_id=%u len=%zu flags=%02x src=%016llx dst=%016llx",
                h.svc_id, payload_len, h.flags, (unsigned long long)h.src_node_id, (unsigned long long)inst->node_id);
    if (rconn) rconn->c_pkts_rcvd++;
    cb(conn, entry);
    return 0;
}

// Собрать доставку из recv_q: последовательно доставлять пакеты по возрастанию rx_seq, пока есть следующий.
static void router_try_assembly(struct ETCP_ROUTER_CONN* rconn, struct ETCP_CONN* conn) {
    struct ETCP_CONN local = {.instance = rconn->inst, .peer_node_id = rconn->inst->node_id};
    if (!conn) conn = &local;
    uint32_t next = rconn->rx_seq;
    while (1) {
        if (!router_allowed(rconn->inst, rconn->group_id, rconn->remote_ed, rconn->svc_id)) {
            router_close_and_notify(rconn); return;
        }
        struct ll_entry* entry = queue_find_data_by_index(rconn->recv_q, &next);
        if (!entry) break;
        int (*ready)(const struct ETCP_ROUTER_CONN*, const uint8_t*, size_t) =
            rconn->inst->router_bindings.receive_ready[rconn->svc_id];
        if (ready && !ready(rconn, entry->dgram + SVC_ROUTE_HDR_SIZE, entry->len - SVC_ROUTE_HDR_SIZE)) {
            if (!rconn->receive_blocked) DEBUG_DEBUG(DEBUG_CATEGORY_ETCPROUTE,
                "router receive paused: svc=%u peer=%llx next_seq=%u buffered=%u", rconn->svc_id,
                (unsigned long long)rconn->remote_node_id, next, rconn->recv_q->count);
            rconn->receive_blocked = 1;
            return;
        }
        if (rconn->receive_blocked) DEBUG_DEBUG(DEBUG_CATEGORY_ETCPROUTE,
            "router receive resumed: svc=%u peer=%llx next_seq=%u", rconn->svc_id, (unsigned long long)rconn->remote_node_id, next);
        if (rconn->receive_blocked && rconn->ack_timer) {
            uasync_cancel_timeout(rconn->inst->ua, rconn->ack_timer);
            rconn->ack_timer = NULL;
        }
        rconn->receive_blocked = 0;
        queue_remove_data(rconn->recv_q, entry);
        uint64_t peer_id = rconn->peer_reset_id;
        if (entry->len <= SVC_ROUTE_HDR_SIZE+512)
            router_media_trace(conn,(const struct SVC_ROUTE_HDR*)entry->dgram,"deliver",rconn->recv_q->count);
        uint32_t queued = ((const struct SVC_ROUTE_HDR*)entry->dgram)->path_metric;
        if (queued > rconn->rx_path_bytes) rconn->rx_path_bytes = queued;
        if (router_deliver(rconn, conn, entry) || rconn->closed || rconn->peer_reset_id != peer_id) return;
        rconn->rx_seq = ++next;
    }
}

// ====================================================================
// Очередь приёма входящего трафика (между сетью и recv_q)
// ====================================================================

// Коллбэк incoming_q: переместить пакет в recv_q (с дедупликацией по seq), при совпадении с
// rx_seq — собрать доставку, затем запланировать ACK.
static void router_incoming_q_cb(struct ll_queue* q, void* arg) {
    struct ETCP_ROUTER_CONN* rconn = (struct ETCP_ROUTER_CONN*)arg;
    if (rconn->closed) { queue_resume_callback(q); return; }
    struct ll_entry* e = queue_data_get(q);
    if (!e) { queue_resume_callback(q); return; }

    uint32_t seq = *(uint32_t*)e->data;

    if ((int32_t)(seq - rconn->rx_seq) < 0 || queue_find_data_by_index(rconn->recv_q, &seq)) {
        DEBUG_TRACE(DEBUG_CATEGORY_ETCPROUTE, "router_incoming_q: dup in recv_q seq=%u, dropping", seq);
        queue_dgram_free(e); queue_entry_free(e); queue_resume_callback(q); return;
    }

    if (queue_data_put_with_index(rconn->recv_q, e)) {
        DEBUG_ERROR(DEBUG_CATEGORY_ETCPROUTE, "router reorder enqueue failed svc=%u seq=%u", rconn->svc_id, seq);
        queue_resume_callback(q); return;
    }
    int short_request = e->len <= SVC_ROUTE_HDR_SIZE + 512;
    if (seq == rconn->rx_seq) router_try_assembly(rconn, rconn->recv_conn);
    if (!rconn->closed && rconn->incoming_q == q) { router_schedule_ack(rconn, short_request); queue_resume_callback(q); }
}

// ====================================================================
// Функции приёма etcp_router_recv_cb
// ====================================================================

// Обработать ACK: обновить RTT/jitter, снять подтверждённые inflight-пакеты, при необходимости
// возобновить отправку (снять send_blocked).
static void router_handle_ack(struct UTUN_INSTANCE* inst, struct ETCP_ROUTER_CONN* rconn,
                               uint32_t seq, uint64_t src_node_id, uint16_t ack_ts, int receive_busy, uint32_t path_bytes) {
    (void)src_node_id;
    if (!rconn) return;
    if ((int32_t)(seq - rconn->tx_sent) > 0) {
        DEBUG_WARN(DEBUG_CATEGORY_ETCPROUTE, "router ACK outside sent range: peer=%016llx svc=%u ack=%u sent=%u acked=%u",
                   (unsigned long long)src_node_id, rconn->svc_id, seq, rconn->tx_sent, rconn->tx_acked);
        rconn->c_stale_ack++;
        return;
    }
    if ((int32_t)(seq - rconn->tx_acked) < 0) { rconn->c_stale_ack++; return; }
    if (receive_busy != rconn->peer_receive_blocked) DEBUG_DEBUG(DEBUG_CATEGORY_ETCPROUTE,
        "router peer receive busy=%d svc=%u peer=%llx ack=%u", receive_busy, rconn->svc_id, (unsigned long long)src_node_id, seq);
    int resumed = rconn->peer_receive_blocked && !receive_busy;
    rconn->peer_receive_blocked = (uint8_t)receive_busy;
    if (receive_busy) {
        uint64_t now = get_time_tb();
        if (!inst->router_bindings.tx_policy[rconn->svc_id]) rconn->last_ack_changed_tb = now;
        rconn->no_ack_count = 0;
        rconn->retrans_due_tb = now + router_retrans_rto(rconn);
        rconn->retrans_seq = rconn->retrans_end;
        rconn->retrans_started = 0;
        router_cancel_send_waiter(rconn);
        router_retrans_schedule(rconn);
    }
    if (resumed) router_send_kick(rconn);
    if ((int32_t)(seq - rconn->tx_acked) <= 0) { rconn->c_stale_ack++; return; }
    if (ack_ts != 0) {
        uint16_t new_rtt = get_current_timestamp() - ack_ts;
        int d_rtt = (int)new_rtt - (int)rconn->rtt;
        if (d_rtt < 0) d_rtt = -d_rtt;
        int64_t jitter = rconn->rtt_jitter;
        rconn->rtt_jitter = (uint32_t)(jitter + ((int64_t)d_rtt * 65536 - jitter) / 32);
        rconn->rtt = new_rtt;
    }
    rconn->tx_acked = seq;
    rconn->confirm_nonce = 0;
    rconn->start_sent = 1;
    uint64_t sample_tb = 0, pair_serial = 0;
    unsigned last_attempts = 0;
    while (rconn->inflight_q->head) {
        struct ROUTER_INFLIGHT* inf = (struct ROUTER_INFLIGHT*)rconn->inflight_q->head;
        if ((int32_t)(inf->seq - seq) >= 0) break;
        last_attempts = inf->send_count;
        uint64_t now_us = get_time_us(), elapsed = now_us - inf->enqueued_us;
        if (inf->send_count == 1) {
            pair_serial = inf->pair_serial;
            sample_tb = get_time_tb() - inf->last_sent_tb;
            if (!sample_tb) sample_tb = 1;
        }
        rconn->delivery_rtt_us = rconn->delivery.packets ? rconn->delivery_rtt_us - rconn->delivery_rtt_us / 8 + elapsed / 8 : elapsed;
        DEBUG_DEBUG(DEBUG_CATEGORY_ETCPROUTE, "router delivery svc=%u seq=%u enqueue_ack_us=%llu average_us=%llu attempts=%u",
                    rconn->svc_id, inf->seq, (unsigned long long)elapsed,
                    (unsigned long long)rconn->delivery_rtt_us, inf->send_count);
        route_tx_meter_ack(&rconn->delivery, now_us, inf->ll.len);
        queue_remove_data(rconn->inflight_q, &inf->ll);
        u_free(inf->dgram); u_free(inf);
    }
    if (!receive_busy) router_pair_feedback(rconn, pair_serial, path_bytes, 0);
    // Один образец на накопительный ACK, только от последнего пакета без повторов (Karn).
    if (sample_tb) {
        if (!rconn->retrans_srtt_tb) {
            rconn->retrans_srtt_tb = sample_tb; rconn->retrans_rttvar_tb = sample_tb / 2;
        } else {
            uint64_t srtt = rconn->retrans_srtt_tb;
            uint64_t deviation = sample_tb > srtt ? sample_tb - srtt : srtt - sample_tb;
            rconn->retrans_rttvar_tb = (3 * rconn->retrans_rttvar_tb + deviation) / 4;
            rconn->retrans_srtt_tb = (7 * srtt + sample_tb) / 8;
        }
        DEBUG_DEBUG(DEBUG_CATEGORY_ETCPROUTE, "router RTO sample: svc=%u peer=%016llx submit_ack_ms=%llu srtt_ms=%llu var_ms=%llu rto_ms=%llu",
                    rconn->svc_id, (unsigned long long)src_node_id, (unsigned long long)(sample_tb / 10),
                    (unsigned long long)(rconn->retrans_srtt_tb / 10), (unsigned long long)(rconn->retrans_rttvar_tb / 10),
                    (unsigned long long)(router_retrans_rto(rconn) / 10));
    }
    rconn->last_ack_changed_tb = get_time_tb();
    /* Повторы одной серии могут подтвердиться частями. Первый ACK сбрасывает
     * no_ack_count, но каждый ACK на повтор сохраняет возраст следующего DATA.
     * После BUSY или для уже повторённого DATA оставляем полный интервал. */
    const struct ROUTER_INFLIGHT* oldest = (const struct ROUTER_INFLIGHT*)rconn->inflight_q->head;
    uint64_t base = rconn->last_ack_changed_tb;
    if ((rconn->no_ack_count || last_attempts > 1) && !receive_busy && !resumed && oldest && oldest->send_count == 1) {
        base = oldest->last_sent_tb;
        uint64_t age = rconn->last_ack_changed_tb - base, rto = router_retrans_rto(rconn);
        DEBUG_DEBUG(DEBUG_CATEGORY_ETCPROUTE,
                    "router recovery ACK peer=%016llx svc=%u oldest=%u waited_ms=%llu ack=%u last_attempts=%u due_ms=%llu",
                    (unsigned long long)src_node_id, rconn->svc_id, oldest->seq, (unsigned long long)(age / 10),
                    seq, last_attempts, (unsigned long long)(age < rto ? (rto - age) / 10 : 0));
    }
    rconn->no_ack_count = 0;
    rconn->retrans_seq = rconn->retrans_end; rconn->retrans_started = 0;
    rconn->retrans_due_tb = base + router_retrans_rto(rconn);
    router_track_inflight_state(rconn);
    router_update_minrtt(rconn);
    router_retrans_schedule(rconn);
    DEBUG_TRACE(DEBUG_CATEGORY_ETCPROUTE, "SEND_Q_ACKED: svc_id=%u ack=%u inflight=%d send_q=%d inflight_q=%d from %016llx",
                rconn->svc_id, seq, queue_entry_count(rconn->inflight_q),
                queue_entry_count(rconn->send_q), queue_entry_count(rconn->inflight_q), (unsigned long long)src_node_id);
    rconn->c_ack_recv++;
    rconn->last_dgram_ts = get_current_timestamp();
    rconn->send_blocked = 0;
    if (rconn->pair) router_pair_wake(rconn->pair, rconn);
    router_send_kick(rconn);
}

// Ретранслировать транзитный пакет к dst_node_id: отправить напрямую, при занятости send_input_q —
// поставить в транзитную очередь с backpressure.
static void router_forward_transit(struct UTUN_INSTANCE* inst, struct ll_entry* entry,
                                    struct ETCP_CONN* next, struct ETCP_CONN* from) {
    if (!next) { free_entry(entry); return; }
    struct SVC_ROUTE_HDR* hdr = (struct SVC_ROUTE_HDR*)entry->dgram;
    struct router_reverse* r = &inst->router_pipeline->reverse[hdr->reset_id % ROUTER_REVERSE_SLOTS];
    if (from && hdr->reset_id && (r->notice.epoch != hdr->reset_id || r->up != from || r->down != next ||
                 r->up_generation != from->reset_count || r->down_generation != next->reset_count)) {
        *r = (struct router_reverse){.up=from, .down=next, .up_generation=from->reset_count, .down_generation=next->reset_count};
        r->notice.epoch = hdr->reset_id;
    }
    if (hdr->reset_id && r->notice.epoch == hdr->reset_id && r->up) {
        r->seen_tb = get_time_tb();
        r->down = next; r->down_generation = next->reset_count;
    }
    struct TRANSIT_QUEUE* tq = transit_queue_find(next, hdr);

    if (!tq && next->send_input_q && queue_entry_count(next->send_input_q) == 0) {
        DEBUG_TRACE(DEBUG_CATEGORY_ETCPROUTE, "etcp_router: forwarding svc_id=%u → %016llx via %s",
                    hdr->svc_id, (unsigned long long)hdr->dst_node_id, next->log_name);
        uint8_t service = hdr->svc_id; uint64_t destination = hdr->dst_node_id;
        int ret = router_wire_send(next, entry, 0);
        if (ret != 0) {
            DEBUG_ERROR(DEBUG_CATEGORY_ETCPROUTE, "etcp_router: forward etcp_send failed ret=%d svc_id=%u → %016llx",
                        ret, service, (unsigned long long)destination);
            free_entry(entry);
        }
        return;
    }

    if (!tq) {
        tq = transit_queue_get_or_create(next, hdr);
        if (!tq) { free_entry(entry); return; }
    }
    if ((hdr->flags & ROUTER_FLAG_DGRAM) && tq->q->count >= ROUTER_MAX_SEND_Q_PACKETS) {
        DEBUG_WARN(DEBUG_CATEGORY_ETCPROUTE, "router DGRAM transit busy svc=%u seq=%u", hdr->svc_id, hdr->seq);
        free_entry(entry); return;
    }
    if (transit_repeat(tq, entry)) { free_entry(entry); return; }
    int was_empty = (queue_entry_count(tq->q) == 0);
    if (was_empty) tq->head_since_tb = get_time_tb();
    tq->payload_bytes += transit_payload(entry);
    queue_data_put(tq->q, entry);
    if (hdr->svc_id == ETCP_RT_ID_MEDIA_DELIVERY && inst->md.trace_routes) {
        size_t body = entry->len - SVC_ROUTE_HDR_SIZE - (entry->dgram[entry->len-1] & 0x7f)*SC_PUBKEY_SIZE - 1;
        if (body <= 1024 && (!router_wire_control(hdr,body) || (hdr->flags & (ROUTER_FLAG_START | ROUTER_FLAG_RST | ROUTER_FLAG_DGRAM))))
            router_media_trace(next,hdr,"transit",queue_entry_count(tq->q));
    }
    transit_trace(tq, entry, "enqueue");
    if (was_empty && next->send_input_q)
        transit_queue_wait(tq);
}

// Принять данные согласованной сессии: зафиксировать recv_conn, проверить окно/дубликаты и положить в incoming_q.
static void router_handle_data_packet(struct ETCP_ROUTER_CONN* rconn, struct ETCP_CONN* conn, uint32_t seq, struct ll_entry* entry) {
    rconn->recv_conn = conn;
    rconn->last_dgram_ts = get_current_timestamp();

    {// SEQ за пределами окна
        int32_t d = (int32_t)(seq - rconn->rx_seq);
        if (d >= (int32_t)rconn->max_inflight || d < -(int32_t)rconn->max_inflight) {
            DEBUG_ERROR(DEBUG_CATEGORY_ETCPROUTE, "router: seq=%u out of bounds, rx_seq=%u (d=%d), dropping",
                        seq, rconn->rx_seq, d);
            rconn->c_oob_dropped++; return;
        }
    }

    if (((int32_t)(rconn->rx_seq - seq) > 0) || queue_find_data_by_index(rconn->recv_q, &seq)) {// дубликат или seq <= rx_seq
        // Сценарий потерянного ACK: пир ретранслит, значит не получил наш ACK — дослать его.
        // router_schedule_ack здесь не годится: после первого ACK rx_seq==last_sent_ack_seq и он выходит рано.
        uint64_t now = get_time_tb();
        if (now - rconn->last_ack_sent_tb >= ROUTER_ACK_INTERVAL_TB) {
            DEBUG_TRACE(DEBUG_CATEGORY_ETCPROUTE, "router: dup seq=%u rx_seq=%u, resending ACK", seq, rconn->rx_seq);
            router_send_ack(rconn);
        }
        DEBUG_TRACE(DEBUG_CATEGORY_ETCPROUTE, "router: dup seq=%u rx_seq=%u, dropping", seq, rconn->rx_seq);
        rconn->c_dup_dropped++; return;
    }

    if (!router_rx_slot(rconn->inst->router_pipeline, rconn, (const struct SVC_ROUTE_HDR*)entry->dgram, 0)) return;
    struct ll_entry* qe = queue_entry_new(4);
    if (!qe) { DEBUG_ERROR(DEBUG_CATEGORY_ETCPROUTE, "router incoming entry allocation failed svc=%u seq=%u", rconn->svc_id, seq); return; }
    *(uint32_t*)qe->data = seq;
    // router_replace_packet уже заменил буфер транспорта на отдельную кодограмму u_malloc.
    qe->dgram = entry->dgram; qe->len = entry->len; qe->memlen = entry->memlen;
    entry->dgram = NULL;

    DEBUG_TRACE(DEBUG_CATEGORY_ETCPROUTE, "router: incoming_q seq=%u rx_seq=%u from %016llx svc_id=%u",
                seq, rconn->rx_seq,
                (unsigned long long)rconn->remote_node_id, rconn->svc_id);
    if (queue_data_put(rconn->incoming_q, qe))
        DEBUG_ERROR(DEBUG_CATEGORY_ETCPROUTE, "router incoming enqueue failed svc=%u seq=%u", rconn->svc_id, seq);
}

// ====================================================================
// etcp_router_recv_cb — обработчик ETCP_ID_SVC_ROUTE
// ====================================================================

// Входная точка приёма SVC_ROUTE-кодограмм: различает транзит, RST/CLOSE/ACK (пустой payload)
// и data-пакеты, направляя их в router_handle_data_packet.
static void etcp_router_recv_cb(struct ETCP_CONN* conn, struct ll_entry* entry) {
    if (!entry) return;
    struct UTUN_INSTANCE* inst = conn ? conn->instance : NULL;
    if (!inst || !entry->dgram || entry->len < ROUTER_FIXED_FIELDS) {
        DEBUG_WARN(DEBUG_CATEGORY_ETCPROUTE, "router recv: invalid packet len=%u", entry->len);
        free_entry(entry); return;
    }
    size_t body = router_wire_read(conn, entry);
    if (!body) { free_entry(entry); return; }
    struct SVC_ROUTE_HDR* h = (struct SVC_ROUTE_HDR*)entry->dgram;
    if (body - SVC_ROUTE_HDR_SIZE > ROUTER_MAX_ENCODED_BODY) {
        DEBUG_WARN(DEBUG_CATEGORY_ETCPROUTE, "router receive: oversized body peer=%016llx svc=%u len=%zu max=%u",
                   (unsigned long long)conn->peer_node_id, h->svc_id, body - SVC_ROUTE_HDR_SIZE, (unsigned)ROUTER_MAX_ENCODED_BODY);
        free_entry(entry); return;
    }
    if (body - SVC_ROUTE_HDR_SIZE <= 1024 &&
        (!router_wire_control(h,body-SVC_ROUTE_HDR_SIZE) || (h->flags & (ROUTER_FLAG_START | ROUTER_FLAG_RST | ROUTER_FLAG_DGRAM))))
        router_media_trace(conn,h,"rx",entry->dgram[entry->len-1] & 0x7f);
    DEBUG_TRACE(DEBUG_CATEGORY_TRAFFIC, "route RX conn=%s svc=%u flags=%02x seq=%u len=%u src=%016llx dst=%016llx",
                conn->log_name, h->svc_id, h->flags, h->seq, entry->len,
                (unsigned long long)h->src_node_id, (unsigned long long)h->dst_node_id);
    if (memcmp(h->dst_ed, inst->my_ed25519_pubkey, SC_PUBKEY_SIZE)) {
        if (router_path_append(entry, inst->my_ed25519_pubkey, entry->dgram[entry->len - 1]) < 0) {
            inst->router_path_errors++; free_entry(entry); return;
        }
        router_forward_transit(inst, entry, router_group_next(inst, entry, NULL), conn); return;
    }
    entry->len = body;
    if (h->flags & ROUTER_FLAG_DGRAM) {
        int mode = h->flags & (ROUTER_FLAG_ENCRYPTED | ROUTER_FLAG_SIGNED);
        if (!router_datagram_allowed(inst,h,1)) { free_entry(entry); return; }
        if (!mode) router_receive_local(conn, entry);
        else if (router_queue_packet(conn, entry, mode, &inst->router_pipeline->datagram_rx)) free_entry(entry);
        return;
    }
    enum route_crypto_format format = router_crypto_format(inst, h->group_id);
    struct ETCP_ROUTER_CONN* rconn = etcp_router_conn_lookup(inst, h->group_id, h->src_ed, h->svc_id);
    if (format == ROUTE_CRYPTO_CHAT && !inst->router_bindings.callbacks[h->svc_id] && !rconn) {
        DEBUG_WARN(DEBUG_CATEGORY_ETCPROUTE, "router receive: unbound CHAT service group=%016llx peer=%016llx svc=%u",
            (unsigned long long)h->group_id, (unsigned long long)h->src_node_id, h->svc_id);
        free_entry(entry); return;
    }
    uint8_t required = router_policy_applies(inst, h->group_id, h->svc_id) ? inst->router_bindings.required_crypto[h->svc_id] : 0;
    if (format == ROUTE_CRYPTO_CHAT) required = ROUTE_CRYPTO_SIGN | ROUTE_CRYPTO_ENCRYPT;
    uint8_t control_required = format == ROUTE_CRYPTO_CHAT ? required : required & ROUTER_FLAG_SIGNED;
    if ((h->flags & control_required) != control_required) {
        DEBUG_WARN(DEBUG_CATEGORY_ETCPROUTE, "router receive: insufficient crypto svc=%u peer=%016llx flags=%02x required=%02x",
                   h->svc_id, (unsigned long long)h->src_node_id, h->flags, required);
        free_entry(entry); return;
    }
    int mode = h->flags & (ROUTER_FLAG_ENCRYPTED | ROUTER_FLAG_SIGNED);
    if (mode) {
        unsigned* slot = router_rx_slot(inst->router_pipeline, rconn, h, body - SVC_ROUTE_HDR_SIZE <= router_crypto_overhead(h->flags));
        if (!slot || router_queue_packet(conn, entry, mode, slot)) free_entry(entry);
        return;
    }
    router_receive_local(conn, entry);
}

// Вызывается в uasync после проверки криптографии, включая случай без существующего канала.
static void router_receive_local(struct ETCP_CONN* conn, struct ll_entry* entry) {
    struct UTUN_INSTANCE* inst = conn->instance;
    struct SVC_ROUTE_HDR* h = (struct SVC_ROUTE_HDR*)entry->dgram;
    if (h->flags & ROUTER_FLAG_DGRAM) {
        if (!router_datagram_allowed(inst,h,1)) { free_entry(entry); return; }
        router_media_trace(conn,h,"deliver",0);
        router_deliver(NULL, conn, entry);
        return;
    }
    enum route_crypto_format format = router_crypto_format(inst, h->group_id);
    struct ETCP_ROUTER_CONN* rconn = etcp_router_conn_lookup(inst, h->group_id, h->src_ed, h->svc_id);
    uint8_t required = router_policy_applies(inst, h->group_id, h->svc_id) ? inst->router_bindings.required_crypto[h->svc_id] : 0;
    if (format == ROUTE_CRYPTO_CHAT) required = ROUTE_CRYPTO_SIGN | ROUTE_CRYPTO_ENCRYPT;
    uint8_t control = h->flags & ~(ROUTER_FLAG_ENCRYPTED | ROUTER_FLAG_SIGNED);
    size_t payload_len = entry->len - SVC_ROUTE_HDR_SIZE;
    if (format == ROUTE_CRYPTO_CHAT && payload_len && !inst->router_bindings.callbacks[h->svc_id]) {
        DEBUG_WARN(DEBUG_CATEGORY_ETCPROUTE, "router receive: DATA for unbound CHAT service group=%016llx peer=%016llx svc=%u",
            (unsigned long long)h->group_id, (unsigned long long)h->src_node_id, h->svc_id);
        free_entry(entry); return;
    }
    if (payload_len && (h->flags & required) != required) {
        DEBUG_WARN(DEBUG_CATEGORY_ETCPROUTE, "router data crypto rejected: svc=%u flags=%02x required=%02x", h->svc_id, h->flags, required);
        free_entry(entry); return;
    }
    if (!router_allowed(inst, h->group_id, h->src_ed, h->svc_id)) { free_entry(entry); return; }
    int carries_ack = control == ROUTER_FLAG_DATA_ACK;
    if (!h->reset_id || (payload_len && control && (!carries_ack || (h->challenge >> 48)))
        || (!payload_len && control != 0 && control != ROUTER_FLAG_START && control != ROUTER_FLAG_RST
            && control != (ROUTER_FLAG_START | ROUTER_FLAG_RST) && control != ROUTER_FLAG_CLOSE && control != ROUTER_FLAG_RECEIVE_BUSY)) {
        DEBUG_WARN(DEBUG_CATEGORY_ETCPROUTE, "router recv: malformed flags=%02x seq=%u len=%zu epoch=%016llx",
                   h->flags, h->seq, payload_len, (unsigned long long)h->reset_id);
        free_entry(entry); return;
    }
    if (!rconn) {
        if (!payload_len && control != ROUTER_FLAG_START) { free_entry(entry); return; }
        rconn = etcp_router_conn_get_key(inst, h->group_id, h->src_ed, h->svc_id);
        if (!rconn) { free_entry(entry); return; }
    }
    // Первые DATA могут обогнать CONFIRM. Только точный ответ на действующий запрос разрешает смену эпохи.
    if (payload_len && !carries_ack && h->challenge && h->reset_id != rconn->peer_reset_id && h->reset_id == rconn->pending_peer_id) {
        router_confirm_peer(rconn, h);
        if (rconn->closed) { free_entry(entry); return; }
    }
    if (control == ROUTER_FLAG_START) {
        if (h->challenge) router_challenge_peer(rconn, conn, h->reset_id, h->challenge, h->path_metric);
        else DEBUG_WARN(DEBUG_CATEGORY_ETCPROUTE, "router START missing nonce svc=%u", h->svc_id);
    } else if (control == ROUTER_FLAG_RST) {
        uint64_t now = get_time_tb();
        int verified = h->echo && ((h->echo == rconn->hello_nonce && now - rconn->hello_started_tb < ROUTER_CHALLENGE_LIFETIME_TB) ||
                       (h->reset_id == rconn->pending_peer_id && h->echo == rconn->pending_challenge &&
                        now - rconn->challenge_started_tb < ROUTER_CHALLENGE_LIFETIME_TB));
        if (h->peer_reset_id == rconn->reset_id && h->challenge && (verified || h->reset_id == rconn->peer_reset_id)) {
            router_control(rconn, conn, ROUTER_FLAG_START | ROUTER_FLAG_RST, h->reset_id, h->challenge, 0, h->path_metric);
            if (verified) {
                rconn->confirm_nonce = h->challenge;
                router_install_peer(rconn, h, h->seq);
            }
        } else if (h->peer_reset_id == rconn->reset_id && h->challenge && !h->echo) {
            // Адресат потерял состояние и встретил нашу DATA вместо START.
            // Проверяем новую эпоху встречным nonce до сброса рабочего канала.
            router_challenge_peer(rconn, conn, h->reset_id, h->challenge, h->path_metric);
        } else DEBUG_DEBUG(DEBUG_CATEGORY_ETCPROUTE, "router stale CHALLENGE svc=%u", h->svc_id);
    } else if (control == (ROUTER_FLAG_START | ROUTER_FLAG_RST)) {
        router_confirm_peer(rconn, h);
    } else if (h->peer_reset_id != rconn->reset_id || h->reset_id != rconn->peer_reset_id) {
        DEBUG_DEBUG(DEBUG_CATEGORY_ETCPROUTE, "router epoch mismatch: peer=%016llx svc=%u seq=%u flags=%02x received=%llx/%llx expected=%llx/%llx",
                    (unsigned long long)h->src_node_id, h->svc_id, h->seq, h->flags,
                    (unsigned long long)h->reset_id, (unsigned long long)h->peer_reset_id,
                    (unsigned long long)rconn->peer_reset_id, (unsigned long long)rconn->reset_id);
        if (payload_len) router_challenge_peer(rconn, conn, h->reset_id, 0, 0);
    } else if (control == ROUTER_FLAG_CLOSE) {
        router_close_and_notify(rconn);
    } else if (!payload_len) {
        if (!h->challenge) router_handle_ack(inst, rconn, h->seq, h->src_node_id, h->timestamp, control == ROUTER_FLAG_RECEIVE_BUSY, h->path_metric);
    } else {
        // Повторённая DATA содержит старый снимок. Он не должен снять более свежий RECEIVE_BUSY.
        uint32_t ack = (uint32_t)h->challenge;
        if (carries_ack && (int32_t)(ack - rconn->tx_acked) > 0) {
            DEBUG_TRACE(DEBUG_CATEGORY_ETCPROUTE, "router DATA_ACK received svc=%u seq=%u ack=%u", h->svc_id, h->seq, ack);
            router_handle_ack(inst, rconn, ack, h->src_node_id, (uint16_t)(h->challenge >> 32), 0, 0);
            if (rconn->closed || rconn->reset_id != h->peer_reset_id || rconn->peer_reset_id != h->reset_id) {
                free_entry(entry); return;
            }
        }
        rconn->last_recv_pkt_ts = h->timestamp;
        rconn->last_recv_pkt_local_tb = get_time_tb(); rconn->last_recv_updated = 1;
        if (payload_len <= 512) router_media_trace(conn,h,"decoded",rconn->rx_seq);
        router_handle_data_packet(rconn, conn, h->seq, entry);
    }
    free_entry(entry);
}

// ====================================================================
// Публичное API
// ====================================================================

// Инициализация роутера: создать реестр router_conns, очистить bindings и зарегистрировать
// обработчик ETCP_ID_SVC_ROUTE.
int etcp_router_init(struct UTUN_INSTANCE* inst) {
    if (!inst) { DEBUG_ERROR(DEBUG_CATEGORY_ETCPROUTE, "NULL instance"); return -1; }
    memset(&inst->router_bindings, 0, sizeof(inst->router_bindings));
    inst->router_conns = queue_new(inst->ua,
        ROUTER_CONN_HASH_SIZE, 0, ROUTER_CONN_KEY_SIZE, "router_conns");
    if (!inst->router_conns) {
        DEBUG_ERROR(DEBUG_CATEGORY_ETCPROUTE, "queue_new(router_conns) failed");
        return -1;
    }
    struct router_pipeline* p = u_calloc(1, sizeof(*p));
    if (!p) {
        DEBUG_ERROR(DEBUG_CATEGORY_ETCPROUTE, "router crypto dispatcher allocation failed");
        queue_free(inst->router_conns); inst->router_conns = NULL;
        return -1;
    }
    unsigned count = inst->config ? inst->config->global.router_crypto_threads : 0;
    p->inst = inst; p->window = 2 * (count ? count : 4); p->since = get_time_us();
    inst->router_pipeline = p;
    int ret = etcp_bind(inst, ETCP_ID_SVC_ROUTE, etcp_router_recv_cb);
    if (!ret) {
        ret = etcp_bind(inst, ETCP_ID_ROUTE_PRESSURE, router_pressure_recv);
        if (ret) etcp_unbind(inst, ETCP_ID_SVC_ROUTE);
    }
    if (ret != 0) {
        DEBUG_ERROR(DEBUG_CATEGORY_ETCPROUTE, "etcp_bind failed, ret=%d", ret);
        u_free(p); inst->router_pipeline = NULL;
        queue_free(inst->router_conns); inst->router_conns = NULL;
        return -1;
    }
    DEBUG_INFO(DEBUG_CATEGORY_ETCPROUTE, "etcp_router initialized for node %016llx", (unsigned long long)inst->node_id);
    return 0;
}

// Деинициализация: снять обработчик SVC_ROUTE, закрыть все conn и освободить реестр.
void etcp_router_destroy(struct UTUN_INSTANCE* inst) {
    if (!inst) return;
    etcp_unbind(inst, ETCP_ID_SVC_ROUTE);
    etcp_unbind(inst, ETCP_ID_ROUTE_PRESSURE);
    if (inst->router_pipeline) router_stop_pipeline(inst->router_pipeline);
    if (inst->router_conns) {
        struct ll_entry* entry;
        while ((entry = inst->router_conns->head) != NULL) {
            struct ETCP_ROUTER_CONN* rconn = (struct ETCP_ROUTER_CONN*)entry;
            router_close_and_notify(rconn);
        }
        queue_free(inst->router_conns);
        inst->router_conns = NULL;
    }
    for (struct ll_entry* entry = inst->connections ? inst->connections->head : NULL; entry; entry = entry->next) {
        struct ETCP_CONN* conn = ((struct conn_queue_entry*)entry->data)->conn;
        if (conn) etcp_router_transit_queues_destroy(conn);
    }
    memset(&inst->router_bindings, 0, sizeof(inst->router_bindings));
    u_free(inst->router_pipeline); inst->router_pipeline = NULL;
    DEBUG_INFO(DEBUG_CATEGORY_ETCPROUTE, "etcp_router destroyed");
}

// Зарегистрировать обработчик; callback=NULL снимает callback, readiness и crypto policy без ошибки отсутствия.
int etcp_router_bind(struct UTUN_INSTANCE* inst, uint8_t svc_id, etcp_recv_fn callback) {
    if (!inst) { DEBUG_ERROR(DEBUG_CATEGORY_ETCPROUTE, "NULL instance"); return -1; }
    if (!callback) {
        DEBUG_DEBUG(DEBUG_CATEGORY_ETCPROUTE, "unbind svc_id=%u", svc_id);
        router_cancel_jobs(inst, NULL, NULL, NULL, svc_id);
        inst->router_bindings.callbacks[svc_id] = inst->router_bindings.datagrams[svc_id] = NULL;
        inst->router_bindings.authorize[svc_id] = NULL;
        inst->router_bindings.receive_ready[svc_id] = NULL;
        inst->router_bindings.required_crypto[svc_id] = 0;
        inst->router_bindings.chat_policy[svc_id] = 0;
        return 0;
    }
    if (inst->router_bindings.callbacks[svc_id]) {
        if (inst->router_bindings.callbacks[svc_id] != callback) router_cancel_jobs(inst, NULL, NULL, NULL, svc_id);
        DEBUG_WARN(DEBUG_CATEGORY_ETCPROUTE, "overwriting svc_id=%u", svc_id);
    }
    inst->router_bindings.callbacks[svc_id] = callback;
    DEBUG_INFO(DEBUG_CATEGORY_ETCPROUTE, "svc_id=%u → cb=%p", svc_id, (void*)callback);
    return 0;
}

// Входящие DGRAM разрешаются отдельно от надёжного канала.
int etcp_router_bind_datagram(struct UTUN_INSTANCE* inst, uint8_t svc_id, etcp_recv_fn callback) {
    if (!inst || !callback || inst->router_bindings.datagrams[svc_id]) {
        DEBUG_ERROR(DEBUG_CATEGORY_ETCPROUTE, "router invalid DGRAM binding svc=%u",svc_id);
        return -1;
    }
    inst->router_bindings.datagrams[svc_id] = callback;
    DEBUG_INFO(DEBUG_CATEGORY_ETCPROUTE, "router DGRAM bound svc=%u",svc_id);
    return 0;
}

// Снять оба обработчика сервиса. Возвращает -1, если сервис не был зарегистрирован.
int etcp_router_unbind(struct UTUN_INSTANCE* inst, uint8_t svc_id) {
    if (!inst) { DEBUG_ERROR(DEBUG_CATEGORY_ETCPROUTE, "NULL instance"); return -1; }
    if (!inst->router_bindings.callbacks[svc_id] && !inst->router_bindings.datagrams[svc_id]) {
        DEBUG_WARN(DEBUG_CATEGORY_ETCPROUTE, "svc_id=%u not bound", svc_id);
        return -1;
    }
    router_cancel_jobs(inst, NULL, NULL, NULL, svc_id);
    inst->router_bindings.callbacks[svc_id] = inst->router_bindings.datagrams[svc_id] = NULL;
    inst->router_bindings.authorize[svc_id] = NULL;
    inst->router_bindings.receive_ready[svc_id] = NULL;
    inst->router_bindings.required_crypto[svc_id] = 0;
    inst->router_bindings.chat_policy[svc_id] = 0;
    DEBUG_INFO(DEBUG_CATEGORY_ETCPROUTE, "svc_id=%u", svc_id);
    return 0;
}

/* Установить политику исходящего канала отдельно от callback приёма. */
int etcp_router_set_tx_policy(struct UTUN_INSTANCE* inst, uint8_t svc_id, const struct router_tx_policy* policy) {
    if (!inst || (policy && (!policy->ack_timeout_tb || policy->ack_timeout_tb > INT_MAX))) {
        DEBUG_ERROR(DEBUG_CATEGORY_ETCPROUTE, "router TX policy: invalid instance or ACK timeout svc=%u", svc_id);
        return -1;
    }
    inst->router_bindings.tx_policy[svc_id] = policy;
    DEBUG_DEBUG(DEBUG_CATEGORY_ETCPROUTE, "router TX policy svc=%u live_route=%d ack_timeout_ms=%u", svc_id,
                policy != NULL, policy ? policy->ack_timeout_tb / 10 : 0);
    return 0;
}

int etcp_router_require_crypto(struct UTUN_INSTANCE* inst, uint8_t svc_id, uint8_t flags) {
    if (!inst || (!inst->router_bindings.callbacks[svc_id] && !inst->router_bindings.datagrams[svc_id]) || (flags & ~(ROUTER_FLAG_ENCRYPTED | ROUTER_FLAG_SIGNED)) ||
        (inst->router_bindings.authorize[svc_id] && !(flags & ROUTER_FLAG_SIGNED))) {
        DEBUG_ERROR(DEBUG_CATEGORY_ETCPROUTE, "router crypto policy invalid inst=%p svc=%u flags=%02x", (void*)inst, svc_id, flags);
        return -1;
    }
    inst->router_bindings.required_crypto[svc_id] = flags;
    DEBUG_INFO(DEBUG_CATEGORY_ETCPROUTE, "router crypto policy svc=%u required=%02x", svc_id, flags);
    return 0;
}

int etcp_router_set_authorize(struct UTUN_INSTANCE* inst, uint8_t svc_id,
                              int (*authorize)(struct UTUN_INSTANCE*, uint64_t, const uint8_t[32])) {
    if (!inst || (!inst->router_bindings.callbacks[svc_id] && !inst->router_bindings.datagrams[svc_id]) ||
        (authorize && !(inst->router_bindings.required_crypto[svc_id] & ROUTER_FLAG_SIGNED))) {
        DEBUG_ERROR(DEBUG_CATEGORY_ETCPROUTE, "router access policy requires bound signed service svc=%u", svc_id); return -1;
    }
    inst->router_bindings.authorize[svc_id] = authorize;
    DEBUG_INFO(DEBUG_CATEGORY_ETCPROUTE, "router access policy svc=%u enabled=%d", svc_id, authorize != NULL);
    return 0;
}

int etcp_router_set_chat_policy(struct UTUN_INSTANCE* inst, uint8_t svc_id, uint8_t flags,
                               int (*authorize)(struct UTUN_INSTANCE*, uint64_t, const uint8_t[32])) {
    if (!inst || (!inst->router_bindings.callbacks[svc_id] && !inst->router_bindings.datagrams[svc_id]) || !authorize || !(flags & ROUTER_FLAG_SIGNED)
        || (flags & ~(ROUTER_FLAG_SIGNED | ROUTER_FLAG_ENCRYPTED))
        || inst->router_bindings.authorize[svc_id] || inst->router_bindings.required_crypto[svc_id]) {
        DEBUG_ERROR(DEBUG_CATEGORY_ETCPROUTE, "router CHAT policy invalid or already configured svc=%u flags=%02x", svc_id, flags);
        return -1;
    }
    inst->router_bindings.required_crypto[svc_id] = flags;
    inst->router_bindings.authorize[svc_id] = authorize;
    inst->router_bindings.chat_policy[svc_id] = 1;
    DEBUG_INFO(DEBUG_CATEGORY_ETCPROUTE, "router CHAT policy svc=%u required=%02x; UTUN unchanged", svc_id, flags);
    return 0;
}

void etcp_router_revalidate_group(struct UTUN_INSTANCE* inst, uint64_t group_id) {
    if (!inst) return;
    for (;;) {
        struct ETCP_ROUTER_CONN* denied = NULL;
        for (struct ll_entry* e = inst->router_conns ? inst->router_conns->head : NULL; e; e = e->next) {
            struct ETCP_ROUTER_CONN* c = (struct ETCP_ROUTER_CONN*)e;
            if (c->group_id == group_id && !router_allowed(inst, group_id, c->remote_ed, c->svc_id)) { denied = c; break; }
        }
        if (!denied) return;
        router_close_and_notify(denied);
    }
}

void etcp_router_set_receive_ready(struct UTUN_INSTANCE* inst, uint8_t svc_id,
                                  int (*ready)(const struct ETCP_ROUTER_CONN*, const uint8_t*, size_t)) {
    if (!inst) { DEBUG_ERROR(DEBUG_CATEGORY_ETCPROUTE, "router receive readiness: NULL instance"); return; }
    inst->router_bindings.receive_ready[svc_id] = ready;
}

static void router_receive_pump(void* arg) {
    struct ETCP_ROUTER_CONN* rconn = arg;
    rconn->receive_pump = NULL;
    if (rconn->closed) return;
    // Физический recv_conn мог исчезнуть за время дискового I/O; сервис получает стабильный instance.
    router_try_assembly(rconn, NULL);
    if (!rconn->closed) router_schedule_ack(rconn, 0);
}

void etcp_router_resume_receive(struct UTUN_INSTANCE* inst, uint64_t group, uint64_t peer, uint8_t svc_id) {
    etcp_router_conn_resume_receive(inst ? router_conn_find(inst, group, peer, svc_id) : NULL);
}

void etcp_router_conn_resume_receive(struct ETCP_ROUTER_CONN* rconn) {
    if (!rconn || rconn->closed || !rconn->receive_blocked || rconn->receive_pump) return;
    rconn->receive_pump = uasync_call_soon(rconn->inst->ua, rconn, router_receive_pump);
    if (!rconn->receive_pump) DEBUG_ERROR(DEBUG_CATEGORY_ETCPROUTE, "router receive resume allocation failed svc=%u", rconn->svc_id);
}

// Отправить сервисный пакет. entry->dgram[0] = svc_id, остальное — payload. Берёт на себя
// освобождение entry в любом исходе. dst==self — loopback-доставка.
static int router_send_entry(struct UTUN_INSTANCE* inst, uint64_t group_id, uint64_t dst_node_id, const uint8_t* ed,
                             struct ll_entry* entry, int force, int mode) {
    if (!inst || !entry) {
        DEBUG_ERROR(DEBUG_CATEGORY_ETCPROUTE, "NULL inst=%p entry=%p", (void*)inst, (void*)entry);
        if (entry) { queue_dgram_free(entry); queue_entry_free(entry); } return -1;
    }
    if (!entry->dgram || entry->len < 1) {
        DEBUG_ERROR(DEBUG_CATEGORY_ETCPROUTE, "empty entry: dgram=%p len=%u dst=0x%016llx force=%d",
                   (void*)entry->dgram, entry->len, (unsigned long long)dst_node_id, force); queue_dgram_free(entry); queue_entry_free(entry); return -1;
    }
    uint8_t  svc_id      = entry->dgram[0];
    size_t   payload_len = entry->len - 1;

    if (ed ? !memcmp(ed, inst->my_ed25519_pubkey, 32) : dst_node_id == inst->node_id) {
        DEBUG_TRACE(DEBUG_CATEGORY_ETCPROUTE, "loopback svc_id=%u len=%zu", svc_id, payload_len);
        return router_deliver_loopback(inst, group_id, svc_id, entry, mode);
    }

    if (inst->router_bindings.tx_policy[svc_id] && !router_route_conn(inst, group_id, dst_node_id, svc_id, ed)) {
        DEBUG_WARN(DEBUG_CATEGORY_ETCPROUTE, "router TX rejected: no live path group=%016llx peer=%016llx svc=%u bytes=%zu",
                   (unsigned long long)group_id, (unsigned long long)dst_node_id, svc_id, payload_len);
        free_entry(entry); return -1;
    }
    struct ETCP_ROUTER_CONN* rconn = ed ? etcp_router_conn_get_key(inst, group_id, ed, svc_id) : etcp_router_conn_get(inst, group_id, dst_node_id, svc_id);
    if (!rconn) { queue_dgram_free(entry); queue_entry_free(entry); return -1; }

    int ret = router_enqueue_send(rconn, entry->dgram + 1, payload_len, force, mode);
    queue_dgram_free(entry); queue_entry_free(entry);
    return ret;
}

int etcp_route_send_datagram_key(struct UTUN_INSTANCE* inst, uint64_t group, const uint8_t peer[32], uint8_t svc,
                                 const uint8_t* data, size_t len, int mode, uint32_t* seq) {
    uint8_t x[32];
    if (!inst || !inst->router_pipeline || inst->router_pipeline->stopping || !peer || !data || !len ||
        (mode & ~(ROUTER_FLAG_SIGNED | ROUTER_FLAG_ENCRYPTED)) || len > etcp_router_payload_limit(mode) ||
        sc_identity_public_x("router DGRAM",peer,x) != SC_OK) {
        DEBUG_WARN(DEBUG_CATEGORY_ETCPROUTE,"router DGRAM invalid svc=%u bytes=%zu mode=%x",svc,len,mode);
        return -1;
    }
    struct SVC_ROUTE_HDR h = {.cmd=ETCP_ID_SVC_ROUTE, .svc_id=svc, .flags=ROUTER_FLAG_DGRAM | mode,
        .seq=++inst->router_pipeline->datagram_seq, .group_id=group,
        .src_node_id=inst->node_id, .dst_node_id=sc_derive_node_id_from_pubkey(x)};
    memcpy(h.src_ed,inst->my_ed25519_pubkey,32);
    memcpy(h.dst_ed,peer,32);
    if (router_group_address(inst,&h) || !router_datagram_allowed(inst,&h,0)) return -1;
    int local = !memcmp(h.src_ed,peer,32);
    struct ETCP_CONN* link = local ? NULL : router_route_conn(inst,group,h.dst_node_id,svc,peer);
    if (!local && (!link || link->close_requested || link->state == 2 || !link->send_input_q)) {
        DEBUG_DEBUG(DEBUG_CATEGORY_ETCPROUTE,"router DGRAM no path svc=%u dst=%llx",svc,(unsigned long long)h.dst_node_id);
        return -1;
    }
    struct ll_entry* e = ll_alloc_lldgram(sizeof(h)+len);
    if (!e) { DEBUG_ERROR(DEBUG_CATEGORY_ETCPROUTE,"router DGRAM allocation failed bytes=%zu",len); return -1; }
    memcpy(e->dgram,&h,sizeof(h));
    memcpy(e->dgram+sizeof(h),data,len);
    e->len = sizeof(h)+len;
    if (seq) *seq = h.seq;
    if (local) {
        struct ETCP_CONN self = {.instance=inst, .peer_node_id=inst->node_id};
        return router_deliver(NULL,&self,e);
    }
    DEBUG_TRACE(DEBUG_CATEGORY_ETCPROUTE,"router DGRAM submit svc=%u seq=%u flags=%02x bytes=%zu",svc,h.seq,h.flags,len);
    if (mode ? router_queue_packet(link,e,mode,NULL) : router_source_send(link,e,0)) {
        free_entry(e); return -1;
    }
    return 0;
}

int etcp_route_send(struct UTUN_INSTANCE* inst, uint64_t group_id, uint64_t dst_node_id, struct ll_entry* entry, int force, int mode) {
    return router_send_entry(inst, group_id, dst_node_id, NULL, entry, force, mode);
}

int etcp_route_send_key(struct UTUN_INSTANCE* inst, uint64_t group_id, const uint8_t ed[32], struct ll_entry* entry, int force, int mode) {
    uint8_t x[32];
    if (sc_identity_public_x("router send", ed, x) != SC_OK) { if (entry) free_entry(entry); return -1; }
    return router_send_entry(inst, group_id, sc_derive_node_id_from_pubkey(x), ed, entry, force, mode);
}

// Рестарт локального состояния для peer+svc в группе (перезапуск удалённой стороны): уведомить
// сервис пустой кодограммой и сбросить conn.
void etcp_router_conn_restart(struct UTUN_INSTANCE* inst, uint64_t group_id, uint64_t remote_node_id, uint8_t svc_id) {
    struct ETCP_ROUTER_CONN* rconn = router_conn_find(inst, group_id, remote_node_id, svc_id);
    if (!rconn) return;

    DEBUG_INFO(DEBUG_CATEGORY_ETCPROUTE, "router_restart: svc_id=%u remote=%016llx reset_id=%016llx — resetting local state",
               svc_id, (unsigned long long)remote_node_id, (unsigned long long)rconn->reset_id);

    if (rconn->closed) return;
    uint64_t new_id;
    if (router_random_id(&new_id) != 0) { router_close_and_notify(rconn); return; }
    router_cancel_jobs(inst, NULL, &group_id, rconn->remote_ed, svc_id);
    if (router_conn_reset(rconn) != 0) { router_close_and_notify(rconn); return; }
    rconn->reset_id = new_id;
    rconn->pending_peer_id = 0; rconn->pending_challenge = 0; rconn->challenge_started_tb = rconn->challenge_sent_tb = 0;
    router_send_close_to_service(rconn);
    if (!rconn->closed) router_handshake_start(rconn);
}

/* Снимок логической доставки: физические копии inflight второй раз не учитываются. */
static int router_tx_stats(const struct ETCP_ROUTER_CONN* rconn, uint64_t now_us, struct ETCP_ROUTER_TX_STATS* out) {
    if (!out) { DEBUG_ERROR(DEBUG_CATEGORY_ETCPROUTE, "router TX snapshot without output"); return -1; }
    if (!rconn || rconn->closed) { memset(out, 0, sizeof(*out)); return 1; }
    struct ETCP_ROUTER_TX_STATS result = {
        .local_epoch = rconn->reset_id, .peer_epoch = rconn->peer_reset_id,
        .queued_bytes = rconn->send_q->total_bytes, .inflight_bytes = rconn->inflight_q->total_bytes,
        .queued_packets = rconn->send_q->count, .inflight_packets = rconn->inflight_q->count,
        .ack_next_seq = rconn->tx_acked,
        .acked_bytes = rconn->delivery.bytes, .acked_packets = rconn->delivery.packets,
        .delivery_rtt_us = rconn->delivery_rtt_us, .last_ack_us = rconn->delivery.packets ? rconn->delivery.last_us : 0,
        .rtt_us = (uint32_t)rconn->rtt * 100,
        .baseline_rtt_us = rconn->minrtt_window_count ? (uint32_t)rconn->minrtt * 100 : 0,
        .ready = rconn->peer_reset_id != 0, .no_route = rconn->no_route,
        .receive_busy = rconn->peer_receive_blocked, .probing = rconn->minrtt_probe
    };
    if (rconn->pair) {
        result.pair_window_bytes = rconn->pair->window;
        result.pair_inflight_bytes = router_pair_bytes(rconn->pair, 0);
        result.transit_bytes = rconn->pair->queued;
        result.pair_blocked = rconn->send_blocked && rconn->pair->limited;
    }
    if (route_tx_meter_window(&rconn->delivery, now_us, &result.window) < 0) return -1;
    if (rconn->send_q->head)
        result.queued_age_us = now_us - ((struct router_pending*)rconn->send_q->head->data)->enqueued_us;
    if (rconn->inflight_q->head)
        result.inflight_age_us = now_us - ((struct ROUTER_INFLIGHT*)rconn->inflight_q->head)->enqueued_us;
    *out = result;
    return 0;
}

int etcp_router_tx_stats(struct UTUN_INSTANCE* inst, uint64_t group, uint64_t peer, uint8_t svc,
                         uint64_t now_us, struct ETCP_ROUTER_TX_STATS* out) {
    if (!inst) { DEBUG_ERROR(DEBUG_CATEGORY_ETCPROUTE, "router TX snapshot without instance"); return -1; }
    return router_tx_stats(router_conn_find(inst, group, peer, svc), now_us, out);
}

int etcp_router_tx_stats_key(struct UTUN_INSTANCE* inst, uint64_t group, const uint8_t ed[32], uint8_t svc,
                             uint64_t now_us, struct ETCP_ROUTER_TX_STATS* out) {
    if (!inst || !ed) { DEBUG_ERROR(DEBUG_CATEGORY_ETCPROUTE, "router TX snapshot without peer identity"); return -1; }
    return router_tx_stats(etcp_router_conn_lookup(inst, group, ed, svc), now_us, out);
}

void etcp_router_cancel_request(struct router_send_request* h) {
    if (!h || !h->conn) return;
    struct ETCP_ROUTER_CONN *rconn = h->conn;
    DEBUG_DEBUG(DEBUG_CATEGORY_ETCPROUTE, "router producer cancelled svc=%u waited_us=%llu",
                rconn->svc_id, (unsigned long long)(get_time_us() - h->since_us));
    rconn->send_request = NULL; memset(h, 0, sizeof(*h));
    if (!rconn->send_q->head && rconn->retrans_seq == rconn->retrans_end) router_cancel_send_waiter(rconn);
    if (!rconn->send_q->head) router_send_watchdog_disarm(rconn);
}

int etcp_router_request_send(struct ETCP_ROUTER_CONN* rconn, struct router_send_request* h,
                             void (*ready)(struct ETCP_ROUTER_CONN*, void*), void* arg) {
    if (!rconn || rconn->closed || !h || !ready) {
        DEBUG_ERROR(DEBUG_CATEGORY_ETCPROUTE, "router producer registration: missing/closed channel, handle or callback"); return -1;
    }
    if ((h->conn && h->conn != rconn) || (rconn->send_request && rconn->send_request != h)
        || (h->conn && (h->ready != ready || h->arg != arg))) {
        DEBUG_ERROR(DEBUG_CATEGORY_ETCPROUTE, "router producer registration conflicts svc=%u", rconn->svc_id); return -1;
    }
    if (h->conn) return 0;
    *h = (struct router_send_request){rconn, ready, arg, get_time_us()}; rconn->send_request = h;
    router_send_kick(rconn); router_send_watchdog_arm(rconn);
    return 0;
}

void etcp_router_conn_on_send_ready(struct ETCP_ROUTER_CONN* rconn, struct queue_waiter_handle* h,
                                    queue_threshold_callback_fn callback, void* arg) {
    if (!h) return;
    if (h->internal || h->call_soon_id) queue_waiter_cancel(h->defer_q, h);
    if (!rconn || rconn->closed || !rconn->send_q) return;
    if (rconn->inst->router_bindings.tx_policy[rconn->svc_id] && !router_send_conn(rconn)) return;
    h->defer_q = rconn->send_q; /* Keep the registration queue across route/session replacement. */
    queue_waiter_wait(rconn->send_q, h, callback, arg);
}

// Отменяем исходную регистрацию по handle, в том числе после смены маршрута.
void etcp_router_cancel_send_ready(struct queue_waiter_handle* h) {
    if (h && (h->internal || h->call_soon_id)) queue_waiter_cancel(h->defer_q, h);
}

int etcp_router_conn_send_q_has_room(const struct ETCP_ROUTER_CONN* rconn) {
    if (!rconn || rconn->closed || !rconn->send_q) return 0;
    return rconn->send_q->count <= rconn->send_q->threshold_max_packets
        && (rconn->send_q->threshold_max_bytes == 0 || rconn->send_q->total_bytes <= rconn->send_q->threshold_max_bytes);
}

// ====================================================================
// API seq-подключений
// ====================================================================

// Найти/создать состояние seq-подключения по (group_id, remote_node_id, svc_id): выделяет conn,
// инициализирует случайную эпоху reset_id и очереди.
struct ETCP_ROUTER_CONN* etcp_router_conn_get(struct UTUN_INSTANCE* inst, uint64_t group_id, uint64_t id, uint8_t svc) {
    if (!inst || !inst->router_conns) return NULL;
    const uint8_t* ed = NULL;
    uint8_t member[SC_PUBKEY_SIZE];
    struct TOPO_GROUP* group = topo_groups_find(inst->topo_groups, group_id);
    if (router_crypto_format(inst, group_id) == ROUTE_CRYPTO_CHAT) {
        const char* channel = topo_groups_channel(inst->topo_groups, group_id);
        if (!group_policy_member_keys(inst, channel, id, 1, NULL, member)) ed = member;
    } else {
        struct TOPO_GROUP_NODE* peer = topo_node_find_by_id(group, id);
        struct TOPO_NODE* node = peer ? peer->identity : topo_node_registry_find(inst->topo_groups, id);
        if (node) ed = node->ed25519_public_key;
        else if (peer && peer->address_indexed) ed = peer->ed25519;
        else {
            struct ETCP_CONN* conn = instance_find_conn(inst, id);
            if (conn) ed = conn->peer_ed25519_pubkey;
        }
    }
    if (!ed) {
        DEBUG_WARN(DEBUG_CATEGORY_ETCPROUTE, "router channel needs full identity group=%016llx peer=%016llx svc=%u",
                   (unsigned long long)group_id, (unsigned long long)id, svc); return NULL;
    }
    return etcp_router_conn_get_key(inst, group_id, ed, svc);
}

struct ETCP_ROUTER_CONN* etcp_router_conn_get_key(struct UTUN_INSTANCE* inst, uint64_t group_id, const uint8_t ed[32], uint8_t svc_id) {
    if (!inst || !inst->router_conns) return NULL;
    uint8_t x[32];
    if (sc_identity_public_x("router channel", ed, x) != SC_OK) return NULL;
    uint64_t remote_node_id = sc_derive_node_id_from_pubkey(x);
    if (!router_allowed(inst, group_id, ed, svc_id)) return NULL;
    if (router_crypto_format(inst, group_id) == ROUTE_CRYPTO_CHAT) {
        const char* channel = topo_groups_channel(inst->topo_groups, group_id);
        if (!group_policy_member_key_allowed(inst, channel, x, ed, 0)) {
            DEBUG_WARN(DEBUG_CATEGORY_ETCPROUTE, "router channel key not admitted group=%016llx peer=%016llx",
                       (unsigned long long)group_id, (unsigned long long)remote_node_id); return NULL;
        }
    }
    struct ETCP_ROUTER_CONN* rconn = etcp_router_conn_lookup(inst, group_id, ed, svc_id);
    if (rconn) return rconn;

    size_t data_size = sizeof(struct ETCP_ROUTER_CONN) - sizeof(struct ll_entry);
    rconn = (struct ETCP_ROUTER_CONN*)queue_entry_new(data_size);
    if (!rconn) { DEBUG_ERROR(DEBUG_CATEGORY_ETCPROUTE, "router_conn_get: queue_entry_new failed"); return NULL; }
    rconn->group_id       = group_id;
    rconn->remote_node_id = remote_node_id; memcpy(rconn->remote_ed, ed, 32);
    rconn->svc_id         = svc_id;
    rconn->inst           = inst;
    rconn->last_dgram_ts  = get_current_timestamp();
    if (router_random_id(&rconn->reset_id) != 0) { queue_entry_free(&rconn->ll); return NULL; }
    if (router_conn_reset(rconn) != 0) {
        DEBUG_ERROR(DEBUG_CATEGORY_ETCPROUTE, "router_conn_get: queue_new failed");
        router_conn_free_queues(rconn);
        queue_entry_free(&rconn->ll);
        return NULL;
    }
    DEBUG_INFO(DEBUG_CATEGORY_ETCPROUTE, "router_conn: new conn group=%016llx remote=%016llx svc_id=%u crypto=%s",
               (unsigned long long)group_id, (unsigned long long)remote_node_id, svc_id,
               router_crypto_format(inst, group_id) == ROUTE_CRYPTO_CHAT ? "encrypted author signature" : "UTUN service mode");
    queue_data_put_with_index(inst->router_conns, &rconn->ll);
    return rconn;
}

// Отправить данные (payload без svc_id) с авто-seq и контролем inflight. mode — биты
// ROUTE_CRYPTO_SIGN / ROUTE_CRYPTO_ENCRYPT для UTUN; CHAT всегда использует обе защиты.
int etcp_router_conn_send(struct ETCP_ROUTER_CONN* rconn,
                          const uint8_t* data, size_t len, int mode) {
    if (!rconn || !data || len == 0) {
        DEBUG_ERROR(DEBUG_CATEGORY_ETCPROUTE, "router_conn_send: invalid args rconn=%p data=%p len=%zu",
                    (void*)rconn, (const void*)data, len);
        return -1;
    }
    if (rconn->inst->router_bindings.tx_policy[rconn->svc_id] && !router_send_conn(rconn)) {
        DEBUG_WARN(DEBUG_CATEGORY_ETCPROUTE, "router TX rejected: no live path group=%016llx peer=%016llx svc=%u bytes=%zu",
                   (unsigned long long)rconn->group_id, (unsigned long long)rconn->remote_node_id, rconn->svc_id, len);
        return -1;
    }
    return router_enqueue_send(rconn, data, len, 0, mode);
}

// Закрыть seq-подключение (нормальное закрытие с уведомлением сервиса и пира).
void etcp_router_conn_close(struct ETCP_ROUTER_CONN* rconn) {
    router_close_and_notify(rconn);
}

// Сбросить ретрансмиты для всех router_conn к узлу (без коллбэков и без CLOSE — облегчённо,
// для etcp_conn_reinit, чтобы избежать гонки с очисткой ETCP-очередей).
void etcp_router_pause_retrans_for_node(struct UTUN_INSTANCE* inst, const uint8_t ed[32]) {
    if (!inst || !inst->router_conns) return;
    for (struct ll_entry* e = inst->router_conns->head; e; e = e->next) {
        struct ETCP_ROUTER_CONN* rconn = (struct ETCP_ROUTER_CONN*)e;
        if (rconn->closed || memcmp(rconn->remote_ed, ed, 32)) continue;
        router_cancel_send_waiter(rconn);
        DEBUG_INFO(DEBUG_CATEGORY_ETCPROUTE, "router transport reinit: peer=%016llx svc=%u retained=%d queued=%d acked=%u sent=%u",
                   (unsigned long long)rconn->remote_node_id, rconn->svc_id, queue_entry_count(rconn->inflight_q),
                   queue_entry_count(rconn->send_q), rconn->tx_acked, rconn->tx_sent);
        if (queue_entry_count(rconn->inflight_q) && !rconn->retrans_timer) router_retrans_schedule(rconn);
        router_send_watchdog_arm(rconn);
    }
}

/* Для этих сервисов маршрутом и сроком годности данных владеет приложение.
 * В частности, повтор тела файла требует нового разрешения conn_mgr. */
static int router_needs_service_restart(const struct ETCP_ROUTER_CONN* c) {
    switch (c->svc_id) {
        case ETCP_RT_ID_MEDIA_DELIVERY:
        case ETCP_RT_ID_FILE_TRANSFER:
        case ETCP_RT_ID_MEMBER_FILES:
        case ETCP_RT_ID_CLIPBOARD_FILES:
        case ETCP_RT_ID_GROUP_AVATAR:
        case ETCP_RT_ID_DM_MEDIA:
        case ETCP_RT_ID_CONN_MGR:
        case ETCP_RT_ID_CALL:
        case ETCP_RT_ID_CALL_AUDIO:
        case ETCP_RT_ID_CALL_VIDEO:
        case ETCP_RT_ID_CALL_VIDEO_CONTROL:
        case ETCP_RT_ID_RADIO_CALL:
        case ETCP_RT_ID_MP3_AUDIO:
        case ETCP_RT_ID_MP3_CONTROL:
        case ETCP_RT_ID_MP3_REMOTE:
        case ETCP_RT_ID_VIDEO_REMOTE:
        case ETCP_RT_ID_STREAM:
            return 1;
        default:
            return c->inst->router_bindings.tx_policy[c->svc_id] != NULL;
    }
}

static void router_node_lost(struct UTUN_INSTANCE* inst, uint64_t group_id, const uint8_t ed[32], int temporary) {
    if (!inst || !inst->router_conns) return;
    if (!temporary) router_cancel_jobs(inst, NULL, &group_id, ed, -1);
    // Один канал на svc_id. Close может снять другие каналы с реестра, но освобождает память отложенно.
    struct ETCP_ROUTER_CONN* to_close[SVC_ROUTE_MAX_BINDINGS];
    unsigned count = 0;
    for (struct ll_entry* entry = inst->router_conns->head; entry; entry = entry->next) {
        struct ETCP_ROUTER_CONN* c = (struct ETCP_ROUTER_CONN*)entry;
        if (c->group_id != group_id || memcmp(c->remote_ed, ed, 32)) continue;
        if (!temporary || router_needs_service_restart(c)) {
            to_close[count++] = c;
            continue;
        }
        if (c->route_deadline_tb && c->no_route) continue;
        if (!c->route_deadline_tb) c->route_deadline_tb = get_time_tb() + router_no_ack_timeout(c);
        router_cancel_send_waiter(c);
        if (c->handshake_timer) {
            uasync_cancel_timeout(inst->ua, c->handshake_timer);
            c->handshake_timer = NULL;
            c->handshake_interval_tb = 0;
        }
        DEBUG_DEBUG(DEBUG_CATEGORY_ETCPROUTE, "router retain group=%016llx peer=%016llx svc=%u epoch=%016llx acked=%u sent=%u queued=%d",
                    (unsigned long long)group_id, (unsigned long long)c->remote_node_id, c->svc_id,
                    (unsigned long long)c->reset_id, c->tx_acked, c->tx_sent, queue_entry_count(c->send_q));
        router_set_no_route(c);
        if (!c->no_route_timer) {
            DEBUG_ERROR(DEBUG_CATEGORY_ETCPROUTE, "router: failed to schedule route recovery svc=%u", c->svc_id);
            to_close[count++] = c;
        }
    }
    for (unsigned i = 0; i < count; i++) router_close_and_notify(to_close[i]);
}

void etcp_router_chat_route_lost(struct TOPO_GROUP* group, const uint8_t ed[32]) {
    router_node_lost(group->instance, group->group_id, ed, 1);
}

void etcp_router_conn_close_all_for_node(struct UTUN_INSTANCE* inst, uint64_t group_id, const uint8_t ed[32]) {
    router_node_lost(inst, group_id, ed, 0);
}

/* Service stop: discard every logical channel in a group before its routes disappear.
 * Call after service producers have cancelled their waiters. */
void etcp_router_close_group(struct UTUN_INSTANCE* inst, uint64_t group_id) {
    if (!inst) return;
    router_cancel_jobs(inst, NULL, &group_id, NULL, -1);
    /* Notifications may close other channels too; do not retain list cursors across them. */
    while (inst->router_conns) {
        struct ll_entry* entry = inst->router_conns->head;
        while (entry && ((struct ETCP_ROUTER_CONN*)entry)->group_id != group_id) entry = entry->next;
        if (!entry) break;
        router_close_and_notify((struct ETCP_ROUTER_CONN*)entry);
    }
    for (struct ll_entry* e = inst->connections ? inst->connections->head : NULL; e; e = e->next) {
        struct ETCP_CONN* conn = ((struct conn_queue_entry*)e->data)->conn;
        if (!conn) continue;
        struct ll_entry* entry = conn->transit_queues ? conn->transit_queues->head : NULL;
        while (entry) {
            struct TRANSIT_QUEUE* transit = (struct TRANSIT_QUEUE*)entry; entry = entry->next;
            if (transit->group_id == group_id) transit_queue_destroy(conn, transit);
        }
    }
}
