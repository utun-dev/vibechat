/* Только для Linux-стенда. Считаем принятую нагрузку на двух границах.
 * В recover теряем ответы координатора, в reseed первые GRANTED автора. */
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include "debug_config.h"
#include "u_async.h"
#include "etcp.h"
#include "etcp_api.h"
#include "etcp_connections.h"
#include "etcp_router.h"
#include "etcp_session.h"
#include "media_delivery/media_delivery_proto.h"
#include "media_delivery/media_trace.h"
#include "packet_transport.h"

int __real_packet_transport_send(struct packet_socket*, const struct sockaddr_storage*, const struct secure_channel*,
                                 const void*, size_t, const void*, size_t, const struct packet_transport_tag*);
int __real_etcp_send(struct ETCP_CONN*, struct ll_entry*);

int __real_etcp_route_send_datagram_key(struct UTUN_INSTANCE*, uint64_t, const uint8_t[32], uint8_t,
                                        const uint8_t*, size_t, int, uint32_t*);

// В стенде на процесс приходится один узел и одна загрузка. DATA всегда
// идут через штатный транспорт.
int __wrap_etcp_route_send_datagram_key(struct UTUN_INSTANCE* inst, uint64_t group, const uint8_t peer[32], uint8_t svc,
                                        const uint8_t* data, size_t len, int mode, uint32_t* seq) {
    static uint64_t start;
    static unsigned muted;
    if (svc == ETCP_RT_ID_MEDIA_DELIVERY && len == sizeof(struct media_pkt_block_req) && data[0] == MEDIA_SUBCMD_GRANTED) {
        const char* reseed = getenv("UTUN_MEDIA_DROP_FIRST_GRANT");
        const struct media_pkt_block_req* grant = (const void*)data;
        if (reseed && !strcmp(reseed,"1") && !grant->chunk) {
            // Лишаем первого получателя полос 0,1 и 4,5 всех повторов его
            // GRANTED. Новый запрос с другим UUID проходит без задержки.
            static uint8_t first[MEDIA_LANES][16];
            static unsigned seen;
            unsigned drop = 0;
            for (unsigned i = 0; i < MEDIA_LANES; i++) {
                unsigned bit = 1u<<i;
                if (!(grant->lanes & 0x33 & bit)) continue;
                if (!(seen & bit)) memcpy(first[i],grant->transfer_id,16);
                seen |= bit;
                if (!memcmp(first[i],grant->transfer_id,16)) drop |= bit;
            }
            if (drop) {
                MD_SEARCH(grant->media_id,grant->chunk,"plan_drop_grant","id=%s mask=%u",PROFILE_UUID(grant->transfer_id),drop);
                if (seq) *seq = 0;
                return 0;
            }
        }
    }
    if (svc == ETCP_RT_ID_MEDIA_DELIVERY && len && data[0] == MEDIA_SUBCMD_PLAN) {
        const char* recover = getenv("UTUN_MEDIA_PLAN_BLACKOUT");
        if (recover && !strcmp(recover,"1")) {
            uint64_t now = get_time_us();
            if (!start) {
                start = now;
                DEBUG_INFO(DEBUG_CATEGORY_MEDIA,"media test PLAN blackout start t=%llu duration_ms=4000",(unsigned long long)now);
            }
            if (now-start < 4000000) {
                muted++;
                if (seq) *seq = 0;
                return 0;
            }
            if (muted) {
                DEBUG_INFO(DEBUG_CATEGORY_MEDIA,"media test PLAN resumed t=%llu muted=%u",(unsigned long long)now,muted);
                muted = 0;
            }
        }
    }
    return __real_etcp_route_send_datagram_key(inst,group,peer,svc,data,len,mode,seq);
}

static const char* udp_class(const uint8_t* plain, size_t size, const struct packet_transport_tag* tag) {
    if (size <= ETCP_ENCRYPTED_HDR_SIZE) return "other";
    switch (plain[ETCP_ENCRYPTED_HDR_SIZE]) {
    case ETCP_INIT_REQUEST:
    case ETCP_INIT_REQUEST_NOINIT: return "init";
    case ETCP_INIT_RESPONSE:
    case ETCP_INIT_RESPONSE_NOINIT: return "init_response";
    case ETCP_KEEPALIVE: return "keepalive";
    case ETCP_PING:
    case ETCP_PONG: return "ping_pong";
    case ETCP_SESSION_HELLO:
    case ETCP_SESSION_CHALLENGE:
    case ETCP_SESSION_CONFIRM: return "session";
    case ETCP_SESSION_DATA:
        if (!tag) return "other";
        if (tag->attempt_id) return (uint16_t)tag->attempt_id == 1 ? "first" : "retry";
        return tag->rs.n ? "parity" : "feedback";
    default: return "other";
    }
}

int __wrap_packet_transport_send(struct packet_socket* socket, const struct sockaddr_storage* peer, const struct secure_channel* key,
                                 const void* plain, size_t size, const void* tail, size_t extra, const struct packet_transport_tag* tag) {
    int rc = __real_packet_transport_send(socket, peer, key, plain, size, tail, extra, tag);
    if (!rc) {
        // Ethernet без FCS, как в tc на veth. Стенд использует UDP без SOCKS.
        size_t bytes = 14 + (peer->ss_family == AF_INET ? IP_UDP_OVERHEAD_V4 : IP_UDP_OVERHEAD_V6) +
                       SC_NONCE_SIZE + SC_TAG_SIZE + SC_CRC32_SIZE + size + extra;
        const char* kind = udp_class(plain, size, tag);
        char path[64] = "";
        if (tag && !strcmp(kind, "init"))
            snprintf(path, sizeof(path), " epoch=%llu link_id=%u", (unsigned long long)tag->epoch, tag->link_id);
        DEBUG_TRACE(DEBUG_CATEGORY_ETCP_DUMP, "MD_UPLINK t=%llu layer=udp kind=%s bytes=%zu peer=%016llx link=%llu dst=%s%s",
                    (unsigned long long)get_time_us(), kind, bytes,
                    (unsigned long long)(tag ? tag->peer_id : 0), (unsigned long long)(tag ? tag->link_generation : 0),
                    sockaddr_storage_to_str(peer).str, path);
    }
    return rc;
}

/* В visited отправитель занимает первую позицию. Передача с depth > 1 уже
 * прошла через посредника. Учитываем реальный конверт на входе в ETCP. */
static const char* route_class(const uint8_t* data, size_t len, unsigned* svc, unsigned* depth) {
    if (len < ROUTER_FIXED_FIELDS) return "unknown";
    unsigned flags = data[offsetof(struct SVC_ROUTE_HDR, flags)];
    *svc = data[offsetof(struct SVC_ROUTE_HDR, svc_id)];
    size_t pos = ROUTER_FIXED_FIELDS;
    unsigned count = 2, metric = 0;
    for (unsigned i = 0; i < count; i++) {
        if (pos >= len) return "unknown";
        pos += data[pos] & 0x80 ? ROUTER_FULL_ADDRESS_SIZE : 4;
        if (i == 1) {
            if (pos >= len) return "unknown";
            metric = data[pos] & 0x80;
            count += data[pos++] & 0x7f;
        }
    }
    if (pos > len || count <= 2 || count - 2 > ROUTER_MAX_VISITED) return "unknown";
    *depth = count - 2;
    if (flags & (ROUTER_FLAG_START | ROUTER_FLAG_RST)) return "handshake";
    if (flags & ROUTER_FLAG_DGRAM) return "datagram";
    if (flags & ROUTER_FLAG_CLOSE) return "close";
    if (metric) pos += sizeof(uint32_t);
    if (flags & ROUTER_FLAG_SIGNED) pos += SC_SIGN_SIZE;
    if (flags & ROUTER_FLAG_ENCRYPTED) pos += ROUTER_ENCRYPTION_OVERHEAD;
    if (pos > len) return "unknown";
    return pos == len ? "ack" : "data";
}

// Изменение маршрута не меняет пару (reset_id, seq). Буфер после успешной отправки уже принадлежит ETCP.
static void trace_hop(uint64_t t, const char* direction, uint64_t peer, uint64_t conn, unsigned gen,
                      uint64_t epoch, unsigned seq, unsigned depth, unsigned bytes) {
    DEBUG_TRACE(DEBUG_CATEGORY_ETCP_DUMP, "MD_FLIGHT t=%llu kind=hop dir=%s peer=%016llx conn=%llx gen=%u epoch=%llx seq=%u depth=%u bytes=%u",
                (unsigned long long)t, direction, (unsigned long long)peer, (unsigned long long)conn, gen,
                (unsigned long long)epoch, seq, depth, bytes);
}

void media_flight_rx(struct ETCP_CONN* c, const struct ll_entry* e) {
    if (!e || !e->dgram || e->len < ROUTER_FIXED_FIELDS || e->dgram[0] != ETCP_ID_SVC_ROUTE) return;
    const struct SVC_ROUTE_HDR* h = (const void*)e->dgram;
    if (h->svc_id != ETCP_RT_ID_MEDIA_DELIVERY) return;
    unsigned svc = 0, depth = 0;
    const char* kind = route_class(e->dgram, e->len, &svc, &depth);
    if (strcmp(kind, "data")) return;
    trace_hop(get_time_us(), "rx", c->peer_node_id, c->diagnostic_id, c->reset_count, h->reset_id, h->seq, depth, e->len);
}

int __wrap_etcp_send(struct ETCP_CONN* conn, struct ll_entry* entry) {
    if (!conn || !entry || !entry->dgram || !entry->len || !debug_should_output(DEBUG_LEVEL_TRACE, DEBUG_CATEGORY_ETCP_DUMP))
        return __real_etcp_send(conn, entry);
    uint64_t peer = conn->peer_node_id;
    unsigned bytes = entry->len, id = entry->dgram[0], svc = 0, depth = 0;
    const char* kind = id == ETCP_ID_SVC_ROUTE ? route_class(entry->dgram, bytes, &svc, &depth) : "direct";
    if (!depth && id == ETCP_ID_SVC_ROUTE)
        DEBUG_WARN(DEBUG_CATEGORY_ETCP_DUMP, "MD_UPLINK malformed route svc=%u bytes=%u", svc, bytes);
    uint64_t t = 0, epoch = 0, channel = conn->diagnostic_id;
    unsigned seq = 0, gen = conn->reset_count;
    if (svc == ETCP_RT_ID_MEDIA_DELIVERY && !strcmp(kind, "data") && getenv("UTUN_MEDIA_INFLIGHT_LAB")) {
        const struct SVC_ROUTE_HDR* h = (const void*)entry->dgram;
        epoch = h->reset_id;
        seq = h->seq;
        t = get_time_us();
    }
    int rc = __real_etcp_send(conn, entry);
    if (!rc && t) trace_hop(t, "tx", peer, channel, gen, epoch, seq, depth, bytes);
    if (!rc) DEBUG_TRACE(DEBUG_CATEGORY_ETCP_DUMP, "MD_UPLINK t=%llu layer=service kind=%s id=%u svc=%u bytes=%u peer=%016llx depth=%u",
                         (unsigned long long)get_time_us(), kind, id, svc, bytes, (unsigned long long)peer, depth);
    return rc;
}
