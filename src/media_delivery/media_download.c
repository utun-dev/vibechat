// media_download.c — получение блоков в uasync с общей очередью по ключу держателя.
// Ручные загрузки обслуживаются по порядку кликов. Поиск копий и таймауты
// обслуживает watchdog, неполные записи сбрасывает отдельный таймер файла.
#include "media_trace.h"
#include "media_plan.h"
#include "media_download.h"
#include "media_delivery.h"
#include "media_delivery_proto.h"
#include "../media_delivery/media_index.h"
#include "../utun_instance.h"
#include "../routing_layer/etcp_router.h"
#include "../routing_layer/conn_mgr.h"
#include "../routing_layer/topo_group.h"
#include "../routing_layer/topo_node.h"
#include "../routing_layer/topo_node_sqlite.h"
#include "../chat/group_policy.h"
#include "../chat/chat_setting.h"
#include "../transport_layer/etcp_api.h"
#include "../transport_layer/secure_channel.h"
#include "../lib/debug_config.h"
#include "../lib/mem.h"
#include "../lib/u_async.h"
#include "../lib/platform_compat.h"
#include "../../lib/db_async.h"
#include "../media_async/media_async.h"
#include "../attachments/service.h"
#include <string.h>
#include <stdio.h>
#include <errno.h>
#include <openssl/evp.h>
#include <openssl/sha.h>
#include <openssl/rand.h>

#define MDL_ID "media_download"

#define DL_PROFILE(dl, event, fmt, ...) \
    CHAT_PROFILE(DEBUG_CATEGORY_MEDIA, event " id=%s " fmt, PROFILE_UUID((dl)->media_id), ##__VA_ARGS__)

#ifdef UTUN_CHAT_PROFILE
/* Снимки счётчиков канала при запросе и смене держателя. Lookup не создаёт соединение. */
static void profile_route(struct media_download* dl, int bi, const uint8_t peer[32], const char* stage) {
    struct ETCP_ROUTER_CONN* r = etcp_router_conn_lookup(dl->inst, dl->group_id, peer, ETCP_RT_ID_MEDIA_DELIVERY);
    if (!r) {
        DL_PROFILE(dl, "route", "b=%d stage=%s peer=%.8s missing=1", bi, stage, sc_public_key_hex(peer, (char[65]){0}));
        return;
    }
    DL_PROFILE(dl, "route", "b=%d stage=%s peer=%.8s rx=%u tx=%u ack=%u dup=%u retry=%u oob=%u reorder=%u incoming=%u "
        "blocked=%u remote_busy=%u no_route=%u sign_fail=%u", bi, stage, sc_public_key_hex(peer, (char[65]){0}),
        r->c_pkts_rcvd, r->c_pkts_sent, r->c_ack_recv, r->c_dup_dropped, r->c_retrans_done, r->c_oob_dropped,
        r->recv_q ? r->recv_q->count : 0, r->incoming_q ? r->incoming_q->count : 0, r->receive_blocked,
        r->peer_receive_blocked, r->no_route, r->c_sign_fail);
}

/* Не логируем каждый пакет: первая порция, конец блока и сводка раз в полсекунды.
 * Пауза считается между приёмами, запись включает открытие, seek, fwrite и fclose. */
static void profile_chunk(struct media_download* dl, int bi, uint64_t arrived, uint32_t end) {
    struct media_download_block* b = &dl->blocks[bi];
    uint64_t gap = b->received_us ? arrived - b->received_us : 0;
    b->received_us = arrived;
    b->chunk_count++;
    if (gap > b->max_gap_us) b->max_gap_us = gap;
    if (b->sample_us && arrived - b->sample_us < 500000 && end < b->expected_size) return;
    struct TOPO_GROUP* group = topo_groups_find(dl->inst->topo_groups, dl->group_id);
    struct TOPO_GROUP_NODE* node = group ? topo_node_find_by_ed(group, b->holders[b->holder_idx]) : NULL;
    const struct TOPO_NODEPATH* path = topo_node_pair_path(node,dl->inst->node_id);
    DL_PROFILE(dl, "rx", "b=%d end=%u n=%u writes=%u io=%llu maxio=%llu gap=%llu rtt_tb=%u hops=%d",
        bi, end, b->chunk_count, b->write_count,
        (unsigned long long)b->write_us, (unsigned long long)b->max_write_us, (unsigned long long)b->max_gap_us,
        node ? topo_path_rtt(path) : 0, path ? (int)path->hop_count : -1);
    b->sample_us = arrived;
    b->write_us = b->max_write_us = b->max_gap_us = b->chunk_count = b->write_count = 0;
}
#endif

/* ── helpers ── */

static struct media_download* md_dl_find(struct UTUN_INSTANCE* inst, uint64_t group, const uint8_t* media_id) {
    struct ll_queue* queue = inst->md.downloads;
    if (!queue) return NULL;
    if (group) {
        uint8_t key[MEDIA_DOWNLOAD_KEY_SIZE];
        memcpy(key, &group, sizeof(group)); memcpy(key + sizeof(group), media_id, 16);
        struct ll_entry* e = queue_find_data_by_index(queue, key);
        return e ? (void*)e->data : NULL;
    }
    for (struct ll_entry* e = queue->head; e; e = e->next) {
        struct media_download* dl = (void*)e->data;
        if (!memcmp(dl->media_id, media_id, 16)) return dl;
    }
    return NULL;
}

static uint64_t md_dl_stall_tb(struct UTUN_INSTANCE* inst) {
    return inst->md.dl_stall_timeout_tb > 0 ? (uint64_t)inst->md.dl_stall_timeout_tb : MEDIA_DL_STALL_TIMEOUT_TB;
}

/* Базовый интервал — мягкий порог поиска альтернатив. Первый ответ имеет
 * три интервала, остановившийся поток два. В тестах базовый период сокращается. */
static uint64_t md_dl_deadline(const struct media_download* dl, const struct media_download_block* b) {
    uint64_t timeout = md_dl_stall_tb(dl->inst) * (b->state == MD_BLK_REQ ? 3 : 2);
    // У единственного поставщика ждём UP дольше, но после истечения резерва подтверждать уже нечего.
    if (b->state == MD_BLK_CONN && b->primary.connecting && b->num_holders == 1) timeout = MEDIA_RESERVE_TTL_TB;
    uint64_t left = b->network_wait_tb < MEDIA_DL_NETWORK_WAIT_TB ? MEDIA_DL_NETWORK_WAIT_TB - b->network_wait_tb : 0;
    return b->last_progress_tb + (timeout < left ? timeout : left);
}

static int md_dl_max_attempts(struct UTUN_INSTANCE* inst) {
    return inst->md.dl_max_attempts > 0 ? inst->md.dl_max_attempts : MEDIA_DL_MAX_ATTEMPTS;
}

static int md_dl_block_index(struct media_download* dl, const uint8_t* block_id) {
    for (int i = 0; i < dl->num_blocks; i++)
        if (memcmp(dl->blocks[i].block_id, block_id, 16) == 0) return i;
    return -1;
}

static int md_dl_block_inflight(const struct media_download_block* block) {
    return block->state == MD_BLK_CONN || block->state == MD_BLK_REQ || block->state == MD_BLK_RECV;
}

/* Все группы делят лимит по ключу держателя. Уже начатый AUTO можно только
 * дополнить одним MANUAL другого файла. Два блока одного файла требуют разных узлов. */
static int md_dl_precedes(const struct media_download* a, const struct media_download* b) {
    if (!b) return 1;
    if (a->manual_order || b->manual_order) return a->manual_order && (!b->manual_order || a->manual_order < b->manual_order);
    if (a->started != b->started) return a->started;
    return a->file_size <= MEDIA_AUTO_SMALL_BYTES && b->file_size > MEDIA_AUTO_SMALL_BYTES;
}

/* Один поставщик блока может иметь несколько непересекающихся запросов.
 * Считаем активные UUID без отдельного счётчика, который пришлось бы менять
 * на каждом пути отмены. Кроме окон учитывается подключение через conn_mgr. */
static int md_supplier_windows(const struct media_download* dl, int bi, int h, int limit) {
    const struct md_pull* first = &dl->blocks[bi].primary;
    int count = first->started && first->holder == h;
    for (int i = 0; i < limit; i++) {
        const struct md_pull* w = dl->extra+i;
        if (w->started && w->block == bi && w->holder == h) count++;
    }
    return count;
}

static int md_supplier_count(const struct media_download* dl) {
    int count = dl->inflight;
    for (int i = 0; i < MD_MAX_PEERS; i++) {
        const struct md_pull* w = dl->extra+i;
        if (w->started && md_supplier_windows(dl,w->block,w->holder,i)) count--;
    }
    return count;
}

static int md_dl_has_room(const struct media_download* dl) {
    int limit = dl->peer_limit ? dl->peer_limit : MD_REGULAR_PEERS;
    return dl->inflight < limit || md_supplier_count(dl) < limit;
}

static int md_dl_author_online(const struct media_download* dl);
static void md_dl_release(struct media_download* dl);
/* Для маленького блока без второй части достаточно обычной линейной передачи. */
static int md_ranged(const struct media_download_block* b) {
    return b->cache_path[0] && b->expected_size > MEDIA_PIECE_BYTES;
}

// Одно право выбора поставщика на всю загрузку. В автономном режиме сессия
// остаётся для проверки связи, но не даёт разрешения применять старые советы.
static int md_managed(const struct media_download* dl) {
    return dl->plan_session && !dl->plan_local;
}

static uint32_t md_map_total(const struct md_piece_map* map) {
    uint32_t total = 0;
    for (unsigned i = 0; i < MEDIA_LANES; i++) total += map->bytes[i];
    return total;
}

/* Каждый бит имеет только одного владельца до CANCEL, DONE или отказа. */
static unsigned md_missing(const struct media_download_block* b) {
    unsigned mask = 0;
    for (unsigned i = 0; i < MEDIA_LANES; i++)
        if (b->received.bytes[i] < md_lane_size(b->expected_size, i)) mask |= 1u << i;
    return mask;
}

static unsigned md_free_lanes(const struct media_download* dl, int bi) {
    const struct media_download_block* b = dl->blocks+bi;
    unsigned mask = md_missing(b);
    if (b->source) mask &= ~b->source->suspended;
    if (b->primary.started) mask &= ~b->primary.lanes;
    for (int i = 0; i < MD_MAX_PEERS; i++)
        if (dl->extra[i].started && dl->extra[i].block == bi) mask &= ~dl->extra[i].lanes;
    return mask;
}

/* Сравниваем только известные маршруты. Прямой путь всегда предпочтительнее
 * транзита. Для равных путей избегаем общего первого промежуточного узла. */
static const uint8_t* md_transit_peer(struct TOPO_GROUP* g, const uint8_t peer[32]) {
    const struct TOPO_NODEPATH* path = g ? topo_node_pair_path(topo_node_find_by_ed(g,peer),g->instance->node_id) : NULL;
    return path && path->hop_count > 1 ? path->hops[path->hop_count-1].ed : NULL;
}

static int md_shared_path(const struct media_download* dl, int bi, int h) {
    const struct media_download_block* b = dl->blocks+bi;
    struct TOPO_GROUP* g = dl->inst->topo_groups ? topo_groups_find(dl->inst->topo_groups,dl->group_id) : NULL;
    const uint8_t* via = md_transit_peer(g,b->holders[h]);
    if (!via) return 0;
    for (int k = -1; k < MD_MAX_PEERS; k++) {
        const struct md_pull* w = k < 0 ? &b->primary : dl->extra+k;
        if (!w->started || w->block != bi || w->holder == h) continue;
        const uint8_t* other = md_transit_peer(g,b->holders[w->holder]);
        if (other && !memcmp(via,other,32)) return 1;
    }
    return 0;
}

static int md_mobile(const struct media_download* dl, const uint8_t peer[32], unsigned* rtt, unsigned* hops) {
    struct TOPO_GROUP* g = dl->inst->topo_groups ? topo_groups_find(dl->inst->topo_groups, dl->group_id) : NULL;
    struct TOPO_GROUP_NODE* node = g ? topo_node_find_by_ed(g, peer) : NULL;
    const struct TOPO_NODEPATH* path = topo_node_pair_path(node,dl->inst->node_id);
    *rtt = node ? topo_path_rtt(path) : 0;
    *hops = path ? path->hop_count : 0;
    return node && node->identity && node->identity->client_type == CLIENT_TYPE_MOBILE;
}

/* Разным получателям раньше достаются разные части. Подсказка ограничивает
 * запрос только если у поставщика есть нужные байты. */
static unsigned md_first_lane(const struct media_download* dl, int bi) {
    return (dl->inst->my_ed25519_pubkey[0] + bi) % MEDIA_LANES;
}

static unsigned md_ready_mask(struct media_download_block* b, int h) {
    unsigned mask = 0;
    for (unsigned i = 0; i < MEDIA_LANES; i++) {
        uint32_t size = md_lane_size(b->expected_size,i), pos = b->received.bytes[i];
        if (pos >= size) continue;
        uint32_t next = size-pos < MEDIA_PIECE_BYTES ? size : pos+MEDIA_PIECE_BYTES;
        if (b->candidates[h].ready[i] >= next) mask |= 1u<<i;
    }
    return mask;
}

/* Сначала сравниваем доступность работы, затем время доставки одной части.
 * Измерения без свежего прогресса не удерживают поставщика в приоритете. */
enum md_priority { MD_PROVEN_READY, MD_READY, MD_PROVEN, MD_UNKNOWN, MD_RETRY, MD_NO_PIECE };

static int md_recent(const struct md_candidate* c, uint64_t now) {
    return c->useful_tb && now < c->useful_tb + 100000; // 10 с
}

static enum md_priority md_priority_for(struct media_download_block* b, int h, unsigned need, uint64_t now) {
    const struct md_candidate* c = b->candidates+h;
    int recent = md_recent(c,now);
    if (c->until > now) {
        if (!(md_ready_mask(b,h) & need)) return MD_NO_PIECE;
        return recent ? MD_PROVEN_READY : MD_READY;
    }
    if (c->probe_retry > now || b->timeouts[h] || b->holder_busy[h]) return MD_RETRY;
    return recent ? MD_PROVEN : MD_UNKNOWN;
}

/* READY различает уже записанные части и соседние полосы того же активного входа.
 * Сопутствующие полосы можно брать только с нуля и только вместе с готовой частью. */
static unsigned md_bundle(const struct media_download_block* b, int h, unsigned free, unsigned ready) {
    unsigned lanes = free & ready;
    const struct md_candidate* c = b->candidates+h;
    if (!(lanes & c->offer)) return lanes;
    for (unsigned i = 0; i < MEDIA_LANES; i++)
        if (!b->received.bytes[i]) lanes |= c->offer & free & (1u<<i);
    return lanes;
}

static int md_window(struct media_download* dl, int bi, int h, struct md_pull* w) {
    struct media_download_block* b = dl->blocks+bi;
    unsigned mask = md_free_lanes(dl, bi);
    unsigned ready = b->candidates[h].until > get_time_tb() ? md_ready_mask(b,h) : 0;
    if (mask & ready) mask = md_bundle(b,h,mask,ready);
    if (!mask) return 0;
    *w = (struct md_pull){.block=bi, .holder=h, .lanes=mask, .started=get_time_tb()};
    return 1;
}

static void md_status(struct media_download* dl, int final) {
    uint64_t now = get_time_tb();
    if (!dl->network_start_tb || !dl->inst->md.initialized || dl->inst->destroying ||
        dl->num_blocks > 100 || (!final && now < dl->changed_at)) return;
    struct media_pkt_status s = {.subcmd=MEDIA_SUBCMD_STATUS, .blocks=(uint8_t)dl->num_blocks};
    memcpy(s.media_id, dl->media_id, 16);
    int useful = final;
    for (int i = 0; i < dl->num_blocks; i++) {
        const struct media_download_block* b = dl->blocks+i;
        unsigned bit = 1u << (i%8);
        if (b->bytes_received || b->state == MD_BLK_DONE) useful = 1;
        if (b->state == MD_BLK_DONE) s.ready[i/8] |= bit;
        else if (!final) {
            if (md_dl_block_inflight(b)) s.active[i/8] |= bit;
            if (b->bytes_received) s.partial[i/8] |= bit;
        }
    }
    // Каталог использует только partial/ready. До первой части сообщать нечего.
    if (!useful) return;
    if (!final && now < dl->status_at && !memcmp(&s, &dl->reported, sizeof(s))) return;
    dl->changed_at = now + 20000;
    dl->status_at = now + 270000 + (unsigned)rand()%60001;
    dl->reported = s;
    const uint8_t* dst = dl->super_count ? dl->announce_peer : dl->author_pubkey;
    if (!memcmp(dst,dl->inst->my_ed25519_pubkey,32) || !memcmp(dst,(uint8_t[32]){0},32) ||
        !topo_group_chat_key_allowed(dl->inst,dl->group_id,dst) ||
        (!memcmp(dst,dl->author_pubkey,32) && !md_dl_author_online(dl))) return;
    int rc = md_send_key(dl->inst,dl->group_id,dst,(const uint8_t*)&s,sizeof(s),0);
    MD_SEARCH(dl->media_id,-1,"status","peer=%s blocks=%u final=%d rc=%d",sc_public_key_hex(dst,(char[65]){0}),s.blocks,final,rc);
    if (rc) DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "swarm status deferred block_count=%d", dl->num_blocks);
}

/* Один ещё не отправленный BLOCK_REQ на поставщика и блок. Чужие пакеты в той же очереди
 * не блокируют запрос. После выхода запроса из очереди ждать транспортного подтверждения не нужно. */
static int md_request_pending(struct media_download* dl, struct media_download_block* b, int h) {
    struct md_candidate* c = b->candidates+h;
    if (!c->request_epoch) return 0;
    struct ETCP_ROUTER_CONN* r = etcp_router_conn_lookup(dl->inst,dl->group_id,b->holders[h],ETCP_RT_ID_MEDIA_DELIVERY);
    int waiting = r && r->reset_id == c->request_epoch && (int32_t)(c->request_end - r->tx_sent) > 0;
    if (waiting != c->deferred) {
        MD_SEARCH(dl->media_id,b-dl->blocks,"queue","peer=%s decision=%s request_end=%u sent=%u",
                  sc_public_key_hex(b->holders[h],(char[65]){0}),waiting ? "defer" : "resume",c->request_end,r ? r->tx_sent : 0);
        c->deferred = waiting;
    }
    if (!waiting) c->request_epoch = 0;
    return waiting;
}

static int md_peer_up(const struct media_download* dl, const uint8_t ed[32]) {
    for (int i = 0; i < dl->num_peers; i++) {
        const struct media_download_peer* p = dl->peers+i;
        if (!memcmp(p->ed,ed,32)) return p->cm_handle && p->connected;
    }
    return 0;
}

/* Подтверждение резерва и добавление полос требуют актуального UP. */
static int md_request_allowed(struct media_download* dl, const uint8_t ed[32], const uint8_t id[16]) {
    if (!md_peer_up(dl,ed)) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA,"%s: DATA request blocked without CM peer=%s",MDL_ID,sc_public_key_hex(ed,(char[65]){0}));
        return 0;
    }
    MD_EVENT(id,"rx_cm","rx_path=%s",md_cm_path(dl->inst,dl->group_id,ed));
    return 1;
}

static int md_pending(const struct md_pull* w) {
    return w->reserving || w->connecting;
}

/* Один слот на узел и блок. Вторая выдача открывается только на уже готовом канале. */
static int md_select_slot(struct media_download* dl, struct md_pull* w) {
    struct media_download_block* b = dl->blocks+w->block;
    for (int i = -1; i < MD_MAX_PEERS; i++) {
        struct md_pull* other = i < 0 ? &b->primary : dl->extra+i;
        if (other == w || !other->started || other->block != w->block || other->holder != w->holder) continue;
        // До первого DATA не доказано, что поставщик уже применил подтверждение и получил UP.
        if (!other->pos || md_pending(other) || !md_peer_up(dl,b->holders[w->holder])) return -1;
        struct ETCP_ROUTER_CONN* route = etcp_router_conn_lookup(dl->inst,dl->group_id,b->holders[w->holder],ETCP_RT_ID_MEDIA_DELIVERY);
        if (!route || route->closed) return -1;
        memcpy(w->slot,other->slot,16);
        return 0;
    }
    w->reserving = 1;
    return 0;
}

static int md_send_window(struct media_download* dl, struct md_pull* w) {
    struct media_download_block* b = dl->blocks + w->block;
    struct media_pkt_block_req req = {.subcmd=MEDIA_SUBCMD_BLOCK_REQ, .chunk=(uint32_t)w->block, .lanes=w->lanes};
    memcpy(req.media_id, dl->media_id, 16); memcpy(req.block_id, b->block_id, 16);
    memcpy(req.transfer_id, w->id, 16); memcpy(req.from, b->received.bytes, sizeof(req.from));
    req.first = md_first_lane(dl, w->block);
    req.seed_move = w->seed_move;
    int author = !memcmp(b->holders[w->holder],dl->author_pubkey,32);
    if (w->checking) req.check = author ? MEDIA_CHECK_AUTHOR : MEDIA_CHECK;
    // После безрезультатного обхода нужен выход и для последней копии префикса.
    uint64_t wait = b->bytes_received ? 40000 : 10000;
    if (author) wait = 120000;
    int repair = b->free_since && get_time_tb() >= b->free_since+wait && (w->lanes & b->unassigned);
    if (w->continuation || (b->guided && !memcmp(w->id,b->alert_id,16))) req.negotiate = MEDIA_GRANT_GUIDED;
    else if (!w->exact && dl->peer_limit != 1) req.negotiate = repair ? MEDIA_GRANT_REPAIR : MEDIA_GRANT_FREE;
    if (w->planned && w->reserving) req.negotiate = MEDIA_GRANT_PLAN;
    if (w->connecting) req.negotiate = w->reserve.negotiate;
    if (w->reserving) {
        req.subcmd = MEDIA_SUBCMD_RESERVE;
        w->reserve = req;
    } else if (!req.check) {
        if (!md_request_allowed(dl,b->holders[w->holder],w->id)) return -1;
        memcpy(req.slot,w->slot,16);
    }
    struct md_candidate* c = b->candidates+w->holder;
    w->progress = w->started = get_time_tb();
    int by_notice = !req.check && !c->slot_lanes && c->slot_until > w->started && c->until > w->started && (c->offer & w->lanes);
    c->slot_until = 0;
    for (unsigned i = 0; i < MEDIA_LANES; i++) w->last[i] = w->started;
    if (!dl->first_request_tb) dl->first_request_tb = w->started;
    if (w->reserve.subcmd && !w->reserving) {
        MD_EVENT(w->id,"confirm","file=%s peer=%s mask=%u",PROFILE_UUID(dl->media_id),
                 sc_public_key_hex(b->holders[w->holder],(char[65]){0}),w->lanes);
    } else if (debug_should_output(DEBUG_LEVEL_DEBUG, DEBUG_CATEGORY_MEDIA)) {
        unsigned rtt, hops;
        int mobile = md_mobile(dl, b->holders[w->holder], &rtt, &hops);
        if (!w->checking) {
            static const char* const labels[] = {"proven_ready","ready","proven","unknown","retry","no_piece"};
            enum md_priority priority = md_priority_for(b,w->holder,w->lanes,w->started);
            MD_SEARCH(dl->media_id,w->block,"choose","id=%s peer=%s decision=%s mask=%u rate=%u",
                      PROFILE_UUID(w->id),sc_public_key_hex(b->holders[w->holder],(char[65]){0}),labels[priority],w->lanes,b->rates[w->holder]);
        }
        struct ETCP_ROUTER_CONN* route = etcp_router_conn_lookup(dl->inst, dl->group_id, b->holders[w->holder], ETCP_RT_ID_MEDIA_DELIVERY);
        MD_EVENT(w->id, "request", "file=%s block=%d peer=%s start=0 end=%u kind=%s reserve=%d probes=%u rate=%u queued=%u "
                 "route_queue=%d route_pending=%d no_route=%d remote_busy=%d "
                 "rtt_tb=%u hops=%u mobile=%d timeouts=%u holders=%d mask=%u first_lane=%u cursors=%u,%u,%u,%u,%u,%u,%u,%u",
                 PROFILE_UUID(dl->media_id), w->block, sc_public_key_hex(b->holders[w->holder], (char[65]){0}), b->expected_size,
                 w->checking ? "check" : w == &b->primary ? "primary" : "extra", w->reserving, b->probes, b->rates[w->holder], dl->queued_bytes,
                 route && route->send_q ? queue_entry_count(route->send_q) : -1,
                 route && route->inflight_q ? queue_entry_count(route->inflight_q) : -1,
                 route ? (int)route->no_route : -1, route ? (int)route->peer_receive_blocked : -1,
                 rtt, hops, mobile, b->timeouts[w->holder], b->num_holders, w->lanes, req.first,
                 req.from[0],req.from[1],req.from[2],req.from[3],req.from[4],req.from[5],req.from[6],req.from[7]);
    }
    DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "%s: %s to %s blk=%d/%d lanes=%02x extra=%d check=%d", MDL_ID, w->reserving ? "RESERVE" : "BLOCK_REQ",
        sc_public_key_hex(b->holders[w->holder], (char[65]){0}), w->block, dl->num_blocks, w->lanes, w != &b->primary, w->checking);
    if (md_send_key(dl->inst, dl->group_id, b->holders[w->holder], (const uint8_t*)&req, sizeof(req), 1)) return -1;
    if (req.check || w->reserving) return 0;
    if (by_notice) MD_SEARCH(dl->media_id,w->block,"slot_use","id=%s previous_id=%s mask=%u",
                             PROFILE_UUID(w->id),PROFILE_UUID(c->slot_id),w->lanes);
    struct ETCP_ROUTER_CONN* r = etcp_router_conn_lookup(dl->inst,dl->group_id,b->holders[w->holder],ETCP_RT_ID_MEDIA_DELIVERY);
    if (r) {
        c->request_epoch = r->reset_id;
        c->request_end = r->tx_seq;
        c->deferred = 0;
    }
    return 0;
}

/* Повторная неудача того же узла не приближает паузу. После проигрыша
 * действующего поставщика серия его побед начинается заново. */
static void md_comparison_record(struct media_download* dl, int keep, uint64_t now) {
    struct md_comparison* r = &dl->comparison;
    int bi = r->current->block, h = r->current->holder;
    struct media_download_block* b = dl->blocks+bi;
    struct md_candidate* c = b->candidates+h;
    if (!keep) { c->rivals = 0; return; }
    c->rivals |= UINT64_C(1)<<r->trial->holder;
    unsigned count = 0;
    for (uint64_t bits = c->rivals; bits; bits &= bits-1) count++;
    MD_SEARCH(dl->media_id,bi,"comparison_wins","peer=%s count=%u",sc_public_key_hex(b->holders[h],(char[65]){0}),count);
    if (count < 3) return;
    c->rivals = 0;
    dl->stable_block = bi;
    dl->stable_holder = h;
    dl->stable_until = now+100000;
    MD_SEARCH(dl->media_id,bi,"comparison_pause","peer=%s count=%u retry_ms=10000",
              sc_public_key_hex(b->holders[h],(char[65]){0}),count);
}

static int md_comparison_paused(struct media_download* dl, uint64_t now) {
    if (!dl->stable_until) return 0;
    int bi = dl->stable_block, h = dl->stable_holder;
    struct media_download_block* b = dl->blocks+bi;
    int live = md_supplier_windows(dl,bi,h,MD_MAX_PEERS);
    int stalled = now >= b->candidates[h].useful_tb + md_dl_stall_tb(dl->inst);
    if (live && !stalled && now < dl->stable_until) return 1;
    MD_SEARCH(dl->media_id,bi,"comparison_resume","peer=%s reason=%s",sc_public_key_hex(b->holders[h],(char[65]){0}),
              !live ? "closed" : stalled ? "stall" : "expired");
    dl->stable_until = 0;
    dl->compare_at = now;
    return 0;
}

/* Окна переиспользуются. Сначала отвязываем пару, в том числе при отказе или разрыве. */
static void md_comparison_closed(struct media_download* dl, struct md_pull* w) {
    struct md_comparison* r = &dl->comparison;
    if (r->trial != w && r->current != w) return;
    MD_SEARCH(dl->media_id,w->block,"comparison_end","id=%s lane=%u reason=closed decision=%s",
              PROFILE_UUID(r->trial->id),r->lane,w == r->trial ? "current" : "trial");
    if (dl->active && !md_pending(r->trial)) md_comparison_record(dl,w == r->trial,get_time_tb());
    *r = (struct md_comparison){0};
}

/* Таймер простоя B может сработать раньше, чем готовый C пришлёт READY.
 * Не продлеваем выдачу или подключение. Запоминаем только последний UUID автора. */
static void md_seed_closed(struct media_download* dl, const struct md_pull* w) {
    if (!w->started || !w->lanes || !w->pos) return;
    struct media_download_block* b = dl->blocks+w->block;
    if (memcmp(b->holders[w->holder],dl->author_pubkey,32)) return;
    memcpy(b->closed_seed,w->id,16);
    b->closed_lanes = w->lanes & md_missing(b);
    b->closed_until = get_time_tb()+2*MEDIA_DL_STALL_TIMEOUT_TB;
    MD_EVENT(w->id,"seed_closed","mask=%u",b->closed_lanes);
}

static void md_drop_extra(struct media_download* dl, struct md_pull* w, int cancel) {
    if (!w->started) return;
    md_comparison_closed(dl,w);
    struct media_download_block* b = dl->blocks+w->block;
    md_seed_closed(dl,w);
    MD_EVENT(w->id, "drop", "cancel=%d pos=%u", cancel, w->pos);
    if (cancel) {
        struct media_pkt_cancel msg = {.subcmd=md_pending(w) ? MEDIA_SUBCMD_RELEASE : MEDIA_SUBCMD_CANCEL,.chunk=(uint32_t)w->block};
        memcpy(msg.media_id, dl->media_id, 16); memcpy(msg.block_id, b->block_id, 16); memcpy(msg.transfer_id, w->id, 16);
        if (md_send_key(dl->inst, dl->group_id, b->holders[w->holder], (const uint8_t*)&msg, sizeof(msg), 0))
            DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "swarm cancel unavailable block=%d", w->block);
    }
    dl->inflight--;
    w->started = 0;
    media_download_slot_ready(dl->inst, 0, b->holders[w->holder]);
}

static int md_extra_busy(const struct media_download* dl, const uint8_t peer[32]) {
    for (int i = 0; i < MD_MAX_PEERS; i++) {
        const struct md_pull* w = dl->extra+i;
        if (w->started && !memcmp(dl->blocks[w->block].holders[w->holder], peer, 32)) return 1;
    }
    return 0;
}

/* 0 — свободен, 1 — допустимо пересечение с фоном, 2 — ждём.
 * Проверяем очередь заново и при выдаче слота, и при отложенном запуске. */
static int md_dl_source_rank(struct media_download* dl, const uint8_t peer[32], uint64_t now) {
    struct ll_queue* q = dl->inst->md.downloads;
    int rank = 0, before = 1;
    for (struct ll_entry* e = q ? q->head : NULL; e; e = e->next) {
        struct media_download* other = (void*)e->data;
        if (!other->active || other->assembling || other->draining) continue;
        if (other == dl) before = 0;
        if (md_extra_busy(other, peer)) return 2;
        int ahead = other != dl && md_dl_has_room(other) &&
            (md_dl_precedes(other, dl) || (before && !md_dl_precedes(dl, other)));
        if (!other->inflight && !ahead && !other->backoff) continue;
        for (int i = 0; i < other->num_blocks; i++) {
            struct media_download_block* b = &other->blocks[i];
            if (md_dl_block_inflight(b)) {
                if (b->holder_idx < 0 || memcmp(b->holders[b->holder_idx], peer, 32)) continue;
                if (other == dl || !memcmp(other->media_id, dl->media_id, 16) ||
                    other->manual_order || !dl->manual_order || rank || b->probing) return 2;
                rank = 1;
            } else if (!b->waiting_until && (ahead || other->backoff) && (b->state == MD_BLK_WAIT || b->state == MD_BLK_IDLE)) {
                for (int h = 0; h < b->num_holders; h++)
                    if (!(b->failed_holders & (UINT64_C(1) << h)) && !memcmp(b->holders[h], peer, 32) &&
                        (ahead || b->holder_retry[h] > now)) return 2;
            }
        }
    }
    return rank;
}

static int md_store_holder(struct media_download_block* b, const uint8_t ed[32]) {
    if (b->num_holders == MD_MAX_HOLDERS_PER_BLOCK) {
        for (int h = 0; h < b->num_holders; h++) {
            if (!(b->failed_holders & (UINT64_C(1)<<h)) || h == b->holder_idx ||
                memcmp(b->contributors[h], (uint8_t[16]){0}, 16)) continue;
            memcpy(b->holders[h], ed, 32); b->failed_holders &= ~(UINT64_C(1)<<h);
            b->timeouts[h] = b->holder_busy[h] = 0; b->holder_retry[h] = b->rates[h] = 0;
            b->checked &= ~(UINT64_C(1)<<h);
            for (int i = 0; i < b->num_holders; i++) b->candidates[i].rivals &= ~(UINT64_C(1)<<h);
            b->candidates[h] = (struct md_candidate){0};
            b->search_at = b->search_step = 0;
            return h;
        }
        DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "swarm candidate cache full"); return -1;
    }
    b->search_at = b->search_step = 0;
    memcpy(b->holders[b->num_holders], ed, 32);
    return b->num_holders++;
}

/* Фиксируем каждое ребро поиска, включая повторные советы и сокращение пути. */
static int md_candidate_seen(struct media_download* dl, int bi, const uint8_t peer[32], const char* origin,
                              const uint8_t* via, const uint8_t* id, unsigned depth, unsigned hint) {
    struct media_download_block* b = dl->blocks+bi;
    int h = 0;
    const char* result;
    if (depth && !topo_group_chat_key_allowed(dl->inst,dl->group_id,peer)) {
        h = -1;
        result = "denied";
    } else {
        while (h < b->num_holders && memcmp(b->holders[h],peer,32)) h++;
        if (h == b->num_holders) {
            h = md_store_holder(b,peer);
            result = h < 0 ? "cache_full" : "added";
            if (h >= 0) b->candidates[h].depth = depth;
        } else if (depth && depth < b->candidates[h].depth) {
            b->candidates[h].depth = depth;
            result = "shorter_path";
        } else result = "known";
    }
    if (h >= 0 && hint) {
        struct md_candidate* c = b->candidates+h;
        uint64_t now = get_time_tb();
        if (c->hint_until <= now) {
            c->hinted = 0;
            memset(c->hint_parts,0,sizeof(c->hint_parts));
        }
        c->hinted |= hint;
        c->hint_until = now+20000;
    }
    MD_SEARCH(dl->media_id,bi,"candidate","origin=%s via=%s peer=%s id=%s decision=%s depth=%u holders=%d hint_mask=%u",
              origin,via ? sc_public_key_hex(via,(char[65]){0}) : "-",sc_public_key_hex(peer,(char[65]){0}),
              id ? PROFILE_UUID(id) : "-",result,h < 0 ? depth : b->candidates[h].depth,b->num_holders,hint);
    return h;
}

/* Проверяем весь список до изменения состояния. Маска описывает ветвь,
 * а не обещание передать очередную часть. Для DATA всё равно нужен READY. */
static int md_alternatives_valid(const struct media_download* dl, const struct media_download_block* b,
                                 const uint8_t peer[32], const struct media_alternative* nodes, unsigned count, unsigned allowed) {
    for (unsigned i = 0; i < count; i++) {
        const struct media_alternative* n = nodes+i;
        uint8_t x[32];
        if ((n->lanes & ~allowed) || !memcmp(n->peer,peer,32) || !memcmp(n->peer,dl->inst->my_ed25519_pubkey,32) ||
            sc_identity_public_x("media alternative",n->peer,x) != SC_OK) return 0;
        for (unsigned j = 0; j < i; j++) if (!memcmp(n->peer,nodes[j].peer,32)) return 0;
        for (unsigned l = 0; l < MEDIA_LANES; l++) {
            if (!n->parts[l]) continue;
            unsigned max = (md_lane_size(b->expected_size,l)+MEDIA_PIECE_BYTES-1)/MEDIA_PIECE_BYTES;
            if (!(n->lanes & (1u<<l)) || (n->parts[l] != UINT16_MAX && n->parts[l] > max)) return 0;
        }
    }
    return 1;
}

static void md_alternative_seen(struct media_download* dl, int bi, const struct media_alternative* n,
                                const char* origin, const uint8_t via[32], const uint8_t id[16], unsigned depth) {
    int h = md_candidate_seen(dl,bi,n->peer,origin,via,id,depth,n->lanes);
    if (h < 0 || !n->lanes) return;
    struct media_download_block* b = dl->blocks+bi;
    struct md_candidate* c = b->candidates+h;
    for (unsigned i = 0; i < MEDIA_LANES; i++) {
        unsigned parts = n->parts[i];
        if (parts == UINT16_MAX) parts = (md_lane_size(b->expected_size,i)+MEDIA_PIECE_BYTES-1)/MEDIA_PIECE_BYTES;
        if (parts > c->hint_parts[i]) c->hint_parts[i] = parts;
    }
}

/* Занятый источник остаётся кандидатом. При его отсутствии различаем поиск и отложенный повтор. */
static int md_dl_select_holder(struct media_download* dl, struct media_download_block* b, int start, uint64_t now) {
    b->retry_at_tb = 0;
    int best = -1, rank = 3;
    unsigned need = md_ranged(b) ? md_free_lanes(dl,(int)(b-dl->blocks)) : 0;
    enum md_priority priority = MD_NO_PIECE;
    uint64_t score = UINT64_MAX;
    for (int n = 0; n < b->num_holders; n++) {
        int i = (start + n) % b->num_holders;
        if (b->failed_holders & (UINT64_C(1) << i)) continue;
        // Единственное прямое назначение до плана — первая выдача самого
        // автора из READY. Остальные входы открывает только md_plan_take.
        if (md_managed(dl) && md_ranged(b) && (b->source || memcmp(b->holders[i],dl->author_pubkey,32) ||
            b->candidates[i].until <= now || !(need & md_ready_mask(b,i)))) continue;
        uint64_t retry = b->holder_retry[i];
        int reserve = need && b->author_after && !memcmp(b->holders[i],dl->author_pubkey,32);
        if (reserve && b->author_after > retry) retry = b->author_after;
        if (need && retry <= now && md_request_pending(dl,b,i)) retry = now+2500;
        if (need && !b->source && b->candidates[i].last_probe) {
            for (int k = 0; k < MD_SEARCH_MAX; k++) {
                const struct md_pull* w = dl->checks+k;
                if (w->started && w->block == b-dl->blocks && w->holder == i && w->progress > retry) retry = w->progress;
            }
        }
        // Если каталог запаздывает или знает только автора, выясняем его
        // свободные полосы через CHECK. После трёх пустых обходов остаётся прямой запрос.
        if (need && b->candidates[i].until <= now && retry <= now && b->search_step < 3 &&
            (b->candidates[i].depth || reserve || (b->num_holders > 1 && b->source && b->holder_busy[i])))
            retry = now+5000;
        if (need && b->candidates[i].until > now && !(need & md_ready_mask(b,i)) && retry < b->candidates[i].until)
            retry = b->candidates[i].until;
        if (retry > now) {
            if (!b->retry_at_tb || retry < b->retry_at_tb) b->retry_at_tb = retry;
            continue;
        }
        if (b->num_holders == 1 || !md_dl_has_room(dl)) { best = i; break; }
        int candidate = md_dl_source_rank(dl, b->holders[i], now);
        if (candidate > rank) continue;
        unsigned delay, hops;
        int mobile = md_mobile(dl, b->holders[i], &delay, &hops);
        enum md_priority choice = need ? md_priority_for(b,i,need,now) : MD_UNKNOWN;
        uint64_t cost = (delay ? delay : 10000) + 100ULL*hops;
        if (need && md_recent(b->candidates+i,now) && b->rates[i])
            cost += MEDIA_PIECE_BYTES * 10000ULL / b->rates[i];
        if (!hops && !delay && need) cost += 100000;
        if (need && hops > 1 && md_shared_path(dl,b-dl->blocks,i)) cost += delay;
        if (mobile) cost += 1000000000;
        DEBUG_TRACE(DEBUG_CATEGORY_MEDIA,"swarm rank file=%s block=%td peer=%s rank=%d priority=%d cost=%llu rtt_tb=%u hops=%u rate=%u",
                    PROFILE_UUID(dl->media_id),b-dl->blocks,sc_public_key_hex(b->holders[i],(char[65]){0}),
                    candidate,choice,(unsigned long long)cost,delay,hops,b->rates[i]);
        if (candidate == rank && (choice > priority || (choice == priority && cost >= score))) continue;
        best = i;
        rank = candidate;
        priority = choice;
        score = cost;
    }
    if (best >= 0) b->retry_at_tb = 0;
    return best;
}

/* За отказом может прийти одно свежее предложение тех же полос. Продолжаем
 * искать других поставщиков, прежний UUID не занимает место среди CHECK. */
static void md_remember_busy(struct md_candidate* c, const struct md_pull* w, uint64_t now) {
    if (!w->lanes || w->seed_move) return;
    memcpy(c->slot_id,w->id,16);
    c->slot_lanes = w->lanes;
    c->slot_until = now+MEDIA_SLOT_HINT_TB;
}

static void md_dl_backoff_holder(struct media_download* dl, struct media_download_block* b, const struct md_pull* w, uint64_t now, uint64_t delay) {
    int holder = w == &b->primary ? b->holder_idx : w->holder;
    md_remember_busy(b->candidates+holder,w,now);
    // Занятый держатель отвечает штатно. Не вычёркиваем его до реального отказа или потери связи.
    b->checked |= UINT64_C(1)<<holder;
    b->candidates[holder].until = 0;
    if (b->holder_busy[holder] < UINT8_MAX) b->holder_busy[holder]++;
    for (unsigned n = 1; n < b->holder_busy[holder] && delay < MEDIA_REPL_TIMEOUT_MAX_TB; n++) delay *= 2;
    if (delay > MEDIA_REPL_TIMEOUT_MAX_TB) delay = MEDIA_REPL_TIMEOUT_MAX_TB;
    dl->backoff = 1;
    b->holder_retry[holder] = now + delay;
    DL_PROFILE(dl, "busy", "b=%td retry_ms=%llu", b - dl->blocks, (unsigned long long)(delay / 10));
    DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "%s: waiting for holder slot media=%02x%02x block=%td holder=%s busy=%u retry_ms=%llu",
        MDL_ID, dl->media_id[0], dl->media_id[1], b - dl->blocks, sc_public_key_hex(b->holders[holder], (char[65]){0}),
        b->holder_busy[holder], (unsigned long long)(delay / 10));
}

static int md_dl_start_block_attempt(struct media_download* dl, int bi) {
    struct media_download_block* b = &dl->blocks[bi];
    if (RAND_bytes(b->transfer_id, sizeof(b->transfer_id)) != 1) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "%s: transfer UUID generation failed block=%d", MDL_ID, bi); return -1;
    }
    if (!b->source) {
        int persistent = b->cache_path[0] != 0;
        b->source = md_block_create(&dl->inst->md, dl->group_id, dl->media_id, b->block_id,
                                    (uint32_t)bi, b->expected_size, persistent ? b->cache_path : dl->dest_path, persistent);
        if (b->source && persistent) {
            b->source->map = b->received;
            md_block_publish(b->source, md_ranged(b) ? md_prefix(&b->received, b->expected_size) : b->bytes_received, 0);
        }
    }
#ifdef UTUN_CHAT_PROFILE
    b->received_us = b->sample_us = b->write_us = b->max_write_us = b->max_gap_us = b->chunk_count = b->write_count = 0;
#endif
    b->request_offset = b->bytes_received;
    b->primary = (struct md_pull){.block=bi,.holder=b->holder_idx};
    memcpy(b->primary.id,b->transfer_id,16);
    if (b->source && md_ranged(b)) {
        if (!md_window(dl, bi, b->holder_idx, &b->primary)) return 1;
        memcpy(b->primary.id, b->transfer_id, 16);
        b->request_offset = 0;
    }
    return b->source ? 0 : -1;
}

/* Уже готовый путь используем повторно, если раньше освободилась другая запись. */
static int md_peer_checking(const struct media_download* dl, const struct media_download_peer* p) {
    if (!p->connected) return 0;
    for (int i = 0; i < MD_SEARCH_MAX; i++) {
        const struct md_pull* w = dl->checks+i;
        if (w->started && !memcmp(dl->blocks[w->block].holders[w->holder],p->ed,32)) return 1;
    }
    return 0;
}

static struct media_download_peer* md_dl_get_peer(struct media_download* dl, const uint8_t ed[32], int priority) {
    for (int pi = 0; pi < dl->num_peers; pi++)
        if (!memcmp(dl->peers[pi].ed, ed, 32)) return &dl->peers[pi];
    struct media_download_peer *p = NULL, *pending = NULL;
    for (int pi = 0; pi < dl->num_peers; pi++) {
        struct media_download_peer* candidate = &dl->peers[pi];
        int used = candidate->pending_event || md_extra_busy(dl,candidate->ed);
        for (int bi = 0; bi < dl->num_blocks && !used; bi++) {
            struct media_download_block* b = &dl->blocks[bi];
            used = md_dl_block_inflight(b) && b->holder_idx >= 0 && b->holder_idx < b->num_holders
                && !memcmp(b->holders[b->holder_idx], candidate->ed, 32);
        }
        if (used) continue;
        if (md_peer_checking(dl,candidate)) {
            if (!pending) pending = candidate;
            continue;
        }
        p = candidate;
        break;
    }
    int max_peers = priority || !memcmp(ed,dl->author_pubkey,32) ? MD_MAX_PEERS : MD_REGULAR_PEERS;
    if (!p && dl->num_peers < max_peers) p = &dl->peers[dl->num_peers++];
    if (!p) p = pending;
    if (!p) return NULL; // Все слоты заняты: штатное ожидание без расходования попытки.
    DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "%s: peer slot old=%s new=%s handle=%p",
                MDL_ID, sc_public_key_hex(p->ed, (char[65]){0}), sc_public_key_hex(ed, (char[65]){0}), (void*)p->cm_handle);
    if (p->cm_handle) {
        MD_SEARCH(dl->media_id,-1,"cm_close","peer=%s reason=replaced connected=%u via=%s",sc_public_key_hex(p->ed,(char[65]){0}),
                  p->connected,sc_public_key_hex(ed,(char[65]){0}));
        conn_mgr_close(p->cm_handle);
    }
    memset(p, 0, sizeof(*p));
    memcpy(p->ed, ed, sizeof(p->ed));
    return p;
}

/* Один handle на поставщика для всех окон этой загрузки. CHECK сюда не попадает. */
static int md_connect(struct media_download* dl, struct media_download_peer* p, int bi) {
    if (p->cm_handle) return p->connected;
    if (p->pending_event) return 0;
    int rc = conn_mgr_open(dl->inst, dl->group_id, p->ed, md_dl_conn_cb, dl, &p->cm_handle);
    MD_SEARCH(dl->media_id,bi,"cm_open","peer=%s rc=%d",sc_public_key_hex(p->ed,(char[65]){0}),rc);
    if (!rc && p->cm_handle) return 0;
    DEBUG_WARN(DEBUG_CATEGORY_MEDIA,"%s: RX CM unavailable block=%d peer=%s",MDL_ID,bi,sc_public_key_hex(p->ed,(char[65]){0}));
    return -1;
}

/* ── send helpers ── */

static int md_dl_send_block_req(struct UTUN_INSTANCE* inst, const uint8_t dst[32], struct media_download* dl, int bi) {
    if (dl->blocks[bi].primary.started) return md_send_window(dl, &dl->blocks[bi].primary);
    struct md_pull* w = &dl->blocks[bi].primary;
    if (!w->reserving && !md_request_allowed(dl,dst,w->id)) return -1;
    struct media_pkt_block_req req;
    memset(&req, 0, sizeof(req));
    req.subcmd = w->reserving ? MEDIA_SUBCMD_RESERVE : MEDIA_SUBCMD_BLOCK_REQ;
    memcpy(req.slot,w->slot,16);
    memcpy(req.media_id, dl->media_id, 16);
    memcpy(req.block_id, dl->blocks[bi].block_id, 16);
    memcpy(req.transfer_id, dl->blocks[bi].transfer_id, 16);
    req.chunk = (uint32_t)bi;
    media_block_req_set_offset(&req, dl->blocks[bi].request_offset);

#ifdef UTUN_CHAT_PROFILE
    profile_route(dl, bi, dst, "request");
#endif
    DL_PROFILE(dl, "block", "b=%d peer=%.8s off=%u size=%u attempt=%d", bi, sc_public_key_hex(dst, (char[65]){0}),
        dl->blocks[bi].request_offset, dl->blocks[bi].expected_size, dl->blocks[bi].attempts);
    if (w->reserving) {
        w->reserve = req;
        w->progress = get_time_tb();
    } else MD_EVENT(w->id,"confirm","file=%s peer=%s mask=0",PROFILE_UUID(dl->media_id),sc_public_key_hex(dst,(char[65]){0}));
    if (w->reserving) MD_EVENT(req.transfer_id, "request", "file=%s block=%d peer=%s start=%u end=%u kind=prefix reserve=1",
             PROFILE_UUID(dl->media_id), bi, sc_public_key_hex(dst, (char[65]){0}), dl->blocks[bi].request_offset, dl->blocks[bi].expected_size);
    DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "%s: %s to %s blk=%d/%d block_id=%02x%02x%02x%02x... offset=%u",
               MDL_ID, w->reserving ? "RESERVE" : "BLOCK_REQ", sc_public_key_hex(dst, (char[65]){0}), bi, dl->num_blocks,
               dl->blocks[bi].block_id[0], dl->blocks[bi].block_id[1], dl->blocks[bi].block_id[2], dl->blocks[bi].block_id[3],
               dl->blocks[bi].request_offset);
    if (!dl->first_request_tb) dl->first_request_tb = get_time_tb();
    return md_send_key(inst, dl->group_id, dst, (const uint8_t*)&req, sizeof(req), 1);
}

/* Перечитать позиции в момент UP. Прежний поставщик мог продвинуться, пока поднимался путь. */
static int md_confirm_window(struct media_download* dl, struct md_pull* w) {
    struct media_download_block* b = dl->blocks+w->block;
    if (w->lanes) {
        w->lanes &= md_missing(b);
        if (!w->lanes) return -1;
    }
    if (!w->continuation && w->reserve.negotiate == MEDIA_GRANT_GUIDED) {
        for (unsigned i = 0; i < MEDIA_LANES; i++)
            if ((w->lanes & (1u<<i)) && b->received.bytes[i] != w->reserve.from[i]) return -1;
    }
    if (w == &b->primary) b->last_progress_tb = get_time_tb();
    int rc = w == &b->primary ? md_dl_send_block_req(dl->inst,b->holders[w->holder],dl,w->block) : md_send_window(dl,w);
    if (rc) {
        b->holder_retry[w->holder] = get_time_tb()+md_dl_stall_tb(dl->inst);
        return -1;
    }
    w->connecting = 0;
    if (w == &b->primary) b->state = MD_BLK_REQ;
    if (dl->comparison.trial == w) dl->comparison.deadline = get_time_tb()+10000;
    return 0;
}

/* ── forward decl ── */

static void md_dl_watchdog_cb(void* arg);
static int md_dl_query_pump(struct media_download* dl, uint64_t now_tb);
static int md_dl_discovery_pump(struct media_download* dl, uint64_t now);
static void md_dl_finish(struct media_download* dl, int err);
static int md_dl_arm_watchdog(struct media_download* dl);
static void md_dl_pump_cb(void* arg);
static void md_dl_verify(struct media_download* dl, int bi);
static int md_dl_file_current(struct media_download* dl);

static int md_dl_schedule_pump(struct media_download* dl) {
    if (!dl->pump_timer) dl->pump_timer = uasync_call_soon(dl->inst->ua, dl, md_dl_pump_cb);
    if (dl->pump_timer) return 0;
    DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "%s: cannot schedule download pump", MDL_ID); return -1;
}

/* Отправитель мог получить другие полосы. Его позиция даёт повод проверить
 * соседа, но не подтверждает наличие данных или свободного слота. */
void media_download_observe_request(struct UTUN_INSTANCE* inst, uint64_t group, const uint8_t peer[32],
                                    const struct media_pkt_block_req* req) {
    struct media_download* dl = md_dl_find(inst,group,req->media_id);
    if (!dl || !dl->active || dl->draining || dl->preparing || dl->assembling || req->chunk >= (unsigned)dl->num_blocks) return;
    struct media_download_block* b = dl->blocks+req->chunk;
    if (!md_ranged(b) || b->state >= MD_BLK_VERIFY || memcmp(b->block_id,req->block_id,16)) return;
    if (!memcmp(peer,inst->my_ed25519_pubkey,32)) return;
    unsigned ahead = 0;
    for (unsigned i = 0; i < MEDIA_LANES; i++) {
        uint32_t size = md_lane_size(b->expected_size,i), pos = b->received.bytes[i];
        if (req->from[i] > size) {
            DEBUG_WARN(DEBUG_CATEGORY_MEDIA,"swarm invalid request hint block=%u lane=%u pos=%u size=%u",req->chunk,i,req->from[i],size);
            return;
        }
        if (pos < size && req->from[i] >= (size-pos < MEDIA_PIECE_BYTES ? size : pos+MEDIA_PIECE_BYTES)) ahead |= 1u<<i;
    }
    if (!ahead) return;
    int h = 0;
    while (h < b->num_holders && memcmp(b->holders[h],peer,32)) h++;
    if (h < b->num_holders) {
        // Одинаковый встречный CHECK не должен порождать бесконечную цепочку.
        struct md_candidate* c = b->candidates+h;
        uint64_t now = get_time_tb();
        unsigned fresh = ahead & ~(c->hint_until > now ? c->hinted : 0);
        if (!fresh) return;
        if ((fresh & md_free_lanes(dl,req->chunk)) && c->until <= now && c->probe_retry <= now && b->holder_retry[h] <= now) {
            b->checked &= ~(UINT64_C(1)<<h);
            b->search_at = b->search_step = 0;
        }
    }
    md_candidate_seen(dl,req->chunk,peer,"request",NULL,req->transfer_id,1,ahead);
    if (h >= b->num_holders) return;
    MD_SEARCH(dl->media_id,req->chunk,"inbound","id=%s peer=%s ahead=%u check=%u",
              PROFILE_UUID(req->transfer_id),sc_public_key_hex(peer,(char[65]){0}),ahead,req->check);
    // Появился новый кандидат. Таймеры отдельных поставщиков сохраняются.
    if (b->waiting_until) b->waiting_until = b->retry_at_tb = 0;
    if (md_dl_schedule_pump(dl)) dl->err = -1;
}

void media_download_slot_ready(struct UTUN_INSTANCE* inst, uint64_t group, const uint8_t peer[32]) {
    if (!inst->md.initialized || (group && !topo_group_chat_key_allowed(inst, group, peer))) return;
    struct media_download* best = NULL;
    struct media_download_block* block = NULL;
    int holder = -1, busy = 0;
    uint64_t now = get_time_tb();
    for (struct ll_entry* e = inst->md.downloads ? inst->md.downloads->head : NULL; e; e = e->next) {
        struct media_download* dl = (void*)e->data;
        if (!dl->active || dl->draining || dl->preparing || dl->assembling || (group && dl->group_id != group)) continue;
        for (int bi = 0; bi < dl->num_blocks; bi++) {
            struct media_download_block* b = &dl->blocks[bi];
            if (b->state != MD_BLK_WAIT) continue;
            for (int h = 0; h < b->num_holders; h++) {
                if ((b->failed_holders & (UINT64_C(1) << h)) || memcmp(b->holders[h], peer, 32)) continue;
                /* SLOT_READY относится к узлу. Снять только OVERLOADED, сохранив сетевые задержки.
                 * Один отложенный pump получит приоритет даже при нескольких ожидающих файлах. */
                if (group && b->holder_busy[h] && b->holder_retry[h]) {
                    b->holder_retry[h] = b->retry_at_tb = 0;
                    busy = 1;
                }
                if (b->holder_retry[h] > now || !md_dl_has_room(dl) || !md_dl_precedes(dl, best)) continue;
                best = dl; block = b; holder = h;
            }
        }
    }
    if (!best || (group && !busy) || md_dl_schedule_pump(best)) return;
    block->holder_idx = holder; block->wake_pending = 1;
    DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "%s: wake=%s block=%td order=%llu", MDL_ID,
        group ? "SLOT_READY" : "local slot", block - best->blocks, (unsigned long long)best->manual_order);
}

static int md_dl_author_online(const struct media_download* dl) {
    struct TOPO_GROUP* group = topo_groups_find(dl->inst->topo_groups, dl->group_id);
    const struct TOPO_NODEPATH* path = topo_node_best_path(topo_node_find_by_ed(group, dl->author_pubkey));
    return path && topo_group_chat_key_allowed(dl->inst, dl->group_id, dl->author_pubkey);
}

/* Два фоновых окна на группу. После первого предложения по каждому файлу
 * окно больше не занимает лимит, но до дедлайна принимает других держателей.
 * Очередь и владение отложенным pump остаются у самих загрузок. */
static struct media_download* md_discovery_next(struct UTUN_INSTANCE* inst, uint64_t group) {
    struct media_download* next = NULL;
    const uint8_t* first = NULL;
    int full = 0;
    for (struct ll_entry* e = inst->md.downloads->head; e; e = e->next) {
        struct media_download* dl = (void*)e->data;
        if (dl->group_id != group || dl->draining || dl->assembling || dl->assembled) continue;
        if (dl->discovery == MD_DISCOVERY_QUEUED && md_dl_precedes(dl, next)) next = dl;
        if (dl->discovery != MD_DISCOVERY_WAIT || dl->manual_order || dl->discovery_count) continue;
        if (!first) first = dl->query_id;
        else if (memcmp(first, dl->query_id, 16)) full = 1;
    }
    return next && (next->manual_order || !full) ? next : NULL;
}

static void md_discovery_wake(struct UTUN_INSTANCE* inst, uint64_t group) {
    if (!inst->md.initialized || !inst->md.downloads || inst->destroying) return;
    struct media_download* next = md_discovery_next(inst, group);
    if (next && md_dl_schedule_pump(next)) next->err = -1;
}

static void md_dl_start_discovery(struct media_download* dl, const char* reason) {
    if (dl->discovery != MD_DISCOVERY_AUTHOR) return;
    MD_SEARCH(dl->media_id,-1,"discovery","reason=%s",reason);
    dl->discovery = MD_DISCOVERY_QUEUED;
    DL_PROFILE(dl, "discovery_queued", "reason=%s", reason);
    DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "%s: queued discovery media=%02x%02x reason=%s", MDL_ID, dl->media_id[0], dl->media_id[1], reason);
    md_discovery_wake(dl->inst, dl->group_id);
}

/* В одном проходе uasync собираем готовые заявки одной группы. Синхронный
 * broadcast не вызывает локальных подписчиков. После него указатели не храним. */
static void md_discovery_flush(struct media_download* leader) {
    struct UTUN_INSTANCE* inst = leader->inst;
    uint64_t group_id = leader->group_id;
    struct media_download* next = md_discovery_next(inst, group_id);
    if (next != leader) {
        if (next && md_dl_schedule_pump(next)) next->err = -1;
        return;
    }
    struct media_download* batch[MEDIA_DISCOVERY_MAX_FILES];
    struct media_discovery_item items[MEDIA_DISCOVERY_MAX_FILES];
    batch[0] = leader;
    unsigned count = 1;
    for (struct ll_entry* e = inst->md.downloads->head; e && count < MEDIA_DISCOVERY_MAX_FILES; e = e->next) {
        struct media_download* dl = (void*)e->data;
        if (dl->group_id != group_id || dl->discovery != MD_DISCOVERY_QUEUED || dl->draining || dl->assembling || dl->assembled) continue;
        if (dl == leader || !!dl->manual_order != !!leader->manual_order) continue;
        if (dl->group_epoch != leader->group_epoch || dl->db_generation != leader->db_generation) continue;
        batch[count++] = dl;
    }
    for (unsigned i = 0; i < count; i++) {
        memcpy(items[i].media_id, batch[i]->media_id, 16);
        memcpy(items[i].content_hash, batch[i]->content_hash, 32);
    }
    struct TOPO_GROUP* group = topo_groups_find(inst->topo_groups, group_id);
    uint8_t id[16];
    int failed = !md_dl_file_current(leader) || media_index_generate_uuid(id) || media_delivery_discover(group, id, items, count);
    uint64_t deadline = get_time_tb() + MEDIA_DISCOVERY_TIMEOUT_TB;
    if (failed) DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "%s: discovery broadcast failed group=%llx files=%u", MDL_ID, (unsigned long long)group_id, count);
    else DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "%s: discovery sent group=%llx request=%02x%02x files=%u manual=%d",
        MDL_ID, (unsigned long long)group_id, id[0], id[1], count, !!leader->manual_order);
    for (unsigned i = 0; i < count; i++) {
        struct media_download* dl = batch[i];
        if (failed) {
            dl->discovery = MD_DISCOVERY_CLOSED;
            if (dl != leader && md_dl_schedule_pump(dl)) dl->err = -1;
            continue;
        }
        dl->discovery = MD_DISCOVERY_WAIT;
        dl->discovery_index = (uint8_t)i;
        dl->discovery_files = (uint8_t)count;
        memcpy(dl->query_id, id, 16);
        dl->query_deadline_tb = deadline;
        DL_PROFILE(dl, "discovery", "batch=%02x%02x index=%u files=%u", id[0], id[1], i, count);
        /* У остальных уже стоит watchdog. При обычном интервале он сработает
         * до дедлайна пачки и сам уточнит время следующего пробуждения. */
        if (dl != leader && md_dl_stall_tb(inst) > MEDIA_DISCOVERY_TIMEOUT_TB && md_dl_schedule_pump(dl)) dl->err = -1;
    }
    md_discovery_wake(inst, group_id);
}

static int md_dl_block_from_author(const struct media_download* dl, const struct media_download_block* b) {
    return b->holder_idx >= 0 && b->holder_idx < b->num_holders && !memcmp(b->holders[b->holder_idx], dl->author_pubkey, 32);
}

static void md_dl_send_have_block(struct UTUN_INSTANCE* inst, struct media_download* dl, int bi) {
    if (dl->discovery != MD_DISCOVERY_DISABLED) return;
    const uint8_t* super = dl->announce_peer;
    if (!memcmp(super, (const uint8_t[32]){0}, 32)) { DEBUG_WARN(DEBUG_CATEGORY_GENERAL, "%s: HAVE_BLOCK but no supernode available", MDL_ID); return; }

    DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "%s: HAVE_BLOCK to super %s block=%d",
               MDL_ID, sc_public_key_hex(super, (char[65]){0}), bi);
    media_delivery_send_have_block(inst, dl->group_id, super, dl->media_id,
                                   dl->blocks[bi].block_id, (uint32_t)bi);
}

/* Файл с дырками имеет два места для снимка карты за последним байтом блока.
 * Запись идёт по одному worker на файл. Проверка подписи целого блока обязательна и после восстановления. */
struct md_checkpoint {
    uint32_t magic, size, sequence;
    struct md_piece_map map;
    uint8_t hash[32];
};

static int md_checkpoint_valid(const struct md_checkpoint* cp, uint32_t size) {
    uint8_t hash[32];
    if (cp->magic != 0x33444d55 || cp->size != size || !SHA256((const uint8_t*)cp, offsetof(struct md_checkpoint, hash), hash)
        || memcmp(hash, cp->hash, 32)) return 0;
    for (unsigned i = 0; i < MEDIA_LANES; i++) {
        unsigned n = cp->map.bytes[i];
        if (n > md_lane_size(size, i)) return 0;
    }
    return 1;
}

static int md_checkpoint_read(const char* path, uint32_t size, struct md_checkpoint* result) {
    FILE* f = file_io_open_read(path);
    if (!f) { DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "swarm open checkpoint failed path=%s", path); return -1; }
    struct md_checkpoint cp;
    int found = 0;
    for (unsigned i = 0; i < 2; i++) {
        if (fseeko(f, (off_t)(size+i*sizeof(cp)), SEEK_SET) || fread(&cp, sizeof(cp), 1, f)!=1 || !md_checkpoint_valid(&cp, size)) continue;
        if (!found || cp.sequence > result->sequence) { *result = cp; found = 1; }
    }
    if (fclose(f) || !found) { DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "swarm invalid checkpoint path=%s", path); return -1; }
    return 0;
}

int64_t media_download_cached_bytes(const char* path, int64_t size) {
    if (size <= MEDIA_PIECE_BYTES) return size;
    FILE* file = file_io_open_read(path);
    if (!file) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "cache accounting open failed path=%s", path);
        return size;
    }
    struct md_checkpoint cp;
    uint32_t sequence = 0;
    int64_t bytes = size;
    for (unsigned i = 1; i <= 2; i++) {
        int64_t offset = size - (int64_t)(i*sizeof(cp));
        if (fseeko(file, offset, SEEK_SET) || fread(&cp, sizeof(cp), 1, file) != 1) break;
        if (cp.size > MEDIA_BLOCK_SIZE_MAX || cp.sequence <= sequence ||
            (offset != cp.size && offset != cp.size+(int64_t)sizeof(cp)) || !md_checkpoint_valid(&cp, cp.size)) continue;
        sequence = cp.sequence;
        bytes = md_map_total(&cp.map);
    }
    if (fclose(file)) DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "cache accounting close failed path=%s", path);
    return bytes;
}

// Подтверждаем только автору и только после записи последней части полосы.
static void md_stored(struct media_download* dl, int bi, const uint8_t id[16], unsigned lanes) {
    struct media_pkt_cancel ack = {.subcmd=MEDIA_SUBCMD_LANE_STORED,.chunk=bi,.lanes=lanes};
    memcpy(ack.media_id,dl->media_id,16);
    memcpy(ack.block_id,dl->blocks[bi].block_id,16);
    memcpy(ack.transfer_id,id,16);
    if (md_send_key(dl->inst,dl->group_id,dl->author_pubkey,(const uint8_t*)&ack,sizeof(ack),1))
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA,"swarm LANE_STORED failed block=%d mask=%u",bi,lanes);
    else MD_SEARCH(dl->media_id,bi,"receipt","id=%s mask=%u",PROFILE_UUID(id),lanes);
}

struct md_write {
    struct md_write* next;
    struct media_download* dl;
    int bi, failed;
    uint32_t pos, bytes;
    uint8_t receipt[16], finished;
    uint8_t incoming[16]; // Окно автора, впервые прошедшее границу переноса в этой записи.
    uint8_t seed;
    uint64_t queued_us, start_us, done_us; /* Начало очереди, работы и возврата в uasync при media=debug. */
    struct md_checkpoint checkpoint;
    uint8_t data[MEDIA_IO_BATCH_BYTES];
};

static void md_write_work(void* arg) {
    struct md_write* j = arg;
    if (j->queued_us) j->start_us = get_time_us();
    struct md_checkpoint* cp = &j->checkpoint;
    const char* path = j->dl->blocks[j->bi].cache_path;
    FILE* f = file_io_open_update(path);
    int bad = !f;
    uint32_t total = md_map_total(&cp->map);
    if (f) {
        bad = fseeko(f, (off_t)j->pos, SEEK_SET) || fwrite(j->data, 1, j->bytes, f) != j->bytes;
        if (!bad && total < cp->size && cp->sequence) {
            bad = !SHA256((const uint8_t*)cp, offsetof(struct md_checkpoint, hash), cp->hash) || fflush(f) ||
                fseeko(f, (off_t)(cp->size + ((cp->sequence-1)%2)*sizeof(*cp)), SEEK_SET) || fwrite(cp, sizeof(*cp), 1, f) != 1;
        }
        if (fclose(f)) bad = 1;
    }
    if (!bad && total == cp->size && cp->sequence) bad = file_io_resize(path, cp->size);
    if (bad) DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "swarm write failed block=%d offset=%u size=%u errno=%d", j->bi, j->pos, j->bytes, errno);
    j->failed = bad;
    if (j->queued_us) j->done_us = get_time_us();
}

/* Только запись следующей части делает обратную выдачу полезной. Слот до RESERVE не занимаем. */
static void md_seed_written(struct media_download* dl, int bi, const uint8_t incoming[16]) {
    struct media_download_block* b = dl->blocks+bi;
    for (int k = 0; k < MD_MAX_PEERS; k++) {
        struct md_pull* w = dl->extra+k;
        if (!w->started || w->block != bi || !w->seed_move || memcmp(w->id,incoming,16) ||
            w->link.request.subcmd != MEDIA_SUBCMD_SEED_PREPARE) continue;
        struct media_pkt_seed_link* link = &w->link;
        unsigned lane = 0;
        while (lane < MEDIA_LANES && link->request.lanes != (1u<<lane)) lane++;
        if (lane == MEDIA_LANES || w->lanes != link->request.lanes || b->source->map.bytes[lane] <= link->frontier) continue;
        link->request.subcmd = MEDIA_SUBCMD_SEED_READY;
        w->link_until = get_time_tb()+2*MEDIA_DL_STALL_TIMEOUT_TB;
        struct media_pkt_seed_link ready = *link;
        memcpy(ready.peer,dl->inst->my_ed25519_pubkey,32);
        MD_EVENT(ready.request.transfer_id,"seed_ready","previous_id=%s mask=%u written=%u frontier=%u",
                 PROFILE_UUID(ready.previous),w->lanes,b->source->map.bytes[lane],link->frontier);
        if (md_send_key(dl->inst,dl->group_id,link->peer,(const uint8_t*)&ready,sizeof(ready),0))
            DEBUG_WARN(DEBUG_CATEGORY_MEDIA,"swarm seed ready unavailable block=%d mask=%u",bi,w->lanes);
    }
}

static void md_write_dispatch(struct md_write* j);
static void md_write_done(void* arg, int error) {
    struct md_write* j = arg;
    struct media_download* dl = j->dl;
    struct media_download_block* b = dl->blocks+j->bi;
    if (j->done_us) {
        uint64_t now = get_time_us();
        if (now - j->queued_us >= 50000)
            DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "MD_WRITE t=%llu file=%s block=%d pos=%u bytes=%u queued=%u wait_us=%llu io_us=%llu post_us=%llu",
                        (unsigned long long)now, PROFILE_UUID(dl->media_id), j->bi, j->pos, j->bytes, dl->queued_bytes,
                        (unsigned long long)(j->start_us-j->queued_us), (unsigned long long)(j->done_us-j->start_us),
                        (unsigned long long)(now-j->done_us));
    }
    dl->io_jobs--; b->writes--; dl->queued_bytes -= j->bytes;
    dl->write_head = j->next;
    if (!dl->write_head) dl->write_tail = NULL;
    if (dl->active && (error || j->failed || !md_dl_file_current(dl))) md_dl_finish(dl, -1);
    if (dl->active) {
        b->source->map = j->checkpoint.map;
        if (j->seed) md_seed_written(dl,j->bi,j->incoming);
        if (j->finished) md_stored(dl,j->bi,j->receipt,j->finished);
        b->bytes_received = md_map_total(&b->source->map);
        md_block_publish(b->source, md_prefix(&b->source->map, b->expected_size), 0);
        if (!b->writes && md_dl_schedule_pump(dl)) md_dl_finish(dl, -1);
    }
    u_free(j);
    if (!dl->active) {
        while (dl->write_head) {
            struct md_write* next = dl->write_head->next;
            u_free(dl->write_head); dl->write_head = next;
        }
    } else if (dl->write_head) md_write_dispatch(dl->write_head);
    md_dl_release(dl);
}

static void md_write_dispatch(struct md_write* j) {
    struct media_download* dl = j->dl;
    dl->refs++; dl->io_jobs++;
    struct media_async* workers = attachment_service_workers(dl->inst);
    if (workers) media_async_submit(workers, dl->inst->ua, md_write_work, j, md_write_done, j);
    else { md_write_work(j); md_write_done(j, 0); }
}

static int md_stage(struct media_download* dl, const struct md_pull* w, uint32_t pos, const uint8_t* data, uint32_t bytes) {
    int bi = w->block;
    struct media_download_block* b = dl->blocks+bi;
    unsigned lane = pos / MEDIA_PIECE_BYTES % MEDIA_LANES;
    int author = !memcmp(b->holders[w->holder],dl->author_pubkey,32);
    int last = author && b->received.bytes[lane]+bytes == md_lane_size(b->expected_size,lane);
    struct md_write* j = dl->write_tail;
    int fresh = !j || j == dl->write_head || j->bi != bi || j->pos+j->bytes != pos || j->bytes+bytes > MEDIA_IO_BATCH_BYTES;
    int seed = w->seed_move && w->link.request.subcmd == MEDIA_SUBCMD_SEED_PREPARE && b->received.bytes[lane] == w->link.frontier;
    if (!fresh && seed && j->seed) fresh = 1;
    if (!fresh && last && j->finished && memcmp(j->receipt,w->id,16)) fresh = 1;
    if (fresh) {
        j = u_calloc(1, sizeof(*j));
        if (!j) { DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "swarm disk queue allocation failed"); return -1; }
        j->bi = bi; j->dl = dl; j->pos = pos;
        if (debug_should_output(DEBUG_LEVEL_DEBUG, DEBUG_CATEGORY_MEDIA)) j->queued_us = get_time_us();
        if (!dl->write_head) dl->write_head = j;
        else dl->write_tail->next = j;
        dl->write_tail = j; b->writes++;
    }
    if (seed) {
        memcpy(j->incoming,w->id,16);
        j->seed = 1;
    }
    if (last) {
        memcpy(j->receipt,w->id,16);
        j->finished |= 1u<<lane;
    }
    memcpy(j->data+j->bytes,data,bytes);
    j->bytes += bytes;
    dl->queued_bytes += bytes;
    b->received.bytes[lane] += bytes;
    if ((b->sequence && fresh) || (!b->sequence && md_prefix(&b->received, b->expected_size) != md_map_total(&b->received)))
        b->sequence++;
    j->checkpoint = (struct md_checkpoint){.magic=0x33444d55, .sequence=b->sequence, .map=b->received, .size=b->expected_size};
    if (fresh && j == dl->write_head) md_write_dispatch(j);
    return 0;
}

/* ── запрос блока у текущего держателя ── */

/* Линейный приём. Сразу записываем CHUNK и открываем его для выдачи только после успешного fclose. */
static int md_write_prefix(struct media_download* dl, int bi, const uint8_t* data, uint32_t count) {
    struct media_download_block* b = &dl->blocks[bi];
#ifdef UTUN_CHAT_PROFILE
    uint64_t start = get_time_us();
#endif
    FILE* file = b->source && !b->source->failed ? file_io_open_update(b->source->storage.temporary) : NULL;
    int failed = !file;
    if (file) {
        if (fseeko(file, (off_t)b->bytes_received, SEEK_SET) || fwrite(data, 1, count, file) != count) failed = 1;
        if (fclose(file)) failed = 1;
    }
    if (failed) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "%s: RX write failed block=%d offset=%u length=%u errno=%d",
                    MDL_ID, bi, b->bytes_received, count, errno);
        if (b->cache_path[0] && file_io_resize(b->cache_path, b->bytes_received)) file_io_remove_orphan(b->cache_path);
        return -1;
    }
#ifdef UTUN_CHAT_PROFILE
    uint64_t elapsed = get_time_us() - start;
    b->write_count++; b->write_us += elapsed;
    if (elapsed > b->max_write_us) b->max_write_us = elapsed;
#endif
    b->bytes_received += count;
    md_block_publish(b->source, b->bytes_received, 0);
    DEBUG_TRACE(DEBUG_CATEGORY_MEDIA, "%s: RX committed block=%d length=%u prefix=%u/%u", MDL_ID, bi, count, b->bytes_received, b->expected_size);
    return 0;
}

static void md_dl_end_attempt(struct media_download* dl, int bi, int terminal) {
    struct media_download_block* b = &dl->blocks[bi];
    md_comparison_closed(dl,&b->primary);
    if (!terminal) md_seed_closed(dl,&b->primary);
    if (b->primary.started) MD_EVENT(b->primary.id, "drop", "terminal=%d pos=%u", terminal, b->primary.pos);
    b->primary.started = 0;
    if (md_dl_block_inflight(b) && b->holder_idx >= 0 && b->holder_idx < b->num_holders) {
        struct media_pkt_cancel can = {.subcmd = md_pending(&b->primary) ? MEDIA_SUBCMD_RELEASE : MEDIA_SUBCMD_CANCEL, .chunk = (uint32_t)bi};
        memcpy(can.media_id, dl->media_id, 16); memcpy(can.block_id, b->block_id, 16);
        memcpy(can.transfer_id, b->transfer_id, 16);
        md_send_key(dl->inst, dl->group_id, b->holders[b->holder_idx], (const uint8_t*)&can, sizeof(can), 1);
    }
    b->probing = 0;
    if (b->source && (terminal || !b->source->persistent)) {
        if (!b->source->verified) md_block_abort(b->source);
        md_block_release(b->source); b->source = NULL;
        if (!b->cache_path[0]) b->bytes_received = 0;
    }
}

static void md_pause(struct media_download* dl, struct media_download_block* b, uint64_t now) {
    static const unsigned seconds[] = {5,15,30,60,120,240,300};
    if (!b->waiting_until) {
        unsigned wait = seconds[b->wait_step];
        if (b->wait_step < 6) b->wait_step++;
        b->waiting_until = now + wait*9000 + (unsigned)rand()%(wait*1000);
        DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "swarm WAITING_SOURCE block=%td saved=%u retry=%us now_tb=%llu due_tb=%llu",
                   b-dl->blocks, b->bytes_received, wait, (unsigned long long)now, (unsigned long long)b->waiting_until);
    }
    b->state = MD_BLK_WAIT; b->holder_idx = -1;
    b->retry_at_tb = b->waiting_until; b->wait_reason = MD_WAIT_RETRY;
}

static void md_resume(struct media_download* dl, struct media_download_block* b) {
    b->waiting_until = b->retry_at_tb = b->failed_holders = b->network_wait_tb = 0;
    b->attempts = b->author_tried = b->query_next = b->probes = 0;
    memset(b->timeouts, 0, sizeof(b->timeouts));
    memset(b->holder_retry, 0, sizeof(b->holder_retry));
    if (dl->discovery == MD_DISCOVERY_CLOSED) {
        dl->discovery = MD_DISCOVERY_AUTHOR; dl->discovery_count = 0;
        if (md_dl_author_online(dl)) {
            for (int i = 0; i < dl->num_blocks; i++)
                if (dl->blocks[i].state != MD_BLK_DONE) md_candidate_seen(dl,i,dl->author_pubkey,"author",NULL,NULL,0,0);
        } else md_dl_start_discovery(dl, "resume");
    }
    DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "swarm resume block=%td saved=%u", b-dl->blocks, b->bytes_received);
}

/* Освобождаем полосу локально сразу. DATA в пути фильтруются по маске и UUID. */
static void md_trim(struct media_download* dl, struct md_pull* w, unsigned lanes) {
    struct media_download_block* b = dl->blocks+w->block;
    struct media_pkt_cancel msg = {.subcmd=MEDIA_SUBCMD_CANCEL,.chunk=(uint32_t)w->block,.lanes=lanes};
    memcpy(msg.media_id, dl->media_id, 16); memcpy(msg.block_id, b->block_id, 16); memcpy(msg.transfer_id, w->id, 16);
    unsigned remaining = w->lanes & md_missing(b) & ~lanes;
    MD_EVENT(w->id, "move", "removed=%u remaining=%u", lanes, remaining);
    if (!remaining) {
        if (w == &b->primary) {
            md_dl_end_attempt(dl,w->block,0);
            b->state = MD_BLK_IDLE;
            dl->inflight--;
            media_download_slot_ready(dl->inst, 0, b->holders[w->holder]);
        } else md_drop_extra(dl,w,1);
        return;
    }
    w->lanes = remaining;
    if (md_pending(w)) return;
    if (md_send_key(dl->inst, dl->group_id, b->holders[w->holder], (const uint8_t*)&msg, sizeof(msg), 0))
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "swarm stripe cancel unavailable block=%d mask=%02x", w->block, lanes);
}

static struct media_download* md_producer(const struct media_block_source* source) {
    if (!source->owned || source->failed || source->verified) return NULL;
    struct media_download* dl = md_dl_find(source->md->inst,source->group_id,source->media_id);
    if (!dl || !dl->active || dl->draining || source->chunk >= (unsigned)dl->num_blocks ||
        dl->blocks[source->chunk].source != source) return NULL;
    return dl;
}

/* Автору видны только ближайшие два перехода. Обычные ретрансляторы ниже
 * по цепочке не создают ни подключений, ни сообщений в сторону автора. */
void media_download_seed_report(const struct media_block_source* source, const uint8_t peer[32], const uint8_t id[16],
                                unsigned mask, const struct md_piece_map* acked) {
    struct media_download* dl = md_producer(source);
    if (!dl || !mask || !memcmp(peer,dl->author_pubkey,32)) return;
    const struct media_download_block* b = dl->blocks+source->chunk;
    for (int k = -1; k < MD_MAX_PEERS; k++) {
        const struct md_pull* w = k < 0 ? &b->primary : dl->extra+k;
        if (!w->started || !w->pos || w->block != (int)source->chunk || !(w->lanes & mask) ||
            memcmp(b->holders[w->holder],dl->author_pubkey,32)) continue;
        struct media_pkt_seed_child r = {0};
        r.parent.subcmd = MEDIA_SUBCMD_SEED_CHILD;
        r.parent.chunk = source->chunk;
        r.parent.lanes = w->lanes & mask;
        memcpy(r.parent.media_id,dl->media_id,16);
        memcpy(r.parent.block_id,b->block_id,16);
        memcpy(r.parent.transfer_id,w->id,16);
        memcpy(r.peer,peer,32);
        memcpy(r.id,id,16);
        r.remove = !acked;
        if (acked) memcpy(r.acked,acked->bytes,sizeof(r.acked));
        if (md_send_key(dl->inst,dl->group_id,dl->author_pubkey,(const uint8_t*)&r,sizeof(r),1))
            DEBUG_WARN(DEBUG_CATEGORY_MEDIA,"swarm seed report failed block=%u mask=%u",source->chunk,r.parent.lanes);
        else MD_SEARCH(dl->media_id,source->chunk,"seed_report","id=%s previous_id=%s mask=%u peer=%s removed=%u",
                       PROFILE_UUID(id),PROFILE_UUID(w->id),r.parent.lanes,sc_public_key_hex(peer,(char[65]){0}),r.remove);
    }
}

unsigned media_download_feed(const struct media_block_source* source, const uint8_t peer[32], unsigned ready) {
    struct media_download* dl = md_producer(source);
    if (!dl) return 0;
    struct media_download_block* b = dl->blocks+source->chunk;
    unsigned feed = 0;
    for (int k = -1; k < MD_MAX_PEERS; k++) {
        const struct md_pull* w = k < 0 ? &b->primary : dl->extra+k;
        if (!w->started || !w->pos || w->block != (int)source->chunk || !(w->lanes & ready) ||
            w == dl->comparison.trial || !memcmp(peer,b->holders[w->holder],32)) continue;
        feed |= w->lanes;
    }
    return feed;
}

const uint8_t* media_download_upstream(const struct media_block_source* source, unsigned lane) {
    struct media_download* dl = md_producer(source);
    if (!dl || lane >= MEDIA_LANES || !source->persistent) return NULL;
    const struct media_download_block* b = dl->blocks+source->chunk;
    if (dl->comparison.trial && dl->comparison.trial->block == (int)source->chunk && dl->comparison.lane == lane) return NULL;
    for (int k = -1; k < MD_MAX_PEERS; k++) {
        const struct md_pull* w = k < 0 ? &b->primary : dl->extra+k;
        if (w->started && w->block == (int)source->chunk && w->pos && (w->lanes & (1u<<lane)) &&
            b->received.bytes[lane] < md_lane_size(source->size,lane)) {
            // Отмена прямой ветви оставит всю сеть без продолжения этой полосы.
            return memcmp(b->holders[w->holder],dl->author_pubkey,32) ? b->holders[w->holder] : NULL;
        }
    }
    return NULL;
}

unsigned media_download_yield(struct media_block_source* source, unsigned mask) {
    struct media_download* dl = md_producer(source);
    if (!dl || !source->persistent || source->suspended) return 0;
    struct media_download_block* b = dl->blocks+source->chunk;
    unsigned removed = 0;
    for (unsigned i = 0; i < MEDIA_LANES; i++)
        if ((mask & (1u<<i)) && media_download_upstream(source,i)) removed |= 1u<<i;
    if (!removed) return 0;
    uint64_t now = get_time_tb();
    source->suspended = removed;
    source->recover_tb = now + 5000;
    for (int k = -1; k < MD_MAX_PEERS; k++) {
        struct md_pull* w = k < 0 ? &b->primary : dl->extra+k;
        if (!w->started || w->block != (int)source->chunk || !(w->lanes & removed)) continue;
        int h = w->holder;
        MD_SEARCH(dl->media_id,source->chunk,"yield","id=%s mask=%u resume_ms=500",PROFILE_UUID(w->id),removed & w->lanes);
        md_trim(dl,w,removed & w->lanes);
        b->candidates[h].until = 0;
        b->holder_retry[h] = now + 15000;
    }
    if (md_dl_schedule_pump(dl)) dl->err = -1;
    return removed;
}

static void md_search_due(struct media_download* dl, uint64_t due) {
    if (!dl->search_due || due < dl->search_due) dl->search_due = due;
}

/* Учитываем продвижение каждого пути, включая части, уже записанные вторым путём.
 * Замер не включает запуск кандидата. Никогда не выбираем отстающий курсор. */
static void md_comparison_finish(struct media_download* dl, uint64_t now) {
    struct md_comparison* r = &dl->comparison;
    if (!r->trial) return;
    int bi = r->trial->block;
    unsigned mask = 1u<<r->lane;
    int complete = !(md_missing(dl->blocks+bi) & mask);
    if (!complete && now < r->deadline) return;
    uint32_t old = r->cursor[0]-r->base[0], added = r->cursor[1]-r->base[1];
    // При одинаковой скорости оставляем путь, который уже доставил больше частей.
    int lead = r->cursor[1] > r->cursor[0];
    int win = (complete || added == old) ? lead : added > old && r->cursor[1] >= r->cursor[0];
    struct md_pull* loser = win ? r->current : r->trial;
    MD_SEARCH(dl->media_id,bi,"comparison_end","id=%s lane=%u decision=%s reason=%s old_bytes=%u new_bytes=%u "
              "old_cursor=%u new_cursor=%u elapsed_ms=%llu",
              PROFILE_UUID(r->trial->id),r->lane,win ? "trial" : "current",complete ? "complete" : r->start ? "timer" : "no_data",
              old,added,r->cursor[0],r->cursor[1],(unsigned long long)(r->start ? (now-r->start)/10 : 0));
    md_comparison_record(dl,!win,now);
    *r = (struct md_comparison){0};
    md_trim(dl,loser,mask);
}

static void md_comparison_data(struct media_download* dl, struct md_pull* w, unsigned lane, uint32_t cursor) {
    struct md_comparison* r = &dl->comparison;
    if ((w != r->current && w != r->trial) || lane != r->lane) return;
    uint64_t now = get_time_tb();
    if (now >= r->deadline) return;
    unsigned side = w == r->trial;
    if (cursor <= r->cursor[side]) return;
    r->cursor[side] = cursor;
    if (r->start || !side) return;
    struct media_download_block* b = dl->blocks+w->block;
    unsigned a, c, hops;
    md_mobile(dl,b->holders[r->current->holder],&a,&hops);
    md_mobile(dl,b->holders[w->holder],&c,&hops);
    unsigned rtt = (!a || !c) ? 500 : (a > c ? a : c);
    r->start = now;
    r->deadline = now + (rtt < 500 ? 4*rtt : 2000);
    memcpy(r->base,r->cursor,sizeof(r->base));
    MD_SEARCH(dl->media_id,w->block,"comparison_start","id=%s lane=%u old_rtt_tb=%u new_rtt_tb=%u duration_tb=%llu startup_tb=%llu",
              PROFILE_UUID(w->id),lane,a,c,(unsigned long long)(r->deadline-now),(unsigned long long)(now-w->started));
    if (md_dl_arm_watchdog(dl)) dl->err = -1;
}

/* Пока новое окно не показало полезного прогресса, этому узлу можно дать
 * свободную работу, но забирать ещё одну занятую полосу рано. */
static int md_waiting_first(const struct media_download* dl, int bi, int h) {
    for (int k = -1; k < MD_MAX_PEERS; k++) {
        const struct md_pull* w = k < 0 ? &dl->blocks[bi].primary : dl->extra+k;
        if (w->started && w->block == bi && w->holder == h && !w->pos) return 1;
    }
    return 0;
}

/* Отставание в четыре части сглаживает обычное чередование DATA. Сравниваем
 * интервалы отдельных полос, а не суммарную скорость многополосной выдачи. */
static int md_faster_lane(struct media_download* dl, const struct md_pull* slow, unsigned lane, int h, uint64_t now) {
    const struct media_download_block* b = dl->blocks + slow->block;
    if (now < slow->started + 5000) return 0;
    uint64_t period = slow->interval[lane];
    if (now > slow->last[lane] + period) period = now - slow->last[lane];
    if (!period) return 0;
    for (int k = -1; k < MD_MAX_PEERS; k++) {
        const struct md_pull* fast = k < 0 ? &b->primary : dl->extra+k;
        if (fast == dl->comparison.trial || !fast->started || fast->block != slow->block || fast->holder == slow->holder) continue;
        if (h >= 0 && fast->holder != h) continue;
        for (unsigned j = 0; j < MEDIA_LANES; j++) {
            if (!(fast->lanes & (1u<<j)) || !fast->interval[j] || now > fast->last[j]+5000) continue;
            if (b->received.bytes[j] < b->received.bytes[lane] + 4*MEDIA_PIECE_BYTES) continue;
            uint64_t remaining = md_lane_size(b->expected_size,lane)-b->received.bytes[lane];
            uint64_t parts = (remaining+MEDIA_PIECE_BYTES-1)/MEDIA_PIECE_BYTES;
            uint64_t eta = b->candidates[fast->holder].first_tb + parts*fast->interval[j];
            if (2ULL*fast->interval[j] < period && eta < parts*period) return 1;
        }
    }
    return 0;
}

/* Не запускаем третью выдачу, пока новый путь не передал первую часть. */
static unsigned md_moving(const struct media_download* dl, int bi) {
    unsigned moving = 0;
    for (int k = 0; k < MD_MAX_PEERS; k++) {
        const struct md_pull* w = dl->extra+k;
        if (w->started && w->block == bi && w->previous) moving |= w->lanes;
    }
    return moving;
}

/* Остальные полосы того же UUID могут двигаться. Пока идёт поиск незанятых
 * полос, отдельно проверяем одну с самым долгим простоем в начатой выдаче. */
static unsigned md_stalled_lane(struct media_download* dl, int bi, uint64_t now, unsigned allowed, int skip, struct md_pull** owner) {
    struct media_download_block* b = dl->blocks+bi;
    uint64_t oldest = now, stall = md_dl_stall_tb(dl->inst);
    unsigned bit = 0;
    allowed &= md_missing(b) & ~md_moving(dl,bi);
    for (int k = -1; k < MD_MAX_PEERS; k++) {
        struct md_pull* w = k < 0 ? &b->primary : dl->extra+k;
        if (!w->started || w->block != bi || w->holder == skip || md_pending(w)) continue;
        unsigned mask = allowed & w->lanes;
        if (w == dl->comparison.trial || w == dl->comparison.current) mask &= ~(1u<<dl->comparison.lane);
        for (unsigned i = 0; i < MEDIA_LANES; i++) {
            if (!(mask & (1u<<i)) || !w->last[i] || (!w->pos && !b->received.bytes[i])) continue;
            if (now < w->last[i]+stall) {
                if (skip < 0) md_search_due(dl,w->last[i]+stall);
            } else if (w->last[i] < oldest) {
                oldest = w->last[i];
                *owner = w;
                bit = 1u<<i;
            }
        }
    }
    return bit;
}

/* При полном лимите новый поставщик должен заменить все окна старого.
 * Не забираем работающие полосы вместе с остановившимися. */
static unsigned md_stalled_supplier(struct media_download* dl, int bi, int h, unsigned ready, uint64_t now) {
    struct media_download_block* b = dl->blocks+bi;
    unsigned lanes = 0, missing = md_missing(b);
    for (int k = -1; k < MD_MAX_PEERS; k++) {
        struct md_pull* w = k < 0 ? &b->primary : dl->extra+k;
        if (!w->started || w->block != bi || w->holder != h) continue;
        unsigned active = w->lanes & missing;
        if (!active || (active & ~ready) || w == dl->comparison.trial || w == dl->comparison.current) return 0;
        for (unsigned i = 0; i < MEDIA_LANES; i++)
            if ((active & (1u<<i)) && now < w->last[i]+md_dl_stall_tb(dl->inst)) return 0;
        lanes |= active;
    }
    return lanes;
}

/* Пробуем самую отстающую доступную полосу. При равенстве — дольше ждущую DATA. */
static unsigned md_trial_lane(struct media_download* dl, int bi, unsigned ready, struct md_pull** owner) {
    struct media_download_block* b = dl->blocks+bi;
    ready &= ~md_moving(dl,bi);
    unsigned lane = 0;
    for (int k = -1; k < MD_MAX_PEERS; k++) {
        struct md_pull* w = k < 0 ? &b->primary : dl->extra+k;
        if (!w->started || w->block != bi) continue;
        for (unsigned i = 0; i < MEDIA_LANES; i++) {
            if (!(w->lanes & ready & (1u<<i))) continue;
            uint32_t pos = b->received.bytes[i];
            if (!*owner || pos < b->received.bytes[lane] || (pos == b->received.bytes[lane] && w->last[i] < (*owner)->last[lane])) {
                *owner = w;
                lane = i;
            }
        }
    }
    return *owner ? 1u<<lane : 0;
}

/* Сначала выбираем полосу. Отмена допустима после первого DATA новой
 * выдачи. Без victim проверяем необходимость поиска, с victim
 * и h=-1 — возможность заменить целого поставщика при полном лимите. */
static unsigned md_split(struct media_download* dl, int bi, int h, uint64_t now, unsigned ready, struct md_pull** victim) {
    struct media_download_block* b = dl->blocks+bi;
    ready &= ~md_moving(dl,bi);
    struct md_pull* owner = NULL;
    unsigned lane = 0, missing = md_missing(b);
    int reuse = h >= 0 && md_supplier_windows(dl,bi,h,MD_MAX_PEERS);
    int room = reuse || md_dl_has_room(dl);
    uint64_t stall = md_dl_stall_tb(dl->inst);
    uint64_t worst = 0;
    int paused = md_comparison_paused(dl,now);
    for (int k = -1; k < MD_MAX_PEERS; k++) {
        struct md_pull* w = k < 0 ? &b->primary : dl->extra+k;
        if (!w->started || w->block != bi || w->holder == h) continue;
        unsigned active = w->lanes & missing;
        if (md_pending(w) || w->previous) continue;
        if (w == dl->comparison.trial || w == dl->comparison.current) active &= ~(1u<<dl->comparison.lane);
        if (victim && !room) {
            unsigned mask = md_stalled_supplier(dl,bi,w->holder,ready,now);
            if (!mask) continue;
            *victim = w;
            return mask;
        }
        for (unsigned i = 0; i < MEDIA_LANES; i++) {
            if (!(active & ready & (1u<<i))) continue;
            uint64_t idle = now > w->last[i] ? now-w->last[i] : 0;
            uint32_t left = md_lane_size(b->expected_size,i) - b->received.bytes[i];
            if (paused && idle < stall) {
                if (!victim) md_search_due(dl,w->last[i]+stall);
                continue;
            }
            int lag = left >= 16384 && (reuse || !victim) && md_faster_lane(dl,w,i,h,now);
            if (idle < stall && !lag) {
                // Раннее разбиение полезно лишь пока один запрос занимает все восемь полос.
                if (!w->pos || w->lanes != UINT8_MAX || !room || reuse || left < 16384) {
                    if (!victim) md_search_due(dl,w->last[i]+stall);
                    continue;
                }
                // Первые DATA соседней полосы ничего не говорят о скорости этой полосы.
                // Без истории допускаем одну пробную полосу после 500 мс её простоя.
                uint64_t period = w->interval[i];
                int known = victim && h >= 0 && md_recent(b->candidates+h,now) && b->candidates[h].first_tb;
                uint64_t wait = 5000;
                if (period && (!victim || known)) {
                    uint64_t start = victim ? b->candidates[h].first_tb : 0;
                    if (start < period && period/2 < wait) wait = period/2;
                    if (start >= period && period > wait) wait = period;
                }
                if (wait > stall) wait = stall;
                if (idle < wait) {
                    md_search_due(dl,w->last[i]+wait);
                    continue;
                }
                if (known && b->rates[h] && 2ULL*b->rates[h] < b->rates[w->holder]) continue;
            }
            if (!victim) return 1u<<i;
            uint64_t score = idle * 4096 + left;
            if (!owner || score > worst) { owner = w; worst = score; lane = i; }
        }
    }
    if (!owner) return 0;
    *victim = owner;
    return 1u<<lane;
}

static void md_search_expire(struct media_download* dl, uint64_t now) {
    dl->search_due = 0;
    for (int i = 0; i < MD_SEARCH_MAX; i++) {
        struct md_pull* w = dl->checks+i;
        if (!w->started) continue;
        struct media_download_block* b = dl->blocks+w->block;
        if (b->state == MD_BLK_DONE || b->state == MD_BLK_VERIFY || !now) {
            MD_EVENT(w->id,"drop","cancel=0 pos=0");
        } else if (now >= w->progress) {
            MD_EVENT(w->id,"result","result=stall pos=0");
            MD_SEARCH(dl->media_id,w->block,"timeout","id=%s peer=%s elapsed_ms=%llu retry_ms=4000",
                      PROFILE_UUID(w->id),sc_public_key_hex(b->holders[w->holder],(char[65]){0}),(unsigned long long)((now-w->started)/10));
            b->candidates[w->holder].probe_retry = now+40000;
            dl->probe_timeout = 40000;
        } else {
            md_search_due(dl,w->progress);
            continue;
        }
        w->started = 0;
    }
}

static void md_log_handoff(struct media_download* dl, struct md_pull* victim, struct md_pull* w, unsigned lane, uint64_t now) {
    int bi = w->block, h = w->holder;
    struct media_download_block* b = dl->blocks+bi;
    struct md_candidate* c = b->candidates+h;
    uint64_t last = victim->last[lane];
    MD_SEARCH(dl->media_id,bi,"handoff","id=%s next_id=%s via=%s peer=%s lane=%u offset=%u idle_ms=%llu "
              "reason=%s age_ms=%llu window_idle_ms=%llu old_rate=%u new_rate=%u received=%u old_mask=%u interval_tb=%u first_tb=%u",
              PROFILE_UUID(victim->id),PROFILE_UUID(w->id),sc_public_key_hex(b->holders[victim->holder],(char[65]){0}),
              sc_public_key_hex(b->holders[h],(char[65]){0}),lane,b->received.bytes[lane],
              (unsigned long long)(now > last ? (now-last)/10 : 0),
              w->seed_move ? "seed_move" : now >= last + md_dl_stall_tb(dl->inst) ? "stall" :
              md_faster_lane(dl,victim,lane,h,now) ? "lag" : "parallel",
              (unsigned long long)(now > victim->started ? (now-victim->started)/10 : 0),
              (unsigned long long)(now > victim->progress ? (now-victim->progress)/10 : 0),
              b->rates[victim->holder],b->rates[h],victim->pos,victim->lanes,victim->interval[lane],c->first_tb);
}

/* Защищаем сами полосы первой выдачи. Остальные можно скачивать параллельно. */
static int md_seed_input(const struct media_download* dl, const struct media_download_block* b, uint64_t now) {
    const struct md_pull* w = &b->primary;
    return w->started && w->pos == md_map_total(&b->received) && (w->lanes & md_missing(b)) &&
           now < w->progress+md_dl_stall_tb(dl->inst) && !memcmp(b->holders[w->holder],dl->author_pubkey,32);
}

/* Позиции сверяем заново перед CANCEL. За время пробы прежний поставщик мог догнать кандидата. */
static unsigned md_attach(struct media_download* dl, int bi, int h, uint64_t now, int periodic,
                          const struct media_pkt_seed_link* link, const char** decision) {
    struct media_download_block* b = dl->blocks+bi;
    if (md_managed(dl)) { *decision = "managed"; return 0; }
    struct md_candidate* c = b->candidates+h;
    if (!b->source || b->waiting_until || b->state == MD_BLK_VERIFY || b->state == MD_BLK_DONE ||
        b->state == MD_BLK_FAILED) { *decision = "block_wait"; return 0; }

    int guided = !link && b->guided == (unsigned)h+1;
    int priority = link || guided || c->seed_move;
    if (!link && c->until <= now) { *decision = "expired"; return 0; }
    if (!priority && b->holder_retry[h] > now) { *decision = "cooldown"; return 0; }
    if (dl->queued_bytes >= MEDIA_WINDOW_MAX) { *decision = "write_queue"; return 0; }
    if (b->failed_holders & (UINT64_C(1)<<h)) { *decision = "failed"; return 0; }
    unsigned ready = link ? link->request.lanes : md_ready_mask(b,h);
    if (guided) {
        unsigned lane = 0;
        while (lane < MEDIA_LANES && b->alert_lane != (1u<<lane)) lane++;
        if (lane == MEDIA_LANES || b->received.bytes[lane] != b->alert_pos || now >= b->alert_tb+30000) {
            b->guided = c->until = 0;
            *decision = "guide_stale";
            return 0;
        }
    }
    if (!ready) { *decision = "no_next_piece"; return 0; }
    if (!link && md_request_pending(dl,b,h)) {
        md_search_due(dl,now+2500);
        *decision = "queued_request";
        return 0;
    }
    int reuse = md_supplier_windows(dl,bi,h,MD_MAX_PEERS) != 0;
    if (!priority && !reuse && md_dl_source_rank(dl,b->holders[h],now) >= 2) { *decision = "source_busy"; return 0; }
    if (!topo_group_chat_key_allowed(dl->inst,dl->group_id,b->holders[h])) { *decision = "denied"; return 0; }
    unsigned free = md_free_lanes(dl,bi);
    // Вне обычной квоты можно восстановить одну снятую автором полосу.
    int room = reuse || md_dl_has_room(dl);
    unsigned recovery = !priority && !room && md_supplier_count(dl) == dl->peer_limit ? free & ready & b->released : 0;
    int i = 0;
    int windows = priority || recovery ? MD_MAX_PEERS : MD_REGULAR_PEERS;
    while (i < windows && dl->extra[i].started) i++;
    if (i == windows) { *decision = "no_window"; return 0; }
    struct md_pull* victim = NULL;
    unsigned lanes = recovery ? recovery & -recovery : room ? md_bundle(b,h,free,ready) : 0;
    if (priority) {
        // Приоритетное назначение может занять дополнительное место.
        // Остальные полосы прежнего поставщика продолжаем получать.
        if (b->source->suspended & ready) { *decision = "seed_busy"; return 0; }
        if (dl->comparison.trial && dl->comparison.trial->block == bi && (ready & (1u<<dl->comparison.lane))) {
            *decision = "comparing";
            return 0;
        }
        for (int k = -1; k < MD_MAX_PEERS; k++) {
            struct md_pull* old = k < 0 ? &b->primary : dl->extra+k;
            if (!old->started || old->block != bi || !(old->lanes & ready)) continue;
            if (old->holder == h) { *decision = "already_assigned"; return 0; }
            victim = old;
            lanes = ready;
            break;
        }
        if (link && !victim && (free & ready)) lanes = ready;
        if (link && victim && memcmp(victim->id,link->previous,16)) {
            *decision = "branch_stale";
            return 0;
        }
        if (guided && (!victim || memcmp(victim->id,b->alert_old,16) || ready != b->alert_lane)) {
            b->guided = c->until = 0;
            *decision = "guide_stale";
            return 0;
        }
        if (!lanes) { *decision = "seed_stale"; return 0; }
        if (!link && !guided && !room && dl->peer_limit && md_supplier_count(dl) > (int)dl->peer_limit &&
            ((victim->lanes & md_missing(b) & ~ready) || md_supplier_windows(dl,bi,victim->holder,MD_MAX_PEERS) > 1)) {
            *decision = "seed_pending";
            return 0;
        }
    }
    // Первую пару автора защищаем до четырёх частей, кроме подтверждённого простоя.
    if (!lanes && free && room) {
        lanes = periodic ? 0 : md_stalled_lane(dl,bi,now,ready,h,&victim);
        if (!lanes) { *decision = "other_lanes"; return 0; }
    } else if (!priority && md_seed_input(dl,b,now) && (!lanes || b->primary.pos < 4*MEDIA_PIECE_BYTES)) {
        *decision = "seed_input";
        return 0;
    }
    if (link) *decision = "continuation";
    else if (recovery) *decision = "recover";
    else *decision = guided ? "guided" : c->seed_move ? "seed_move" : victim ? "stalled_lane" : lanes ? "free_lanes" : "handoff";
    if (!priority && dl->comparison.trial && dl->comparison.trial->block == bi && dl->comparison.trial->holder == h) {
        *decision = "comparing";
        return 0;
    }
    if (!priority && periodic && dl->comparison.trial) { *decision = "comparing"; return 0; }
    if (!priority && periodic && md_comparison_paused(dl,now)) { *decision = "paused"; return 0; }
    if (!priority && (!lanes || victim) && reuse && md_waiting_first(dl,bi,h)) { *decision = "await_first_data"; return 0; }
    int trial = periodic && b->state != MD_BLK_CONN && !lanes && !reuse && room && !dl->comparison.trial && md_supplier_count(dl) < 3;
    if (trial) {
        lanes = md_trial_lane(dl,bi,ready,&victim);
        *decision = "trial";
    } else if (!lanes) lanes = md_split(dl,bi,h,now,ready,&victim);
    if (!lanes) { *decision = room ? "keep_current" : "data_limit"; return 0; }
    if (victim) {
        if (md_pending(victim) || victim->previous) { *decision = "reserve_wait"; return 0; }
        for (int k = 0; k < MD_MAX_PEERS; k++) {
            struct md_pull* move = dl->extra+k;
            if (move->started && move->block == bi && (move->lanes & lanes) && move->previous) {
                *decision = "handoff_wait"; return 0;
            }
        }
    }
    c->cm_periodic = 0;
    struct md_pull* w = dl->extra+i;
    *w = (struct md_pull){.block=bi,.holder=h,.lanes=lanes,.seed_move=link ? 0 : c->seed_move,
                         .exact=priority || recovery || victim != NULL};
    w->priority = priority || recovery;
    if (md_select_slot(dl,w)) { *decision = "reserve_wait"; return 0; }
    if (link) {
        memcpy(w->id,link->request.transfer_id,16);
        w->continuation = 1;
        w->link = *link;
    } else if (guided) memcpy(w->id,b->alert_id,16);
    else if (media_index_generate_uuid(w->id)) {
        *decision = "uuid_error";
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA,"swarm stripe UUID generation failed block=%d",bi);
        dl->err = -1;
        return 0;
    }
    dl->inflight++;
    if (md_send_window(dl,w)) {
        *decision = "send_error";
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA,"swarm additional source unavailable block=%d",bi);
        b->holder_retry[h] = now + md_dl_stall_tb(dl->inst);
        md_drop_extra(dl,w,0);
        if (guided) b->guided = c->until = 0;
        return 0;
    }
    if (guided) b->guided = b->alert_lane = 0;
    if (trial) {
        unsigned lane = 0;
        while (!(lanes & (1u<<lane))) lane++;
        uint32_t pos = b->received.bytes[lane];
        dl->comparison = (struct md_comparison){.current=victim,.trial=w,.lane=lane,.deadline=w->started+(w->reserving ? 60000 : 10000),
                                               .cursor={pos,pos},.base={pos,pos}};
        MD_SEARCH(dl->media_id,bi,"comparison","id=%s previous_id=%s via=%s peer=%s lane=%u offset=%u",
                  PROFILE_UUID(w->id),PROFILE_UUID(victim->id),sc_public_key_hex(b->holders[victim->holder],(char[65]){0}),
                  sc_public_key_hex(b->holders[h],(char[65]){0}),lane,pos);
    } else if (victim) {
        w->previous = victim->holder+1;
        for (int k = -1; k < MD_MAX_PEERS; k++) {
            struct md_pull* old = k < 0 ? &b->primary : dl->extra+k;
            if (!old->started || old->block != bi || old->holder != victim->holder || !(old->lanes & w->lanes)) continue;
            MD_SEARCH(dl->media_id,bi,"handoff_wait","id=%s previous_id=%s mask=%u",
                      PROFILE_UUID(w->id),PROFILE_UUID(old->id),old->lanes & w->lanes);
        }
    }
    MD_SEARCH(dl->media_id,bi,"assigned","id=%s peer=%s mask=%u reuse=%d suppliers=%d inflight=%d author_move=%u guided=%d",
              PROFILE_UUID(w->id),sc_public_key_hex(b->holders[h],(char[65]){0}),lanes,reuse,md_supplier_count(dl),dl->inflight,!!w->seed_move,guided);
    if (!victim || trial || !(ready & ~lanes)) c->until = 0;
    return lanes;
}

static int md_search_budget(struct media_download* dl, uint64_t now) {
    struct media_delivery_ctx* md = &dl->inst->md;
    if (!md->search_refill || now >= md->search_refill+4800) {
        md->search_tokens = 12;
        md->search_refill = now;
    } else if (now > md->search_refill) {
        unsigned add = (now-md->search_refill)/400;
        md->search_refill += add*400;
        md->search_tokens += add;
        if (md->search_tokens > 12) md->search_tokens = 12;
    }
    if (!md->search_tokens) {
        md_search_due(dl,md->search_refill+400);
        return 0;
    }
    md->search_tokens--;
    return 1;
}

/* Рассматриваем историю только при поиске замены. Задержки после отправки
 * складываем на монотонных часах самих узлов. Это нижняя граница возраста
 * сведений о слотах, не требующая синхронизации часов. Не расширяем бюджет CHECK. */
static void md_path_hints(struct media_download* dl, int bi, unsigned need, int reuse_only, uint64_t now,
                          unsigned scores[MD_MAX_HOLDERS_PER_BLOCK]) {
    struct media_download_block* b = dl->blocks+bi;
    if (!b->source || !dl->inst->topo_groups) return;
    struct TOPO_GROUP* g = topo_groups_find(dl->inst->topo_groups,dl->group_id);
    for (unsigned lane = 0; g && lane < MEDIA_LANES; lane++) {
        uint32_t pos = b->received.bytes[lane];
        if (!(need & (1u<<lane)) || !pos) continue;
        const struct md_lane_path* path = b->source->paths+lane;
        if (path->count < 3 || now < path->received_tb) continue;
        uint64_t age = now-path->received_tb;
        // Пропускаем себя и последнего отправителя. Оцениваем всю доступную цепочку.
        for (int j = path->count-3; j >= 0; j--) {
            const struct media_lane_hop* hop = path->hops+j;
            age += 10ULL*hop[1].held_ms;
            if (age >= 2*MEDIA_DL_STALL_TIMEOUT_TB) break;
            unsigned slots = hop->stamp >> MEDIA_HOP_SLOTS;
            unsigned parts = hop->progress & MEDIA_HOP_PARTS;
            if (parts*MEDIA_PIECE_BYTES <= pos) continue;
            const struct TOPO_GROUP_NODE* node = topo_address_find(g,hop->node,NULL);
            if (!node || !memcmp(node->ed25519,dl->author_pubkey,32) ||
                !memcmp(node->ed25519,dl->inst->my_ed25519_pubkey,32)) continue;
            int h = 0;
            while (h < b->num_holders && memcmp(b->holders[h],node->ed25519,32)) h++;
            if ((reuse_only || !slots) && (h == b->num_holders || !md_supplier_windows(dl,bi,h,MD_MAX_PEERS))) continue;
            if (h == b->num_holders) {
                if (!topo_group_chat_key_allowed(dl->inst,dl->group_id,node->ed25519)) continue;
                h = md_store_holder(b,node->ed25519);
                if (h < 0) break;
                b->candidates[h].depth = j+1;
                MD_SEARCH(dl->media_id,bi,"path_hint","peer=%s lane=%u slots=%u parts=%u age_ms=%llu",
                          sc_public_key_hex(node->ed25519,(char[65]){0}),lane,slots,parts,(unsigned long long)(age/10));
            }
            unsigned score = (parts-pos/MEDIA_PIECE_BYTES)*16 + slots;
            if (score > scores[h]) scores[h] = score;
        }
    }
}

/* Одинаковый тайм-аут и обработка ошибок для обхода и адресной проверки после UP.
 * Вызывающий уже выбрал свободное окно и получил токен служебного запроса. */
static int md_start_check(struct media_download* dl, struct md_pull* w, uint64_t now, unsigned rtt, unsigned hops, int initial) {
    struct md_candidate* c = dl->blocks[w->block].candidates+w->holder;
    if (media_index_generate_uuid(w->id)) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA,"swarm probe UUID failed block=%d",w->block);
        dl->err = -1;
        return 0;
    }
    if (md_send_window(dl,w)) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA,"swarm probe send failed block=%d holder=%d",w->block,w->holder);
        MD_EVENT(w->id,"result","result=unreachable pos=0");
        w->started = 0;
        c->probe_retry = now+5000;
        md_search_due(dl,now+400);
        return 0;
    }
    c->last_probe = w->started;
    uint64_t wait = rtt ? 4ULL*rtt+1500 : 20000;
    if (hops > 1 && initial && wait < 20000) wait = 20000;
    if (wait < dl->probe_timeout) wait = dl->probe_timeout;
    w->progress = w->started + (wait < 10000 ? 10000 : wait > 40000 ? 40000 : wait);
    md_search_due(dl,w->progress);
    return 1;
}

enum md_probe_kind { MD_SEARCH_FREE, MD_SEARCH_COMPARE, MD_SEARCH_STALLED };

/* Обычный поиск заполняет свободные окна. Для отставшей полосы и фонового
 * сравнения выбираем по одному адресу в том же бюджете служебных запросов. */
static int md_probe_round(struct media_download* dl, int bi, uint64_t now, unsigned help, enum md_probe_kind kind, uint64_t visited) {
    struct media_download_block* b = dl->blocks+bi;
    int bootstrap = md_managed(dl);
    if (bootstrap && (kind != MD_SEARCH_FREE || b->source || !b->author_after)) return 0;
    int repair = kind == MD_SEARCH_STALLED, periodic = kind == MD_SEARCH_COMPARE;
    int pending = 0;
    uint64_t probing = 0, tried = 0;
    if (periodic) {
        for (int k = -1; k < MD_MAX_PEERS; k++) {
            const struct md_pull* active = k < 0 ? &b->primary : dl->extra+k;
            if (active->started && active->block == bi) tried |= b->candidates[active->holder].rivals;
        }
    }
    for (int i = 0; i < MD_SEARCH_MAX; i++) {
        const struct md_pull* w = dl->checks+i;
        if (!w->started || w->block != bi) continue;
        if (repair && (w->lanes & help)) return 0;
        probing |= UINT64_C(1)<<w->holder;
        pending++;
    }
    unsigned free = md_free_lanes(dl,bi);
    unsigned need = free && !repair ? free : help ? help : md_missing(b);
    // Отставание одной полосы ещё не освобождает место для нового узла.
    // Считаем, что у кандидата есть все части. Реальную маску проверит md_attach.
    struct md_pull* victim = NULL;
    int full = !md_dl_has_room(dl) && !((free & b->released) && md_supplier_count(dl) == dl->peer_limit);
    unsigned replaceable = full && !repair ? md_split(dl,bi,-1,now,md_missing(b),&victim) : 0;
    // На полном лимите новый источник должен подхватить всю остановившуюся выдачу.
    if (replaceable && kind == MD_SEARCH_FREE) need = replaceable;
    // Узкая задача не занимает все шесть мест файла. При старте ищем разные ветви параллельно.
    unsigned width = dl->inst->md.search_width;
    unsigned wanted = md_lane_count(need);
    if (!repair) {
        if (wanted == 1 && width > 2) width = 2;
        else if (md_map_total(&b->received) && width > 1+(wanted+1)/2) width = 1+(wanted+1)/2;
    }
    if ((unsigned)pending >= width) return 0;
    int initial = !md_map_total(&b->received);
    int reuse_only = full && !replaceable && !initial;
    if (kind == MD_SEARCH_FREE && !visited && b->search_at) {
        // Пока выбор прежний, сохраняем паузу. Освобождение места или остановка
        // поставщика впервые открывают доступ к остальным кандидатам.
        if (b->search_limited && !reuse_only) {
            b->search_step = 0;
            MD_SEARCH(dl->media_id,bi,"resume_search","reason=%s",full ? "replacement" : "slot");
        } else if (b->search_at > now) {
            md_search_due(dl,b->search_at);
            return 0;
        }
        b->checked = b->search_at = 0;
    }
    unsigned scores[MD_MAX_HOLDERS_PER_BLOCK] = {0};
    if (!initial && !periodic && help && (!free || repair)) md_path_hints(dl,bi,need,reuse_only,now,scores);
    unsigned covered = 0;
    for (int h = 0; h < b->num_holders; h++)
        if ((probing & (UINT64_C(1)<<h)) && b->candidates[h].hint_until > now) covered |= b->candidates[h].hinted;
    for (unsigned i = 0; i < dl->inst->md.search_width && (unsigned)pending < width; i++) {
        if (!repair && (covered & need) == need && pending >= 2) break;
        struct md_pull* w = dl->checks+i;
        if (w->started) continue;
        int best = -1;
        unsigned delay = 0, depth = 256, distance = UINT_MAX, shared = 0, coverage = 0, cost = UINT_MAX, lead = 0;
        for (int h = 0; h < b->num_holders; h++) {
            struct md_candidate* c = b->candidates+h;
            const char* skip = NULL;
            if (bootstrap && (c->last_probe || memcmp(b->holders[h],dl->author_pubkey,32))) skip = "managed";
            else if (b->failed_holders & (UINT64_C(1)<<h)) skip = "failed";
            else if (visited & (UINT64_C(1)<<h)) skip = "already_visited";
            else if (probing & (UINT64_C(1)<<h)) skip = "pending";
            else if (kind == MD_SEARCH_FREE && (b->checked & (UINT64_C(1)<<h))) skip = "already_checked";
            else if (c->until > now) skip = "cached";
            else if (c->probe_retry > now) skip = "probe_retry";
            else if (b->holder_retry[h] > now) skip = "cooldown";
            else if ((repair || b->author_after > now) && !memcmp(b->holders[h],dl->author_pubkey,32)) skip = "author_reserve";
            else if ((periodic || repair) && c->last_probe && now < c->last_probe+10000) skip = "recent_probe";
            else if (replaceable && !periodic && victim->holder == h) skip = "replaced_supplier";
            else if (md_supplier_windows(dl,bi,h,MD_MAX_PEERS)) {
                // Первому получателю автор ещё не мог назвать соседей. Повторяем CHECK за рекомендациями.
                if (!(periodic && b->num_holders == 1) && (!help || !md_recent(c,now))) skip = "current";
            } else if (reuse_only) skip = "full";
            else if (periodic && md_extra_busy(dl,b->holders[h])) skip = "other_block";
            else if ((periodic || repair) && md_dl_source_rank(dl,b->holders[h],now) >= 2) skip = "source_busy";
            else if (!memcmp(b->holders[h],dl->inst->my_ed25519_pubkey,32)) skip = "self";
            else if (!topo_group_chat_key_allowed(dl->inst,dl->group_id,b->holders[h])) skip = "denied";
            if (skip) {
                DEBUG_TRACE(DEBUG_CATEGORY_MEDIA,"swarm skip probe file=%s block=%d peer=%s reason=%s",
                            PROFILE_UUID(dl->media_id),bi,sc_public_key_hex(b->holders[h],(char[65]){0}),skip);
                continue;
            }
            unsigned rtt, hops;
            md_mobile(dl,b->holders[h],&rtt,&hops);
            unsigned path = hops ? hops : UINT_MAX;
            unsigned overlap = hops > 1 && md_shared_path(dl,bi,h);
            unsigned hinted = c->hint_until > now ? c->hinted & need : 0;
            unsigned benefit = md_lane_count(hinted & ~covered);
            unsigned score = scores[h];
            for (unsigned l = 0; l < MEDIA_LANES; l++) {
                if (!(hinted & (1u<<l))) continue;
                unsigned have = b->received.bytes[l]/MEDIA_PIECE_BYTES;
                if (c->hint_parts[l] > have && (c->hint_parts[l]-have)*16 > score) score = (c->hint_parts[l]-have)*16;
            }
            struct TOPO_GROUP* g = topo_groups_find(dl->inst->topo_groups,dl->group_id);
            const uint8_t* via = hops > 1 ? md_transit_peer(g,b->holders[h]) : NULL;
            unsigned penalty = !memcmp(b->holders[h],dl->author_pubkey,32) ? 2 : via && !memcmp(via,dl->author_pubkey,32);
            if (best >= 0 && ((tried >> h) & 1) != ((tried >> best) & 1)) {
                if (tried & (UINT64_C(1)<<h)) continue;
            } else if (penalty != cost) {
                if (penalty > cost) continue;
            } else if (wanted > 1 && benefit != coverage) {
                if (benefit < coverage) continue;
            } else if (score != lead) {
                if (score < lead) continue;
            } else if (benefit != coverage) {
                if (benefit < coverage) continue;
            } else if (periodic && best >= 0 && c->last_probe != b->candidates[best].last_probe) {
                if (c->last_probe > b->candidates[best].last_probe) continue;
            } else if (path != distance) {
                if (path > distance) continue;
            } else if (overlap != shared) {
                if (overlap > shared) continue;
            } else if (c->depth > depth || (c->depth == depth && (!rtt || (delay && rtt >= delay)))) continue;
            cost = penalty; coverage = benefit; shared = overlap; lead = score;
            best = h; depth = c->depth; delay = rtt; distance = path;
        }
        if (best < 0) {
            if (kind == MD_SEARCH_FREE && !visited && !pending) {
                b->search_limited = reuse_only;
                b->search_at = now + (5000u << b->search_step);
                if (b->search_step < 3) b->search_step++;
                MD_SEARCH(dl->media_id,bi,"wait","reason=round_exhausted holders=%d retry_ms=%llu reuse_only=%d",
                          b->num_holders,(unsigned long long)((b->search_at-now)/10),reuse_only);
                md_search_due(dl,b->search_at);
            }
            break;
        }
        // Если есть другие пробы, автор остаётся резервом этого раунда.
        if (cost == 2 && pending && b->author_after) break;
        if (!md_search_budget(dl,now)) return 0;
        *w = (struct md_pull){.block=bi,.holder=best,.checking=1,.periodic=periodic,.stalled=repair,
                              .visited=visited,.lanes=need};
        if (!repair) b->checked |= UINT64_C(1)<<best;
        if (!md_start_check(dl,w,now,delay,distance,initial)) {
            if (dl->err) return 0;
            continue;
        }
        probing |= UINT64_C(1)<<best;
        if (b->candidates[best].hint_until > now) covered |= b->candidates[best].hinted;
        const char* reason = periodic ? (b->num_holders == 1 ? "neighbors" : "periodic") : "search";
        if (!periodic && lead) reason = scores[best] == lead ? "piece_path" : "progress";
        if (repair) reason = "stalled_lane";
        if (!periodic && initial && cost == 2 && b->author_after)
            reason = dl->query_deadline_tb ? "author_while_querying" : "author_fallback";
        MD_SEARCH(dl->media_id,bi,"probe","id=%s peer=%s depth=%u hops=%u rtt_tb=%u timeout_ms=%llu pending_block=%d "
                  "reason=%s suppliers=%d shared=%u full=%d replaceable=%d existing=%d initial=%d lead_parts=%u",
                  PROFILE_UUID(w->id),sc_public_key_hex(b->holders[best],(char[65]){0}),depth,distance == UINT_MAX ? 0 : distance,
                  delay,(unsigned long long)((w->progress-w->started)/10),pending+1,
                  reason,md_supplier_count(dl),shared,
                  full,!!replaceable,!!md_supplier_windows(dl,bi,best,MD_MAX_PEERS),initial,lead/16);
        if (periodic || repair || visited) return 1;
        pending++;
    }
    return 0;
}

/* Одна остановившаяся полоса, один координатор, не чаще раза в 4 с на блок.
 * Не тормозим местный поиск, не ждём ответа и не повторяем потерянное сообщение. */
static void md_path_alert(struct media_download* dl, int bi, uint64_t now, unsigned missing) {
    struct media_download_block* b = dl->blocks+bi;
    unsigned mode = dl->inst->md.path_coordination;
    if (!mode || !b->source || (b->alert_tb && now < b->alert_tb+40000) || !md_map_total(&b->received)) return;
    const uint8_t* dst = mode == 1 && dl->super_count ? dl->announce_peer : dl->author_pubkey;
    if (!memcmp(dst,dl->inst->my_ed25519_pubkey,32) || !topo_group_chat_key_allowed(dl->inst,dl->group_id,dst)) return;
    uint64_t idle = md_dl_stall_tb(dl->inst);
    const struct md_pull* old = NULL;
    unsigned lane = 0;
    for (int k = -1; k < MD_MAX_PEERS; k++) {
        const struct md_pull* w = k < 0 ? &b->primary : dl->extra+k;
        if (!w->started || w->block != bi || w == dl->comparison.trial || w == dl->comparison.current ||
            (k < 0 && b->state == MD_BLK_CONN) || !memcmp(b->holders[w->holder],dl->author_pubkey,32)) continue;
        for (unsigned l = 0; l < MEDIA_LANES; l++) {
            if (!(w->lanes & missing & (1u<<l)) || !w->last[l] || now < w->last[l]+idle) continue;
            lane = l;
            old = w;
            idle = now-w->last[l];
        }
    }
    if (!old) return;
    uint8_t buf[sizeof(struct media_pkt_path_state)+MEDIA_PATH_HOPS*sizeof(struct media_lane_hop)] = {0};
    struct media_pkt_path_state* alert = (void*)buf;
    struct media_pkt_cancel* q = &alert->query;
    q->subcmd = MEDIA_SUBCMD_PATH_ALERT;
    q->chunk = bi;
    q->lanes = 1u<<lane;
    memcpy(q->media_id,dl->media_id,16);
    memcpy(q->block_id,b->block_id,16);
    b->alert_tb = now;
    b->guided = b->alert_lane = 0;
    if (media_index_generate_uuid(q->transfer_id)) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA,"swarm alert UUID failed block=%d",bi);
        return;
    }
    alert->count = md_lane_snapshot(b->source,lane,alert->hops,now);
    unsigned bytes = sizeof(*alert)+alert->count*sizeof(*alert->hops);
    if (md_send_key(dl->inst,dl->group_id,dst,buf,bytes,0)) {
        DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA,"swarm alert skipped, control queue busy block=%d",bi);
        return;
    }
    b->alert_lane = q->lanes;
    b->alert_pos = b->received.bytes[lane];
    memcpy(b->alert_id,q->transfer_id,16);
    memcpy(b->alert_old,old->id,16);
    memcpy(b->alert_peer,dst,32);
    MD_SEARCH(dl->media_id,bi,"path_alert","id=%s peer=%s previous_id=%s mask=%u idle_ms=%llu offset=%u control_bytes=%u",
              PROFILE_UUID(q->transfer_id),sc_public_key_hex(dst,(char[65]){0}),PROFILE_UUID(old->id),q->lanes,
              (unsigned long long)(idle/10),b->alert_pos,bytes);
}

struct media_block_source* media_download_path_source(struct UTUN_INSTANCE* inst, uint64_t group, const uint8_t peer[32],
                                                      const struct media_pkt_cancel* msg, int super) {
    struct media_download* dl = md_dl_find(inst,group,msg->media_id);
    if (!dl || !dl->active || dl->draining || msg->chunk >= (unsigned)dl->num_blocks ||
        (!super && memcmp(peer,dl->author_pubkey,32))) return NULL;
    struct media_download_block* b = dl->blocks+msg->chunk;
    return memcmp(b->block_id,msg->block_id,16) || !b->source || b->source->failed ? NULL : b->source;
}

void media_download_path_guide(struct UTUN_INSTANCE* inst, uint64_t group, const uint8_t peer[32],
                               const struct media_pkt_path_guide* guide, int super) {
    const struct media_pkt_cancel* q = &guide->query;
    struct media_block_source* src = media_download_path_source(inst,group,peer,q,super);
    struct media_download* dl = src ? md_producer(src) : NULL;
    if (!dl) return;
    struct media_download_block* b = dl->blocks+q->chunk;
    uint64_t now = get_time_tb();
    unsigned lane = 0;
    while (lane < MEDIA_LANES && q->lanes != (1u<<lane)) lane++;
    const struct media_alternative* n = &guide->candidate;
    if (lane == MEDIA_LANES || !b->alert_tb || b->guided || q->lanes != b->alert_lane ||
        memcmp(peer,b->alert_peer,32) || memcmp(q->transfer_id,b->alert_id,16)) {
        MD_SEARCH(dl->media_id,q->chunk,"path_result","id=%s decision=stale",PROFILE_UUID(q->transfer_id));
        return;
    }
    if (now >= b->alert_tb+30000 || b->received.bytes[lane] != b->alert_pos) {
        MD_SEARCH(dl->media_id,q->chunk,"path_result","id=%s decision=%s offset=%u received=%u elapsed_ms=%llu",
                  PROFILE_UUID(q->transfer_id),now >= b->alert_tb+30000 ? "expired" : "recovered",b->alert_pos,b->received.bytes[lane],
                  (unsigned long long)((now-b->alert_tb)/10));
        return;
    }
    if (!md_alternatives_valid(dl,b,peer,n,1,q->lanes) || n->parts[lane] == UINT16_MAX ||
        n->parts[lane]*MEDIA_PIECE_BYTES <= b->alert_pos || !memcmp(n->peer,dl->author_pubkey,32)) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA,"swarm invalid path assignment block=%u",q->chunk);
        return;
    }
    int h = md_candidate_seen(dl,q->chunk,n->peer,"coordinator",peer,q->transfer_id,1,q->lanes);
    if (h < 0) return;
    struct md_candidate* c = b->candidates+h;
    c->until = b->alert_tb+30000;
    c->seed_move = c->cm_periodic = 0;
    c->offer = q->lanes;
    memset(c->ready,0,sizeof(c->ready));
    uint32_t size = md_lane_size(b->expected_size,lane), ready = n->parts[lane]*MEDIA_PIECE_BYTES;
    c->ready[lane] = ready > size ? size : ready;
    b->guided = h+1;
    const char* decision;
    unsigned mask = md_attach(dl,q->chunk,h,now,0,NULL,&decision);
    MD_SEARCH(dl->media_id,q->chunk,"path_result","id=%s peer=%s decision=%s selected=%u elapsed_ms=%llu",
              PROFILE_UUID(q->transfer_id),sc_public_key_hex(n->peer,(char[65]){0}),decision,mask,(unsigned long long)((now-b->alert_tb)/10));
    if (md_dl_schedule_pump(dl)) md_dl_finish(dl,-1);
}

/* Выбор автора имеет приоритет. Получатель не может управлять собственной
 * загрузкой как координатор. Смена каталога не трогает DATA. */
static int md_plan_super(struct media_download* dl, const uint8_t peer[32]) {
    struct TOPO_GROUP* g = dl->inst->topo_groups ? topo_groups_find(dl->inst->topo_groups,dl->group_id) : NULL;
    return g && !g->stopping && memcmp(peer,dl->author_pubkey,32) && memcmp(peer,dl->inst->my_ed25519_pubkey,32) &&
           group_policy_member_role_key(dl->inst,g->channel_id,peer,GROUP_MEMBER_SUPERNODE) == 1;
}

static void md_plan_switch(struct media_download* dl, const struct media_plan_leader* chosen, uint64_t now) {
    if (!dl->plan_session) return;
    if (chosen && (!chosen->version || chosen->version <= dl->leader.version || !md_plan_super(dl,chosen->peer))) return;
    const uint8_t* best = NULL;
    for (int i = 0; i < dl->super_count; i++) {
        const uint8_t* key = dl->super_nodes[i];
        if (!memcmp(key,dl->leader.peer,32)) dl->plan_tried |= 1u<<i;
        if (chosen || (dl->plan_tried & (1u<<i)) || !md_plan_prefer(dl->media_id,key,best)) continue;
        if (md_plan_super(dl,key)) best = key;
    }
    if (chosen && !memcmp(chosen->peer,dl->leader.peer,32)) { dl->leader = *chosen; return; }
    if (chosen) dl->leader = *chosen;
    else if (best) memcpy(dl->leader.peer,best,32);
    else {
        memset(&dl->leader,0,sizeof(dl->leader));
        dl->plan_session = 0;
        MD_SEARCH(dl->media_id,-1,"plan_local","reason=no_coordinator inflight=%d",dl->inflight);
    }
    if (dl->plan_session) {
        dl->plan_last = 0;
        dl->plan_start = now+MD_TREE_LEASE;
        MD_SEARCH(dl->media_id,-1,"plan_select","peer=%s origin=%s inflight=%d",
                  sc_public_key_hex(dl->leader.peer,(char[65]){0}),chosen ? "author" : "fallback",dl->inflight);
    }
    for (int i = 0; i < dl->num_blocks; i++) {
        struct media_download_block* b = dl->blocks+i;
        b->plan_sent = b->plan_reply = b->plan_wait = 0;
        b->offers = (struct media_pkt_plan){0};
        b->search_at = 0;
    }
}

// Смена режима затрагивает весь файл. Открытые выдачи и их UUID сохраняем.
static void md_plan_mode(struct media_download* dl, int local, uint64_t now) {
    dl->plan_local = local;
    if (local) {
        // Пакет прежнего поколения не должен вернуть управление после таймаута.
        dl->plan_session = get_time_us();
        dl->plan_last = 0;
    } else {
        for (int k = 0; k < MD_SEARCH_MAX; k++) {
            struct md_pull* w = dl->checks+k;
            if (!w->started) continue;
            MD_EVENT(w->id,"result","result=plan_resumed");
            w->started = 0;
        }
        if (dl->comparison.trial) md_drop_extra(dl,dl->comparison.trial,1);
        dl->query_deadline_tb = 0;
        dl->query_count = 0;
    }
    for (int i = 0; i < dl->num_blocks; i++) {
        struct media_download_block* b = dl->blocks+i;
        b->search_at = b->checked = b->search_step = b->plan_wait = 0;
        b->retry_at_tb = 0;
        if (local) {
            b->plan_sent = b->plan_reply = 0;
            b->offers = (struct media_pkt_plan){0};
        }
    }
    MD_SEARCH(dl->media_id,-1,"plan_mode","peer=%s mode=%s reason=%s inflight=%d session=%llu",
              sc_public_key_hex(dl->leader.peer,(char[65]){0}),local ? "local" : "managed",
              local ? "timeout" : "fresh_reply",dl->inflight,(unsigned long long)dl->plan_session);
    md_search_due(dl,now);
    if (md_dl_schedule_pump(dl)) dl->err = -1;
}

void media_download_plan(struct UTUN_INSTANCE* inst, uint64_t group, const uint8_t peer[32],
                         const struct media_pkt_plan* plan, size_t len) {
    if (len < MEDIA_PLAN_HEADER || plan->count > MEDIA_QUERY_MAX_HOLDERS ||
        len != MEDIA_PLAN_HEADER+sizeof(*plan->edges)*plan->count) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA,"media plan malformed bytes=%zu",len);
        return;
    }
    struct media_download* dl = md_dl_find(inst,group,plan->key.media);
    unsigned bi = plan->key.chunk;
    if (!dl || !dl->active || dl->draining || !dl->plan_session || dl->plan_session != plan->session ||
        bi >= (unsigned)dl->num_blocks || memcmp(peer,dl->leader.peer,32) || !md_plan_super(dl,peer)) return;
    struct media_download_block* b = dl->blocks+bi;
    if (!md_ranged(b) || b->state >= MD_BLK_VERIFY || plan->serial <= b->offers.serial ||
        memcmp(plan->key.block,b->block_id,16) || plan->key.size != b->expected_size) return;
    unsigned covered = 0;
    int seed = -1;
    for (unsigned i = 0; i < plan->count; i++) {
        const struct media_plan_edge* e = plan->edges+i;
        const uint8_t* src = e->peer;
        if (!memcmp(src,(uint8_t[32]){0},32)) {
            if (seed >= 0 || e->repair) {
                DEBUG_WARN(DEBUG_CATEGORY_MEDIA,"media plan invalid seed block=%u mask=%u repair=%u",bi,e->lanes,e->repair);
                return;
            }
            seed = i;
            src = dl->author_pubkey;
        }
        if (!e->lanes || (e->repair & ~e->lanes) || (covered & e->lanes) || !memcmp(src,inst->my_ed25519_pubkey,32) ||
            !topo_group_chat_key_allowed(inst,group,src)) {
            DEBUG_WARN(DEBUG_CATEGORY_MEDIA,"media plan invalid edge block=%u mask=%u",bi,e->lanes);
            return;
        }
        covered |= e->lanes;
    }
    // serial снимка выставлен самим получателем в мкс. Часы другого узла
    // не вычитаем. Время в сети и ожидание у координатора входят в срок.
    uint64_t now = get_time_tb(), sent = plan->report/100;
    if (!b->plan_sent || plan->report < dl->plan_session || plan->report > b->reported.serial ||
        plan->report < b->offers.report || sent > now) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA,"media plan invalid report block=%u report=%llu last=%llu",
                   bi,(unsigned long long)plan->report,(unsigned long long)b->reported.serial);
        return;
    }
    b->offers.serial = plan->serial;
    b->offers.report = plan->report;
    b->plan_reply = sent;
    int slow = now >= sent+MD_TREE_LEASE;
    MD_SEARCH(dl->media_id,bi,"plan_received","peer=%s mask=%u count=%u serial=%llu report=%llu age_ms=%llu decision=%s",
              sc_public_key_hex(peer,(char[65]){0}),covered,plan->count,(unsigned long long)plan->serial,
              (unsigned long long)plan->report,(unsigned long long)((now-sent)/10),slow ? "late" : "fresh");
    if (slow) return;
    dl->plan_last = now;
    if (dl->plan_local) md_plan_mode(dl,0,now);
    if (plan->count) {
        // Два ответа могут прийти в одном проходе uasync. Новая рекомендация
        // замещает старую только по совпадающим полосам.
        struct media_pkt_plan pending = b->offers;
        uint64_t until[MEDIA_QUERY_MAX_HOLDERS];
        memcpy(until,b->plan_until,sizeof(until));
        memcpy(&b->offers,plan,len);
        if (seed >= 0) {
            memcpy(b->offers.edges[seed].peer,dl->author_pubkey,32);
            MD_SEARCH(dl->media_id,bi,"plan_seed","peer=%s mask=%u serial=%llu",
                      sc_public_key_hex(dl->author_pubkey,(char[65]){0}),plan->edges[seed].lanes,(unsigned long long)plan->serial);
        }
        b->plan_wait &= ~covered;
        for (unsigned j = 0; j < plan->count; j++) b->plan_until[j] = sent+MD_TREE_LEASE;
        for (unsigned j = 0; j < pending.count && b->offers.count < MEDIA_QUERY_MAX_HOLDERS; j++) {
            struct media_plan_edge e = pending.edges[j];
            e.lanes &= ~covered;
            e.repair &= e.lanes;
            if (!e.lanes || now >= until[j]) continue;
            b->plan_until[b->offers.count] = until[j];
            b->offers.edges[b->offers.count++] = e;
        }
        if (md_dl_schedule_pump(dl)) dl->err = -1;
    }
}

int media_download_feed_reserved(struct UTUN_INSTANCE* inst, uint64_t group, const uint8_t peer[32],
                                 const struct media_pkt_block_req* req) {
    struct media_download* dl = md_dl_find(inst,group,req->media_id);
    unsigned bi = req->chunk;
    if (!dl || !dl->active || !dl->plan_session || dl->draining || bi >= (unsigned)dl->num_blocks) return -1;
    struct media_download_block* b = dl->blocks+bi;
    if (!md_ranged(b) || b->state >= MD_BLK_VERIFY || memcmp(b->block_id,req->block_id,16)) return -1;
    unsigned mask = 0;
    for (int k = -1; k < MD_MAX_PEERS; k++) {
        struct md_pull* w = k < 0 ? &b->primary : dl->extra+k;
        if (!w->started || w->block != (int)bi || w->reserving || w == dl->comparison.trial ||
            !memcmp(b->holders[w->holder],peer,32)) continue;
        mask |= w->lanes;
    }
    for (unsigned i = 0; i < MEDIA_LANES; i++) if (req->from[i]) mask &= ~(1u<<i);
    return mask & req->lanes;
}

static unsigned md_plan_stuck(struct media_download* dl, int bi, uint64_t now, const struct md_pull* w) {
    if (w->previous || md_pending(w) || w == dl->comparison.trial || w == dl->comparison.current) return 0;
    unsigned lanes = w->lanes & md_missing(dl->blocks+bi) & ~md_moving(dl,bi);
    for (unsigned i = 0; i < MEDIA_LANES; i++)
        if (!w->last[i] || now < w->last[i]+md_dl_stall_tb(dl->inst)) lanes &= ~(1u<<i);
    return lanes;
}

static void md_plan_report(struct media_download* dl, int bi, uint64_t now, int final) {
    struct media_download_block* b = dl->blocks+bi;
    if (!md_ranged(b) || (!final && b->state == MD_BLK_VERIFY)) return;
    const struct media_plan_status* prev = &b->reported;
    struct media_plan_status s = {.subcmd=MEDIA_SUBCMD_PLAN_STATUS,.session=dl->plan_session,.serial=get_time_us(),
        .key={.chunk=bi,.size=b->expected_size},.complete=b->state == MD_BLK_DONE};
    memcpy(s.key.media,dl->media_id,16);
    memcpy(s.key.block,b->block_id,16);
    s.leave = final && !s.complete;
    if (s.leave && !b->plan_sent) return;
    // Быстро распространяем резервы и освобождение полос. Скорость и
    // позиции входят в ближайший снимок без отдельной датаграммы.
    if (!final && b->plan_sent && now < b->plan_sent+5000 && !s.complete && (!b->primary.started ||
        b->primary.reserving || memcmp(b->holders[b->primary.holder],dl->author_pubkey,32) || prev->root)) return;
    if (!s.complete && !final) s.want = md_free_lanes(dl,bi);
    int sample = !b->plan_sample || now >= b->plan_sample+10000;
    for (unsigned i = 0; i < MEDIA_LANES; i++) {
        uint32_t pos = s.complete ? md_lane_size(b->expected_size,i) : b->source ? b->source->map.bytes[i] : b->received.bytes[i];
        s.parts[i] = (pos+MEDIA_PIECE_BYTES-1)/MEDIA_PIECE_BYTES;
        if (sample) {
            uint64_t bytes = pos > b->sample_pos[i] ? pos-b->sample_pos[i] : 0;
            uint64_t rate = b->plan_sample ? bytes*10000/(now-b->plan_sample)/1024 : 0;
            b->plan_rate[i] = rate > UINT16_MAX ? UINT16_MAX : rate;
            b->sample_pos[i] = pos;
        }
        s.rate[i] = b->plan_rate[i];
    }
    if (sample) b->plan_sample = now;
    s.rx_full = !md_dl_has_room(dl);
    uint16_t rtt_ms[MEDIA_LANES] = {0};
    uint8_t path[MEDIA_LANES] = {0};
    struct TOPO_GROUP* g = topo_groups_find(dl->inst->topo_groups,dl->group_id);
    for (int k = -1; !final && !s.complete && k < MD_MAX_PEERS; k++) {
        struct md_pull* w = k < 0 ? &b->primary : dl->extra+k;
        if (!w->started || w->block != bi || w == dl->comparison.trial) continue;
        const uint8_t* peer = b->holders[w->holder];
        unsigned mask = w->lanes & md_missing(b) & ~w->moving;
        struct TOPO_GROUP_NODE* node = g ? topo_node_find_by_ed(g,peer) : NULL;
        unsigned rtt = node ? topo_path_rtt(topo_node_pair_path(node,dl->inst->node_id)) : 0;
        if (!w->reserving) {
            s.reserved |= mask;
            if (!memcmp(peer,dl->author_pubkey,32)) s.root |= mask;
        }
        if (!md_pending(w) && md_peer_up(dl,peer)) s.connected |= mask;
        s.repair |= md_plan_stuck(dl,bi,now,w) & mask;
        for (unsigned i = 0; i < MEDIA_LANES; i++) {
            if (!(mask & (1u<<i))) continue;
            if (w->last[i] > w->started) s.active |= 1u<<i;
            memcpy(s.parent[i],peer,8);
            rtt_ms[i] = rtt == UINT16_MAX ? 0 : (rtt+9)/10;
            path[i] = node ? node->conn_mgr_type : 0;
        }
    }
    md_plan_capacity(&dl->inst->md,dl->group_id,&s);
    // Координатор уже учёл предложенные места. До GRANTED не повторяем
    // каждое движение очереди резервов через общий вход суперузла.
    int topology = prev->reserved != s.reserved || (s.want & ~prev->want) || prev->repair != s.repair ||
        (!prev->active && s.active) || prev->complete != s.complete || !prev->free_slots != !s.free_slots ||
        (prev->rx_full && !s.rx_full && (s.want || s.repair)) || prev->lag.mask != s.lag.mask ||
        memcmp(prev->lag.child,s.lag.child,sizeof(s.lag.child));
    for (unsigned i = 0; i < MEDIA_LANES && !topology; i++)
        if ((s.reserved & (1u<<i)) && memcmp(s.parent[i],prev->parent[i],8)) topology = 1;
    uint64_t refresh = b->plan_reply ? MD_TREE_LEASE : 10000;
    if (!final && b->plan_sent && !topology && now < b->plan_sent+refresh) return;
    int rc = md_plan_publish(&dl->inst->md,dl->group_id,dl->leader.peer,&s);
    if (rc) DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA,"media plan report unavailable block=%d",bi);
    for (unsigned i = 0; i < MEDIA_LANES; i++) {
        unsigned bit = 1u<<i;
        if (!(s.reserved & bit) || (!sample && !((prev->repair ^ s.repair) & bit) && !memcmp(s.parent[i],prev->parent[i],8))) continue;
        MD_SEARCH(dl->media_id,bi,"plan_link","lane=%u parent=%02x%02x%02x%02x parts=%u rate_kib=%u rtt_ms=%u path=%u repair=%u",
                  i,s.parent[i][0],s.parent[i][1],s.parent[i][2],s.parent[i][3],s.parts[i],s.rate[i],rtt_ms[i],path[i],!!(s.repair & bit));
    }
    b->reported = s;
    b->plan_sent = now;
}

static void md_plan_tick(struct media_download* dl, uint64_t now, int final) {
    if (!dl->plan_session || dl->inst->destroying || !dl->inst->md.initialized) return;
    if (!final) {
        if (md_managed(dl) && (dl->plan_last ? now >= dl->plan_last+MD_TREE_STALE : now >= dl->plan_start)) {
            if (!md_plan_super(dl,dl->leader.peer)) md_plan_switch(dl,NULL,now);
            else md_plan_mode(dl,1,now);
        }
        if (!dl->plan_session) return;
        md_search_due(dl,now+2500);
    }
    if (!memcmp(dl->leader.peer,(uint8_t[32]){0},32)) return;
    unsigned pending = 0;
    for (int i = 0; i < dl->num_blocks; i++) {
        struct media_download_block* b = dl->blocks+i;
        if (!md_ranged(b) || (b->state == MD_BLK_DONE && b->reported.complete)) continue;
        if (dl->plan_local && !final) {
            // Достаточно одного снимка на файл для проверки возврата координатора.
            if (b->state == MD_BLK_VERIFY || b->state == MD_BLK_DONE) continue;
            if (!b->plan_sent || now >= b->plan_sent+MD_TREE_LEASE) md_plan_report(dl,i,now,0);
            break;
        }
        if (!final && !b->primary.started && b->state != MD_BLK_DONE && ++pending > 2) continue;
        md_plan_report(dl,i,now,final);
    }
}

/* Для новой связи первая операция — RESERVE. Рекомендация не даёт прав
 * на слот. Повторно проверяем локальный прогресс и квоту в момент отправки. */
static const char* md_plan_take(struct media_download* dl, int bi, uint64_t now, const struct media_plan_edge* edge) {
    struct media_download_block* b = dl->blocks+bi;
    // Если старый вход уже закрылся, тот же кандидат годится для свободной
    // полосы. RESERVE идёт с текущего префикса и с обычной проверкой лимитов.
    unsigned mask = edge->lanes & md_free_lanes(dl,bi);
    struct md_pull* old = NULL;
    if (!mask && edge->repair) {
        for (int k = -1; k < MD_MAX_PEERS; k++) {
            struct md_pull* w = k < 0 ? &b->primary : dl->extra+k;
            if (!w->started || w->block != bi || !memcmp(b->holders[w->holder],edge->peer,32)) continue;
            mask = edge->repair & md_plan_stuck(dl,bi,now,w);
            if (mask) { old = w; break; }
        }
    }
    if (!mask) return "no_need";
    int h = md_candidate_seen(dl,bi,edge->peer,"plan",dl->leader.peer,NULL,1,mask);
    if (h < 0 || (b->failed_holders & (UINT64_C(1)<<h)) || b->holder_retry[h] > now) return "unavailable";
    if (md_request_pending(dl,b,h)) return "pending";
    int reuse = md_supplier_windows(dl,bi,h,MD_MAX_PEERS);
    int priority = 0;
    if (!reuse) {
        if (md_dl_source_rank(dl,edge->peer,now) >= 2) return "source_busy";
        if (!md_dl_has_room(dl)) {
            if (!old || md_supplier_count(dl) != dl->peer_limit || (old->lanes & md_missing(b) & ~mask) ||
                md_supplier_windows(dl,bi,old->holder,MD_MAX_PEERS) > 1) return "limit";
            priority = 1;
        }
    }
    int primary = !old && !b->primary.started && (b->state == MD_BLK_IDLE || b->state == MD_BLK_WAIT);
    struct md_pull* w;
    if (primary) {
        b->holder_idx = h;
        int rc = md_dl_start_block_attempt(dl,bi);
        if (rc < 0) dl->err = -1;
        if (rc) return "block_wait";
        w = &b->primary;
    } else {
        if (!b->source) return "block_wait";
        int k = 0, cap = priority ? MD_MAX_PEERS : MD_REGULAR_PEERS;
        while (k < cap && dl->extra[k].started) k++;
        if (k == cap) return "no_window";
        w = dl->extra+k;
        *w = (struct md_pull){.block=bi,.holder=h,.priority=priority};
        if (media_index_generate_uuid(w->id)) {
            DEBUG_ERROR(DEBUG_CATEGORY_MEDIA,"media plan UUID failed block=%d",bi);
            dl->err = -1;
            return "uuid_error";
        }
    }
    w->lanes = mask;
    w->planned = !old;
    w->exact = 1;
    if (md_select_slot(dl,w)) { w->started = 0; return "pending"; }
    if (md_send_window(dl,w)) {
        w->started = 0;
        b->holder_retry[h] = now+md_dl_stall_tb(dl->inst);
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA,"media plan reserve failed block=%d mask=%u",bi,mask);
        return "send_error";
    }
    dl->started = 1;
    dl->inflight++;
    if (primary) {
        b->state = w->reserving ? MD_BLK_CONN : MD_BLK_REQ;
        b->wait_reason = MD_WAIT_NONE;
        b->probing = b->wake_pending = 0;
        b->last_progress_tb = now;
    }
    if (old) {
        w->previous = old->holder+1;
        w->moving = mask;
        MD_SEARCH(dl->media_id,bi,"handoff_wait","id=%s previous_id=%s mask=%u",PROFILE_UUID(w->id),PROFILE_UUID(old->id),mask);
    }
    MD_SEARCH(dl->media_id,bi,"assigned","id=%s peer=%s mask=%u reuse=%d suppliers=%d inflight=%d planned=1 repair=%d",
              PROFILE_UUID(w->id),sc_public_key_hex(edge->peer,(char[65]){0}),mask,reuse,md_supplier_count(dl),dl->inflight,!!old);
    return old ? "replace" : "reserve";
}

/* До первого DATA нельзя повторно занять тот же слот. */
static int md_plan_await_slot(const struct media_download* dl, int bi, const struct media_plan_edge* edge) {
    const struct media_download_block* b = dl->blocks+bi;
    if (!(edge->lanes & md_free_lanes(dl,bi))) return 0;
    for (int i = -1; i < MD_MAX_PEERS; i++) {
        const struct md_pull* w = i < 0 ? &b->primary : dl->extra+i;
        if (!w->started || w->block != bi || memcmp(b->holders[w->holder],edge->peer,32)) continue;
        return !w->pos || md_pending(w);
    }
    return 0;
}

static void md_plan_apply(struct media_download* dl, uint64_t now) {
    for (int bi = 0; bi < dl->num_blocks && !dl->err; bi++) {
        struct media_download_block* b = dl->blocks+bi;
        if (!b->offers.count || b->state >= MD_BLK_VERIFY || dl->queued_bytes >= MEDIA_WINDOW_MAX) continue;
        unsigned kept = 0, waiting = 0;
        for (unsigned j = 0; j < b->offers.count && !dl->err; j++) {
            const struct media_plan_edge* e = b->offers.edges+j;
            const char* decision = "expired";
            if (now < b->plan_until[j]) {
                if (md_plan_await_slot(dl,bi,e)) {
                    if (!(b->plan_wait & e->lanes))
                        MD_SEARCH(dl->media_id,bi,"plan_wait_slot","peer=%s mask=%u",sc_public_key_hex(e->peer,(char[65]){0}),e->lanes);
                    waiting |= e->lanes;
                    b->plan_until[kept] = b->plan_until[j];
                    b->offers.edges[kept++] = *e;
                    continue;
                }
                b->waiting_until = b->retry_at_tb = 0;
                decision = md_plan_take(dl,bi,now,e);
            }
            MD_SEARCH(dl->media_id,bi,"plan_try","peer=%s mask=%u repair=%u decision=%s deferred=%d",
                      sc_public_key_hex(e->peer,(char[65]){0}),e->lanes,e->repair,decision,!!(b->plan_wait & e->lanes));
        }
        b->plan_wait = waiting;
        b->offers.count = kept;
    }
}

static void md_expand(struct media_download* dl, int bi, uint64_t now) {
    struct media_download_block* b = dl->blocks+bi;
    if (!md_ranged(b) || dl->queued_bytes >= MEDIA_WINDOW_MAX || !b->num_holders ||
        b->waiting_until || (!b->primary.started && b->state != MD_BLK_WAIT && b->state != MD_BLK_IDLE)) return;
    unsigned free = md_free_lanes(dl,bi);
    if (b->unassigned != free) {
        b->unassigned = free;
        b->free_since = free ? now : 0;
    }
    // В управляемом режиме самостоятельно выясняем только стартовые полосы
    // у автора. Кандидатов и замены по остальным полосам назначает координатор.
    if (md_managed(dl)) {
        if (free && b->author_after && !b->source) md_probe_round(dl,bi,now,free,MD_SEARCH_FREE,0);
        return;
    }
    // У единственного адресата запрашиваем рекомендации при нехватке слотов
    // или когда пришло время проверить автора через CHECK.
    if (b->num_holders == 1 && !b->primary.started && !b->candidates[0].depth && b->wait_reason != MD_WAIT_SLOT &&
        (!b->author_after || b->author_after > now)) return;
    if (b->guided && now >= b->alert_tb+30000) b->guided = b->alert_lane = 0;
    if (dl->inst->md.path_coordination) md_path_alert(dl,bi,now,md_missing(b));
    if (b->num_holders == 1 && !free) return;
    for (int h = 0; h < b->num_holders; h++) {
        if (b->candidates[h].until <= now) continue;
        const char* decision;
        struct md_candidate* c = b->candidates+h;
        int periodic = c->cm_periodic;
        unsigned lanes = md_attach(dl,bi,h,now,periodic,NULL,&decision);
        if (lanes && periodic && dl->comparison.trial) dl->comparison.trial->visited = c->cm_visited;
        if (lanes) MD_SEARCH(dl->media_id,bi,"cached","peer=%s decision=%s mask=%u",
                             sc_public_key_hex(b->holders[h],(char[65]){0}),decision,lanes);
    }
    unsigned missing = md_missing(b);
    if (!missing) return;
    unsigned free_lanes = md_free_lanes(dl,bi);
    if (free_lanes && b->bytes_received) {
        struct md_pull* owner = NULL;
        unsigned stalled = md_stalled_lane(dl,bi,now,missing,-1,&owner);
        if (stalled && now >= b->repair_at && md_probe_round(dl,bi,now,stalled,MD_SEARCH_STALLED,UINT64_C(1)<<owner->holder))
            b->repair_at = now+md_dl_stall_tb(dl->inst)/2;
        if (stalled && now < b->repair_at) md_search_due(dl,b->repair_at);
    }
    int startup = b->primary.started && !b->bytes_received && now < b->primary.started+5000;
    if (startup) md_search_due(dl,b->primary.started+5000);
    unsigned help = free_lanes ? free_lanes : md_split(dl,bi,-1,now,missing,NULL);
    if (!help && !startup) return;
    if (startup && !help && b->state != MD_BLK_CONN && b->attempts > 1) return;
    if (md_seed_input(dl,b,now) && !free_lanes && !startup) return;
    // Достаточно свежих предложений для всех свободных полос. Продолжим при их истечении.
    unsigned need = help ? help : missing;
    for (int h = 0; h < b->num_holders; h++) {
        struct md_candidate* c = b->candidates+h;
        if (c->until <= now || h == b->holder_idx || b->holder_retry[h] > now ||
            (b->failed_holders & (UINT64_C(1)<<h)) || md_extra_busy(dl,b->holders[h])) continue;
        unsigned offer = md_ready_mask(b,h) & need;
        if (!offer || md_request_pending(dl,b,h) || md_dl_source_rank(dl,b->holders[h],now) >= 2) continue;
        md_search_due(dl,c->until);
        need &= ~offer;
        if (!need) return;
    }
    md_probe_round(dl,bi,now,help,MD_SEARCH_FREE,0);
}

/* Одно сравнение на весь файл независимо от количества окон и блоков. */
static void md_compare_sources(struct media_download* dl, uint64_t now) {
    if (!dl->num_blocks || !md_ranged(dl->blocks)) return;
    if (md_comparison_paused(dl,now)) {
        md_search_due(dl,dl->stable_until);
        return;
    }
    int suppliers = md_supplier_count(dl);
    if (!suppliers || suppliers >= 3) {
        dl->compare_at = 0;
        return;
    }
    if (dl->compare_at && now >= dl->compare_at && !dl->comparison.trial && dl->queued_bytes < MEDIA_WINDOW_MAX) {
        for (int bi = 0; bi < dl->num_blocks; bi++) {
            struct media_download_block* b = dl->blocks+bi;
            if (!md_ranged(b) || b->waiting_until || !b->num_holders || !md_missing(b)) continue;
            if (md_free_lanes(dl,bi)) continue;
            if (md_probe_round(dl,bi,now,0,MD_SEARCH_COMPARE,0) || dl->err) break;
        }
    }
    if (dl->compare_at <= now) dl->compare_at = get_time_tb()+10000;
    md_search_due(dl,dl->compare_at);
}

/* Занятость продолжает одну цепочку без ожидания фонового таймера. UUID запроса уже освобождён. */
static void md_continue_probe(struct media_download* dl, int bi, uint64_t now, int periodic, uint64_t visited) {
    struct media_download_block* b = dl->blocks+bi;
    if (dl->err || b->waiting_until || !md_missing(b) || dl->queued_bytes >= MEDIA_WINDOW_MAX) return;
    unsigned help = md_free_lanes(dl,bi);
    if (!periodic && !help && b->bytes_received) {
        help = md_split(dl,bi,-1,now,md_missing(b),NULL);
        if (!help) return;
    }
    if (periodic && (dl->comparison.trial || md_supplier_count(dl) >= 3 || md_comparison_paused(dl,now))) return;
    int sent = md_probe_round(dl,bi,now,help,periodic ? MD_SEARCH_COMPARE : MD_SEARCH_FREE,visited);
    MD_SEARCH(dl->media_id,bi,"continue_probe","reason=busy sent=%d periodic=%d visited=%llx probes=%u",
              sent,periodic,(unsigned long long)visited,b->probes);
}

static void md_cache_offer(struct media_download_block* b, struct md_candidate* c, const struct media_pkt_probe_reply* r, unsigned mask) {
    // Сосед мог ответить на проверку другой полосы, пока открывался путь.

    c->offer = r->offer;
    c->seed_move = r->seed_move;
    unsigned allowed = r->offer ? r->offer : mask;
    for (unsigned i = 0; i < MEDIA_LANES; i++)
        c->ready[i] = !r->available || !(allowed & (1u<<i)) ? 0 :
                      r->complete ? md_lane_size(b->expected_size,i) : r->done.ready[i];
}

/* Уведомление заменяет повторный CHECK. Выбор поставщика, проверка следующей
 * части, открытие conn_mgr и лимиты остаются у обычного планировщика. */
static void md_slot_received(struct media_download* dl, const uint8_t peer[32], const struct media_pkt_probe_reply* r) {
    const struct media_pkt_block_done* done = &r->done;
    int bi = (int)done->chunk;
    struct media_download_block* b = dl->blocks+bi;
    uint64_t now = get_time_tb();
    int h = 0;
    while (h < b->num_holders && memcmp(b->holders[h],peer,32)) h++;
    const char* decision = "stale";
    unsigned ready = 0;
    struct md_candidate* c = h < b->num_holders ? b->candidates+h : NULL;
    if (!c || !dl->active || dl->err || dl->assembling || dl->preparing || !md_ranged(b) || b->state == MD_BLK_FAILED ||
        (b->failed_holders & (UINT64_C(1)<<h)) || b->guided == (unsigned)h+1 || !topo_group_chat_key_allowed(dl->inst,dl->group_id,peer) ||
        c->slot_until <= now || memcmp(done->transfer_id,c->slot_id,16) || (r->offer & ~c->slot_lanes)) goto log;
    c->slot_lanes = 0;
    c->slot_until = 0;
    if (b->holder_retry[h] > now && !b->holder_busy[h]) { decision = "cooldown"; goto log; }
    md_cache_offer(b,c,r,r->offer);
    ready = md_ready_mask(b,h);
    if (!ready) { decision = "no_next_piece"; goto log; }
    c->cm_periodic = 0;
    c->until = c->slot_until = now+10000;
    b->holder_retry[h] = 0;
    if (!memcmp(peer,dl->author_pubkey,32)) b->author_after = 0;
    b->waiting_until = 0;
    if (b->state == MD_BLK_WAIT || b->state == MD_BLK_IDLE) {
        b->holder_idx = h;
        b->retry_at_tb = 0;
        b->wake_pending = 1;
        decision = "wake";
    } else md_attach(dl,bi,h,now,0,NULL,&decision);
log:
    MD_SEARCH(dl->media_id,bi,"slot_received","id=%s peer=%s mask=%u ready=%u decision=%s suppliers=%d",
              PROFILE_UUID(done->transfer_id),sc_public_key_hex(peer,(char[65]){0}),r->offer,ready,decision,md_supplier_count(dl));
    if (ready && md_dl_schedule_pump(dl)) md_dl_finish(dl,-1);
}

static void md_check_done(struct UTUN_INSTANCE* inst, uint64_t group, const uint8_t peer[32], const uint8_t* data, size_t len) {
    const struct media_pkt_probe_reply* r = (const void*)data;
    const struct media_pkt_block_done* done = &r->done;
    if (len < sizeof(*r) || r->count > MEDIA_QUERY_MAX_HOLDERS) goto invalid;
    size_t body = sizeof(*r)+sizeof(*r->neighbors)*r->count;
    if ((len != body && len != body+sizeof(struct media_plan_leader)) ||
        r->available > 1 || r->complete > 1 || (!r->available && r->offer)) goto invalid;
    struct media_download* dl = md_dl_find(inst,group,done->media_id);
    if (!dl || dl->draining || done->chunk >= (unsigned)dl->num_blocks) return;
    struct media_download_block* b = dl->blocks+done->chunk;
    if (memcmp(b->block_id,done->block_id,16) || b->state == MD_BLK_DONE || b->state == MD_BLK_VERIFY) return;
    if (done->total_size && done->total_size != b->expected_size) goto invalid;
    for (unsigned i = 0; i < MEDIA_LANES; i++)
        if (done->ready[i] > md_lane_size(b->expected_size,i) || (!done->total_size && done->ready[i])) goto invalid;
    if (done->subcmd == MEDIA_SUBCMD_SLOT_READY) {
        if (!r->available || !r->offer || r->count || r->seed_move) goto invalid;
        md_slot_received(dl,peer,r);
        return;
    }
    for (int k = 0; k < MD_SEARCH_MAX; k++) {
        struct md_pull* w = dl->checks+k;
        if (!w->started || w->block != (int)done->chunk || memcmp(w->id,done->transfer_id,16) || memcmp(b->holders[w->holder],peer,32)) continue;
        if (r->offer & ~w->lanes) goto invalid;
        if (r->seed_move && (!r->complete || md_lane_count(r->offer) != 1 || memcmp(peer,dl->author_pubkey,32))) goto invalid;
        if (!md_alternatives_valid(dl,b,peer,r->neighbors,r->count,w->lanes)) goto invalid;
        uint64_t now = get_time_tb();
        if (len > body && !memcmp(peer,dl->author_pubkey,32)) md_plan_switch(dl,(const void*)(data+body),now);
        struct md_candidate* c = b->candidates+w->holder;
        uint64_t elapsed = now-w->started;
        dl->probe_timeout = (7*dl->probe_timeout + 3*elapsed)/8;
        c->probe_retry = 0;
        if (b->guided && now >= b->alert_tb+30000) b->guided = b->alert_lane = 0;
        if (b->guided == (unsigned)w->holder+1) {
            MD_EVENT(w->id,"result","result=checked decision=priority_pending");
            w->started = 0;
            return;
        }
        if (!r->available) md_remember_busy(c,w,now);
        c->until = now + (r->available ? 10000 : 25000);
        // Между первым CHECK и первыми REQ автор ещё не знает, к кому направить.
        // За первой рекомендацией возвращаемся через один начальный интервал поиска.
        if (!r->available && !r->count && !b->source && b->num_holders == 1 && !b->search_step &&
            !memcmp(peer,dl->author_pubkey,32)) c->until = now + 5000;
        if (r->count && !memcmp(peer,dl->author_pubkey,32) && !r->offer) b->author_after = now+20000;
        md_cache_offer(b,c,r,w->lanes);
        int first = b->num_holders;
        for (unsigned i = 0; i < r->count; i++)
            md_alternative_seen(dl,w->block,r->neighbors+i,"ready",peer,w->id,c->depth+1);
        unsigned ready = md_ready_mask(b,w->holder);
        const char* decision = "provider_busy";
        c->cm_periodic = w->periodic;
        c->cm_visited = w->visited;
        unsigned selected = r->available ? md_attach(dl,w->block,w->holder,now,w->periodic,NULL,&decision) : 0;
        if (selected && w->periodic && dl->comparison.trial) dl->comparison.trial->visited = w->visited;
        MD_SEARCH(dl->media_id,w->block,"offer","id=%s peer=%s decision=%s available=%u complete=%u ready=%u selected=%u hints=%u elapsed_ms=%llu",
                  PROFILE_UUID(w->id),sc_public_key_hex(peer,(char[65]){0}),decision,
                  r->available,r->complete,ready,selected,r->count,(unsigned long long)(elapsed/10));
        MD_EVENT(w->id,"result","result=checked ready=%u selected=%u available=%u depth=%u added=%d probe_tb=%llu",
                 ready,selected,r->available,c->depth,b->num_holders-first,(unsigned long long)(now-w->started));
        w->started = 0;
        if (r->available && w->periodic && first == 1 && b->num_holders > first &&
            md_supplier_windows(dl,w->block,w->holder,MD_MAX_PEERS) && !dl->comparison.trial) {
            // Сразу проверяем нового соседа, пока ответ поставщика свежий.
            md_probe_round(dl,w->block,now,0,MD_SEARCH_COMPARE,UINT64_C(1)<<w->holder);
        } else if (w->stalled && (!r->available || !ready)) {
            // Отказ по одной полосе ничего не говорит об остальных. Продолжаем
            // по тому же биту, пока прежний источник действительно молчит.
            struct md_pull* owner = NULL;
            unsigned stalled = md_stalled_lane(dl,w->block,now,w->lanes,-1,&owner);
            if (stalled && !dl->err && !b->waiting_until && dl->queued_bytes < MEDIA_WINDOW_MAX) {
                uint64_t visited = w->visited | (UINT64_C(1)<<w->holder) | (UINT64_C(1)<<owner->holder);
                md_probe_round(dl,w->block,now,stalled,MD_SEARCH_STALLED,visited);
            }
        } else if (!r->available) {
            uint64_t bit = UINT64_C(1)<<w->holder;
            b->checked |= bit;
            if (!md_managed(dl)) md_continue_probe(dl,w->block,now,w->periodic,w->visited | bit);
        }
        if (md_dl_schedule_pump(dl)) md_dl_finish(dl,-1);
        return;
    }
    MD_SEARCH(dl->media_id,done->chunk,"ignored","id=%s peer=%s reason=no_matching_probe",
              PROFILE_UUID(done->transfer_id),sc_public_key_hex(peer,(char[65]){0}));
    return;
invalid:
    DEBUG_WARN(DEBUG_CATEGORY_MEDIA,"swarm malformed READY bytes=%zu",len);
}

/* Занятые поставщики не мешают CHECK. Если все служебные окна заняты,
 * приглашение остаётся на текущем UUID до освобождения окна или смены входа. */
static void md_seed_probe(struct media_download* dl, struct md_pull* current, uint64_t now) {
    if (md_managed(dl)) { current->invited = 0; return; }
    struct media_download_block* b = dl->blocks+current->block;
    current->invited &= current->lanes & md_missing(b);
    if (!current->invited) return;
    unsigned bit = current->invited & -current->invited;
    int h = 0;
    while (h < b->num_holders && memcmp(b->holders[h],dl->author_pubkey,32)) h++;
    if (h == b->num_holders) h = md_store_holder(b,dl->author_pubkey);
    if (h < 0 || (b->failed_holders & (UINT64_C(1)<<h)) || !topo_group_chat_key_allowed(dl->inst,dl->group_id,dl->author_pubkey)) {
        MD_SEARCH(dl->media_id,current->block,"seed_check","id=%s mask=%u decision=unavailable",PROFILE_UUID(current->id),bit);
        current->invited = 0;
        return;
    }
    struct md_pull* w = NULL;
    for (unsigned k = 0; k < dl->inst->md.search_width; k++) {
        struct md_pull* q = dl->checks+k;
        if (!q->started) w = q;
        else if (q->block == current->block && q->holder == h) {
            if (q->exact && (q->lanes & bit)) current->invited &= ~bit;
            return;
        }
    }
    if (!w || dl->queued_bytes >= MEDIA_WINDOW_MAX || md_request_pending(dl,b,h) ||
        (dl->comparison.trial && dl->comparison.trial->block == current->block && bit == (1u<<dl->comparison.lane))) {
        md_search_due(dl,now+500);
        return;
    }
    if (!md_search_budget(dl,now)) return;
    current->invited &= ~bit;
    *w = (struct md_pull){.block=current->block,.holder=h,.checking=1,.exact=1,.lanes=bit};
    if (media_index_generate_uuid(w->id) || md_send_window(dl,w)) {
        if (w->started) MD_EVENT(w->id,"result","result=unreachable pos=0");
        w->started = 0;
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA,"swarm seed CHECK failed block=%d",current->block);
        return;
    }
    b->candidates[h].last_probe = w->started;
    MD_SEARCH(dl->media_id,w->block,"seed_check","id=%s mask=%u decision=check next_id=%s",PROFILE_UUID(current->id),bit,PROFILE_UUID(w->id));
    MD_SEARCH(dl->media_id,w->block,"probe","id=%s peer=%s reason=seed_move full=%d existing=%d replaceable=1 initial=0",
              PROFILE_UUID(w->id),sc_public_key_hex(dl->author_pubkey,(char[65]){0}),!md_dl_has_room(dl),
              !!md_supplier_windows(dl,w->block,h,MD_MAX_PEERS));
    w->progress = w->started+MEDIA_DL_STALL_TIMEOUT_TB;
    md_search_due(dl,w->progress);
}

static void md_retry_reserve(struct media_download* dl, struct md_pull* w, uint64_t now) {
    if (!w->reserving || w->retried) return;
    uint64_t due = w->progress + md_dl_stall_tb(dl->inst)/(w->planned ? 1 : 2);
    if (now < due) { md_search_due(dl,due); return; }
    w->retried = 1;
    int rc = md_send_key(dl->inst,dl->group_id,dl->blocks[w->block].holders[w->holder],
                         (const uint8_t*)&w->reserve,sizeof(w->reserve),0);
    MD_SEARCH(dl->media_id,w->block,"reserve_retry","id=%s rc=%d",PROFILE_UUID(w->id),rc);
}

static void md_pump_windows(struct media_download* dl, uint64_t now) {
    for (int i = 0; i < MD_MAX_PEERS; i++) {
        struct md_pull* w = dl->extra+i;
        if (!w->started) continue;
        struct media_download_block* b = dl->blocks+w->block;
        md_retry_reserve(dl,w,now);
        if (w->invited) md_seed_probe(dl,w,now);
        if (now >= w->progress + 2*md_dl_stall_tb(dl->inst)) {
            MD_EVENT(w->id, "result", "result=stall pos=%u", w->pos);
            DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "swarm range stalled block=%d offset=%u", w->block, w->pos);
            if (!w->pos) {
                if (b->probes < 12) b->probes++;
                if (++b->timeouts[w->holder] >= md_dl_max_attempts(dl->inst)) b->failed_holders |= UINT64_C(1)<<w->holder;
            }
            b->holder_retry[w->holder] = now + md_dl_stall_tb(dl->inst);
            md_drop_extra(dl,w,1);
        }
    }
    for (int i = 0; i < dl->num_blocks; i++) {
        struct media_download_block* b = dl->blocks+i;
        if (b->state == MD_BLK_VERIFY || b->state == MD_BLK_DONE) continue;
        if (b->state == MD_BLK_CONN) md_retry_reserve(dl,&b->primary,now);
        if (b->primary.started && b->primary.invited) md_seed_probe(dl,&b->primary,now);
        if (b->waiting_until && now >= b->waiting_until) md_resume(dl,b);
        if (b->source && b->source->suspended) {
            if (now < b->source->recover_tb) md_search_due(dl,b->source->recover_tb);
            else {
                MD_SEARCH(dl->media_id,i,"recover","mask=%u",b->source->suspended);
                b->source->suspended = 0;
                b->checked = b->search_at = b->search_step = 0;
            }
        }
        if (!md_ranged(b)) continue;
        if (b->expected_size == b->bytes_received && !b->writes) {
            for (int j = 0; j < MD_MAX_PEERS; j++)
                if (dl->extra[j].block == i) md_drop_extra(dl,dl->extra+j,1);
            if (md_dl_block_inflight(b)) {
                if (b->primary.started) MD_EVENT(b->primary.id, "result", "result=block_complete pos=%u", b->primary.pos);
                b->primary.started = 0;
                dl->inflight--;
                media_download_slot_ready(dl->inst,0,b->holders[b->holder_idx]);
            }
            b->state = MD_BLK_VERIFY; b->verify_pending = 1;
            if (md_dl_schedule_pump(dl)) dl->err = -1;
        }
    }
}


/* Сбой маршрута и отказ очереди дают шанс повторить запрос тому же узлу.
 * Отказ в доступе исключает кандидата, ошибка локальной подготовки выставляет dl->err. */
static void md_wait_candidate(struct media_download* dl, int bi, uint64_t now) {
    struct media_download_block* b = dl->blocks+bi;
    unsigned reason = b->retry_at_tb ? MD_WAIT_RETRY : MD_WAIT_SEARCH;
    if (b->state != MD_BLK_WAIT || b->wait_reason != reason)
        MD_SEARCH(dl->media_id,bi,"wait","reason=%s holders=%d retry_ms=%llu",b->retry_at_tb ? "cooldown" : "no_candidate",
                  b->num_holders,(unsigned long long)(b->retry_at_tb > now ? (b->retry_at_tb-now)/10 : 0));
    b->state = MD_BLK_WAIT;
    b->wait_reason = reason;
}

enum { MD_LAUNCH_TRANSIENT = -2 };
static int md_dl_request_block(struct media_download* dl, int bi) {
    struct media_download_block* b = &dl->blocks[bi];
    uint64_t now = get_time_tb();
    if (md_ranged(b) && !md_free_lanes(dl,bi)) {
        b->state = MD_BLK_WAIT;
        b->wait_reason = MD_WAIT_SLOT;
        return 0;
    }
    b->holder_idx = md_dl_select_holder(dl, b, b->holder_idx < 0 ? bi : b->holder_idx, now);
    if (b->holder_idx < 0 || b->holder_idx >= b->num_holders) {
        md_wait_candidate(dl,bi,now);
        if (!b->retry_at_tb && b->failed_holders) md_dl_start_discovery(dl, "author_exhausted");
        return 0;
    }
    const uint8_t* holder = b->holders[b->holder_idx]; uint8_t x[32];
    int rank = md_dl_has_room(dl) ? md_dl_source_rank(dl, holder, now) : 2;
    if (rank == 2) {
        if (b->wait_reason != MD_WAIT_SLOT) {
            MD_SEARCH(dl->media_id,bi,"wait","reason=%s peer=%s inflight=%d data_limit=%u",
                      md_dl_has_room(dl) ? "source_busy" : "data_limit",sc_public_key_hex(holder,(char[65]){0}),dl->inflight,dl->peer_limit);
            DL_PROFILE(dl, "slot", "b=%d order=%llu peer=%.8s", bi, (unsigned long long)dl->manual_order, sc_public_key_hex(holder, (char[65]){0}));
            DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "%s: queued file=%02x%02x block=%d reason=%s", MDL_ID,
                dl->media_id[0], dl->media_id[1], bi, md_dl_has_room(dl) ? "source busy" : "peer limit");
        }
        b->state = MD_BLK_WAIT; b->wait_reason = MD_WAIT_SLOT; b->wake_pending = 0;
        if (!md_ranged(b) && md_dl_has_room(dl)) md_dl_start_discovery(dl, "source_busy");
        return 0;
    }
    if (sc_identity_public_x("media holder", holder, x) != SC_OK || !topo_group_chat_key_allowed(dl->inst, dl->group_id, holder)) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: block holder denied group=%llx holder=%s", MDL_ID,
                   (unsigned long long)dl->group_id, sc_public_key_hex(holder, (char[65]){0})); return -1;
    }
    int author_on_bgp = dl->discovery != MD_DISCOVERY_DISABLED && md_dl_block_from_author(dl, b);
    if (author_on_bgp && !md_dl_author_online(dl)) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: author BGP route unavailable block=%d group=%llx",
            MDL_ID, bi, (unsigned long long)dl->group_id); return MD_LAUNCH_TRANSIENT;
    }
    DL_PROFILE(dl, "selected", "b=%d active=%d order=%llu peer=%.8s", bi, rank,
        (unsigned long long)dl->manual_order, sc_public_key_hex(holder, (char[65]){0}));
    DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "%s: start file=%02x%02x block=%d order=%llu extra=%d peers=%d/%u", MDL_ID,
        dl->media_id[0], dl->media_id[1], bi, (unsigned long long)dl->manual_order, rank, dl->inflight + 1, dl->peer_limit);
    dl->started = 1;
    int start = md_dl_start_block_attempt(dl, bi);
    if (start < 0) { dl->err = -1; return -1; }
    if (start) { b->state = MD_BLK_WAIT; b->wait_reason = MD_WAIT_SLOT; return 0; }
    b->last_progress_tb = now;
    b->state = MD_BLK_CONN; b->wait_reason = MD_WAIT_NONE; b->probing = b->holder_busy[b->holder_idx] != 0; b->wake_pending = 0;
    if (!memcmp(holder, dl->author_pubkey, 32)) b->author_tried = 1;
    dl->inflight++;
    if (md_select_slot(dl,&b->primary)) {
        b->primary.started = 0;
        dl->inflight--; b->state = MD_BLK_WAIT; b->wait_reason = MD_WAIT_SLOT; return 0;
    }
    if (!b->primary.reserving) b->state = MD_BLK_REQ;
    int rc = md_dl_send_block_req(dl->inst,holder,dl,bi);
    if (rc != 0) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: block launch failed block=%d holder=%s rc=%d",
                   MDL_ID, bi, sc_public_key_hex(holder, (char[65]){0}), rc);
        MD_EVENT(b->transfer_id,"result","result=unreachable pos=0");
        b->primary.started = 0;
        dl->inflight--; b->state = MD_BLK_IDLE; b->probing = 0; return MD_LAUNCH_TRANSIENT;
    }
    return dl->err ? -1 : 0;
}

static int md_dl_change_holder(struct media_download* dl, int bi, uint64_t now_tb, int temporary);

/* Запускать только готовые блоки: ожидание слота и OVERLOADED не является провалом. */
static int md_dl_pump(struct media_download* dl) {
    if (dl->err) return -1;
    if (dl->preparing || dl->assembling) return 0;
    if (dl->draining) return -1;
    uint64_t now = get_time_tb();
    md_comparison_finish(dl,now);
    md_search_expire(dl,now);
    md_pump_windows(dl, now);
    if (md_managed(dl)) md_plan_apply(dl,now);
    if (dl->err) return -1;
    unsigned first = dl->num_blocks && md_ranged(dl->blocks) ? dl->inst->my_ed25519_pubkey[0] % dl->num_blocks : 0;
    for (int granted = 1; granted >= 0 && !dl->draining; granted--)
        for (int n = 0; n < dl->num_blocks && !dl->draining; n++) {
            int bi = (first+n)%dl->num_blocks;
            struct media_download_block* b = &dl->blocks[bi];
            if (b->waiting_until || dl->queued_bytes >= MEDIA_WINDOW_MAX || (md_ranged(b) && b->writes)) continue;
            if ((b->state != MD_BLK_IDLE && b->state != MD_BLK_WAIT) || !!b->wake_pending != granted) continue;
            int rc = md_dl_request_block(dl, bi);
            if (rc < 0 && (dl->err || md_dl_change_holder(dl, bi, get_time_tb(), rc == MD_LAUNCH_TRANSIENT) < 0)) return -1;
        }
    if (dl->draining) return -1;
    for (int n = 0; n < dl->num_blocks; n++) md_expand(dl,(dl->search_cursor+n)%dl->num_blocks,now);
    if (dl->num_blocks) dl->search_cursor = (dl->search_cursor+1)%dl->num_blocks;
    if (!dl->err && !md_managed(dl)) md_compare_sources(dl,now);
    md_plan_tick(dl,now,0);
    md_status(dl, 0);
    return dl->discovery != MD_DISCOVERY_DISABLED ? md_dl_discovery_pump(dl, get_time_tb()) : 0;
}

/* Смена кандидата после реального провала; запрос новых держателей не обнуляет бюджет. */
static int md_dl_change_holder(struct media_download* dl, int bi, uint64_t now_tb, int temporary) {
    struct media_download_block* b = &dl->blocks[bi];
    if (b->state == MD_BLK_DONE || b->state == MD_BLK_FAILED) return 0;
#ifdef UTUN_CHAT_PROFILE
    if (b->holder_idx >= 0 && b->holder_idx < b->num_holders) profile_route(dl, bi, b->holders[b->holder_idx], "failover");
#endif
    DL_PROFILE(dl, "failover", "b=%d state=%u end=%u idle_ms=%llu", bi, b->state, b->bytes_received,
        (unsigned long long)(b->last_progress_tb && now_tb >= b->last_progress_tb ? (now_tb - b->last_progress_tb) / 10 : 0));
    if (md_dl_block_inflight(b) && !md_ranged(b) && b->cache_path[0] && b->bytes_received == b->expected_size) {
        dl->inflight--; b->state = MD_BLK_VERIFY; b->probing = 0; b->verify_pending = 1;
        media_download_slot_ready(dl->inst, 0, b->holders[b->holder_idx]);
        return md_dl_schedule_pump(dl);
    }
    if (md_ranged(b) && b->probes < 12) b->probes++;
    if (dl->discovery == MD_DISCOVERY_AUTHOR && md_dl_block_from_author(dl, b) && (!md_ranged(b) || b->num_holders == 1))
        md_dl_start_discovery(dl, "author_unavailable");
    if ((b->state == MD_BLK_REQ || b->state == MD_BLK_RECV) && b->last_progress_tb && now_tb >= b->last_progress_tb)
        b->network_wait_tb += now_tb - b->last_progress_tb;
    if (b->primary.started) MD_EVENT(b->primary.id, "result", "result=failover pos=%u temporary=%d", b->primary.pos, temporary);
    md_dl_end_attempt(dl, bi, 0);
    if (md_dl_block_inflight(b) && dl->inflight > 0) dl->inflight--;
    b->state = MD_BLK_IDLE; b->last_progress_tb = now_tb; b->retry_at_tb = 0; b->wake_pending = 0;
    if (b->holder_idx >= 0) media_download_slot_ready(dl->inst, 0, b->holders[b->holder_idx]);
    if (dl->draining) { b->state = MD_BLK_FAILED; return 0; }
    for (;;) {
        if (dl->err) return -1;
        b->attempts++;
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: failover block=%d switches=%d holder=%d/%d idle_ms=%llu",
                   MDL_ID, bi, b->attempts, b->holder_idx, b->num_holders, (unsigned long long)b->network_wait_tb/10);
        int previous = b->holder_idx;
        if (previous >= 0) {
            if (temporary && ++b->timeouts[previous] < md_dl_max_attempts(dl->inst)) {
                unsigned n = b->timeouts[previous];
                uint64_t delay = md_dl_stall_tb(dl->inst) * (n == 1 ? 2 : n == 2 ? 5 : 10) / 2;
                dl->backoff = 1; b->holder_retry[previous] = now_tb + delay;
                b->holder_busy[previous] = 0;
                DL_PROFILE(dl, "cooldown", "b=%d failures=%u delay_ms=%llu", bi, n, (unsigned long long)(delay / 10));
                DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "%s: temporary failure block=%d holder=%d retry_ms=%llu",
                    MDL_ID, bi, previous, (unsigned long long)(delay / 10));
            } else b->failed_holders |= UINT64_C(1) << previous;
        }
        if (b->network_wait_tb >= MEDIA_DL_NETWORK_WAIT_TB) {
            DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: network wait limit reached block=%d", MDL_ID, bi);
            if (b->cache_path[0]) { md_pause(dl, b, now_tb); return 0; }
            dl->draining = 1; return -1;
        }
        b->holder_idx = md_dl_select_holder(dl, b, previous + 1, now_tb);
        if (dl->discovery == MD_DISCOVERY_DISABLED && b->holder_idx < 0 && !b->retry_at_tb && b->attempts >= md_dl_max_attempts(dl->inst)
            && b->query_next >= dl->super_count && (b->author_tried || !dl->super_count)) {
            if (b->cache_path[0]) { md_pause(dl, b, now_tb); return 0; }
            b->state = MD_BLK_FAILED;
            DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "%s: block attempts exhausted block=%d attempts=%d", MDL_ID, bi, b->attempts);
            dl->draining = 1; return 0;
        }
        if (b->holder_idx < 0) {
            md_wait_candidate(dl,bi,now_tb);
            return 0;
        }
        int rc = md_dl_request_block(dl, bi);
        if (!rc) return 0;
        temporary = rc == MD_LAUNCH_TRANSIENT;
    }
}

int md_dl_failover_block(struct media_download* dl, int bi, uint64_t now_tb) {
    return md_dl_change_holder(dl, bi, now_tb, 0);
}

static int md_dl_check_author_route(struct media_download* dl, uint64_t now) {
    if (dl->discovery == MD_DISCOVERY_DISABLED || md_dl_author_online(dl)) return 0;
    for (int bi = 0; bi < dl->num_blocks; bi++) {
        struct media_download_block* b = &dl->blocks[bi];
        if (!md_dl_block_inflight(b) || !md_dl_block_from_author(dl, b)) continue;
        md_dl_start_discovery(dl, "author_route_lost");
        if (md_dl_change_holder(dl, bi, now, 1) < 0) return -1;
    }
    return 0;
}

/* Дедлайн QUERY независим от трафика остальных блоков. Все переходы возвращают ошибку владельцу dl. */
int md_dl_check_stall(struct media_download* dl, uint64_t now_tb) {
    if (dl->err) return -1;
    if (dl->preparing || dl->assembling || dl->assembled) return 0;
    if (md_dl_check_author_route(dl, now_tb) < 0) return -1;
    uint64_t stall = md_dl_stall_tb(dl->inst);
    for (int bi = 0; bi < dl->num_blocks; bi++) {
        struct media_download_block* b = &dl->blocks[bi];
        if (b->state == MD_BLK_CONN) {
            if (now_tb >= b->last_progress_tb + stall) {
                md_dl_start_discovery(dl,"connecting");
                if (now_tb >= md_dl_deadline(dl,b)) {
                    DEBUG_WARN(DEBUG_CATEGORY_MEDIA,"%s: %s timeout block=%d",MDL_ID,b->primary.reserving ? "RESERVE" : "CM",bi);
                    if (md_dl_change_holder(dl,bi,now_tb,1) < 0) return -1;
                }
            }
            continue;
        }
        if (b->state != MD_BLK_REQ && b->state != MD_BLK_RECV) continue;
        if (now_tb >= b->last_progress_tb + stall) {
            if (b->bytes_received == b->expected_size && b->expected_size) {
                if (md_dl_change_holder(dl, bi, now_tb, 0) < 0) return -1;
                continue;
            }
            if (!md_ranged(b) || b->num_holders < 2) md_dl_start_discovery(dl, "slow");
        }
        if (now_tb >= md_dl_deadline(dl, b)) {
            DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: stalled %s block=%d prefix=%u idle_ms=%llu", MDL_ID,
                b->state == MD_BLK_REQ ? "first byte" : "stream", bi, b->bytes_received,
                (unsigned long long)((now_tb - b->last_progress_tb) / 10));
            if (md_dl_change_holder(dl, bi, now_tb, 1) < 0) return -1;
        }
    }
    if (dl->discovery == MD_DISCOVERY_DISABLED && dl->query_deadline_tb && now_tb >= dl->query_deadline_tb) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: QUERY timeout peer=%s blocks=%d",
                   MDL_ID, sc_public_key_hex(dl->query_peer, (char[65]){0}), dl->query_count);
        dl->query_deadline_tb = 0; dl->query_count = 0;
    }
    if (md_dl_query_pump(dl, now_tb) < 0) return -1;
    return md_dl_pump(dl);
}

/* Последний обработчик освобождает данные до done_cb. Отмена из progress_cb не уничтожает его аргумент. */
static void md_dl_release_paths(struct media_download* dl) {
    for (int bi = 0; bi < dl->num_blocks; bi++) {
        struct media_download_block* b = &dl->blocks[bi];
        if (b->cache_hold && b->cache_discard) file_io_remove_orphan(b->cache_path);
        media_delivery_release(dl->inst, b->cache_hold); b->cache_hold = NULL;
    }
    media_delivery_release(dl->inst, dl->destination); dl->destination = NULL;
}

static void md_dl_release(struct media_download* dl) {
    if (--dl->refs) return;
    int err = dl->err;
    struct md_download_listener* listeners = dl->listeners;
    md_dl_release_paths(dl);
    u_free(dl->blocks);
    u_free(dl->block_sigs);
    queue_entry_free(dl->entry);
    while (listeners) {
        struct md_download_listener* listener = listeners;
        listeners = listener->next;
        listener->done(listener->arg, listener->cancelled ? -2 : err);
        u_free(listener);
    }
}

static void md_dl_notify_cancelled(struct media_download* dl) {
    if (!dl->active || dl->notifying) return;
    int removed = 0;
    dl->notifying = 1;
    while (dl->active) {
        struct md_download_listener** slot = &dl->listeners;
        while (*slot && !(*slot)->cancelled) slot = &(*slot)->next;
        if (!*slot) break;
        struct md_download_listener* listener = *slot;
        *slot = listener->next;
        removed = 1;
        listener->done(listener->arg, -2);
        u_free(listener);
    }
    dl->notifying = 0;
    if (removed && !dl->listeners) md_dl_finish(dl, -2);
}

/* Завершение снимает активное владение; выполняющийся обработчик может ещё удерживать dl. */

static void md_dl_finish(struct media_download* dl, int err) {
    if (!dl->active) return;
    struct UTUN_INSTANCE* inst = dl->inst;
    struct media_delivery_ctx* md = &inst->md;

    DL_PROFILE(dl, "finish", "rc=%d verified=%d blocks=%d", err, dl->blocks_validated, dl->num_blocks);
    DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "%s: finish media=%02x%02x err=%d validated=%d/%d inflight=%d peers=%d query=%d",
                MDL_ID, dl->media_id[0], dl->media_id[1], err, dl->blocks_validated, dl->num_blocks,
                dl->inflight, dl->num_peers, dl->query_count);
    if (dl->network_start_tb) {
        uint64_t elapsed = dl->last_rx_tb > dl->first_request_tb ? dl->last_rx_tb - dl->first_request_tb : 0;
        uint64_t wait = (dl->first_request_tb ? dl->first_request_tb : get_time_tb()) - dl->network_start_tb;
        /* Один тик = 100 мкс. Биты за микросекунду дают Мбит/с. */
        double mbps = elapsed ? dl->rx_bytes * 8.0 / (elapsed * 100.0) : 0.0;
        DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "%s: download finished group=%llx media=%02x%02x offers=%u blocks=%d/%d result=%d "
            "wait_req_ms=%.1f rx_bytes=%llu req_to_last_ms=%.1f avg_mbps=%.2f max_rx_gap_ms=%.1f", MDL_ID,
            (unsigned long long)dl->group_id, dl->media_id[0], dl->media_id[1], dl->discovery_count, dl->blocks_validated, dl->num_blocks,
            err, wait / 10.0, (unsigned long long)dl->rx_bytes, elapsed / 10.0, mbps,
            dl->max_rx_gap_tb / 10.0);
    }

    md_plan_tick(dl,get_time_tb(),1);
    md_status(dl, 1);
    dl->active = 0; dl->err = err;
    for (int i = 0; i < MD_MAX_PEERS; i++) md_drop_extra(dl, dl->extra+i, 1);
    md_search_expire(dl,0);
    queue_remove_data(md->downloads, dl->entry);
    if (dl->pump_timer) { uasync_call_soon_cancel(inst->ua, dl->pump_timer); dl->pump_timer = NULL; }
    if (dl->watchdog_timer) { uasync_cancel_timeout(inst->ua, dl->watchdog_timer); dl->watchdog_timer = NULL; }
    for (int pi = 0; pi < dl->num_peers; pi++) {
        struct media_download_peer* p = &dl->peers[pi];
        if (!p->cm_handle) continue;
        MD_SEARCH(dl->media_id,-1,"cm_close","peer=%s reason=finish connected=%u",sc_public_key_hex(p->ed,(char[65]){0}),p->connected);
        conn_mgr_close(p->cm_handle);
        p->cm_handle = NULL;
    }
    for (int bi = 0; bi < dl->num_blocks; bi++) {
        struct media_download_block* b = &dl->blocks[bi];
        md_dl_end_attempt(dl, bi, 1);
        if (md_dl_block_inflight(b) && b->holder_idx >= 0) media_download_slot_ready(inst, 0, b->holders[b->holder_idx]);
    }
    if (dl->discovery == MD_DISCOVERY_QUEUED || dl->discovery == MD_DISCOVERY_WAIT) md_discovery_wake(inst, dl->group_id);
    if (!dl->io_jobs) md_dl_release_paths(dl);
    md_dl_release(dl);
}

/* Один таймер обслуживает ближайший дедлайн поиска, блока или задержанного повтора. */
static int md_dl_arm_watchdog(struct media_download* dl) {
    uint64_t now = get_time_tb(), due = now + md_dl_stall_tb(dl->inst);
    if (dl->comparison.trial && dl->comparison.deadline < due) due = dl->comparison.deadline;
    if (dl->search_due && dl->search_due < due) due = dl->search_due;
    if (dl->query_deadline_tb && dl->query_deadline_tb < due) due = dl->query_deadline_tb;
    for (int bi = 0; bi < dl->num_blocks; bi++) {
        struct media_download_block* b = &dl->blocks[bi];
        uint64_t block_due = 0;
        if (b->state == MD_BLK_REQ || b->state == MD_BLK_RECV)
            block_due = md_dl_deadline(dl, b);
        else if (b->state == MD_BLK_CONN) {
            // Сменить подключение можно только после мягкого порога, даже при исчерпанном бюджете ожидания.
            uint64_t earliest = b->last_progress_tb + md_dl_stall_tb(dl->inst);
            block_due = md_dl_deadline(dl,b);
            if (block_due < earliest) block_due = earliest;
        }
        if (block_due && now < b->last_progress_tb + md_dl_stall_tb(dl->inst) &&
            b->last_progress_tb + md_dl_stall_tb(dl->inst) < block_due)
            block_due = b->last_progress_tb + md_dl_stall_tb(dl->inst);
        else if (b->state == MD_BLK_WAIT && b->wait_reason == MD_WAIT_RETRY) block_due = b->retry_at_tb;
        if (block_due && block_due < due) due = block_due;
    }
    if (dl->watchdog_timer) uasync_cancel_timeout(dl->inst->ua, dl->watchdog_timer);
    dl->watchdog_timer = uasync_set_timeout(dl->inst->ua, due > now ? (int)(due - now) : 1,
                                           dl, md_dl_watchdog_cb, "md_dl_wd");
    if (dl->watchdog_timer) return 0;
    DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "%s: cannot arm download watchdog", MDL_ID); return -1;
}

static void md_dl_watchdog_cb(void* arg) {
    struct media_download* dl = arg;
    dl->watchdog_timer = NULL;
    if (!dl->active) return;
    if (md_dl_check_stall(dl, get_time_tb()) < 0 || md_dl_arm_watchdog(dl) < 0) md_dl_finish(dl, -1);
}

/* CM может уведомить внутри open. Записываем событие и обрабатываем после возврата open,
 * когда handle уже опубликован; callbacks не создают новые peer-слоты. */
void md_dl_conn_cb(struct CONN_MGR_HANDLE* h, const uint8_t ed[32], uint64_t group_id,
                   enum conn_mgr_event event, void* arg) {
    struct media_download* dl = arg;
    if (!dl || !dl->active || dl->assembled) return;
    struct media_download_peer* p = NULL;
    for (int pi = 0; pi < dl->num_peers; pi++) {
        if (dl->peers[pi].cm_handle == h) { p = &dl->peers[pi]; break; }
    }
    if (!p || group_id != dl->group_id || !h || p->cm_handle != h || memcmp(p->ed, ed, 32)) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: stale CM event peer=%s handle=%p",
                   MDL_ID, sc_public_key_hex(ed, (char[65]){0}), (void*)h); return;
    }
    MD_SEARCH(dl->media_id,-1,"cm_event","peer=%s event_code=%d",sc_public_key_hex(ed,(char[65]){0}),event);
    p->pending_event = (uint8_t)event + 1;
    if (event != CONN_EVENT_UP) {
        p->cm_handle = NULL; p->connected = 0;
        conn_mgr_close(h); // Сразу отменить отложенный UP, до любого следующего uasync callback.
    }
    if (!dl->pump_timer) dl->pump_timer = uasync_call_soon(dl->inst->ua, dl, md_dl_pump_cb);
    if (!dl->pump_timer) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "%s: cannot defer CM event", MDL_ID); dl->err = -1;
    }
}

/* Все CM-переходы завершаются до нового QUERY/pump и освобождения владельца. */
static void md_dl_pump_cb(void* arg) {
    struct media_download* dl = arg;
    dl->pump_timer = NULL;
    if (!topo_group_chat_key_allowed(dl->inst, dl->group_id, dl->inst->my_ed25519_pubkey)) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: download membership revoked group=%llx", MDL_ID, (unsigned long long)dl->group_id);
        md_dl_finish(dl, -3); return;
    }
    if (dl->preparing || dl->assembling) return;
    dl->refs++;
    for (int bi = 0; dl->active && bi < dl->num_blocks; bi++) if (dl->blocks[bi].verify_pending) {
        dl->blocks[bi].verify_pending = 0; md_dl_verify(dl, bi);
    }
    if (!dl->active || dl->assembling) { md_dl_release(dl); return; }
    if (dl->discovery == MD_DISCOVERY_QUEUED) md_discovery_flush(dl);
    int failed = dl->err != 0;
    for (int pi = 0; pi < dl->num_peers; pi++) {
        struct media_download_peer* p = &dl->peers[pi];
        if (!p->pending_event) continue;
        int event = p->pending_event - 1; p->pending_event = 0;
        uint8_t peer[32]; memcpy(peer, p->ed, sizeof(peer));
        p->connected = event == CONN_EVENT_UP;
        if (p->connected) {
            for (int i = 0; i < MD_MAX_PEERS; i++) {
                struct md_pull* w = dl->extra+i;
                if (w->started && w->connecting && !memcmp(dl->blocks[w->block].holders[w->holder],peer,32)
                    && md_confirm_window(dl,w)) md_drop_extra(dl,w,1);
            }
        } else {
            for (int i = 0; i < MD_MAX_PEERS; i++) {
                struct md_pull* w = dl->extra+i;
                if (w->started && !memcmp(dl->blocks[w->block].holders[w->holder],peer,32)) md_drop_extra(dl,w,1);
            }
            for (int bi = 0; bi < dl->num_blocks; bi++) {
                struct media_download_block* b = dl->blocks+bi;
                for (int j = 0; j < b->num_holders; j++) if (!memcmp(b->holders[j],peer,32)) {
                    b->candidates[j].until = 0;
                    if (b->holder_idx != j) b->holder_retry[j] = get_time_tb()+md_dl_stall_tb(dl->inst);
                }
            }
            struct CONN_MGR_HANDLE* h = p->cm_handle; p->cm_handle = NULL;
            conn_mgr_close(h);
            DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: CM unavailable peer=%s event=%d", MDL_ID, sc_public_key_hex(peer, (char[65]){0}), event);
        }
        for (int bi = 0; bi < dl->num_blocks; bi++) {
            struct media_download_block* b = &dl->blocks[bi];
            if (!md_dl_block_inflight(b) || b->holder_idx < 0 || b->holder_idx >= b->num_holders
                || memcmp(b->holders[b->holder_idx], peer, 32)) continue;
            if (event != CONN_EVENT_UP) {
                if (md_dl_change_holder(dl, bi, get_time_tb(), 1) < 0) failed = 1;
            } else if (b->state == MD_BLK_CONN && b->primary.connecting) {
                if (md_confirm_window(dl,&b->primary) < 0
                    && md_dl_change_holder(dl, bi, get_time_tb(), 1) < 0) failed = 1;
            }
        }
    }
    uint64_t now = get_time_tb();
    if (failed || md_dl_check_author_route(dl, now) < 0 || md_dl_query_pump(dl, now) < 0 || md_dl_pump(dl) < 0 || md_dl_arm_watchdog(dl) < 0)
        md_dl_finish(dl, -1);
    md_dl_release(dl);
}

/* ── сбор суперузлов ── */

/* Только суперузлы запрошенной CHAT-группы; автор всегда имеет отдельное последнее место. */
static int md_dl_collect_supernodes(struct UTUN_INSTANCE* inst, struct media_download* dl) {
    dl->super_count = 0;
    struct TOPO_GROUP* g = inst->topo_groups ? topo_groups_find(inst->topo_groups, dl->group_id) : NULL;
    int rw = db_async_can_write(inst->db_worker);
    int has_super = 0;
    if (g && g->group_type == TOPO_GROUP_TYPE_CHAT && !g->stopping && g->channel_id[0] && rw) {
        size_t cursor = 0; uint8_t ed[32];
        while (dl->super_count < 9 && group_policy_role_key_next(inst, g->channel_id, GROUP_MEMBER_SUPERNODE, &cursor, ed)) {
            has_super = 1;
            if (memcmp(ed, inst->my_ed25519_pubkey, 32) && memcmp(ed, dl->author_pubkey, 32))
                memcpy(dl->super_nodes[dl->super_count++], ed, sizeof(ed));
        }
    } else if (g && g->group_type == TOPO_GROUP_TYPE_CHAT && !g->stopping && g->channel_id[0] && inst->topo_sqlite_db && !rw) {
        char sql[384];
        snprintf(sql, sizeof(sql), "SELECT ed25519_pubkey FROM peers_%s WHERE record_state=0 AND source=0 AND admitted=1"
            " AND identity_verified=1 AND deleted=0 AND json_valid(adm_tags)"
            " AND json_extract(adm_tags,'$.supernode')='yes' ORDER BY ed25519_pubkey", g->channel_id);
        sqlite3_stmt* st = NULL;
        int rc = sqlite3_prepare_v2(inst->topo_sqlite_db, sql, -1, &st, NULL);
        if (rc == SQLITE_OK) {
            while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
                const uint8_t* ed = sqlite3_column_blob(st, 0);
                if (!ed || sqlite3_column_bytes(st, 0) != 32) continue;
                has_super = 1;
                if (dl->super_count < 9 && memcmp(ed, inst->my_ed25519_pubkey, 32) && memcmp(ed, dl->author_pubkey, 32))
                    memcpy(dl->super_nodes[dl->super_count++], ed, 32);
            }
            int final_rc = sqlite3_finalize(st);
            if (rc != SQLITE_DONE || final_rc != SQLITE_OK)
                DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "%s: source list failed rc=%d finalize=%d", MDL_ID, rc, final_rc);
        } else DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "%s: source list prepare: %s", MDL_ID, sqlite3_errmsg(inst->topo_sqlite_db));
    }
    if (!has_super) return 0;
    // Разные получатели начинают обход с разных суперузлов. Автор всегда последний.
    if (dl->super_count > 1 && dl->peer_limit > 1 && md_ranged(dl->blocks)) {
        uint8_t order[9][32];
        unsigned first = (inst->my_ed25519_pubkey[1] ^ dl->media_id[0]) % dl->super_count;
        for (int i = 0; i < dl->super_count; i++)
            memcpy(order[i],dl->super_nodes[(first+i)%dl->super_count],32);
        memcpy(dl->super_nodes,order,32*dl->super_count);
    }
    if (memcmp(dl->author_pubkey, inst->my_ed25519_pubkey, 32))
        memcpy(dl->super_nodes[dl->super_count++], dl->author_pubkey, 32);
    if (dl->super_count) memcpy(dl->announce_peer, dl->super_nodes[0], 32);
    DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "%s: lookup sources=%d group=%016llx", MDL_ID, dl->super_count,
                (unsigned long long)dl->group_id);
    return 1;
}

static int md_dl_discovery_pump(struct media_download* dl, uint64_t now) {
    if (dl->discovery == MD_DISCOVERY_WAIT && now >= dl->query_deadline_tb) {
        dl->discovery = MD_DISCOVERY_CLOSED;
        dl->query_deadline_tb = 0;
        md_discovery_wake(dl->inst, dl->group_id);
        DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "%s: discovery window closed group=%llx media=%02x%02x offers=%u",
            MDL_ID, (unsigned long long)dl->group_id, dl->media_id[0], dl->media_id[1], dl->discovery_count);
    }
    if (dl->discovery != MD_DISCOVERY_CLOSED) return 0;
    for (int bi = 0; bi < dl->num_blocks; bi++) {
        struct media_download_block* b = &dl->blocks[bi];
        if (b->waiting_until || b->writes || b->state == MD_BLK_DONE || b->state == MD_BLK_VERIFY || md_dl_block_inflight(b) || b->holder_idx >= 0 ||
            md_dl_select_holder(dl, b, bi, now) >= 0 || b->retry_at_tb) continue;
        if (b->cache_path[0]) { md_pause(dl, b, now); continue; }
        DL_PROFILE(dl, "exhausted", "b=%d offers=%u attempts=%d inflight=%d", bi, dl->discovery_count, b->attempts, dl->inflight);
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "%s: discovery holders exhausted group=%llx media=%02x%02x block=%d offers=%u attempts=%d",
            MDL_ID, (unsigned long long)dl->group_id, dl->media_id[0], dl->media_id[1], bi, dl->discovery_count, b->attempts);
        b->state = MD_BLK_FAILED; dl->draining = 1; return -1;
    }
    return 0;
}

/* Один запрос в полёте. У каждого блока свой курсор источников, продвигаемый до отправки:
 * потеря/ошибка ответа не повторяет источник бесконечно и не затрагивает другие пачки. */
static int md_dl_query_pump(struct media_download* dl, uint64_t now_tb) {
    if (dl->draining || dl->preparing || dl->assembling || dl->discovery != MD_DISCOVERY_DISABLED || dl->query_deadline_tb) return 0;
    for (;;) {
        int source = -1;
        dl->query_count = 0;
        for (int bi = 0; bi < dl->num_blocks; bi++) {
            struct media_download_block* b = &dl->blocks[bi];
            if (md_managed(dl) && md_ranged(b)) continue;
            if (b->waiting_until || b->writes || b->state == MD_BLK_DONE || b->state == MD_BLK_VERIFY || md_dl_block_inflight(b)) continue;
            if (b->state == MD_BLK_FAILED) return -1;
            if ((!md_ranged(b) || b->query_next || !dl->super_count) &&
                (b->holder_idx >= 0 || md_dl_select_holder(dl, b, bi, now_tb) >= 0)) continue;
            if (md_ranged(b) && b->num_holders) {
                // Проверяем полученные адреса до обращения к следующему каталогу.
                if (b->query_next && b->num_holders > 1 && !b->search_step && !b->failed_holders) continue;
                if (b->query_next < dl->super_count && !memcmp(dl->super_nodes[b->query_next],dl->author_pubkey,32))
                    b->query_next = dl->super_count;
            }
            if (b->query_next >= dl->super_count) {
                if (!b->author_tried && memcmp(dl->author_pubkey, (const uint8_t[32]){0}, 32) &&
                    memcmp(dl->author_pubkey, dl->inst->my_ed25519_pubkey, 32)) {
                    md_candidate_seen(dl,bi,dl->author_pubkey,"author",NULL,NULL,0,0); b->author_tried = 1;
                    if (md_dl_select_holder(dl, b, bi, now_tb) >= 0) continue;
                }
                if (b->retry_at_tb) continue;
                if (b->cache_path[0]) {
                    dl->discovery = MD_DISCOVERY_AUTHOR;
                    md_dl_start_discovery(dl, "holders_exhausted");
                    return 0;
                }
                DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "%s: holders exhausted block=%d attempts=%d sources=%d",
                            MDL_ID, bi, b->attempts, dl->super_count);
                b->state = MD_BLK_FAILED; dl->draining = 1; return 0;
            }
            if (source < 0) source = b->query_next;
            if (b->query_next == source && dl->query_count < MEDIA_QUERY_MAX_BLOCKS)
                dl->query_blocks[dl->query_count++] = bi;
        }
        if (!dl->query_count) return 0;
        if (media_index_generate_uuid(dl->query_id)) {
            DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "%s: QUERY UUID failed", MDL_ID); return -1;
        }
        memcpy(dl->query_peer, dl->super_nodes[source], sizeof(dl->query_peer));
        uint8_t packet[MEDIA_QUERY_HDR_SIZE + MEDIA_QUERY_MAX_BLOCKS * 16] = {0};
        struct media_pkt_query* q = (struct media_pkt_query*)packet;
        q->subcmd = MEDIA_SUBCMD_QUERY; q->num_blocks = (uint16_t)dl->query_count;
        memcpy(q->media_id, dl->media_id, 16); memcpy(q->request_id, dl->query_id, 16);
        for (int i = 0; i < dl->query_count; i++) {
            struct media_download_block* b = &dl->blocks[dl->query_blocks[i]];
            if (md_ranged(b) && dl->peer_limit > 1 && memcmp(dl->query_peer,dl->author_pubkey,32)) q->seek |= 1u<<i;
            memcpy(packet + MEDIA_QUERY_HDR_SIZE + i * 16, b->block_id, 16);
            MD_SEARCH(dl->media_id,dl->query_blocks[i],"catalog_request","id=%s peer=%s index=%d",
                      PROFILE_UUID(dl->query_id),sc_public_key_hex(dl->query_peer,(char[65]){0}),source);
            b->query_next++; b->wait_reason = MD_WAIT_SEARCH; b->state = MD_BLK_WAIT;
        }
        uint64_t timeout = dl->inst->md.query_timeout_tb > 0 ? dl->inst->md.query_timeout_tb : MEDIA_QUERY_TIMEOUT_TB;
        dl->query_deadline_tb = now_tb + timeout;
        DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "%s: QUERY peer=%s source=%d blocks=%d id=%02x%02x deadline=%llu",
                    MDL_ID, sc_public_key_hex(dl->query_peer, (char[65]){0}), source, dl->query_count, dl->query_id[0], dl->query_id[1],
                    (unsigned long long)dl->query_deadline_tb);
        if (!md_send_key(dl->inst, dl->group_id, dl->query_peer, packet, MEDIA_QUERY_HDR_SIZE + (size_t)q->num_blocks * 16, 1))
            return 0;
        dl->query_deadline_tb = 0; // Отказ отправки: следующий источник той же пачки.
    }
}

/* Проверить весь ответ до любых изменений. Связь с запросом не зависит от совпадений block_id в других загрузках. */
void media_download_handle_query_resp(struct UTUN_INSTANCE* inst, uint64_t group_id, const uint8_t from_ed[32],
                                      const uint8_t* data, size_t len) {
    if (!inst || !data || len < MEDIA_QUERY_RESP_HDR_SIZE) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: short QUERY_RESP bytes=%zu", MDL_ID, len); return;
    }
    const struct media_pkt_query_resp* r = (const struct media_pkt_query_resp*)data;
    if (r->num_blocks > MEDIA_QUERY_MAX_BLOCKS || r->status > MEDIA_QUERY_DB_ERROR
        || (r->status != MEDIA_QUERY_OK && r->num_blocks != 0)
        || len != MEDIA_QUERY_RESP_HDR_SIZE + (size_t)r->num_blocks * sizeof(struct media_pkt_query_resp_entry)) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: invalid QUERY_RESP status=%u blocks=%u bytes=%zu",
                   MDL_ID, r->status, r->num_blocks, len); return;
    }
    struct media_download* dl = md_dl_find(inst, group_id, r->media_id);
    if (!dl || !dl->active || dl->discovery != MD_DISCOVERY_DISABLED || !dl->query_deadline_tb || get_time_tb() >= dl->query_deadline_tb
        || group_id != dl->group_id || memcmp(from_ed, dl->query_peer, sizeof(dl->query_peer))
        || memcmp(r->request_id, dl->query_id, 16)) {
        DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "%s: stale/unexpected QUERY_RESP peer=%s group=%016llx",
                    MDL_ID, sc_public_key_hex(from_ed, (char[65]){0}), (unsigned long long)group_id); return;
    }
    const struct media_pkt_query_resp_entry* entries = (const struct media_pkt_query_resp_entry*)(data + MEDIA_QUERY_RESP_HDR_SIZE);
    if (r->status == MEDIA_QUERY_OK) {
        if (r->num_blocks != dl->query_count) {
            DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: QUERY_RESP incomplete blocks=%u expected=%d", MDL_ID, r->num_blocks, dl->query_count);
            return;
        }
        for (int i = 0; i < dl->query_count; i++) {
            const struct media_pkt_query_resp_entry* e = &entries[i];
            if (memcmp(e->block_id, dl->blocks[dl->query_blocks[i]].block_id, 16) || e->num_holders > MEDIA_QUERY_MAX_HOLDERS ||
                (e->hints >> e->num_holders) || (e->hints && !md_ranged(dl->blocks+dl->query_blocks[i])))
                goto invalid;
            for (int h = 0; h < MEDIA_QUERY_MAX_HOLDERS; h++) {
                const uint8_t* holder = e->holders[h];
                int empty = !memcmp(holder, (const uint8_t[32]){0}, 32);
                if (h >= e->num_holders) { if (!empty || e->lanes[h]) goto invalid; continue; }
                uint8_t x[32];
                if (empty || !memcmp(holder, inst->my_ed25519_pubkey, 32) || sc_identity_public_x("media QUERY holder", holder, x) != SC_OK)
                    goto invalid;
                for (int prev = 0; prev < h; prev++) if (!memcmp(holder, e->holders[prev], 32)) goto invalid;
            }
        }
        for (int i = 0; i < dl->query_count; i++) {
            struct media_download_block* b = &dl->blocks[dl->query_blocks[i]];
            if (b->state == MD_BLK_DONE || (!md_ranged(b) && md_dl_block_inflight(b))) continue;
            MD_SEARCH(dl->media_id,dl->query_blocks[i],"catalog_reply","id=%s peer=%s count=%u",
                      PROFILE_UUID(dl->query_id),sc_public_key_hex(from_ed,(char[65]){0}),entries[i].num_holders);
            for (int h = 0; h < entries[i].num_holders; h++) {
                int hint = (entries[i].hints >> h) & 1;
                md_candidate_seen(dl,dl->query_blocks[i],entries[i].holders[h],"catalog",from_ed,dl->query_id,hint,entries[i].lanes[h]);
            }
            if (b->author_after > dl->network_start_tb && !b->attempts && b->query_next == 1) {
                if (b->num_holders > 1) b->author_after += 5000+40*inst->my_ed25519_pubkey[3];
                else if (entries[i].num_holders || dl->super_count <= 2) b->author_after = get_time_tb();
                MD_SEARCH(dl->media_id,dl->query_blocks[i],"bootstrap","hints=%u holders=%d author_delay_ms=%llu",
                          entries[i].hints,b->num_holders,(unsigned long long)(b->author_after ? (b->author_after-dl->network_start_tb)/10 : 0));
            }
        }
    } else DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: QUERY_RESP database error peer=%s", MDL_ID, sc_public_key_hex(from_ed, (char[65]){0}));
    DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "%s: QUERY_RESP accepted blocks=%u status=%u", MDL_ID, r->num_blocks, r->status);
    dl->query_deadline_tb = 0; dl->query_count = 0;
    if (md_dl_query_pump(dl, get_time_tb()) < 0 || md_dl_pump(dl) < 0 || md_dl_arm_watchdog(dl) < 0)
        md_dl_finish(dl, -1);
    return;
invalid:
    DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: QUERY_RESP invalid block/holder list", MDL_ID);
}

void media_download_handle_discovery_offer(struct UTUN_INSTANCE* inst, uint64_t group_id, const uint8_t from_ed[32],
    const uint8_t* data, size_t len) {
    if (!inst || !from_ed || !data || len != sizeof(struct media_pkt_discovery_offer)) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: invalid discovery offer bytes=%zu", MDL_ID, len); return;
    }
    const struct media_pkt_discovery_offer* offer = (const void*)data;
    if (!memcmp(from_ed, inst->my_ed25519_pubkey, 32) || !topo_group_chat_key_allowed(inst, group_id, from_ed)) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: discovery offer denied group=%llx holder=%s",
            MDL_ID, (unsigned long long)group_id, sc_public_key_hex(from_ed, (char[65]){0})); return;
    }
    uint64_t now = get_time_tb();
    unsigned accepted = 0, count = 0;
    for (struct ll_entry* e = inst->md.downloads ? inst->md.downloads->head : NULL; e; e = e->next) {
        struct media_download* dl = (void*)e->data;
        if (dl->group_id != group_id || dl->discovery != MD_DISCOVERY_WAIT || dl->assembled || dl->assembling ||
            now >= dl->query_deadline_tb || memcmp(offer->request_id, dl->query_id, 16)) continue;
        if (!count) {
            count = dl->discovery_files;
            for (unsigned i = count; i < sizeof(offer->available) * 8; i++) {
                if (offer->available[i / 8] & (1u << (i % 8))) {
                    DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: invalid discovery mask bit=%u files=%u", MDL_ID, i, count);
                    return;
                }
            }
        }
        unsigned index = dl->discovery_index;
        if (!(offer->available[index / 8] & (1u << (index % 8))) || dl->discovery_count == MEDIA_QUERY_MAX_HOLDERS) continue;
        unsigned n = 0;
        while (n < dl->discovery_count && memcmp(dl->discovery_holders[n], from_ed, 32)) n++;
        if (n != dl->discovery_count) continue;
        memcpy(dl->discovery_holders[dl->discovery_count++], from_ed, 32);
        DL_PROFILE(dl, "offer", "peer=%.8s offers=%u", sc_public_key_hex(from_ed, (char[65]){0}), dl->discovery_count);
        for (int bi = 0; bi < dl->num_blocks; bi++)
            if (dl->blocks[bi].state != MD_BLK_DONE) md_candidate_seen(dl,bi,from_ed,"discovery",NULL,NULL,0,0);
        /* Сначала разложить весь ответ. Синхронный pump может вызвать done и удалить соседние загрузки. */
        if (md_dl_schedule_pump(dl)) dl->err = -1;
        accepted++;
    }
    DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "%s: discovery offer group=%llx request=%02x%02x peer=%.8s accepted=%u files=%u",
        MDL_ID, (unsigned long long)group_id, offer->request_id[0], offer->request_id[1],
        sc_public_key_hex(from_ed, (char[65]){0}), accepted, count);
    if (accepted) md_discovery_wake(inst, group_id);
}

/* Проверяем всю принадлежность попытки до доступа к файлу/таймерам. chunk задаёт индекс O(1). */
static struct media_download* md_dl_match(struct UTUN_INSTANCE* inst, uint64_t group, const uint8_t peer[32],
    const uint8_t media_id[16], const uint8_t block_id[16], const uint8_t transfer_id[16], uint32_t chunk) {
    struct media_download* dl = md_dl_find(inst, group, media_id);
    if (dl && dl->active && dl->group_id == group && chunk < (uint32_t)dl->num_blocks) {
        struct media_download_block* b = &dl->blocks[chunk];
        if (md_dl_block_inflight(b) && b->holder_idx >= 0
            && b->holder_idx < b->num_holders && !memcmp(b->holders[b->holder_idx], peer, 32)
            && !memcmp(b->block_id, block_id, 16) && !memcmp(b->transfer_id, transfer_id, 16)) return dl;
    }
    DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "%s: stale block packet group=%016llx peer=%s chunk=%u attempt=%02x%02x",
                MDL_ID, (unsigned long long)group, sc_public_key_hex(peer, (char[65]){0}), chunk, transfer_id[0], transfer_id[1]);
    return NULL;
}

static void md_dl_reject_block(struct media_download* dl, int bi) {
    if (md_dl_failover_block(dl, bi, get_time_tb()) < 0 || md_dl_query_pump(dl, get_time_tb()) < 0
        || md_dl_pump(dl) < 0 || md_dl_arm_watchdog(dl) < 0) md_dl_finish(dl, -1);
}

static struct md_pull* md_match_extra(struct media_download* dl, const uint8_t peer[32], unsigned bi,
                                     const uint8_t block[16], const uint8_t id[16]) {
    if (!dl || !dl->active || bi >= (unsigned)dl->num_blocks || memcmp(dl->blocks[bi].block_id, block, 16)) return NULL;
    for (unsigned i = 0; i < MD_MAX_PEERS; i++) {
        struct md_pull* w = dl->extra+i;
        if (w->started && w->block == (int)bi && !memcmp(w->id,id,16) && !memcmp(dl->blocks[bi].holders[w->holder],peer,32)) return w;
    }
    return NULL;
}

void media_download_granted(struct UTUN_INSTANCE* inst, uint64_t group, const uint8_t peer[32], const struct media_pkt_block_req* grant) {
    struct media_download* dl = md_dl_find(inst,group,grant->media_id);
    unsigned bi = grant->chunk;
    if (!dl || !dl->active || dl->draining || bi >= (unsigned)dl->num_blocks) return;
    struct media_download_block* b = dl->blocks+bi;
    struct md_pull* w = md_match_extra(dl,peer,bi,grant->block_id,grant->transfer_id);
    if (!w) {
        if (!md_dl_match(inst,group,peer,grant->media_id,grant->block_id,grant->transfer_id,bi)) return;
        w = &b->primary;
    }
    if (!w->reserving) return;
    struct media_pkt_block_req expected = w->reserve;
    expected.subcmd = MEDIA_SUBCMD_GRANTED;
    memcpy(expected.slot,grant->slot,16);
    expected.lanes &= grant->lanes;
    if (memcmp(&expected,grant,sizeof(expected)) || !memcmp(grant->slot,(uint8_t[16]){0},16) ||
        !!grant->lanes != !!w->reserve.lanes ||
        (w->reserve.negotiate == MEDIA_GRANT_EXACT && grant->lanes != w->reserve.lanes) ||
        !topo_group_chat_key_allowed(inst,group,peer)) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA,"invalid GRANTED id=%s",PROFILE_UUID(w->id));
        return;
    }
    uint64_t now = get_time_tb();
    MD_SEARCH(dl->media_id,bi,"granted","id=%s peer=%s mask=%u elapsed_ms=%llu",PROFILE_UUID(w->id),
              sc_public_key_hex(peer,(char[65]){0}),grant->lanes,(unsigned long long)((now-w->progress)/10));
    if (grant->lanes) w->lanes &= grant->lanes & md_missing(b);
    if (grant->lanes && !w->lanes) {
        md_trim(dl,w,0);
        if (md_dl_schedule_pump(dl)) md_dl_finish(dl,-1);
        return;
    }
    w->reserving = 0; w->connecting = 1;
    memcpy(w->slot,grant->slot,16);
    w->progress = now;
    if (w == &b->primary) b->last_progress_tb = now;
    struct media_download_peer* p = md_dl_get_peer(dl,peer,w->priority);
    int rc = p ? md_connect(dl,p,bi) : -1;
    if (rc < 0 || (rc > 0 && md_confirm_window(dl,w))) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA,"media cannot confirm reservation id=%s",PROFILE_UUID(w->id));
        if (w == &b->primary) { md_dl_reject_block(dl,bi); return; }
        md_drop_extra(dl,w,1);
    } else if (dl->plan_session) md_plan_resume(&inst->md,group,dl->media_id,bi);
    if (md_dl_schedule_pump(dl)) md_dl_finish(dl,-1);
}

/* Приглашение содержит UUID B → C. Принимаем его только от автора A
 * текущего вложения и только для всё ещё открытого входа от другого узла. */
/* Назначение живёт вместе с однополосным входом от автора. Повтор RESERVE
 * обслуживает уже созданный слот, создать другой слот этим UUID нельзя. */
int media_download_seed_granted(struct media_block_source* source, const uint8_t peer[32], const struct media_pkt_block_req* req) {
    struct media_download* dl = source ? md_producer(source) : NULL;
    if (!dl || req->seed_move || req->check || req->chunk != source->chunk || md_lane_count(req->lanes) != 1) return 0;
    for (int i = 0; i < MD_MAX_PEERS; i++) {
        struct md_pull* w = dl->extra+i;
        const struct media_pkt_seed_link* link = &w->link;
        if (!w->started || !w->seed_move || w->block != (int)req->chunk || w->lanes != req->lanes ||
            link->request.subcmd != MEDIA_SUBCMD_SEED_READY || get_time_tb() >= w->link_until ||
            memcmp(req->transfer_id,link->request.transfer_id,16) || memcmp(peer,link->peer,32)) continue;
        w->link_until = 0;
        MD_EVENT(req->transfer_id,"seed_grant","mask=%u active=%u limit=%u",req->lanes,dl->inst->md.tx.used_slots,dl->inst->md.tx.limit);
        return 1;
    }
    return 0;
}

void media_download_seed_link(struct UTUN_INSTANCE* inst, uint64_t group, const uint8_t peer[32],
                              const struct media_pkt_seed_link* link) {
    const struct media_pkt_cancel* q = &link->request;
    struct media_download* dl = md_dl_find(inst,group,q->media_id);
    if (!dl || !dl->active || dl->draining || q->chunk >= (unsigned)dl->num_blocks) return;
    struct media_download_block* b = dl->blocks+q->chunk;
    int author = !memcmp(peer,dl->author_pubkey,32);
    int prepare = q->subcmd == MEDIA_SUBCMD_SEED_PREPARE;
    unsigned lane = 0;
    while (lane < MEDIA_LANES && q->lanes != (1u<<lane)) lane++;
    if (lane == MEDIA_LANES || memcmp(q->block_id,b->block_id,16) || link->frontier >= md_lane_size(b->expected_size,lane) ||
        link->frontier % MEDIA_PIECE_BYTES || !memcmp(q->transfer_id,(uint8_t[16]){0},16) ||
        !memcmp(link->peer,inst->my_ed25519_pubkey,32) || !memcmp(link->peer,dl->author_pubkey,32) ||
        (!author && (q->subcmd != MEDIA_SUBCMD_SEED_READY || memcmp(link->peer,peer,32)))) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA,"swarm invalid seed link cmd=%u block=%u mask=%u",q->subcmd,q->chunk,q->lanes);
        return;
    }
    struct md_pull* current = NULL;
    for (int k = -1; k < MD_MAX_PEERS; k++) {
        struct md_pull* w = k < 0 ? &b->primary : dl->extra+k;
        if (!w->started || w->block != (int)q->chunk || !(w->lanes & q->lanes)) continue;
        if (!memcmp(w->id,prepare ? link->incoming : link->previous,16) &&
            !memcmp(b->holders[w->holder],dl->author_pubkey,32)) current = w;
    }
    int late = !current && !prepare && get_time_tb() < b->closed_until && (b->closed_lanes & q->lanes) &&
               !memcmp(b->closed_seed,link->previous,16) && (md_free_lanes(dl,q->chunk) & q->lanes);
    if ((!late && (!current || md_pending(current))) || !b->source || b->received.bytes[lane] > link->frontier) {
        MD_EVENT(q->transfer_id,"seed_skip","mask=%u reason=%s author=%d received=%u frontier=%u",q->lanes,
                 !current ? "replaced" : b->received.bytes[lane] > link->frontier ? "advanced" : "inactive",author,
                 b->received.bytes[lane],link->frontier);
        return;
    }
    if (prepare) {
        if (!current->seed_move || current->lanes != q->lanes || current->link.request.subcmd ||
            !topo_group_chat_key_allowed(inst,group,link->peer)) {
            MD_EVENT(q->transfer_id,"seed_skip","mask=%u reason=invalid_or_duplicate_prepare",q->lanes);
            return;
        }
        current->link = *link;
        MD_EVENT(q->transfer_id,"seed_prepare","previous_id=%s mask=%u frontier=%u",PROFILE_UUID(link->previous),q->lanes,link->frontier);
        return;
    }

    /* Только автор вправе снять прежнее назначение. Если READY пришёл раньше,
     * старый вход сохраняем до полезной части или явного COMMIT. */
    const char* decision = "no_candidate";
    int h = md_candidate_seen(dl,q->chunk,link->peer,"continuation",peer,q->transfer_id,1,q->lanes);
    unsigned mask = h < 0 ? 0 : md_attach(dl,q->chunk,h,get_time_tb(),0,link,&decision);
    MD_EVENT(q->transfer_id,"seed_offer","previous_id=%s mask=%u author=%d late=%d decision=%s selected=%u from=%u",
             PROFILE_UUID(link->previous),q->lanes,author,late,decision,mask,b->received.bytes[lane]);
    if (author || late) {
        b->released |= q->lanes;
        b->checked = b->search_at = b->search_step = 0;
        if (current) {
            b->candidates[current->holder].until = 0;
            md_trim(dl,current,q->lanes);
        }
        if (!memcmp(b->closed_seed,link->previous,16)) b->closed_lanes &= ~q->lanes;
    }
    if (md_dl_schedule_pump(dl)) md_dl_finish(dl,-1);
}

void media_download_seed_help(struct UTUN_INSTANCE* inst, uint64_t group, const uint8_t peer[32], const struct media_pkt_cancel* msg) {
    struct media_download* dl = md_dl_find(inst,group,msg->media_id);
    if (!dl || !dl->active || dl->draining || msg->chunk >= (unsigned)dl->num_blocks) return;
    if (md_lane_count(msg->lanes) != 1 || memcmp(peer,dl->author_pubkey,32) || !topo_group_chat_key_allowed(inst,group,peer)) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA,"swarm invalid seed invitation block=%u mask=%u",msg->chunk,msg->lanes);
        return;
    }
    struct media_download_block* b = dl->blocks+msg->chunk;
    if (!b->source || memcmp(b->block_id,msg->block_id,16)) return;
    for (int k = -1; k < MD_MAX_PEERS; k++) {
        struct md_pull* w = k < 0 ? &b->primary : dl->extra+k;
        if (!w->started || w->block != (int)msg->chunk || memcmp(w->id,msg->transfer_id,16) ||
            !(w->lanes & md_missing(b) & msg->lanes) || !memcmp(peer,b->holders[w->holder],32)) continue;
        w->invited |= msg->lanes;
        md_seed_probe(dl,w,get_time_tb());
        if (md_dl_schedule_pump(dl)) md_dl_finish(dl,-1);
        return;
    }
    MD_SEARCH(dl->media_id,msg->chunk,"seed_check","id=%s mask=%u decision=stale",PROFILE_UUID(msg->transfer_id),msg->lanes);
}

static void md_window_done(struct media_download* dl, struct md_pull* w, int bad) {
    int bi = w->block;
    struct media_download_block* b = dl->blocks+bi;
    int h = w->holder;
    uint64_t now = get_time_tb();
    int gap = bad == MEDIA_BLOCK_GAP;
    unsigned preferred = gap ? md_ready_mask(b,h) & (md_free_lanes(dl,bi) | w->lanes) : 0;
    if (gap) {
        if (!preferred) b->holder_retry[h] = now + md_dl_stall_tb(dl->inst)/2;
        DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "swarm missing range block=%d peer=%d at=%u next_piece=%u", bi, h, w->pos, preferred);
    } else if (bad) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "swarm range interrupted block=%d peer=%d bytes=%u mask=%02x",bi,h,w->pos,w->lanes);
        b->holder_retry[h] = now + md_dl_stall_tb(dl->inst);
        if (!w->pos && ++b->timeouts[h] >= md_dl_max_attempts(dl->inst))
            b->failed_holders |= UINT64_C(1)<<h;
    } else {
        unsigned long long dt = now > w->started ? now-w->started : 1;
        uint64_t rate = (w->pos)*10000ULL/dt;
        if (rate > UINT32_MAX) rate = UINT32_MAX;
        b->rates[h] = (uint32_t)(b->rates[h] ? (b->rates[h]*3ULL+rate)/4 : rate);
        DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA,"swarm range done block=%d peer=%d end=%u rate=%u",bi,h,w->pos,b->rates[h]);
    }
    if (bad && !w->pos && !preferred) {
        if (b->probes < 12) b->probes++;
        if (b->probes == 3 && md_dl_author_online(dl)) {
            md_candidate_seen(dl,bi,dl->author_pubkey,"author",NULL,NULL,0,0);
            DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "swarm try author after unsuccessful hints block=%d", bi);
        }
        if (b->probes == 12) {
            if (!md_dl_author_online(dl)) md_dl_start_discovery(dl, "range_probes");
            for (int i = 0; i < b->num_holders; i++)
                if (b->holder_retry[i] < now + 5000) b->holder_retry[i] = now + 5000 + (unsigned)rand()%5000;
            b->probes = 3;
        }
    }
    MD_EVENT(w->id, "result", "result=%s pos=%u hint_after=%u probes_after=%u retry_ms=%llu",
             gap ? "gap" : bad ? "interrupted" : "ok", w->pos, preferred, b->probes,
             (unsigned long long)(b->holder_retry[h] > now ? (b->holder_retry[h]-now)/10 : 0));
    if (w != &b->primary) md_drop_extra(dl,w,bad && !gap);
    else {
        if (bad && !gap) md_dl_end_attempt(dl,bi,0);
        md_comparison_closed(dl,w);
        w->started = 0; b->state = MD_BLK_IDLE; dl->inflight--;
        media_download_slot_ready(dl->inst,0,b->holders[h]);
    }
    if (md_dl_schedule_pump(dl)) md_dl_finish(dl,-1);
}

/* Только полезное продвижение полосы меняет её цепочку. Сведения о
 * предыдущих узлах являются подсказками, не основанием для запроса DATA. */
static void md_receive_path(struct media_download* dl, struct md_pull* w, const struct media_pkt_block_chunk* ch,
                            uint32_t pos, uint32_t stop, uint64_t now, struct media_lane_hop local) {
    struct media_block_source* src = dl->blocks[w->block].source;
    unsigned part = pos/MEDIA_PIECE_BYTES;
    local.progress = part/MEDIA_LANES+1;
    unsigned lane = part%MEDIA_LANES;
    if (w->last[lane] != w->started && now > w->last[lane]) {
        uint64_t dt = now-w->last[lane];
        if (w->interval[lane]) dt = (3ULL*w->interval[lane]+dt)/4;
        w->interval[lane] = dt > UINT32_MAX ? UINT32_MAX : (uint32_t)dt;
        local.interval = md_time_sample(dt/10);
    }
    w->last[lane] = now;
    unsigned second = part != ch->offset/MEDIA_PIECE_BYTES;
    unsigned n = ch->hops[second];
    const struct media_lane_hop* hops = (const void*)((const uint8_t*)(ch+1)+ch->data_len);
    if (second) hops += ch->hops[0];
    if (debug_should_output(DEBUG_LEVEL_DEBUG,DEBUG_CATEGORY_MEDIA)) {
        char text[MEDIA_PATH_HOPS*56+2] = "-";
        size_t used = 0;
        for (unsigned i = 0; i < n; i++) {
            const struct media_lane_hop* hop = hops+i;
            used += snprintf(text+used,sizeof(text)-used,"%s%08x:%u%03u:%u:%u:%u:%u:%u:%u:%u",i ? "," : "",hop->node,hop->seconds,
                             hop->stamp & MEDIA_HOP_MS,hop->held_ms,hop->stamp >> MEDIA_HOP_SLOTS,(hop->stamp>>10)&3,
                             hop->progress & MEDIA_HOP_PARTS,hop->progress >> MEDIA_HOP_USED,hop->interval,hop->tx_delay);
        }
        MD_EVENT(w->id,"rx","begin=%u limit=%u lane=%u recv_ms=%u%03u synced=%d trail=%s",
                 pos,stop,part%MEDIA_LANES,local.seconds,local.stamp & MEDIA_HOP_MS,!(local.stamp & MEDIA_HOP_LOCAL),text);
    }
    if (n == MEDIA_PATH_HOPS) { hops++; n--; }
    struct md_lane_path* path = src->paths+part%MEDIA_LANES;
    path->received_tb = now;
    path->count = n+1;
    memcpy(path->hops,hops,n*sizeof(*hops));
    path->hops[n] = local;
}

static void md_receive_window(struct media_download* dl, struct md_pull* w, const struct media_pkt_block_chunk* ch, size_t len) {
    struct media_download_block* b = dl->blocks+w->block;
    uint32_t pos = ch->offset;
    if (len != media_chunk_bytes(ch) || !ch->data_len || ch->data_len > MEDIA_BLOCK_DATA_MAX ||
        ch->hops[0] > MEDIA_PATH_HOPS || ch->hops[1] > MEDIA_PATH_HOPS ||
        pos >= b->expected_size || ch->data_len > b->expected_size-pos) goto bad;
    uint32_t end = pos+ch->data_len;
    if (end != b->expected_size && end % MEDIA_PIECE_BYTES) goto bad;
    unsigned last = (end-1)/MEDIA_PIECE_BYTES-pos/MEDIA_PIECE_BYTES;
    if (last > 1 || (!last && ch->hops[1])) goto bad;
    const struct media_lane_hop* hops = (const void*)((const uint8_t*)(ch+1)+ch->data_len);
    uint32_t sender;
    if (topo_address_short(b->holders[w->holder],&sender)) goto bad;
    for (unsigned i = 0; i <= last; i++) {
        unsigned n = ch->hops[i];
        if (n && hops[n-1].node != sender) goto bad;
        unsigned part = pos/MEDIA_PIECE_BYTES+i;
        unsigned limit = (md_lane_size(b->expected_size,part%MEDIA_LANES)+MEDIA_PIECE_BYTES-1)/MEDIA_PIECE_BYTES;
        for (unsigned j = 0; j < n; j++) {
            if (hops[j].node > INT32_MAX || (hops[j].stamp & MEDIA_HOP_MS) >= 1000 ||
                (hops[j].progress & MEDIA_HOP_PARTS) <= part/MEDIA_LANES || (hops[j].progress & MEDIA_HOP_PARTS) > limit) goto bad;
        }
        hops += n;
    }
    uint64_t received_tb = get_time_tb();
    struct media_lane_hop local = md_local_hop(dl->inst,0);
    uint32_t accepted = 0;
    unsigned advanced = 0;
    while (pos < end) {
        unsigned lane = pos / MEDIA_PIECE_BYTES % MEDIA_LANES;
        uint32_t stop = (pos/MEDIA_PIECE_BYTES+1)*MEDIA_PIECE_BYTES;
        if (stop > end) stop = end;
        uint32_t expected = md_lane_offset(lane, b->received.bytes[lane]);
        if ((w->lanes & (1u<<lane)) && stop > expected) {
            if (pos != expected) goto bad;
            if (!w->pos && !accepted) MD_EVENT(w->id, "first", "offset=%u", pos);
            md_receive_path(dl,w,ch,pos,stop,received_tb,local);
            if (md_stage(dl,w,pos,(const uint8_t*)(ch+1)+(pos-ch->offset),stop-pos)) { md_dl_finish(dl,-1); return; }
            if (!dl->active) return;
            accepted += stop-pos;
            if (!w->link.request.subcmd || b->received.bytes[lane] > w->link.frontier) advanced |= 1u<<lane;
        } else {
            MD_EVENT(w->id,"late","begin=%u limit=%u reason=%s",pos,stop,(w->lanes & (1u<<lane)) ? "duplicate" : "moved");
        }
        if (dl->comparison.trial && (w->lanes & (1u<<lane)))
            md_comparison_data(dl,w,lane,(pos/MEDIA_STRIDE)*MEDIA_PIECE_BYTES + (stop-1)%MEDIA_PIECE_BYTES+1);
        pos = stop;
    }
    if (advanced && w->continuation && w->link.request.lanes) {
        MD_EVENT(w->id,"seed_restored","previous_id=%s mask=%u frontier=%u after_confirm_ms=%llu",
                 PROFILE_UUID(w->link.previous),advanced,w->link.frontier,(unsigned long long)((received_tb-w->started)/10));
        w->link.request.lanes = 0;
    }
    b->released &= ~advanced;
    b->closed_lanes &= ~advanced;
    // При адресном ремонте подтверждаем только продвинувшуюся полосу.
    // Штатный перенос всей выдачи сохраняет прежнюю семантику.
    if (advanced && w->previous) {
        for (int k = -1; k < MD_MAX_PEERS; k++) {
            struct md_pull* old = k < 0 ? &b->primary : dl->extra+k;
            if (!old->started || old->block != w->block || old->holder+1 != w->previous) continue;
            if (w->continuation && memcmp(w->link.previous,old->id,16)) continue;
            unsigned moved = old->lanes & w->lanes;
            if (w->moving) moved &= advanced;
            for (unsigned lane = 0; lane < MEDIA_LANES; lane++)
                if (moved & (1u<<lane)) md_log_handoff(dl,old,w,lane,received_tb);
            if (moved) md_trim(dl,old,moved);
        }
        w->moving &= w->lanes & ~advanced;
        if (!w->moving) w->previous = 0;
    }
    if (!accepted) return;
    uint64_t now = get_time_tb();
    int first_author = !w->pos && !memcmp(b->holders[w->holder],dl->author_pubkey,32);
    if (!w->pos) {
        uint64_t elapsed = now > w->started ? now-w->started : 1;
        b->candidates[w->holder].first_tb = elapsed > UINT32_MAX ? UINT32_MAX : (uint32_t)elapsed;
    }
    w->pos += accepted;
    if (first_author) md_seed_existing(b->source,w->lanes);
    if (now >= w->started + 2500) {
        uint64_t rate = w->pos * 10000ULL / (now - w->started);
        b->rates[w->holder] = rate > UINT32_MAX ? UINT32_MAX : (uint32_t)rate;
    }
    b->candidates[w->holder].useful_tb = now;
    b->network_wait_tb = b->wait_step = b->probes = 0;
    b->timeouts[w->holder] = b->holder_busy[w->holder] = 0;
    b->holder_retry[w->holder] = 0;
    memcpy(b->contributors[w->holder],w->id,16);
    if (w == &b->primary) {
        b->last_progress_tb = now; b->state = MD_BLK_RECV; b->probing = 0;
    }
    w->progress = now;
    if (!(md_missing(b) & w->lanes) || !dl->last_rx_tb)
        DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA,"swarm receive block=%d peer=%d offset=%u committed=%u queued=%u",
                    w->block,w->holder,w->pos,b->bytes_received,dl->queued_bytes);
    if (dl->last_rx_tb && now-dl->last_rx_tb > dl->max_rx_gap_tb) dl->max_rx_gap_tb = now-dl->last_rx_tb;
    dl->last_rx_tb = now; dl->rx_bytes += accepted;
    return;
bad:
    DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "invalid stripe block=%d offset=%u bytes=%u mask=%02x", w->block, ch->offset, ch->data_len, w->lanes);
    md_window_done(dl,w,1);
}


void media_download_handle_chunk(struct UTUN_INSTANCE* inst, uint64_t group_id, const uint8_t from_ed[32],
                                 const uint8_t* data, size_t len) {
    if (!data || len < MEDIA_BLOCK_CHUNK_HDR_SIZE) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: truncated CHUNK header bytes=%zu", MDL_ID, len); return;
    }
    const struct media_pkt_block_chunk* ch = (const struct media_pkt_block_chunk*)data;
    struct media_download* dl = md_dl_find(inst, group_id, ch->media_id);
    if (dl && !md_peer_up(dl,from_ed)) {
        MD_EVENT(ch->transfer_id,"late","begin=%u limit=%llu reason=cm_down",ch->offset,(unsigned long long)ch->offset+ch->data_len);
        return;
    }
    struct md_pull* extra = md_match_extra(dl, from_ed, ch->chunk, ch->block_id, ch->transfer_id);
    if (!extra && !md_dl_match(inst, group_id, from_ed, ch->media_id, ch->block_id, ch->transfer_id, ch->chunk)) {
        if (len == media_chunk_bytes(ch) && ch->data_len <= MEDIA_BLOCK_DATA_MAX)
            MD_EVENT(ch->transfer_id,"late","begin=%u limit=%llu reason=inactive",ch->offset,(unsigned long long)ch->offset+ch->data_len);
        return;
    }
    struct media_download_block* b = &dl->blocks[ch->chunk];
    if (md_pending(extra ? extra : &b->primary)) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA,"media DATA before confirmation id=%s",PROFILE_UUID(ch->transfer_id));
        return;
    }
    if (extra || b->primary.started) {
        dl->refs++; // Синхронный callback ошибки записи может завершить загрузку.
        md_receive_window(dl, extra ? extra : &b->primary, ch, len);
        if (dl->active && dl->comparison.trial) md_comparison_finish(dl,get_time_tb());
        md_dl_release(dl);
        return;
    }
    if (!ch->data_len || ch->data_len > MEDIA_BLOCK_DATA_MAX || ch->hops[0] || ch->hops[1] || len != sizeof(*ch) + ch->data_len
        || ch->offset > b->expected_size || ch->data_len > b->expected_size - ch->offset) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: invalid CHUNK block=%u bytes=%zu offset=%u length=%u expected=%u",
                   MDL_ID, ch->chunk, len, ch->offset, ch->data_len, b->expected_size);
        md_dl_reject_block(dl, (int)ch->chunk); return;
    }
    uint32_t end = ch->offset + ch->data_len;
    uint32_t received = b->bytes_received;
    if (end <= received) return; // Дубль не продлевает таймаут.
    if (ch->offset == b->request_offset) MD_EVENT(ch->transfer_id, "first", "offset=%u", ch->offset);
    if (ch->offset != received) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: CHUNK gap/overlap block=%u offset=%u prefix=%u length=%u",
                   MDL_ID, ch->chunk, ch->offset, received, ch->data_len);
        md_dl_reject_block(dl, (int)ch->chunk); return;
    }
#ifdef UTUN_CHAT_PROFILE
    uint64_t arrived = get_time_us();
#endif
    if (md_write_prefix(dl, ch->chunk, data + sizeof(*ch), ch->data_len)) { md_dl_finish(dl, -1); return; }
#ifdef UTUN_CHAT_PROFILE
    profile_chunk(dl, (int)ch->chunk, arrived, end);
#endif
    if (end == b->expected_size && !memcmp(from_ed,dl->author_pubkey,32)) {
        unsigned mask = 0;
        for (unsigned i = 0; i < MEDIA_LANES; i++)
            if (md_lane_size(end,i)) mask |= 1u<<i;
        md_stored(dl,ch->chunk,ch->transfer_id,mask);
    }
    b->network_wait_tb = 0; b->timeouts[b->holder_idx] = 0;
    b->holder_busy[b->holder_idx] = 0; b->holder_retry[b->holder_idx] = 0;
    b->state = MD_BLK_RECV; b->last_progress_tb = get_time_tb(); b->probing = 0;
    if (dl->last_rx_tb && b->last_progress_tb - dl->last_rx_tb > dl->max_rx_gap_tb)
        dl->max_rx_gap_tb = b->last_progress_tb - dl->last_rx_tb;
    dl->last_rx_tb = b->last_progress_tb;
    dl->rx_bytes += ch->data_len;
    MD_EVENT(ch->transfer_id, "rx", "begin=%u limit=%u", ch->offset, end);
    DEBUG_TRACE(DEBUG_CATEGORY_MEDIA, "%s: CHUNK received block=%u end=%u committed=%u", MDL_ID, ch->chunk, end, b->bytes_received);
}

/* Регистрирует скачанные блоки в media_files (location = собранный файл), чтобы узел
 * мог отдавать их как держатель. Вызывается после успешной сборки и проверки хеша. */
struct md_index_sql {
    struct media_index_result value;
    uint8_t self[32], author_ed[32];
    char channel[65], path[MEDIA_PATH_MAX], base[MEDIA_BASE_MAX];
    struct media_pkt_query_resp_entry* local_holders;
    const struct media_download_block* blocks; /* Для WRITE подготовки: пути и ID неизменяемы до cleanup. */
};
struct md_index_job { struct media_download* dl; struct md_index_sql sql; uint8_t ids[]; };
/* Публикация родителя проверяется до первого QUERY/relay; полного локального файла ещё может не быть. */
static int md_dl_track_write(sqlite3* db, void* arg) {
    struct md_index_sql* data = arg; sqlite3_stmt* st = NULL;
    int rc = sqlite3_prepare_v2(db, "SELECT 1 FROM attachment_public_objects WHERE namespace=?1 AND id=?2"
        " AND hash=?3 AND size=?4 AND author=?5", -1, &st, NULL);
    if (!rc) rc = sqlite3_bind_text(st, 1, data->channel, -1, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_blob(st, 2, data->value.media_id, 16, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_blob(st, 3, data->value.content_hash, 32, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_int64(st, 4, data->value.file_size);
    if (!rc) rc = sqlite3_bind_blob(st, 5, data->author_ed, 32, SQLITE_STATIC);
    if (!rc) { rc = sqlite3_step(st); if (rc == SQLITE_ROW) rc = SQLITE_OK; else if (rc == SQLITE_DONE) rc = SQLITE_AUTH; }
    int final = sqlite3_finalize(st); if (!rc) rc = final;
    if (rc) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: download parent not published/mismatched ch=%s media=%02x%02x rc=%d", MDL_ID,
            data->channel, data->value.media_id[0], data->value.media_id[1], rc); return rc;
    }
    rc = media_index_path_access_read(db, data->path, data->base, &data->value);
    if (!rc) rc = media_index_track_preparation_write(db, data->channel, data->path, data->base);
    for (int n = 0; !rc && n < data->value.num_blocks; n++) {
        char path[MEDIA_PATH_MAX];
        const char* saved = data->blocks ? data->blocks[n].cache_path : path;
        if (!data->blocks && media_index_block_path(data->base, data->channel, data->value.media_id, data->value.content_hash,
            (unsigned)n, data->value.block_ids + (size_t)n * 16, path)) return SQLITE_CONSTRAINT;
        rc = media_index_track_preparation_write(db, data->channel, saved, data->base);
    }
    if (rc || !data->local_holders) return rc;
    for (int n = 0; n < data->value.num_blocks; n++) {
        struct media_pkt_query_resp_entry* entry = &data->local_holders[n];
        if (md_query_holders_read(db, data->self, data->channel, data->self, data->value.media_id, entry)) {
            DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: local catalog query failed ch=%s block=%d; continue network lookup", MDL_ID, data->channel, n);
            entry->num_holders = 0; break;
        }
    }
    return SQLITE_OK;
}
static int md_dl_sql_current(void* arg) {
    struct md_index_job* job = (void*)((char*)arg - offsetof(struct md_index_job, sql)); struct media_download* dl = job->dl;
    return md_dl_file_current(dl);
}
static int md_dl_index_write(sqlite3* db, void* arg) {
    struct md_index_sql* sql = arg;
    return media_index_commit_write(db, &sql->value, sql->self, NULL, sql->channel, sql->path, sql->base);
}

static int md_dl_cache_forget(sqlite3* db, void* arg) {
    struct md_index_sql* data = arg; sqlite3_stmt* st = NULL;
    int rc = sqlite3_prepare_v2(db, "DELETE FROM media_preparations WHERE chat_id=? AND location=?", -1, &st, NULL);
    for (int bi = 0; !rc && bi < data->value.num_blocks; bi++) {
        const struct media_download_block* b = &data->blocks[bi];
        if (!b->cache_cleaned) continue;
        char location[MEDIA_PATH_MAX];
        if (media_index_location(b->cache_path, data->base, location)) { rc = SQLITE_MISMATCH; break; }
        rc = sqlite3_bind_text(st, 1, data->channel, -1, SQLITE_STATIC);
        if (!rc) rc = sqlite3_bind_text(st, 2, location, -1, SQLITE_TRANSIENT);
        if (!rc) { rc = sqlite3_step(st); if (rc == SQLITE_DONE) rc = sqlite3_reset(st); }
    }
    int final = sqlite3_finalize(st); if (!rc) rc = final;
    if (rc) DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: cache cleanup catalog ch=%s rc=%d", MDL_ID, data->channel, rc);
    return rc;
}

static void md_dl_index_cleanup(void* arg);
static void md_dl_cache_forget_done(void* arg, const struct db_async_result* result) {
    struct md_index_job* job = (void*)((char*)arg - offsetof(struct md_index_job, sql));
    if (result->status) DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: cache cleanup deferred status=%d rc=%d",
        MDL_ID, result->status, result->sqlite_code);
    if (job->dl->active) md_dl_finish(job->dl, 0);
}

static void md_dl_registered(struct media_download* dl) {
    DL_PROFILE(dl, "indexed", "blocks=%d", dl->num_blocks);
    unsigned cleaned = 0;
    for (int i = 0; i < dl->num_blocks; i++) {
        struct media_download_block* b = &dl->blocks[i];
        if (!b->cache_path[0]) continue;
        md_block_retire(b->source);
        if (media_delivery_path_serving(dl->inst, b->cache_path)) continue;
        if (file_io_remove_orphan(b->cache_path) >= 0) { b->cache_cleaned = 1; cleaned++; }
    }
    if (!cleaned) { md_dl_finish(dl, 0); return; }
    struct md_index_job* job = u_calloc(1, sizeof(*job));
    if (!job) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: cache cleanup allocation failed after successful transfer", MDL_ID); md_dl_finish(dl, 0); return;
    }
    job->dl = dl; job->sql.blocks = dl->blocks; job->sql.value.num_blocks = dl->num_blocks;
    strcpy(job->sql.channel, topo_groups_channel(dl->inst->topo_groups, dl->group_id));
    strcpy(job->sql.base, dl->media_base);
    if (!db_async_can_write(dl->inst->db_worker)) {
        md_dl_cache_forget(dl->inst->topo_sqlite_db, &job->sql); u_free(job); md_dl_finish(dl, 0); return;
    }
    dl->refs++;
    db_async_run(dl->inst->db_worker, &(struct db_async_task){.name="download cache cleanup", .mode=DB_ASYNC_WRITE, .data=&job->sql,
        .guard=md_dl_sql_current, .work=md_dl_cache_forget, .done=md_dl_cache_forget_done, .cleanup=md_dl_index_cleanup});
}

static void md_dl_index_done(void* arg, const struct db_async_result* result) {
    struct md_index_job* job = (void*)((char*)arg - offsetof(struct md_index_job, sql)); struct media_download* dl = job->dl;
    int current = md_dl_sql_current(arg);
    if (result->status || !current) DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: index completion status=%d rc=%d current=%d: %s",
        MDL_ID, result->status, result->sqlite_code, current, result->message);
    if (dl->active) {
        if (!result->status && current) md_dl_registered(dl);
        else md_dl_finish(dl, -1);
    }
}
static void md_dl_index_cleanup(void* arg) {
    struct md_index_job* job = (void*)((char*)arg - offsetof(struct md_index_job, sql));
    md_dl_release(job->dl); u_free(job);
}
/* 1=асинхронное завершение,0/-1 — legacy результат. Внешний обработчик уже удерживает dl. */
static int md_dl_register_async(struct media_download* dl) {
    size_t size = sizeof(struct md_index_job) + (size_t)dl->num_blocks * 16;
    if (size > UINT32_MAX) { DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "%s: oversized index task bytes=%zu", MDL_ID, size); return -1; }
    struct md_index_job* job = u_calloc(1, size);
    if (!job) { DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "%s: index task allocation failed", MDL_ID); return -1; }
    job->dl = dl; memcpy(job->sql.self, dl->inst->my_ed25519_pubkey, 32);
    struct media_index_result* value = &job->sql.value;
    value->file_size = dl->file_size; value->block_size = dl->block_size; value->num_blocks = dl->num_blocks; value->block_ids = job->ids;
    memcpy(value->media_id, dl->media_id, 16); memcpy(value->content_hash, dl->content_hash, 32);
    for (int n = 0; n < dl->num_blocks; n++) memcpy(job->ids + (size_t)n * 16, dl->blocks[n].block_id, 16);
    strcpy(job->sql.channel, topo_groups_channel(dl->inst->topo_groups, dl->group_id));
    snprintf(job->sql.path, sizeof(job->sql.path), "%s", dl->dest_path); snprintf(job->sql.base, sizeof(job->sql.base), "%s", dl->media_base);
    if (dl->pump_timer) { uasync_call_soon_cancel(dl->inst->ua, dl->pump_timer); dl->pump_timer = NULL; }
    if (dl->watchdog_timer) { uasync_cancel_timeout(dl->inst->ua, dl->watchdog_timer); dl->watchdog_timer = NULL; }
    dl->refs++;
    db_async_run(dl->inst->db_worker, &(struct db_async_task){.name="download index", .mode=DB_ASYNC_WRITE, .data=&job->sql,
        .guard=md_dl_sql_current, .work=md_dl_index_write, .done=md_dl_index_done, .cleanup=md_dl_index_cleanup});
    return 1;
}
static int md_dl_register_servable(struct media_download* dl) {
    struct UTUN_INSTANCE* inst = dl->inst;
    if (db_async_can_write(inst->db_worker)) return md_dl_register_async(dl);
    sqlite3* db = inst ? inst->topo_sqlite_db : NULL;
    if (!db) { DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "%s: register_servable without DB", MDL_ID); return -1; }
    const char* chat_id = topo_groups_channel(dl->inst->topo_groups, dl->group_id);
    uint8_t* ids = u_malloc((uint32_t)dl->num_blocks * 16);
    if (!ids) { DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "%s: register_servable allocation failed", MDL_ID); return -1; }
    for (int n = 0; n < dl->num_blocks; n++) memcpy(ids + (size_t)n * 16, dl->blocks[n].block_id, 16);
    struct media_index_result result = { .file_size = dl->file_size, .block_size = dl->block_size,
        .num_blocks = dl->num_blocks, .block_ids = ids };
    memcpy(result.media_id, dl->media_id, 16); memcpy(result.content_hash, dl->content_hash, 32);
    int rc = media_index_commit(db, &result, inst->my_ed25519_pubkey, NULL, chat_id, dl->dest_path, dl->media_base);
    u_free(ids); return rc;
}

/* Фоновая работа использует только неизменяемые пути/манифест и свой результат. */
struct md_file_job {
    struct media_download* dl;
    struct file_io_temp output;
    char path[FILE_IO_PATH_MAX];
    int block, result;
    uint32_t lengths[];
};

static int md_dl_file_current(struct media_download* dl) {
    if (!dl->active || !dl->inst->md.initialized || dl->inst->destroying || dl->inst->group_generation != dl->db_generation) return 0;
    struct TOPO_GROUP* group = topo_groups_find(dl->inst->topo_groups, dl->group_id);
    return group && !group->stopping && group->generation == dl->group_epoch
        && topo_group_chat_key_allowed(dl->inst, dl->group_id, dl->inst->my_ed25519_pubkey);
}

static const char* md_dl_block_path(const struct media_download_block* b) {
    return b->cache_path[0] ? b->cache_path : b->source ? b->source->storage.temporary : NULL;
}

/* 0 — подписан, 1 — испорчен, -1 — локальная ошибка, не обвиняющая держателя. */
static int md_verify_file(struct media_download* dl, int bi, const char* path) {
    uint32_t size = dl->blocks[bi].expected_size;
    struct file_io_info info;
    if (file_io_inspect(path, 0, &info) || info.type != FILE_IO_REGULAR || info.size != size) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "%s: verify invalid file block=%d path=%s", MDL_ID, bi, path); return -1;
    }
    uint8_t* bytes = u_malloc(size);
    FILE* file = bytes ? file_io_open_read(path) : NULL;
    int bad = !file;
    if (file) { if (fread(bytes, 1, size, file) != size) bad = 1; if (fclose(file)) bad = 1; }
    int rc = bad ? SC_ERR_CRYPTO : sc_ed25519_verify(dl->author_pubkey, bytes, size, dl->block_sigs + (size_t)bi * 64);
    u_free(bytes);
    if (rc == SC_OK) return 0;
    DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: verify failed block=%d size=%u rc=%d path=%s", MDL_ID, bi, size, rc, path);
    return rc == SC_ERR_AUTH_FAILED ? 1 : -1;
}

static void md_dl_file_release(struct md_file_job* job) {
    struct media_download* dl = job->dl;
    file_io_temp_discard(&job->output);
    u_free(job); md_dl_release(dl);
}

static void md_dl_run_file(struct md_file_job* job, ma_work_fn work, ma_done_fn done) {
    struct media_download* dl = job->dl;
    dl->refs++; dl->io_jobs++;
    struct media_async* workers = attachment_service_workers(dl->inst);
    if (workers) media_async_submit(workers, dl->inst->ua, work, job, done, job);
    else { work(job); done(job, 0); } // RAM/standalone harness без общего attachment service.
}

static void md_assemble_work(void* arg) {
    struct md_file_job* job = arg; struct media_download* dl = job->dl;
    struct file_io_temp* output = &job->output;
    int failed = file_io_temp_open(output, dl->dest_path, FILE_IO_DURABLE);
    uint64_t total = 0;
    uint8_t buffer[65536];
    for (int bi = 0; bi < dl->num_blocks && !failed; bi++) {
        const struct media_download_block* b = &dl->blocks[bi];
        const char* path = md_dl_block_path(b);
        struct file_io_info info;
        if (!path || file_io_inspect(path, 0, &info) || info.type != FILE_IO_REGULAR || info.size != b->expected_size) {
            DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "%s: assembly source invalid block=%d", MDL_ID, bi); failed = 1; break;
        }
        FILE* file = file_io_open_read(path);
        if (!file) { failed = 1; break; }
        uint32_t left = b->expected_size;
        while (left && !failed) {
            size_t count = left < sizeof(buffer) ? left : sizeof(buffer);
            if (fread(buffer, 1, count, file) != count || fwrite(buffer, 1, count, output->file) != count) failed = 1;
            else { left -= (uint32_t)count; total += count; }
        }
        if (fclose(file)) failed = 1;
    }
    if (!failed && total != (uint64_t)dl->file_size) failed = 1;
    if (output->file && file_io_temp_finish(output)) failed = 1;
    uint8_t hash[32];
    DL_PROFILE(dl, "hash", "bytes=%llu", (unsigned long long)total);
    if (!failed && ma_sha256_file(output->temporary, hash)) failed = 1;
    DL_PROFILE(dl, "hashed", "match=%d", !failed && !memcmp(hash, dl->content_hash, 32));
    if (!failed && memcmp(hash, dl->content_hash, 32)) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "%s: assembled SHA-256 disagrees with signed block manifest path=%s", MDL_ID, dl->dest_path);
        job->result = -3; return;
    }
    if (failed) DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "%s: assembly failed bytes=%llu/%lld path=%s errno=%d",
        MDL_ID, (unsigned long long)total, (long long)dl->file_size, dl->dest_path, errno);
    job->result = failed ? -1 : 0;
}

static void md_assemble_done(void* arg, int error) {
    struct md_file_job* job = arg; struct media_download* dl = job->dl;
    dl->io_jobs--;
    if (md_dl_file_current(dl)) {
        int rc = error ? -1 : job->result;
        if (!rc && file_io_temp_publish(&job->output, job->output.temporary, dl->dest_path)) rc = -1;
        if (!rc) {
            dl->assembled = 1;
            DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "%s: verified file published path=%s bytes=%lld", MDL_ID, dl->dest_path, (long long)dl->file_size);
            rc = md_dl_register_servable(dl);
        }
        if (dl->active && rc <= 0) {
            if (!rc) md_dl_registered(dl);
            else md_dl_finish(dl, rc);
        }
    } else if (dl->active) md_dl_finish(dl, -2);
    md_dl_file_release(job);
}

static void md_dl_assemble(struct media_download* dl) {
    struct md_file_job* job = u_calloc(1, sizeof(*job));
    if (!job) { DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "%s: assembly job allocation failed", MDL_ID); md_dl_finish(dl, -1); return; }
    DL_PROFILE(dl, "assemble", "blocks=%d", dl->num_blocks);
    dl->assembling = 1; job->dl = dl;
    if (dl->watchdog_timer) { uasync_cancel_timeout(dl->inst->ua, dl->watchdog_timer); dl->watchdog_timer = NULL; }
    md_dl_run_file(job, md_assemble_work, md_assemble_done);
}

static void md_dl_notify_progress(struct media_download* dl) {
    dl->notifying = 1;
    for (struct md_download_listener* listener = dl->listeners; dl->active && listener; listener = listener->next)
        if (!listener->cancelled && listener->progress) listener->progress(listener->progress_arg, dl->blocks_validated, dl->num_blocks);
    dl->notifying = 0;
    md_dl_notify_cancelled(dl);
}

static void md_verify_work(void* arg) {
    struct md_file_job* job = arg;
    job->result = md_verify_file(job->dl, job->block, job->path);
}

static int md_dl_reset_prefix(struct media_download_block* b) {
    if (b->source) { md_block_abort(b->source); md_block_release(b->source); b->source = NULL; }
    b->bytes_received = b->sequence = 0;
    memset(&b->received, 0, sizeof(b->received));
    memset(b->contributors, 0, sizeof(b->contributors));
    return b->cache_path[0] && file_io_resize(b->cache_path, 0) ? -1 : 0;
}

int media_download_invalidate_cache(struct UTUN_INSTANCE* inst, uint64_t group, const uint8_t media[16], uint32_t chunk, const char* path) {
    struct media_download* dl = md_dl_find(inst, group, media);
    if (!dl || chunk >= (uint32_t)dl->num_blocks) return 0;
    struct media_download_block* b = &dl->blocks[chunk];
    if (strcmp(path, b->cache_path)) return 0;
    if (b->state != MD_BLK_DONE) return 1; // Текущая попытка сама проверит новую копию.
    if (b->source) md_block_abort(b->source);
    if (dl->assembling) { b->cache_discard = 1; md_dl_finish(dl, -1); return 1; }
    if (b->source) { md_block_release(b->source); b->source = NULL; }
    if (file_io_remove_orphan(path) < 0) { md_dl_finish(dl, -1); return 1; }
    memset(&b->received, 0, sizeof(b->received)); b->sequence = 0;
    memset(b->contributors, 0, sizeof(b->contributors));
    dl->blocks_validated--; b->state = MD_BLK_IDLE; b->holder_idx = -1; b->bytes_received = 0;
    DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: requeue locally corrupted relay block=%u", MDL_ID, chunk);
    md_dl_reject_block(dl, (int)chunk);
    return 1;
}

static void md_dl_report_bad(struct media_download* dl, int bi) {
    struct media_download_block* b = &dl->blocks[bi];
    struct media_pkt_cancel packet = {.subcmd = MEDIA_SUBCMD_BLOCK_BAD, .chunk = (uint32_t)bi};
    memcpy(packet.media_id, dl->media_id, 16); memcpy(packet.block_id, b->block_id, 16);
    for (int h = 0; h < b->num_holders; h++) {
        const uint8_t* id = b->contributors[h];
        if (!md_ranged(b) && h == b->holder_idx && b->bytes_received > b->request_offset) id = b->transfer_id;
        if (!memcmp(id, (uint8_t[16]){0}, 16)) continue;
        memcpy(packet.transfer_id, id, 16);
        int rc = md_send_key(dl->inst, dl->group_id, b->holders[h], (const uint8_t*)&packet, sizeof(packet), 1);
        if (rc) DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: BLOCK_BAD send failed block=%d rc=%d", MDL_ID, bi, rc);
        else DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "%s: BLOCK_BAD sent block=%d peer=%s", MDL_ID, bi, sc_public_key_hex(b->holders[h], (char[65]){0}));
        if (md_ranged(b)) b->holder_retry[h] = get_time_tb() + md_dl_stall_tb(dl->inst);
    }
}

static void md_verify_done(void* arg, int error) {
    struct md_file_job* job = arg; struct media_download* dl = job->dl;
    dl->io_jobs--;
    int bi = job->block; struct media_download_block* b = &dl->blocks[bi];
    if (md_dl_file_current(dl)) {
        if (error || job->result < 0) md_dl_finish(dl, -1);
        else if (job->result == 1) {
            DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: discard invalid block=%d resumed_at=%u", MDL_ID, bi, b->request_offset);
            md_dl_report_bad(dl, bi);
            int resumed = md_ranged(b) || (b->request_offset && !b->clean_retry);
            if (md_dl_reset_prefix(b)) md_dl_finish(dl, -1);
            else if (resumed) {
                b->clean_retry = 1; b->state = MD_BLK_IDLE;
                if (md_dl_pump(dl) < 0 || md_dl_arm_watchdog(dl) < 0) md_dl_finish(dl, -1);
            } else md_dl_reject_block(dl, bi);
        } else {
            b->state = MD_BLK_DONE; dl->blocks_validated++;
            if (b->source) md_block_publish(b->source, b->expected_size, 1);
            DL_PROFILE(dl, "verified", "b=%d done=%d", bi, dl->blocks_validated);
            DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "%s: block verified block=%d progress=%d/%d", MDL_ID, bi, dl->blocks_validated, dl->num_blocks);
            md_dl_notify_progress(dl);
            if (dl->active) {
                if (b->source) md_dl_send_have_block(dl->inst, dl, bi);
                if (dl->blocks_validated == dl->num_blocks) md_dl_assemble(dl);
                else if (md_dl_pump(dl) < 0 || md_dl_arm_watchdog(dl) < 0) md_dl_finish(dl, -1);
            }
        }
    } else if (dl->active) md_dl_finish(dl, -2);
    md_dl_file_release(job);
}

static void md_dl_verify(struct media_download* dl, int bi) {
    struct media_download_block* b = &dl->blocks[bi];
    struct md_file_job* job = u_calloc(1, sizeof(*job));
    const char* path = md_dl_block_path(b);
    if (!job || !path) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "%s: cannot prepare verify block=%d", MDL_ID, bi); u_free(job); md_dl_finish(dl, -1); return;
    }
    job->dl = dl; job->block = bi; snprintf(job->path, sizeof(job->path), "%s", path);
    DL_PROFILE(dl, "verify", "b=%d", bi);
    md_dl_run_file(job, md_verify_work, md_verify_done);
}

void media_download_handle_done(struct UTUN_INSTANCE* inst, uint64_t group_id, const uint8_t from_ed[32],
                                const uint8_t* data, size_t len) {
    if (data && len >= MEDIA_BLOCK_DONE_SIZE && ((const struct media_pkt_block_done*)data)->status == MEDIA_BLOCK_READY) {
        md_check_done(inst,group_id,from_ed,data,len);
        return;
    }
    if (!data || len != MEDIA_BLOCK_DONE_SIZE) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: malformed DONE bytes=%zu", MDL_ID, len); return;
    }
    const struct media_pkt_block_done* done = (const struct media_pkt_block_done*)data;
    struct media_download* dl = md_dl_find(inst, group_id, done->media_id);
    struct md_pull* extra = md_match_extra(dl, from_ed, done->chunk, done->block_id, done->transfer_id);
    if (!extra && !md_dl_match(inst, group_id, from_ed, done->media_id, done->block_id, done->transfer_id, done->chunk)) return;
    int bi = (int)done->chunk;
    struct media_download_block* b = &dl->blocks[done->chunk];
    if (done->status == MEDIA_BLOCK_OK && (md_pending(extra ? extra : &b->primary) || !md_peer_up(dl,from_ed))) return;
    if (extra || b->primary.started) {
        struct md_pull* w = extra ? extra : &b->primary;
        int status = done->status == MEDIA_BLOCK_GAP && done->total_size == b->expected_size ? MEDIA_BLOCK_GAP :
            (done->status != MEDIA_BLOCK_OK || done->total_size != b->expected_size || (w->lanes & md_missing(b)));
        struct md_candidate* c = b->candidates+w->holder;
        c->until = 0;
        c->offer = 0;
        c->seed_move = 0;
        if (!status || status == MEDIA_BLOCK_GAP) {
            for (unsigned i = 0; i < MEDIA_LANES; i++) {
                uint32_t size = md_lane_size(b->expected_size,i);
                c->ready[i] = done->ready[i] <= size ? done->ready[i] : 0;
                if (done->ready[i] > size)
                    DEBUG_WARN(DEBUG_CATEGORY_MEDIA,"swarm invalid DONE cursor block=%d lane=%u pos=%u",bi,i,done->ready[i]);
            }
            if (md_ready_mask(b,w->holder)) c->until = get_time_tb()+10000;
        }
        md_window_done(dl, w, status);
        return;
    }
    MD_EVENT(done->transfer_id, "result", "result=%s pos=%u",
             done->status == MEDIA_BLOCK_OK && done->total_size == b->expected_size && b->bytes_received == b->expected_size ?
             "ok" : "incomplete", b->bytes_received);
    if (done->status != MEDIA_BLOCK_OK || done->total_size != b->expected_size || b->bytes_received != b->expected_size) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: incomplete DONE block=%d status=%u wire=%u prefix=%u expected=%u", MDL_ID,
                   bi, done->status, done->total_size, b->bytes_received, b->expected_size);
        if (done->status != MEDIA_BLOCK_UNAVAILABLE || b->bytes_received != b->expected_size) { md_dl_reject_block(dl, bi); return; }
        /* Локально целый блок проверяется даже если держатель не смог подтвердить конец. */
    }
    b->state = MD_BLK_VERIFY; dl->inflight--; b->probing = 0;
    media_download_slot_ready(inst, 0, from_ed);
    md_dl_verify(dl, bi);
}

/* Пока шёл запрос DATA, свободный слот могли занять. Сравнение скоростей не состоялось. */
static void md_busy_extra(struct media_download* dl, struct md_pull* w, uint64_t now) {
    int trial = dl->comparison.trial == w;
    int bi = w->block;
    uint64_t visited = w->visited | (UINT64_C(1)<<w->holder);
    if (trial) {
        MD_SEARCH(dl->media_id,bi,"comparison_end","id=%s lane=%u reason=busy decision=skipped",
                  PROFILE_UUID(w->id),dl->comparison.lane);
        dl->comparison = (struct md_comparison){0};
    }
    md_drop_extra(dl,w,0);
    md_continue_probe(dl,bi,now,trial,visited);
}

void media_download_handle_overloaded(struct UTUN_INSTANCE* inst, uint64_t group_id, const uint8_t from_ed[32],
                                      const uint8_t* data, size_t len) {
    if (!data || len != sizeof(struct media_pkt_block_overloaded)) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: malformed OVERLOADED bytes=%zu", MDL_ID, len); return;
    }
    const struct media_pkt_block_overloaded* ov = (const struct media_pkt_block_overloaded*)data;
    struct media_download* dl = md_dl_find(inst, group_id, ov->media_id);
    struct md_pull* extra = md_match_extra(dl, from_ed, ov->chunk, ov->block_id, ov->transfer_id);
    if (!extra && !md_dl_match(inst, group_id, from_ed, ov->media_id, ov->block_id, ov->transfer_id, ov->chunk)) return;
    struct media_download_block* b = &dl->blocks[ov->chunk];
    uint32_t delay = ov->retry_after_ms ? ov->retry_after_ms : 2000;
    if (delay > 30000) delay = 30000;
    DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: OVERLOADED media=%02x%02x block=%u peer=%s delay=%u",
               MDL_ID, dl->media_id[0], dl->media_id[1], ov->chunk, sc_public_key_hex(from_ed, (char[65]){0}), delay);
    uint64_t now = get_time_tb();
    MD_EVENT(ov->transfer_id, "result", "result=overloaded base_retry_ms=%u", delay);
    md_dl_backoff_holder(dl, b, extra ? extra : &b->primary, now, (uint64_t)delay * 10);
    if (extra) {
        md_busy_extra(dl,extra,now);
        if (md_dl_schedule_pump(dl)) md_dl_finish(dl, -1);
        return;
    }
    if (md_dl_block_from_author(dl, b) && b->num_holders == 1) md_dl_start_discovery(dl, "author_overloaded");
    md_dl_end_attempt(dl, (int)ov->chunk, 0);
    dl->inflight--; b->state = MD_BLK_IDLE;
    b->holder_idx = md_dl_select_holder(dl, b, b->holder_idx + 1, now);
    b->state = MD_BLK_IDLE;
    if (md_dl_pump(dl) < 0 || md_dl_query_pump(dl, now) < 0 || md_dl_arm_watchdog(dl) < 0) md_dl_finish(dl, -1);
}

void media_download_handle_relay_full(struct UTUN_INSTANCE* inst, uint64_t group_id, const uint8_t from_ed[32],
                                      const uint8_t* data, size_t len) {
    if (!data || len < MEDIA_RELAY_FULL_HDR_SIZE) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: truncated RELAY_FULL bytes=%zu", MDL_ID, len); return;
    }
    const struct media_pkt_block_relay_full* full = (const struct media_pkt_block_relay_full*)data;
    unsigned count = full->num_relay_nodes;
    if ((!count && !full->released) || (full->released && full->subcmd != MEDIA_SUBCMD_SOURCES) ||
        count > MD_MAX_RELAY_DOWNSTREAM || len != sizeof(*full) + count * sizeof(*full->neighbors)) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: malformed RELAY_FULL bytes=%zu nodes=%u", MDL_ID, len, count); return;
    }
    struct media_download* dl = md_dl_find(inst, group_id, full->media_id);
    struct md_pull* extra = md_match_extra(dl, from_ed, full->chunk, full->block_id, full->transfer_id);
    if (!extra && !md_dl_match(inst, group_id, from_ed, full->media_id, full->block_id, full->transfer_id, full->chunk)) return;
    struct media_download_block* b = &dl->blocks[full->chunk];

    if (!md_alternatives_valid(dl,b,from_ed,full->neighbors,count,full->released ? full->released : 255)) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: invalid alternative list block=%u count=%u", MDL_ID,full->chunk,count);
        return;
    }
    uint64_t now = get_time_tb();
    int first = b->num_holders;
    unsigned depth = b->candidates[extra ? extra->holder : b->holder_idx].depth+1;
    const char* origin = full->subcmd == MEDIA_SUBCMD_SOURCES ? "sources" : "redirect";
    for (unsigned i = 0; i < count; i++)
        md_alternative_seen(dl,full->chunk,full->neighbors+i,origin,from_ed,full->transfer_id,depth);
    if (full->subcmd == MEDIA_SUBCMD_SOURCES) {
        struct md_pull* w = extra ? extra : &b->primary;
        unsigned released = w->lanes & full->released;
        if (w->started && released) {
            MD_SEARCH(dl->media_id,full->chunk,"release","id=%s mask=%u kept=%u hints=%u",
                      PROFILE_UUID(w->id),released,w->lanes & ~released,count);
            b->candidates[w->holder].until = 0;
            if (w->pos) {
                // Поставщик снимает уже начавшуюся выдачу. Проверяем его рекомендацию без ожидания старого BUSY.
                b->holder_retry[w->holder] = now+15000;
                for (int h = 0; h < b->num_holders; h++)
                    for (unsigned i = 0; i < count; i++)
                        if (!memcmp(b->holders[h],full->neighbors[i].peer,32)) {
                            b->holder_retry[h] = b->candidates[h].until = b->candidates[h].probe_retry = 0;
                        }
            }
            b->checked = b->search_at = b->search_step = 0;
            if (dl->comparison.trial && (w == dl->comparison.current || w == dl->comparison.trial) &&
                (released & (1u<<dl->comparison.lane))) md_comparison_closed(dl,w);
            if (w->lanes & md_missing(b) & ~released) {
                w->lanes &= ~released;
                MD_EVENT(w->id,"move","removed=%u remaining=%u",released,w->lanes);
            } else md_trim(dl,w,released);
        }
        DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "swarm hints block=%u added=%d", full->chunk, b->num_holders-first);
        if (md_dl_schedule_pump(dl)) md_dl_finish(dl,-1);
        return;
    }
    if (md_ranged(b) && count && !memcmp(from_ed,dl->author_pubkey,32)) b->author_after = now+20000;
    uint64_t delay = md_ranged(b) ? 2500 + (unsigned)rand()%2500 : md_dl_stall_tb(inst);
    MD_EVENT(full->transfer_id, "result", "result=redirect base_retry_ms=%llu added=%d", (unsigned long long)(delay/10), b->num_holders-first);
    md_dl_backoff_holder(dl, b, extra ? extra : &b->primary, now, delay);
    if (extra) {
        md_busy_extra(dl,extra,now);
        if (md_dl_schedule_pump(dl)) md_dl_finish(dl, -1);
        return;
    }
    md_dl_end_attempt(dl, (int)full->chunk, 0);
    dl->inflight--; b->state = MD_BLK_IDLE;
    b->holder_idx = md_dl_select_holder(dl, b, first, now);
    b->state = MD_BLK_IDLE;
    DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "%s: RELAY_FULL block=%u holders=%d", MDL_ID, full->chunk, b->num_holders);
    if (md_dl_pump(dl) < 0 || md_dl_query_pump(dl, now) < 0 || md_dl_arm_watchdog(dl) < 0) md_dl_finish(dl, -1);
}

/* ── public API ── */

static void md_dl_begin_network(struct media_download* dl) {
    dl->network_start_tb = get_time_tb();
    int catalog = md_dl_collect_supernodes(dl->inst, dl);
    int online = md_dl_author_online(dl);
    int managed = dl->inst->md.planner && catalog && dl->peer_limit > 1 && md_ranged(dl->blocks) && dl->super_count > 1;
    MD_SEARCH(dl->media_id,-1,"begin","author=%s blocks=%d width=%u data_limit=%u mode=%s",
              sc_public_key_hex(dl->author_pubkey,(char[65]){0}),dl->num_blocks,dl->inst->md.search_width,dl->peer_limit,
              managed ? "managed" : "local");
    if (managed) {
        unsigned rtt, hops;
        md_mobile(dl,dl->author_pubkey,&rtt,&hops);
        unsigned wait = rtt && rtt != UINT16_MAX ? 2*rtt : 5000;
        if (wait < 1000) wait = 1000;
        if (wait > 20000) wait = 20000;
        dl->plan_start = dl->network_start_tb + (online ? wait : 0);
        dl->plan_session = get_time_us();
        if (!online) md_plan_switch(dl,NULL,dl->network_start_tb);
        else md_search_due(dl,dl->plan_start);
    }
    if (!catalog) {
        dl->discovery = MD_DISCOVERY_AUTHOR;
        DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "%s: no supernode group=%llx media=%02x%02x author_bgp_online=%d",
            MDL_ID, (unsigned long long)dl->group_id, dl->media_id[0], dl->media_id[1], online);
        if (!online) md_dl_start_discovery(dl, "author_offline");
        else if (!md_ranged(dl->blocks) && (dl->manual_order || (dl->num_blocks - dl->blocks_validated > 1 && dl->peer_limit > 1)))
            md_dl_start_discovery(dl, dl->manual_order ? "manual" : "parallel");
    }
    if (online) {
        struct TOPO_GROUP* g = topo_groups_find(dl->inst->topo_groups,dl->group_id);
        int transit = catalog && g && group_policy_member_role_key(dl->inst,g->channel_id,dl->inst->my_ed25519_pubkey,GROUP_MEMBER_SUPERNODE) == 1;
        for (int bi = 0; bi < dl->num_blocks; bi++) {
            struct media_download_block* b = dl->blocks+bi;
            if ((catalog && !md_ranged(b)) || b->state == MD_BLK_DONE) continue;
            md_candidate_seen(dl,bi,dl->author_pubkey,"author",NULL,NULL,0,0);
            if (!md_ranged(b) || dl->peer_limit <= 1) continue;
            // С отдельным каталогом ждём адресов соседей. Иначе сразу
            // спрашиваем автора о свободных полосах, в том числе без суперузлов.
            b->author_after = dl->network_start_tb;
            if (!dl->plan_session && !transit && dl->super_count > 1) b->author_after += 3000+8*dl->inst->my_ed25519_pubkey[2];
        }
    }
    DL_PROFILE(dl, "network", "group=%llx bytes=%lld blocks=%d cached=%d supers=%d limit=%u author=%.8s",
        (unsigned long long)dl->group_id, (long long)dl->file_size, dl->num_blocks, dl->blocks_validated, dl->super_count, dl->peer_limit,
        sc_public_key_hex(dl->author_pubkey, (char[65]){0}));
    DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "%s: download started media=%02x%02x blocks=%d sources=%d after durable preparation", MDL_ID,
        dl->media_id[0], dl->media_id[1], dl->num_blocks, dl->super_count);
    if (md_dl_query_pump(dl, get_time_tb()) < 0 || md_dl_pump(dl) < 0 || md_dl_arm_watchdog(dl) < 0) md_dl_finish(dl, -1);
}

static void md_restore_work(void* arg) {
    struct md_file_job* job = arg; struct media_download* dl = job->dl;
    if (file_io_mkdir_parents(dl->dest_path, 0755) || file_io_mkdir_parents(dl->blocks[0].cache_path, 0755)) {
        job->result = -1; return;
    }
    for (int i = 0; i < dl->num_blocks; i++) {
        const struct media_download_block* b = &dl->blocks[i];
        struct file_io_info info;
        int rc = file_io_inspect(b->cache_path, 0, &info);
        if (rc == 1) continue;
        if (rc || info.type != FILE_IO_REGULAR || info.size < 0) {
            DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "%s: cache file unreadable block=%d path=%s", MDL_ID, i, b->cache_path);
            job->result = -1; return;
        }
        if (info.size > b->expected_size) {
            struct md_checkpoint cp = {0};
            if (!md_ranged(b) || info.size > b->expected_size + 2*(int64_t)sizeof(cp) ||
                md_checkpoint_read(b->cache_path, b->expected_size, &cp)) job->lengths[i] = UINT32_MAX;
            else {
                dl->blocks[i].received = cp.map; dl->blocks[i].sequence = cp.sequence;
                job->lengths[i] = md_map_total(&cp.map);
                if (job->lengths[i] >= b->expected_size) job->lengths[i] = UINT32_MAX;
            }
        }
        else if (info.size < b->expected_size) job->lengths[i] = (uint32_t)info.size;
        else {
            rc = md_verify_file(dl, i, b->cache_path);
            if (rc < 0) { job->result = -1; return; }
            job->lengths[i] = rc ? UINT32_MAX : b->expected_size;
        }
    }
}

static void md_restore_done(void* arg, int error) {
    struct md_file_job* job = arg; struct media_download* dl = job->dl;
    dl->io_jobs--; dl->preparing = 0;
    if (md_dl_file_current(dl)) {
        int rc = error ? -1 : job->result;
        uint64_t bytes = 0;
        for (int i = 0; !rc && i < dl->num_blocks; i++) {
            struct media_download_block* b = &dl->blocks[i];
            uint32_t size = job->lengths[i];
            if (size == UINT32_MAX) {
                DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: discard invalid cache block=%d path=%s", MDL_ID, i, b->cache_path);
                rc = md_dl_reset_prefix(b); continue;
            }
            b->bytes_received = size; bytes += size;
            if (!b->sequence) {
                for (unsigned lane = 0; lane < MEDIA_LANES; lane++) b->received.bytes[lane] = md_lane_size(size, lane);
            }
            if (size) {
                b->source = md_block_create(&dl->inst->md, dl->group_id, dl->media_id, b->block_id,
                    (uint32_t)i, b->expected_size, b->cache_path, 1);
                if (!b->source) { rc = -1; break; }
                b->source->map = b->received;
                md_block_publish(b->source, md_prefix(&b->received, b->expected_size), size == b->expected_size);
            }
            if (size == b->expected_size) { b->state = MD_BLK_DONE; dl->blocks_validated++; }
        }
        if (rc) md_dl_finish(dl, -1);
        else {
            DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "%s: cache restored media=%02x%02x bytes=%llu blocks=%d/%d",
                MDL_ID, dl->media_id[0], dl->media_id[1], (unsigned long long)bytes, dl->blocks_validated, dl->num_blocks);
            md_dl_notify_progress(dl); /* Даже 0/N означает, что загрузка началась. */
            if (dl->active) {
                if (dl->blocks_validated == dl->num_blocks) md_dl_assemble(dl);
                else md_dl_begin_network(dl);
            }
        }
    } else if (dl->active) md_dl_finish(dl, -2);
    md_dl_file_release(job);
}

static void md_dl_begin(struct media_download* dl) {
    struct md_file_job* job = u_calloc(1, sizeof(*job) + (size_t)dl->num_blocks * sizeof(uint32_t));
    if (!job) { DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "%s: cache restore allocation failed", MDL_ID); md_dl_finish(dl, -1); return; }
    job->dl = dl; dl->preparing = 1;
    md_dl_run_file(job, md_restore_work, md_restore_done);
}

static void md_dl_add_local_holders(struct media_download* dl, int block, const struct media_pkt_query_resp_entry* entry) {
    for (unsigned n = 0; n < entry->num_holders; n++)
        if (topo_group_chat_key_allowed(dl->inst, dl->group_id, entry->holders[n]))
            md_candidate_seen(dl,block,entry->holders[n],"local",NULL,NULL,0,0);
    if (dl->blocks[block].num_holders) DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "%s: local catalog media=%02x%02x block=%d holders=%d",
        MDL_ID, dl->media_id[0], dl->media_id[1], block, dl->blocks[block].num_holders);
}

static void md_dl_tracked(void* arg, const struct db_async_result* result) {
    struct md_index_job* job = (void*)((char*)arg - offsetof(struct md_index_job, sql)); struct media_download* dl = job->dl;
    int current = dl->active && dl->inst->md.initialized && !dl->inst->destroying &&
        dl->inst->group_generation == dl->db_generation && topo_group_chat_key_allowed(dl->inst, dl->group_id, dl->inst->my_ed25519_pubkey);
    if (result->status || !current) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: preparation completion status=%d rc=%d current=%d: %s", MDL_ID,
            result->status, result->sqlite_code, current, result->message);
        if (dl->active) md_dl_finish(dl, !current || result->sqlite_code == SQLITE_AUTH ? -3 : -1);
    } else {
        for (int n = 0; job->sql.local_holders && n < dl->num_blocks; n++) md_dl_add_local_holders(dl, n, &job->sql.local_holders[n]);
        md_dl_begin(dl);
    }
}

static void md_dl_priority(struct media_download* dl) {
    uint64_t order = 0;
    for (struct md_download_listener* l = dl->listeners; l; l = l->next)
        if (!l->cancelled && l->manual_order && (!order || l->manual_order < order)) order = l->manual_order;
    if (dl->manual_order == order) return;
    dl->manual_order = order;
    DL_PROFILE(dl, "priority", "order=%llu", (unsigned long long)order);
    DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "%s: priority media=%02x%02x order=%llu", MDL_ID,
        dl->media_id[0], dl->media_id[1], (unsigned long long)order);
    if (dl->preparing || dl->assembling || !dl->active) return;
    if (dl->discovery == MD_DISCOVERY_QUEUED || dl->discovery == MD_DISCOVERY_WAIT) md_discovery_wake(dl->inst, dl->group_id);
    else if (order && !md_ranged(dl->blocks)) md_dl_start_discovery(dl, "manual");
    if (md_dl_schedule_pump(dl)) dl->err = -1;
}

void media_download_promote(struct UTUN_INSTANCE* inst, uint64_t group, const uint8_t media[16], void* arg, uint64_t order) {
    struct media_download* dl = md_dl_find(inst, group, media);
    for (struct md_download_listener* l = dl ? dl->listeners : NULL; l; l = l->next) {
        if (l->cancelled || l->arg != arg) continue;
        if (!l->manual_order) l->manual_order = order;
        md_dl_priority(dl); return;
    }
    DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "%s: promotion arrived after network completion", MDL_ID);
}

static int md_dl_subscribe(struct media_download* dl, uint64_t order, void (*done)(void*, int), void* arg,
    void (*progress)(void*, int, int), void* progress_arg) {
    struct md_download_listener* listener = u_calloc(1, sizeof(*listener));
    if (!listener) { DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "%s: cannot allocate download listener", MDL_ID); return -1; }
    listener->manual_order = order;
    listener->done = done; listener->arg = arg; listener->progress = progress; listener->progress_arg = progress_arg;
    listener->next = dl->listeners; dl->listeners = listener; md_dl_priority(dl);
    return 0;
}

int media_download_start(struct UTUN_INSTANCE* inst, uint64_t group_id,
                         const struct media_index_result* result,
                         const char* dest_path, const char* media_base,
                         const uint8_t author_pubkey[32],
                         void (*done_cb)(void* arg, int err), void* done_arg,
                         void (*progress_cb)(void* arg, int blocks_done, int num_blocks), void* progress_arg, uint64_t manual_order) {
    if (!inst || !result || !dest_path || !media_base || !author_pubkey || !done_cb || strlen(media_base) >= MEDIA_BASE_MAX) {
        DEBUG_ERROR(DEBUG_CATEGORY_GENERAL, "%s: start with NULL args inst=%p result=%p dest=%p base=%p cb=%p",
                    MDL_ID, (void*)inst, (void*)result, (void*)dest_path, (void*)media_base, (void*)done_cb);
        return -1;
    }
    struct media_delivery_ctx* md = &inst->md;
    int rw = db_async_can_write(inst->db_worker);
    if (!md->initialized) { DEBUG_ERROR(DEBUG_CATEGORY_GENERAL, "%s: start before media_delivery init", MDL_ID); return -1; }
    if (md_plan_managing(md,group_id,result->media_id)) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA,"%s: download refused while coordinating file=%s",MDL_ID,PROFILE_UUID(result->media_id));
        return -1;
    }
    if (!topo_group_chat_key_allowed(inst, group_id, inst->my_ed25519_pubkey)) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: start denied outside active CHAT membership group=%llx", MDL_ID,
                   (unsigned long long)group_id); return -1;
    }

    char location[MEDIA_PATH_MAX], normalized[MEDIA_PATH_MAX];
    struct TOPO_GROUP* group = topo_groups_find(inst->topo_groups, group_id);
    const char* channel = topo_groups_channel(inst->topo_groups, group_id);
    if (!group || !channel || result->file_size <= 0 || result->block_size <= 0 || result->block_size > MEDIA_BLOCK_SIZE_MAX
        || result->num_blocks <= 0 || (uint64_t)result->num_blocks > UINT32_MAX / sizeof(struct media_download_block)
        || (uint64_t)result->num_blocks > UINT32_MAX / 64
        || (result->file_size - 1) / result->block_size + 1 != result->num_blocks
        || !result->block_ids || !result->block_sigs || media_index_location(dest_path, media_base, location)
        || (!rw && media_index_set_base(inst->topo_sqlite_db, media_base)) || media_index_path(media_base, location, normalized)
        || !group_policy_member_verified(inst, channel, author_pubkey)) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "%s: invalid file geometry/path/base before download", MDL_ID); return -1;
    }
    struct media_download* existing = md_dl_find(inst, group_id, result->media_id);
    if (existing) {
        int same = !strcmp(existing->dest_path, normalized) && !memcmp(existing->author_pubkey, author_pubkey, 32) &&
            existing->file_size == result->file_size && existing->block_size == result->block_size && existing->num_blocks == result->num_blocks &&
            !memcmp(existing->content_hash, result->content_hash, 32) && !memcmp(existing->block_sigs, result->block_sigs, (size_t)result->num_blocks * 64);
        for (int n = 0; same && n < result->num_blocks; n++) same = !memcmp(existing->blocks[n].block_id, result->block_ids + (size_t)n * 16, 16);
        if (!same) {
            DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: conflicting active download ch=%s path=%s", MDL_ID, channel, normalized); return -1;
        }
        if (md_dl_subscribe(existing, manual_order, done_cb, done_arg, progress_cb, progress_arg)) return -1;
        DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "%s: joined active download ch=%s media=%02x%02x", MDL_ID, channel, result->media_id[0], result->media_id[1]);
        return 0;
    }
    struct md_index_sql tracking = {0}; memcpy(tracking.author_ed, author_pubkey, 32);
    memcpy(tracking.self, inst->my_ed25519_pubkey, 32);
    memcpy(tracking.value.media_id, result->media_id, 16); memcpy(tracking.value.content_hash, result->content_hash, 32);
    tracking.value.file_size = result->file_size;
    tracking.value.num_blocks = result->num_blocks; tracking.value.block_ids = result->block_ids;
    snprintf(tracking.channel, sizeof(tracking.channel), "%s", channel);
    snprintf(tracking.path, sizeof(tracking.path), "%s", normalized); snprintf(tracking.base, sizeof(tracking.base), "%s", media_base);
    if (!rw) {
        sqlite3* db = inst->topo_sqlite_db;
        int rc = !sqlite3_get_autocommit(db) ? SQLITE_MISUSE : sqlite3_exec(db, "BEGIN IMMEDIATE", NULL, NULL, NULL);
        int owns = !rc; if (!rc) rc = md_dl_track_write(db, &tracking);
        if (!rc) rc = sqlite3_exec(db, "COMMIT", NULL, NULL, NULL);
        if (rc) {
            DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: download preparation rejected group=%llx rc=%d", MDL_ID, (unsigned long long)group_id, rc);
            if (owns && !sqlite3_get_autocommit(db)) {
                int rollback = sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL);
                if (rollback) DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "%s: download preparation rollback rc=%d", MDL_ID, rollback);
                if (!sqlite3_get_autocommit(db)) utun_instance_stop(inst);
            }
            return -1;
        }
    }

    struct media_download* dl = u_calloc(1, sizeof(*dl));
    if (!dl) { DEBUG_ERROR(DEBUG_CATEGORY_GENERAL, "%s: u_calloc for download failed", MDL_ID); return -1; }

    memcpy(dl->media_id, result->media_id, 16);
    dl->group_id = group_id;
    snprintf(dl->dest_path, sizeof(dl->dest_path), "%s", normalized);
    if (rw) snprintf(dl->media_base, sizeof(dl->media_base), "%s", media_base);
    else if (media_index_get_base(inst->topo_sqlite_db, dl->media_base)) { u_free(dl); return -1; }
    memcpy(dl->author_pubkey, author_pubkey, 32);
    dl->num_blocks = result->num_blocks;
    dl->file_size = result->file_size;
    dl->block_size = result->block_size;
    memcpy(dl->content_hash, result->content_hash, 32);
    dl->active = 1; dl->preparing = 1;
    dl->peer_limit = chat_setting_get_int(inst, "media_download_max_peers", 4);
    if (!dl->peer_limit || dl->peer_limit > MD_REGULAR_PEERS) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: invalid peer limit=%u, using 4", MDL_ID, dl->peer_limit);
        dl->peer_limit = 4;
    }
    dl->inst = inst;
    dl->db_generation = inst->group_generation; dl->group_epoch = group->generation;

    dl->blocks = u_calloc((size_t)dl->num_blocks, sizeof(struct media_download_block));
    dl->block_sigs = u_malloc((size_t)dl->num_blocks * 64);
    if (!dl->blocks || !dl->block_sigs) {
        DEBUG_ERROR(DEBUG_CATEGORY_GENERAL, "%s: alloc blocks/sigs failed", MDL_ID);
        u_free(dl->blocks); u_free(dl->block_sigs); u_free(dl); return -1;
    }
    for (int i = 0; i < dl->num_blocks; i++) {
        memcpy(dl->blocks[i].block_id, result->block_ids + (size_t)i * 16, 16);
        dl->blocks[i].state = MD_BLK_IDLE;
        dl->blocks[i].holder_idx = -1;
        int64_t start = (int64_t)i * dl->block_size;
        int64_t rem = dl->file_size > 0 ? dl->file_size - start : 0;
        dl->blocks[i].expected_size = (uint32_t)((rem > 0 && rem < dl->block_size) ? rem : dl->block_size);
        if (media_index_block_path(dl->media_base, channel, dl->media_id, dl->content_hash, (unsigned)i,
            dl->blocks[i].block_id, dl->blocks[i].cache_path)) { u_free(dl->blocks); u_free(dl->block_sigs); u_free(dl); return -1; }
    }
    memcpy(dl->block_sigs, result->block_sigs, (size_t)dl->num_blocks * 64);

    /* регистрация в очереди */
    if (!md->downloads) {
        md->downloads = queue_new(inst->ua, 256, offsetof(struct media_download, group_id), MEDIA_DOWNLOAD_KEY_SIZE, "md_dl");
        if (!md->downloads) { DEBUG_ERROR(DEBUG_CATEGORY_GENERAL, "%s: queue_new(downloads) failed", MDL_ID); u_free(dl->blocks); u_free(dl->block_sigs); u_free(dl); return -1; }
    }
    struct ll_entry* qe = queue_entry_new(sizeof(struct media_download));
    if (!qe) { DEBUG_ERROR(DEBUG_CATEGORY_GENERAL, "%s: queue_entry_new(download) failed", MDL_ID); u_free(dl->blocks); u_free(dl->block_sigs); u_free(dl); return -1; }
    memcpy(qe->data, dl, sizeof(*dl));
    u_free(dl);
    dl = (struct media_download*)qe->data;
    dl->entry = qe;
    dl->refs = 1;
    dl->destination = media_delivery_reserve_base(inst, dl->dest_path, dl->media_base);
    if (!dl->destination) {
        media_delivery_release(inst, dl->destination);
        u_free(dl->blocks); u_free(dl->block_sigs); queue_entry_free(qe); return -1;
    }
    for (int i = 0; i < dl->num_blocks; i++) {
        struct media_download_block* b = &dl->blocks[i];
        b->cache_hold = media_delivery_reserve_base(inst, b->cache_path, dl->media_base);
        if (!b->cache_hold) { md_dl_release(dl); return -1; }
    }
    if (md_dl_subscribe(dl, manual_order, done_cb, done_arg, progress_cb, progress_arg)) {
        md_dl_release(dl); return -1;
    }
    struct md_download_listener* listener = dl->listeners;
    if (queue_data_put_with_index(md->downloads, qe)) {
        dl->listeners = NULL; u_free(listener); md_dl_release(dl); return -1;
    }
    int local_catalog = group_policy_member_role_key(inst, channel, inst->my_ed25519_pubkey, GROUP_MEMBER_SUPERNODE) == 1;
    if (rw) {
        size_t bytes = local_catalog ? (size_t)dl->num_blocks * sizeof(struct media_pkt_query_resp_entry) : 0;
        struct md_index_job* job = u_calloc(1, sizeof(*job) + bytes);
        if (!job) { DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "%s: download preparation allocation failed", MDL_ID); md_dl_finish(dl, -1); return 0; }
        job->dl = dl; job->sql = tracking; job->sql.blocks = dl->blocks; job->sql.value.block_ids = NULL;
        if (local_catalog) {
            job->sql.value.num_blocks = dl->num_blocks;
            job->sql.local_holders = (void*)job->ids;
            for (int n = 0; n < dl->num_blocks; n++) memcpy(job->sql.local_holders[n].block_id, dl->blocks[n].block_id, 16);
        }
        dl->refs++;
        db_async_run(inst->db_worker, &(struct db_async_task){.name="download preparation", .mode=DB_ASYNC_WRITE, .data=&job->sql,
            .guard=md_dl_sql_current, .work=md_dl_track_write, .done=md_dl_tracked, .cleanup=md_dl_index_cleanup});
        return 0;
    }
    for (int n = 0; local_catalog && n < dl->num_blocks; n++) {
        struct media_pkt_query_resp_entry entry;
        memcpy(entry.block_id, dl->blocks[n].block_id, 16);
        if (md_query_holders_read(inst->topo_sqlite_db, tracking.self, channel, tracking.self, dl->media_id, &entry)) break;
        md_dl_add_local_holders(dl, n, &entry);
    }
    md_dl_begin(dl);
    return 0;
}

void media_download_peer_closed(struct UTUN_INSTANCE* inst, uint64_t group, const uint8_t peer[32]) {
    for (struct ll_entry* e = inst->md.downloads ? inst->md.downloads->head : NULL; e; e = e->next) {
        struct media_download* dl = (struct media_download*)e->data;
        if (dl->group_id != group || dl->assembled) continue;
        int affected = dl->discovery == MD_DISCOVERY_DISABLED && dl->query_deadline_tb &&
            !memcmp(dl->query_peer, peer, sizeof(dl->query_peer));
        if (affected) dl->query_deadline_tb = 0;
        for (int i = 0; i < MD_SEARCH_MAX; i++) {
            struct md_pull* w = dl->checks+i;
            if (!w->started || memcmp(dl->blocks[w->block].holders[w->holder],peer,32)) continue;
            MD_EVENT(w->id,"result","result=closed pos=0");
            w->started = 0;
            affected = 1;
        }
        for (int i = 0; i < MD_MAX_PEERS; i++) {
            struct md_pull* w = dl->extra+i;
            if (!w->started || memcmp(dl->blocks[w->block].holders[w->holder], peer, 32)) continue;
            dl->blocks[w->block].holder_retry[w->holder] = get_time_tb()+md_dl_stall_tb(inst);
            MD_EVENT(w->id, "result", "result=closed pos=%u", w->pos);
            md_drop_extra(dl, w, 0);
            affected = 1;
        }
        for (int i = 0; i < dl->num_peers; i++) {
            struct media_download_peer* p = &dl->peers[i];
            if (memcmp(p->ed, peer, sizeof(p->ed))) continue;
            if (p->cm_handle) { conn_mgr_close(p->cm_handle); p->cm_handle = NULL; }
            p->connected = 0; p->pending_event = CONN_EVENT_DOWN + 1; affected = 1;
        }
        if (!affected) continue;
        DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "%s: router closed group=%llx peer=%s; defer download failover", MDL_ID,
                   (unsigned long long)group, sc_public_key_hex(peer, (char[65]){0}));
        if (!dl->pump_timer) dl->pump_timer = uasync_call_soon(inst->ua, dl, md_dl_pump_cb);
        if (!dl->pump_timer) { DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "%s: cannot schedule closed peer", MDL_ID); dl->err = -1; }
    }
}

void media_download_route_changed(struct TOPO_GROUP* group, const uint8_t ed[32], int event, void* arg) {
    (void)arg;
    struct media_delivery_ctx* md = &group->instance->md;
    if (!md->initialized || group->stopping) return;
    for (struct ll_entry* e = md->downloads ? md->downloads->head : NULL; e; e = e->next) {
        struct media_download* dl = (void*)e->data;
        if (dl->group_id != group->group_id || dl->preparing || dl->assembled || dl->assembling) continue;
        int author = !memcmp(dl->author_pubkey, ed, 32);
        int wake = author && dl->discovery != MD_DISCOVERY_DISABLED && !md_dl_author_online(dl);
        if (event != TOPO_NODE_EVENT_REMOVE && topo_node_best_path(topo_node_find_by_ed(group, ed))) {
            if (author && event == TOPO_NODE_EVENT_NEW) dl->status_at = 0;
            for (int bi = 0; bi < dl->num_blocks; bi++) {
                struct media_download_block* b = dl->blocks+bi;
                if (!b->waiting_until) continue;
                int h = 0;
                while (h < b->num_holders && memcmp(b->holders[h], ed, 32)) h++;
                if (!author && h == b->num_holders) continue;
                if (event == TOPO_NODE_EVENT_UPDATE && b->waiting_until <= get_time_tb()+10000) continue;
                DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "swarm route wake block=%d peer=%s event=%d due_tb=%llu", bi,
                            sc_public_key_hex(ed, (char[65]){0}), event, (unsigned long long)b->waiting_until);
                b->waiting_until = b->retry_at_tb = get_time_tb();
                wake = 1;
            }
        }
        if (wake && md_dl_schedule_pump(dl)) dl->err = -1;
    }
}

int media_download_cancel_group_object(struct UTUN_INSTANCE* inst, uint64_t group, const uint8_t media_id[16]) {
    struct media_download* dl = md_dl_find(inst, group, media_id);
    if (!dl) { DEBUG_WARN(DEBUG_CATEGORY_GENERAL, "%s: cancel — download not found", MDL_ID); return -1; }

    DEBUG_INFO(DEBUG_CATEGORY_GENERAL, "%s: download cancelled", MDL_ID);
    md_dl_finish(dl, -2);
    return 0;
}

int media_download_cancel(struct UTUN_INSTANCE* inst, const uint8_t* media_id, const uint8_t* block_id, uint32_t chunk) {
    (void)block_id; (void)chunk;
    return media_download_cancel_group_object(inst, 0, media_id);
}

int media_download_unsubscribe(struct UTUN_INSTANCE* inst, uint64_t group, const uint8_t media_id[16], void* arg) {
    struct media_download* dl = md_dl_find(inst, group, media_id);
    if (!dl) return -1;
    struct md_download_listener* listener = dl->listeners;
    while (listener && (listener->cancelled || listener->arg != arg)) listener = listener->next;
    if (!listener) return -1;
    listener->cancelled = 1; md_dl_priority(dl);
    DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "%s: cancelled request group=%llx media=%02x%02x", MDL_ID,
        (unsigned long long)group, media_id[0], media_id[1]);
    dl->refs++;
    md_dl_notify_cancelled(dl);
    md_dl_release(dl);
    return 0;
}

/* ── дамп состояния (для отладки/тестов) ── */

void md_dl_dump(struct media_download* dl) {
    if (!dl) return;
    DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "%s: dump media=%02x%02x... blocks=%d validated=%d inflight=%d active=%d attempts_budget=%d",
               MDL_ID, dl->media_id[0], dl->media_id[1], dl->num_blocks, dl->blocks_validated, dl->inflight, dl->active,
               dl->inst ? md_dl_max_attempts(dl->inst) : 0);
    for (int bi = 0; bi < dl->num_blocks; bi++) {
        struct media_download_block* b = &dl->blocks[bi];
        DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "%s:   blk=%d state=%d holders=%d hidx=%d attempts=%d bytes=%u/%u",
                   MDL_ID, bi, b->state, b->num_holders, b->holder_idx, b->attempts, b->bytes_received, b->expected_size);
    }
}
