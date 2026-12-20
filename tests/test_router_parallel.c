/* Два CHAT router с настоящими ключами, handshake, ACK и входными FIFO. Вместо сети
 * перекладываем wire из очереди первого ETCP в callback второго. Аргументы: потоки, пакеты, [rx]. */
#include <pthread.h>
#include <string.h>
#include <time.h>
#include "etcp.h"
#include "route_workers.h"
#include "chat/group_policy.h"
#include "media_members_fixture.h"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL %d: %s\n", __LINE__, #x); abort(); } } while (0)
#define GROUP 123
#define SERVICE ETCP_RT_ID_MEDIA_DELIVERY
#define PAYLOAD (MEDIA_BLOCK_DATA_MAX + MEDIA_BLOCK_CHUNK_HDR_SIZE)
struct endpoint {
    struct UTUN_INSTANCE inst;
    struct utun_config config;
    struct ETCP_CONN link;
    struct TOPO_GROUP_NODE local, remote;
};
static struct endpoint nodes[2];
static struct UASYNC* ua;
static unsigned received, sent, wire_data, workers, total;
static uint64_t max_loop, max_backlog;
static pthread_t owner;

#ifdef ROUTE_TEST_GATE
/* Первый пакет гарантированно вычисляется позже следующего. На приёме и отправке отдельно. */
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
static unsigned finished[2], overtaken[2], operations[2];
static int check_slots;
static unsigned notifications, batch_size;
void __real_route_crypto_process(struct route_codec*, struct route_task*);
void __wrap_route_crypto_process(struct route_codec* codec, struct route_task* task) {
    CHECK(!pthread_equal(owner, pthread_self()));
    const struct SVC_ROUTE_HDR* h = (const struct SVC_ROUTE_HDR*)task->input;
    unsigned rx = task->rx;
    int data = task->input_len >= PAYLOAD;
    pthread_mutex_lock(&lock);
    operations[rx]++;
    if (workers > 1 && data && !h->seq) {
        struct timespec deadline;
        CHECK(!clock_gettime(CLOCK_REALTIME, &deadline)); deadline.tv_sec += 5;
        while (!finished[rx]) CHECK(!pthread_cond_timedwait(&cv, &lock, &deadline));
        overtaken[rx]++;
    }
    pthread_mutex_unlock(&lock);
    __real_route_crypto_process(codec, task);
    if (check_slots) CHECK(codec->replace == 1); // Два пакета одному пиру используют один контекст потока.
    if (data && h->seq) {
        pthread_mutex_lock(&lock); finished[rx]++;
        pthread_cond_broadcast(&cv); pthread_mutex_unlock(&lock);
    }
}

static void batch(void* arg, struct route_task* list) {
    CHECK(pthread_equal(owner, pthread_self()) && arg == ua);
    ++notifications;
    for (; list; list = list->completed_next) {
        CHECK(!list->status && list->output_len > list->input_len);
        ++batch_size;
    }
}

/* Запускаем два задания на каждый поток, пока владелец не обслуживает события. */
static void check_window(void) {
    struct route_workers* pool = route_workers_create(&nodes[0].inst, 4, batch, ua);
    struct SVC_ROUTE_HDR h = {.cmd = ETCP_ID_SVC_ROUTE, .svc_id = SERVICE};
    CHECK(pool);
    check_slots = 1;
    struct route_task tasks[9] = {0};
    for (unsigned i = 0; i < 9; ++i) {
        tasks[i].input = (const uint8_t*)&h; tasks[i].input_len = sizeof(h);
        tasks[i].format = ROUTE_CRYPTO_CHAT; tasks[i].mode = ROUTE_CRYPTO_SIGN | ROUTE_CRYPTO_ENCRYPT;
        memcpy(tasks[i].peer_x, nodes[1].inst.my_keys.public_key, 32);
    }
    for (int pass = 0; pass < 2; ++pass) {
        pthread_mutex_lock(&lock);
        for (unsigned i = 0; i < 8; ++i) {
            CHECK(!route_workers_submit(pool, &tasks[i]));
            CHECK(tasks[i].worker == i % 4);
        }
        CHECK(route_workers_submit(pool, &tasks[8]) == -2);
        pthread_mutex_unlock(&lock);
        uint64_t end = get_time_us() + 2000000;
        while (route_workers_ready(pool) < 8 && get_time_us() < end) {
            struct timespec delay = {0, 1000000}; nanosleep(&delay, NULL);
        }
        CHECK(route_workers_ready(pool) == 8);
        CHECK(route_workers_submit(pool, &tasks[8]) == -2);
        if (!pass) {
            uasync_poll(ua, 0);
            CHECK(notifications == 1 && batch_size == 8 && !route_workers_ready(pool));
        } else {
            route_workers_destroy(pool); // Остановка при полном результате без poll.
            uasync_poll(ua, 0);
            CHECK(notifications == 1);
        }
        for (unsigned i = 0; i < 8; ++i) route_task_clear(&tasks[i]);
    }
    check_slots = 0;
    operations[0] = operations[1] = 0;
}
#endif

static void receive(struct ETCP_CONN* link, struct ll_entry* e) {
    CHECK(pthread_equal(owner, pthread_self()));
    if (e->len != ROUTER_SVC_HDR_SIZE) {
        CHECK(link->instance == &nodes[1].inst && e->len == ROUTER_SVC_HDR_SIZE + PAYLOAD);
        CHECK(e->dgram[ROUTER_SVC_FLAGS_OFF] == (ROUTER_FLAG_SIGNED | ROUTER_FLAG_ENCRYPTED));
        const struct media_pkt_block_chunk* ch = (const void*)(e->dgram + ROUTER_SVC_HDR_SIZE);
        CHECK(ch->offset == received * MEDIA_BLOCK_DATA_MAX && ch->data_len == MEDIA_BLOCK_DATA_MAX);
        const uint8_t* data = (const uint8_t*)ch + MEDIA_BLOCK_CHUNK_HDR_SIZE;
        for (unsigned i = 0; i < MEDIA_BLOCK_DATA_MAX; ++i) CHECK(data[i] == (uint8_t)(received + i));
        ++received;
    }
    queue_dgram_free(e); queue_entry_free(e);
}

static void setup(unsigned side) {
    struct endpoint* n = &nodes[side];
    struct UTUN_INSTANCE* inst = &n->inst;
    uint64_t ids[2] = {media_fixture_id(256), media_fixture_id(512)};
    inst->node_id = ids[side]; inst->ua = ua; inst->config = &n->config;
    n->config.global.router_crypto_threads = workers;
    CHECK(!sqlite3_open(":memory:", &inst->topo_sqlite_db));
    media_test_group(inst, GROUP, ids, 2);
    CHECK(!sc_identity_from_seed(inst->my_ed25519_privkey, inst->my_keys.public_key, inst->my_keys.private_key, inst->my_ed25519_pubkey));
    CHECK(sc_derive_node_id_from_pubkey(inst->my_keys.public_key) == inst->node_id);
    struct TOPO_GROUP* group = topo_groups_find(inst->topo_groups, GROUP);
    // Как в рабочем чате, проверяем членство через опубликованный снимок, без SQL на каждом пакете.
    char sql[512];
    snprintf(sql, sizeof(sql), "ALTER TABLE peers_%s ADD update_ts INTEGER;"
        "ALTER TABLE peers_%s ADD userinfo TEXT;ALTER TABLE peers_%s ADD update_sig BLOB;"
        "CREATE TABLE chat_join_profiles(channel TEXT,guest BLOB)", group->channel_id, group->channel_id, group->channel_id);
    CHECK(!sqlite3_exec(inst->topo_sqlite_db, sql, NULL, NULL, NULL));
    struct group_policy_cache* cache = NULL;
    CHECK(!group_policy_snapshot_read(inst->topo_sqlite_db, group->channel_id, &cache));
    group_policy_snapshot_publish(inst, cache);
    struct ETCP_CONN* link = &n->link;
    link->instance = inst; link->links_up = 1; link->peer_node_id = ids[1-side];
    media_test_public(link->peer_node_id, link->peer_ed25519_pubkey);
    CHECK(!sc_identity_public_x("test peer", link->peer_ed25519_pubkey, link->crypto_ctx.peer_public_key));
    uint32_t address;
    CHECK(!topo_address_short(link->peer_ed25519_pubkey, &address));
    topo_address_attach(group, &n->remote, link->peer_ed25519_pubkey, address);
    CHECK(!topo_address_short(inst->my_ed25519_pubkey, &address));
    topo_address_attach(group, &n->local, inst->my_ed25519_pubkey, address);
    n->remote.node_id = link->peer_node_id; n->local.node_id = inst->node_id;
    n->remote.paths = queue_new(ua, 0, 0, 0, "test_paths");
    struct TOPO_NODEPATH* path = (void*)queue_entry_new(sizeof(*path) - sizeof(path->ll) + sizeof(struct topo_hop));
    CHECK(path && n->remote.paths);
    path->conn = link; path->hop_count = 1;
    CHECK(!queue_data_put(n->remote.paths, &path->ll));
    link->send_input_q = queue_new(ua, 0, 0, 0, "test_wire");
    CHECK(link->send_input_q);
    queue_set_waiter_defer(link->send_input_q, 1);
    CHECK(!etcp_router_init(inst) && !etcp_router_bind(inst, SERVICE, receive));
}

static void cleanup(struct endpoint* n) {
    etcp_router_destroy(&n->inst);
    struct TOPO_GROUP* group = topo_groups_find(n->inst.topo_groups, GROUP);
    group_policy_forget(&n->inst, group->channel_id);
    topo_address_detach(group, &n->remote); topo_address_detach(group, &n->local);
    topo_nodeq_clear_paths(&n->remote);
    queue_clear(n->link.send_input_q); queue_free(n->link.send_input_q);
    media_test_groups_free(&n->inst);
    CHECK(!sqlite3_close(n->inst.topo_sqlite_db));
}

static void wire(unsigned side) {
    struct endpoint* peer = &nodes[1-side];
    struct ll_queue* q = nodes[side].link.send_input_q;
    struct ll_entry* e = queue_data_get(q);
    if (!e) return;
    const struct SVC_ROUTE_HDR* h = (const void*)e->dgram;
    CHECK((h->flags & (ROUTER_FLAG_SIGNED | ROUTER_FLAG_ENCRYPTED)) == (ROUTER_FLAG_SIGNED | ROUTER_FLAG_ENCRYPTED));
    if (e->len >= PAYLOAD) CHECK(!side && h->seq == wire_data++);
    peer->inst.api_bindings.callbacks[ETCP_ID_SVC_ROUTE](&peer->link, e);
    queue_resume_callback(q);
}

static void fill_chunk(uint8_t* buffer, unsigned seq) {
    struct media_pkt_block_chunk* ch = (void*)buffer;
    ch->subcmd = MEDIA_SUBCMD_BLOCK_CHUNK; ch->data_len = MEDIA_BLOCK_DATA_MAX;
    ch->offset = seq * MEDIA_BLOCK_DATA_MAX;
    for (unsigned i = 0; i < MEDIA_BLOCK_DATA_MAX; ++i) buffer[MEDIA_BLOCK_CHUNK_HDR_SIZE + i] = (uint8_t)(seq + i);
}

static void produce(struct ETCP_ROUTER_CONN* c) {
    uint8_t buffer[PAYLOAD] = {0};
    while (sent < total && etcp_router_conn_send_q_has_room(c)) {
        fill_chunk(buffer, sent);
        CHECK(!etcp_router_conn_send(c, buffer, sizeof(buffer), ROUTE_CRYPTO_SIGN | ROUTE_CRYPTO_ENCRYPT));
        ++sent;
    }
}

static uint64_t cpu_us(clockid_t id) {
    struct timespec time;
    CHECK(!clock_gettime(id, &time));
    return (uint64_t)time.tv_sec * 1000000 + time.tv_nsec / 1000;
}

/* Синтетическая запись CHAT с полными адресами. Создание входных данных не входит во время RX. */
static struct ll_entry* recorded_packet(const struct ETCP_ROUTER_CONN* c, unsigned seq, int busy_ack) {
    uint8_t bytes[SVC_ROUTE_HDR_SIZE + PAYLOAD] = {0};
    struct SVC_ROUTE_HDR* h = (void*)bytes;
    h->cmd = ETCP_ID_SVC_ROUTE; h->svc_id = c->svc_id; h->seq = seq;
    h->group_id = GROUP; media_test_group_key(GROUP, h->group_key);
    h->src_node_id = nodes[0].inst.node_id; h->dst_node_id = nodes[1].inst.node_id;
    memcpy(h->src_ed, nodes[0].inst.my_ed25519_pubkey, 32);
    memcpy(h->dst_ed, nodes[1].inst.my_ed25519_pubkey, 32);
    h->reset_id = c->peer_reset_id; h->peer_reset_id = c->reset_id;
    if (busy_ack) h->flags = ROUTER_FLAG_RECEIVE_BUSY;
    else fill_chunk(bytes + SVC_ROUTE_HDR_SIZE, seq);
    size_t size;
    uint8_t* out = NULL;
    CHECK(!route_crypto_encode(&nodes[0].inst, ROUTE_CRYPTO_CHAT, nodes[1].inst.my_keys.public_key,
                               bytes, busy_ack ? SVC_ROUTE_HDR_SIZE : sizeof(bytes),
                               ROUTE_CRYPTO_SIGN | ROUTE_CRYPTO_ENCRYPT, &out, &size));
    struct ll_entry* e = ll_alloc_lldgram(ROUTER_FIXED_FIELDS + 3 * ROUTER_FULL_ADDRESS_SIZE + 1 + size - SVC_ROUTE_HDR_SIZE);
    CHECK(e);
    memcpy(e->dgram, out, ROUTER_FIXED_FIELDS);
    size_t off = ROUTER_FIXED_FIELDS;
    for (unsigned i = 0; i < 3; i++) {
        if (i == 2) e->dgram[off++] = 1;
        e->dgram[off++] = 0x80;
        memcpy(e->dgram + off, i == 1 ? h->dst_ed : h->src_ed, 32);
        off += 32;
    }
    memcpy(e->dgram + off, out + SVC_ROUTE_HDR_SIZE, size - SVC_ROUTE_HDR_SIZE);
    e->len = off + size - SVC_ROUTE_HDR_SIZE;
    u_free(out);
    return e;
}

static unsigned window_used(const struct ETCP_ROUTER_CONN* c) {
    unsigned used = c->rx_decoding + c->incoming_q->count + c->recv_q->count;
    CHECK(used <= c->max_inflight);
    return used;
}

static void inject(struct ll_entry* e) {
    nodes[1].inst.api_bindings.callbacks[ETCP_ID_SVC_ROUTE](&nodes[1].link, e);
}

static void drain_rx(void) {
    uint64_t end = get_time_us() + 2000000;
    while (etcp_router_crypto_pending(&nodes[1].inst) && get_time_us() < end) uasync_poll(ua, 10);
    CHECK(!etcp_router_crypto_pending(&nodes[1].inst));
}

static unsigned datagrams;
static uint8_t expected_mode;
static size_t expected_size;

static void receive_datagram(struct ETCP_CONN* link, struct ll_entry* e) {
    CHECK(pthread_equal(owner, pthread_self()));
    CHECK(link->instance == &nodes[1].inst);
    CHECK(e->len == ROUTER_SVC_HDR_SIZE + expected_size && e->dgram[ROUTER_SVC_FLAGS_OFF] == expected_mode);
    CHECK(!memcmp(e->dgram + ROUTER_SVC_SRC_ED_OFF, nodes[0].inst.my_ed25519_pubkey, 32));
    CHECK(!memcmp(e->dgram + ROUTER_SVC_DST_ED_OFF, nodes[1].inst.my_ed25519_pubkey, 32));
    CHECK(e->dgram[ROUTER_SVC_HDR_SIZE] == 123 && e->dgram[e->len-1] == 77);
    ++datagrams;
    queue_dgram_free(e); queue_entry_free(e);
}

static struct ll_entry* datagram_wire(int mode, size_t size) {
    uint8_t data[ROUTER_MAX_ENCODED_BODY] = {123};
    data[size-1] = 77;
    uint32_t seq = 0;
    CHECK(!etcp_route_send_datagram_key(&nodes[0].inst,GROUP,nodes[1].inst.my_ed25519_pubkey,SERVICE,data,size,mode,&seq));
    memset(data,0,size);
    uint64_t end = get_time_us() + 2000000;
    while (!nodes[0].link.send_input_q->count && get_time_us() < end) uasync_poll(ua,10);
    struct ll_entry* e = queue_data_get(nodes[0].link.send_input_q);
    CHECK(e && e->len >= ROUTER_FIXED_FIELDS);
    const struct SVC_ROUTE_HDR* h = (const void*)e->dgram;
    CHECK(h->flags == (ROUTER_FLAG_DGRAM | mode) && !h->reset_id && !h->peer_reset_id && h->seq == seq);
    return e;
}

static unsigned local_packets;

static void receive_self(struct ETCP_CONN* link, struct ll_entry* e) {
    CHECK(link->instance == &nodes[0].inst && e->len == ROUTER_SVC_HDR_SIZE + 32);
    CHECK(e->dgram[ROUTER_SVC_FLAGS_OFF] == expected_mode);
    CHECK(!memcmp(e->dgram+ROUTER_SVC_SRC_ED_OFF,link->instance->my_ed25519_pubkey,32));
    CHECK(!memcmp(e->dgram+ROUTER_SVC_PAYLOAD_OFF,nodes[1].inst.my_ed25519_pubkey,32));
    local_packets++;
    queue_dgram_free(e);
    queue_entry_free(e);
}

static void check_datagrams(void) {
    struct UTUN_INSTANCE *a = &nodes[0].inst, *b = &nodes[1].inst;
    const uint8_t* ed = b->my_ed25519_pubkey;
    inject(datagram_wire(0,8)); // Надёжная привязка сама по себе не принимает DGRAM.
    CHECK(!etcp_router_bind_datagram(b,SERVICE,receive_datagram));
    int modes[] = {0, ROUTER_FLAG_SIGNED, ROUTER_FLAG_ENCRYPTED, ROUTER_FLAG_SIGNED | ROUTER_FLAG_ENCRYPTED};
    for (unsigned i = 0; i < 4; i++) {
        expected_mode = modes[i];
        expected_size = etcp_router_payload_limit(expected_mode);
        inject(datagram_wire(expected_mode,expected_size));
        drain_rx();
        CHECK(datagrams == i+1 && !a->router_conns->count && !b->router_conns->count);
        CHECK(!nodes[0].link.send_input_q->count && !nodes[1].link.send_input_q->count);
    }
    CHECK(!etcp_router_bind_datagram(a,SERVICE,receive_self));
    CHECK(!etcp_route_send_datagram_key(a,GROUP,a->my_ed25519_pubkey,SERVICE,ed,32,expected_mode,NULL));
    CHECK(local_packets == 1 && !a->router_conns->count);
    // Потеря предыдущего не блокирует доставку.
    struct ll_entry* lost = datagram_wire(0,8);
    queue_dgram_free(lost);
    queue_entry_free(lost);
    struct ll_entry* bad = datagram_wire(0,8);
    ((struct SVC_ROUTE_HDR*)bad->dgram)->flags |= ROUTER_FLAG_START;
    inject(bad);
    CHECK(!etcp_router_require_crypto(b,SERVICE,ROUTER_FLAG_SIGNED));
    inject(datagram_wire(0,8));
    CHECK(!etcp_router_require_crypto(a,SERVICE,ROUTER_FLAG_SIGNED));
    CHECK(etcp_route_send_datagram_key(a,GROUP,ed,SERVICE,ed,32,0,NULL) < 0);
    CHECK(etcp_route_send_datagram_key(a,GROUP,ed,SERVICE,ed,32,ROUTER_FLAG_START,NULL) < 0);
    CHECK(etcp_route_send_datagram_key(a,GROUP,ed,SERVICE,ed,ROUTER_MAX_ENCODED_BODY,ROUTER_FLAG_SIGNED,NULL) < 0);
    CHECK(!etcp_router_require_crypto(a,SERVICE,0) && !etcp_router_require_crypto(b,SERVICE,0));
    inject(datagram_wire(ROUTER_FLAG_SIGNED,8));
    CHECK(!etcp_router_unbind(b,SERVICE)); // Отмена декодирования до callback.
    drain_rx();
    CHECK(datagrams == 4 && !a->router_conns->count && !b->router_conns->count);
    CHECK(!etcp_router_bind(b,SERVICE,receive) && !etcp_router_bind_datagram(b,SERVICE,receive_datagram));
    CHECK(etcp_route_send_datagram_key(a,GROUP+1,ed,SERVICE,ed,32,0,NULL) < 0);
    // Не опрашиваем loop. Сначала насыщаем send_input_q, затем очередь crypto workers.
    for (unsigned i = 0; i < ROUTER_MAX_SEND_Q_PACKETS; i++)
        CHECK(!etcp_route_send_datagram_key(a,GROUP,ed,SERVICE,ed,32,0,NULL));
    CHECK(etcp_route_send_datagram_key(a,GROUP,ed,SERVICE,ed,32,0,NULL) < 0);
    struct ll_entry* out;
    while ((out = queue_data_get(nodes[0].link.send_input_q))) {
        queue_dgram_free(out);
        queue_entry_free(out);
    }
    queue_resume_callback(nodes[0].link.send_input_q);
    for (unsigned i = 0; i < ROUTER_MAX_INFLIGHT; i++)
        CHECK(!etcp_route_send_datagram_key(a,GROUP,ed,SERVICE,ed,32,ROUTER_FLAG_SIGNED,NULL));
    CHECK(etcp_route_send_datagram_key(a,GROUP,ed,SERVICE,ed,32,ROUTER_FLAG_SIGNED,NULL) < 0);
    CHECK(!etcp_router_unbind(a,SERVICE) && !etcp_router_crypto_pending(a));
    CHECK(!etcp_router_bind(a,SERVICE,receive));
    CHECK(!a->router_conns->count && !b->router_conns->count);
    fprintf(stderr,"DGRAM: 4 modes, max payload, admission, unbind, no channels or ACKs passed\n");
}

static int hold_data(const struct ETCP_ROUTER_CONN* c, const uint8_t* data, size_t len) {
    (void)c; (void)data; (void)len;
    return 0;
}

/* Нет poll между поступлениями. У одного канала окно заполнено, другой и ACK должны пройти. */
static void check_rx_window(void) {
    struct UTUN_INSTANCE* inst = &nodes[1].inst;
    const uint8_t* peer = nodes[0].inst.my_ed25519_pubkey;
    struct ETCP_ROUTER_CONN* c = etcp_router_conn_lookup(inst, GROUP, peer, SERVICE);
    CHECK(c && c->rx_seq == received && c->max_inflight == 32);
    drain_rx();
    unsigned base = received;
    etcp_router_set_receive_ready(inst, SERVICE, hold_data);
    for (unsigned i = 0; i < 32; ++i) inject(recorded_packet(c, base + i, 0));
    CHECK(c->rx_decoding == 32 && etcp_router_crypto_pending(inst) == 32);
    for (unsigned i = 0; i < 8; ++i) inject(recorded_packet(c, base + i, 0));
    CHECK(window_used(c) == 32 && etcp_router_crypto_pending(inst) == 32);
    inject(recorded_packet(c, 0, 1));
    CHECK(!etcp_router_bind(inst, SERVICE + 1, receive));
    struct ETCP_ROUTER_CONN* other = etcp_router_conn_get_key(inst, GROUP, peer, SERVICE + 1);
    CHECK(other);
    other->peer_reset_id = 123;
    inject(recorded_packet(other, 1, 0));
    CHECK(other->rx_decoding == 1 && etcp_router_crypto_pending(inst) == 34);
    drain_rx();
    CHECK(other->recv_q->count == 1 && !other->rx_decoding && c->peer_receive_blocked);
    CHECK(received == base && c->receive_blocked && window_used(c) == 32 && !c->rx_decoding);
    inject(recorded_packet(c, base + 32, 0));
    CHECK(!c->rx_decoding);
    etcp_router_set_receive_ready(inst, SERVICE, NULL);
    etcp_router_conn_resume_receive(c);
    uasync_poll(ua, 0);
    CHECK(received == base + 32 && !window_used(c));

    // Уменьшаем окно при наличии пропуска, в reorder и в FIFO есть дальние пакеты.
    for (unsigned i = 1; i < 9; ++i) inject(recorded_packet(c, received + i, 0));
    drain_rx();
    CHECK(c->recv_q->count == 8);
    for (unsigned i = 9; i < 32; ++i) inject(recorded_packet(c, received + i, 0));
    uasync_poll(ua, 0);
    etcp_router_set_max_inflight(c, 4);
    inject(recorded_packet(c, received + 4, 0));
    CHECK(c->recv_q->count == 3 && !c->rx_decoding);
    struct ll_entry* bad = recorded_packet(c, received, 0);
    bad->dgram[bad->len - 1] ^= 1;
    inject(bad);
    CHECK(window_used(c) == 4);
    drain_rx();
    CHECK(window_used(c) == 3 && c->c_sign_fail == 1);
    inject(recorded_packet(c, received, 0));
    drain_rx();
    CHECK(received == base + 36 && !window_used(c));

    etcp_router_set_max_inflight(c, 32);
    for (unsigned i = 0; i < 32; ++i) inject(recorded_packet(c, received + i, 0));
    uasync_poll(ua, 0);
    etcp_router_conn_restart(inst, GROUP, nodes[0].inst.node_id, SERVICE);
    CHECK(!window_used(c));
    fprintf(stderr, "RX window OK: media=32 custom=4, busy ACK, independent channel, reorder, auth failure and reset\n");
}

/* Заранее готовим запись вне очередей роутера. Подаём данные в пределах окна по мере продвижения rx_seq. */
static void replay(void) {
    struct endpoint* n = &nodes[1];
    struct ETCP_ROUTER_CONN* c = etcp_router_conn_get_key(&n->inst, GROUP, nodes[0].inst.my_ed25519_pubkey, SERVICE);
    CHECK(c);
    c->peer_reset_id = 123;
    unsigned record_size = ROUTER_FIXED_FIELDS + 3 * ROUTER_FULL_ADDRESS_SIZE + 1 + PAYLOAD + SC_SIGN_SIZE + ROUTER_ENCRYPTION_OVERHEAD;
    uint8_t* recording = u_malloc(total * record_size);
    CHECK(recording);
    for (unsigned i = 0; i < total; ++i) {
        struct ll_entry* e = recorded_packet(c, i, 0);
        CHECK(e->len == record_size);
        memcpy(recording + i * record_size, e->dgram, record_size);
        queue_dgram_free(e); queue_entry_free(e);
    }
    uint64_t user = cpu_us(CLOCK_THREAD_CPUTIME_ID), cpu = cpu_us(CLOCK_PROCESS_CPUTIME_ID), start = get_time_us();
    uint64_t last = start;
    while ((received < total || etcp_router_crypto_pending(&n->inst)) && last - start < 30000000) {
        while (sent < total && sent - c->rx_seq < c->max_inflight) {
            struct ll_entry* e = ll_alloc_lldgram(record_size);
            CHECK(e);
            memcpy(e->dgram, recording + sent * record_size, record_size);
            e->len = record_size;
            inject(e);
            sent++;
        }
        unsigned used = window_used(c);
        CHECK(used == sent - received);
        if (used > max_backlog) max_backlog = used;
        uasync_poll(ua, 10);
        struct ll_entry* e;
        while ((e = queue_data_get(n->link.send_input_q))) { queue_dgram_free(e); queue_entry_free(e); }
        queue_resume_callback(n->link.send_input_q);
        uint64_t now = get_time_us();
        if (now - last > max_loop) max_loop = now - last;
        last = now;
    }
    fprintf(stderr, "rx workers=%u packets=%u delivered=%u us=%llu MiB/s=%.2f window=%u rx_window_peak=%llu "
            "loop_gap_max_us=%llu owner_cpu_us=%llu process_cpu_us=%llu\n", workers, total, received,
            (unsigned long long)(last - start), (double)received * MEDIA_BLOCK_DATA_MAX / 1048576 * 1000000 / (last - start),
            c->max_inflight, (unsigned long long)max_backlog, (unsigned long long)max_loop,
            (unsigned long long)(cpu_us(CLOCK_THREAD_CPUTIME_ID) - user), (unsigned long long)(cpu_us(CLOCK_PROCESS_CPUTIME_ID) - cpu));
    CHECK(received == total && !etcp_router_crypto_pending(&n->inst) && !window_used(c));
    uint64_t before_free = get_time_us();
    u_free(recording);
    fprintf(stderr, "replay fixture cleanup bytes=%u release_us=%llu\n", total * record_size, (unsigned long long)(get_time_us() - before_free));
}

int main(int argc, char** argv) {
    workers = argc > 1 ? (unsigned)atoi(argv[1]) : 4;
    total = argc > 2 ? (unsigned)atoi(argv[2]) : 96;
    CHECK(workers >= 1 && workers <= 64 && total >= 32 && total <= 65536);
    debug_config_init(); debug_set_level(DEBUG_LEVEL_WARN); debug_set_categories(DEBUG_CATEGORY_ALL);
    owner = pthread_self(); ua = uasync_create(); CHECK(ua);
    setup(0); setup(1);
    if (argc == 1) check_datagrams();
    // В этом сценарии стенд специально копит 16 DATA до первого ACK. Имитируем
    // уже измеренный прямой путь с BDP 256 КиБ для проверки параллельной криптографии.
    struct bbr model = {.bw_hi = {4 * BW_UNIT}, .bw_lo = UINT32_MAX};
    struct ETCP_LINK path = {.initialized = 1, .link_status = 1, .bbr = &model, .bbr_pacing_rate = 4000000};
    nodes[0].link.links = &path;
    nodes[0].link.rtt_last = 660;
    if (argc > 3 && !strcmp(argv[3], "rx")) {
        replay();
        cleanup(&nodes[0]); cleanup(&nodes[1]); uasync_poll(ua, 0); uasync_destroy(ua, 0);
        return 0;
    }
#ifdef ROUTE_TEST_GATE
    if (argc == 1) check_window();
#endif
    struct ETCP_ROUTER_CONN* c = etcp_router_conn_get_key(&nodes[0].inst, GROUP, nodes[1].inst.my_ed25519_pubkey, SERVICE);
    CHECK(c && c->max_inflight == 32);
    uint64_t user = cpu_us(CLOCK_THREAD_CPUTIME_ID), cpu = cpu_us(CLOCK_PROCESS_CPUTIME_ID);
    uint64_t start = get_time_us(), deadline = start + 30000000, last = start;
    struct ll_entry* burst[16];
    unsigned buffered = 0, stalled = 0;
    while (c->tx_acked != total && last < deadline) {
        produce(c);
        uasync_poll(ua, 10);
        CHECK(c->preparing <= workers * 2 && nodes[0].link.router_prepared <= workers * 2);
        struct ll_queue* q = nodes[0].link.send_input_q;
        if (argc == 1 && q->head && q->head->len >= PAYLOAD && buffered < 16) {
            if (stalled++ < 10) { CHECK(q->count == 1 && c->tx_sent == 1); continue; }
            burst[buffered++] = queue_data_get(q); queue_resume_callback(q);
            if (buffered == 16) {
                for (unsigned i = 0; i < buffered; ++i) {
                    const struct SVC_ROUTE_HDR* h = (const void*)burst[i]->dgram;
                    CHECK(h->seq == wire_data++);
                    nodes[1].inst.api_bindings.callbacks[ETCP_ID_SVC_ROUTE](&nodes[1].link, burst[i]);
                }
                CHECK(etcp_router_crypto_pending(&nodes[1].inst) >= 16);
            }
        } else wire(0);
        wire(1);
        const struct ETCP_ROUTER_CONN* rx = etcp_router_conn_lookup(&nodes[1].inst, GROUP, nodes[0].inst.my_ed25519_pubkey, SERVICE);
        uint64_t pending = rx ? window_used(rx) : 0;
        if (pending > max_backlog) max_backlog = pending;
        uint64_t now = get_time_us();
        if (now - last > max_loop) max_loop = now - last;
        last = now;
    }
    fprintf(stderr, "workers=%u packets=%u wire=%u delivered=%u ack=%u us=%llu MiB/s=%.2f loop_gap_max_us=%llu rx_window_peak=%llu owner_cpu_us=%llu process_cpu_us=%llu\n",
            workers, sent, wire_data, received, c->tx_acked, (unsigned long long)(last - start),
            (double)received * MEDIA_BLOCK_DATA_MAX / 1048576 * 1000000 / (last - start),
            (unsigned long long)max_loop, (unsigned long long)max_backlog,
            (unsigned long long)(cpu_us(CLOCK_THREAD_CPUTIME_ID) - user), (unsigned long long)(cpu_us(CLOCK_PROCESS_CPUTIME_ID) - cpu));
    CHECK(sent == total && wire_data == total && received == total && c->tx_acked == total && !c->c_retrans_done);
#ifdef ROUTE_TEST_GATE
    CHECK(operations[0] > total && operations[1] > total);
    if (workers > 1) CHECK(overtaken[0] == 1 && overtaken[1] == 1);
#endif
    if (argc == 1) {
        // Отмена нескольких ещё не обработанных заданий и уже опубликованных результатов.
        uint32_t seq = c->tx_seq, ack = c->tx_acked;
        expected_size = 27;
        inject(datagram_wire(expected_mode,expected_size));
        drain_rx();
        CHECK(datagrams == 5 && c->tx_seq == seq && c->tx_acked == ack);
        check_rx_window();
        total += 8; produce(c); uasync_poll(ua, 0);
        etcp_router_conn_restart(&nodes[0].inst, GROUP, nodes[1].inst.node_id, SERVICE);
        CHECK(!c->preparing && !nodes[0].link.router_prepared);
        etcp_router_conn_destroyed(&nodes[0].link);
    }
    cleanup(&nodes[0]); cleanup(&nodes[1]); uasync_poll(ua, 0); uasync_destroy(ua, 0);
    return 0;
}
