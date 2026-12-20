/* Четыре настоящих роутера A → B → C → D. Меняем время обслуживания
 * send_input_q на B/C, меняем задержку обратного пути от 20 до 65 мс. Потерь нет.
 * Задать ROUTER_PRESSURE_CSV для записи срезов каждые 10 модельных мс. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "etcp.h"
#include "etcp_router.h"
#include "topo_group.h"
#include "utun_instance.h"
#include "test_clock.h"
#include "router_wire_observer.h"
#include "../lib/debug_config.h"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL %d at %u ms: %s\n", __LINE__, tick, #x); exit(1); } } while (0)
enum { A, B, C, D, N, SERVICE = 0x71, BLOCK = 4096, DELAY = 128 };
static struct UTUN_INSTANCE nodes[N];
static struct TOPO_GROUPS groups[N];
static struct ETCP_CONN links[N][N];
static struct ETCP_LINK paths[N][N];
static struct bbr model;
static struct UASYNC* ua;
static unsigned latency = 40, ack_due, first_data;
static const char* stage;
static unsigned tick, sent[2], delivered[2], due[N], controls, overhead, frames, notices, initial_window;
static struct ll_queue* delayed[DELAY];
static FILE* csv;

// В этой модели нет сокетов и рабочих потоков. За шаг проходят ровно 1000 мкс,
// даже если процесс был вытеснен. Таймеры и очереди обрабатывает обычный uasync.
#ifdef __linux__
static uint64_t clock_ms = 100000;
int __real_clock_gettime(clockid_t id, struct timespec* ts);
int __wrap_clock_gettime(clockid_t id, struct timespec* ts) {
    if (id != CLOCK_BOOTTIME && id != CLOCK_MONOTONIC) return __real_clock_gettime(id, ts);
    ts->tv_sec = clock_ms/1000;
    ts->tv_nsec = clock_ms%1000 * 1000000;
    return 0;
}
#endif

static void advance(void) {
#ifdef __linux__
    uasync_poll(ua, 0);
    ++clock_ms;
    uasync_poll(ua, 0);
#else
    test_clock_run_for(ua, 10);
#endif
}

static void receive(struct ETCP_CONN* link, struct ll_entry* e) {
    if (e->len != ROUTER_SVC_HDR_SIZE) {
        CHECK(link->instance == &nodes[D]);
        unsigned svc = e->dgram[0] - SERVICE;
        CHECK(svc < 2 && e->len == ROUTER_SVC_HDR_SIZE + BLOCK);
        uint32_t seq;
        memcpy(&seq, e->dgram + ROUTER_SVC_HDR_SIZE, sizeof(seq));
        CHECK(seq == delivered[svc]++);
    }
    queue_dgram_free(e);
    queue_entry_free(e);
}

static struct ETCP_ROUTER_CONN* channel(unsigned svc) {
    return etcp_router_conn_get_key(&nodes[A], TOPO_GROUP_UTUN, nodes[D].my_ed25519_pubkey, SERVICE + svc);
}

static void setup(void) {
    ua = uasync_create();
    CHECK(ua);
    for (unsigned i = 0; i < DELAY; ++i) CHECK((delayed[i] = queue_new(ua, 0, 0, 0, "delayed")));
    for (unsigned i = 0; i < N; ++i) {
        struct UTUN_INSTANCE* n = &nodes[i];
        CHECK(!sc_identity_generate(n->my_keys.public_key, n->my_keys.private_key, n->my_ed25519_pubkey, n->my_ed25519_privkey));
        n->node_id = sc_derive_node_id_from_pubkey(n->my_keys.public_key);
        n->ua = ua;
        n->topo_groups = &groups[i];
        groups[i].instance = n;
        groups[i].group_list = queue_new(ua, 16, 0, 8, "groups");
        CHECK(groups[i].group_list && !etcp_router_init(n));
        CHECK(!etcp_router_bind(n, SERVICE, receive) && !etcp_router_bind(n, SERVICE + 1, receive));
    }
    model.bw_hi[0] = BW_UNIT; // 1 МБ/с на старте.
    model.bw_lo = UINT32_MAX;
    for (int i = 0; i < N; ++i) {
        struct TOPO_GROUP* g = (void*)queue_entry_new(sizeof(*g) - sizeof(g->ll));
        CHECK(g);
        g->instance = &nodes[i]; g->group_id = TOPO_GROUP_UTUN; g->group_type = TOPO_GROUP_TYPE_UTUN;
        g->nodes = queue_new(ua, 16, offsetof(struct TOPO_GROUP_NODE, node_id) - sizeof(struct ll_entry), 8, "nodes");
        CHECK(g->nodes && !queue_data_put_with_index(groups[i].group_list, &g->ll));
        for (int j = 0; j < N; ++j) {
            struct TOPO_GROUP_NODE* node = (void*)queue_entry_new(sizeof(*node) - sizeof(node->ll));
            CHECK(node);
            node->node_id = nodes[j].node_id;
            uint32_t id;
            CHECK(!topo_address_short(nodes[j].my_ed25519_pubkey, &id));
            topo_address_attach(g, node, nodes[j].my_ed25519_pubkey, id);
            CHECK(!queue_data_put_with_index(g->nodes, &node->ll));
            if (i == j) continue;
            int dir = j > i ? 1 : -1;
            struct ETCP_CONN* out = &links[i][i + dir];
            if (!out->instance) {
                struct UTUN_INSTANCE* peer = &nodes[i + dir];
                out->instance = &nodes[i]; out->peer_node_id = peer->node_id;
                memcpy(out->peer_ed25519_pubkey, peer->my_ed25519_pubkey, 32);
                memcpy(out->crypto_ctx.peer_public_key, peer->my_keys.public_key, 32);
                out->links_up = 1; out->rtt_last = 100;
                out->links = &paths[i][i+dir];
                *out->links = (struct ETCP_LINK){.initialized=1, .link_status=1, .bbr=&model, .bbr_pacing_rate=1000000};
                out->send_input_q = queue_new(ua, 0, 0, 0, "wire");
                CHECK(out->send_input_q);
                queue_set_waiter_defer(out->send_input_q, 1);
            }
            struct topo_hop hops[N] = {0};
            int n = 0;
            for (int k = j; k != i; k -= dir) {
                hops[n].id = nodes[k].node_id;
                memcpy(hops[n++].ed, nodes[k].my_ed25519_pubkey, 32);
            }
            CHECK(!topo_group_add_path(node, out, hops, n, (n-1)*150));
        }
    }
}

static void cleanup(void) {
    for (int i = 0; i < N; ++i) {
        etcp_router_destroy(&nodes[i]);
        for (int j = 0; j < N; ++j) if (links[i][j].instance) {
            etcp_router_transit_queues_destroy(&links[i][j]);
            queue_clear(links[i][j].send_input_q);
            queue_free(links[i][j].send_input_q);
        }
        struct TOPO_GROUP* g = (void*)queue_data_get(groups[i].group_list);
        while (g->nodes->head) {
            struct TOPO_GROUP_NODE* n = (void*)queue_data_get(g->nodes);
            topo_address_detach(g, n);
            topo_nodeq_clear_paths(n);
            queue_entry_free(&n->ll);
        }
        queue_free(g->nodes); queue_entry_free(&g->ll); queue_free(groups[i].group_list);
    }
    for (int i = 0; i < DELAY; ++i) { queue_clear(delayed[i]); queue_free(delayed[i]); }
    uasync_poll(ua, 0);
    CHECK(ua->timer_alloc_count == ua->timer_free_count);
    uasync_destroy(ua, 0);
}

static void inject(int from, int to, struct ll_entry* e) {
    CHECK(nodes[to].api_bindings.callbacks[e->dgram[0]]);
    nodes[to].api_bindings.callbacks[e->dgram[0]](&links[to][from], e);
}

static void release(struct ll_entry* e) {
    queue_dgram_free(e);
    queue_entry_free(e);
}

// Реальный конверт A → B. Направление A → C использует тот же физический выход B.
static struct ll_entry* via_a(unsigned src, unsigned dst, unsigned svc) {
    struct SVC_ROUTE_HDR h = {.cmd=ETCP_ID_SVC_ROUTE, .svc_id=svc, .reset_id=123+svc, .peer_reset_id=42};
    topo_group_utun_wire_id(h.group_key, TOPO_GROUP_UTUN);
    size_t size = ROUTER_FIXED_FIELDS + (src == A ? 3 : 4)*ROUTER_FULL_ADDRESS_SIZE + 1 + BLOCK;
    struct ll_entry* e = ll_alloc_lldgram(size);
    CHECK(e);
    memcpy(e->dgram, &h, ROUTER_FIXED_FIELDS);
    size_t pos = ROUTER_FIXED_FIELDS;
    unsigned ids[] = {src, dst, src, A};
    for (unsigned i = 0; i < (src == A ? 3 : 4); ++i) {
        if (i == 2) e->dgram[pos++] = src == A ? 1 : 2;
        CHECK(topo_address_write(e->dgram + pos, size-pos, NULL, nodes[ids[i]].my_ed25519_pubkey,
                                 TOPO_ADDRESS_FULL) == ROUTER_FULL_ADDRESS_SIZE);
        pos += ROUTER_FULL_ADDRESS_SIZE;
    }
    memset(e->dgram+pos, 0, BLOCK);
    e->len = size;
    return e;
}

static struct ll_entry* packet(unsigned dst, unsigned svc) {
    return via_a(A, dst, svc);
}

/* Эпизод с n01. За занятым выходом стоят короткие DATA одной пары и трафик других пар.
 * Разрешаем ровно одну передачу за освобождение. Проверяем каждое место, а не только итог. */
static void check_short_packets(int mixed) {
    struct ll_queue* output = links[B][C].send_input_q;
    CHECK(!output->count && !queue_data_put(output, packet(C, SERVICE)));
    enum { SHORT = 12, BULK = 3 };
    for (unsigned i = 0; i < SHORT; ++i) {
        struct ll_entry* data = packet(D, SERVICE);
        data->len -= BLOCK - 8;
        ((struct SVC_ROUTE_HDR*)data->dgram)->seq = i;
        inject(A, B, data);
        if (!mixed) continue;
        struct ll_entry* nat = via_a(D, C, ETCP_RT_ID_NAT_DETECTION);
        nat->len -= BLOCK - 189;
        ((struct SVC_ROUTE_HDR*)nat->dgram)->seq = i;
        inject(A, B, nat);
        if (i < BULK) inject(A, B, packet(C, SERVICE));
    }
    struct TRANSIT_QUEUE* first = (void*)links[B][C].transit_queues->head;
    CHECK(first->q->count == SHORT && first->payload_bytes == SHORT * 8 && first->q->total_bytes > SHORT * 8);
    for (int i = 0; i < 80; ++i) advance();
    CHECK(output->count == 1 && first->q->count == SHORT);
    release(queue_data_get(output));
    unsigned data = 0, nat = 0, bulk = 0, last = 0, total = SHORT + (mixed ? SHORT + BULK : 0);
    for (unsigned slot = 1; slot <= total; ++slot) {
        advance();
        CHECK(output->count == 1);
        struct ll_entry* wire = queue_data_get(output);
        struct ll_entry* obs = test_router_observe(wire, &groups[B], NULL, NULL);
        CHECK(obs);
        const struct SVC_ROUTE_HDR* h = (const void*)obs->dgram;
        if (h->svc_id == ETCP_RT_ID_NAT_DETECTION) {
            CHECK(h->seq == nat);
            nat++;
        } else if (h->dst_node_id == nodes[D].node_id) {
            CHECK(h->seq == data && h->path_metric == (SHORT - data - 1) * 8);
            data++;
            last = slot;
        } else bulk++;
        release(obs);
        release(wire);
    }
    CHECK(data == SHORT && nat == (mixed ? SHORT : 0) && bulk == (mixed ? BULK : 0));
    CHECK(!links[B][C].transit_queues->count);
    printf("short packets=%u nat=%u bulk=%u slots=%u last_short_slot=%u unused=0\n", data, nat, bulk, total, last);
}

// У A два адресата, у D один. При постоянно занятых FIFO делим между
// источниками и затем между адресатами A. Аудио не ждёт конца bulk-очереди.
static void check_share(void) {
    struct ll_queue* q = links[B][C].send_input_q;
    CHECK(!queue_data_put(q, packet(C, SERVICE)));
    struct ll_entry* start = packet(D, SERVICE);
    struct SVC_ROUTE_HDR* hello = (void*)start->dgram;
    hello->flags = ROUTER_FLAG_START;
    hello->challenge = 777;
    hello->peer_reset_id = 0;
    start->dgram[ROUTER_FIXED_FIELDS + 2 * ROUTER_FULL_ADDRESS_SIZE] |= 0x80;
    uint32_t rate = 900000;
    memcpy(start->dgram + start->len - BLOCK, &rate, sizeof(rate));
    start->len -= BLOCK - sizeof(rate);
    inject(A, B, packet(C, SERVICE));
    inject(A, B, start);
    for (unsigned i = 0; i < 36; ++i) {
        inject(A, B, packet(C, SERVICE));
        inject(A, B, packet(D, SERVICE));
        inject(A, B, via_a(D, C, SERVICE));
    }
    inject(A, B, packet(C, ETCP_RT_ID_CALL_AUDIO));
    // Из 1 МБ/с занято 850 кБ/с. Три требовательные пары занимают 600 кБ/с.
    // 250 кБ/с сохраняем остальным. A получает половину остатка на две пары.
    links[B][C].router_sample_us = get_time_us();
    links[B][C].router_used_Bps = 850000;
    for (struct ll_entry* i = links[B][C].transit_queues->head; i; i = i->next) ((struct TRANSIT_QUEUE*)i)->bulk_Bps = 200000;
    release(queue_data_get(q));
    unsigned ac = 0, ad = 0, dc = 0, startup = 0;
    for (unsigned i = 0; i < 111; ++i) {
        advance();
        CHECK(q->count == 1);
        struct ll_entry* wire = queue_data_get(q);
        struct ll_entry* obs = test_router_observe(wire, &groups[B], NULL, NULL);
        struct SVC_ROUTE_HDR* h = (void*)obs->dgram;
        if (!i) CHECK(h->svc_id == ETCP_RT_ID_CALL_AUDIO);
        if (h->flags == ROUTER_FLAG_START) startup = h->path_metric;
        else if (ac + ad + dc < 60) {
            if (h->src_node_id == nodes[D].node_id) ++dc;
            else if (h->dst_node_id == nodes[C].node_id) ++ac;
            else ++ad;
        }
        release(obs);
        release(wire);
    }
    CHECK(startup == 187500);
    CHECK(dc >= 29 && dc <= 31 && ac >= 14 && ac <= 16 && ad >= 14 && ad <= 16);
    CHECK(!links[B][C].transit_queues->count);
    printf("shared_output packets_AC=%u packets_AD=%u packets_DC=%u first=audio startup_Bps=%u\n", ac, ad, dc, startup);
}

static void check_queues(void) {
    struct ll_queue *b = links[B][C].send_input_q, *c = links[C][D].send_input_q;
    links[B][C].unacked_bytes = 5000000;
    links[C][D].unacked_bytes = 10000000;
    CHECK(!queue_data_put(b, packet(C, SERVICE)) && !queue_data_put(c, packet(D, SERVICE)));
    for (int i = 0; i < 4; ++i) inject(A, B, packet(D, SERVICE + i%2));
    for (int i = 0; i < 7; ++i) inject(A, B, packet(C, SERVICE));
    CHECK(links[B][C].transit_queues && links[B][C].transit_queues->count == 2);
    release(queue_data_get(b));
    advance();
    CHECK(b->count == 1);
    struct ll_entry* wire = queue_data_get(b);
    struct ll_entry* obs = test_router_observe(wire, &groups[B], NULL, NULL);
    CHECK(((struct SVC_ROUTE_HDR*)obs->dgram)->path_metric == 3*BLOCK);
    release(obs);
    for (int i = 0; i < 5; ++i) {
        struct ll_entry* copy = ll_alloc_lldgram(wire->len);
        CHECK(copy);
        memcpy(copy->dgram, wire->dgram, wire->len);
        copy->len = wire->len;
        inject(B, C, copy);
    }
    inject(B, C, wire);
    release(queue_data_get(c));
    advance();
    CHECK(c->count == 1);
    obs = test_router_observe(c->head, &groups[C], NULL, NULL);
    CHECK(((struct SVC_ROUTE_HDR*)obs->dgram)->path_metric == 8*BLOCK);
    release(obs);
    for (unsigned i = 0; i < 12 && (b->head || c->head); ++i) {
        if (b->head) release(queue_data_get(b));
        if (c->head) release(queue_data_get(c));
        advance();
    }
    CHECK(!b->head && !c->head && !links[B][C].transit_queues->count && !links[C][D].transit_queues->count);
    puts("queue_sum=12288+20480 excluded_other_pair=28672 excluded_etcp_inflight=15000000");
}

static void send_wire(int from, int to, unsigned period) {
    struct ll_queue* q = links[from][to].send_input_q;
    if (!q->head || !period || (from < to && tick < due[from])) return;
    struct ll_entry* e = queue_data_get(q);
    if (from < to) due[from] = tick + period;
    if (e->dgram[0] == ETCP_ID_SVC_ROUTE) {
        struct SVC_ROUTE_HDR* h = (void*)e->dgram;
        if (from == A || from == D) controls += !!(h->flags & (ROUTER_FLAG_START | ROUTER_FLAG_RST));
        if (from == C && to == D && e->len > BLOCK) ++frames;
        if (from == A && e->len > BLOCK && !first_data) first_data = tick;
        // На этой модели DATA имеет полные адреса конечных узлов (без шифрования).
        overhead += e->dgram[ROUTER_FIXED_FIELDS + 2 * ROUTER_FULL_ADDRESS_SIZE] & 0x80 ? 4 : 0;
    } else {
        CHECK(e->dgram[0] == ETCP_ID_ROUTE_PRESSURE);
        overhead += e->len;
        ++notices;
    }
    if (from == D) {
        if (tick + latency > ack_due) ack_due = tick + latency;
        CHECK(!queue_data_put(delayed[ack_due % DELAY], e));
    } else inject(from, to, e);
    queue_resume_callback(q);
}

static uint64_t queued(unsigned from) {
    struct ll_queue* q = links[from][from+1].transit_queues;
    if (!q || !q->head) return 0;
    struct TRANSIT_QUEUE* tq = (void*)q->head;
    CHECK(tq->payload_bytes % BLOCK == 0);
    return tq->payload_bytes;
}

static struct ETCP_ROUTER_TX_STATS stats(unsigned svc) {
    struct ETCP_ROUTER_TX_STATS s;
    CHECK(!etcp_router_tx_stats_key(&nodes[A], TOPO_GROUP_UTUN, nodes[D].my_ed25519_pubkey,
                                    SERVICE+svc, get_time_us(), &s));
    return s;
}

static void step(unsigned first, unsigned second, unsigned producers) {
    for (unsigned svc = 0; svc < producers; ++svc) {
        struct ETCP_ROUTER_CONN* c = channel(svc);
        while (etcp_router_conn_send_q_has_room(c)) {
            uint8_t data[BLOCK] = {0};
            memcpy(data, &sent[svc], sizeof(uint32_t));
            CHECK(!etcp_router_conn_send(c, data, sizeof(data), 0));
            ++sent[svc];
        }
    }
    struct ll_queue* q = delayed[tick % DELAY];
    while (q->head) inject(D, C, queue_data_get(q));
    send_wire(A, B, 1); send_wire(B, C, first); send_wire(C, D, second);
    send_wire(D, C, 1); send_wire(C, B, 1); send_wire(B, A, 1);
    advance();
    if (!initial_window) initial_window = stats(0).pair_window_bytes;
    if (csv && tick % 10 == 0) {
        struct ETCP_ROUTER_TX_STATS s = stats(0);
        fprintf(csv, "%u,%s,%u,%u,%u,%llu,%llu,%llu,%llu,%u,%u,%u,%u,%u\n", tick, stage, first, second, latency,
                (unsigned long long)queued(B), (unsigned long long)queued(C),
                (unsigned long long)s.pair_window_bytes, (unsigned long long)s.pair_inflight_bytes,
                s.transit_bytes, delivered[0], delivered[1], overhead, notices);
    }
    ++tick;
}

static void phase(const char* name, unsigned first, unsigned second, unsigned producers) {
    stage = name;
    // 1024 мс делится на все периоды. Иначе 32 блока за последнюю секунду
    // при периоде 32 мс давали бы ложную утилизацию 102,4 процента.
    const unsigned tail = 1024;
    unsigned ms = 2600, period = first > second ? first : second;
    unsigned start = delivered[0] + delivered[1], tail_start = 0, stable = 0, threshold = 0;
    uint64_t peak = 0, late = 0, bucket = 0;
    for (unsigned i = 0; i < ms; ++i) {
        step(first, second, producers);
        unsigned now = delivered[0] + delivered[1];
        if (i == ms-tail-1) tail_start = now;
        uint64_t q = queued(B) + queued(C);
        if (q > peak) peak = q;
        if (i >= ms-tail && q > late) late = q;
        if (q > bucket) bucket = q;
        if (i % 200 == 199) {
            if ((now-start)*period >= 180 && bucket <= 5*BLOCK) ++stable;
            else stable = threshold = 0;
            if (stable == 2) threshold = i+1;
            start = now;
            bucket = 0;
        }
    }
    unsigned rate = (delivered[0] + delivered[1] - tail_start)*period*1000/tail;
    printf("%s utilization=%u.%u%% settle_ms=%u peak_bytes=%llu tail_peak_bytes=%llu window_bytes=%llu\n",
           name, rate/10, rate%10, threshold, (unsigned long long)peak, (unsigned long long)late,
           (unsigned long long)stats(0).pair_window_bytes);
    CHECK(rate >= 900 && rate <= 1000 && threshold && threshold <= 2000 && late <= 5*BLOCK);
}

int main(void) {
    debug_config_init(); debug_set_categories(DEBUG_CATEGORY_ALL); debug_set_level(DEBUG_LEVEL_WARN);
#ifndef __linux__
    test_clock_init(10);
#endif
    if (getenv("ROUTER_PRESSURE_CSV")) {
        csv = fopen(getenv("ROUTER_PRESSURE_CSV"), "w");
        CHECK(csv);
        fputs("ms,stage,b_ms,c_ms,ack_ms,b_bytes,c_bytes,window_bytes,inflight_bytes,reported_bytes,rx0,rx1,overhead_bytes,notices\n",csv);
    }
    setup();
    check_short_packets(0);
    check_short_packets(1);
    check_queues();
    check_share();
    phase("fast", 2, 1, 1);
    CHECK(controls == 3 && initial_window == 40000 && first_data >= 40 && first_data <= 45);
    printf("handshake_packets=%u first_data_ms=%u initial_window=%u\n", controls, first_data, initial_window);
    // В работающем канале BBR и объём уже переданных в ETCP данных не управляют окном.
    model.bw_hi[0] = 1;
    phase("slow", 8, 1, 1);
    phase("narrow", 32, 1, 1);
    phase("recovery", 2, 1, 1);
    phase("bottleneck-moved", 1, 4, 1);
    unsigned before = delivered[1];
    phase("two-services", 1, 4, 2);
    CHECK(delivered[1] - before >= 200 && delivered[1] - before <= 450);
    CHECK(stats(1).pair_window_bytes == stats(0).pair_window_bytes);
    latency = 65;
    phase("long-RTT", 1, 4, 2);
    latency = 20;
    phase("short-RTT", 1, 4, 2);
    latency = 40;
    stage = "pause";
    CHECK(!notices);
    for (unsigned i = 0; i < 150; ++i) step(1, 0, 2);
    uint64_t blocked = stats(0).pair_window_bytes;
    CHECK(!notices && queued(C));
    for (unsigned i = 0; i < 200; ++i) step(1, 0, 2);
    CHECK(queued(C) && notices == 2);
    CHECK(stats(0).pair_window_bytes == blocked - blocked/4);
    printf("pause window_before=%llu window_after=%llu\n", (unsigned long long)blocked, (unsigned long long)stats(0).pair_window_bytes);
    phase("resume", 2, 1, 2);
    stage = "drain";
    for (unsigned i=0; i < 2000 && (channel(0)->tx_seq != channel(0)->tx_acked || channel(1)->tx_seq != channel(1)->tx_acked); ++i)
        step(1, 1, 0);
    CHECK(sent[0] == delivered[0] && sent[1] == delivered[1]);
    CHECK(channel(0)->tx_seq == channel(0)->tx_acked && channel(1)->tx_seq == channel(1)->tx_acked);
    CHECK(controls == 6 && notices == 2 && sent[0]+sent[1] == frames);
    CHECK(!channel(0)->c_retrans_done && !channel(1)->c_retrans_done);
    CHECK(overhead < (uint64_t)frames * BLOCK * 3 / 100);
    printf("delivered=%u frames=%u feedback_hop_bytes=%u notices=%u\n",delivered[0]+delivered[1],frames,overhead,notices);
    if (csv) fclose(csv);
    cleanup();
#ifndef __linux__
    test_clock_finish();
#endif
    return 0;
}
