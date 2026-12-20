#include "etcp_link_io.h"
/* Real ETCP lifecycle, AES-CCM and common ingress; deterministic encrypted wire faults. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>
#include "etcp.h"
#include "etcp_api.h"
#include "etcp_connections.h"
#include "etcp_debug.h"
#include "etcp_rs.h"
#include "crypto_pool.h"
#include "etcp_session.h"
#include "config_parser.h"
#include "../lib/debug_config.h"
#include "../lib/mem.h"
#include "../lib/reed_solomon.h"
#include "test_clock.h"
#include "topo_node_rtt.h"

#define CHECK(x) do { if (!(x)) { fprintf(stderr,"FAIL %s:%d: %s\n",__func__,__LINE__,#x); exit(1); } } while (0)
struct endpoint { struct UTUN_INSTANCE inst; struct utun_config cfg; struct ETCP_CONN* c; struct ETCP_SOCKET sock; struct ETCP_LINK links[2]; };
struct frame { int from; size_t len; uint8_t bytes[PACKET_DATA_SIZE]; };
static struct endpoint ep[2];
static struct UASYNC* ua;
static struct frame frames[4096], saved[4];
static unsigned head, tail, drops, reinit[2], down[2];
static int drop[2][3], blackhole, dead_primary;
static unsigned loss_run, drop_gap, gap_frames, gap_data_drops;
static unsigned rs_drop_tail, rs_data_drops, rs_seen_k, rs_seen_r, rs_ack_count, rs_parity_count, rs_drop_parity;
static unsigned rs_last_parity_index;
static int fail_message;
static unsigned messages[2];
struct ll_entry* __real_ll_alloc_lldgram(uint16_t);
struct ll_entry* __wrap_ll_alloc_lldgram(uint16_t len) {
    if (fail_message) { fail_message--; return NULL; }
    return __real_ll_alloc_lldgram(len);
}
static char dump_message[512];
static unsigned dump_count, dump_warnings;

// Перехватывает диагностический вывод без временных файлов и изменения библиотек.
static void capture_dump(int level, const char* category, const char* message) {
    if (strcmp(category, "dump")) return;
    if (level == DEBUG_LEVEL_WARN) { dump_warnings++; return; }
    if (level != DEBUG_LEVEL_DEBUG) return;
    snprintf(dump_message, sizeof(dump_message), "%s", message);
    dump_count++;
}

// ACK/payload должны корректно декодировать все 32 бита, включая границу знакового int.
static void debug_sequence_boundaries(void) {
    const uint32_t values[] = {0, 1, 0x7f000000, 0x7fffffff, 0x80000000, 0xff000000, UINT32_MAX};
    unsigned capacity = ETCP_ACK_BASE_SIZE > ETCP_PAYLOAD_HEADER_SIZE ? ETCP_ACK_BASE_SIZE : ETCP_PAYLOAD_HEADER_SIZE;
    struct ETCP_DGRAM* pkt = u_calloc(1, sizeof(*pkt) + capacity); CHECK(pkt);
    debug_level_t saved = g_debug_config.category_levels[DEBUG_CATEGORY_DUMP];
    int console = g_debug_config.console_enabled;
    debug_set_category_level(DEBUG_CATEGORY_DUMP, DEBUG_LEVEL_DEBUG);
    debug_enable_console(0);
    debug_set_log_hook(capture_dump);
    for (unsigned i = 0; i < sizeof(values) / sizeof(values[0]); i++) {
        for (int ack = 0; ack < 2; ack++) {
            memset(pkt->data, 0, capacity);
            pkt->data[0] = ack ? ETCP_SECTION_ACK : ETCP_SECTION_PAYLOAD;
            pkt->data_len = ack ? ETCP_ACK_BASE_SIZE : ETCP_PAYLOAD_HEADER_SIZE;
            for (int j = 0; j < 4; j++) pkt->data[1 + ack + j] = (uint8_t)(values[i] >> (8 * j));
            const uint16_t attempt_no = UINT16_MAX;
            if (!ack) for (unsigned j = 0; j < 2; j++) pkt->data[5+j] = (uint8_t)(attempt_no >> (8*j));
            if (ack) pkt->data[6] = pkt->data[7] = 255;
            dump_count = 0; dump_message[0] = 0;
            etcp_dump_pkt_sections(pkt, NULL, 0);
            char expected[80];
            if (ack) snprintf(expected, sizeof(expected), " ack=%u/0 dup=65535", values[i]);
            else snprintf(expected, sizeof(expected), " payload=0(seq=%u attempt=%u)", values[i], attempt_no);
            CHECK(dump_count == 1 && strstr(dump_message, expected));
        }
    }
    // Укороченная секция не должна читать отсутствующие байты или печатать выдуманный seq.
    for (int ack = 0; ack < 2; ack++) {
        pkt->data[0] = ack ? ETCP_SECTION_ACK : ETCP_SECTION_PAYLOAD;
        for (unsigned len = 0; len < (ack ? ETCP_ACK_BASE_SIZE : ETCP_PAYLOAD_HEADER_SIZE); len++) {
            pkt->data_len = len; dump_count = 0; dump_message[0] = 0;
            etcp_dump_pkt_sections(pkt, NULL, 1);
            CHECK(dump_count == 1 && !strstr(dump_message, ack ? " ack=" : " payload="));
        }
    }
    // Длинный пакет обязан безопасно усекать дамп, в том числе при выключенной категории.
    u_free(pkt);
    pkt = u_calloc(1, sizeof(*pkt) + 32 * ETCP_ACK_BASE_SIZE); CHECK(pkt);
    for (int ack = 0; ack < 2; ack++) {
        unsigned width = ack ? ETCP_ACK_BASE_SIZE : 5;
        pkt->data_len = 32 * width;
        memset(pkt->data, 0, 32 * ETCP_ACK_BASE_SIZE);
        for (unsigned offset = 0; offset < pkt->data_len; offset += width) {
            pkt->data[offset] = ack ? ETCP_SECTION_ACK : ETCP_SECTION_TIMESTAMP;
            memset(pkt->data + offset + (ack ? 2 : 1), 255, width - (ack ? 2 : 1));
            if (ack) pkt->data[offset + ETCP_ACK_MARKS_AT] = 0;
        }
        for (int enabled = 0; enabled < 2; enabled++) {
            debug_set_category_level(DEBUG_CATEGORY_DUMP, enabled ? DEBUG_LEVEL_DEBUG : DEBUG_LEVEL_DISABLED);
            dump_count = dump_warnings = 0; dump_message[0] = 0;
            etcp_dump_pkt_sections(pkt, NULL, enabled);
            if (enabled) CHECK(dump_count == 1 && dump_warnings == 1 && strstr(dump_message, " [truncated]"));
            else CHECK(dump_count == 0 && dump_warnings == 0);
        }
    }
    // Положительный ACK: footer полностью проверяется до чтения, следующая секция не теряется.
    u_free(pkt);
    unsigned ack_size = etcp_ack_section_size(1);
    pkt = u_calloc(1, sizeof(*pkt) + 10 * ack_size); CHECK(pkt);
    pkt->data[0] = ETCP_SECTION_ACK; pkt->data[1] = 1;
    memset(pkt->data + ETCP_ACK_BASE_SIZE + ETCP_ACK_ENTRY_SIZE, 255, ETCP_ACK_RX_POINT_SIZE);
    debug_set_category_level(DEBUG_CATEGORY_DUMP, DEBUG_LEVEL_DEBUG);
    for (unsigned len = ETCP_ACK_BASE_SIZE; len < ack_size; len++) {
        pkt->data_len = len; dump_count = dump_warnings = 0; dump_message[0] = 0;
        etcp_dump_pkt_sections(pkt, NULL, 0);
        CHECK(dump_count == 1 && dump_warnings == 1 && !strstr(dump_message, " rx="));
    }
    pkt->data[ack_size] = ETCP_SECTION_TIMESTAMP;
    pkt->data[ack_size+5] = ETCP_SECTION_PAYLOAD;
    pkt->data[ack_size+6] = 42; pkt->data[ack_size+10] = 99;
    pkt->data_len = ack_size + 5 + ETCP_PAYLOAD_HEADER_SIZE + 1;
    dump_count = dump_warnings = 0; dump_message[0] = 0;
    etcp_dump_pkt_sections(pkt, NULL, 0);
    CHECK(dump_count == 1 && !dump_warnings && strstr(dump_message, " rx=18446744073709551615/18446744073709551615us"));
    CHECK(strstr(dump_message, " ch_ts=0/0") && strstr(dump_message, " payload=1(seq=42 attempt=99)"));
    for (unsigned i = 1; i < 10; i++) memcpy(pkt->data + i*ack_size, pkt->data, ack_size);
    pkt->data_len = 10 * ack_size;
    dump_count = dump_warnings = 0; dump_message[0] = 0;
    etcp_dump_pkt_sections(pkt, NULL, 1);
    CHECK(dump_count == 1 && dump_warnings == 1 && strstr(dump_message, " [truncated]"));
    debug_set_log_hook(NULL);
    debug_enable_console(console);
    debug_set_category_level(DEBUG_CATEGORY_DUMP, saved);
    u_free(pkt);
    puts("PASS diagnostic uint32 boundaries, truncated sections and long ACK/timestamp dumps");
}

static ssize_t capture(socket_t fd, const void* data, size_t len, const struct sockaddr* addr, socklen_t alen,
                       struct ETCP_LINK* link, void* arg) {
    (void)fd; (void)addr; (void)alen;
    int from = (int)(intptr_t)arg;
    CHECK(len <= sizeof(frames[0].bytes));
    if (blackhole || (dead_primary && link->local_link_id == 1)) { drops++; return len; }
    CHECK(tail-head < 4096);
    struct frame* f = &frames[tail++ % 4096]; f->from = from; f->len = len; memcpy(f->bytes,data,len);
    return len;
}
static void event(struct ETCP_CONN* c, int ev, void* arg) {
    (void)c; int i = (int)(intptr_t)arg;
    if (ev == ETCP_CBK_EVENT_REINIT) reinit[i]++;
    if (ev == ETCP_CBK_EVENT_DOWN) down[i]++;
}

/* Детерминированные потери после расшифрования, до передачи ядру. */
static int gap_test_drop(const struct ETCP_DGRAM* pkt, size_t len, int from) {
    if ((!loss_run && !rs_drop_tail) || pkt->data[0] != ETCP_SESSION_DATA ||
        len <= ETCP_ENCRYPTED_HDR_SIZE + ETCP_SESSION_HEADER_SIZE) return 0;
    const uint8_t* data = pkt->data + ETCP_SESSION_HEADER_SIZE;
    unsigned remaining = len - ETCP_ENCRYPTED_HDR_SIZE - ETCP_SESSION_HEADER_SIZE;
    while (remaining) {
        unsigned size;
        switch (*data) {
            case ETCP_SECTION_ACK:
                CHECK(remaining >= ETCP_ACK_BASE_SIZE); size = etcp_ack_wire_size(data); CHECK(size <= remaining);
                if (rs_drop_tail && from) for (unsigned i = 0; i < data[1]; i++) {
                    if (etcp_ack_read_item(data, i).delay_us == ETCP_ACK_RS_RECOVERED) rs_ack_count++;
                }
                break;
            case ETCP_SECTION_LOSS_REPORT: CHECK((size = etcp_loss_report_section_size(data, remaining))); break;
            case ETCP_SECTION_RS_REPORT: CHECK((size = etcp_rs_feedback_size(data, remaining))); break;
            case ETCP_SECTION_TIMESTAMP: size = 5; break;
            case ETCP_SECTION_PATH_CHECK:
            case ETCP_SECTION_PATH_ECHO: size = ETCP_PATH_SECTION_SIZE; break;
            case ETCP_SECTION_FILLER: CHECK(remaining >= 3); size = 3 + data[1] + 256u*data[2]; break;
            case ETCP_SECTION_ACK_REQUEST: size = 1; break;
            case ETCP_SECTION_FORWARD_REF: size = ETCP_FORWARD_REF_SIZE; break;
            case ETCP_SECTION_GAP:
                CHECK(from == 1 && (size = etcp_gap_section_size(data, remaining)));
                gap_frames++;
                if (drop_gap) { drop_gap--; return 1; }
                break;
            case ETCP_SECTION_PAYLOAD: {
                CHECK(remaining >= ETCP_PAYLOAD_HEADER_SIZE);
                uint32_t number = 0;
                for (unsigned i = 0; i < 4; i++) number |= (uint32_t)data[7 + i] << (8 * i);
                if (!from && number >= 2 && number < 2 + loss_run) { gap_data_drops++; return 1; }
                return 0;
            }
            case ETCP_SECTION_RS_BLOCK: {
                struct etcp_rs_block block;
                CHECK(etcp_rs_parse(data, remaining, &block));
                if (!rs_drop_tail || from) return 0;
                unsigned k = block.n - block.r;
                rs_seen_k = k; rs_seen_r = block.r;
                if (block.index >= k) {
                    rs_last_parity_index = block.index; rs_parity_count++;
                    return rs_drop_parity && rs_parity_count == 1;
                }
                if (block.index + rs_drop_tail >= k) { rs_data_drops++; return 1; }
                return 0;
            }
            default: CHECK(0); return 0;
        }
        CHECK(size <= remaining); data += size; remaining -= size;
    }
    return 0;
}

static void deliver(const struct frame* f, int allow_drop) {
    int to = 1-f->from;
    struct ETCP_DGRAM* p = memory_pool_alloc(ep[to].inst.pkt_pool); CHECK(p);
    size_t len = 0;
    CHECK(sc_decrypt(&ep[to].c->crypto_ctx,f->bytes,f->len,(uint8_t*)&p->timestamp,&len) == SC_OK);
    CHECK(len >= 4);
    int kind = p->data[0] - ETCP_SESSION_HELLO;
    if (allow_drop && kind >= 0 && kind < 3 && drop[f->from][kind]) {
        drop[f->from][kind]--; drops++; memory_pool_free(ep[to].inst.pkt_pool,p); return;
    }
    if (allow_drop && gap_test_drop(p, len, f->from)) { memory_pool_free(ep[to].inst.pkt_pool,p); return; }
    if (kind == 0 && !saved[0].len) saved[0] = *f;
    if (kind == 2 && !saved[1].len) saved[1] = *f;
    CHECK(etcp_packet_decrypted(&ep[to].sock,p,&ep[to].links[0],len) == 0);
}
static void pump(void) {
    test_clock_poll(ua,1);
    unsigned end = tail; // callbacks can append replies
    while (head < end) { struct frame f = frames[head++ % 4096]; deliver(&f,1); }
}
static void converge(void) {
    uint64_t deadline = get_time_tb()+40000;
    while (get_time_tb() < deadline) {
        pump();
        if (!ep[0].c->reinit_pending && !ep[1].c->reinit_pending && !ep[0].c->session_timer && !ep[1].c->session_timer && head == tail) break;
    }
    for (int i=0;i<2;i++) {
        CHECK(ep[i].c->initialized && !ep[i].c->session_required && !ep[i].c->reinit_pending);
        CHECK(!ep[i].c->session_timer && !ep[i].c->close_requested && !down[i]);
        CHECK(ep[i].c->peer_reset_id == ep[1-i].c->reset_id);
    }
}
static void setup(int multi) {
    memset(ep,0,sizeof(ep)); memset(drop,0,sizeof(drop)); memset(saved,0,sizeof(saved));
    memset(reinit,0,sizeof(reinit)); memset(down,0,sizeof(down)); head=tail=drops=0; blackhole=dead_primary=0;
    loss_run=drop_gap=gap_frames=gap_data_drops=0;
    rs_drop_tail=rs_data_drops=rs_seen_k=rs_seen_r=rs_ack_count=rs_parity_count=rs_drop_parity=0;
    rs_last_parity_index = 0;
    ua = uasync_create(); CHECK(ua);
    for (int i=0;i<2;i++) {
        ep[i].inst.ua=ua; ep[i].inst.node_id=i+1; ep[i].inst.config=&ep[i].cfg;
        ep[i].inst.connections=queue_new(ua,16, offsetof(struct conn_queue_entry, x25519), SC_PUBKEY_SIZE,"session_test");
        ep[i].inst.pkt_pool=memory_pool_init(sizeof(struct ETCP_DGRAM)+PACKET_DATA_SIZE,"session_packets");
        ep[i].inst.ack_pool=memory_pool_init(sizeof(struct ACK_PACKET),"session_acks"); CHECK(ep[i].inst.ack_pool);
        CHECK(sc_generate_keypair(&ep[i].inst.my_keys) == SC_OK);
        ep[i].c=etcp_connection_create(&ep[i].inst,"session_test"); CHECK(ep[i].c);
        ep[i].c->peer_node_id=2-i; ep[i].c->links_up=1;
        etcp_conn_add_cbk(ep[i].c,event,(void*)(intptr_t)i,ETCP_CBK_EVENT_REINIT|ETCP_CBK_EVENT_DOWN);
        CHECK(sc_init_ctx(&ep[i].c->crypto_ctx,&ep[i].inst.my_keys) == SC_OK);
        ep[i].sock.instance=&ep[i].inst;
        for (int j=0;j<=multi;j++) {
            struct ETCP_LINK* l=&ep[i].links[j];
            l->etcp=ep[i].c; l->conn=&ep[i].sock; l->local_link_id=l->remote_link_id=j+1;
            l->initialized=l->link_status=l->recv_keepalive=l->remote_keepalive=1;
            l->link_state=LINK_STATE_CONNECTED; l->mtu=1280; l->remote_addr.ss_family=AF_INET;
            l->send_hook=capture; l->send_hook_ctx=(void*)(intptr_t)i;
            CHECK(etcp_tx_link_init(l) == 0);
        }
        if (multi) ep[i].links[0].next=&ep[i].links[1];
        ep[i].c->links=&ep[i].links[0];
    }
    for (int i=0;i<2;i++) {
        ep[i].c->peer_reset_id=ep[1-i].c->reset_id;
        CHECK(sc_set_peer_public_key(&ep[i].c->crypto_ctx,ep[1-i].inst.my_keys.public_key,0) == SC_OK);
        etcp_conn_ready(ep[i].c);
    }
}
static void teardown(void) {
    for (int i=0;i<2;i++) {
        etcp_rs_instance_stop(&ep[i].inst);
        topo_node_rtt_stop(&ep[i].inst);
        for (int j=0;j<2;j++) {
            etcp_link_io_destroy(&ep[i].links[j]);
            if (ep[i].links[j].attempts) etcp_tx_link_destroy(&ep[i].links[j]);
            if (ep[i].links[j].rx_timeout_timer) uasync_cancel_timeout(ua, ep[i].links[j].rx_timeout_timer);
            if (ep[i].links[j].keepalive_timer) uasync_cancel_timeout(ua, ep[i].links[j].keepalive_timer);
        }
        ep[i].c->links=NULL; // fixture owns synthetic authenticated links
        etcp_connection_close(ep[i].c);
    }
    uasync_poll(ua,0);
    for (int i=0;i<2;i++) {
        queue_free(ep[i].inst.connections); memory_pool_destroy(ep[i].inst.pkt_pool); memory_pool_destroy(ep[i].inst.ack_pool);
    }
    uasync_poll(ua,0); CHECK(ua->timer_alloc_count == ua->timer_free_count); uasync_destroy(ua,0);
}

// Пересоздаём настоящий ETCP_CONN с теми же ключами; линки/сокеты принадлежат fixture.
static void fresh_endpoint(int i) {
    for (int j = 0; j < 2; j++) {
        struct ETCP_LINK* link = &ep[i].links[j];
        etcp_link_io_destroy(link);
        if (link->attempts) etcp_tx_link_destroy(link);
        if (link->keepalive_timer) { uasync_cancel_timeout(ua, link->keepalive_timer); link->keepalive_timer = NULL; }
        if (link->rx_timeout_timer) { uasync_cancel_timeout(ua, link->rx_timeout_timer); link->rx_timeout_timer = NULL; }
    }
    ep[i].c->links = NULL;
    etcp_connection_close(ep[i].c); uasync_poll(ua, 0);
    ep[i].c = etcp_connection_create(&ep[i].inst, "fresh_session"); CHECK(ep[i].c);
    ep[i].c->peer_node_id = 2 - i;
    CHECK(sc_init_ctx(&ep[i].c->crypto_ctx, &ep[i].inst.my_keys) == SC_OK);
    CHECK(sc_set_peer_public_key(&ep[i].c->crypto_ctx, ep[1-i].inst.my_keys.public_key, SC_PEER_PUBKEY_BIN) == SC_OK);
    struct ll_entry* entry = ep[i].c->conn_queue_entry;
    queue_remove_data(ep[i].c->conn_queue, entry);
    ((struct conn_queue_entry*)entry->data)->peer_node_id = ep[i].c->peer_node_id;
    CHECK(queue_data_put_with_index(ep[i].c->conn_queue, entry) == 0);
    ep[i].c->links = &ep[i].links[0];
    for (int j = 0; j < 2; j++) { ep[i].links[j].etcp = ep[i].c; CHECK(etcp_tx_link_init(&ep[i].links[j]) == 0); }
    etcp_conn_add_cbk(ep[i].c, event, (void*)(intptr_t)i, ETCP_CBK_EVENT_REINIT | ETCP_CBK_EVENT_DOWN);
    reinit[i] = down[i] = 0;
}

static void transport_ready(int i, int j) {
    struct ETCP_LINK* link = &ep[i].links[j];
    link->keepalive_interval = link->ka_period_ms = 1000; link->keepalive_timeout = 10000;
    etcp_link_enter_ready_tcp(link);
}

static void run_until(uint64_t end) {
    while (get_time_tb() < end) pump();
}

static void initial_session_case(int scenario) {
    setup(scenario == 4 || scenario == 5);
    uint64_t local = ep[0].c->reset_id;
    ep[0].c->next_tx_id = 73; ep[0].c->last_delivered_id = 42; ep[0].c->got_initial_pkt = 1;
    if (scenario == 5) {
        transport_ready(0, 1);
        CHECK(!ep[0].c->session_required && !ep[0].c->session_timer && !reinit[0]);
        CHECK(ep[0].c->reset_id == local && ep[0].c->next_tx_id == 73 && ep[0].c->last_delivered_id == 42);
    } else {
        if (scenario >= 1 && scenario <= 3) fresh_endpoint(0);
        fresh_endpoint(1);
        etcp_conn_apply_peer_reset_id(ep[1].c, ep[0].c->reset_id);
        if (scenario >= 1 && scenario <= 3) {
            if (scenario != 1) etcp_conn_apply_peer_reset_id(ep[0].c, ep[1].c->reset_id);
            transport_ready(0, 0);
        }
        transport_ready(1, 0);
        CHECK(ep[1].c->session_required && !ep[1].c->initialized);
        if (scenario == 3 || scenario == 4) for (int i = 0; i < 2; i++) drop[i][2] = INT_MAX;
        if (scenario == 3) {
            unsigned before = tail;
            run_until(get_time_tb() + 6000);
            CHECK(ep[0].c->session_required && ep[1].c->session_required && drops);
            DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Dropped CONFIRM: frames=%u dropped=%u interval=600ms", tail - before, drops);
            CHECK(tail - before < 100); // Без таймера встречные CHALLENGE порождают тысячи ответов.
        } else if (scenario == 4) {
            for (unsigned k = 0; k < 100 && !ep[1].c->session_challenge; k++) pump();
            CHECK(ep[1].c->session_required && ep[1].c->session_challenge);
            uint64_t cookie = ep[1].c->session_challenge, started = ep[1].c->session_started;
            void* timer = ep[1].c->session_timer;
            transport_ready(1, 1);
            CHECK(ep[1].c->session_challenge == cookie && ep[1].c->session_started == started && ep[1].c->session_timer == timer);
        }
        memset(drop, 0, sizeof(drop)); converge();
        if (scenario == 0 || scenario == 4) {
            CHECK(ep[0].c->reset_id == local && ep[0].c->next_tx_id == 1 && ep[0].c->last_delivered_id == 0);
            CHECK(reinit[0] == 1 && reinit[1] == 0);
        }
    }
    teardown();
    printf("PASS initial session scenario %d (restart, cold start, simultaneous, lost CONFIRM, pending/ready second link)\n", scenario);
}

static void restart_during_confirmation(void) {
    setup(0);
    fresh_endpoint(1); etcp_conn_apply_peer_reset_id(ep[1].c, ep[0].c->reset_id); transport_ready(1, 0);
    for (int i = 0; i < 2; i++) drop[i][2] = INT_MAX;
    for (unsigned k = 0; k < 100 && !ep[0].c->session_challenge; k++) pump();
    CHECK(ep[0].c->session_challenge);
    uint64_t old_peer = ep[0].c->peer_reset_id, candidate = ep[1].c->reset_id;
    // Сохраняем правильный ответ первой попытки; после второго рестарта он должен стать stale.
    struct ETCP_DGRAM* packet = memory_pool_alloc(ep[1].inst.pkt_pool); CHECK(packet);
    packet->link = &ep[1].links[0]; packet->data_len = ETCP_SESSION_CONTROL_SIZE; packet->noencrypt_len = 0;
    etcp_session_encode(packet->data, ETCP_SESSION_CONFIRM, candidate, ep[0].c->reset_id);
    uint64_t cookie = htobe64(ep[0].c->session_challenge); memcpy(packet->data + 17, &cookie, sizeof(cookie));
    unsigned last = tail;
    CHECK(etcp_encrypt_send(packet) > 0); memory_pool_free(ep[1].inst.pkt_pool, packet);
    CHECK(tail == last + 1); struct frame stale = frames[last % 4096];
    fresh_endpoint(1); etcp_conn_apply_peer_reset_id(ep[1].c, ep[0].c->reset_id); transport_ready(1, 0);
    CHECK(ep[1].c->reset_id != candidate);
    for (unsigned k = 0; k < 100 && ep[0].c->session_candidate != ep[1].c->reset_id; k++) pump();
    CHECK(ep[0].c->session_candidate == ep[1].c->reset_id);
    deliver(&stale, 0); CHECK(ep[0].c->peer_reset_id == old_peer && !reinit[0]);
    memset(drop, 0, sizeof(drop)); converge(); CHECK(reinit[0] == 1);
    teardown();
    puts("PASS peer restarts during confirmation; old valid CONFIRM cannot adopt the previous epoch");
}
static struct frame stream_packet(int data) {
    struct ETCP_DGRAM* p=memory_pool_alloc(ep[0].inst.pkt_pool); CHECK(p);
    p->link=&ep[0].links[0]; p->noencrypt_len=0; p->data_len=8; memset(p->data,0,8); p->data[0]=data ? 0 : 1; if (data) p->data[1]=99;
    CHECK(etcp_encrypt_send(p)>0); memory_pool_free(ep[0].inst.pkt_pool,p);
    CHECK(tail == head+1); struct frame f=frames[head++ % 4096]; return f;
}
static void data_header_validation(void) {
    setup(0);
    uint8_t data[ETCP_SESSION_HEADER_SIZE + ETCP_ACK_BASE_SIZE] = {0};
    struct ETCP_CONN* c = ep[1].c;
    etcp_session_encode(data, ETCP_SESSION_DATA, c->peer_reset_id, c->reset_id);
    data[ETCP_SESSION_HEADER_SIZE] = ETCP_SECTION_ACK;
    CHECK(etcp_session_accept_data(c, data, sizeof(data)));
    CHECK(!etcp_session_accept_data(c, data, 0));
    CHECK(!etcp_session_accept_data(c, data, ETCP_SESSION_HEADER_SIZE));
    data[0] = ETCP_SECTION_ACK;
    CHECK(!etcp_session_accept_data(c, data, sizeof(data)));
    data[0] = ETCP_SESSION_DATA_OLD;
    CHECK(!etcp_session_accept_data(c, data, sizeof(data)));
    data[0] = ETCP_SESSION_DATA;
    data[ETCP_SESSION_HEADER_SIZE] = ETCP_SESSION_DATA;
    for (unsigned i = 4; i < 1024; i++) CHECK(!etcp_session_accept_data(c, data, sizeof(data)));
    CHECK(c->session_data_errors == 1024);
    data[ETCP_SESSION_HEADER_SIZE] = ETCP_SECTION_ACK;
    CHECK(etcp_session_accept_data(c, data, sizeof(data)));
    CHECK(c->session_data_errors == 1024 && c->initialized && !c->reinit_pending);
    teardown();
    puts("PASS session DATA header validation and rejection counter");
}
static void timestamp_boundaries(void) {
    setup(0);
    struct ETCP_LINK* link = &ep[0].links[0];
    link->rtt_last = 1000;
    for (int i = 0; i < 2; i++) {
        struct ETCP_DGRAM* p = memory_pool_alloc(ep[0].inst.pkt_pool); CHECK(p);
        p->link = link; p->timestamp = UINT16_MAX; p->data_len = 5; p->data[0] = ETCP_SECTION_TIMESTAMP;
        uint16_t ret = get_current_timestamp() - (i ? 30000 : 10);
        p->data[1] = ret; p->data[2] = ret >> 8;
        p->data[3] = p->data[4] = i ? 0 : 255;
        etcp_conn_input(p);
        CHECK(link->jitter > 0); // предыдущий RTT нельзя перезаписывать до вычисления разницы
        CHECK(link->jitter <= (uint64_t)UINT16_MAX * 65536);
        CHECK(link->recv_dt_avg_tx != 0 && link->recv_dt_avg_rx != 0);
    }
    teardown();
    puts("PASS timestamp wrap, negative offsets and changing RTT");
}
static void receive_window_case(int wrap) {
    setup(0);
    struct ETCP_CONN* c = ep[0].c;
    ep[0].inst.data_pool = memory_pool_init(PACKET_DATA_SIZE, "window payload"); CHECK(ep[0].inst.data_pool);
    queue_set_callback(c->input_send_q, NULL, NULL); // выделенные seq наблюдаем до физической отправки
    c->next_tx_id = wrap ? 5 : MAX_INFLIGHT_SIZE + 1;
    c->rx_ack_till = c->next_tx_id - MAX_INFLIGHT_SIZE - 1;
    uint32_t next = c->next_tx_id, till = c->rx_ack_till;
    struct ETCP_FRAGMENT* f = (struct ETCP_FRAGMENT*)queue_entry_new(sizeof(*f) - sizeof(struct ll_entry)); CHECK(f);
    f->ll.dgram = memory_pool_alloc(ep[0].inst.data_pool); CHECK(f->ll.dgram);
    f->ll.dgram_pool = ep[0].inst.data_pool; f->ll.len = 1;
    CHECK(queue_data_put(c->input_queue, &f->ll) == 0);
    CHECK(c->input_queue->count == 1 && c->next_tx_id == next);
    for (int cumulative = 0; cumulative < 2; cumulative++) {
        struct ETCP_DGRAM* p = memory_pool_alloc(ep[0].inst.pkt_pool); CHECK(p);
        p->link = &ep[0].links[0]; p->data_len = etcp_ack_section_size(!cumulative);
        memset(p->data, 0, p->data_len); p->data[0] = ETCP_SECTION_ACK; p->data[1] = !cumulative;
        if (!cumulative) p->data[ETCP_ACK_BASE_SIZE+4] = 1;
        uint32_t ack = till + cumulative, selective = next - 1;
        for (int i = 0; i < 4; i++) { p->data[2+i] = ack >> (8*i); p->data[8+i] = selective >> (8*i); }
        etcp_conn_input(p); uasync_poll(ua, 0);
        if (!cumulative) CHECK(c->input_queue->count == 1 && c->next_tx_id == next);
        else CHECK(c->input_queue->count == 0 && c->next_tx_id == next + 1 && c->input_send_q->count == 1);
    }
    teardown();
    memory_pool_destroy(ep[0].inst.data_pool); ep[0].inst.data_pool = NULL;
    printf("PASS receive-window backpressure and cumulative ACK resume (wrap=%d)\n", wrap);
}
static void receive_after_oom(struct ETCP_CONN* conn, struct ll_entry* entry) {
    int side = conn == ep[1].c;
    CHECK(entry->len == 2 && entry->dgram[0] == 253 && entry->dgram[1] == 42);
    messages[side]++; queue_dgram_free(entry); queue_entry_free(entry);
}

static void receive_assembly_sequence(struct ETCP_CONN* conn, struct ll_entry* entry) {
    CHECK(conn == ep[1].c && entry->len == 2 && entry->dgram[0] == 253 && entry->dgram[1] == messages[1] + 1);
    messages[1]++; queue_dgram_free(entry); queue_entry_free(entry);
}

static void feed_assembly_fragment(uint8_t seq) {
    struct ETCP_DGRAM* pkt = memory_pool_alloc(ep[1].inst.pkt_pool); CHECK(pkt);
    memset(pkt, 0, sizeof(*pkt)); pkt->link = &ep[1].links[0]; pkt->data_len = ETCP_PAYLOAD_HEADER_SIZE + 4;
    memset(pkt->data, 0, pkt->data_len);
    pkt->data[0] = ETCP_SECTION_PAYLOAD;
    pkt->data[1] = seq; pkt->data[5] = 1; pkt->data[7] = seq; pkt->data[11] = 1; pkt->data[12] = 1;
    pkt->data[ETCP_PAYLOAD_HEADER_SIZE] = 2;
    pkt->data[ETCP_PAYLOAD_HEADER_SIZE + 2] = 253; pkt->data[ETCP_PAYLOAD_HEADER_SIZE + 3] = seq;
    etcp_conn_input(pkt);
}

static void receive_assembly_slices(int reset) {
    setup(0); messages[1] = 0;
    ep[1].inst.data_pool = memory_pool_init(PACKET_DATA_SIZE, "assembly payload"); CHECK(ep[1].inst.data_pool);
    CHECK(etcp_bind(&ep[1].inst, 253, receive_assembly_sequence) == 0);
    struct ETCP_CONN* c = ep[1].c;
    feed_assembly_fragment(1);
    for (unsigned seq = 3; seq <= 66; seq++) feed_assembly_fragment(seq);
    CHECK(messages[1] == 1 && c->recv_q->count == 64);
    feed_assembly_fragment(2);
    unsigned delivered = messages[1];
    CHECK(delivered >= 2 && delivered <= 33 && c->last_delivered_id == delivered && c->rx_assembly.ua == ua);
    if (reset) etcp_conn_reset(c);
    uasync_drain_immediate(ua);
    CHECK(!c->rx_assembly.ua && !c->recv_q->count);
    CHECK(messages[1] == (reset ? delivered : 66) && c->last_delivered_id == (reset ? 0 : 66));
    teardown(); memory_pool_destroy(ep[1].inst.data_pool);
    printf("PASS receive assembly slices preserve order; deferred work %s\n", reset ? "cancelled by reset" : "drained");
}

static struct frame encrypted_message(int from) {
    struct ETCP_DGRAM* pkt = memory_pool_alloc(ep[from].inst.pkt_pool); CHECK(pkt);
    memset(pkt, 0, sizeof(*pkt)); pkt->link = &ep[from].links[0];
    pkt->data_len = ETCP_ACK_BASE_SIZE + ETCP_PAYLOAD_HEADER_SIZE + 4; pkt->payload_len = 4;
    pkt->data[0] = ETCP_SECTION_ACK;
    unsigned offset = ETCP_ACK_BASE_SIZE;
    pkt->data[offset] = ETCP_SECTION_PAYLOAD; pkt->data[offset+1] = 1; pkt->data[offset+5] = 1;
    pkt->data[offset+7] = 1; pkt->data[offset+11] = 1; pkt->data[offset+12] = 1;
    offset += ETCP_PAYLOAD_HEADER_SIZE;
    pkt->data[offset] = 2; pkt->data[offset+2] = 253; pkt->data[offset+3] = 42;
    unsigned before = tail; CHECK(etcp_encrypt_send(pkt) > 0); CHECK(tail == before+1 && head == before);
    memory_pool_free(ep[from].inst.pkt_pool, pkt);
    return frames[head++ % 4096];
}

static void oom_session_recovery(void) {
    setup(1); memset(messages, 0, sizeof(messages));
    for (int i = 0; i < 2; i++) {
        ep[i].inst.data_pool = memory_pool_init(PACKET_DATA_SIZE, "OOM session payload"); CHECK(ep[i].inst.data_pool);
        CHECK(etcp_bind(&ep[i].inst, 253, receive_after_oom) == 0);
        for (int j = 0; j < 2; j++) {
            ep[i].links[j].keepalive_interval = ep[i].links[j].ka_period_ms = 1000;
            ep[i].links[j].keepalive_timeout = 10000;
        }
    }
    uint64_t source_epoch = ep[0].c->reset_id, failed_epoch = ep[1].c->reset_id;
    struct frame old = encrypted_message(0); fail_message = 1; deliver(&old, 0);
    CHECK(!fail_message && !messages[1] && ep[1].c->reset_id != failed_epoch && ep[1].c->session_required);
    converge();
    CHECK(reinit[0] == 1 && reinit[1] == 1 && !down[0] && !down[1]);
    CHECK(ep[0].c->reset_id == source_epoch && ep[0].c->peer_reset_id == ep[1].c->reset_id);
    for (int i = 0; i < 2; i++) for (int j = 0; j < 2; j++) {
        DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "OOM recovery physical side=%d path=%d initialized=%u up=%u state=%u KA=%u/%u down=%u",
            i, j, ep[i].links[j].initialized, ep[i].links[j].link_status, ep[i].links[j].link_state,
            ep[i].links[j].recv_keepalive, ep[i].links[j].remote_keepalive, down[i]);
        CHECK(ep[i].links[j].initialized && ep[i].links[j].link_status);
    }
    deliver(&old, 0); CHECK(!messages[1] && !ep[1].c->last_delivered_id);
    for (int i = 0; i < 2; i++) { struct frame fresh = encrypted_message(i); deliver(&fresh, 0); }
    CHECK(messages[0] == 1 && messages[1] == 1);
    teardown();
    for (int i = 0; i < 2; i++) { memory_pool_destroy(ep[i].inst.data_pool); ep[i].inst.data_pool = NULL; }
    puts("PASS encrypted OOM recovery: REINIT both owners, preserved links, stale DATA rejected, fresh delivery both ways");
}

/* Настоящий AES/ingress: одинаковая пара seq=1/no=1 в новой эпохе не принимает прежний ACK. */
static struct frame encrypted_attempt_ack(void) {
    struct ETCP_DGRAM* pkt = memory_pool_alloc(ep[1].inst.pkt_pool); CHECK(pkt);
    pkt->link = &ep[1].links[0]; pkt->data_len = etcp_ack_section_size(1); pkt->noencrypt_len = 0;
    memset(pkt->data,0,pkt->data_len); pkt->data[0] = ETCP_SECTION_ACK; pkt->data[1] = 1;
    pkt->data[ETCP_ACK_BASE_SIZE] = 1; pkt->data[ETCP_ACK_BASE_SIZE+4] = 1;
    unsigned before = tail;
    CHECK(etcp_encrypt_send(pkt) > 0 && tail == before+1 && head == before);
    memory_pool_free(ep[1].inst.pkt_pool,pkt);
    return frames[head++ % 4096];
}

static void compact_attempt_epoch_reuse(void) {
    setup(0);
    ep[0].inst.data_pool = memory_pool_init(PACKET_DATA_SIZE,"attempt epoch payload"); CHECK(ep[0].inst.data_pool);
    struct frame old_ack = {0};
    uint64_t first_epoch = ep[0].c->reset_id;
    for (unsigned round = 0; round < 2; round++) {
        struct ETCP_CONN* c = ep[0].c; struct ETCP_LINK* link = &ep[0].links[0];
        link->inflight_lim_bytes = 65536;
        const uint8_t data[] = {1,0,253};
        CHECK(etcp_int_send(c,data,sizeof(data)) == 0);
        struct ETCP_DGRAM* pkt = etcp_request_pkt(c); CHECK(pkt && pkt->attempt);
        CHECK(pkt->attempt->seq == 1 && pkt->attempt->attempt_id == etcp_tx_attempt_id(1,1));
        etcp_tx_complete(pkt,1); memory_pool_free(ep[0].inst.pkt_pool,pkt);
        if (!round) {
            old_ack = encrypted_attempt_ack();
            etcp_conn_fatal_reinit(c,"attempt epoch reuse test"); converge();
            CHECK(c->reset_id != first_epoch);
        } else {
            CHECK(c->unacked_bytes == sizeof(data) && link->inflight_bytes == sizeof(data));
            uint64_t last_rx = link->last_recv_local_time;
            deliver(&old_ack,0);
            CHECK(c->unacked_bytes == sizeof(data) && link->inflight_bytes == sizeof(data));
            CHECK(!c->ack_packets_count && !link->peer_rx_paced_time_us && link->last_recv_local_time == last_rx);
            struct frame fresh_ack = encrypted_attempt_ack(); deliver(&fresh_ack,0);
            CHECK(!c->unacked_bytes && !link->inflight_bytes && c->ack_packets_count == 1);
        }
    }
    teardown(); memory_pool_destroy(ep[0].inst.data_pool); ep[0].inst.data_pool = NULL;
    puts("PASS encrypted ACK isolation when compact attempt pair is reused in a new epoch");
}

static void gap_loss_case(unsigned count, int lose_gap, int tail_data) {
    setup(0); memset(messages, 0, sizeof(messages));
    for (int side = 0; side < 2; side++) {
        ep[side].inst.data_pool = memory_pool_init(PACKET_DATA_SIZE, "GAP payload"); CHECK(ep[side].inst.data_pool);
        CHECK(etcp_bind(&ep[side].inst, 253, receive_after_oom) == 0);
        ep[side].links[0].inflight_lim_bytes = 65536;
        ep[side].links[0].keepalive_interval = ep[side].links[0].ka_period_ms = 1000;
        ep[side].links[0].keepalive_timeout = 10000;
        etcp_conn_on_inflight_lim_changed(ep[side].c);
    }
    struct ETCP_CONN* source = ep[0].c;
    struct ETCP_LINK* link = &ep[0].links[0];
    const uint8_t data[] = {2,0,253,42};
    loss_run = count; drop_gap = lose_gap;
    link->single_path_rto_min_us = 100000; link->rtt_last = 100;
    for (unsigned n = 0; n < count + 2; n++) {
        CHECK(etcp_int_send(source, data, sizeof(data)) == 0);
        struct ETCP_DGRAM* pkt = etcp_request_pkt(source);
        CHECK(pkt && pkt->attempt && (uint32_t)pkt->attempt->link_serial == n + 1);
        CHECK(etcp_encrypt_send(pkt) > 0);
        etcp_tx_complete(pkt, 1); memory_pool_free(ep[0].inst.pkt_pool, pkt);
    }
    uint64_t first_deadline = link->retrans_deadline_us, end = get_time_us() + 3000000;
    if (tail_data) {
        while (!gap_frames && get_time_us() < first_deadline) pump();
        CHECK(gap_frames == 1 && !drop_gap && !source->diagnostic_fast_losses);
        CHECK(etcp_int_send(source, data, sizeof(data)) == 0);
    }
    unsigned sent = count + 2 + tail_data;
    while (messages[1] < sent && get_time_us() < end) pump();
    CHECK(messages[1] == sent && gap_data_drops == count);
    if ((!lose_gap || tail_data) && count <= ETCP_LINK_MAX_GAP) {
        CHECK(gap_frames >= (tail_data ? 2u : 1u) && source->diagnostic_fast_losses == count && !source->diagnostic_rtos);
        CHECK(get_time_us() < first_deadline);
    } else {
        /* Потерянная датаграмма GAP также несла положительные ACK пакетов по краям пропуска. */
        CHECK(gap_frames >= (unsigned)lose_gap && !source->diagnostic_fast_losses);
        CHECK(source->diagnostic_rtos == count + (lose_gap ? 2 : 0));
        CHECK(get_time_us() >= first_deadline);
    }
    while ((source->unacked_bytes || source->active_attempts) && get_time_us() < end) pump();
    CHECK(!source->unacked_bytes && !source->active_attempts);
    CHECK(count <= ETCP_LINK_MAX_GAP ? gap_frames <= ETCP_GAP_MAX_SENDS : !gap_frames);
    CHECK(source->diagnostic_fast_losses == (((!lose_gap || tail_data) && count <= ETCP_LINK_MAX_GAP) ? count : 0));
    teardown();
    for (int side = 0; side < 2; side++) memory_pool_destroy(ep[side].inst.data_pool);
    printf("PASS encrypted DATA loss run=%u drop_GAP=%d tail_DATA=%d requests=%u\n", count, lose_gap, tail_data, gap_frames);
}

static void encrypted_loss_report(void) {
    setup(0); memset(messages, 0, sizeof(messages));
    for (int side = 0; side < 2; side++) {
        ep[side].inst.data_pool = memory_pool_init(PACKET_DATA_SIZE, "loss report payload"); CHECK(ep[side].inst.data_pool);
        CHECK(etcp_bind(&ep[side].inst, 253, receive_after_oom) == 0);
        ep[side].links[0].inflight_lim_bytes = 65536;
        ep[side].links[0].keepalive_interval = ep[side].links[0].ka_period_ms = 1000;
        ep[side].links[0].keepalive_timeout = 10000;
        etcp_conn_on_inflight_lim_changed(ep[side].c);
    }
    struct ETCP_LINK* source = &ep[0].links[0];
    const uint8_t data[] = {2,0,253,42};
    for (unsigned n = 0; n < ETCP_LOSS_WINDOW_PACKETS; n++) {
        CHECK(etcp_int_send(source->etcp, data, sizeof(data)) == 0);
        uint64_t deadline = get_time_us() + 1000000;
        while ((messages[1] <= n || source->etcp->unacked_bytes) && get_time_us() < deadline) pump();
        CHECK(messages[1] == n + 1 && (uint32_t)source->tx_link_serial == n + 1 && !source->etcp->unacked_bytes);
    }
    uint64_t deadline = get_time_us() + 1000000;
    while ((!source->loss_history_count || source->inflight_packets) && get_time_us() < deadline) pump();
    CHECK(messages[1] == ETCP_LOSS_WINDOW_PACKETS && source->loss_history_count == 1 && !source->inflight_packets);
    CHECK(source->loss_history[0].end_serial == source->tx_link_serial && !source->loss_history[0].lost && !source->loss_history[0].max_run);
    teardown();
    for (int side = 0; side < 2; side++) memory_pool_destroy(ep[side].inst.data_pool);
    puts("PASS encrypted loss report in ordinary ACK");
}

static void rs_test_le(uint8_t* data, uint64_t value, unsigned size) {
    for (unsigned i = 0; i < size; i++) data[i] = (uint8_t)(value >> (8 * i));
}

static void rs_test_receive(struct ETCP_CONN* conn, struct ll_entry* entry) {
    unsigned n = messages[1]++;
    CHECK(conn == ep[1].c && entry->len == 2 + n % 4 && entry->dgram[0] == 253 && entry->dgram[1] == (uint8_t)(42 + n));
    for (unsigned i = 2; i < entry->len; i++) CHECK(entry->dgram[i] == 97 + i);
    queue_dgram_free(entry); queue_entry_free(entry);
}

static void rs_test_queue(struct ETCP_CONN* conn, unsigned n) {
    unsigned len = 2 + n % 4;
    uint8_t data[] = {len, 0, 253, 42 + n, 99, 100, 101};
    CHECK(!etcp_int_send(conn, data, len + 2));
}

static struct etcp_rs_block rs_test_send(struct ETCP_CONN* conn, unsigned n, uint32_t rtt, int expect_rs) {
    if (rtt) conn->links->data_rtt_us = rtt; // Тестовый loopback отвечает сразу, RTT профиля задаём явно.
    rs_test_queue(conn, n);
    struct ETCP_DGRAM* pkt = etcp_request_pkt(conn);
    if (!pkt || !pkt->attempt || !!pkt->rs_offset != expect_rs) {
        struct ETCP_LINK* l = conn->links;
        struct etcp_rs_profile p = etcp_rs_get_profile(l);
        DEBUG_ERROR(DEBUG_CATEGORY_ETCP, "RS send n=%u expect=%d attempt=%d offset=%u K=%u R=%u slot_us=%u pace_Bps=%u RTT_us=%u paused=%llu",
            n, expect_rs, pkt && pkt->attempt, pkt ? pkt->rs_offset : 0, p.k, p.r, l->rs_slot_us, l->bbr_pacing_rate, l->data_rtt_us,
            (unsigned long long)etcp_rs_get_diag(l).paused_until_us);
    }
    CHECK(pkt && pkt->attempt && !!pkt->rs_offset == expect_rs);
    if (expect_rs && n == 1) {
        uint64_t serial = pkt->attempt->link_serial;
        etcp_tx_complete(pkt, 0); memory_pool_free(conn->instance->pkt_pool, pkt);
        pkt = etcp_request_pkt(conn);
        CHECK(pkt && pkt->attempt && pkt->attempt->link_serial == serial && pkt->rs_offset);
    }
    struct etcp_rs_block block = {0};
    if (expect_rs) CHECK(etcp_rs_parse(pkt->data + pkt->rs_offset, pkt->data_len - pkt->rs_offset, &block));
    CHECK(etcp_encrypt_send(pkt) > 0);
    etcp_tx_complete(pkt, 1); memory_pool_free(conn->instance->pkt_pool, pkt);
    return block;
}

/* Засеять известную маску через зашифрованный ACK. Сам профиль выбирает штатный worker отправителя. */
static void rs_test_feedback(struct ETCP_LINK* source, unsigned run, unsigned period, unsigned count) {
    struct ETCP_DGRAM* pkt = memory_pool_alloc(ep[1].inst.pkt_pool); CHECK(pkt);
    memset(pkt, 0, sizeof(*pkt)); pkt->link = &ep[1].links[0];
    pkt->data_len = ETCP_ACK_BASE_SIZE + ETCP_LOSS_REPORT_HEADER_SIZE + count * ETCP_LOSS_REPORT_ENTRY_SIZE;
    memset(pkt->data, 0, pkt->data_len);
    pkt->data[0] = ETCP_SECTION_ACK;
    uint8_t* report = pkt->data + ETCP_ACK_BASE_SIZE;
    report[0] = ETCP_SECTION_LOSS_REPORT; report[9] = count;
    uint64_t stream = source->tx_link_serial & (UINT64_MAX << 32);
    uint32_t first = ((uint32_t)source->tx_link_serial / ETCP_LOSS_WINDOW_PACKETS + 1) * ETCP_LOSS_WINDOW_PACKETS;
    source->tx_link_serial = stream + first + (count - 1) * ETCP_LOSS_WINDOW_PACKETS;
    rs_test_le(report + 1, stream + first, 8);
    for (unsigned sample = 0; sample < count; sample++) {
        uint8_t* entry = report + ETCP_LOSS_REPORT_HEADER_SIZE + sample * ETCP_LOSS_REPORT_ENTRY_SIZE;
        unsigned losses = 0, longest = 0, streak = 0;
        for (unsigned i = 0; i < ETCP_LOSS_WINDOW_PACKETS; i++) {
            unsigned pos = (sample * ETCP_LOSS_WINDOW_PACKETS + i) % period;
            if (pos < 5 || pos >= 5 + run) { streak = 0; continue; }
            entry[4 + i / 8] |= 1u << (i % 8); losses++;
            if (++streak > longest) longest = streak;
        }
        rs_test_le(entry, losses, 2); rs_test_le(entry + 2, longest, 2);
    }
    CHECK(etcp_encrypt_send(pkt) > 0);
    memory_pool_free(ep[1].inst.pkt_pool, pkt);
}

static const struct ETCP_LOSS_SAMPLE* rs_test_find_report(const struct ETCP_LINK* source, uint64_t end) {
    unsigned oldest = (source->loss_history_next + ETCP_LOSS_HISTORY_SIZE - source->loss_history_count) % ETCP_LOSS_HISTORY_SIZE;
    for (unsigned i = 0; i < source->loss_history_count; i++) {
        const struct ETCP_LOSS_SAMPLE* sample = &source->loss_history[(oldest + i) % ETCP_LOSS_HISTORY_SIZE];
        if (sample->end_serial == end) return sample;
    }
    return NULL;
}

static void rs_test_wire_loss(struct ETCP_LINK* source, uint64_t base, unsigned offset) {
    uint64_t end = base - 1 + ETCP_LOSS_WINDOW_PACKETS;
    for (uint64_t serial = source->tx_link_serial + 1; serial <= end + 2; serial++) {
        /* Если потерян последний DATA окна, именно end+1 доказывает его пропуск. */
        if (serial == end + 2) {
            uint64_t wait = get_time_us() + 100000;
            while (get_time_us() < wait) pump();
        }
        unsigned expected = messages[1] + 1;
        rs_test_queue(source->etcp, messages[1]);
        uint64_t deadline = get_time_us() + 1000000;
        while ((messages[1] < expected || source->inflight_packets) && get_time_us() < deadline) pump();
        CHECK(messages[1] == expected && source->tx_link_serial == serial && !source->inflight_packets);
    }
    const struct ETCP_LOSS_SAMPLE* sample = rs_test_find_report(source, end);
    uint64_t deadline = get_time_us() + 1000000;
    while (!sample && get_time_us() < deadline) { pump(); sample = rs_test_find_report(source, end); }
    CHECK(offset < ETCP_LOSS_WINDOW_PACKETS);
    CHECK(sample && sample->lost == 1 && sample->max_run == 1 && sample->mask[offset / 8] == (1u << (offset % 8)));
    printf("PASS encrypted RS restores DATA index %u; original loss remains in LOSS_REPORT\n", offset);
}

static void encrypted_rs_recovery(unsigned loss_run_size, int reset_decode, int wide) {
    if (ETCP_LOSS_HISTORY_SIZE < 4 || ETCP_LOSS_WINDOW_PACKETS < 128) return;
    if (wide && ETCP_LOSS_HISTORY_SIZE < 16) return;
    setup(0); memset(messages, 0, sizeof(messages));
    for (unsigned side = 0; side < 2; side++) {
        struct ETCP_LINK* link = &ep[side].links[0];
        ep[side].inst.data_pool = memory_pool_init(PACKET_DATA_SIZE, "RS payload"); CHECK(ep[side].inst.data_pool);
        CHECK(!etcp_bind(&ep[side].inst, 253, rs_test_receive));
        link->inflight_lim_bytes = 65536; link->keepalive_interval = link->ka_period_ms = 1000;
        link->keepalive_timeout = 10000;
        etcp_conn_on_inflight_lim_changed(ep[side].c);
    }
    struct ETCP_LINK* source = &ep[0].links[0];
    rs_test_send(source->etcp, 0, 0, 0);
    uint64_t end = get_time_us() + 1000000;
    while ((messages[1] != 1 || source->inflight_packets) && get_time_us() < end) pump();
    CHECK(messages[1] == 1 && !source->inflight_packets);
    source->data_rtt_us = 50000; source->rs_slot_us = 500;
    CHECK(etcp_rs_budget_us(source) == etcp_tx_rto_us(source) + source->data_rtt_us);
    source->data_rtt_us = 200000; CHECK(etcp_rs_budget_us(source) == 300000);
    uint32_t rtt = wide ? 80000 : 50000;
    source->data_rtt_us = rtt;
    if (wide) source->rs_slot_us = 150; // Для K=128 нужна быстрая линия, первый проверочный через 19,2 мс.
    etcp_rs_set_stream_limits(source->etcp, (struct etcp_rs_limits){128, 3});
    // Серия из 16 пропусков делает 128+16 предпочтительнее коротких групп при быстром темпе.
    rs_test_feedback(source, wide ? 16 : loss_run_size, wide ? 300 : 20, wide ? 16 : 4);
    end = get_time_us() + 1000000;
    struct etcp_rs_profile profile;
    while (!(profile = etcp_rs_get_profile(source)).k && get_time_us() < end) { uasync_poll(ua, 10); pump(); }
    CHECK(profile.k && (!wide || profile.k == 128) && profile.r >= (wide ? 2 : loss_run_size));
    CHECK(profile.r * 1000 <= profile.k * etcp_rs_redundancy_per_mille(rtt));
    /* Для 128 DATA ждём настоящий worker, не имитируем RTO на ускоренных часах loopback. */
    if (wide) source->single_path_rto_min_us = 500000;
    rs_drop_parity = loss_run_size > 1 || wide;
    rs_drop_tail = wide ? 1 : loss_run_size - rs_drop_parity;
    uint64_t acked = source->acked_packets;
    uint64_t base = source->tx_link_serial + 1;
    unsigned wire_r = 0;
    for (unsigned i = 0; i < profile.k; i++) {
        struct etcp_rs_block block = rs_test_send(source->etcp, i + 1, rtt, 1);
        CHECK(block.index == i && block.base == base);
        if (!i) wire_r = block.r;
        CHECK(block.r == wire_r);
    }
    unsigned first = (head + 1) % 4096, second = (head + 2) % 4096;
    struct frame tmp = frames[first]; frames[first] = frames[second]; frames[second] = tmp;
    frames[tail++ % 4096] = frames[second]; // Дубликат оригинала не заменяет отсутствующий символ.
    if (loss_run_size > 1) {
        struct frame held[ETCP_RS_MAX_R];
        unsigned begin = tail;
        source->single_path_rto_min_us = 500000;
        etcp_tx_update_rto(source);
        for (unsigned i = 0; i < wire_r; i++) {
            struct ETCP_DGRAM* parity = etcp_request_pkt(source->etcp);
            CHECK(parity && parity->rs_parity_bytes && !parity->attempt && etcp_encrypt_send(parity) > 0);
            etcp_tx_complete(parity, 1); memory_pool_free(ep[0].inst.pkt_pool, parity);
            held[i] = frames[(begin + i) % 4096];
        }
        CHECK(tail == begin + wire_r); tail = begin;
        pump();
        uint64_t delay = get_time_us() + 150000;
        while (get_time_us() < delay) pump();
        CHECK(!rs_ack_count && messages[1] == 1u + profile.k - rs_drop_tail);
        for (unsigned i = 0; i < wire_r; i++) deliver(&held[i], 1);
    }
    end = get_time_us() + 1000000;
    if (reset_decode) {
        pump();
        unsigned before = messages[1];
        CHECK(crypto_pool_pending(ep[1].inst.rs_pool) == 1 && before < 1u + profile.k);
        etcp_conn_reset(ep[1].c);
        while (crypto_pool_pending(ep[1].inst.rs_pool) && get_time_us() < end) uasync_poll(ua, 10);
        CHECK(!crypto_pool_pending(ep[1].inst.rs_pool) && messages[1] == before && !rs_ack_count);
        teardown();
        for (unsigned side = 0; side < 2; side++) memory_pool_destroy(ep[side].inst.data_pool);
        puts("PASS encrypted RS discards decode result after reset");
        return;
    }
    while ((messages[1] <= profile.k || source->inflight_packets || rs_parity_count < wire_r) && get_time_us() < end) {
        uasync_poll(ua, 10); pump();
    }
    CHECK(rs_seen_k == profile.k && rs_seen_r == wire_r && rs_parity_count == wire_r && rs_data_drops == rs_drop_tail);
    CHECK(rs_last_parity_index == (unsigned)profile.k + wire_r - 1);
    CHECK(messages[1] == 1u + profile.k && rs_ack_count == rs_drop_tail);
    CHECK(!source->etcp->unacked_bytes && !source->inflight_packets && !source->etcp->diagnostic_retries);
    struct etcp_rs_diag sent = etcp_rs_get_diag(source), received = etcp_rs_get_diag(&ep[1].links[0]);
    CHECK(!sent.suspensions && !sent.failed_data); // parity после 150 мс всё ещё восстанавливает DATA.
    CHECK(sent.tx_data == profile.k && sent.tx_parity == wire_r && sent.tx_complete == 1 && !sent.tx_partial);
    CHECK(received.rx_restored == rs_drop_tail && !received.rx_decode_failed);
    CHECK(ep[1].links[0].diagnostic_rx_repaired == rs_drop_tail && ep[1].c->diagnostic_rx_repaired == rs_drop_tail);
    CHECK(source->acked_packets == acked + profile.k - rs_drop_tail);
    printf("PASS encrypted RS adapts to run=%u K=%u R=%u, payload restored and ACK sent without retry\n",
        loss_run_size, profile.k, wire_r);
    rs_drop_tail = 0;
    if (wide) {
        rs_test_wire_loss(source, base, profile.k - 1);
        teardown();
        for (unsigned side = 0; side < 2; side++) memory_pool_destroy(ep[side].inst.data_pool);
        return;
    }
    struct etcp_rs_block partial = rs_test_send(source->etcp, 1 + profile.k, rtt, 1);
    if (loss_run_size > 1) {
        end = get_time_us() + 100000;
        while (source->inflight_packets && get_time_us() < end) pump();
        for (unsigned side = 0; side < 2; side++) {
            ep[side].links[0].mtu = 450; etcp_update_mtu(ep[side].c);
        }
        source->rs_slot_us = 500; // Изолировать проверку MTU от искусственного простоя в 150 мс.
    } else {
        end = get_time_us() + 320000;
        while (get_time_us() < end) pump();
    }
    CHECK(messages[1] == 2u + profile.k && !source->inflight_packets && !etcp_rs_parity_size(source));
    struct etcp_rs_block next = rs_test_send(source->etcp, 2 + profile.k, rtt, 1);
    CHECK(!next.index && next.base == partial.base + 1);
    if (loss_run_size > 1) CHECK(next.symbol_size < partial.symbol_size);
    if (loss_run_size == 1) {
        end = get_time_us() + 1050000;
        while (get_time_us() < end) pump();
        source->data_rtt_us = rtt;
        rs_test_feedback(source, 3, 20, 4);
        end = get_time_us() + 1000000;
        struct etcp_rs_profile changed;
        while ((changed = etcp_rs_get_profile(source)).r < 3 && get_time_us() < end) { uasync_poll(ua, 10); pump(); }
        CHECK(changed.r >= 3 && changed.r * 1000 <= changed.k * etcp_rs_redundancy_per_mille(rtt) && changed.r != profile.r);
        printf("PASS encrypted RS reselects profile on the same link after burst losses K=%u R=%u\n", changed.k, changed.r);
        rs_test_send(source->etcp, 3 + profile.k, 7999, 0);
        CHECK(!etcp_rs_parity_size(source) && !etcp_rs_get_profile(source).k);
    } else {
        const uint64_t before = etcp_rs_get_diag(source).tx_partial;
        etcp_rs_set_stream_limits(source->etcp, (struct etcp_rs_limits){0});
        CHECK(etcp_rs_get_diag(source).tx_partial == before + 1 && !etcp_rs_get_profile(source).k);
        rs_test_send(source->etcp, 3 + profile.k, rtt, 0);
        CHECK(!etcp_rs_parity_size(source));
        puts("PASS High Speed cancels partial TX group immediately and continues with plain DATA");
    }
    teardown();
    for (unsigned side = 0; side < 2; side++) memory_pool_destroy(ep[side].inst.data_pool);
}

static void rs_profile_limits(void) {
    CHECK(!etcp_rs_parity_limit(80000, (struct etcp_rs_limits){0}, 128));
    CHECK(etcp_rs_redundancy_per_mille(0) == 0 && etcp_rs_redundancy_per_mille(7999) == 0);
    CHECK(etcp_rs_redundancy_per_mille(8000) == 32 && etcp_rs_redundancy_per_mille(20000) == 50);
    CHECK(etcp_rs_redundancy_per_mille(27000) == 50 && etcp_rs_redundancy_per_mille(30000) == 100);
    CHECK(etcp_rs_redundancy_per_mille(33000) == 150 && etcp_rs_redundancy_per_mille(55000) == 150);
    CHECK(etcp_rs_redundancy_per_mille(60000) == 275 && etcp_rs_redundancy_per_mille(65000) == 400);
    CHECK(etcp_rs_redundancy_per_mille(UINT32_MAX) == 400);
    for (unsigned max_k = 32; max_k <= 128; max_k *= 2) for (unsigned r8 = 2; r8 <= 5; r8++) {
        const struct etcp_rs_limits limits = {max_k, r8};
        for (unsigned k = 8; k <= 128; k *= 2) {
            CHECK(etcp_rs_parity_limit(65000, limits, k) == (k <= max_k ? k * r8 / 8 : 0));
            CHECK(!etcp_rs_parity_limit(7999, limits, k));
            CHECK(etcp_rs_parity_limit(8000, limits, k) == (k <= max_k && k <= 64 ? k * 32 / 1000 : 0));
        }
        CHECK(!etcp_rs_parity_limit(59999, limits, 128));
    }
    if (ETCP_LOSS_HISTORY_SIZE < 4 || ETCP_LOSS_WINDOW_PACKETS < 100) return;
    struct ETCP_LOSS_SAMPLE samples[4] = {0};
    struct etcp_rs_profile profile;
    for (unsigned w = 0; w < 4; w++) {
        samples[w].end_serial = (w + 1) * ETCP_LOSS_WINDOW_PACKETS;
        for (unsigned i = 0; i < ETCP_LOSS_WINDOW_PACKETS; i++) {
            if ((w * ETCP_LOSS_WINDOW_PACKETS + i) % 40 < 4) samples[w].mask[i / 8] |= 1u << (i % 8);
        }
    }
    CHECK(!etcp_rs_choose(samples, 4, 7999, 100, 300000, &profile) && !profile.k);
    CHECK(!etcp_rs_choose(samples, 4, 70000, 1000, 3000, &profile) && !profile.k);
    CHECK(!etcp_rs_choose(samples, 4, 80000, 100, 80000, &profile) && profile.k && profile.covered);
    struct etcp_rs_profile slow;
    CHECK(!etcp_rs_choose(samples, 4, 80000, 4000, 80000, &slow));
    DEBUG_INFO(DEBUG_CATEGORY_ETCP, "[TEST] RS same runs of four, slot 100us K=%u R=%u wait_us=%u, 4000us K=%u R=%u wait_us=%u",
        profile.k, profile.r, profile.wait_us, slow.k, slow.r, slow.wait_us);
    CHECK(slow.k && slow.k < profile.k && slow.wait_us > profile.wait_us && slow.timely);
    CHECK(profile.timely == profile.covered && slow.timely < slow.covered);
    puts("PASS RS reduces block size when the same losses take longer to repair");
}

static void rs_max_wire_profile(void) {
    uint8_t bytes[ETCP_RS_HEADER_SIZE + ETCP_RS_SYMBOL_HEADER_SIZE] = {
        ETCP_SECTION_RS_BLOCK, 207, 208, 80, ETCP_RS_SYMBOL_HEADER_SIZE
    };
    rs_test_le(bytes + 6, (UINT64_C(1) << 40) | (UINT64_C(1) << 32) | 1, 8);
    struct etcp_rs_block block;
    CHECK(etcp_rs_parse(bytes, sizeof(bytes), &block) && block.index == 207 && block.n - block.r == 128);
    bytes[1] = 208;
    CHECK(!etcp_rs_parse(bytes, sizeof(bytes), &block));
    bytes[2] = 209; bytes[3] = 81;
    CHECK(!etcp_rs_parse(bytes, sizeof(bytes), &block));
}

static void rs_incomplete_diagnostics(void) {
    setup(0);
    struct ETCP_LINK* link = &ep[1].links[0];
    uint64_t base = (UINT64_C(1) << 40) | ((uint64_t)link->remote_link_id << 32) | 1;
    uint8_t symbol[ETCP_RS_SYMBOL_HEADER_SIZE] = {0};
    struct etcp_rs_block block = {base, sizeof(symbol), 0, 9, 1};
    for (unsigned i = 0; i < 17; i++, block.base += 8)
        etcp_rs_rx_block(link, &block, symbol, sizeof(symbol), get_time_us());
    struct etcp_rs_diag diag = etcp_rs_get_diag(link);
    CHECK(diag.rx_evicted == 1 && !diag.rx_expired && !diag.rx_restored && !diag.rx_decode_failed);
    test_clock_run_for(ua, 4500);
    diag = etcp_rs_get_diag(link);
    CHECK(diag.rx_evicted == 1 && diag.rx_expired == 16 && !diag.rx_restored && !diag.rx_decode_failed);
    teardown();
    puts("PASS RS incomplete RX groups distinguish eviction from expiry");
}

/* Серия без потерь считается непрерывной только при смежных номерах полученных окон LOSS_REPORT. */
static void rs_clean_recovery(unsigned max_k) {
    if (ETCP_LOSS_HISTORY_SIZE < 48 || ETCP_LOSS_WINDOW_PACKETS < 128) return;
    setup(0);
    struct ETCP_LINK *tx = &ep[0].links[0];
    tx->data_rtt_us = 80000; tx->rs_slot_us = max_k == 128 ? 150 : 500;
    tx->tx_link_serial = (UINT64_C(1) << 40) | ((uint64_t)tx->local_link_id << 32) | 1;
    etcp_rs_set_stream_limits(tx->etcp, (struct etcp_rs_limits){max_k, 3});
    rs_test_feedback(tx, max_k == 128 ? 16 : 1, max_k == 128 ? 300 : 60, 16);
    uint64_t end = get_time_us() + 1000000;
    while (!etcp_rs_get_profile(tx).k && get_time_us() < end) { uasync_poll(ua, 10); pump(); }
    struct etcp_rs_profile initial = etcp_rs_get_profile(tx);
    CHECK(initial.k && initial.k <= max_k && (max_k != 128 || (initial.k == 128 && initial.r == 16)));
    rs_test_feedback(tx, 0, 60, 8); pump();
    tx->tx_link_serial += ETCP_LOSS_WINDOW_PACKETS;
    rs_test_feedback(tx, 0, 60, 8); pump();
    CHECK(tx->loss_history_count == 32 && etcp_rs_get_profile(tx).k);
    rs_test_feedback(tx, 0, 60, 8); pump();
    CHECK(tx->loss_history_count == 40 && !etcp_rs_get_profile(tx).k && tx->etcp->rs_stream_limits.max_k == max_k);
    rs_test_feedback(tx, 0, 60, 1); pump();
    CHECK(!etcp_rs_get_profile(tx).k && !crypto_pool_pending(ep[0].inst.rs_pool));
    rs_test_feedback(tx, 3, 20, 4);
    end = get_time_us() + 1000000;
    while (!etcp_rs_get_profile(tx).k && get_time_us() < end) { uasync_poll(ua, 10); pump(); }
    CHECK(etcp_rs_get_profile(tx).k && etcp_rs_get_profile(tx).k <= max_k);
    DEBUG_INFO(DEBUG_CATEGORY_ETCP, "[PASS] RS Kmax=%u initial=%u+%u preserved across report gap, off after 16 clean windows, back on burst",
        max_k, initial.k, initial.r);
    teardown();
}

/* Реальные зашифрованные LOSS_REPORT. Два одиночных пропуска по разные стороны разрыва
 * не подтверждают ухудшение. Вторая смежная выборка уже должна запустить короткий профиль. */
static void rs_start_after_loss(void) {
    if (ETCP_LOSS_HISTORY_SIZE < 4 || ETCP_LOSS_WINDOW_PACKETS != 128) return;
    setup(0);
    struct ETCP_LINK* tx = &ep[0].links[0];
    tx->data_rtt_us = 85000; tx->rs_slot_us = 1200;
    tx->tx_link_serial = (UINT64_C(1) << 40) | ((uint64_t)tx->local_link_id << 32) | 1;
    etcp_rs_set_stream_limits(tx->etcp, etcp_rs_stream_default());
    rs_test_feedback(tx, 1, 128, 1); pump();
    CHECK(tx->loss_history_count == 1 && !etcp_rs_get_profile(tx).k && !crypto_pool_pending(ep[0].inst.rs_pool));
    tx->tx_link_serial += ETCP_LOSS_WINDOW_PACKETS;
    rs_test_feedback(tx, 1, 128, 1); pump();
    CHECK(tx->loss_history_count == 2 && !etcp_rs_get_profile(tx).k && !crypto_pool_pending(ep[0].inst.rs_pool));
    rs_test_feedback(tx, 1, 128, 1);
    uint64_t end = get_time_us() + 1000000;
    while (!etcp_rs_get_profile(tx).k && get_time_us() < end) { uasync_poll(ua, 10); pump(); }
    struct etcp_rs_profile p = etcp_rs_get_profile(tx);
    CHECK(tx->loss_history_count == 3 && p.k && p.r && p.k * tx->rs_slot_us <= ETCP_RS_REPAIR_TARGET_US);
    CHECK((p.k + p.r - 1u) * tx->rs_slot_us <= tx->data_rtt_us);
    DEBUG_INFO(DEBUG_CATEGORY_ETCP, "[PASS] RS early start on adjacent reports K=%u R=%u slot_us=%u", p.k, p.r, tx->rs_slot_us);
    teardown();
}

/* Последняя DATA ограничена приложением только при пустом источнике. Для STREAM важна очередь к пиру. */
static void stream_queue_feedback(void) {
    setup(0);
    struct ETCP_CONN* conn = ep[0].c;
    struct ETCP_LINK* link = conn->links;
    ep[0].inst.data_pool = memory_pool_init(PACKET_DATA_SIZE, "stream feedback"); CHECK(ep[0].inst.data_pool);
    link->diagnostic_id = 7;
    link->inflight_lim_bytes = 65536;
    etcp_tx_set_stream_queue(conn, 4567);
    CHECK(!conn->stream_queued_bytes);
    etcp_rs_set_stream_limits(conn, etcp_rs_stream_default());
    etcp_tx_set_stream_queue(conn, 4567);
    CHECK(conn->stream_queued_bytes == 4567 && !conn->unacked_bytes && !etcp_rs_tx_snapshot(conn, get_time_us()).queued);
    struct bbr_forward_sample q = {.delay_us = 40000, .jitter_us = 500, .marks = BBR_FWD_VALID | BBR_FWD_QUEUE, .multiple_data = 1};
    for (unsigned i = 0; i < 2; i++) {
        rs_test_queue(conn, i);
        struct ETCP_DGRAM* pkt = etcp_request_pkt(conn); CHECK(pkt && pkt->attempt);
        struct ETCP_TX_ATTEMPT* attempt = pkt->attempt;
        etcp_tx_complete(pkt, 1); memory_pool_free(ep[0].inst.pkt_pool, pkt);
        CHECK(!!attempt->is_app_limited == !!i && link->inflight_bytes == attempt->ll.len);
        uint64_t now = attempt->sent_at_us + 1000;
        if (i) q.marks |= BBR_FWD_NOISY;
        etcp_tx_ack_at(link, attempt->seq, attempt->attempt_id, 0, 0, 0, 1000000 + i, now, &q);
        struct etcp_forward_queue f = etcp_rs_tx_snapshot(conn, now).forward;
        if (!i) {
            CHECK(f.path_id == 7 && f.ack_us == 1000000 && f.delay_us == 40000 && f.jitter_us == 500);
            CHECK(!etcp_rs_tx_snapshot(conn, now + 100001).forward.ack_us);
            link->forward_feedback.multiple_data = 0;
            CHECK(!etcp_rs_tx_snapshot(conn, now).forward.ack_us);
            etcp_tx_set_stream_queue(conn, 0);
        } else CHECK(!f.ack_us);
        CHECK(!conn->unacked_bytes && !link->inflight_bytes);
    }
    etcp_tx_set_stream_queue(conn, 1234);
    etcp_rs_set_stream_limits(conn, (struct etcp_rs_limits){0});
    CHECK(!conn->stream_queued_bytes);
    teardown(); memory_pool_destroy(ep[0].inst.data_pool); ep[0].inst.data_pool = NULL;
    DEBUG_INFO(DEBUG_CATEGORY_ETCP, "[PASS] STREAM demand, flight accounting, forward ACK, freshness, noise and exit");
}

/* Два пути делят одну квоту. Смена квоты во время расчёта не возвращает устаревший профиль. */
static void rs_shared_budget(void) {
    if (ETCP_LOSS_HISTORY_SIZE < 4 || ETCP_LOSS_WINDOW_PACKETS != 128) return;
    setup(1);
    struct ETCP_CONN* conn = ep[0].c;
    struct ETCP_LINK *a = conn->links, *b = a->next;
    for (struct ETCP_LINK* l = a; l; l = l->next) {
        l->data_rtt_us = 85000; l->rs_slot_us = 1300;
        l->tx_link_serial = (UINT64_C(1) << 40) | ((uint64_t)l->local_link_id << 32) | 512;
        l->loss_history_count = 4; l->loss_history_next = 4 % ETCP_LOSS_HISTORY_SIZE;
        for (unsigned i = 0; i < 4; i++) {
            struct ETCP_LOSS_SAMPLE* sample = l->loss_history + i;
            sample->end_serial = l->tx_link_serial - (3 - i) * 128;
            sample->lost = 8;
            for (unsigned j = 0; j < 8; j++) sample->mask[2 * j] = 1;
        }
    }
    etcp_rs_set_stream_limits(conn, etcp_rs_stream_default());
    CHECK(crypto_pool_pending(ep[0].inst.rs_pool));
    etcp_rs_set_budget(conn, (struct etcp_rs_budget){.limited = 1});
    uint64_t end = get_time_us() + 1000000;
    while (crypto_pool_pending(ep[0].inst.rs_pool) && get_time_us() < end) uasync_poll(ua, 10);
    CHECK(!etcp_rs_get_profile(a).k && !etcp_rs_get_profile(b).k && conn->rs_stream_limits.max_k);
    etcp_rs_set_budget(conn, (struct etcp_rs_budget){.limited = 1, .parity_Bps = 250000});
    end = get_time_us() + 1000000;
    while ((!etcp_rs_get_profile(a).k || !etcp_rs_get_profile(b).k) && get_time_us() < end) uasync_poll(ua, 10);
    CHECK(etcp_rs_get_profile(a).k && etcp_rs_get_profile(b).k);
    struct ETCP_TX_ATTEMPT first = {.link_serial = a->tx_link_serial + 1}, second = {.link_serial = b->tx_link_serial + 1};
    struct etcp_rs_block block;
    CHECK(etcp_rs_data_block(a, &first, 10, 1024, &block));
    struct ETCP_DGRAM* pkt = memory_pool_alloc(ep[0].inst.pkt_pool); CHECK(pkt);
    memset(pkt, 0, sizeof(*pkt)); pkt->link = a; pkt->rs_offset = 1;
    pkt->data_len = 1 + ETCP_RS_HEADER_SIZE + ETCP_RS_SYMBOL_HEADER_SIZE + 10;
    memset(pkt->data, 0, pkt->data_len);
    uint64_t now = get_time_us();
    etcp_rs_tx_complete(pkt, &first, now);
    memory_pool_free(ep[0].inst.pkt_pool, pkt);
    CHECK(conn->rs_next_block_us == now + (uint64_t)block.r * (66 + SC_ENCRYPT_OVERHEAD + ETCP_ACK_BASE_SIZE + ETCP_RS_HEADER_SIZE + 1024) * 4);
    CHECK(!etcp_rs_data_block(b, &second, 10, 1024, &block));
    etcp_rs_set_budget(conn, (struct etcp_rs_budget){.limited = 1});
    CHECK(!etcp_rs_data_block(b, &second, 10, 1024, &block) && b->loss_history_count == 4);
    first.link_serial++;
    CHECK(etcp_rs_data_block(a, &first, 10, 1024, &block) && block.index == 1);
    etcp_rs_set_stream_limits(conn, (struct etcp_rs_limits){0});
    CHECK(!conn->rs_budget.limited && !conn->rs_next_block_us && !etcp_rs_get_profile(a).k);
    teardown();
    puts("PASS RS shared two-path budget, pending worker, active block, zero budget and exit");
}

static void rs_measured_feedback(void) {
    if (ETCP_LOSS_HISTORY_SIZE < 16 || ETCP_LOSS_WINDOW_PACKETS < 128) return;
    setup(0);
    struct ETCP_LINK* tx = &ep[0].links[0];
    struct ETCP_LINK* rx = &ep[1].links[0];
    tx->keepalive_interval = tx->ka_period_ms = rx->keepalive_interval = rx->ka_period_ms = 1000;
    tx->keepalive_timeout = rx->keepalive_timeout = 10000;
    tx->data_rtt_us = rx->data_rtt_us = 80000;
    tx->rs_slot_us = 150; // Включая контрольную пачку 128+48.
    tx->tx_link_serial = (UINT64_C(1) << 40) | ((uint64_t)tx->local_link_id << 32) | 1;
    rs_test_feedback(tx, 16, 300, 16);
    pump();
    CHECK(tx->loss_history_count == 16 && !tx->rs && !ep[0].inst.rs_pool);
    etcp_rs_set_stream_limits(tx->etcp, (struct etcp_rs_limits){128, 3});
    uint64_t end = get_time_us() + 1000000;
    while (!etcp_rs_get_profile(tx).k && get_time_us() < end) { uasync_poll(ua, 10); pump(); }
    CHECK(etcp_rs_get_profile(tx).k == 128 && etcp_rs_get_profile(tx).r == 16);
    uint64_t first_base = tx->tx_link_serial + 1;
    uint64_t base = first_base;
    for (unsigned group = 0; group < 5; group++, base += 128) {
        unsigned r = group < 2 ? 16 : 20;
        struct etcp_rs_wire_tag tag = {.base = base, .n = 128 + r, .r = r};
        unsigned missing = group == 0 ? 1 : group == 1 ? 17 : 15;
        uint64_t parity_lost = (UINT64_C(1) << 3) | (UINT64_C(1) << 8) | (UINT64_C(1) << 16);
        for (unsigned i = 0; i < tag.n; i++) {
            etcp_rs_wire_result(tx, tag, group == 4 && !i ? -1 : 0);
            if (group >= 3 || (i < missing) || (i >= 128 && ((parity_lost >> (i - 128)) & 1))) continue;
            struct etcp_rs_block block = {.base = base, .index = i, .n = tag.n, .r = r};
            etcp_rs_note_symbol(rx, &block);
            etcp_rs_note_symbol(rx, &block); // Дубликат не добавляет символ.
        }
    }
    test_clock_run_for(ua, 250);
    uint8_t wrong[25] = {ETCP_SECTION_RS_REPORT, 0, 1};
    rs_test_le(wrong + 3, first_base, 8);
    wrong[11] = 128; wrong[12] = 20;
    CHECK(!etcp_rs_feedback_size(wrong, sizeof(wrong) - 1));
    CHECK(etcp_rs_feedback_recv(tx, wrong, sizeof(wrong), get_time_us()) == sizeof(wrong));
    CHECK(!etcp_rs_get_diag(tx).reports); // K/R в первом запросе было 128/16, не 128/20.
    end = get_time_us() + 1000000;
    while (etcp_rs_get_diag(tx).reports < 4 && get_time_us() < end) {
        uasync_poll(ua, 10); pump();
    }
    struct etcp_rs_diag diag = etcp_rs_get_diag(tx);
    CHECK(diag.tx_complete == 4 && diag.tx_wire_failed == 1 && diag.reports == 4 && !diag.unknown);
    CHECK(diag.profile_reports[0] == 2 && diag.profile_failed[0] == 1);
    CHECK(diag.profile_reports[4] == 2 && diag.profile_failed[4] == 1 && diag.above20 == 1 && diag.probe_needed[2] == 1);
    CHECK(!etcp_rs_get_profile(tx).k && diag.failed_data == 17 + 128 && diag.suspensions == 1);
    CHECK(diag.paused_until_us > get_time_us());
    etcp_rs_history_changed(tx);
    CHECK(!etcp_rs_get_profile(tx).k);

    blackhole = 1;
    struct etcp_rs_wire_tag tag = {.base = base, .n = 146, .r = 18};
    for (unsigned i = 0; i < tag.n; i++) etcp_rs_wire_result(tx, tag, 0);
    end = get_time_us() + 3000000;
    while (!etcp_rs_get_diag(tx).unknown && get_time_us() < end) pump();
    diag = etcp_rs_get_diag(tx);
    CHECK(diag.tx_complete == 5 && diag.reports == 4 && diag.unknown == 1 && diag.unrepairable == 2);
    blackhole = 0;
    CHECK(get_time_us() < diag.paused_until_us);
    rs_test_feedback(tx, 16, 300, 8); pump();
    while (get_time_us() <= diag.paused_until_us) { uasync_poll(ua, 10); pump(); }
    etcp_rs_history_changed(tx); pump();
    CHECK(!etcp_rs_get_profile(tx).k); // Старая история сама по себе защиту не возвращает.
    rs_test_feedback(tx, 16, 300, 8); pump();
    end = get_time_us() + 1000000;
    while (!etcp_rs_get_profile(tx).k && get_time_us() < end) { uasync_poll(ua, 10); pump(); }
    diag = etcp_rs_get_diag(tx);
    CHECK(etcp_rs_get_profile(tx).k && diag.resumed == 1 && !diag.paused_until_us);
    // В каждой группе пропала одна DATA и вся parity. Первая потеря изолирована.
    for (unsigned g = 0; g < 3; g++) {
        if (g == 1) test_clock_run_for(ua, 11000);
        struct etcp_rs_wire_tag one = {.base=tx->tx_link_serial+1, .n=9, .r=1};
        tx->tx_link_serial += 8;
        for (unsigned i = 0; i < one.n; i++) {
            etcp_rs_wire_result(tx, one, 0);
            if (i && i < 8) {
                struct etcp_rs_block symbol = {.base=one.base, .index=i, .n=9, .r=1};
                etcp_rs_note_symbol(rx, &symbol);
            }
        }
        end = get_time_us() + 900000;
        while (etcp_rs_get_diag(tx).reports == diag.reports && get_time_us() < end) { uasync_poll(ua, 10); pump(); }
        struct etcp_rs_diag next = etcp_rs_get_diag(tx);
        CHECK(next.reports == diag.reports + 1 && next.failed_data == diag.failed_data + 1);
        CHECK(next.suspensions == (g == 2 ? 2 : 1));
        diag = next;
    }
    CHECK(!etcp_rs_get_profile(tx).k && diag.paused_until_us > get_time_us());
    teardown();
    puts("PASS encrypted RS_REPORT, deduplication, unknown, pause after 17 missing DATA and fresh LOSS_REPORT after 5 s");
}

static void rs_recover_with_last_parity(void) {
    struct rs_codec *codec = NULL;
    enum { K = 128, R = 80, Bytes = 2 };
    CHECK(rs_init(&codec, K + R, R, RS_HEADER_SIZE + Bytes) == RS_OK);
    uint8_t originals[K][Bytes], parity[R][Bytes] = {{0}}, recovered[Bytes];
    uint8_t *parity_out[R], *out[K] = {recovered};
    const uint8_t *symbols[K + R] = {0};
    for (unsigned r = 0; r < R; r++) parity_out[r] = parity[r];
    for (unsigned i = 0; i < K; i++) {
        originals[i][0] = i + 1; originals[i][1] = 255 - i;
        CHECK(rs_accumulate_symbol(codec, i, originals[i], Bytes, parity_out, Bytes) == RS_OK);
        if (i) symbols[i] = originals[i];
    }
    symbols[K + R - 1] = parity[R - 1];
    CHECK(rs_recover_symbols(codec, symbols, out, Bytes) == RS_OK);
    CHECK(!memcmp(recovered, originals[0], Bytes));
    rs_free(codec);
}

/* Единственный дошедший проверочный — R80. Он должен поднять рабочий профиль через RS_REPORT. */
static void rs_extended_feedback(void) {
    if (ETCP_LOSS_HISTORY_SIZE < 16 || ETCP_LOSS_WINDOW_PACKETS < 128) return;
    setup(0);
    struct ETCP_LINK *tx = &ep[0].links[0], *rx = &ep[1].links[0];
    tx->keepalive_interval = tx->ka_period_ms = rx->keepalive_interval = rx->ka_period_ms = 1000;
    tx->keepalive_timeout = rx->keepalive_timeout = 10000;
    tx->data_rtt_us = rx->data_rtt_us = 80000; tx->rs_slot_us = 150; // Весь блок 128+80 занимает 31 мс.
    tx->tx_link_serial = (UINT64_C(1) << 40) | ((uint64_t)tx->local_link_id << 32) | 1;
    etcp_rs_set_stream_limits(tx->etcp, (struct etcp_rs_limits){128, 5});
    rs_test_feedback(tx, 16, 300, 16);
    uint64_t end = get_time_us() + 1000000;
    while (!etcp_rs_get_profile(tx).k && get_time_us() < end) { uasync_poll(ua, 10); pump(); }
    CHECK(etcp_rs_get_profile(tx).k == 128 && etcp_rs_get_profile(tx).r == 16);
    const struct etcp_rs_wire_tag tag = {.base = tx->tx_link_serial + 1, .n = 208, .r = 80};
    for (unsigned i = 0; i < tag.n; ++i) {
        etcp_rs_wire_result(tx, tag, 0);
        if ((i && i < 128) || i == 207) {
            struct etcp_rs_block block = {.base = tag.base, .index = i, .n = tag.n, .r = tag.r};
            etcp_rs_note_symbol(rx, &block);
        }
    }
    end = get_time_us() + 1000000;
    while (etcp_rs_get_profile(tx).r != 80 && get_time_us() < end) { uasync_poll(ua, 10); pump(); }
    CHECK(etcp_rs_get_profile(tx).k == 128 && etcp_rs_get_profile(tx).r == 80);
    CHECK(etcp_rs_get_diag(tx).reports == 1 && !etcp_rs_get_diag(tx).unrepairable);
    // У 32+8 нет способа закрыть серию из 16 потерь. Добавляем покрываемые одиночные
    // пропуски до смены лимита, чтобы проверить реальный переход на меньший кодек.
    rs_test_feedback(tx, 1, 60, 8); pump();
    CHECK(tx->loss_history_count == (ETCP_LOSS_HISTORY_SIZE < 24 ? ETCP_LOSS_HISTORY_SIZE : 24));
    etcp_rs_set_stream_limits(tx->etcp, (struct etcp_rs_limits){32, 2});
    end = get_time_us() + 1000000;
    while (etcp_rs_get_profile(tx).k > 32 && get_time_us() < end) { uasync_poll(ua, 10); pump(); }
    struct etcp_rs_profile profile = etcp_rs_get_profile(tx);
    CHECK(profile.k && profile.k <= 32 && profile.r <= profile.k / 4);
    etcp_rs_set_stream_limits(tx->etcp, (struct etcp_rs_limits){128, 5});
    CHECK(crypto_pool_pending(ep[0].inst.rs_pool));
    etcp_rs_set_stream_limits(tx->etcp, (struct etcp_rs_limits){0});
    end = get_time_us() + 1000000;
    while (crypto_pool_pending(ep[0].inst.rs_pool) && get_time_us() < end) uasync_poll(ua, 10);
    CHECK(!crypto_pool_pending(ep[0].inst.rs_pool) && !etcp_rs_get_profile(tx).k && !etcp_rs_parity_size(tx));
    CHECK(etcp_rs_get_diag(tx).reports == 1);
    etcp_rs_set_stream_limits(tx->etcp, etcp_rs_stream_default());
    etcp_conn_reset(tx->etcp);
    CHECK(!tx->etcp->rs_stream_limits.max_k && !tx->rs);
    puts("PASS late RS worker cannot reactivate High Speed parity, reset clears video mode");
    teardown();
    puts("PASS RS_REPORT R80 and live switch from K128/80 to K<=32 with 25% parity");
}

/* Независимый расчёт. Для каждого пропуска перебираем его позицию в группе, читаем
 * символы до K-го успешного и считаем время ровно до этого места. */
static struct etcp_rs_profile rs_profile_reference(const uint8_t* tape, unsigned length, unsigned slots, unsigned slot_us, uint32_t rtt) {
    struct etcp_rs_profile best = {0};
    unsigned cap_pm = etcp_rs_redundancy_per_mille(rtt), max_k = rtt >= 60000 ? ETCP_RS_MAX_K : ETCP_RS_MAX_K / 2;
    while (max_k >= ETCP_RS_MIN_K && max_k > slots) max_k /= 2;
    for (; max_k >= ETCP_RS_MIN_K && cap_pm; max_k /= 2) {
        unsigned max_r = max_k * cap_pm / 1000, max_slots = slots - (max_k - 1);
        if (max_r > max_slots) max_r = max_slots;
        if (!max_r) continue;
        unsigned targets = 0, missed = 0;
        uint32_t covered[8][ETCP_RS_MAX_R + 1] = {0}, timely[8][ETCP_RS_MAX_R + 1] = {0};
        uint64_t wait[8][ETCP_RS_MAX_R + 1] = {0};
        for (unsigned end = 0; end < length;) {
            if (tape[end] == 2) { end++; continue; }
            unsigned start = end++;
            while (end < length && tape[end] != 2) end++;
            unsigned left = max_k - 1, right = max_k + max_r - 1;
            if (end - start <= left + right) continue;
            unsigned first = start + left, last = end - right;
            for (unsigned target = first; target < last; target++) {
                targets++;
                if (!tape[target]) continue;
                missed++;
                for (unsigned k = ETCP_RS_MIN_K, c = 0; k <= max_k; k *= 2, c++) {
                    unsigned cap = k * cap_pm / 1000, space = slots - (k - 1);
                    if (cap > space) cap = space;
                    if (!cap) continue;
                    for (unsigned pos = target - (k - 1); pos <= target; pos++) {
                        unsigned received = 0;
                        for (unsigned j = pos; j < pos + k + cap; j++) {
                            if (tape[j] || ++received < k) continue;
                            unsigned delay = (j - target) * slot_us;
                            for (unsigned r = j - pos + 1 - k; r <= cap; r++) {
                                covered[c][r]++; wait[c][r] += delay;
                                timely[c][r] += delay <= ETCP_RS_REPAIR_TARGET_US;
                            }
                            break;
                        }
                    }
                }
            }
        }
        if (missed < 16) continue;
        // Перебор в порядке возрастания затрат: один шаг равен 1/128 DATA.
        unsigned peak = 0;
        for (unsigned k = ETCP_RS_MIN_K, c = 0; k <= max_k; k *= 2, c++) {
            unsigned cap = k * cap_pm / 1000, space = slots - (k - 1);
            if (cap > space) cap = space;
            for (unsigned r = k == 128 ? 16 : 1; r <= cap; r++) {
                if (ETCP_RS_REPAIR_PRICE * covered[c][r] <= targets * r) continue;
                unsigned hits = timely[c][r] * 128 / k;
                if (hits > peak) peak = hits;
            }
        }
        for (unsigned cost = 1; peak && cost <= ETCP_RS_MAX_R; cost++) {
            for (unsigned k = ETCP_RS_MIN_K, c = 0; k <= max_k; k *= 2, c++) {
                unsigned r = cost * k / 128, cap = k * cap_pm / 1000;
                if (cap > slots + 1 - k) cap = slots + 1 - k;
                if (!r || r * 128 != cost * k || r > cap || (k == 128 && r < 16)) continue;
                if (ETCP_RS_REPAIR_PRICE * covered[c][r] <= targets * r) continue;
                if (100ULL * timely[c][r] * 128 < (uint64_t)ETCP_RS_COVER_PERCENT * peak * k) continue;
                unsigned ref = 1, maximum = covered[c][cap];
                while (100ULL * covered[c][ref] < 95ULL * maximum) ref++;
                return (struct etcp_rs_profile){.k = k, .r = r, .base_r = ref, .covered = covered[c][r],
                    .timely = timely[c][r], .wait_us = wait[c][r] / covered[c][r],
                    .eligible = missed * k, .impossible = missed * k - maximum};
            }
        }
        break;
    }
    return best;
}

static void rs_profile_replay(void) {
    if (ETCP_LOSS_HISTORY_SIZE < 5 || ETCP_LOSS_WINDOW_PACKETS < 128) return;
    const unsigned w = ETCP_LOSS_WINDOW_PACKETS;
    const unsigned limits[][2] = {{10000, 200}, {20000, 200}, {30000, 34}, {50000, 70}, {60000, 200}, {80000, 200}};
    for (unsigned variant = 0; variant < 4; variant++) {
        struct ETCP_LOSS_SAMPLE samples[5] = {0};
        uint8_t tape[5 * ETCP_LOSS_WINDOW_PACKETS + 1] = {0};
        unsigned length = 0;
        for (unsigned s = 0; s < 5; s++) {
            if (s == 4) tape[length++] = 2;
            samples[s].end_serial = (s + 1 + (s >= 4)) * w;
            for (unsigned i = 0; i < w; i++) {
                unsigned period = 17 + variant * 19, pos = (s * w + i) % period;
                int lost = pos < 1 + variant || (s == 2 && i >= w / 2 && i < w / 2 + 25);
                tape[length++] = lost;
                if (lost) samples[s].mask[i / 8] |= 1u << (i % 8);
            }
        }
        const unsigned durations[] = {100, 1200, 4000};
        for (unsigned t = 0; t < 3; t++) for (unsigned j = 0; j < sizeof(limits) / sizeof(*limits); j++) {
            unsigned rtt = limits[j][0], slots = limits[j][1];
            struct etcp_rs_profile a, b = rs_profile_reference(tape, length, slots, durations[t], rtt);
            CHECK(!etcp_rs_choose(samples, 5, rtt, durations[t], slots * durations[t], &a));
            CHECK(a.k == b.k && a.r == b.r && a.base_r == b.base_r);
            CHECK(a.covered == b.covered && a.eligible == b.eligible && a.impossible == b.impossible);
            CHECK(a.timely == b.timely && a.wait_us == b.wait_us);
            if (a.k) CHECK(a.k + a.r - 1 <= slots && a.r * 1000 <= a.k * etcp_rs_redundancy_per_mille(rtt));
        }
    }
    puts("PASS RS timing and coverage match direct replay across rates, RTTs, unknown spans and heavy loss");
}

int main(void) {
    debug_config_init(); debug_set_level(DEBUG_LEVEL_WARN);
    test_clock_init(10);
    size_t baseline=u_get_allocated_count();
    debug_sequence_boundaries(); CHECK(u_get_allocated_count() == baseline);
    const char* log=getenv("SESSION_TEST_LOG");
    if (log) { debug_enable_file_output(log,1); debug_set_category_level(DEBUG_CATEGORY_ETCP,DEBUG_LEVEL_DEBUG); }
    data_header_validation(); CHECK(u_get_allocated_count() == baseline);
    gap_loss_case(1, 0, 0); CHECK(u_get_allocated_count() == baseline);
    gap_loss_case(32, 0, 0); CHECK(u_get_allocated_count() == baseline);
    gap_loss_case(33, 0, 0); CHECK(u_get_allocated_count() == baseline);
    gap_loss_case(1, 1, 0); CHECK(u_get_allocated_count() == baseline);
    gap_loss_case(1, 1, 1); CHECK(u_get_allocated_count() == baseline);
    encrypted_loss_report(); CHECK(u_get_allocated_count() == baseline);
    rs_profile_limits(); CHECK(u_get_allocated_count() == baseline);
    rs_max_wire_profile();
    rs_incomplete_diagnostics(); CHECK(u_get_allocated_count() == baseline);
    rs_clean_recovery(128); CHECK(u_get_allocated_count() == baseline);
    rs_clean_recovery(64); CHECK(u_get_allocated_count() == baseline);
    rs_start_after_loss(); CHECK(u_get_allocated_count() == baseline);
    stream_queue_feedback(); CHECK(u_get_allocated_count() == baseline);
    rs_shared_budget(); CHECK(u_get_allocated_count() == baseline);
    rs_measured_feedback(); CHECK(u_get_allocated_count() == baseline);
    rs_recover_with_last_parity(); CHECK(u_get_allocated_count() == baseline);
    rs_extended_feedback(); CHECK(u_get_allocated_count() == baseline);
    rs_profile_replay(); CHECK(u_get_allocated_count() == baseline);
    encrypted_rs_recovery(1, 0, 0); CHECK(u_get_allocated_count() == baseline);
    encrypted_rs_recovery(3, 0, 0); CHECK(u_get_allocated_count() == baseline);
    encrypted_rs_recovery(1, 1, 0); CHECK(u_get_allocated_count() == baseline);
    encrypted_rs_recovery(1, 0, 1); CHECK(u_get_allocated_count() == baseline);
    timestamp_boundaries(); CHECK(u_get_allocated_count() == baseline);
    receive_window_case(0); CHECK(u_get_allocated_count() == baseline);
    receive_window_case(1); CHECK(u_get_allocated_count() == baseline);
    receive_assembly_slices(0); CHECK(u_get_allocated_count() == baseline);
    receive_assembly_slices(1); CHECK(u_get_allocated_count() == baseline);
    for (int scenario = 0; scenario < 6; scenario++) {
        initial_session_case(scenario); CHECK(u_get_allocated_count() == baseline);
    }
    restart_during_confirmation(); CHECK(u_get_allocated_count() == baseline);
    oom_session_recovery(); CHECK(u_get_allocated_count() == baseline);
    compact_attempt_epoch_reuse(); CHECK(u_get_allocated_count() == baseline);
    for (int scenario=0;scenario<9;scenario++) {
        setup(scenario == 5);
        saved[2]=stream_packet(0); saved[3]=stream_packet(1);
        if (scenario == 2 || scenario == 3) for (int i=0;i<2;i++) for (int j=0;j<3;j++) drop[i][j]=1;
        if (scenario == 5) dead_primary=1;
        etcp_conn_fatal_reinit(ep[scenario == 1 ? 1 : 0].c,"fault test");
        if (scenario == 3) etcp_conn_fatal_reinit(ep[1].c,"simultaneous reset");
        if (scenario == 4) { pump(); etcp_conn_fatal_reinit(ep[0].c,"second reset before confirmation"); }
        if (scenario == 6) {
            blackhole=1;
            uint64_t started = ep[0].c->session_started;
            CHECK(etcp_conn_ref_take(ep[0].c)==0);
            for (int i = 0; i < 2; i++) for (int j = 0; j < 2; j++) {
                etcp_link_io_destroy(&ep[i].links[j]);
                if (ep[i].links[j].attempts) etcp_tx_link_destroy(&ep[i].links[j]);
            }
            ep[0].c->links=NULL; // timeout closes a real connection, links belong to fixture
            while (ep[0].c->state!=2 && get_time_tb() < started + 110000) pump();
            CHECK(ep[0].c->state == 2 && get_time_tb() - started >= 100000);
            CHECK(!ep[0].c->session_timer && ep[0].c->delete_complete);
            etcp_conn_ref_free(ep[0].c); ep[0].c=NULL;
            ep[1].c->links=NULL; etcp_connection_close(ep[1].c); uasync_poll(ua,0);
            for (int i=0;i<2;i++) {
                queue_free(ep[i].inst.connections); memory_pool_destroy(ep[i].inst.pkt_pool); memory_pool_destroy(ep[i].inst.ack_pool);
            }
            uasync_poll(ua,0); CHECK(ua->timer_alloc_count==ua->timer_free_count); uasync_destroy(ua,0);
        } else {
            converge();
            if (scenario==2 || scenario==3 || scenario==5) CHECK(drops>0);
            uint64_t peer=ep[1].c->peer_reset_id, local=ep[0].c->reset_id;
            unsigned before0=reinit[0], before1=reinit[1];
            ep[1].links[0].last_recv_local_time=123;
            deliver(&saved[2],0); deliver(&saved[3],0); CHECK(ep[1].links[0].last_recv_local_time==123); // stale ACK never reaches stream/liveness
            if (scenario==7) {
                if (saved[0].len) deliver(&saved[0],0);
                if (saved[1].len) { deliver(&saved[1],0); deliver(&saved[1],0); }
                converge();
            }
            if (scenario==8) {
                uint8_t short_frame[25]={ETCP_SESSION_CONFIRM};
                CHECK(etcp_session_receive(ep[0].c,short_frame,1));
                CHECK(!etcp_session_accept_data(ep[0].c,short_frame,0));
                etcp_conn_apply_peer_reset_id(ep[0].c,local); // stale/unproven physical INIT cannot switch peer
                CHECK(ep[0].c->peer_reset_id==ep[1].c->reset_id);
            }
            CHECK(ep[1].c->peer_reset_id==peer && ep[0].c->reset_id==local);
            CHECK(reinit[0]==before0 && reinit[1]==before1);
            teardown();
        }
        CHECK(u_get_allocated_count()==baseline); printf("PASS session scenario %d\n",scenario+1);
    }
    puts("All ETCP session scenarios passed"); test_clock_finish(); return 0;
}
