/* Наблюдатель media_uplink_node. Один процесс и один uasync на участника.
 * Срезы каждые 100 мс дополняются проверкой каждого допуска. Это позволяет
 * отличить новый пакет сверх лимита от снижения лимита при занятом окне. */
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include "etcp.h"
#include "etcp_adaptive.h"
#include "etcp_api.h"
#include "etcp_connections.h"
#include "etcp_router.h"
#include "pkt_normalizer.h"
#include "utun_instance.h"
#include "debug_config.h"

#define TRACE(...) DEBUG_TRACE(DEBUG_CATEGORY_ETCP_DUMP, "MD_FLIGHT " __VA_ARGS__)
#define PEER " peer=%016" PRIx64 " conn=%" PRIx64 " gen=%u"
#define KEY(c) (c)->peer_node_id, (c)->diagnostic_id, (c)->reset_count

static __thread struct UTUN_INSTANCE* owner;
static __thread void* timer;
static __thread unsigned admitted, reserved, routed;
static etcp_recv_fn receive_route;

int __real_etcp_router_init(struct UTUN_INSTANCE*);
void __real_etcp_router_destroy(struct UTUN_INSTANCE*);
int __real_queue_data_put_with_index(struct ll_queue*, struct ll_entry*);
struct ETCP_TX_ATTEMPT* __real_etcp_tx_prepare(struct ETCP_LINK*, struct INFLIGHT_PACKET*);
void __real_etcp_link_update_inflight_lim(struct ETCP_LINK*, uint32_t);
const char* __real_adaptive_ack(struct adaptive_path*, struct ETCP_LINK*, const struct adaptive_group*, struct adaptive_decision*);
void media_flight_rx(struct ETCP_CONN*, const struct ll_entry*);

static void receive(struct ETCP_CONN* c, struct ll_entry* e) {
    media_flight_rx(c, e);
    receive_route(c, e);
}

static void snapshot_conn(struct ETCP_CONN* c, uint64_t t) {
    unsigned pairs = 0, packets = 0;
    uint64_t payload = 0;
    for (struct ll_entry* i = c->transit_queues ? c->transit_queues->head : NULL; i; i = i->next) {
        const struct TRANSIT_QUEUE* q = (const void*)i;
        if (!q->q->head) continue;
        const struct SVC_ROUTE_HDR* h = (const void*)q->q->head->dgram;
        ++pairs;
        packets += q->q->count;
        payload += q->payload_bytes;
        TRACE("t=%" PRIu64 " kind=transit" PEER " src=%016" PRIx64 " dst=%016" PRIx64 " svc=%u epoch=%" PRIx64
              " seq=%u flags=%u packets=%d payload=%" PRIu64 " stored=%zu head_ms=%" PRIu64,
              t, KEY(c), q->src_node_id, q->dst_node_id, h->svc_id, h->reset_id, h->seq, h->flags,
              q->q->count, q->payload_bytes, q->q->total_bytes, (t / 100 - q->head_since_tb) / 10);
    }
    const struct PKTNORM* pn = c->normalizer;
    unsigned waiting = 0;
    for (const struct queue_waiter* w = c->send_input_q->waiter_head; w; w = w->next) ++waiting;
    TRACE("t=%" PRIu64 " kind=conn" PEER " pairs=%u transit_n=%u transit=%" PRIu64 " waiters=%u input_n=%d input=%zu"
          " packed=%u fragments_n=%d fragments=%zu next=%u send_n=%d send=%zu ack_n=%d ack=%zu used=%u limit=%u"
          " acked=%u reorder_n=%d reorder=%zu output=%zu partial=%u unpacked=%zu",
          t, KEY(c), pairs, packets, payload, waiting, c->send_input_q->count, c->send_input_q->total_bytes,
          pn ? pn->data_ptr : 0, c->input_queue->count, c->input_queue->total_bytes,
          c->input_queue->head ? c->input_queue->head->len : 0, c->input_send_q->count, c->input_send_q->total_bytes,
          c->input_wait_ack->count, c->input_wait_ack->total_bytes, c->unacked_bytes, c->optimal_inflight,
          c->bytes_sent_total, c->recv_q->count, c->recv_q->total_bytes, c->output_queue->total_bytes,
          pn && pn->recvpart ? pn->recvpart->len : 0, pn ? pn->output->total_bytes : 0);
    for (struct ETCP_LINK* l = c->links; l; l = l->next) {
        const struct ETCP_TX_ATTEMPT* a = l->attempts ? (const void*)l->attempts->head : NULL;
        TRACE("t=%" PRIu64 " kind=link" PEER " link=%" PRIu64 " up=%u init=%u retiring=%u packets=%u used=%u limit=%u rtt_tb=%u"
              " pacing=%u retries=%u pending_ack=%d oldest_ms=%" PRIu64,
              t, KEY(c), l->diagnostic_id, l->link_status, l->initialized, l->policy_retiring,
              l->inflight_packets, l->inflight_bytes, l->inflight_lim_bytes,
              l->rtt_last, l->bbr_pacing_rate, l->queued_retries, queue_entry_count(l->ack_q),
              a && a->sent_at_us && a->sent_at_us <= t ? (t - a->sent_at_us) / 1000 : 0);
    }
}

static void snapshot_route(struct ETCP_ROUTER_CONN* r, uint64_t t) {
    if (r->closed || !(r->send_q->count || r->inflight_q->count || r->recv_q->count ||
                       r->rx_decoding || r->incoming_q->count || r->send_request)) return;
    struct ETCP_ROUTER_TX_STATS s;
    if (etcp_router_tx_stats_key(owner, r->group_id, r->remote_ed, r->svc_id, t, &s)) {
        DEBUG_ERROR(DEBUG_CATEGORY_ETCP_DUMP, "inflight snapshot failed svc=%u", r->svc_id);
        return;
    }
    // Номер в очереди на освобождение входа. У уже разбуженного callback места в списке нет.
    unsigned pos = 0;
    uint64_t waiter = 0;
    if (r->send_waiter_q) {
        for (struct ll_entry* e = owner->connections->head; e; e = e->next) {
            const struct ETCP_CONN* c = ((struct conn_queue_entry*)e->data)->conn;
            if (c && c->send_input_q == r->send_waiter_q) { waiter = c->diagnostic_id; break; }
        }
        for (struct queue_waiter* w = waiter ? r->send_waiter_q->waiter_head : NULL; w; w = w->next) {
            ++pos;
            if (w == r->send_waiter.internal) break;
        }
    }
    TRACE("t=%" PRIu64 " kind=route dst=%016" PRIx64 " svc=%u epoch=%" PRIx64 " remote=%" PRIx64
          " seq=%u queued_n=%u queued=%" PRIu64 " head=%u wait_us=%" PRIu64 " preparing=%" PRIu64 " crypto=%u"
          " waiter=%" PRIx64 " pos=%u deferred=%d blocked=%d busy=%d ready=%d no_route=%d used=%" PRIu64
          " packets=%u packet_limit=%u age_us=%" PRIu64 " pair=%" PRIu64 " limit=%" PRIu64
          " reported=%u acked=%" PRIu64 " rx_n=%d rx=%zu decoding=%u incoming_n=%d incoming=%zu",
          t, r->remote_node_id, r->svc_id, s.local_epoch, s.peer_epoch, r->tx_sent, s.queued_packets, s.queued_bytes,
          r->send_q->head ? r->send_q->head->len : 0, s.queued_age_us, r->prepared_bytes, r->crypto_waiting,
          waiter, r->send_waiter.internal ? pos : 0, !!r->send_waiter.call_soon_id,
          s.pair_blocked, s.receive_busy, s.ready, s.no_route, s.inflight_bytes, s.inflight_packets, r->inflight_limit,
          s.inflight_age_us, s.pair_inflight_bytes, s.pair_window_bytes, s.transit_bytes, s.acked_bytes,
          r->recv_q->count, r->recv_q->total_bytes, r->rx_decoding, r->incoming_q->count, r->incoming_q->total_bytes);
}

static void snapshot(void* arg) {
    uint64_t t = get_time_us();
    TRACE("t=%" PRIu64 " kind=tick admitted=%u reserved=%u routed=%u crypto_jobs=%zu",
          t, admitted, reserved, routed, etcp_router_crypto_pending(owner));
    for (struct ll_entry* e = owner->connections->head; e; e = e->next) {
        struct ETCP_CONN* c = ((struct conn_queue_entry*)e->data)->conn;
        if (c && !c->close_requested && c->peer_node_id && c->send_input_q) snapshot_conn(c, t);
    }
    for (struct ll_entry* i = owner->router_conns->head; i; i = i->next) snapshot_route((void*)i, t);
    timer = uasync_set_timeout(owner->ua, 1000, arg, snapshot, "media_inflight");
    if (!timer) DEBUG_ERROR(DEBUG_CATEGORY_ETCP_DUMP, "inflight snapshot timer failed");
}

int __wrap_etcp_router_init(struct UTUN_INSTANCE* inst) {
    int rc = __real_etcp_router_init(inst);
    if (!rc && getenv("UTUN_MEDIA_INFLIGHT_LAB")) {
        owner = inst;
        receive_route = inst->api_bindings.callbacks[ETCP_ID_SVC_ROUTE];
        if (etcp_bind(inst, ETCP_ID_SVC_ROUTE, receive))
            DEBUG_ERROR(DEBUG_CATEGORY_ETCP_DUMP, "inflight RX observer registration failed");
        snapshot(inst);
    }
    return rc;
}

void __wrap_etcp_router_destroy(struct UTUN_INSTANCE* inst) {
    if (owner && owner == inst) {
        if (timer) uasync_cancel_timeout(inst->ua, timer);
        timer = NULL;
        owner = NULL;
    }
    __real_etcp_router_destroy(inst);
}

// При возврате фрагмента на повтор unacked_bytes не увеличивается. В router_inflight_q попадают только первые отправки.
int __wrap_queue_data_put_with_index(struct ll_queue* q, struct ll_entry* e) {
    if (!owner || !q || !e || !q->name) return __real_queue_data_put_with_index(q, e);
    if (!strcmp(q->name, "input_send_q") && q->callback_arg && !((struct INFLIGHT_PACKET*)e)->retrans_req_count) {
        const struct ETCP_CONN* c = q->callback_arg;
        uint64_t after = (uint64_t)c->unacked_bytes + e->len;
        unsigned seq = ((struct INFLIGHT_PACKET*)e)->seq;
        int rc = __real_queue_data_put_with_index(q, e);
        if (!rc) {
            ++admitted;
            if (after > c->optimal_inflight)
                TRACE("t=%" PRIu64 " kind=over layer=conn" PEER " link=0 seq=%u used=%" PRIu64 " limit=%u",
                      get_time_us(), KEY(c), seq, after, c->optimal_inflight);
        }
        return rc;
    }
    if (strcmp(q->name, "router_inflight_q")) return __real_queue_data_put_with_index(q, e);
    int rc = __real_queue_data_put_with_index(q, e);
    if (rc) return rc;
    for (struct ll_entry* i = owner->router_conns->head; i; i = i->next) {
        struct ETCP_ROUTER_CONN* r = (void*)i;
        if (r->inflight_q != q) continue;
        struct ETCP_ROUTER_TX_STATS s;
        const struct ROUTER_INFLIGHT* f = (const void*)e;
        uint64_t t = get_time_us();
        if (etcp_router_tx_stats_key(owner, r->group_id, r->remote_ed, r->svc_id, t, &s)) {
            DEBUG_ERROR(DEBUG_CATEGORY_ETCP_DUMP, "inflight admission snapshot failed svc=%u", r->svc_id);
            break;
        }
        ++routed;
        if (s.pair_inflight_bytes > s.pair_window_bytes || s.inflight_packets > r->inflight_limit || r->svc_id == ETCP_RT_ID_MEDIA_DELIVERY)
            TRACE("t=%" PRIu64 " kind=admit dst=%016" PRIx64 " svc=%u epoch=%" PRIx64 " seq=%u bytes=%u wait_us=%" PRIu64
                  " packets=%u packet_limit=%u used=%" PRIu64 " pair=%" PRIu64 " limit=%" PRIu64,
                  t, r->remote_node_id, r->svc_id, s.local_epoch, f->seq, e->len, t - f->enqueued_us,
                  s.inflight_packets, r->inflight_limit, s.inflight_bytes, s.pair_inflight_bytes, s.pair_window_bytes);
        break;
    }
    return rc;
}

struct ETCP_TX_ATTEMPT* __wrap_etcp_tx_prepare(struct ETCP_LINK* l, struct INFLIGHT_PACKET* p) {
    struct ETCP_TX_ATTEMPT* a = __real_etcp_tx_prepare(l, p);
    if (owner && a) {
        ++reserved;
        if (l->inflight_bytes > l->inflight_lim_bytes)
            TRACE("t=%" PRIu64 " kind=over layer=link" PEER " link=%" PRIu64 " seq=%u used=%u limit=%u",
                  get_time_us(), KEY(l->etcp), l->diagnostic_id, p->seq, l->inflight_bytes, l->inflight_lim_bytes);
    }
    return a;
}

void __wrap_etcp_link_update_inflight_lim(struct ETCP_LINK* l, uint32_t limit) {
    uint32_t before = l ? l->inflight_lim_bytes : 0;
    __real_etcp_link_update_inflight_lim(l, limit);
    if (owner && l && l->inflight_lim_bytes < before &&
        (l->inflight_bytes > l->inflight_lim_bytes || l->etcp->unacked_bytes > l->etcp->optimal_inflight))
        TRACE("t=%" PRIu64 " kind=cut" PEER " link=%" PRIu64 " before=%u used=%u limit=%u unacked=%u budget=%u",
              get_time_us(), KEY(l->etcp), l->diagnostic_id, before, l->inflight_bytes, l->inflight_lim_bytes,
              l->etcp->unacked_bytes, l->etcp->optimal_inflight);
}

// Опора RTT и пробное окно могут измениться в одном ACK. Периодический срез теряет порядок этих решений.
const char* __wrap_adaptive_ack(struct adaptive_path* u, struct ETCP_LINK* l, const struct adaptive_group* g, struct adaptive_decision* d) {
    if (!owner) return __real_adaptive_ack(u, l, g, d);
    const struct bbr_udp_probe* p = &l->bbr->udp;
    uint32_t before = l->inflight_lim_bytes, base = p->baseline_us, rate = p->safe_rate, test = u->test_us;
    const char* action = __real_adaptive_ack(u, l, g, d);
    if (!action && before == l->inflight_lim_bytes && base == p->baseline_us && rate == p->safe_rate) return action;
    // Данные раунда заполняются только при непустом результате adaptive_ack.
    struct adaptive_decision empty = {0};
    if (!action) d = &empty;
    TRACE("t=%" PRIu64 " kind=bbr" PEER " link=%" PRIu64 " action=%s before=%u limit=%u used=%u safe_cwnd=%u"
          " rate_before=%u rate=%u pace=%u base_before=%u base=%u test_before=%u test=%u planned=%u candidate=%u"
          " hold=%u jitter=%u extra=%u mss=%u overhead=%u min_rtt=%u max_rtt=%u queue=%u rising=%d reverse=%d"
          " prior_tx=%u prior_rx=%u tx=%u rx=%u error=%u busy=%d tx_us=%" PRIu64 " rx_us=%" PRIu64 " window_us=%" PRIu64,
          get_time_us(), KEY(l->etcp), l->diagnostic_id, action ? action : "ack", before, l->inflight_lim_bytes,
          l->inflight_bytes, p->safe_cwnd, rate, p->safe_rate, l->bbr_pacing_rate, base, p->baseline_us, test, u->test_us,
          u->test_window, u->candidate_us, u->hold_us, u->jitter_us, u->extra, l->etcp->normalizer->frag_size, l->bbr->line_overhead,
          d->round.min_rtt_us, d->round.max_rtt_us, d->round.queue_us, d->rising, d->reverse, d->prior_tx, d->prior_rx,
          d->sample.tx, d->sample.rx, u->error_Bps, d->sample.busy, d->sample.tx_us, d->sample.rx_us, d->sample.window_us);
    return action;
}
