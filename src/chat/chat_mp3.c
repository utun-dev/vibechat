#include <string.h>

#include "chat_mp3.h"
#include "chat_core.h"
#include "chat_event.h"
#include "../broadcast.h"
#include "../dm/dm_core.h"
#include "../routing_layer/devgroup.h"
#include "../routing_layer/etcp_router.h"
#include "../routing_layer/route_crypto.h"
#include "../routing_layer/topo_group.h"
#include "../routing_layer/topo_node.h"
#include "../transport_layer/etcp.h"
#include "../utun_instance.h"
#include "../../lib/debug_config.h"
#include "../../lib/u_async.h"

static const uint8_t mp3_tag[4] = {'M', 'P', '3', 1};
static const uint8_t mp3_svc[] = {0, ETCP_RT_ID_MP3_CONTROL, ETCP_RT_ID_MP3_AUDIO, ETCP_RT_ID_MP3_REMOTE, ETCP_RT_ID_VIDEO_REMOTE};
enum { MP3_GROUP = 4, MP3_PEER = 36, MP3_UUID = 68, MP3_SEQ = 84, MP3_SESSION = 92, MP3_SIGNATURE = 100, MP3_PRESENCE_SIZE = 164 };

static uint64_t read64(const uint8_t* p) {
    uint64_t value = 0;
    for (unsigned i = 0; i < 8; ++i) value = (value << 8) | p[i];
    return value;
}

static void put64(uint8_t* p, uint64_t value) {
    for (unsigned i = 0; i < 8; ++i) p[7 - i] = (uint8_t)(value >> (i * 8));
}

static void mp3_event(struct UTUN_INSTANCE* inst, enum chat_mp3_lane lane, const uint8_t* group,
                      const uint8_t* peer, const uint8_t* data, size_t size) {
    uint8_t event[CHAT_MP3_EVENT_SIZE + CHAT_MP3_MAX_PAYLOAD];
    event[0] = (uint8_t)lane;
    memcpy(event + 1, group, 32); memcpy(event + 33, peer, 32); put64(event + 65, get_time_us());
    memcpy(event + CHAT_MP3_EVENT_SIZE, data, size);
    chat_event_post(inst, lane == CHAT_VIDEO_REMOTE ? CHAT_EVT_VIDEO_REMOTE : CHAT_EVT_MP3_PLAYER, event, (int)(CHAT_MP3_EVENT_SIZE + size));
}

static void receive_presence(const uint8_t* uuid, const uint8_t* data, uint16_t size, void* arg) {
    struct TOPO_GROUP* group = arg;
    struct UTUN_INSTANCE* inst = group->instance;
    if (size < sizeof(mp3_tag) || memcmp(data, mp3_tag, sizeof(mp3_tag)) || !chat_core_generation(inst)) return;
    if (size != MP3_PRESENCE_SIZE) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "Player network: invalid presence size group=%s bytes=%u", group->channel_id, size); return;
    }
    const uint8_t* key = topo_group_wire_id(group);
    const uint8_t* peer = data + MP3_PEER;
    if (!key || memcmp(key, data + MP3_GROUP, 32) || memcmp(uuid, data + MP3_UUID, 16)
        || !memcmp(peer, inst->my_ed25519_pubkey, 32) || !read64(data + MP3_SESSION)
        || !topo_group_chat_key_allowed(inst, group->group_id, peer)
        || sc_ed25519_verify(peer, data, MP3_SIGNATURE, data + MP3_SIGNATURE) != SC_OK) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "Player network: presence rejected group=%s bytes=%u", group->channel_id, size);
        return;
    }
    /* Часы устройств могут расходиться. Дубликаты отсекает broadcast, срок считают по локальному времени приёма. */
    mp3_event(inst, CHAT_MP3_PRESENCE, key, peer, data + MP3_SESSION, 8);
}

int chat_mp3_group_init(struct TOPO_GROUP* group) {
    return broadcast_add_cbk(group, receive_presence, group);
}

int chat_mp3_announce(struct UTUN_INSTANCE* inst, const uint8_t group_key[32], uint64_t session) {
    struct TOPO_GROUP* group = inst && group_key ? topo_groups_find_wire(inst->topo_groups, group_key) : NULL;
    if (!group || !session || group->group_type != TOPO_GROUP_TYPE_CHAT || !topo_group_data_allowed(group, NULL)) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "Player network: announce without available chat group"); return -1;
    }
    uint8_t data[MP3_PRESENCE_SIZE];
    memcpy(data, mp3_tag, sizeof(mp3_tag));
    memcpy(data + MP3_GROUP, group_key, 32); memcpy(data + MP3_PEER, inst->my_ed25519_pubkey, 32);
    put64(data + MP3_SEQ, get_time_us()); put64(data + MP3_SESSION, session);
    /* Один UUID на одно объявление, включён в подпись для защиты от повторной упаковки. */
    put64(data + MP3_UUID, session); memcpy(data + MP3_UUID + 8, data + MP3_SEQ, 8);
    if (sc_ed25519_sign(inst->my_ed25519_privkey, data, MP3_SIGNATURE, data + MP3_SIGNATURE) != SC_OK) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "Player network: presence signing failed group=%s", group->channel_id); return -1;
    }
    return broadcast_send_uuid(group, data + MP3_UUID, data, sizeof(data));
}

static int member_allowed(struct UTUN_INSTANCE* inst, uint64_t group, const uint8_t peer[32]) {
    return chat_core_generation(inst) && memcmp(peer, inst->my_ed25519_pubkey, 32) && topo_group_chat_key_allowed(inst, group, peer);
}

static int remote_allowed(struct UTUN_INSTANCE* inst, uint64_t group, const uint8_t peer[32]) {
    struct devgroup_record self, other;
    return member_allowed(inst, group, peer) && devgroup_member_by_key(inst, inst->my_ed25519_pubkey, &self) == 1
        && devgroup_member_by_key(inst, peer, &other) == 1 && !memcmp(self.ed, other.ed, 32) && !memcmp(self.x, other.x, 32);
}

int chat_video_notify(struct UTUN_INSTANCE* inst, const uint8_t key[32], const uint8_t* payload, size_t size) {
    struct TOPO_GROUP* group = inst && key ? topo_groups_find_wire(inst->topo_groups, key) : NULL;
    if (!group || group->group_type != TOPO_GROUP_TYPE_CHAT || !group->nodes) {
        DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "Video remote: group unavailable for notification"); return 0;
    }
    int sent = 0;
    for (struct ll_entry* e = group->nodes->head; e; e = e->next) {
        struct TOPO_GROUP_NODE* node = (void*)e;
        if (topo_node_best_path(node) && remote_allowed(inst, group->group_id, node->ed25519))
            sent += chat_mp3_send(inst, CHAT_VIDEO_REMOTE, key, node->ed25519, payload, size) == 1;
    }
    DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "Video remote: notified group=%.12s devices=%d", group->channel_id, sent);
    return sent;
}

static void receive_routed(struct ETCP_CONN* conn, struct ll_entry* entry) {
    struct UTUN_INSTANCE* inst = conn ? conn->instance : NULL;
    const uint8_t* p = entry ? entry->dgram : NULL;
    if (inst && p && entry->len > ROUTER_SVC_PAYLOAD_OFF && entry->len <= ROUTER_SVC_PAYLOAD_OFF + CHAT_MP3_MAX_PAYLOAD
        && (p[ROUTER_SVC_FLAGS_OFF] & (ROUTER_FLAG_SIGNED | ROUTER_FLAG_ENCRYPTED)) == (ROUTER_FLAG_SIGNED | ROUTER_FLAG_ENCRYPTED)) {
        uint64_t group;
        memcpy(&group, p + ROUTER_SVC_GROUP_OFF, 8);
        const uint8_t* key = topo_group_wire_id(topo_groups_find(inst->topo_groups, group));
        const uint8_t* peer = p + ROUTER_SVC_SRC_ED_OFF;
        enum chat_mp3_lane lane = p[0] == ETCP_RT_ID_VIDEO_REMOTE ? CHAT_VIDEO_REMOTE :
                                 p[0] == ETCP_RT_ID_MP3_REMOTE ? CHAT_MP3_REMOTE :
                                 p[0] == ETCP_RT_ID_MP3_AUDIO ? CHAT_MP3_AUDIO : CHAT_MP3_CONTROL;
        if (key && (lane >= CHAT_MP3_REMOTE ? remote_allowed : member_allowed)(inst, group, peer))
            mp3_event(inst, lane, key, peer, p + ROUTER_SVC_PAYLOAD_OFF, entry->len - ROUTER_SVC_PAYLOAD_OFF);
        else DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "Player network: routed packet rejected lane=%d group=%llx", lane, (unsigned long long)group);
    } else DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "Player network: invalid routed packet bytes=%u", entry ? entry->len : 0);
    if (entry) { queue_dgram_free(entry); queue_entry_free(entry); }
}

int chat_mp3_send(struct UTUN_INSTANCE* inst, enum chat_mp3_lane lane, const uint8_t group_key[32], const uint8_t peer[32],
                  const uint8_t* payload, size_t size) {
    if (!inst || !peer || !payload || !size || size > CHAT_MP3_MAX_PAYLOAD || lane < CHAT_MP3_CONTROL || lane > CHAT_VIDEO_REMOTE) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "Player network: invalid send lane=%d bytes=%zu", lane, size); return -1;
    }
    const uint8_t svc = mp3_svc[lane];
    struct TOPO_GROUP* group;
    if (lane == CHAT_MP3_REMOTE && !group_key) {
        uint64_t index = 0;
        if (!dm_route_group_key(inst, peer, 0, &index, svc)) return 0;
        group = topo_groups_find(inst->topo_groups, index);
    } else group = group_key ? topo_groups_find_wire(inst->topo_groups, group_key) : NULL;
    if (!group || group->group_type != TOPO_GROUP_TYPE_CHAT || !(lane >= CHAT_MP3_REMOTE ? remote_allowed : member_allowed)(inst, group->group_id, peer)) {
        DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "Player network: no permitted route lane=%d group=%s", lane, group ? group->channel_id : "-");
        return -1;
    }
    struct TOPO_GROUP_NODE* node = topo_node_find_by_ed(group, peer);
    if (!node || !topo_node_best_path(node)) return 0;
    struct ETCP_ROUTER_CONN* route = etcp_router_conn_get_key(inst, group->group_id, peer, svc);
    if (!route || !etcp_router_conn_send_q_has_room(route)) return 0;
    struct ll_entry* entry = ll_alloc_lldgram((uint16_t)(size + 1));
    if (!entry) { DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "Player network: TX allocation failed bytes=%zu", size); return -1; }
    entry->len = (uint16_t)(size + 1); entry->dgram[0] = svc; memcpy(entry->dgram + 1, payload, size);
    if (!etcp_route_send_key(inst, group->group_id, peer, entry, 0, ROUTE_CRYPTO_SIGN | ROUTE_CRYPTO_ENCRYPT)) return 1;
    DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "Player network: router send rejected lane=%d group=%s", lane, group->channel_id);
    return 0;
}

int chat_mp3_init(struct UTUN_INSTANCE* inst) {
    for (int lane = CHAT_MP3_CONTROL; lane <= CHAT_VIDEO_REMOTE; ++lane) {
        const uint8_t svc = mp3_svc[lane];
        if (etcp_router_bind(inst, svc, receive_routed) < 0 ||
            etcp_router_require_crypto(inst, svc, ROUTE_CRYPTO_SIGN | ROUTE_CRYPTO_ENCRYPT) ||
            etcp_router_set_authorize(inst, svc, lane >= CHAT_MP3_REMOTE ? remote_allowed : member_allowed)) {
            DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "Player network: bind failed lane=%d", lane); return -1;
        }
    }
    return 0;
}

void chat_mp3_destroy(struct UTUN_INSTANCE* inst) {
    for (int lane = CHAT_MP3_CONTROL; lane <= CHAT_VIDEO_REMOTE; ++lane)
        if (inst->router_bindings.callbacks[mp3_svc[lane]] == receive_routed) etcp_router_unbind(inst, mp3_svc[lane]);
}
