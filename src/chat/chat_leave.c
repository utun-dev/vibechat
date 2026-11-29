#include <string.h>
#include <openssl/crypto.h>
#include <openssl/rand.h>

#include "chat_leave.h"
#include "chat_admin_sync.h"
#include "chat_channel.h"
#include "chat_event.h"
#include "chat_log.h"
#include "chat_sync.h"
#include "group_policy.h"
#include "merkle_sync.h"
#include "../group/admin_state.h"
#include "../ntp_time.h"
#include "../routing_layer/topo_group.h"
#include "../routing_layer/topo_node_sqlite.h"
#include "../transport_layer/etcp.h"
#include "../transport_layer/etcp_api.h"
#include "../transport_layer/node_conn_direct.h"
#include "../utun_instance.h"
#include "../../lib/db_async.h"
#include "../../lib/mem.h"

enum { LEAVE_RETRY_TB = 150000, LEAVE_REPLY_TB = 50000, LEAVE_DIAL_LIMIT = 3 };
enum leave_operation { LEAVE_QUEUE, LEAVE_RECEIVE, LEAVE_CONFIRM, LEAVE_LIST };

struct leave_pending {
    struct leave_pending* next;
    struct topo_connect_peer* peers;
    size_t count;
    uint8_t group[32], wire[ADMIN_LEAVE_WIRE_SIZE];
};

struct leave_link {
    struct leave_link* next;
    struct NODE_CONN_DIRECT* handle;
    struct UTUN_INSTANCE* inst;
    void* timer; /* Только удержание обратного ETCP после ACK. */
    uint8_t group[32], peer[32], wire[ADMIN_LEAVE_WIRE_SIZE];
};

struct chat_leave {
    struct UTUN_INSTANCE* inst;
    struct leave_link* links;
    uint64_t generation;
    void* timer;
    unsigned round;
    int reading, dirty;
};

struct leave_job {
    struct UTUN_INSTANCE* inst; /* Только uasync callbacks. */
    uint64_t generation, group_generation, timestamp;
    enum leave_operation op;
    char channel[65];
    uint8_t group[32], self[32], seed[32], peer[32], wire[ADMIN_LEAVE_WIRE_SIZE];
    struct group_policy_cache* snapshot;
    struct leave_pending* pending;
    struct NODE_CONN_DIRECT* reply;
    int changed, found, preserve_archive;
};

static void leave_event(struct UTUN_INSTANCE* inst, const uint8_t group[32], enum chat_leave_status status) {
    uint8_t event[33];
    memcpy(event, group, 32);
    event[32] = (uint8_t)status;
    chat_event_post(inst, CHAT_EVT_GROUP_LEAVE, event, sizeof(event));
}

static int leave_send(struct ETCP_CONN* conn, const uint8_t group[32], uint8_t type, const uint8_t* wire, size_t size) {
    if (!conn || !conn->initialized || !conn->links_up || conn->close_requested) return -1;
    struct ll_entry* entry = ll_alloc_lldgram(CHAT_SYNC_GROUP_SIZE + size);
    if (!entry) { DEBUG_ERROR(DEBUG_CATEGORY_GROUP, "self-leave packet allocation failed type=%u", type); return -1; }
    entry->dgram[0] = ETCP_ID_CHAT_SYNC;
    entry->dgram[CHAT_SYNC_TYPE_OFF] = type;
    memcpy(entry->dgram + CHAT_SYNC_SCOPE_OFF, group, 32);
    memcpy(entry->dgram + CHAT_SYNC_GROUP_SIZE, wire, size);
    entry->len = CHAT_SYNC_GROUP_SIZE + size;
    uint64_t peer = conn->peer_node_id;
    int rc = etcp_send(conn, entry);
    if (rc) { queue_dgram_free(entry); queue_entry_free(entry); }
    DEBUG_DEBUG(DEBUG_CATEGORY_GROUP, "self-leave send group=%s peer=%016llx type=%u rc=%d",
        sc_public_key_hex(group, (char[65]){0}), (unsigned long long)peer, type, rc);
    return rc;
}

static void leave_link_free(struct leave_link* link) {
    struct leave_link** slot = &link->inst->chat_leave->links;
    while (*slot != link) slot = &(*slot)->next;
    *slot = link->next;
    if (link->timer) uasync_cancel_timeout(link->inst->ua, link->timer);
    node_conn_direct_close(link->handle);
    u_free(link);
}

static void leave_reply_expire(void* arg) {
    struct leave_link* link = arg;
    link->timer = NULL;
    leave_link_free(link);
}

static void leave_link_event(struct NODE_CONN_DIRECT* handle, enum ncd_event event, void* arg) {
    struct leave_link* link = arg;
    if (event == NCD_EVENT_CLOSED || event == NCD_EVENT_TIMEOUT) { leave_link_free(link); return; }
    if (event != NCD_EVENT_UP) return;
    struct ETCP_CONN* conn = node_conn_direct_get_conn(handle);
    if (conn && !memcmp(conn->peer_ed25519_pubkey, link->peer, 32))
        leave_send(conn, link->group, CS_MSG_SELF_LEAVE, link->wire, sizeof(link->wire));
}

static void leave_answer(struct leave_job* job) {
    struct ETCP_CONN* conn = node_conn_direct_get_conn(job->reply);
    if (!conn || memcmp(conn->peer_ed25519_pubkey, job->peer, 32)) {
        DEBUG_WARN(DEBUG_CATEGORY_GROUP, "self-leave ACK transport lost ch=%s", job->channel);
        return;
    }
    const uint8_t* signature = job->wire + ADMIN_LEAVE_WIRE_SIZE - ADMIN_LOG_SIGNATURE_SIZE;
    if (leave_send(conn, job->group, CS_MSG_SELF_LEAVE_ACK, signature, ADMIN_LOG_SIGNATURE_SIZE)) return;
    struct leave_link* link = u_calloc(1, sizeof(*link));
    if (!link) { DEBUG_ERROR(DEBUG_CATEGORY_GROUP, "self-leave ACK retention allocation failed ch=%s", job->channel); return; }
    link->inst = job->inst;
    link->timer = uasync_set_timeout(job->inst->ua, LEAVE_REPLY_TB, link, leave_reply_expire, "leave_ack");
    if (!link->timer) { DEBUG_ERROR(DEBUG_CATEGORY_GROUP, "self-leave ACK timer allocation failed ch=%s", job->channel); u_free(link); return; }
    link->handle = job->reply;
    job->reply = NULL;
    link->next = job->inst->chat_leave->links;
    job->inst->chat_leave->links = link;
}

static void leave_schedule(struct chat_leave* leave, unsigned delay);

static int leave_bind(sqlite3_stmt* stmt, const uint8_t group[32], int rc) {
    return rc ? rc : sqlite3_bind_blob(stmt, 1, group, 32, SQLITE_STATIC);
}

static int leave_finish_sql(sqlite3_stmt* stmt, int rc) {
    int final = sqlite3_finalize(stmt);
    return rc != SQLITE_OK && rc != SQLITE_DONE ? rc : final;
}

static int leave_read(sqlite3* db, const uint8_t group[32], uint8_t episode[64], uint8_t wire[ADMIN_LEAVE_WIRE_SIZE], int* found) {
    sqlite3_stmt* stmt = NULL;
    int rc = sqlite3_prepare_v2(db, "SELECT episode,wire FROM group_leave_outbox WHERE group_id=?1", -1, &stmt, NULL);
    rc = leave_bind(stmt, group, rc);
    if (!rc) rc = sqlite3_step(stmt);
    *found = rc == SQLITE_ROW;
    if (*found) {
        const void *join = sqlite3_column_blob(stmt, 0), *message = sqlite3_column_blob(stmt, 1);
        if (!join || !message || sqlite3_column_bytes(stmt, 0) != 64 || sqlite3_column_bytes(stmt, 1) != ADMIN_LEAVE_WIRE_SIZE) rc = SQLITE_CORRUPT;
        else { memcpy(episode, join, 64); memcpy(wire, message, ADMIN_LEAVE_WIRE_SIZE); rc = SQLITE_OK; }
    }
    return leave_finish_sql(stmt, rc);
}

static int leave_stage(sqlite3* db, struct leave_job* job) {
    struct admin_member_state self;
    int rc = admin_state_member(db, job->group, job->self, &self);
    uint8_t episode[64];
    int found = 0;
    if (!rc) rc = leave_read(db, job->group, episode, job->wire, &found);
    if (rc || (found && !memcmp(episode, self.join, 64))) return rc;
    rc = admin_state_leave_sign(db, job->group, job->self, job->seed, job->timestamp, job->wire);
    if (rc) return rc;
    sqlite3_stmt* stmt = NULL;
    rc = sqlite3_prepare_v2(db, "INSERT INTO group_leave_outbox VALUES(?1,?2,?3) ON CONFLICT(group_id) DO UPDATE"
        " SET episode=excluded.episode,wire=excluded.wire", -1, &stmt, NULL);
    rc = leave_bind(stmt, job->group, rc);
    if (!rc) rc = sqlite3_bind_blob(stmt, 2, self.join, 64, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_blob(stmt, 3, job->wire, sizeof(job->wire), SQLITE_STATIC);
    if (!rc) rc = sqlite3_step(stmt);
    return leave_finish_sql(stmt, rc);
}

static int leave_confirm(sqlite3* db, struct leave_job* job) {
    uint8_t episode[64], wire[ADMIN_LEAVE_WIRE_SIZE];
    int rc = leave_read(db, job->group, episode, wire, &job->found);
    if (rc || !job->found) return rc;
    job->found = !memcmp(job->wire, wire + sizeof(wire) - ADMIN_LOG_SIGNATURE_SIZE, ADMIN_LOG_SIGNATURE_SIZE);
    if (!job->found) return SQLITE_OK;
    struct admin_member_state self;
    rc = admin_state_member(db, job->group, job->self, &self);
    if (!rc && (job->preserve_archive || memcmp(episode, self.join, 64))) job->found = 0;
    if (!rc && job->found && self.active)
        rc = admin_state_leave_write(db, job->group, job->self, job->self, job->seed, job->timestamp, wire, &job->changed);
    if (rc) return rc;
    sqlite3_stmt* stmt = NULL;
    rc = sqlite3_prepare_v2(db, "DELETE FROM group_leave_outbox WHERE group_id=?1", -1, &stmt, NULL);
    rc = leave_bind(stmt, job->group, rc);
    if (!rc) rc = sqlite3_step(stmt);
    return leave_finish_sql(stmt, rc);
}

static int leave_list(sqlite3* db, struct leave_job* job) {
    sqlite3_stmt* stmt = NULL;
    int rc = sqlite3_prepare_v2(db, "SELECT group_id,wire FROM group_leave_outbox", -1, &stmt, NULL);
    struct leave_pending** tail = &job->pending;
    if (!rc) while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        const void *group = sqlite3_column_blob(stmt, 0), *wire = sqlite3_column_blob(stmt, 1);
        if (!group || !wire || sqlite3_column_bytes(stmt, 0) != 32 || sqlite3_column_bytes(stmt, 1) != ADMIN_LEAVE_WIRE_SIZE) {
            rc = SQLITE_CORRUPT; break;
        }
        struct leave_pending* pending = u_calloc(1, sizeof(*pending));
        if (!pending) { rc = SQLITE_NOMEM; break; }
        *tail = pending;
        tail = &pending->next;
        memcpy(pending->group, group, 32);
        memcpy(pending->wire, wire, sizeof(pending->wire));
        char channel[65];
        int result = topo_node_sqlite_get_connect_peers(db, sc_public_key_hex(pending->group, channel), &pending->peers, &pending->count);
        if (result) { rc = -result; break; }
    }
    return leave_finish_sql(stmt, rc);
}

static int leave_work(sqlite3* db, void* data) {
    struct leave_job* job = data;
    if (job->op == LEAVE_LIST) return leave_list(db, job);
    if (job->op == LEAVE_QUEUE) return leave_stage(db, job);
    struct admin_member_state witness;
    int rc = admin_state_member(db, job->group, job->op == LEAVE_RECEIVE ? job->self : job->peer, &witness);
    if (!rc && (!witness.active || witness.banned)) rc = SQLITE_AUTH;
    if (!rc && job->op == LEAVE_RECEIVE) rc = admin_state_leave_write(db, job->group, job->peer, job->self,
        job->seed, job->timestamp, job->wire, &job->changed);
    if (!rc && job->op == LEAVE_RECEIVE && job->changed) rc = -chat_log_apply_admin(db, job->channel, NULL);
    if (!rc && job->op == LEAVE_CONFIRM) rc = leave_confirm(db, job);
    if (!rc && job->changed) rc = group_policy_snapshot_read(db, job->channel, &job->snapshot);
    return rc;
}

static struct TOPO_GROUP* leave_group(const struct leave_job* job) {
    struct UTUN_INSTANCE* inst = job->inst;
    struct TOPO_GROUP* group = topo_groups_find_wire(inst->topo_groups, job->group);
    return group && !group->stopping && group->generation == job->group_generation ? group : NULL;
}

static int leave_guard(void* data) {
    struct leave_job* job = data;
    struct chat_leave* leave = job->inst->chat_leave;
    if (!leave || leave->generation != job->generation || job->inst->destroying) return 0;
    if (job->op == LEAVE_LIST) return 1;
    struct TOPO_GROUP* group = leave_group(job);
    if (!group) return 0;
    if (job->op == LEAVE_CONFIRM) {
        job->preserve_archive = chat_sync_join_admin_pending(job->inst, job->channel);
        return 1;
    }
    return topo_group_chat_key_allowed(job->inst, group->group_id, job->self);
}

static void leave_deliver(struct chat_leave* leave, const struct leave_pending* pending) {
    struct UTUN_INSTANCE* inst = leave->inst;
    unsigned sent = 0, dialing = 0;
    for (size_t i = 0; i < pending->count; i++) {
        const struct topo_connect_peer* peer = &pending->peers[(leave->round + i) % pending->count];
        if (peer->node_id == inst->node_id) continue;
        uint8_t x[32];
        if (sc_identity_public_x("self-leave peer", peer->ed, x) != SC_OK) continue;
        char channel[65];
        if (!group_policy_member_key_allowed(inst, sc_public_key_hex(pending->group, channel), x, peer->ed, 0)) continue;
        struct ETCP_CONN* conn = instance_find_conn_by_key(inst, x);
        int connected = conn && conn->initialized && conn->links_up && !conn->close_requested && !memcmp(conn->peer_ed25519_pubkey, peer->ed, 32);
        if ((connected ? sent : dialing) == LEAVE_DIAL_LIMIT) continue;
        struct leave_link* link = u_calloc(1, sizeof(*link));
        if (!link) { DEBUG_ERROR(DEBUG_CATEGORY_GROUP, "self-leave link allocation failed"); break; }
        link->inst = inst;
        memcpy(link->peer, peer->ed, 32);
        memcpy(link->group, pending->group, 32);
        memcpy(link->wire, pending->wire, sizeof(link->wire));
        int rc = connected ? node_conn_direct_hold(conn, &link->handle) :
            node_conn_direct_open_key(inst, peer->node_id, x, leave_link_event, link, &link->handle, NULL);
        if (connected ? rc != 0 : rc == NCD_ERR) {
            DEBUG_WARN(DEBUG_CATEGORY_GROUP, "self-leave could not dial peer=%016llx", (unsigned long long)peer->node_id);
            u_free(link);
            continue;
        }
        link->next = leave->links;
        leave->links = link;
        if (connected) {
            leave_send(conn, pending->group, CS_MSG_SELF_LEAVE, pending->wire, sizeof(pending->wire)); sent++;
        } else dialing++;
    }
    DEBUG_DEBUG(DEBUG_CATEGORY_GROUP, "self-leave delivery group=%s candidates=%zu sent=%u dialing=%u round=%u",
        sc_public_key_hex(pending->group, (char[65]){0}), pending->count, sent, dialing, leave->round);
}

static void leave_done(void* data, const struct db_async_result* result) {
    struct leave_job* job = data;
    struct UTUN_INSTANCE* inst = job->inst;
    struct chat_leave* leave = inst->chat_leave;
    if (!leave || leave->generation != job->generation || inst->destroying) return;
    if (result->status) DEBUG_WARN(DEBUG_CATEGORY_GROUP, "self-leave operation=%u group=%s status=%d rc=%d %s",
        job->op, job->channel, result->status, result->sqlite_code, result->message);
    if (job->op == LEAVE_LIST) {
        leave->reading = 0;
        int dirty = leave->dirty;
        leave->dirty = 0;
        if (!result->status) for (const struct leave_pending* pending = job->pending; pending; pending = pending->next)
            leave_deliver(leave, pending);
        leave->round++;
        if (dirty || result->status || job->pending) leave_schedule(leave, dirty ? 1 : LEAVE_RETRY_TB);
        return;
    }
    struct TOPO_GROUP* group = leave_group(job);
    if (job->op == LEAVE_QUEUE) {
        if (!result->status && group) {
            DEBUG_INFO(DEBUG_CATEGORY_GROUP, "self-leave queued ch=%s", job->channel);
            leave_schedule(leave, 1);
        }
        leave_event(inst, job->group, result->status || !group ? CHAT_LEAVE_ERROR : CHAT_LEAVE_PENDING);
        return;
    }
    if (result->status || !group) return;
    if (job->op == LEAVE_RECEIVE && topo_group_chat_key_allowed(inst, group->group_id, job->self)) {
        DEBUG_INFO(DEBUG_CATEGORY_GROUP, "self-leave stored ch=%s peer=%s duplicate=%d", job->channel,
            sc_public_key_hex(job->peer, (char[65]){0}), !job->changed);
        leave_answer(job);
    }
    if (job->changed) {
        /* Оповестить оставшихся пиров, затем закрыть маршруты исключённого узла. */
        if (job->op == LEAVE_RECEIVE) chat_admin_sync_changed(inst, group->group_id);
        group_policy_snapshot_publish(inst, job->snapshot);
        job->snapshot = NULL;
        if (job->op == LEAVE_RECEIVE) chat_log_publish(inst, job->channel);
        topo_group_revalidate_members(group);
        merkle_sync_revalidate_peers(inst, MT_DATA_MEMBERS, job->channel);
        merkle_sync_revalidate_peers(inst, MT_DATA_MEMBER_ADMIN, job->channel);
    }
    if (job->op == LEAVE_CONFIRM && job->found) {
        DEBUG_INFO(DEBUG_CATEGORY_GROUP, "self-leave confirmed ch=%s peer=%s changed=%d", job->channel,
            sc_public_key_hex(job->peer, (char[65]){0}), job->changed);
        leave_event(inst, job->group, CHAT_LEAVE_CONFIRMED);
    }
}

static void leave_cleanup(void* data) {
    struct leave_job* job = data;
    group_policy_snapshot_free(job->snapshot);
    node_conn_direct_close(job->reply);
    while (job->pending) {
        struct leave_pending* pending = job->pending;
        job->pending = pending->next;
        u_free(pending->peers);
        u_free(pending);
    }
    OPENSSL_cleanse(job->seed, sizeof(job->seed));
    u_free(job);
}

static struct leave_job* leave_new(struct chat_leave* leave, enum leave_operation op, struct TOPO_GROUP* group) {
    struct leave_job* job = u_calloc(1, sizeof(*job));
    if (!job) { DEBUG_ERROR(DEBUG_CATEGORY_GROUP, "self-leave job allocation failed operation=%u", op); return NULL; }
    job->inst = leave->inst;
    job->generation = leave->generation;
    job->op = op;
    if (group) {
        job->group_generation = group->generation;
        job->timestamp = ntp_time_get_us(leave->inst);
        strcpy(job->channel, group->channel_id);
        memcpy(job->group, topo_group_wire_id(group), 32);
        memcpy(job->self, leave->inst->my_ed25519_pubkey, 32);
        memcpy(job->seed, leave->inst->my_ed25519_privkey, 32);
    }
    return job;
}

static void leave_submit(struct leave_job* job) {
    struct UTUN_INSTANCE* inst = job->inst;
    int read = job->op == LEAVE_LIST;
    if (db_async_can_write(inst->db_worker)) {
        db_async_run(inst->db_worker, &(struct db_async_task){.name="self-leave", .mode=read ? DB_ASYNC_READ : DB_ASYNC_WRITE,
            .guard=leave_guard,.work=leave_work,.done=leave_done,.cleanup=leave_cleanup,.data=job});
        return;
    }
    sqlite3* db = inst->topo_sqlite_db;
    int rc = db && sqlite3_get_autocommit(db) && leave_guard(job) ? sqlite3_exec(db, read ? "BEGIN" : "BEGIN IMMEDIATE", NULL, NULL, NULL) : SQLITE_MISUSE;
    if (!rc) {
        rc = leave_work(db, job);
        if (!rc) rc = sqlite3_exec(db, "COMMIT", NULL, NULL, NULL);
        if (rc && !sqlite3_get_autocommit(db) && sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL)) {
            DEBUG_ERROR(DEBUG_CATEGORY_GROUP, "self-leave rollback failed ch=%s rc=%d", job->channel, rc);
            utun_instance_stop(inst);
        }
    }
    leave_done(job, &(struct db_async_result){.status=rc ? DB_ASYNC_SQL : DB_ASYNC_OK,.sqlite_code=rc});
    leave_cleanup(job);
}

static void leave_retry(void* arg) {
    struct chat_leave* leave = arg;
    leave->timer = NULL;
    struct leave_link* link = leave->links;
    while (link) {
        struct leave_link* next = link->next;
        if (!link->timer) leave_link_free(link);
        link = next;
    }
    struct leave_job* job = leave_new(leave, LEAVE_LIST, NULL);
    if (!job) { leave_schedule(leave, LEAVE_RETRY_TB); return; }
    leave->reading = 1;
    leave_submit(job);
}

static void leave_schedule(struct chat_leave* leave, unsigned delay) {
    if (leave->reading) { leave->dirty = 1; return; }
    if (leave->timer) uasync_cancel_timeout(leave->inst->ua, leave->timer);
    leave->timer = uasync_set_timeout(leave->inst->ua, delay, leave, leave_retry, "self_leave");
    if (!leave->timer) DEBUG_ERROR(DEBUG_CATEGORY_GROUP, "self-leave retry timer allocation failed");
}

int chat_leave_init(struct UTUN_INSTANCE* inst) {
    struct chat_leave* leave = u_calloc(1, sizeof(*leave));
    if (!leave || RAND_bytes((uint8_t*)&leave->generation, sizeof(leave->generation)) != 1 || !leave->generation) {
        DEBUG_ERROR(DEBUG_CATEGORY_GROUP, "self-leave service registration failed"); u_free(leave); return -1;
    }
    leave->inst = inst;
    inst->chat_leave = leave;
    leave_schedule(leave, 1);
    return 0;
}

void chat_leave_destroy(struct UTUN_INSTANCE* inst) {
    struct chat_leave* leave = inst->chat_leave;
    if (!leave) return;
    if (leave->timer) uasync_cancel_timeout(inst->ua, leave->timer);
    while (leave->links) leave_link_free(leave->links);
    inst->chat_leave = NULL;
    u_free(leave);
}

void chat_leave_submit(struct UTUN_INSTANCE* inst, const char* channel) {
    uint8_t group_ed[32];
    if (!inst || !chat_channel_valid(channel) || sc_hex_to_binary(channel, group_ed, sizeof(group_ed))) {
        DEBUG_WARN(DEBUG_CATEGORY_GROUP, "self-leave request has invalid channel"); return;
    }
    struct TOPO_GROUP* group = topo_groups_find_wire(inst->topo_groups, group_ed);
    if (!inst->chat_leave || !group || group->stopping || group->group_type != TOPO_GROUP_TYPE_CHAT) {
        DEBUG_WARN(DEBUG_CATEGORY_GROUP, "self-leave group unavailable ch=%s", channel);
        leave_event(inst, group_ed, CHAT_LEAVE_ERROR);
        return;
    }
    struct leave_job* job = leave_new(inst->chat_leave, LEAVE_QUEUE, group);
    if (job) leave_submit(job);
    else leave_event(inst, group_ed, CHAT_LEAVE_ERROR);
}

void chat_leave_trampoline(void* arg) {
    struct chat_leave_request* request = arg;
    if (!request) return;
    chat_leave_submit(request->inst, request->channel);
    u_free(request);
}

void chat_leave_receive(struct ETCP_CONN* conn, const uint8_t key[32], uint8_t type, const uint8_t* wire, size_t size) {
    struct UTUN_INSTANCE* inst = conn->instance;
    struct TOPO_GROUP* group = topo_groups_find_wire(inst->topo_groups, key);
    int request = type == CS_MSG_SELF_LEAVE;
    if (!inst->chat_leave || !group || group->stopping || group->group_type != TOPO_GROUP_TYPE_CHAT ||
        size != (request ? ADMIN_LEAVE_WIRE_SIZE : ADMIN_LOG_SIGNATURE_SIZE) ||
        !memcmp(inst->my_ed25519_pubkey, conn->peer_ed25519_pubkey, 32)) {
        DEBUG_WARN(DEBUG_CATEGORY_GROUP, "self-leave frame rejected group=%s peer=%016llx type=%u size=%zu",
            sc_public_key_hex(key, (char[65]){0}), (unsigned long long)conn->peer_node_id, type, size);
        return;
    }
    struct leave_job* job = leave_new(inst->chat_leave, request ? LEAVE_RECEIVE : LEAVE_CONFIRM, group);
    if (!job) return;
    memcpy(job->peer, conn->peer_ed25519_pubkey, 32);
    memcpy(job->wire, wire, size);
    if (request && node_conn_direct_hold(conn, &job->reply)) { leave_cleanup(job); return; }
    leave_submit(job);
}
