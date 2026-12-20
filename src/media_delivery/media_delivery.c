#include "media_trace.h"
#include "media_plan.h"
#include "media_probe.h"
#include "media_delivery.h"
#include "../db_schema.h"
#include "media_delivery_proto.h"
#include "../attachments/store.h"
#include "../attachments/manifest.h"
#include "../attachments/service.h"
#include "../media_async/media_async.h"
#include "media_download.h"
#include "media_index.h"
#include "../../lib/file_io.h"
#include "../utun_instance.h"
#include "../ntp_time.h"
#include "../broadcast.h"
#include "../routing_layer/etcp_router.h"
#include "../routing_layer/route_crypto.h"
#include "../routing_layer/topo_group.h"
#include "../routing_layer/topo_node.h"
#include "../routing_layer/topo_node_sqlite.h"
#include "../routing_layer/conn_mgr.h"
#include "../transport_layer/etcp_api.h"
#include "../transport_layer/etcp.h"
#include "../transport_layer/secure_channel.h"
#include "../chat/member_sync.h"
#include "../chat/group_policy.h"
#include "../chat/chat_core.h"
#include "../../lib/db_async.h"
#include "../lib/debug_config.h"
#include "../lib/json_flat.h"
#include "../lib/mem.h"
#include "../lib/u_async.h"
#include "../lib/sqlite3.h"
#include <string.h>
#include <stdlib.h>
#include <time.h>
#include <errno.h>
#include <openssl/crypto.h>
#include "../lib/platform_compat.h"

#define MD_ID "media_delivery"

/* ── forward decls ── */

static void md_block_wake(struct media_block_source* source, struct stream_ctx* executing);
static void md_etcp_recv(struct ETCP_CONN* conn, struct ll_entry* entry);
static void md_on_conn_status(struct ETCP_CONN* conn, int status, void* arg);
static void md_on_props_changed(const uint8_t ed[32], const char* channel_id, enum member_change change, void* arg);
static void md_super_connect(struct media_delivery_ctx* md, const uint8_t ed[32], uint64_t group_id);
static void md_repl_pump(void* arg);
static void md_repl_watchdog(void* arg);
static void md_repl_notify(struct media_delivery_ctx* md, uint64_t group_id);
static int md_group_role(struct media_delivery_ctx* md, uint64_t group_id, const uint8_t ed[32]);
static int md_collect_supernodes(struct UTUN_INSTANCE* inst, uint64_t group_id, uint8_t supers[10][32]);
static int md_repl_request_submit(struct media_super_peer* peer);
static int md_repl_page_submit(struct media_super_peer* peer);
static int md_repl_cursor_read(sqlite3* db, const char* channel, const uint8_t remote[32], struct media_pkt_sync_req* request);
static uint64_t md_read_le(const void* ptr, unsigned bytes);
static void md_write_le(void* ptr, uint64_t value, unsigned bytes);
static void md_super_conn_cb(struct CONN_MGR_HANDLE* h, const uint8_t ed[32], uint64_t group_id,
                             enum conn_mgr_event event, void* arg);

/* ── helpers ── */

static const char* md_subcmd_name(uint8_t sc) {
    switch (sc) {
    case MEDIA_SUBCMD_SERVE_REG:      return "SERVE_REG";
    case MEDIA_SUBCMD_SERVE_ACK:      return "SERVE_ACK";
    case MEDIA_SUBCMD_SERVE_LEAVE:    return "SERVE_LEAVE";
    case MEDIA_SUBCMD_QUERY:          return "QUERY";
    case MEDIA_SUBCMD_QUERY_RESP:     return "QUERY_RESP";
    case MEDIA_SUBCMD_SEED_PREPARE: return "SEED_PREPARE";
    case MEDIA_SUBCMD_SEED_READY: return "SEED_READY";
    case MEDIA_SUBCMD_SEED_COMMIT: return "SEED_COMMIT";
    case MEDIA_SUBCMD_SEED_HELP: return "SEED_HELP";
    case MEDIA_SUBCMD_SEED_CHILD: return "SEED_CHILD";
    case MEDIA_SUBCMD_PATH_ALERT: return "PATH_ALERT";
    case MEDIA_SUBCMD_PATH_QUERY: return "PATH_QUERY";
    case MEDIA_SUBCMD_PATH_STATE: return "PATH_STATE";
    case MEDIA_SUBCMD_PATH_GUIDE: return "PATH_GUIDE";
    case MEDIA_SUBCMD_BRANCH: return "MEDIA_BRANCH";
    case MEDIA_SUBCMD_PLAN: return "MEDIA_PLAN";
    case MEDIA_SUBCMD_PLAN_STATUS: return "MEDIA_PLAN_STATUS";
    case MEDIA_SUBCMD_STATUS: return "MEDIA_STATUS";
    case MEDIA_SUBCMD_LANE_STORED: return "LANE_STORED";
    case MEDIA_SUBCMD_SOURCES: return "SOURCES";
    case MEDIA_SUBCMD_DISCOVERY_OFFER: return "DISCOVERY_OFFER";
    case MEDIA_SUBCMD_HAVE_BLOCK:     return "HAVE_BLOCK";
    case MEDIA_SUBCMD_HAVE_BLOCK_ACK: return "HAVE_BLOCK_ACK";
    case MEDIA_SUBCMD_SYNC_REQ:       return "SYNC_REQ";
    case MEDIA_SUBCMD_SYNC_RESP:      return "SYNC_RESP";
    case MEDIA_SUBCMD_RESERVE:        return "RESERVE";
    case MEDIA_SUBCMD_GRANTED:        return "GRANTED";
    case MEDIA_SUBCMD_RELEASE:        return "RELEASE";
    case MEDIA_SUBCMD_BLOCK_REQ:      return "BLOCK_REQ";
    case MEDIA_SUBCMD_BLOCK_CHUNK:    return "BLOCK_CHUNK";
    case MEDIA_SUBCMD_BLOCK_DONE:     return "BLOCK_DONE";
    case MEDIA_SUBCMD_CANCEL:         return "CANCEL";
    case MEDIA_SUBCMD_CHANGED:        return "CHANGED";
    case MEDIA_SUBCMD_BLOCK_PROCESSING: return "BLOCK_PROCESSING";
    case MEDIA_SUBCMD_BLOCK_RELAY_FULL: return "BLOCK_RELAY_FULL";
    case MEDIA_SUBCMD_SLOT_READY:    return "SLOT_READY";
    case MEDIA_SUBCMD_BLOCK_BAD:     return "BLOCK_BAD";
    default:                          return "???";
    }
}

/* Все новые SQL-пути проверяют и завершение statement: ошибка finalize не является успехом. */
static int md_sql_result(sqlite3* db, sqlite3_stmt* st, int rc, const char* phase) {
    int final_rc = sqlite3_finalize(st);
    if (rc == SQLITE_DONE && final_rc == SQLITE_OK) return 0;
    DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "%s: SQL phase=%s rc=%d finalize=%d error=%s",
                MD_ID, phase, rc, final_rc, sqlite3_errmsg(db));
    return rc != SQLITE_DONE && rc != SQLITE_OK ? rc : final_rc != SQLITE_OK ? final_rc : SQLITE_ERROR;
}
static int md_sql_finish(sqlite3* db, sqlite3_stmt* st, int rc, const char* phase) {
    return md_sql_result(db, st, rc, phase) ? -1 : 0;
}

static int md_sql_exec(sqlite3* db, const char* sql) {
    int rc = sqlite3_exec(db, sql, NULL, NULL, NULL);
    if (rc == SQLITE_OK) return 0;
    DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "%s: SQL rc=%d command=%s error=%s", MD_ID, rc, sql, sqlite3_errmsg(db));
    return -1;
}

/* Чужая транзакция не даёт гарантии commit; её владелец должен завершить работу до репликации. */
static int md_sql_begin(sqlite3* db, const char* sql) {
    if (!db || !sqlite3_get_autocommit(db)) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "%s: cannot own transaction db=%p", MD_ID, (void*)db); return -1;
    }
    return md_sql_exec(db, sql);
}

/* SQLite может сама откатить транзакцию при отказе commit/IO; чужую или уже завершённую не трогаем. */
static void md_sql_rollback(sqlite3* db) {
    if (!sqlite3_get_autocommit(db)) md_sql_exec(db, "ROLLBACK");
}

/* ID посредника не подписывается. Все прочие поля wire фиксированы и имеют LE-порядок. */
static const uint8_t* md_group_key(struct UTUN_INSTANCE* inst, uint64_t group) {
    return topo_group_wire_id(inst->topo_groups ? topo_groups_find(inst->topo_groups, group) : NULL);
}
static int md_holder_body(const uint8_t group_ed[32], const struct media_pkt_sync_entry* row, uint8_t body[sizeof(*row)]) {
    static const char domain[] = "utun-media-holder-v3";
    size_t fields = offsetof(struct media_pkt_sync_entry, signature) - offsetof(struct media_pkt_sync_entry, block_id);
    if (!group_ed || !row || !memcmp(row->holder, (const uint8_t[32]){0}, sizeof(row->holder))
        || md_read_le(&row->timestamp, 8) > INT64_MAX || !md_read_le(&row->version, 8)
        || md_read_le(&row->version, 8) > INT64_MAX || row->status > 1) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: invalid holder record group=%s", MD_ID, sc_public_key_hex(group_ed, (char[65]){0})); return -1;
    }
    memcpy(body, domain, sizeof(domain) - 1); memcpy(body + sizeof(domain) - 1, group_ed, 32);
    memcpy(body + sizeof(domain) - 1 + 32, row->block_id, fields);
    return (int)(sizeof(domain) - 1 + 32 + fields);
}

int media_delivery_sign_holder(const uint8_t group_ed[32], struct media_pkt_sync_entry* row, const uint8_t private_key[32]) {
    uint8_t body[sizeof(*row)], signature[64]; int size = md_holder_body(group_ed, row, body);
    if (!private_key || size < 0 || sc_ed25519_sign(private_key, body, size, signature) != SC_OK) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "%s: holder signing failed group=%s", MD_ID, sc_public_key_hex(group_ed, (char[65]){0})); return -1;
    }
    memcpy(row->signature, signature, 64); return 0;
}

static int md_holder_verify(struct media_delivery_ctx* md, uint64_t group, const struct media_pkt_sync_entry* row) {
    uint8_t body[sizeof(*row)]; int size = md_holder_body(md_group_key(md->inst, group), row, body);
    const char* channel = topo_groups_channel(md->inst->topo_groups, group);
    int known = size >= 0 && group_policy_member_verified(md->inst, channel, row->holder);
    int rc = known ? sc_ed25519_verify(row->holder, body, size, row->signature) : SC_ERR_NOT_INITIALIZED;
    if (rc != SC_OK) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: holder record rejected group=%llx holder=%s verified=%d signature_rc=%d",
            MD_ID, (unsigned long long)group, sc_public_key_hex(row ? row->holder : NULL, (char[65]){0}), known, rc); return -1;
    }
    return 0;
}

/* Только проверенная строка, внутри транзакции. Чужой chunk не блокирует другого держателя. */
static int md_ba_merge(sqlite3* db, const char* channel, const struct media_pkt_sync_entry* row) {
    uint64_t version = md_read_le(&row->version, 8);
    uint32_t chunk = (uint32_t)md_read_le(&row->chunk, 4); int64_t ts = (int64_t)md_read_le(&row->timestamp, 8);
    sqlite3_stmt* st = NULL;
    int rc = sqlite3_prepare_v2(db,
        "SELECT chunk,timestamp,status,version FROM block_availability WHERE group_id=? AND block_uuid=? AND holder=?", -1, &st, NULL);
    if (rc == SQLITE_OK) rc = sqlite3_bind_text(st, 1, channel, -1, SQLITE_STATIC);
    if (rc == SQLITE_OK) rc = sqlite3_bind_blob(st, 2, row->block_id, 16, SQLITE_STATIC);
    if (rc == SQLITE_OK) rc = sqlite3_bind_blob(st, 3, row->holder, sizeof(row->holder), SQLITE_STATIC);
    int unchanged = 0;
    if (rc == SQLITE_OK) while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
        int old_status = sqlite3_column_int(st, 2); uint64_t old_version = (uint64_t)sqlite3_column_int64(st, 3);
        if (old_status > row->status || (old_status == row->status && old_version > version)) unchanged = 1;
        if (old_status == row->status && old_version == version) {
            struct media_pkt_sync_entry previous = *row;
            md_write_le(&previous.chunk, (uint64_t)sqlite3_column_int64(st, 0), 4);
            md_write_le(&previous.timestamp, (uint64_t)sqlite3_column_int64(st, 1), 8);
            size_t fields = offsetof(struct media_pkt_sync_entry, signature) - offsetof(struct media_pkt_sync_entry, block_id);
            int order = memcmp(row->block_id, previous.block_id, fields);
            if (order) DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: holder equivocation group=%s holder=%s version=%llu incoming_wins=%d",
                MD_ID, channel, sc_public_key_hex(row->holder, (char[65]){0}), (unsigned long long)version, order > 0);
            unchanged = order <= 0;
        }
    }
    rc = md_sql_result(db, st, rc, "merge lookup");
    if (rc) return -rc;
    if (unchanged) return 0;
    st = NULL;
    rc = sqlite3_prepare_v2(db, "INSERT OR REPLACE INTO block_availability"
        "(block_uuid,group_id,holder,chunk,timestamp,status,version,signature) VALUES(?,?,?,?,?,?,?,?)", -1, &st, NULL);
    if (rc == SQLITE_OK) rc = sqlite3_bind_blob(st, 1, row->block_id, 16, SQLITE_STATIC);
    if (rc == SQLITE_OK) rc = sqlite3_bind_text(st, 2, channel, -1, SQLITE_STATIC);
    if (rc == SQLITE_OK) rc = sqlite3_bind_blob(st, 3, row->holder, sizeof(row->holder), SQLITE_STATIC);
    if (rc == SQLITE_OK) rc = sqlite3_bind_int64(st, 4, chunk);
    if (rc == SQLITE_OK) rc = sqlite3_bind_int64(st, 5, ts);
    if (rc == SQLITE_OK) rc = sqlite3_bind_int(st, 6, row->status);
    if (rc == SQLITE_OK) rc = sqlite3_bind_int64(st, 7, (sqlite3_int64)version);
    if (rc == SQLITE_OK) rc = sqlite3_bind_blob(st, 8, row->signature, 64, SQLITE_STATIC);
    if (rc == SQLITE_OK) rc = sqlite3_step(st);
    rc = md_sql_result(db, st, rc, "merge insert");
    return rc ? -rc : 1;
}

/* Собственная запись подписывается и сохраняется до отправки; caller держит транзакцию. */
static int md_holder_own_write(sqlite3* db, const uint8_t self[32], const uint8_t private_key[32],
    uint64_t group, const char* channel, const uint8_t media[16], const uint8_t block[16], uint32_t chunk,
    int64_t timestamp, int status, struct media_pkt_sync_entry* out) {
    int published = attachment_store_public_read(db, channel, media);
    if (published <= 0) {
        if (!published) DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "%s: holder suppressed before publication group=%llx media=%02x%02x chunk=%u",
            MD_ID, (unsigned long long)group, media[0], media[1], chunk);
        return published < 0 ? published : -SQLITE_NOTFOUND;
    }
    struct media_pkt_sync_entry row = {0}; memcpy(row.block_id, block, 16);
    memcpy(row.holder, self, sizeof(row.holder)); md_write_le(&row.chunk, chunk, 4);
    md_write_le(&row.timestamp, (uint64_t)timestamp, 8); row.status = status;
    sqlite3_stmt* st = NULL;
    int rc = sqlite3_prepare_v2(db, "SELECT chunk,timestamp,status,version,signature FROM block_availability"
        " WHERE group_id=? AND block_uuid=? AND holder=?", -1, &st, NULL);
    if (rc == SQLITE_OK) rc = sqlite3_bind_text(st, 1, channel, -1, SQLITE_STATIC);
    if (rc == SQLITE_OK) rc = sqlite3_bind_blob(st, 2, block, 16, SQLITE_STATIC);
    if (rc == SQLITE_OK) rc = sqlite3_bind_blob(st, 3, self, sizeof(row.holder), SQLITE_STATIC);
    if (rc == SQLITE_OK) rc = sqlite3_step(st);
    uint64_t previous = 0; int reuse = 0;
    if (rc == SQLITE_ROW) {
        previous = (uint64_t)sqlite3_column_int64(st, 3);
        if (!previous || previous > INT64_MAX || sqlite3_column_bytes(st, 4) != 64) rc = SQLITE_CORRUPT;
        else {
            int old_status = sqlite3_column_int(st, 2);
            if (old_status > row.status) row.status = old_status;
            reuse = (uint32_t)sqlite3_column_int64(st, 0) == chunk && old_status >= status;
            if (reuse) {
                row.status = old_status; md_write_le(&row.timestamp, (uint64_t)sqlite3_column_int64(st, 1), 8);
                md_write_le(&row.version, previous, 8); memcpy(row.signature, sqlite3_column_blob(st, 4), 64);
            }
            rc = sqlite3_step(st);
        }
    }
    rc = md_sql_result(db, st, rc, "read own holder");
    if (rc) return -rc;
    if (reuse) { *out = row; return 0; }
    if (previous == INT64_MAX) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "%s: own holder version exhausted group=%llx", MD_ID, (unsigned long long)group);
        return -SQLITE_FULL;
    }
    md_write_le(&row.version, previous + 1, 8);
    uint8_t group_ed[32]; int found = 0;
    rc = member_sync_channel_keys_read(db, channel, NULL, group_ed, &found);
    if (rc || !found) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "%s: holder group key unavailable group=%s rc=%d", MD_ID, channel, rc);
        return rc ? -rc : -SQLITE_AUTH;
    }
    if (media_delivery_sign_holder(group_ed, &row, private_key)) return -SQLITE_ERROR;
    int changed = md_ba_merge(db, channel, &row);
    if (changed >= 0) {
        *out = row;
        DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "%s: own holder signed group=%llx holder=%s chunk=%u status=%u version=%llu changed=%d",
            MD_ID, (unsigned long long)group, sc_public_key_hex(self, (char[65]){0}), chunk, row.status,
            (unsigned long long)(previous + 1), changed);
    }
    return changed;
}
static int md_holder_own(struct media_delivery_ctx* md, uint64_t group, const uint8_t media[16], const uint8_t block[16], uint32_t chunk,
    int64_t timestamp, int status, struct media_pkt_sync_entry* out) {
    return md_holder_own_write(md->db, md->inst->my_ed25519_pubkey, md->inst->my_ed25519_privkey, group, topo_groups_channel(md->inst->topo_groups, group), media, block, chunk, timestamp, status, out);
}

/* SQL-входы лежат после job и не содержат runtime. Список принадлежит только uasync. */
struct md_sql_job {
    struct md_sql_job* next;
    struct media_delivery_ctx* owner;
    struct media_super_peer* peer; /* Только uasync; remove/quiesce обнуляет до освобождения peer. */
    struct UTUN_INSTANCE* inst;
    uint64_t generation, group;
    const char* name;
    enum db_async_mode mode;
    db_async_work_fn work;
    void (*done)(struct md_sql_job*, const struct db_async_result*);
    int (*guard)(struct md_sql_job*);
    void (*cleanup)(void*);
    int retry, no_retry, peer_required, cancelled;
};
static void md_sql_dispatch(struct md_sql_job* job);
static int md_sql_current(void* arg) {
    struct md_sql_job* job = arg;
    return job->owner && !job->cancelled && !job->inst->destroying &&
        job->owner == &job->inst->md && job->owner->initialized && job->inst->group_generation == job->generation &&
        (!job->peer_required || job->peer);
}
static void md_sql_unlink(struct md_sql_job* job) {
    if (!job->owner) return;
    struct md_sql_job** slot = &job->owner->sql_jobs;
    while (*slot && *slot != job) slot = &(*slot)->next;
    if (*slot) *slot = job->next;
    else DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "%s: SQL owner lost job=%s", MD_ID, job->name);
    if (job->peer) {
        if (job->peer->request_sql == job) job->peer->request_sql = NULL;
        if (job->peer->page_sql == job) job->peer->page_sql = NULL;
        if (job->peer->merge_sql == job) job->peer->merge_sql = NULL;
    }
    job->owner = NULL; job->next = NULL;
}
static void md_sql_free(struct md_sql_job* job) {
    md_sql_unlink(job); if (job->cleanup) job->cleanup(job + 1); u_free(job);
}
static struct md_sql_job* md_sql_new(struct media_delivery_ctx* md, uint64_t group, size_t size,
    const char* name, enum db_async_mode mode, db_async_work_fn work,
    void (*done)(struct md_sql_job*, const struct db_async_result*)) {
    if (!md || !md->initialized || md->inst->destroying || size > UINT32_MAX - sizeof(struct md_sql_job)) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: SQL rejected before submit name=%s", MD_ID, name); return NULL;
    }
    unsigned pending = 0;
    for (struct md_sql_job* active = md->sql_jobs; active; active = active->next) pending++;
    if (pending >= 256) { DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: owned SQL queue full name=%s pending=%u", MD_ID, name, pending); return NULL; }
    struct md_sql_job* job = u_calloc(1, sizeof(*job) + size);
    if (!job) { DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "%s: SQL allocation failed name=%s", MD_ID, name); return NULL; }
    job->owner = md; job->inst = md->inst; job->group = group; job->generation = md->inst->group_generation;
    job->name = name; job->mode = mode; job->work = work; job->done = done;
    job->next = md->sql_jobs; md->sql_jobs = job; return job;
}
static int md_sql_guard(void* arg) {
    struct md_sql_job* job = arg; return md_sql_current(job) && (!job->guard || job->guard(job));
}
static int md_sql_work(sqlite3* db, void* arg) {
    struct md_sql_job* job = arg; return job->work(db, job + 1);
}
static int md_sql_transient(const struct db_async_result* result) {
    int code = result->sqlite_code & 255;
    return result->status == DB_ASYNC_FULL || result->status == DB_ASYNC_NOMEM ||
        (result->status == DB_ASYNC_SQL && (code == SQLITE_BUSY || code == SQLITE_LOCKED || code == SQLITE_NOMEM || code == SQLITE_FULL));
}
static void md_sql_done(void* arg, const struct db_async_result* result) {
    struct md_sql_job* job = arg;
    if (result->status) DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: SQL name=%s group=%llx status=%d rc=%d current=%d: %s",
        MD_ID, job->name, (unsigned long long)job->group, result->status, result->sqlite_code, md_sql_current(job), result->message);
    if (!job->no_retry && md_sql_current(job) && md_sql_transient(result)) { job->retry = 1; return; }
    int current = md_sql_current(job); md_sql_unlink(job);
    if (!current && !result->status) DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "%s: discard late SQL completion name=%s group=%llx", MD_ID,
        job->name, (unsigned long long)job->group);
    if (current && job->done) job->done(job, result);
    md_sql_free(job);
}
static void md_sql_dispatch(struct md_sql_job* job) {
    job->retry = 0;
    db_async_submit_guarded(job->inst->db_worker, job->name, job->mode, md_sql_guard, md_sql_work, job, md_sql_done);
}
static void md_sql_retry(struct media_delivery_ctx* md) {
    for (struct md_sql_job* job = md->sql_jobs; job; job = job->next)
        if (job->retry) { md_sql_dispatch(job); return; }
}
static void md_sql_detach(struct media_delivery_ctx* md) {
    while (md->sql_jobs) {
        struct md_sql_job* job = md->sql_jobs; md_sql_unlink(job); job->peer = NULL;
        if (job->retry) md_sql_free(job);
    }
}
static void md_sql_peer_detach(struct media_delivery_ctx* md, struct media_super_peer* peer) {
    for (struct md_sql_job* job = md->sql_jobs, *next; job; job = next) {
        next = job->next;
        if (job->peer != peer) continue;
        job->peer = NULL; if (job->retry) md_sql_free(job);
    }
    peer->request_sql = peer->page_sql = peer->merge_sql = NULL;
}

struct md_role_sql {
    char channel[65];
    uint64_t group;
    uint8_t self_ed[32], private_key[32];
    int all, seed, changed;
};
static int md_role_write(sqlite3* db, void* arg) {
    struct md_role_sql* data = arg; sqlite3_stmt* st = NULL; data->changed = 0;
    if (!data->seed) {
        int rc = sqlite3_prepare_v2(db, "DELETE FROM block_availability WHERE group_id=? AND (? OR holder!=?)", -1, &st, NULL);
        if (!rc) rc = sqlite3_bind_text(st, 1, data->channel, -1, SQLITE_STATIC);
        if (!rc) rc = sqlite3_bind_int(st, 2, data->all);
        if (!rc) rc = sqlite3_bind_blob(st, 3, data->self_ed, sizeof(data->self_ed), SQLITE_STATIC);
        if (!rc) rc = sqlite3_step(st);
        rc = md_sql_result(db, st, rc, "purge group rows"); if (rc) return rc;
        data->changed = sqlite3_changes(db); st = NULL;
        rc = sqlite3_prepare_v2(db, "DELETE FROM super_sync WHERE group_id=?", -1, &st, NULL);
        if (!rc) rc = sqlite3_bind_text(st, 1, data->channel, -1, SQLITE_STATIC);
        if (!rc) rc = sqlite3_step(st);
        return md_sql_result(db, st, rc, "purge group cursors");
    }
    const char* channel = data->channel;
    int rc = sqlite3_prepare_v2(db, "SELECT block_id,chunk,timestamp,media_id FROM media_public_files WHERE chat_id=? AND holder=?", -1, &st, NULL);
    if (!rc) rc = sqlite3_bind_text(st, 1, channel, -1, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_blob(st, 2, data->self_ed, 32, SQLITE_STATIC);
    if (!rc) while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
        sqlite3_int64 chunk = sqlite3_column_int64(st, 1), timestamp = sqlite3_column_int64(st, 2);
        if (sqlite3_column_type(st, 0) != SQLITE_BLOB || sqlite3_column_bytes(st, 0) != 16 ||
            sqlite3_column_type(st, 1) != SQLITE_INTEGER || chunk < 0 || chunk > UINT32_MAX || timestamp < 0) {
            DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "%s: malformed own block group=%llx", MD_ID, (unsigned long long)data->group);
            rc = SQLITE_CORRUPT; break;
        }
        struct media_pkt_sync_entry row;
        int applied = md_holder_own_write(db, data->self_ed, data->private_key, data->group, channel,
            sqlite3_column_blob(st, 3), sqlite3_column_blob(st, 0), (uint32_t)chunk, timestamp, 1, &row);
        if (applied < 0) { rc = -applied; break; }
        data->changed += applied;
    }
    return md_sql_result(db, st, rc, "seed own blocks");
}
static void md_role_done(struct md_sql_job* job, const struct db_async_result* result) {
    struct md_role_sql* data = (void*)(job + 1);
    if (result->status || !data->changed) return;
    DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "%s: role catalog committed group=%llx seed=%d all=%d changed=%d", MD_ID,
        (unsigned long long)data->group, data->seed, data->all, data->changed);
    if (data->seed) md_repl_notify(&job->inst->md, data->group);
}
static void md_role_cleanup(void* arg) {
    struct md_role_sql* data = arg; OPENSSL_cleanse(data->private_key, sizeof(data->private_key));
}
static int md_role_guard(struct md_sql_job* job) {
    struct md_role_sql* data = (void*)(job + 1);
    return !data->seed || topo_group_chat_key_allowed(job->inst, data->group, data->self_ed);
}
static int md_role_submit(struct media_delivery_ctx* md, uint64_t group, int seed, int all) {
    for (struct md_sql_job* job = md->sql_jobs; job; job = job->next) {
        if (job->work != md_role_write || job->group != group) continue;
        struct md_role_sql* data = (void*)(job + 1);
        if (data->seed == seed && data->all == all) return 0;
    }
    struct md_sql_job* job = md_sql_new(md, group, sizeof(struct md_role_sql), seed ? "media seed" : "media purge",
        DB_ASYNC_WRITE, md_role_write, md_role_done);
    if (!job) return -1;
    struct md_role_sql* data = (void*)(job + 1);
    strcpy(data->channel, topo_groups_channel(md->inst->topo_groups, group));
    data->group = group; data->seed = seed; data->all = all;
    memcpy(data->self_ed, md->inst->my_ed25519_pubkey, sizeof(data->self_ed));
    memcpy(data->private_key, md->inst->my_ed25519_privkey, 32);
    job->guard = md_role_guard; job->cleanup = md_role_cleanup; md_sql_dispatch(job); return 0;
}

struct md_announce_sql {
    char channel[65];
    uint64_t group;
    uint8_t self_ed[32], peer[32], private_key[32];
    struct media_pkt_have_block packet;
    struct media_pkt_sync_entry row;
    int incoming, status, changed, suppressed;
};
static int md_announce_write(sqlite3* db, void* arg) {
    struct md_announce_sql* data = arg; data->changed = 0;
    if (data->incoming) {
        int applied = md_ba_merge(db, data->channel, &data->row);
        if (applied < 0) return -applied;
        data->changed = applied; return SQLITE_OK;
    }
    sqlite3_stmt* st = NULL; const char* channel = data->channel;
    int rc = sqlite3_prepare_v2(db, "SELECT timestamp FROM media_public_files WHERE chat_id=? AND media_id=? AND block_id=? AND holder=? AND chunk=?",
        -1, &st, NULL);
    if (!rc) rc = sqlite3_bind_text(st, 1, channel, -1, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_blob(st, 2, data->packet.media_id, 16, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_blob(st, 3, data->packet.block_id, 16, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_blob(st, 4, data->self_ed, 32, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_int64(st, 5, data->packet.chunk);
    if (!rc) {
        rc = sqlite3_step(st);
        if (rc == SQLITE_ROW) {
            if (sqlite3_column_type(st, 0) != SQLITE_INTEGER || sqlite3_column_int64(st, 0) < 0) rc = SQLITE_CORRUPT;
            else { data->packet.timestamp = sqlite3_column_int64(st, 0); rc = sqlite3_step(st); }
        }
    }
    rc = md_sql_result(db, st, rc, "read own announcement timestamp"); if (rc) return rc;
    int changed = md_holder_own_write(db, data->self_ed, data->private_key, data->group, channel, data->packet.media_id, data->packet.block_id,
        data->packet.chunk, data->packet.timestamp, data->status, &data->row);
    if (changed == -SQLITE_NOTFOUND) { data->suppressed = 1; return SQLITE_OK; }
    if (changed < 0) return -changed;
    data->changed = changed; return SQLITE_OK;
}
static int md_announce_guard(struct md_sql_job* job) {
    struct md_announce_sql* data = (void*)(job + 1);
    const char* channel = data->channel;
    return topo_group_chat_key_allowed(job->inst, data->group, data->peer) &&
        (!data->incoming || (group_policy_member_role_key(job->inst, channel, data->self_ed, GROUP_MEMBER_SUPERNODE) == 1 &&
            !md_holder_verify(&job->inst->md, data->group, &data->row)));
}
static void md_announce_done(struct md_sql_job* job, const struct db_async_result* result) {
    struct md_announce_sql* data = (void*)(job + 1);
    if (data->suppressed || !md_announce_guard(job)) return;
    if (data->incoming && data->status) {
        struct media_pkt_have_block_ack ack = {.subcmd=MEDIA_SUBCMD_HAVE_BLOCK_ACK,
            .status=result->status ? 2 : data->changed ? 0 : 1};
        memcpy(ack.media_id, data->packet.media_id, 16); memcpy(ack.block_id, data->packet.block_id, 16);
        md_send_key(job->inst, data->group, data->peer, (const uint8_t*)&ack, sizeof(ack), 1);
    } else if (!data->incoming && !result->status) {
        data->packet.subcmd = data->row.status ? MEDIA_SUBCMD_HAVE_BLOCK : MEDIA_SUBCMD_BLOCK_PROCESSING;
        data->packet.chunk = (uint32_t)md_read_le(&data->row.chunk, 4);
        data->packet.timestamp = (int64_t)md_read_le(&data->row.timestamp, 8);
        memcpy(&data->packet.version, &data->row.version, 8); memcpy(data->packet.signature, data->row.signature, 64);
        md_send_key(job->inst, data->group, data->peer, (const uint8_t*)&data->packet, sizeof(data->packet), 1);
    }
    if (!result->status && data->changed) md_repl_notify(&job->inst->md, data->group);
}
static void md_announce_cleanup(void* arg) {
    struct md_announce_sql* data = arg; OPENSSL_cleanse(data->private_key, sizeof(data->private_key));
}
static void md_announce_submit(struct media_delivery_ctx* md, uint64_t group, const uint8_t peer[32],
    const struct media_pkt_have_block* packet, const struct media_pkt_sync_entry* incoming, int status) {
    struct md_sql_job* job = md_sql_new(md, group, sizeof(struct md_announce_sql), "media announcement", DB_ASYNC_WRITE,
        md_announce_write, md_announce_done);
    if (!job) return;
    struct md_announce_sql* data = (void*)(job + 1); data->group = group;
    strcpy(data->channel, topo_groups_channel(md->inst->topo_groups, group));
    memcpy(data->self_ed, md->inst->my_ed25519_pubkey, sizeof(data->self_ed));
    memcpy(data->peer, peer, sizeof(data->peer)); data->packet = *packet; data->incoming = incoming != NULL; data->status = status;
    if (incoming) data->row = *incoming;
    else memcpy(data->private_key, md->inst->my_ed25519_privkey, 32);
    job->guard = md_announce_guard; job->cleanup = md_announce_cleanup; md_sql_dispatch(job);
}

struct md_local_block { char channel[65]; uint8_t media[16], block[16]; uint32_t chunk; };
struct md_local_sql { uint8_t self_ed[32]; size_t count, capacity; struct md_local_block* rows; };
static int md_local_read(sqlite3* db, void* arg) {
    struct md_local_sql* data = arg; data->count = 0; sqlite3_stmt* st = NULL;
    int rc = sqlite3_prepare_v2(db, "SELECT id,media_id,block_id,chunk,chat_id FROM media_public_files WHERE holder=?", -1, &st, NULL);
    if (!rc) rc = sqlite3_bind_blob(st, 1, data->self_ed, 32, SQLITE_STATIC);
    if (!rc) while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
        sqlite3_int64 chunk = sqlite3_column_int64(st, 3); const char* channel = (const char*)sqlite3_column_text(st, 4);
        int bytes = sqlite3_column_bytes(st, 4);
        if (sqlite3_column_type(st, 4) != SQLITE_TEXT || bytes != 64 || !chat_channel_valid(channel) || sqlite3_column_type(st, 1) != SQLITE_BLOB || sqlite3_column_bytes(st, 1) != 16 ||
            sqlite3_column_type(st, 2) != SQLITE_BLOB || sqlite3_column_bytes(st, 2) != 16 ||
            sqlite3_column_type(st, 3) != SQLITE_INTEGER || chunk < 0 || chunk > UINT32_MAX) {
            DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: local announcement skipped malformed row=%lld", MD_ID,
                (long long)sqlite3_column_int64(st, 0)); continue;
        }
        if (data->count == data->capacity) {
            size_t next = data->capacity ? data->capacity * 2 : 16;
            if (next > UINT32_MAX / sizeof(*data->rows)) { rc = SQLITE_TOOBIG; break; }
            struct md_local_block* rows = u_realloc(data->rows, next * sizeof(*rows));
            if (!rows) { rc = SQLITE_NOMEM; break; }
            data->rows = rows; data->capacity = next;
        }
        struct md_local_block* row = &data->rows[data->count++]; strcpy(row->channel, channel); row->chunk = (uint32_t)chunk;
        memcpy(row->media, sqlite3_column_blob(st, 1), 16); memcpy(row->block, sqlite3_column_blob(st, 2), 16);
    }
    return md_sql_result(db, st, rc, "local announcement snapshot");
}
static void md_local_done(struct md_sql_job* job, const struct db_async_result* result) {
    struct md_local_sql* data = (void*)(job + 1); if (result->status) return;
    for (size_t i = 0; i < data->count; i++) {
        const struct md_local_block* row = &data->rows[i]; uint8_t supers[10][32];
        uint64_t group = topo_groups_channel_slot(job->inst->topo_groups, row->channel);
        if (!topo_group_chat_key_allowed(job->inst, group, data->self_ed)) continue;
        int count = md_collect_supernodes(job->inst, group, supers);
        for (int n = 0; n < count; n++) media_delivery_send_have_block(job->inst, group, supers[n], row->media, row->block, row->chunk);
    }
    DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "%s: local announcement snapshot delivered rows=%zu", MD_ID, data->count);
}
static void md_local_cleanup(void* arg) { u_free(((struct md_local_sql*)arg)->rows); }
static void md_local_submit(struct media_delivery_ctx* md) {
    for (struct md_sql_job* job = md->sql_jobs; job; job = job->next) if (job->work == md_local_read) return;
    struct md_sql_job* job = md_sql_new(md, 0, sizeof(struct md_local_sql), "media local blocks", DB_ASYNC_READ, md_local_read, md_local_done);
    if (!job) return;
    struct md_local_sql* data = (void*)(job + 1);
    memcpy(data->self_ed, md->inst->my_ed25519_pubkey, 32); job->cleanup = md_local_cleanup; md_sql_dispatch(job);
}

struct md_path_round {
    uint8_t id[16], receiver[32], target[32]; // Один незакрытый опрос на полосу.
    uint64_t started;
    uint16_t parts;
};

struct md_path_grant {
    uint8_t id[16], receiver[32], coordinator[32];
    uint64_t until; // Однократный точный REQ, без резерва слота до поступления.
};

struct md_path_coordination {
    struct md_path_round rounds[MEDIA_LANES];
    struct md_path_grant grants[MEDIA_LANES];
};

/* Состояние ограничено последними 512 блоками. Курсор хранит ключ первого
 * выданного адреса, поэтому смена статуса или перестановка списка его не сбивает. */
struct md_swarm {
    struct md_swarm* next;
    uint64_t group, generation;
    uint8_t media[16], block[16], cursor[32];
    struct media_plan_leader leader; // Один выбор на все блоки вложения.
    uint64_t completed_session, lag_sent; // Последняя загрузка блока и время сообщения о медленной выдаче в tb.
    uint8_t completed_leader[32];    // Куда отправлен итоговый отчёт загрузчика.
    unsigned query_turn;
    struct md_path_coordination* coordination; // Только на стенде при первом опросе ветви.
    unsigned introductions; // Кольцо клиентов, недавно запросивших этот блок.
    struct { uint8_t peer[32]; uint64_t until; } recent[MEDIA_LANES];
    uint64_t advised[MEDIA_LANES]; // Когда полосы последний раз предлагались в READY. На выдачу DATA не влияет.
    uint64_t branch_until; // Назначения автора служат только подсказками для CHECK.
    uint8_t branches, branch_peer[MEDIA_LANES][32];
    struct md_piece_map sent; // Максимальные позиции DATA в очереди. Только для выбора порядка передачи.
    // После последней части сохраняем переход к получателю до обновления каталога.
    uint64_t forwarded_until[MEDIA_LANES];
    uint8_t downstream[MEDIA_LANES][32];
    struct md_piece_map downstream_ack; // Подтверждённые позиции именно этих адресатов, отдельно от sent.
    uint64_t second_until[MEDIA_LANES]; // После двух выдач направляем следующих к получателям.
    uint64_t partial_at[MEDIA_LANES]; // Когда автор в последний раз отправил часть незавершённой полосы, 0,1 мс.
    uint8_t receipt_id[MEDIA_LANES][16]; // UUID последней выдачи до конца полосы автором.
    struct md_piece_map delivered; // Непрерывное покрытие по ACK router и подтверждениям записи.
    uint32_t chunk, size;
    uint64_t seed_start;     // Начало первой выдачи блока, 0,1 мс.
    uint64_t author_size;    // Полный размер авторского вложения, включая ещё не запрошенные блоки.
    uint8_t early;           // Через 90% можно повторять уже подтверждённые полосы.
    uint8_t required, confirmed; // Непустые полосы авторского блока и подтверждения записи у получателей.
    uint8_t seeded;             // Запись каждой полосы вложения подтверждена получателями.
    int complete;
};

static struct md_swarm* md_swarm_get(struct media_delivery_ctx* md, uint64_t group, const uint8_t media[16], const uint8_t block[16]) {
    struct TOPO_GROUP* g = topo_groups_find(md->inst->topo_groups, group);
    if (!g) return NULL;
    unsigned count = 0;
    struct md_swarm** slot = &md->swarms;
    while (*slot && ((*slot)->group != group || (*slot)->generation != g->generation ||
                     memcmp((*slot)->media,media,16) || memcmp((*slot)->block,block,16))) {
        if (++count == 512) break;
        slot = &(*slot)->next;
    }
    struct md_swarm* item = *slot;
    int fresh = !item || count == 512;
    if (item) {
        *slot = item->next;
        if (fresh) u_free(item->coordination);
    } else item = u_malloc(sizeof(*item));
    if (!item) { DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "swarm cursor allocation failed"); return NULL; }
    if (fresh) {
        *item = (struct md_swarm){.group=group, .generation=g->generation};
        memcpy(item->media,media,16);
        memcpy(item->block,block,16);
        // У разных рекомендателей и блоков обход начинается с разных ключей.
        for (unsigned i = 0; i < sizeof(item->cursor); i++)
            item->cursor[i] = md->inst->my_ed25519_pubkey[i] ^ block[i%16];
    }
    item->next = md->swarms;
    md->swarms = item;
    return item;
}

static unsigned md_query_turn(struct media_delivery_ctx* md, uint64_t group, const uint8_t media[16], const uint8_t block[16]) {
    struct md_swarm* item = md_swarm_get(md,group,media,block);
    return item ? item->query_turn++ : 0;
}

/* Выбрать ограниченный список кандидатов: свой готовый блок, затем свежие HAVE/PROCESSING.
 * Исключения применяются до LIMIT; processing сохраняется для промежуточной раздачи. */
static int md_query_rotated(sqlite3* db, const uint8_t self_ed[32], const char* channel, const uint8_t requester[32],
                            const uint8_t* media_id, struct media_pkt_query_resp_entry* result, unsigned turn) {
    result->num_holders = result->hints = 0;
    memset(result->lanes,0,sizeof(result->lanes));
    memset(result->holders,0,sizeof(result->holders));
    char sql[1024];
    snprintf(sql, sizeof(sql), "SELECT holder FROM ("
        " SELECT holder,0 AS own,timestamp FROM block_availability WHERE block_uuid=?1 AND group_id=?2"
        " UNION ALL SELECT holder,1 AS own,timestamp FROM media_public_files WHERE block_id=?1 AND media_id=?3 AND holder=?4 AND chat_id=?5"
        ") AS candidates WHERE holder<>zeroblob(32) AND holder!=?6 AND EXISTS(SELECT 1 FROM peers_%s p"
        " WHERE p.ed25519_pubkey=candidates.holder AND p.record_state=0 AND p.source=0 AND p.identity_verified=1 AND p.admitted=1 AND p.deleted=0)"
        " GROUP BY holder ORDER BY (row_number() OVER (ORDER BY MAX(own) DESC,MAX(timestamp) DESC,holder ASC)"
        " - 1 + count(*) OVER () - ?8 %% count(*) OVER ()) %% count(*) OVER () LIMIT ?7", channel);
    sqlite3_stmt* st = NULL;
    int rc = sqlite3_prepare_v2(db, sql, -1, &st, NULL);
    if (rc == SQLITE_OK) rc = sqlite3_bind_blob(st, 1, result->block_id, 16, SQLITE_STATIC);
    if (rc == SQLITE_OK) rc = sqlite3_bind_text(st, 2, channel, -1, SQLITE_STATIC);
    if (rc == SQLITE_OK) rc = sqlite3_bind_blob(st, 3, media_id, 16, SQLITE_STATIC);
    if (rc == SQLITE_OK) rc = sqlite3_bind_blob(st, 4, self_ed, 32, SQLITE_STATIC);
    if (rc == SQLITE_OK) rc = sqlite3_bind_text(st, 5, channel, -1, SQLITE_STATIC);
    if (rc == SQLITE_OK) rc = sqlite3_bind_blob(st, 6, requester, 32, SQLITE_STATIC);
    if (rc == SQLITE_OK) rc = sqlite3_bind_int(st, 7, MEDIA_QUERY_MAX_HOLDERS);
    if (rc == SQLITE_OK) rc = sqlite3_bind_int64(st, 8, turn);
    if (rc == SQLITE_OK) {
        while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
            if (result->num_holders >= MEDIA_QUERY_MAX_HOLDERS || sqlite3_column_type(st, 0) != SQLITE_BLOB ||
                sqlite3_column_bytes(st, 0) != 32) { rc = SQLITE_CORRUPT; break; }
            memcpy(result->holders[result->num_holders++], sqlite3_column_blob(st, 0), sizeof(result->holders[0]));
        }
    }
    int final_rc = sqlite3_finalize(st);
    if (rc == SQLITE_DONE && final_rc == SQLITE_OK) return 0;
    DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "%s: QUERY SQL failed rc=%d finalize=%d: %s", MD_ID, rc, final_rc, sqlite3_errmsg(db));
    return rc != SQLITE_DONE ? rc : final_rc;
}
int md_query_holders_read(sqlite3* db, const uint8_t self_ed[32], const char* channel, const uint8_t requester[32],
                          const uint8_t* media_id, struct media_pkt_query_resp_entry* result) {
    return md_query_rotated(db, self_ed, channel, requester, media_id, result, 0);
}

/* Суперузел знакомит одновременных получателей одного блока. Адрес из этой
 * очереди даёт право только на CHECK. Он не попадает в подписанный каталог. */
static void md_introduce(struct media_delivery_ctx* md, uint64_t group, const uint8_t peer[32],
                         const uint8_t media[16], struct media_pkt_query_resp_entry* row) {
    struct md_swarm* s = md_swarm_get(md,group,media,row->block_id);
    if (!s) return;
    uint64_t now = get_time_tb();
    unsigned active = 0, known = row->num_holders;
    int seen = 0;
    for (unsigned i = 0; i < MEDIA_LANES; i++) {
        if (s->recent[i].until <= now) continue;
        if (!memcmp(peer,s->recent[i].peer,32)) seen = 1;
        else active++;
    }
    // Не больше двух стартовых клиентов на холодную ветвь. Далее каждый
    // новый участник получает других предшественников даже при одновременном JOIN.
    if (active >= 2 || s->branch_until > now) {
        // Одна позиция на узел, даже если на него назначено несколько полос.
        unsigned masks[MEDIA_LANES] = {0}, owners = 0;
        const uint8_t* keys[MEDIA_LANES];
        for (unsigned i = 0; s->branch_until > now && i < MEDIA_LANES; i++) {
            if (!(s->branches & (1u<<i))) continue;
            unsigned j = 0;
            while (j < owners && memcmp(keys[j],s->branch_peer[i],32)) j++;
            if (j == owners) keys[owners++] = s->branch_peer[i];
            masks[j] |= 1u<<i;
        }
        unsigned turn = s->introductions + md->inst->my_ed25519_pubkey[0] + row->block_id[0];
        // Не сводим все запросы к первой ветви, пока остальные ещё запускаются.
        if (owners == 1 && active >= 2 && turn%2) owners = 0;
        for (unsigned n = 0; n < owners+MEDIA_LANES && row->num_holders < MEDIA_QUERY_MAX_HOLDERS; n++) {
            unsigned mask = 0;
            const uint8_t* key;
            if (n < owners) {
                unsigned i = (turn+n) % owners;
                key = keys[i];
                mask = masks[i];
            } else {
                unsigned i = (s->introductions + MEDIA_LANES-1 - (n-owners)) % MEDIA_LANES;
                if (s->recent[i].until <= now) continue;
                key = s->recent[i].peer;
            }
            if (!memcmp(peer,key,32) || !topo_group_chat_key_allowed(md->inst,group,key)) continue;
            unsigned h = 0;
            while (h < row->num_holders && memcmp(row->holders[h],key,32)) h++;
            if (h < row->num_holders) { row->lanes[h] |= mask; continue; }
            memcpy(row->holders[h],key,32);
            row->hints |= 1u<<h;
            row->lanes[h] = mask;
            row->num_holders++;
            if (row->num_holders-known >= 2) break;
            if (mask) n = owners-1;
        }
    }
    if (!seen) {
        unsigned i = s->introductions++ % MEDIA_LANES;
        memcpy(s->recent[i].peer,peer,32);
        s->recent[i].until = now+30000;
    }
    DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA,"swarm catalog peer=%.12s block=%.8s known=%u hints=%u recent=%u",
                sc_public_key_hex(peer,(char[65]){0}),PROFILE_UUID(row->block_id),known,row->hints,active);
}

struct md_query_sql {
    unsigned turns[MEDIA_QUERY_MAX_BLOCKS];
    char channel[65];
    uint64_t group;
    uint8_t self_ed[32], peer[32];
    struct media_pkt_query request;
    uint8_t blocks[MEDIA_QUERY_MAX_BLOCKS][16];
    uint8_t response[MEDIA_QUERY_RESP_HDR_SIZE + MEDIA_QUERY_MAX_BLOCKS * sizeof(struct media_pkt_query_resp_entry)];
};
static void md_query_init(struct md_query_sql* data) {
    memset(data->response, 0, sizeof(data->response));
    struct media_pkt_query_resp* response = (void*)data->response; response->subcmd = MEDIA_SUBCMD_QUERY_RESP;
    memcpy(response->media_id, data->request.media_id, 16); memcpy(response->request_id, data->request.request_id, 16);
    response->num_blocks = data->request.num_blocks;
}
static int md_query_read(sqlite3* db, void* arg) {
    struct md_query_sql* data = arg; md_query_init(data);
    struct media_pkt_query_resp_entry* rows = (void*)(data->response + MEDIA_QUERY_RESP_HDR_SIZE);
    for (unsigned i = 0; i < data->request.num_blocks; i++) {
        memcpy(rows[i].block_id, data->blocks[i], 16);
        int rc = md_query_rotated(db, data->self_ed, data->channel, data->peer, data->request.media_id, rows + i, data->turns[i]);
        if (rc) return rc;
    }
    return SQLITE_OK;
}
static int md_query_guard(struct md_sql_job* job) {
    struct md_query_sql* data = (void*)(job + 1);
    return topo_group_chat_key_allowed(job->inst, data->group, data->peer);
}
static void md_query_done(struct md_sql_job* job, const struct db_async_result* result) {
    struct md_query_sql* data = (void*)(job + 1); if (!md_query_guard(job)) return;
    struct media_pkt_query_resp* response = (void*)data->response;
    if (result->status) { response->status = MEDIA_QUERY_DB_ERROR; response->num_blocks = 0; }
    else {
        struct media_pkt_query_resp_entry* rows = (void*)(data->response + MEDIA_QUERY_RESP_HDR_SIZE);
        for (unsigned i = 0; i < response->num_blocks; i++) {
            unsigned count = rows[i].num_holders, kept = 0;
            for (unsigned n = 0; n < count; n++) if (topo_group_chat_key_allowed(job->inst, data->group, rows[i].holders[n])) {
                if (kept != n) memcpy(rows[i].holders[kept], rows[i].holders[n], sizeof(rows[i].holders[0]));
                kept++;
            }
            memset(rows[i].holders + kept, 0, (MEDIA_QUERY_MAX_HOLDERS - kept) * sizeof(rows[i].holders[0]));
            rows[i].num_holders = (uint8_t)kept;
            if (data->request.seek & (1u<<i)) md_introduce(&job->inst->md,data->group,data->peer,data->request.media_id,rows+i);
        }
    }
    md_send_key(job->inst, data->group, data->peer, data->response,
        MEDIA_QUERY_RESP_HDR_SIZE + response->num_blocks * sizeof(struct media_pkt_query_resp_entry), 1);
}
static void md_query_submit(struct media_delivery_ctx* md, uint64_t group, const uint8_t peer[32], const struct media_pkt_query* request) {
    struct md_sql_job* job = md_sql_new(md, group, sizeof(struct md_query_sql), "media query", DB_ASYNC_READ, md_query_read, md_query_done);
    if (!job) return;
    struct md_query_sql* data = (void*)(job + 1); data->group = group; strcpy(data->channel, topo_groups_channel(job->inst->topo_groups, data->group));
    memcpy(data->self_ed, md->inst->my_ed25519_pubkey, sizeof(data->self_ed)); memcpy(data->peer, peer, sizeof(data->peer));
    data->request = *request; memcpy(data->blocks, (const uint8_t*)request + MEDIA_QUERY_HDR_SIZE, request->num_blocks * 16);
    for (unsigned i = 0; i < request->num_blocks; i++)
        data->turns[i] = md_query_turn(md, group, request->media_id, data->blocks[i]);
    md_query_init(data); job->guard = md_query_guard; md_sql_dispatch(job);
}

/* ── super_peer find/create ── */

/* Обе очереди индексируются по group_id и Ed25519, как и каналы router. */
static void md_peer_key(uint8_t key[40], uint64_t group, const uint8_t ed[32]) {
    memcpy(key, &group, sizeof(group)); memcpy(key + sizeof(group), ed, 32);
}

static struct media_super_peer* md_super_peer_find(struct media_delivery_ctx* md, const uint8_t ed[32], uint64_t group_id) {
    if (!md->super_peers) return NULL;
    uint8_t key[40]; md_peer_key(key, group_id, ed);
    struct ll_entry* e = queue_find_data_by_index(md->super_peers, key);
    return e ? (struct media_super_peer*)e->data : NULL;
}

static struct media_super_peer* md_super_peer_add(struct media_delivery_ctx* md, const uint8_t ed[32], uint64_t group_id) {
    struct media_super_peer* sp = md_super_peer_find(md, ed, group_id);
    if (sp) return sp;
    if (!md->super_peers) {
        md->super_peers = queue_new(md->inst->ua, 64, offsetof(struct media_super_peer, group_id), 40, "md_super");
        if (!md->super_peers) { DEBUG_ERROR(DEBUG_CATEGORY_GENERAL, "%s: queue_new(super_peers) failed", MD_ID); return NULL; }
    }
    struct ll_entry* qe = queue_entry_new(sizeof(struct media_super_peer));
    if (!qe) { DEBUG_ERROR(DEBUG_CATEGORY_GENERAL, "%s: queue_entry_new(super_peer) failed", MD_ID); return NULL; }
    sp = (struct media_super_peer*)qe->data;
    memset(sp, 0, sizeof(*sp));
    memcpy(sp->peer_ed, ed, sizeof(sp->peer_ed));
    sp->group_id = group_id;
    sp->timeout_tb = MEDIA_REPL_TIMEOUT_TB;
    sp->md = md;
    queue_data_put_with_index(md->super_peers, qe);
    sp->timeout_timer = uasync_set_timeout(md->inst->ua, MEDIA_REPL_WATCHDOG_TB, sp, md_repl_watchdog, "md_repl");
    if (!sp->timeout_timer) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "%s: replication watchdog allocation failed", MD_ID);
        queue_remove_data(md->super_peers, qe); queue_entry_free(qe); return NULL;
    }
    return sp;
}

static void md_super_peer_remove(struct media_delivery_ctx* md, const uint8_t ed[32], uint64_t group_id) {
    if (!md->super_peers) return;
    uint8_t key[40]; md_peer_key(key, group_id, ed);
    struct ll_entry* e = queue_find_data_by_index(md->super_peers, key);
    if (!e) return;
    struct media_super_peer* sp = (struct media_super_peer*)e->data;
    md_sql_peer_detach(md, sp); u_free(sp->response_page); sp->response_page = NULL;
    etcp_router_cancel_send_ready(&sp->waiter);
    if (sp->pump) uasync_call_soon_cancel(md->inst->ua, sp->pump);
    if (sp->timeout_timer) { uasync_cancel_timeout(md->inst->ua, sp->timeout_timer); sp->timeout_timer = NULL; }
    if (sp->connection) { conn_mgr_close(sp->connection); sp->connection = NULL; }
    DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "%s: super peer released peer=%s group=%llx", MD_ID,
                sc_public_key_hex(sp->peer_ed, (char[65]){0}), (unsigned long long)sp->group_id);
    queue_remove_data(md->super_peers, e);
    queue_entry_free(e);
}

/* Назначения общие для загрузок и исходящих фоновых подготовок. */
struct media_destination {
    struct media_destination* next;
    struct media_delivery_ctx* owner; /* Destroy отсоединяет; caller освобождает handle даже после restart. */
    char path[MEDIA_PATH_MAX];
    int discard; /* Владелец уже отменён, удалить проверенный испорченный кеш после его worker. */
};

struct media_destination* media_delivery_reserve_base(struct UTUN_INSTANCE* inst, const char* path, const char* base) {
    char location[MEDIA_PATH_MAX], normalized[MEDIA_PATH_MAX];
    if (!inst || !inst->md.initialized
        || media_index_location(path, base, location) || media_index_path(base, location, normalized)) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "%s: destination reservation failed path=%s", MD_ID, path ? path : "(null)");
        return NULL;
    }
    for (struct media_destination* d = inst->md.destinations; d; d = d->next) {
        if (!strcmp(d->path, normalized)) {
            DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: destination busy path=%s", MD_ID, normalized); return NULL;
        }
    }
    struct media_destination* d = u_calloc(1, sizeof(*d));
    if (!d) { DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "%s: destination allocation failed", MD_ID); return NULL; }
    memcpy(d->path, normalized, strlen(normalized) + 1);
    d->owner = &inst->md; d->next = inst->md.destinations; inst->md.destinations = d;
    DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "%s: reserved destination=%s", MD_ID, normalized);
    return d;
}
struct media_destination* media_delivery_reserve(struct UTUN_INSTANCE* inst, const char* path) {
    char legacy_base[MEDIA_BASE_MAX]; const char* base = chat_core_media_base(inst);
    if (!base && inst && !db_async_can_write(inst->db_worker) && inst->topo_sqlite_db &&
        !media_index_get_base(inst->topo_sqlite_db, legacy_base)) base = legacy_base;
    if (!inst || !inst->md.initialized || !base) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "%s: destination base unavailable path=%s", MD_ID, path ? path : "(null)"); return NULL;
    }
    return media_delivery_reserve_base(inst, path, base);
}

void media_delivery_release(struct UTUN_INSTANCE* inst, struct media_destination* destination) {
    if (!destination) return;
    if (!destination->owner) {
        DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "%s: released detached destination=%s", MD_ID, destination->path);
        u_free(destination); return;
    }
    if (!inst || destination->owner != &inst->md) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "%s: destination release from foreign owner", MD_ID); return;
    }
    struct media_destination** slot = &inst->md.destinations;
    while (*slot && *slot != destination) slot = &(*slot)->next;
    if (!*slot) { DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "%s: unknown destination reservation", MD_ID); return; }
    if (destination->discard) file_io_remove_orphan(destination->path);
    *slot = destination->next;
    DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "%s: released destination=%s", MD_ID, destination->path);
    u_free(destination);
}

static void md_block_detach(struct media_block_source* source) {
    if (!source->indexed) return;
    queue_remove_data(source->md->block_sources, source->entry);
    source->indexed = 0;
}

#define MD_BLOCK_KEY_SIZE (sizeof(uint64_t) + 32)
static struct media_block_source* md_block_find(struct media_delivery_ctx* md, uint64_t group,
    const uint8_t media_id[16], const uint8_t block_id[16]) {
    uint8_t key[MD_BLOCK_KEY_SIZE];
    memcpy(key, &group, sizeof(group)); memcpy(key + sizeof(group), media_id, 16); memcpy(key + sizeof(group) + 16, block_id, 16);
    struct ll_entry* e = md->block_sources ? queue_find_data_by_index(md->block_sources, key) : NULL;
    return e ? (struct media_block_source*)e->data : NULL;
}

void md_block_release(struct media_block_source* source) {
    if (!source || --source->refs) return;
    md_block_detach(source);
    if (source->owned && !source->persistent) file_io_temp_discard(&source->storage);
    if (source->persistent && source->retire && !media_delivery_path_busy(source->md->inst, source->storage.temporary))
        file_io_remove_orphan(source->storage.temporary);
    queue_entry_free(source->entry);
}

void md_block_retire(struct media_block_source* source) {
    if (!source) return;
    if (source->verified) {
        struct md_swarm* swarm = md_swarm_get(source->md,source->group_id,source->media_id,source->block_id);
        if (swarm) { swarm->chunk = source->chunk; swarm->complete = 1; }
    }
    md_block_detach(source); source->retire = 1;
}

struct media_block_source* md_block_create(struct media_delivery_ctx* md, uint64_t group_id,
    const uint8_t media_id[16], const uint8_t block_id[16], uint32_t chunk, uint32_t size, const char* destination, int persistent) {
    if (!md->block_sources)
        md->block_sources = queue_new(md->inst->ua, 64, offsetof(struct media_block_source, group_id), MD_BLOCK_KEY_SIZE, "md_sources");
    if (!md->block_sources) { DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "%s: source index allocation failed", MD_ID); return NULL; }
    struct ll_entry* entry = queue_entry_new(sizeof(struct media_block_source));
    if (!entry) { DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "%s: block source allocation failed", MD_ID); return NULL; }
    struct media_block_source* source = (struct media_block_source*)entry->data;
    memset(source, 0, sizeof(*source));
    source->entry = entry; source->md = md; source->refs = 1; source->owned = 1;
    source->group_id = group_id; source->chunk = chunk; source->size = size;
    memcpy(source->media_id, media_id, 16); memcpy(source->block_id, block_id, 16);
    source->persistent = persistent != 0;
    if (persistent) {
        snprintf(source->storage.temporary, sizeof(source->storage.temporary), "%s", destination);
        if (file_io_ensure_regular(destination)) { md_block_release(source); return NULL; }
    } else if (file_io_temp_open(&source->storage, destination, 0) || file_io_temp_finish(&source->storage)) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "%s: block temp creation failed chunk=%u", MD_ID, chunk);
        md_block_release(source); return NULL;
    }
    struct media_block_source* previous = md_block_find(md, group_id, media_id, block_id);
    if (previous) md_block_detach(previous);
    source->indexed = 1; queue_data_put_with_index(md->block_sources, entry);
    DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "%s: block source created chunk=%u size=%u path=%s",
                MD_ID, chunk, size, source->storage.temporary);
    return source;
}

void md_block_publish(struct media_block_source* source, uint32_t available, int verified) {
    source->available = available; source->verified = verified != 0;
    md_block_wake(source, NULL);
}

void md_block_abort(struct media_block_source* source) {
    if (!source || source->failed) return;
    source->failed = 1; md_block_detach(source);
    DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: block source aborted chunk=%u available=%u/%u",
               MD_ID, source->chunk, source->available, source->size);
    md_block_wake(source, NULL);
}

/* ── file_load helpers (per-file source download tracking) ── */

struct md_file_load* md_file_load_find(struct media_delivery_ctx* md, const uint8_t* media_id) {
    if (!md->file_loads) return NULL;
    struct ll_entry* e = queue_find_data_by_index(md->file_loads, media_id);
    return e ? (struct md_file_load*)e->data : NULL;
}

int md_file_load_inc(struct media_delivery_ctx* md, const uint8_t* media_id, const uint8_t peer[32]) {
    if (!md->file_loads) {
        md->file_loads = queue_new(md->inst->ua, 64, offsetof(struct md_file_load, media_id), 16, "md_fld");
        if (!md->file_loads) { DEBUG_ERROR(DEBUG_CATEGORY_GENERAL, "%s: queue_new(file_loads) failed", MD_ID); return -1; }
    }
    struct md_file_load* fl = md_file_load_find(md, media_id);
    if (!fl) {
        struct ll_entry* qe = queue_entry_new(sizeof(struct md_file_load));
        if (!qe) { DEBUG_ERROR(DEBUG_CATEGORY_GENERAL, "%s: queue_entry_new(file_load) failed", MD_ID); return -1; }
        fl = (struct md_file_load*)qe->data;
        memset(fl, 0, sizeof(*fl));
        memcpy(fl->media_id, media_id, 16);
        memcpy(qe->data, media_id, 16);
        queue_data_put_with_index(md->file_loads, qe);
    }
    if (fl->active_downloads >= 15) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "%s: file admission counter full count=%d", MD_ID, fl->active_downloads); return -1;
    }
    memcpy(fl->downloader_keys[fl->active_downloads], peer, 32);
    fl->active_downloads++;
    DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "%s: file_load inc media=%02x%02x... peer=%s count=%d",
                MD_ID, media_id[0], media_id[1], sc_public_key_hex(peer, (char[65]){0}), fl->active_downloads);
    return fl->active_downloads;
}

void md_file_load_dec(struct media_delivery_ctx* md, const uint8_t* media_id, const uint8_t peer[32]) {
    struct md_file_load* fl = md_file_load_find(md, media_id);
    if (!fl) return;
    int found = 0;
    for (int i = 0; i < fl->active_downloads; i++) {
        if (!memcmp(fl->downloader_keys[i], peer, 32)) {
            fl->active_downloads--; found = 1;
            memmove(fl->downloader_keys[i], fl->downloader_keys[i + 1], (size_t)(fl->active_downloads - i) * 32);
            memset(fl->downloader_keys[fl->active_downloads], 0, 32);
            break;
        }
    }
    if (!found) DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "%s: missing file admission peer=%s count=%d",
                            MD_ID, sc_public_key_hex(peer, (char[65]){0}), fl->active_downloads);
    DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "%s: file_load dec media=%02x%02x... peer=%s count=%d",
                MD_ID, media_id[0], media_id[1], sc_public_key_hex(peer, (char[65]){0}), fl->active_downloads);
    /* remove entry when count reaches 0 */
    if (fl->active_downloads == 0 && md->file_loads) {
        struct ll_entry* e = queue_find_data_by_index(md->file_loads, media_id);
        if (e) { queue_remove_data(md->file_loads, e); queue_entry_free(e); }
    }
}

/* Wire-числа читаются побайтно: packed-поля могут быть невыровнены, endian одинаков на всех платформах. */
static uint64_t md_read_le(const void* ptr, unsigned bytes) {
    const uint8_t* p = ptr;
    uint64_t v = 0;
    for (unsigned i = 0; i < bytes; i++) v |= (uint64_t)p[i] << (i * 8);
    return v;
}

static void md_write_le(void* ptr, uint64_t value, unsigned bytes) {
    uint8_t* p = ptr;
    for (unsigned i = 0; i < bytes; i++) p[i] = (uint8_t)(value >> (i * 8));
}

static void md_repl_schedule(struct media_super_peer* peer) {
    if (!peer->pump) peer->pump = uasync_call_soon(peer->md->inst->ua, peer, md_repl_pump);
    if (!peer->pump) DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "%s: replication pump allocation failed", MD_ID);
}

/* Курсор читается заново для каждой новой страницы; ошибки БД не превращаются в «курсор 0». */
static int md_repl_request(struct media_super_peer* peer) {
    if (db_async_can_write(peer->md->inst->db_worker)) return md_repl_request_submit(peer);
    struct media_delivery_ctx* md = peer->md;
    struct media_pkt_sync_req req = {.subcmd = MEDIA_SUBCMD_SYNC_REQ};
    if (md_repl_cursor_read(md->db, topo_groups_channel(md->inst->topo_groups, peer->group_id), peer->peer_ed, &req) || media_index_generate_uuid(req.request_id)) return -1;
    peer->request = req;
    peer->request_pending = peer->request_send = 1; peer->dirty = 0;
    peer->deadline_tb = get_time_tb() + peer->timeout_tb;
    DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "%s: SYNC request group=%llx peer=%s uuid=%02x%02x epoch=%02x%02x after=%llu",
                MD_ID, (unsigned long long)peer->group_id, sc_public_key_hex(peer->peer_ed, (char[65]){0}),
                req.request_id[0], req.request_id[1], req.source_epoch[0], req.source_epoch[1],
                (unsigned long long)md_read_le(&req.after_id, 8));
    return 0;
}

/* Один read snapshot: high-water не уменьшается после DELETE, страницы изолированы по router-группе. */
static int md_repl_page_read(sqlite3* db, const char* channel, const uint8_t remote[32], const uint8_t epoch[16],
    const struct media_pkt_sync_req* req, uint8_t packet[MEDIA_SYNC_PACKET_MAX], size_t* size) {
    *size = sizeof(struct media_pkt_sync_resp);
    struct media_pkt_sync_resp* r = (struct media_pkt_sync_resp*)packet;
    memset(packet, 0, MEDIA_SYNC_PACKET_MAX);
    r->subcmd = MEDIA_SUBCMD_SYNC_RESP; memcpy(r->request_id, req->request_id, 16);
    memcpy(r->source_epoch, epoch, 16);
    r->status = MEDIA_SYNC_DB_ERROR;
    sqlite3_stmt* st = NULL;
    uint64_t high = 0;
    int rc = sqlite3_prepare_v2(db, "SELECT seq FROM sqlite_sequence WHERE name='block_availability'", -1, &st, NULL);
    if (rc == SQLITE_OK) {
        rc = sqlite3_step(st);
        if (rc == SQLITE_ROW) {
            if (sqlite3_column_int64(st, 0) < 0) rc = SQLITE_CORRUPT;
            else { high = (uint64_t)sqlite3_column_int64(st, 0); rc = sqlite3_step(st); }
        }
    }
    rc = md_sql_result(db, st, rc, "snapshot high-water"); if (rc) goto failed;
    uint64_t from = memcmp(req->source_epoch, epoch, 16) ? 0 : md_read_le(&req->after_id, 8);
    if (from > high) {
        r->status = MEDIA_SYNC_CURSOR_INVALID;
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: source cursor ahead group=%s peer=%s from=%llu high=%llu", MD_ID,
                   channel, sc_public_key_hex(remote, (char[65]){0}),
                   (unsigned long long)from, (unsigned long long)high);
        return SQLITE_OK;
    }
    st = NULL;
    rc = sqlite3_prepare_v2(db, "SELECT id,block_uuid,holder,chunk,timestamp,status,version,signature FROM block_availability"
        " WHERE group_id=? AND id>? AND id<=? ORDER BY id LIMIT ?", -1, &st, NULL);
    if (rc == SQLITE_OK) rc = sqlite3_bind_text(st, 1, channel, -1, SQLITE_STATIC);
    if (rc == SQLITE_OK) rc = sqlite3_bind_int64(st, 2, (sqlite3_int64)from);
    if (rc == SQLITE_OK) rc = sqlite3_bind_int64(st, 3, (sqlite3_int64)high);
    if (rc == SQLITE_OK) rc = sqlite3_bind_int(st, 4, MEDIA_SYNC_MAX_ENTRIES + 1);
    struct media_pkt_sync_entry* rows = (struct media_pkt_sync_entry*)(packet + sizeof(*r));
    unsigned count = 0;
    uint64_t last = from;
    int more = 0;
    if (rc == SQLITE_OK) while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
        if (count == MEDIA_SYNC_MAX_ENTRIES) { more = 1; rc = SQLITE_DONE; break; }
        sqlite3_int64 id = sqlite3_column_int64(st, 0), chunk = sqlite3_column_int64(st, 3);
        sqlite3_int64 ts = sqlite3_column_int64(st, 4);
        int status = sqlite3_column_int(st, 5);
        if (id <= (sqlite3_int64)last || (uint64_t)id > high || sqlite3_column_type(st, 1) != SQLITE_BLOB || sqlite3_column_bytes(st, 1) != 16
            || sqlite3_column_type(st, 2) != SQLITE_BLOB || sqlite3_column_bytes(st, 2) != 32
            || chunk < 0 || chunk > UINT32_MAX || ts < 0 || status < 0 || status > 1
            || sqlite3_column_int64(st, 6) <= 0 || sqlite3_column_type(st, 7) != SQLITE_BLOB || sqlite3_column_bytes(st, 7) != 64) {
            rc = SQLITE_CORRUPT; break;
        }
        struct media_pkt_sync_entry* row = &rows[count++];
        md_write_le(&row->id, id, 8); memcpy(row->block_id, sqlite3_column_blob(st, 1), 16);
        memcpy(row->holder, sqlite3_column_blob(st, 2), sizeof(row->holder));
        md_write_le(&row->chunk, chunk, 4); md_write_le(&row->timestamp, ts, 8); row->status = (uint8_t)status;
        md_write_le(&row->version, (uint64_t)sqlite3_column_int64(st, 6), 8); memcpy(row->signature, sqlite3_column_blob(st, 7), 64);
        last = (uint64_t)id;
    }
    rc = md_sql_result(db, st, rc, "snapshot rows"); if (rc) goto failed;
    r->status = MEDIA_SYNC_OK; r->more = (uint8_t)more;
    md_write_le(&r->from_id, from, 8); md_write_le(&r->next_id, more ? last : high, 8);
    md_write_le(&r->num_entries, count, 2);
    DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "%s: SYNC page group=%s peer=%s uuid=%02x%02x epoch=%02x%02x from=%llu next=%llu n=%u more=%d",
                MD_ID, channel, sc_public_key_hex(remote, (char[65]){0}),
                r->request_id[0], r->request_id[1], r->source_epoch[0], r->source_epoch[1],
                (unsigned long long)from, (unsigned long long)(more ? last : high), count, more);
    *size = sizeof(*r) + count * sizeof(*rows); return SQLITE_OK;
failed:
    return rc;
}


static void md_repl_page_error(uint8_t packet[MEDIA_SYNC_PACKET_MAX]) {
    struct media_pkt_sync_resp* response = (void*)packet;
    response->status = MEDIA_SYNC_DB_ERROR; response->more = 0;
    md_write_le(&response->num_entries, 0, 2); md_write_le(&response->from_id, 0, 8); md_write_le(&response->next_id, 0, 8);
}
/* SQL snapshot уже закрыт перед runtime cache/signature checks и отправкой. */
static int md_repl_page_validate(struct media_delivery_ctx* md, uint64_t group, const uint8_t* packet) {
    const struct media_pkt_sync_resp* response = (const void*)packet;
    unsigned count = (unsigned)md_read_le(&response->num_entries, 2);
    const struct media_pkt_sync_entry* rows = (const void*)(packet + sizeof(*response));
    for (unsigned i = 0; i < count; i++) if (md_holder_verify(md, group, rows + i)) return -1;
    return 0;
}
static size_t md_repl_page(struct media_super_peer* peer, uint8_t packet[MEDIA_SYNC_PACKET_MAX]) {
    memset(packet, 0, MEDIA_SYNC_PACKET_MAX);
    struct media_pkt_sync_resp* response = (void*)packet; response->subcmd = MEDIA_SUBCMD_SYNC_RESP;
    memcpy(response->request_id, peer->response.request_id, 16); memcpy(response->source_epoch, peer->md->source_epoch, 16);
    md_repl_page_error(packet);
    if (md_sql_begin(peer->md->db, "BEGIN")) return sizeof(*response);
    size_t size = sizeof(*response);
    int rc = md_repl_page_read(peer->md->db, topo_groups_channel(peer->md->inst->topo_groups, peer->group_id), peer->peer_ed, peer->md->source_epoch, &peer->response, packet, &size);
    if (!rc && md_repl_page_validate(peer->md, peer->group_id, packet)) rc = SQLITE_CORRUPT;
    if (!rc && !md_sql_exec(peer->md->db, "COMMIT")) return size;
    md_sql_rollback(peer->md->db); md_repl_page_error(packet); return sizeof(*response);
}

enum md_repl_read_kind { MD_REPL_CURSOR, MD_REPL_PAGE };
struct md_repl_sql {
    char channel[65];
    enum md_repl_read_kind kind;
    uint64_t group;
    uint8_t remote[32], epoch[16];
    struct media_pkt_sync_req request;
    uint8_t packet[MEDIA_SYNC_PACKET_MAX];
    size_t size;
};
static int md_repl_cursor_read(sqlite3* db, const char* channel, const uint8_t remote[32], struct media_pkt_sync_req* request) {
    sqlite3_stmt* st = NULL; memset(request->source_epoch, 0, 16); md_write_le(&request->after_id, 0, 8);
    int rc = sqlite3_prepare_v2(db, "SELECT source_epoch,last_recv_id FROM super_sync WHERE group_id=? AND peer=?", -1, &st, NULL);
    if (!rc) rc = sqlite3_bind_text(st, 1, channel, -1, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_blob(st, 2, remote, 32, SQLITE_STATIC);
    if (!rc) {
        rc = sqlite3_step(st);
        if (rc == SQLITE_ROW) {
            if (sqlite3_column_type(st, 0) != SQLITE_BLOB || sqlite3_column_bytes(st, 0) != 16 ||
                sqlite3_column_type(st, 1) != SQLITE_INTEGER || sqlite3_column_int64(st, 1) < 0) rc = SQLITE_CORRUPT;
            else {
                memcpy(request->source_epoch, sqlite3_column_blob(st, 0), 16);
                md_write_le(&request->after_id, (uint64_t)sqlite3_column_int64(st, 1), 8); rc = sqlite3_step(st);
            }
        }
    }
    return md_sql_result(db, st, rc, "read RX cursor");
}
static int md_repl_read(sqlite3* db, void* arg) {
    struct md_repl_sql* data = arg;
    return data->kind == MD_REPL_CURSOR ? md_repl_cursor_read(db, data->channel, data->remote, &data->request) :
        md_repl_page_read(db, data->channel, data->remote, data->epoch, &data->request, data->packet, &data->size);
}
static int md_repl_read_guard(struct md_sql_job* job) {
    struct md_repl_sql* data = (void*)(job + 1); struct media_super_peer* peer = job->peer;
    return peer && md_group_role(&job->inst->md, data->group, job->inst->my_ed25519_pubkey) == 1 &&
        md_group_role(&job->inst->md, data->group, data->remote) == 1 &&
        (data->kind == MD_REPL_CURSOR ? peer->connected :
            peer->response_pending && !memcmp(&peer->response, &data->request, sizeof(peer->response)));
}
static void md_repl_read_done(struct md_sql_job* job, const struct db_async_result* result) {
    struct md_repl_sql* data = (void*)(job + 1); struct media_super_peer* peer = job->peer;
    if (!peer) return;
    if (!md_repl_read_guard(job)) {
        if (data->kind == MD_REPL_PAGE && peer->response_pending) md_repl_schedule(peer);
        return;
    }
    if (data->kind == MD_REPL_CURSOR) {
        if (result->status) { peer->deadline_tb = get_time_tb() + peer->timeout_tb; return; }
        peer->request = data->request; peer->request_pending = peer->request_send = 1; peer->dirty = 0;
        peer->deadline_tb = get_time_tb() + peer->timeout_tb;
        DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "%s: cursor snapshot ready group=%llx peer=%s after=%llu", MD_ID,
            (unsigned long long)data->group, sc_public_key_hex(data->remote, (char[65]){0}), (unsigned long long)md_read_le(&data->request.after_id, 8));
        md_repl_schedule(peer); return;
    }
    if (result->status || md_repl_page_validate(&job->inst->md, data->group, data->packet)) {
        memset(data->packet, 0, sizeof(data->packet));
        struct media_pkt_sync_resp* response = (void*)data->packet; response->subcmd = MEDIA_SUBCMD_SYNC_RESP;
        memcpy(response->request_id, data->request.request_id, 16); memcpy(response->source_epoch, data->epoch, 16);
        md_repl_page_error(data->packet); data->size = sizeof(*response);
    }
    uint8_t* packet = u_malloc(data->size);
    if (!packet) { DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "%s: page delivery allocation failed bytes=%zu", MD_ID, data->size); return; }
    memcpy(packet, data->packet, data->size); u_free(peer->response_page); peer->response_page = packet;
    peer->response_size = data->size; md_repl_schedule(peer);
}
static int md_repl_submit_read(struct media_super_peer* peer, enum md_repl_read_kind kind) {
    if (kind == MD_REPL_CURSOR ? peer->request_sql != NULL : peer->page_sql != NULL) return 0;
    struct md_sql_job* job = md_sql_new(peer->md, peer->group_id, sizeof(struct md_repl_sql),
        kind == MD_REPL_CURSOR ? "media cursor" : "media page", DB_ASYNC_READ, md_repl_read, md_repl_read_done);
    if (!job) return -1;
    struct md_repl_sql* data = (void*)(job + 1); data->kind = kind; data->group = peer->group_id; strcpy(data->channel, topo_groups_channel(job->inst->topo_groups, data->group)); memcpy(data->remote, peer->peer_ed, sizeof(data->remote));
    memcpy(data->epoch, peer->md->source_epoch, 16);
    if (kind == MD_REPL_CURSOR) {
        data->request.subcmd = MEDIA_SUBCMD_SYNC_REQ;
        if (media_index_generate_uuid(data->request.request_id)) { md_sql_free(job); return -1; }
        peer->request_sql = job;
    } else { data->request = peer->response; peer->page_sql = job; }
    job->peer = peer; job->peer_required = 1; job->guard = md_repl_read_guard; md_sql_dispatch(job); return 0;
}
static int md_repl_request_submit(struct media_super_peer* peer) { return md_repl_submit_read(peer, MD_REPL_CURSOR); }
static int md_repl_page_submit(struct media_super_peer* peer) { return md_repl_submit_read(peer, MD_REPL_PAGE); }

struct md_merge_sql {
    char channel[65];
    uint64_t group;
    uint8_t remote[32], self_ed[32];
    struct media_pkt_sync_resp response;
    struct media_pkt_sync_entry rows[MEDIA_SYNC_MAX_ENTRIES];
    unsigned count;
    int reset, changed;
};
static int md_repl_merge_write(sqlite3* db, void* arg) {
    struct md_merge_sql* data = arg; sqlite3_stmt* st = NULL; data->changed = 0;
    int rc;
    if (data->reset) {
        rc = sqlite3_prepare_v2(db, "DELETE FROM super_sync WHERE group_id=? AND peer=?", -1, &st, NULL);
        if (!rc) rc = sqlite3_bind_text(st, 1, data->channel, -1, SQLITE_STATIC);
        if (!rc) rc = sqlite3_bind_blob(st, 2, data->remote, sizeof(data->remote), SQLITE_STATIC);
        if (!rc) rc = sqlite3_step(st);
        return md_sql_result(db, st, rc, "reset ahead cursor");
    }
    for (unsigned i = 0; i < data->count; i++) {
        if (!memcmp(data->rows[i].holder, data->self_ed, sizeof(data->self_ed))) continue;
        int applied = md_ba_merge(db, data->channel, data->rows + i);
        if (applied < 0) return -applied;
        data->changed += applied;
    }
    rc = sqlite3_prepare_v2(db, "INSERT OR REPLACE INTO super_sync(group_id,peer,source_epoch,last_recv_id) VALUES(?,?,?,?)",
        -1, &st, NULL);
    if (!rc) rc = sqlite3_bind_text(st, 1, data->channel, -1, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_blob(st, 2, data->remote, sizeof(data->remote), SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_blob(st, 3, data->response.source_epoch, 16, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_int64(st, 4, (sqlite3_int64)md_read_le(&data->response.next_id, 8));
    if (!rc) rc = sqlite3_step(st);
    return md_sql_result(db, st, rc, "save RX cursor");
}
static int md_repl_merge_guard(struct md_sql_job* job) {
    struct md_merge_sql* data = (void*)(job + 1); struct media_super_peer* peer = job->peer;
    if (!peer || !peer->request_pending || memcmp(peer->request.request_id, data->response.request_id, 16) ||
        md_group_role(&job->inst->md, data->group, job->inst->my_ed25519_pubkey) != 1 ||
        md_group_role(&job->inst->md, data->group, data->remote) != 1) return 0;
    for (unsigned i = 0; i < data->count; i++) if (md_holder_verify(&job->inst->md, data->group, data->rows + i)) return 0;
    return 1;
}
static void md_repl_merge_done(struct md_sql_job* job, const struct db_async_result* result) {
    struct md_merge_sql* data = (void*)(job + 1); struct media_super_peer* peer = job->peer;
    if (result->status || !md_repl_merge_guard(job)) return;
    peer->request_pending = peer->request_send = 0;
    peer->timeout_tb = data->reset ? MEDIA_REPL_TIMEOUT_MAX_TB : MEDIA_REPL_TIMEOUT_TB;
    peer->deadline_tb = get_time_tb() + (data->reset ? peer->timeout_tb : MEDIA_REPL_POLL_TB);
    DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "%s: replication WRITE committed group=%llx peer=%s reset=%d count=%u changed=%d next=%llu", MD_ID,
        (unsigned long long)data->group, sc_public_key_hex(data->remote, (char[65]){0}), data->reset, data->count, data->changed,
        (unsigned long long)md_read_le(&data->response.next_id, 8));
    if (data->changed) md_repl_notify(&job->inst->md, data->group);
    if (!data->reset && (data->response.more || peer->dirty)) {
        if (md_repl_request(peer)) peer->deadline_tb = get_time_tb() + peer->timeout_tb;
        else md_repl_schedule(peer);
    }
}
static void md_repl_merge_submit(struct media_super_peer* peer, const struct media_pkt_sync_resp* response,
    const struct media_pkt_sync_entry* rows, unsigned count, int reset) {
    if (peer->merge_sql) return;
    struct md_sql_job* job = md_sql_new(peer->md, peer->group_id, sizeof(struct md_merge_sql), "media merge", DB_ASYNC_WRITE,
        md_repl_merge_write, md_repl_merge_done);
    if (!job) return;
    struct md_merge_sql* data = (void*)(job + 1); data->group = peer->group_id; strcpy(data->channel, topo_groups_channel(job->inst->topo_groups, data->group)); memcpy(data->remote, peer->peer_ed, sizeof(data->remote));
    memcpy(data->self_ed, peer->md->inst->my_ed25519_pubkey, sizeof(data->self_ed));
    data->response = *response; data->count = count; data->reset = reset; if (count) memcpy(data->rows, rows, count * sizeof(*rows));
    peer->merge_sql = job; job->peer = peer; job->peer_required = 1; job->guard = md_repl_merge_guard; md_sql_dispatch(job);
}

/* Watchdog и waiter только планируют pump; это безопасно при синхронном callback очереди. */
static void md_repl_ready(struct ll_queue* queue, void* arg) { (void)queue; md_repl_schedule(arg); }

static void md_repl_pump(void* arg) {
    struct media_super_peer* peer = arg;
    struct media_delivery_ctx* md = peer->md;
    peer->pump = NULL;
    if (!md->initialized || md_group_role(md, peer->group_id, md->inst->my_ed25519_pubkey) != 1
        || md_group_role(md, peer->group_id, peer->peer_ed) != 1) return;
    struct ETCP_ROUTER_CONN* route = etcp_router_conn_get_key(md->inst, peer->group_id, peer->peer_ed, ETCP_RT_ID_MEDIA_DELIVERY);
    if (!route) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "%s: replication router channel allocation failed", MD_ID); return;
    }
    etcp_router_cancel_send_ready(&peer->waiter);
    /* Максимум три пакета за вызов: ответ, свой запрос и подсказка. */
    for (int budget = 0; budget < 3; budget++) {
        if (!peer->response_pending && !(peer->connected && (peer->request_send || peer->changed))) return;
        if (!etcp_router_conn_send_q_has_room(route)) {
            etcp_router_conn_on_send_ready(route, &peer->waiter, md_repl_ready, peer);
            return;
        }
        uint8_t packet[MEDIA_SYNC_PACKET_MAX];
        const uint8_t* data = packet;
        size_t len = 1;
        int kind = peer->response_pending ? 0 : peer->request_send ? 1 : 2;
        if (kind == 0 && db_async_can_write(md->inst->db_worker)) {
            if (!peer->response_page) { md_repl_page_submit(peer); return; }
            data = peer->response_page; len = peer->response_size;
        } else if (kind == 0) len = md_repl_page(peer, packet);
        else if (kind == 1) { data = (const uint8_t*)&peer->request; len = sizeof(peer->request); }
        else packet[0] = MEDIA_SUBCMD_CHANGED;
        if (md_send_key(md->inst, peer->group_id, peer->peer_ed, data, len, 0)) return;
        if (kind == 0) { peer->response_pending = 0; u_free(peer->response_page); peer->response_page = NULL; peer->response_size = 0; }
        else if (kind == 1) peer->request_send = 0;
        else peer->changed = 0;
    }
}

static void md_repl_watchdog(void* arg) {
    struct media_super_peer* peer = arg;
    peer->timeout_timer = NULL;
    if (!peer->md->initialized) return;
    uint64_t now = get_time_tb();
    if (peer->connected && !peer->connection && !etcp_router_peer_reachable(peer->md->inst, peer->group_id, peer->peer_ed, ETCP_RT_ID_MEDIA_DELIVERY)) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: replication route lost group=%llx peer=%s", MD_ID,
            (unsigned long long)peer->group_id, sc_public_key_hex(peer->peer_ed, (char[65]){0}));
        peer->connected = peer->request_pending = peer->request_send = 0;
    }
    if (peer->connected && now >= peer->deadline_tb) {
        if (peer->request_pending) {
            DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: SYNC retry group=%llx peer=%s uuid=%02x%02x delay=%u",
                       MD_ID, (unsigned long long)peer->group_id, sc_public_key_hex(peer->peer_ed, (char[65]){0}),
                       peer->request.request_id[0], peer->request.request_id[1], peer->timeout_tb);
            peer->timeout_tb = peer->timeout_tb < MEDIA_REPL_TIMEOUT_MAX_TB / 2
                ? peer->timeout_tb * 2 : MEDIA_REPL_TIMEOUT_MAX_TB;
            peer->request_send = 1;
        } else if (md_repl_request(peer)) DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "%s: SYNC request initialization failed", MD_ID);
        peer->deadline_tb = now + peer->timeout_tb;
    } else if (!peer->connection && now >= peer->deadline_tb) {
        md_super_connect(peer->md, peer->peer_ed, peer->group_id);
        peer->deadline_tb = now + peer->timeout_tb;
    }
    if (peer->response_pending || (peer->connected && (peer->request_send || peer->changed))) md_repl_schedule(peer);
    peer->timeout_timer = uasync_set_timeout(peer->md->inst->ua, MEDIA_REPL_WATCHDOG_TB, peer, md_repl_watchdog, "md_repl");
    if (!peer->timeout_timer) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "%s: replication watchdog lost; releasing peer", MD_ID);
        md_super_peer_remove(peer->md, peer->peer_ed, peer->group_id);
    }
}

/* Только после commit: потеря CHANGED безопасна благодаря периодической сверке. */
static void md_repl_notify(struct media_delivery_ctx* md, uint64_t group_id) {
    for (struct ll_entry* e = md->super_peers ? md->super_peers->head : NULL; e; e = e->next) {
        struct media_super_peer* peer = (struct media_super_peer*)e->data;
        if (peer->group_id != group_id) continue;
        peer->changed = 1; md_repl_schedule(peer);
    }
}

/* ── send via etcp_router helper ── */

/* Только поиск и согласование. Ошибки до начала передачи используют те же UUID,
 * что и запросы. Успешный DONE, CHUNK и подтверждение запуска идут по каналу. */
static int md_datagram(const uint8_t* data, size_t len) {
    if (!len) return 0;
    switch (*data) {
    case MEDIA_SUBCMD_RESERVE:
    case MEDIA_SUBCMD_GRANTED:
        return len == MEDIA_BLOCK_REQ_SIZE;
    case MEDIA_SUBCMD_SEED_READY:
        return len == sizeof(struct media_pkt_seed_link);
    case MEDIA_SUBCMD_RELEASE:
        return len == sizeof(struct media_pkt_cancel);
    case MEDIA_SUBCMD_QUERY:
    case MEDIA_SUBCMD_QUERY_RESP:
    case MEDIA_SUBCMD_DISCOVERY_OFFER:
    case MEDIA_SUBCMD_BRANCH:
    case MEDIA_SUBCMD_STATUS:
    case MEDIA_SUBCMD_PLAN:
    case MEDIA_SUBCMD_PLAN_STATUS:
    case MEDIA_SUBCMD_SLOT_READY:
    case MEDIA_SUBCMD_BLOCK_RELAY_FULL:
    case MEDIA_SUBCMD_BLOCK_OVERLOADED:
    case MEDIA_SUBCMD_SEED_HELP:
    case MEDIA_SUBCMD_PATH_ALERT:
    case MEDIA_SUBCMD_PATH_QUERY:
    case MEDIA_SUBCMD_PATH_STATE:
    case MEDIA_SUBCMD_PATH_GUIDE:
        return 1;
    case MEDIA_SUBCMD_BLOCK_REQ:
        return len == MEDIA_BLOCK_REQ_SIZE && ((const struct media_pkt_block_req*)data)->check;
    case MEDIA_SUBCMD_BLOCK_DONE:
        return len >= MEDIA_BLOCK_DONE_SIZE && ((const struct media_pkt_block_done*)data)->status != MEDIA_BLOCK_OK;
    default:
        return 0;
    }
}

static void md_datagram_recv(struct ETCP_CONN* conn, struct ll_entry* e) {
    if (!e || !e->dgram || e->len <= ROUTER_SVC_HDR_SIZE || !md_datagram(e->dgram+ROUTER_SVC_HDR_SIZE,e->len-ROUTER_SVC_HDR_SIZE)) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "media: forbidden datagram size=%u",e ? e->len : 0);
        if (e) { queue_dgram_free(e); queue_entry_free(e); }
        return;
    }
    md_etcp_recv(conn,e);
}

int md_send_key(struct UTUN_INSTANCE* inst, uint64_t group, const uint8_t peer[32], const uint8_t* data, size_t len, int force) {
    if (!inst || !peer || !data || !len || len >= UINT16_MAX) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "%s: invalid send bytes=%zu", MD_ID, len); return -1;
    }
    if (!topo_group_chat_key_allowed(inst, group, peer)) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: send denied group=%llx peer=%s command=%u", MD_ID,
            (unsigned long long)group, sc_public_key_hex(peer, (char[65]){0}), data[0]); return -1;
    }
    if (md_datagram(data,len)) {
        const struct media_pkt_block_req* req = (const void*)data;
        const struct media_pkt_block_done* done = (const void*)data;
        int check = *data == MEDIA_SUBCMD_BLOCK_REQ;
        int reply = *data == MEDIA_SUBCMD_BLOCK_DONE && done->status == MEDIA_BLOCK_READY;
        uint32_t seq = 0;
        uint64_t now = get_time_us();
        int rc = etcp_route_send_datagram_key(inst,group,peer,ETCP_RT_ID_MEDIA_DELIVERY,data,len,
                                              ROUTE_CRYPTO_SIGN | ROUTE_CRYPTO_ENCRYPT,&seq);
        if (rc) {
            DEBUG_WARN(DEBUG_CATEGORY_MEDIA,"media DGRAM failed command=%s peer=%s",md_subcmd_name(*data),sc_public_key_hex(peer,(char[65]){0}));
        } else if (inst->md.trace_routes && (check || reply)) {
            DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "MD_ROUTE t=%llu stage=queued id=%s leg=%s epoch=%llx seq=%u "
                        "ready=1 queued=0 inflight=0 limit=0 no_route=0 busy=0 route=datagram",
                        (unsigned long long)now,PROFILE_UUID(check ? req->transfer_id : done->transfer_id),
                        check ? "check" : "reply",(unsigned long long)inst->node_id,seq);
        }
        return rc;
    }
    struct ll_entry* entry = queue_entry_new(0);
    if (!entry) { DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "%s: send entry allocation failed", MD_ID); return -1; }
    entry->dgram = u_malloc(len + 1);
    if (!entry->dgram) { DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "%s: send payload allocation failed", MD_ID); queue_entry_free(entry); return -1; }
    entry->dgram[0] = ETCP_RT_ID_MEDIA_DELIVERY;
    memcpy(entry->dgram + 1, data, len); entry->len = (uint16_t)(len + 1);
    int rc = etcp_route_send_key(inst, group, peer, entry, force, ROUTE_CRYPTO_SIGN | ROUTE_CRYPTO_ENCRYPT);
    if (rc) {
        struct ETCP_ROUTER_CONN* route = etcp_router_conn_lookup(inst, group, peer, ETCP_RT_ID_MEDIA_DELIVERY);
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: send failed rc=%d group=%llx peer=%s command=%s(%u) force=%d queued=%d/%d inflight=%d",
            MD_ID, rc, (unsigned long long)group, sc_public_key_hex(peer, (char[65]){0}), md_subcmd_name(data[0]), data[0], force,
            route && route->send_q ? queue_entry_count(route->send_q) : -1, ROUTER_MAX_SEND_Q_PACKETS,
            route && route->inflight_q ? queue_entry_count(route->inflight_q) : -1);
    }
    return rc;
}

/* ── subcommand handlers ── */

static const uint8_t md_discovery_tag[4] = {'M', 'D', 'F', 2};

int media_delivery_discover(struct TOPO_GROUP* group, const uint8_t request_id[16],
    const struct media_discovery_item* items, unsigned count) {
    const uint8_t* key = group ? topo_group_wire_id(group) : NULL;
    if (!key || group->group_type != TOPO_GROUP_TYPE_CHAT || !request_id || !items || !count || count > MEDIA_DISCOVERY_MAX_FILES) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: invalid discovery broadcast files=%u", MD_ID, count); return -1;
    }
    uint8_t packet[BROADCAST_MAX_DATA];
    struct media_discovery_request* request = (void*)packet;
    memcpy(request->tag, md_discovery_tag, sizeof(request->tag));
    memcpy(request->group_ed, key, 32);
    memcpy(request->requester, group->instance->my_ed25519_pubkey, 32);
    memcpy(request->request_id, request_id, 16);
    request->count = (uint8_t)count;
    memcpy(packet + sizeof(*request), items, count * sizeof(*items));
    size_t bytes = sizeof(*request) + count * sizeof(*items);
    if (sc_ed25519_sign(group->instance->my_ed25519_privkey, packet, bytes, packet + bytes) != SC_OK) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "%s: discovery signature failed ch=%s", MD_ID, group->channel_id); return -1;
    }
    return broadcast_send_uuid(group, request_id, packet, (uint16_t)(bytes + SC_SIGN_SIZE));
}

struct md_discovery_lookup {
    struct media_discovery_request request;
    struct media_discovery_item items[MEDIA_DISCOVERY_MAX_FILES];
    struct media_pkt_discovery_offer offer;
    char channel[65];
    uint8_t self[32];
    unsigned found;
    uint64_t generation, deadline;
};

/* Один SQL job и один statement на пачку. Регистрация полной копии атомарна,
 * поэтому достаточно нулевого блока и сверки размера файла на диске. */
static int md_discovery_read(sqlite3* db, void* arg) {
    struct md_discovery_lookup* data = arg;
    char base[MEDIA_BASE_MAX] = {0};
    sqlite3_stmt* st = NULL;
    int rc = sqlite3_prepare_v2(db, "SELECT location,file_size FROM media_public_files"
        " WHERE chat_id=?1 AND media_id=?2 AND content_hash=?3 AND holder=?4 AND chunk=0 AND offset=0 LIMIT 1", -1, &st, NULL);
    if (!rc) rc = sqlite3_bind_text(st, 1, data->channel, -1, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_blob(st, 4, data->self, 32, SQLITE_STATIC);
    for (unsigned i = 0; !rc && i < data->request.count; i++) {
        if (get_time_tb() >= data->deadline) {
            DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: discovery lookup expired after %u/%u files", MD_ID, i, data->request.count);
            break;
        }
        rc = sqlite3_bind_blob(st, 2, data->items[i].media_id, 16, SQLITE_STATIC);
        if (!rc) rc = sqlite3_bind_blob(st, 3, data->items[i].content_hash, 32, SQLITE_STATIC);
        if (!rc) rc = sqlite3_step(st);
        if (rc == SQLITE_ROW) {
            const char* location = (const char*)sqlite3_column_text(st, 0);
            int64_t size = sqlite3_column_int64(st, 1);
            if (!location || sqlite3_column_bytes(st, 0) != (int)strlen(location) || size <= 0) { rc = SQLITE_CORRUPT; break; }
            if (!base[0] && (rc = media_index_base_read(db, base)) != SQLITE_OK) break;
            char path[MEDIA_PATH_MAX];
            if (media_index_path(base, location, path)) { rc = SQLITE_MISMATCH; break; }
            struct file_io_info info;
            if (file_io_inspect(path, 1, &info) || info.type != FILE_IO_REGULAR || info.size != size) {
                DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "%s: discovery indexed copy unavailable ch=%s path=%s", MD_ID, data->channel, path);
            } else {
                data->offer.available[i / 8] |= (uint8_t)(1u << (i % 8));
                data->found++;
            }
            rc = sqlite3_step(st);
        }
        if (rc == SQLITE_DONE) rc = sqlite3_reset(st);
    }
    return md_sql_result(db, st, rc ? rc : SQLITE_DONE, "discovery local copies");
}

static int md_discovery_current(struct UTUN_INSTANCE* inst, uint64_t group_id, const struct md_discovery_lookup* data) {
    struct TOPO_GROUP* group = topo_groups_find(inst->topo_groups, group_id);
    return group && group->generation == data->generation && get_time_tb() < data->deadline &&
        topo_group_chat_key_allowed(inst, group_id, data->request.requester);
}

static int md_discovery_guard(struct md_sql_job* job) {
    return md_discovery_current(job->inst, job->group, (const void*)(job + 1));
}

/* Уведомления не ждут освобождения очереди надёжной выдачи. */
static void md_reply_send(struct media_delivery_ctx* md, uint64_t group, const uint8_t peer[32],
                          const void* data, size_t len, uint64_t deadline) {
    if (get_time_tb() >= deadline) {
        DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "media: expired %s", md_subcmd_name(*(const uint8_t*)data));
        return;
    }
    md_send_key(md->inst,group,peer,data,len,0);
}

static void md_discovery_reply(struct UTUN_INSTANCE* inst, uint64_t group_id, const struct md_discovery_lookup* data) {
    if (!md_discovery_current(inst, group_id, data)) return;
    DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "%s: discovery local copies group=%llx found=%u/%u", MD_ID,
        (unsigned long long)group_id, data->found, data->request.count);
    struct media_pkt_discovery_offer offer = data->offer;
    int found = data->found;
    for (struct ll_entry* e = inst->md.downloads ? inst->md.downloads->head : NULL; e; e = e->next) {
        struct media_download* dl = (void*)e->data;
        if (dl->group_id != group_id || dl->preparing) continue;
        for (unsigned i = 0; i < data->request.count; i++) {
            if (memcmp(dl->media_id, data->items[i].media_id, 16) || memcmp(dl->content_hash, data->items[i].content_hash, 32)) continue;
            for (int bi = 0; bi < dl->num_blocks; bi++) if (dl->blocks[bi].source && dl->blocks[bi].bytes_received) {
                offer.available[i / 8] |= 1u << (i % 8); found++; break;
            }
        }
    }
    if (found) md_reply_send(&inst->md, group_id, data->request.requester, &offer, sizeof(offer), data->deadline);
}

static void md_discovery_done(struct md_sql_job* job, const struct db_async_result* result) {
    if (!result->status) md_discovery_reply(job->inst, job->group, (const void*)(job + 1));
}

static void md_discovery_recv(const uint8_t* uuid, const uint8_t* bytes, uint16_t len, void* arg) {
    struct TOPO_GROUP* group = arg;
    struct UTUN_INSTANCE* inst = group->instance;
    if (!inst->md.initialized || len < sizeof(md_discovery_tag) || memcmp(bytes, md_discovery_tag, sizeof(md_discovery_tag))) return;
    const uint8_t* key = topo_group_wire_id(group);
    const struct media_discovery_request* request = (const void*)bytes;
    if (len < sizeof(*request) || !request->count || request->count > MEDIA_DISCOVERY_MAX_FILES ||
        len != sizeof(*request) + request->count * sizeof(struct media_discovery_item) + SC_SIGN_SIZE ||
        !key || memcmp(request->group_ed, key, 32) || memcmp(request->request_id, uuid, 16) ||
        !memcmp(request->requester, inst->my_ed25519_pubkey, 32) ||
        !topo_group_chat_key_allowed(inst, group->group_id, request->requester) ||
        sc_ed25519_verify(request->requester, bytes, len - SC_SIGN_SIZE, bytes + len - SC_SIGN_SIZE) != SC_OK) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: discovery rejected ch=%s bytes=%u", MD_ID, group->channel_id, len); return;
    }
    struct md_discovery_lookup lookup = {.request=*request,.generation=group->generation,.deadline=get_time_tb() + MEDIA_DISCOVERY_TIMEOUT_TB};
    memcpy(lookup.items, bytes + sizeof(*request), request->count * sizeof(*lookup.items));
    lookup.offer.subcmd = MEDIA_SUBCMD_DISCOVERY_OFFER;
    memcpy(lookup.offer.request_id, uuid, 16);
    memcpy(lookup.self, inst->my_ed25519_pubkey, 32);
    strcpy(lookup.channel, group->channel_id);
    if (db_async_can_write(inst->db_worker)) {
        struct md_sql_job* job = md_sql_new(&inst->md, group->group_id, sizeof(lookup),
            "media discovery", DB_ASYNC_READ, md_discovery_read, md_discovery_done);
        if (!job) return;
        memcpy(job + 1, &lookup, sizeof(lookup)); job->guard = md_discovery_guard; job->no_retry = 1;
        md_sql_dispatch(job);
    } else if (inst->md.db && !md_discovery_read(inst->md.db, &lookup))
        md_discovery_reply(inst, group->group_id, &lookup);
}

int media_delivery_group_init(struct TOPO_GROUP* group) {
    if (broadcast_add_cbk(group, md_discovery_recv, group)) return -1;
    topo_group_add_node_cbk(group, media_download_route_changed, NULL);
    return 0;
}

static void md_handle_serve_reg(struct media_delivery_ctx* md, uint64_t group_id, const uint8_t ed[32],
                                 const uint8_t* data, size_t len) {
    const struct media_pkt_serve_reg* pkt = (const void*)data;
    const uint8_t* group_ed = md_group_key(md->inst, group_id);
    if (len != sizeof(*pkt) || !group_ed || memcmp(pkt->group_ed, group_ed, 32)) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: SERVE_REG invalid size/group bytes=%zu group=%llx", MD_ID, len,
                   (unsigned long long)group_id); return;
    }

    if (!md->served_nodes) {
        md->served_nodes = queue_new(md->inst->ua, 64, offsetof(struct media_served_node, group_id), 40, "md_served");
        if (!md->served_nodes) { DEBUG_ERROR(DEBUG_CATEGORY_GENERAL, "%s: queue_new(served_nodes) failed", MD_ID); return; }
    }
    uint8_t key[40]; md_peer_key(key, group_id, ed);
    struct ll_entry* e = queue_find_data_by_index(md->served_nodes, key);
    if (!e) {
        struct ll_entry* qe = queue_entry_new(sizeof(struct media_served_node));
        if (!qe) { DEBUG_ERROR(DEBUG_CATEGORY_GENERAL, "%s: queue_entry_new(served_node) failed", MD_ID); return; }
        struct media_served_node* sn = (struct media_served_node*)qe->data;
        memset(sn, 0, sizeof(*sn));
        sn->group_id = group_id; memcpy(sn->peer_ed, ed, sizeof(sn->peer_ed));
        sn->joined_at = (int64_t)time(NULL);
        queue_data_put_with_index(md->served_nodes, qe);
    }

    DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "%s: SERVE_REG peer=%s group=%016llx",
               MD_ID, sc_public_key_hex(ed, (char[65]){0}), (unsigned long long)group_id);
}

static void md_handle_query(struct media_delivery_ctx* md, uint64_t group_id, const uint8_t peer[32],
                             const uint8_t* data, size_t len) {
    if (len < MEDIA_QUERY_HDR_SIZE) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: short QUERY bytes=%zu", MD_ID, len); return;
    }
    const struct media_pkt_query* q = (const struct media_pkt_query*)data;
    if (!q->num_blocks || q->num_blocks > MEDIA_QUERY_MAX_BLOCKS || (q->num_blocks < 32 && (q->seek >> q->num_blocks))
        || len != MEDIA_QUERY_HDR_SIZE + (size_t)q->num_blocks * 16) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: invalid QUERY blocks=%u bytes=%zu", MD_ID, q->num_blocks, len); return;
    }
    if (!topo_group_chat_key_allowed(md->inst, group_id, peer)) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: QUERY denied group=%llx peer=%s", MD_ID,
            (unsigned long long)group_id, sc_public_key_hex(peer, (char[65]){0})); return;
    }
    if (db_async_can_write(md->inst->db_worker)) { md_query_submit(md, group_id, peer, q); return; }
    uint8_t response[MEDIA_QUERY_RESP_HDR_SIZE + MEDIA_QUERY_MAX_BLOCKS * sizeof(struct media_pkt_query_resp_entry)] = {0};
    struct media_pkt_query_resp* r = (struct media_pkt_query_resp*)response;
    r->subcmd = MEDIA_SUBCMD_QUERY_RESP;
    memcpy(r->media_id, q->media_id, 16); memcpy(r->request_id, q->request_id, 16);
    r->num_blocks = q->num_blocks;
    struct media_pkt_query_resp_entry* results = (struct media_pkt_query_resp_entry*)(response + MEDIA_QUERY_RESP_HDR_SIZE);
    for (unsigned i = 0; i < q->num_blocks; i++) {
        memcpy(results[i].block_id, data + MEDIA_QUERY_HDR_SIZE + i * 16, 16);
        unsigned turn = md_query_turn(md,group_id,q->media_id,results[i].block_id);
        if (!md->db || md_query_rotated(md->db, md->inst->my_ed25519_pubkey, topo_groups_channel(md->inst->topo_groups, group_id),
                                        peer, q->media_id, &results[i], turn)) {
            DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "%s: QUERY batch failed group=%016llx block=%u db=%p",
                        MD_ID, (unsigned long long)group_id, i, (void*)md->db);
            r->status = MEDIA_QUERY_DB_ERROR; r->num_blocks = 0; break;
        }
    }
    for (unsigned i = 0; i < r->num_blocks; i++)
        if (q->seek & (1u<<i)) md_introduce(md,group_id,peer,q->media_id,results+i);
    int rc = md_send_key(md->inst, group_id, peer, response,
                     MEDIA_QUERY_RESP_HDR_SIZE + (size_t)r->num_blocks * sizeof(*results), 1);
    DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "%s: QUERY peer=%s group=%016llx blocks=%u status=%u send=%d",
                MD_ID, sc_public_key_hex(peer, (char[65]){0}), (unsigned long long)group_id, q->num_blocks, r->status, rc);
}

/* Локальное HAVE/PROCESSING проходит тот же merge, что и страница, с самостоятельным commit. */
static void md_handle_announcement(struct media_delivery_ctx* md, uint64_t group_id, const uint8_t peer_ed[32],
                                    const uint8_t* data, size_t len, int status) {
    const char* channel = topo_groups_channel(md->inst->topo_groups, group_id);
    if (len != MEDIA_HAVE_BLOCK_SIZE || !topo_group_chat_key_allowed(md->inst, group_id, peer_ed) ||
        group_policy_member_role_key(md->inst, channel, md->inst->my_ed25519_pubkey, GROUP_MEMBER_SUPERNODE) != 1) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: rejected announcement group=%llx peer=%s bytes=%zu", MD_ID,
                   (unsigned long long)group_id, sc_public_key_hex(peer_ed, (char[65]){0}), len); return;
    }
    const struct media_pkt_have_block* hb = (const struct media_pkt_have_block*)data;
    const uint8_t* group_ed = md_group_key(md->inst, group_id);
    if (!group_ed || memcmp(hb->group_ed, group_ed, 32) || hb->timestamp < 0) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: announcement group/timestamp mismatch", MD_ID); return;
    }
    struct media_pkt_sync_entry row = {0};
    memcpy(row.block_id, hb->block_id, 16); memcpy(row.holder, peer_ed, sizeof(row.holder));
    md_write_le(&row.chunk, hb->chunk, 4); md_write_le(&row.timestamp, (uint64_t)hb->timestamp, 8);
    memcpy(&row.version, &hb->version, 8); row.status = status; memcpy(row.signature, hb->signature, 64);
    if (md_holder_verify(md, group_id, &row)) return;
    if (db_async_can_write(md->inst->db_worker)) { md_announce_submit(md, group_id, peer_ed, hb, &row, status); return; }
    int changed = -1;
    if (!md_sql_begin(md->db, "BEGIN IMMEDIATE")) {
        changed = md_ba_merge(md->db, topo_groups_channel(md->inst->topo_groups, group_id), &row);
        if (changed < 0 || md_sql_exec(md->db, "COMMIT")) {
            md_sql_rollback(md->db); changed = -1;
        }
    }
    if (status) {
        struct media_pkt_have_block_ack ack = {.subcmd = MEDIA_SUBCMD_HAVE_BLOCK_ACK,
            .status = changed < 0 ? 2 : changed ? 0 : 1};
        memcpy(ack.media_id, hb->media_id, 16); memcpy(ack.block_id, hb->block_id, 16);
        md_send_key(md->inst, group_id, peer_ed, (const uint8_t*)&ack, sizeof(ack), 1);
    }
    DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "%s: announcement group=%llx holder=%s status=%d changed=%d",
                MD_ID, (unsigned long long)group_id, sc_public_key_hex(peer_ed, (char[65]){0}), status, changed);
    if (changed > 0) md_repl_notify(md, group_id);
}

/* До выделения контекста проверяем точный формат и подписанные роли именно router-группы. */
static void md_handle_sync_req(struct media_delivery_ctx* md, uint64_t group_id, const uint8_t from_ed[32],
                               const uint8_t* data, size_t len) {
    if (len != MEDIA_SYNC_REQ_SIZE) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: malformed SYNC_REQ bytes=%zu", MD_ID, len); return;
    }
    const struct media_pkt_sync_req* q = (const struct media_pkt_sync_req*)data;
    if (md_read_le(&q->after_id, 8) > INT64_MAX) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: invalid SYNC_REQ cursor", MD_ID); return;
    }
    struct media_super_peer* peer = md_super_peer_add(md, from_ed, group_id);
    if (!peer) return;
    u_free(peer->response_page); peer->response_page = NULL; peer->response_size = 0;
    peer->response = *q; peer->response_pending = 1;
    md_super_connect(md, from_ed, group_id);
    md_repl_schedule(peer);
}

/* Ошибка/дубликат не меняет ожидающий запрос. Только полный commit открывает следующую страницу. */
static void md_handle_sync_resp(struct media_delivery_ctx* md, uint64_t group_id, const uint8_t from_ed[32],
                                const uint8_t* data, size_t len) {
    if (len < MEDIA_SYNC_RESP_HDR_SIZE) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: short SYNC_RESP bytes=%zu", MD_ID, len); return;
    }
    const struct media_pkt_sync_resp* r = (const struct media_pkt_sync_resp*)data;
    struct media_super_peer* peer = md_super_peer_find(md, from_ed, group_id);
    if (!peer || !peer->request_pending || memcmp(r->request_id, peer->request.request_id, 16)) {
        DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "%s: stale SYNC_RESP group=%llx peer=%s uuid=%02x%02x", MD_ID,
                    (unsigned long long)group_id, sc_public_key_hex(from_ed, (char[65]){0}), r->request_id[0], r->request_id[1]); return;
    }
    unsigned count = (unsigned)md_read_le(&r->num_entries, 2);
    uint64_t from = md_read_le(&r->from_id, 8), next = md_read_le(&r->next_id, 8);
    static const uint8_t zero[16] = {0};
    if (count > MEDIA_SYNC_MAX_ENTRIES || len != sizeof(*r) + count * sizeof(struct media_pkt_sync_entry)
        || r->more > 1 || r->status > MEDIA_SYNC_CURSOR_INVALID || !memcmp(r->source_epoch, zero, 16)) goto malformed;
    if (r->status != MEDIA_SYNC_OK) {
        if (count || r->more || from || next) goto malformed;
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: SYNC error group=%llx peer=%s status=%u uuid=%02x%02x",
                   MD_ID, (unsigned long long)group_id, sc_public_key_hex(from_ed, (char[65]){0}),
                   r->status, r->request_id[0], r->request_id[1]);
        if (r->status == MEDIA_SYNC_CURSOR_INVALID) {
            if (memcmp(r->source_epoch, peer->request.source_epoch, 16)) goto malformed;
            if (db_async_can_write(md->inst->db_worker)) { md_repl_merge_submit(peer, r, NULL, 0, 1); return; }
            if (md_sql_begin(md->db, "BEGIN IMMEDIATE")) return;
            sqlite3_stmt* st = NULL;
            int rc = sqlite3_prepare_v2(md->db, "DELETE FROM super_sync WHERE group_id=? AND peer=?", -1, &st, NULL);
            if (rc == SQLITE_OK) rc = sqlite3_bind_text(st, 1, topo_groups_channel(md->inst->topo_groups, group_id), -1, SQLITE_STATIC);
            if (rc == SQLITE_OK) rc = sqlite3_bind_blob(st, 2, from_ed, 32, SQLITE_STATIC);
            if (rc == SQLITE_OK) rc = sqlite3_step(st);
            if (md_sql_finish(md->db, st, rc, "reset ahead cursor") || md_sql_exec(md->db, "COMMIT")) {
                md_sql_rollback(md->db); return;
            }
            peer->request_pending = peer->request_send = 0;
            peer->timeout_tb = MEDIA_REPL_TIMEOUT_MAX_TB;
            peer->deadline_tb = get_time_tb() + peer->timeout_tb;
        }
        return;
    }
    uint64_t expected = memcmp(r->source_epoch, peer->request.source_epoch, 16)
        ? 0 : md_read_le(&peer->request.after_id, 8);
    if (from != expected || next < from || next > INT64_MAX || (r->more && count != MEDIA_SYNC_MAX_ENTRIES)) goto malformed;
    const struct media_pkt_sync_entry* rows = (const struct media_pkt_sync_entry*)(data + sizeof(*r));
    uint64_t last = from;
    for (unsigned i = 0; i < count; i++) {
        uint64_t id = md_read_le(&rows[i].id, 8);
        if (id <= last || id > next || !memcmp(rows[i].holder, (const uint8_t[32]){0}, sizeof(rows[i].holder))
            || md_read_le(&rows[i].timestamp, 8) > INT64_MAX || rows[i].status > 1) goto malformed;
        for (unsigned j = 0; j < i; j++) {
            if (memcmp(rows[i].block_id, rows[j].block_id, 16)) continue;
            if (!memcmp(rows[i].holder, rows[j].holder, sizeof(rows[i].holder))) goto malformed;
        }
        if (md_holder_verify(md, group_id, &rows[i])) return;
        last = id;
    }
    if (r->more && last != next) goto malformed;
    if (db_async_can_write(md->inst->db_worker)) { md_repl_merge_submit(peer, r, rows, count, 0); return; }
    if (md_sql_begin(md->db, "BEGIN IMMEDIATE")) return;
    int changed = 0;
    for (unsigned i = 0; i < count; i++) {
        if (!memcmp(rows[i].holder, md->inst->my_ed25519_pubkey, sizeof(rows[i].holder))) continue;
        int applied = md_ba_merge(md->db, topo_groups_channel(md->inst->topo_groups, group_id), &rows[i]);
        if (applied < 0) { md_sql_rollback(md->db); return; }
        changed += applied;
    }
    sqlite3_stmt* st = NULL;
    int rc = sqlite3_prepare_v2(md->db, "INSERT OR REPLACE INTO super_sync"
        "(group_id,peer,source_epoch,last_recv_id) VALUES(?,?,?,?)", -1, &st, NULL);
    if (rc == SQLITE_OK) rc = sqlite3_bind_text(st, 1, topo_groups_channel(md->inst->topo_groups, group_id), -1, SQLITE_STATIC);
    if (rc == SQLITE_OK) rc = sqlite3_bind_blob(st, 2, from_ed, 32, SQLITE_STATIC);
    if (rc == SQLITE_OK) rc = sqlite3_bind_blob(st, 3, r->source_epoch, 16, SQLITE_STATIC);
    if (rc == SQLITE_OK) rc = sqlite3_bind_int64(st, 4, (sqlite3_int64)next);
    if (rc == SQLITE_OK) rc = sqlite3_step(st);
    if (md_sql_finish(md->db, st, rc, "save RX cursor") || md_sql_exec(md->db, "COMMIT")) {
        md_sql_rollback(md->db); return;
    }
    DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "%s: SYNC committed group=%llx peer=%s uuid=%02x%02x epoch=%02x%02x from=%llu next=%llu n=%u changed=%d more=%u dirty=%u",
                MD_ID, (unsigned long long)group_id, sc_public_key_hex(from_ed, (char[65]){0}), r->request_id[0], r->request_id[1],
                r->source_epoch[0], r->source_epoch[1], (unsigned long long)from, (unsigned long long)next,
                count, changed, r->more, peer->dirty);
    int again = r->more || peer->dirty;
    peer->request_pending = peer->request_send = 0; peer->timeout_tb = MEDIA_REPL_TIMEOUT_TB;
    peer->deadline_tb = get_time_tb() + MEDIA_REPL_POLL_TB;
    if (changed) md_repl_notify(md, group_id);
    if (again) {
        if (md_repl_request(peer)) peer->deadline_tb = get_time_tb() + peer->timeout_tb;
        else md_repl_schedule(peer);
    }
    return;
malformed:
    DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: malformed SYNC_RESP group=%llx peer=%s bytes=%zu count=%u status=%u",
               MD_ID, (unsigned long long)group_id, sc_public_key_hex(from_ed, (char[65]){0}), len, count, r->status);
}

/* CM владеет путём целиком: raw ETCP DOWN не отменяет исправный непрямой путь. */
static void md_super_conn_cb(struct CONN_MGR_HANDLE* h, const uint8_t ed[32], uint64_t group_id,
                              enum conn_mgr_event event, void* arg) {
    struct media_super_peer* peer = arg; struct media_delivery_ctx* md = peer->md;
    if (!md->initialized) return;
    if (!h || peer->connection != h || peer->group_id != group_id) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: stale replication CM callback", MD_ID); return;
    }
    DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "%s: replication CM group=%llx peer=%s event=%d", MD_ID,
                (unsigned long long)group_id, sc_public_key_hex(peer->peer_ed, (char[65]){0}), event);
    peer->connected = event == CONN_EVENT_UP;
    peer->request_pending = peer->request_send = 0;
    if (event == CONN_EVENT_UP) {
        peer->timeout_tb = MEDIA_REPL_TIMEOUT_TB;
        if (md_repl_request(peer)) peer->deadline_tb = get_time_tb() + peer->timeout_tb;
        md_repl_schedule(peer);
        return;
    }
    peer->response_pending = 0;
    DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: replication path unavailable group=%llx peer=%s event=%d", MD_ID,
               (unsigned long long)group_id, sc_public_key_hex(peer->peer_ed, (char[65]){0}), event);
    etcp_router_cancel_send_ready(&peer->waiter);
    if (peer->pump) { uasync_call_soon_cancel(md->inst->ua, peer->pump); peer->pump = NULL; }
    if (event == CONN_EVENT_TIMEOUT) {
        if (peer->connection) conn_mgr_close(peer->connection);
        peer->connection = NULL; peer->deadline_tb = get_time_tb() + peer->timeout_tb;
    }
}

/* ── handle incoming BLOCK_REQ (admission control + streaming) ── */

#define MD_TX_HISTORY (ROUTER_MAX_INFLIGHT + ROUTER_MAX_SEND_Q_PACKETS)
/* Все запросы блока от одного получателя делят лимит и паузу. */
/* Резерв удерживает источник и одно место до встречи BLOCK_REQ и локального UP.
 * В списки активных потоков, рекомендации и замеры скорости он не попадает. */
struct md_reservation {
    struct md_reservation* next;
    struct md_tx_slot* slot;
    struct media_block_source* source;
    uint8_t peer[32], lanes;
    uint64_t deadline;
    void* timer;
    struct media_pkt_block_req request, confirm;
};

struct md_tx_slot {
    uint8_t id[16];
    struct md_reservation* reservation;
    struct media_delivery_ctx* md;
    struct CONN_MGR_HANDLE* cm; // Общий для всех полос блока у этого получателя.
    int up;
    unsigned refs;
    uint64_t paused_at, retry_probe, measured;
    int indexed;
    struct { uint32_t seq, bytes, offset, serial; } packets[MD_TX_HISTORY]; // Общая история DATA всех UUID слота.
    unsigned head, pending, unacked;
    unsigned turn; // Номер последнего DATA в общем окне всех запросов слота.
    uint64_t epoch, sample_bytes, last_ack_tb;
    uint64_t traced_us; // Один снимок ожидания на слот за интервал стенда.
};

/* Список живёт ровно столько, сколько конкретный запрос первой ветви.
 * Адрес и UUID позволяют пригласить получателя напрямую, минуя очередь ретранслятора. */
struct md_seed_child {
    struct md_seed_child* next;
    uint8_t peer[32], id[16], lanes;
    struct md_piece_map acked;
    uint64_t invited_tb[MEDIA_LANES]; // Пауза между приглашениями по одной и той же полосе.
};

struct stream_ctx {
    struct md_tx_slot* slot;
    struct md_plan_watch watch[MEDIA_LANES]; // Отдельно по полосам этого запроса, даже если слот общий.
    struct media_plan_lag lag;       // Одно самое длительное отставание за срез.
    uint64_t peer_epoch;
    unsigned credit_waits; // Число остановок из-за лимита незавершённых DATA.
    unsigned turn; // Номер своего последнего DATA. Ноль до первой отправки.
    unsigned yields, splits; // Уступили ход другому запросу и отправили одну часть вместо двух.
    uint64_t blocked_at; // BOOTTIME в мкс.
    int starved; // В этом интервале ждали вышестоящий источник.
    int planned; // Резерв по входу до первых байтов. Короткий таймаут готовой части здесь неприменим.
    struct stream_ctx* next;
    struct media_delivery_ctx* md;
    struct media_block_source* source;
    uint64_t group_id;
    uint8_t dst_ed[32]; /* Канал, зарезервированный при принятии запроса. */
    uint8_t transfer_id[16];
    uint32_t offset, start_offset, end;
    uint8_t lanes, next_lane; // Маска запроса и справедливый обход всех готовых полос.
    struct md_piece_map base; // from[] в момент открытия, для расчёта полезной скорости.
    uint64_t lane_ack[MEDIA_LANES]; // Последнее подтверждение своей части по каждой полосе, 0,1 мс.
    struct md_piece_map acked; // Префикс получателя по ACK именно этого UUID, включая запрошенную стартовую позицию.
    uint32_t serial;            // Локальный номер выдачи в общей истории слота.
    uint64_t started_tb; // Начало выдачи.
    struct md_seed_child* children; // Только у автора, непосредственные получатели следующего узла.
    uint32_t reported; // Сколько байтов продвижения уже сообщили автору.
    struct {
        uint64_t lag_tb, retry_tb, until_tb; // Начало отставания, следующий поиск, срок предложения.
        uint64_t held_tb; // Начало паузы старой выдачи, чтобы не считать её простоем пути.
        uint32_t offer, incoming; // Номер предложения у прежней выдачи и ссылка на него у новой.
        uint8_t lane, held, pending; // Искомая полоса (маска), её пауза, новый REQ ждёт подключения или ACK.
        uint8_t waiting; // Отставание уже обнаружено, подходящего адресата ещё нет.
        uint8_t continuation[16]; // Один UUID для быстрого предложения от ретранслятора и подтверждения автора.
        uint8_t peer[32]; // Кому автор разрешил запросить продолжение.
    } move;
    struct md_piece_map cursor; // Уже отправлено в каждой полосе с учётом начальной позиции.
    uint8_t* buffer;                 /* Последовательное чтение только доступного префикса. */
    uint32_t read_start, read_end;   /* Полуинтервал блока, уже прочитанный в buffer. */
    uint64_t wait_since_us; // Начало ожидания по этому UUID, ноль вне ожидания.
    uint64_t source_us, router_wait_us, credit_wait_us; // Данные на диске, место в router и окно DATA слота.
    enum { MD_TX_WAIT_SOURCE, MD_TX_WAIT_ROUTER, MD_TX_WAIT_CREDIT } wait_reason;
    uint64_t last_progress_tb;
    void* pump;
    void* timer;
    struct queue_waiter_handle waiter;
};

/* Диапазоны живут до DONE, сведения об узле остаются подсказкой и после закрытия потока. */
struct md_directory {
    struct md_directory* next;
    uint64_t group, generation, updated;
    uint8_t peer[32];
    struct media_pkt_status status;
};

static void md_status_receive(struct media_delivery_ctx* md, uint64_t group, const uint8_t peer[32],
                              const uint8_t* data, size_t len) {
    const struct media_pkt_status* status = (const void*)data;
    struct TOPO_GROUP* g = topo_groups_find(md->inst->topo_groups, group);
    if (!g || len != sizeof(*status) || !status->blocks || status->blocks > 100 ||
        !topo_group_chat_key_allowed(md->inst, group, peer)) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "swarm invalid status bytes=%zu", len); return;
    }
    unsigned count = 0;
    struct md_directory** slot = &md->directory;
    while (*slot && ((*slot)->group != group || memcmp((*slot)->peer, peer, 32) ||
                     memcmp((*slot)->status.media_id, status->media_id, 16))) {
        slot = &(*slot)->next; count++;
    }
    struct md_directory* item = *slot;
    if (item) *slot = item->next;
    else if (count >= 4096) {
        slot = &md->directory;
        while ((*slot)->next) slot = &(*slot)->next;
        item = *slot; *slot = NULL;
    } else item = u_malloc(sizeof(*item));
    if (!item) { DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "swarm directory allocation failed"); return; }
    item->group = group; item->generation = g->generation; item->updated = get_time_tb();
    memcpy(item->peer, peer, 32); item->status = *status;
    item->next = md->directory; md->directory = item;
    DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "swarm status peer=%.12s blocks=%u active=%02x partial=%02x ready=%02x",
        sc_public_key_hex(peer, (char[65]){0}), status->blocks, status->active[0], status->partial[0], status->ready[0]);
}

/* Новая выдача занимает один слот. Запросы к уже открытому слоту проверяются отдельно. */
static int md_admit(struct media_delivery_ctx* md) {
    if (md->tx.used_slots < md->tx.limit) return 1;
    md->tx.demand_until = get_time_us() + 3000000;
    return 0;
}

/* ACK накопительный, следующий seq после подтверждённых. Учитываем только
 * собственные DATA выдачи, даже если на том же канале идут другие блоки. */
static void md_tx_ack(struct stream_ctx* stream, uint64_t epoch, uint32_t next) {
    struct md_tx_slot* s = stream->slot;
    if (epoch != s->epoch) {
        if (s->epoch) stream->md->tx.changed = 1;
        s->epoch = epoch;
        s->head = s->pending = s->unacked = 0;
        s->sample_bytes = s->last_ack_tb = 0;
    }
    while (s->pending && (int32_t)(next - s->packets[s->head].seq) > 0) {
        if (!s->last_ack_tb && stream->source->author_size)
            MD_EVENT(stream->transfer_id,"author_window","epoch=%llu min_bytes=%u unacked=%u",
                     (unsigned long long)epoch,2u*MEDIA_BLOCK_DATA_MAX,s->unacked);
        s->last_ack_tb = get_time_tb();
        // Слот общий для нескольких UUID. Запоздалый ACK закрытого UUID не продвигает новый запрос.
        uint32_t serial = s->packets[s->head].serial;
        struct stream_ctx* owner_stream = stream;
        if (serial != stream->serial) {
            owner_stream = stream->md->streams;
            while (owner_stream && owner_stream->serial != serial) owner_stream = owner_stream->next;
        }
        uint32_t begin = s->packets[s->head].offset, end = begin+s->packets[s->head].bytes;
        if (owner_stream && owner_stream->slot == s) {
            md_ack_range(&owner_stream->acked,begin,end);
            unsigned first = begin/MEDIA_PIECE_BYTES % MEDIA_LANES, last = (end-1)/MEDIA_PIECE_BYTES % MEDIA_LANES;
            owner_stream->lane_ack[first] = owner_stream->lane_ack[last] = s->last_ack_tb;
        }
        if (stream->source->author_size) {
            const struct media_block_source* src = stream->source;
            struct md_swarm* owner = md_swarm_get(stream->md,stream->group_id,src->media_id,src->block_id);
            if (owner && !owner->seeded) md_ack_range(&owner->delivered,begin,end);
        }
        s->sample_bytes += s->packets[s->head].bytes;
        s->unacked -= s->packets[s->head].bytes;
        s->head = (s->head + 1) % MD_TX_HISTORY;
        s->pending--;
    }
}

static void md_tx_track(struct stream_ctx* stream, const struct ETCP_ROUTER_CONN* route, uint32_t seq, uint32_t offset, unsigned bytes) {
    struct md_tx_slot* s = stream->slot;
    md_tx_ack(stream, route->reset_id, route->tx_acked);
    if (s->pending == MD_TX_HISTORY) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "TX probe lost ACK history block=%u", stream->source->chunk);
        stream->md->tx.changed = 1;
        s->pending = s->unacked = 0;
    }
    unsigned i = (s->head + s->pending++) % MD_TX_HISTORY;
    s->packets[i].serial = stream->serial;
    s->packets[i].seq = seq;
    s->packets[i].offset = offset;
    s->packets[i].bytes = bytes;
    s->unacked += bytes;
}

/* Выдаём только целые готовые части, кроме последней части файла. */
static uint32_t md_lane_ready(const struct media_block_source* src, unsigned lane) {
    uint32_t n = md_lane_size(src->available, lane);
    return n > src->map.bytes[lane] ? n : src->map.bytes[lane];
}

static uint32_t md_part(const struct stream_ctx* s, unsigned i, uint32_t* pos) {
    if (!(s->lanes & ~s->move.held & (1u << i))) return 0;
    uint32_t n = s->cursor.bytes[i], size = s->source->size;
    if (n >= md_lane_size(size, i)) return 0;
    *pos = md_lane_offset(i, n);
    uint32_t count = MEDIA_PIECE_BYTES - n % MEDIA_PIECE_BYTES;
    if (count > size - *pos) count = size - *pos;
    return n + count <= md_lane_ready(s->source, i) ? count : 0;
}

/* Сколько байтов нужно повторить до первой новой готовой части.
 * Если её нет, полоса участвует только в обычном круговом обходе. */
static uint32_t md_repeat_bytes(const struct stream_ctx* s, const struct md_piece_map* sent, unsigned lane) {
    if (!sent) return UINT32_MAX;
    uint32_t end = sent->bytes[lane], cursor = s->cursor.bytes[lane];
    if (cursor >= end) return 0;
    uint32_t ready = md_lane_ready(s->source,lane);
    if (ready < md_lane_size(s->source->size,lane)) ready -= ready % MEDIA_PIECE_BYTES;
    return ready > end ? end-cursor : UINT32_MAX;
}

/* Среди запрошенных полос сначала выдаём новые части, затем догоняем
 * ближайшую новую часть. Без новых данных сохраняем круговой обход. */
static uint32_t md_next_data(const struct stream_ctx* s, const struct md_piece_map* sent, uint32_t* pos, uint32_t* repeat) {
    *pos = s->offset;
    if (!s->lanes) return s->offset < s->source->available ? s->source->available - s->offset : 0;
    unsigned first = s->next_lane;
    unsigned best = 0;
    uint32_t gap = UINT32_MAX, bytes = 0;
    for (unsigned k = 0; k < MEDIA_LANES; k++) {
        unsigned i = (first+k) % MEDIA_LANES;
        uint32_t at, count = md_part(s,i,&at);
        if (!count) continue;
        uint32_t behind = md_repeat_bytes(s,sent,i);
        if (bytes && behind >= gap) continue;
        best = i;
        gap = behind;
        bytes = count;
        *pos = at;
        if (!sent || !gap) break;
    }
    if (!bytes) return 0;
    unsigned j = (best+1) % MEDIA_LANES;
    uint32_t next, second = md_part(s,j,&next);
    if (second && next == *pos+bytes && md_repeat_bytes(s,sent,j) <= gap) bytes += second;
    if (repeat) *repeat = gap;
    return bytes;
}

// Пакет в очереди ещё не означает, что получатель принял и записал конец полосы.
static void md_forwarded(struct md_swarm* swarm, const struct stream_ctx* s, unsigned i) {
    if (s->source->author_size) {
        swarm->partial_at[i] = 0;
    }
    if (swarm->forwarded_until[i] > get_time_tb() && memcmp(swarm->downstream[i],s->dst_ed,32))
        swarm->second_until[i] = swarm->forwarded_until[i];
    swarm->forwarded_until[i] = get_time_tb()+300000;
    memcpy(swarm->downstream[i],s->dst_ed,32);
    swarm->downstream_ack.bytes[i] = s->acked.bytes[i];
    if (s->source->author_size && !swarm->seeded) memcpy(swarm->receipt_id[i],s->transfer_id,16);
}

static void md_advance(struct stream_ctx* s, uint32_t pos, uint32_t count) {
    struct md_swarm* swarm = md_swarm_get(s->md,s->group_id,s->source->media_id,s->source->block_id);
    while (count) {
        unsigned i = pos / MEDIA_PIECE_BYTES % MEDIA_LANES;
        unsigned n = MEDIA_PIECE_BYTES - pos % MEDIA_PIECE_BYTES;
        if (n > count) n = count;
        s->cursor.bytes[i] += n;
        if (swarm && s->source->author_size && !swarm->seeded && !s->move.incoming) {
            swarm->partial_at[i] = get_time_tb();
            memcpy(swarm->downstream[i],s->dst_ed,32);
            swarm->downstream_ack.bytes[i] = s->acked.bytes[i];
        }
        if (swarm && s->cursor.bytes[i] > swarm->sent.bytes[i]) swarm->sent.bytes[i] = s->cursor.bytes[i];
        if (swarm && s->cursor.bytes[i] == md_lane_size(s->source->size,i)) md_forwarded(swarm,s,i);
        s->next_lane = (i+1) % MEDIA_LANES;
        pos += n;
        count -= n;
    }
}

// До первого повтора учитываем ACK каждого диапазона. Квитанция о записи
// закрывает всю полосу, даже если исходящий слот уже освобождён к моменту ACK.
static void md_seed_update(struct media_delivery_ctx* md, struct md_swarm* s) {
    if (s->seeded || !s->author_size) return;
    uint64_t delivered = 0, stored = 0;
    for (struct md_swarm* p = md->swarms; p; p = p->next) {
        if (p->group != s->group || p->generation != s->generation || memcmp(p->media,s->media,16) || !p->required) continue;
        for (unsigned i = 0; i < MEDIA_LANES; i++) {
            if (p->confirmed & (1u<<i)) stored += md_lane_size(p->size,i);
            else delivered += p->delivered.bytes[i];
        }
    }
    delivered += stored;
    if (stored == s->author_size) {
        MD_SEARCH(s->media,s->chunk,"seeded","stored=%llu",(unsigned long long)stored);
    } else {
        if (s->early || !md_seed_ready(delivered,s->author_size)) return;
        MD_SEARCH(s->media,s->chunk,"seed_volume","delivered=%llu size=%llu early=1",
                  (unsigned long long)delivered,(unsigned long long)s->author_size);
    }
    for (struct md_swarm* p = md->swarms; p; p = p->next) {
        if (p->group != s->group || p->generation != s->generation || memcmp(p->media,s->media,16)) continue;
        p->early = 1;
        p->seeded = stored == s->author_size;
    }
}

/* CANCEL и LANE_STORED могут прийти после освобождения слота. Новую запись не создаём. */
static struct md_swarm* md_pending_seed(struct media_delivery_ctx* md, uint64_t group, const struct media_pkt_cancel* msg) {
    struct TOPO_GROUP* g = topo_groups_find(md->inst->topo_groups,group);
    if (!g) return NULL;
    struct md_swarm* s = md->swarms;
    while (s && (s->group != group || s->generation != g->generation || s->chunk != msg->chunk ||
                 memcmp(s->media,msg->media_id,16) || memcmp(s->block,msg->block_id,16))) s = s->next;
    return s && s->required && !s->seeded ? s : NULL;
}

static int md_receipt_matches(const struct md_swarm* s, unsigned i, const uint8_t peer[32], const uint8_t id[16]) {
    return s->forwarded_until[i] && !memcmp(s->downstream[i],peer,32) && !memcmp(s->receipt_id[i],id,16);
}

static void md_lane_stored(struct media_delivery_ctx* md, uint64_t group, const uint8_t peer[32], const uint8_t* data, size_t len) {
    const struct media_pkt_cancel* ack = (const void*)data;
    if (len != sizeof(*ack) || !ack->lanes) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA,"swarm invalid LANE_STORED bytes=%zu",len);
        return;
    }
    struct md_swarm* s = md_pending_seed(md,group,ack);
    if (!s) {
        DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA,"swarm obsolete receipt block=%u",ack->chunk);
        return;
    }
    for (unsigned i = 0; i < MEDIA_LANES; i++) {
        if (!(ack->lanes & (1u<<i))) continue;
        if (!md_receipt_matches(s,i,peer,ack->transfer_id)) {
            DEBUG_WARN(DEBUG_CATEGORY_MEDIA,"swarm unmatched receipt block=%u lane=%u id=%s",ack->chunk,i,PROFILE_UUID(ack->transfer_id));
            return;
        }
    }
    for (unsigned i = 0; i < MEDIA_LANES; i++) {
        if (!(ack->lanes & (1u<<i))) continue;
        s->downstream_ack.bytes[i] = md_lane_size(s->size,i);
        if (!(s->confirmed & (1u<<i))) s->forwarded_until[i] = get_time_tb()+300000;
    }
    s->confirmed |= ack->lanes;
    MD_SEARCH(s->media,s->chunk,"stored","id=%s peer=%s mask=%u confirmed=%u required=%u",PROFILE_UUID(ack->transfer_id),
              sc_public_key_hex(peer,(char[65]){0}),ack->lanes,s->confirmed,s->required);
    md_seed_update(md,s);
}

static int md_same_block(const struct stream_ctx* sc, uint64_t group, const struct media_pkt_block_req* req) {
    return sc->group_id == group && sc->source->chunk == req->chunk && !memcmp(sc->source->media_id, req->media_id, 16)
        && !memcmp(sc->source->block_id, req->block_id, 16);
}

static struct md_tx_slot* md_find_slot(struct media_delivery_ctx* md, uint64_t group, const uint8_t peer[32],
                                       const struct media_pkt_block_req* req) {
    for (struct stream_ctx* s = md->streams; s; s = s->next)
        if (md_same_block(s, group, req) && !memcmp(s->dst_ed, peer, 32)) return s->slot;
    return NULL;
}

/* Сначала общий круг активных получателей и копий. Для нескольких окон одного
 * соседа объединяем маски. Список ограничен и не зависит от размера каталога. */
static unsigned md_parts(uint32_t bytes) {
    return (bytes+MEDIA_PIECE_BYTES-1)/MEDIA_PIECE_BYTES;
}

static unsigned md_upstream_parts(const struct media_block_source* src, unsigned lane, const uint8_t peer[32]) {
    const struct md_lane_path* path = src->paths+lane;
    uint32_t key;
    if (path->count < 2 || topo_address_short(peer,&key)) return 0;
    const struct media_lane_hop* hop = path->hops+path->count-2;
    return hop->node == key ? hop->progress & MEDIA_HOP_PARTS : 0;
}

static void md_rr_insert(struct media_alternative* rows, unsigned* count, unsigned limit, const uint8_t cursor[32],
                         const uint8_t key[32], unsigned lanes, const struct md_piece_map* ack, unsigned known) {
    unsigned i = 0;
    int wrapped = memcmp(key,cursor,32) <= 0;
    for (; i < *count; i++) {
        int cmp = memcmp(key,rows[i].peer,32);
        if (!cmp) break;
        int other = memcmp(rows[i].peer,cursor,32) <= 0;
        if (wrapped < other || (wrapped == other && cmp < 0)) break;
    }
    if (i == limit) return;
    if (i == *count || memcmp(rows[i].peer,key,32)) {
        if (*count < limit) (*count)++;
        if (*count > i+1) memmove(rows+i+1,rows+i,(*count-i-1)*sizeof(*rows));
        rows[i] = (struct media_alternative){0};
        memcpy(rows[i].peer,key,32);
    }
    rows[i].lanes |= lanes;
    for (unsigned j = 0; j < MEDIA_LANES; j++) {
        if (!(lanes & (1u<<j))) continue;
        unsigned n = ack ? md_parts(ack->bytes[j]) : known;
        if (n > rows[i].parts[j]) rows[i].parts[j] = n;
    }
}

static unsigned md_neighbors(struct media_delivery_ctx* md, uint64_t group, const uint8_t peer[32],
                             const struct media_pkt_block_req* req, struct media_alternative* nodes) {
    struct md_swarm* swarm = md_swarm_get(md,group,req->media_id,req->block_id);
    if (!swarm) return 0;
    unsigned count = 0, limit = req->lanes ? md->suggestions : MD_MAX_RELAY_DOWNSTREAM;
    enum { capacity = 3*MEDIA_LANES + MD_MAX_RELAY_DOWNSTREAM };
    struct media_alternative rows[capacity];
    for (struct stream_ctx* sc = md->streams; sc; sc = sc->next) {
        if (!md_same_block(sc,group,req) || !memcmp(sc->dst_ed,peer,32) || !memcmp(sc->dst_ed,md->inst->my_ed25519_pubkey,32)) continue;
        if (req->lanes && sc->lanes && !(req->lanes & sc->lanes)) continue;
        if (topo_group_chat_key_allowed(md->inst,group,sc->dst_ed))
            md_rr_insert(rows,&count,capacity,swarm->cursor,sc->dst_ed,req->lanes & sc->lanes,&sc->acked,0);
    }
    struct TOPO_GROUP* g = topo_groups_find(md->inst->topo_groups, group);
    uint64_t now = get_time_tb();
    for (unsigned i = 0; i < MEDIA_LANES; i++) {
        if (!(req->lanes & (1u<<i))) continue;
        if (now < swarm->branch_until && (swarm->branches & (1u<<i))) {
            const uint8_t* key = swarm->branch_peer[i];
            if (memcmp(key,peer,32) && memcmp(key,md->inst->my_ed25519_pubkey,32) && topo_group_chat_key_allowed(md->inst,group,key))
                md_rr_insert(rows,&count,capacity,swarm->cursor,key,1u<<i,NULL,0);
        }
        const uint8_t* key = swarm->downstream[i];
        int partial = swarm->partial_at[i] && now < swarm->partial_at[i]+120000 && swarm->sent.bytes[i] > req->from[i];
        if ((swarm->forwarded_until[i] <= now && !partial) || !memcmp(peer,key,32)) continue;
        if (topo_node_best_path(topo_node_find_by_ed(g,key)) && topo_group_chat_key_allowed(md->inst,group,key))
            md_rr_insert(rows,&count,capacity,swarm->cursor,key,1u<<i,&swarm->downstream_ack,0);
    }
    unsigned directed = swarm->required && count;
    for (struct md_directory* h = md->directory; h && req->lanes && !directed; h = h->next) {
        if (h->group != group || h->generation != swarm->generation || memcmp(h->status.media_id,req->media_id,16) ||
            req->chunk >= h->status.blocks ||
            !((h->status.ready[req->chunk/8] | (now < h->updated+600000 ? h->status.partial[req->chunk/8] : 0)) & (1u<<(req->chunk%8))) ||
            !memcmp(h->peer,peer,32) || !memcmp(h->peer,md->inst->my_ed25519_pubkey,32)) continue;
        unsigned full = h->status.ready[req->chunk/8] & (1u<<(req->chunk%8));
        if (topo_node_best_path(topo_node_find_by_ed(g,h->peer)) && topo_group_chat_key_allowed(md->inst,group,h->peer))
            md_rr_insert(rows,&count,capacity,swarm->cursor,h->peer,full ? req->lanes : 0,NULL,UINT16_MAX);
    }
    // Если нисходящей ветви нет, подсказываем фактический вход. Через
    // media_download_upstream исключаются пробные окна и сам автор.
    unsigned missing = req->negotiate ? req->lanes : 0;
    for (unsigned j = 0; j < count; j++) missing &= ~rows[j].lanes;
    struct media_block_source* source = missing ? md_block_find(md,group,req->media_id,req->block_id) : NULL;
    for (unsigned i = 0; source && i < MEDIA_LANES; i++) {
        if (!(missing & (1u<<i)) || source->map.bytes[i] <= req->from[i]) continue;
        const uint8_t* key = media_download_upstream(source,i);
        if (key && memcmp(key,peer,32) && topo_group_chat_key_allowed(md->inst,group,key))
            md_rr_insert(rows,&count,capacity,swarm->cursor,key,1u<<i,NULL,md_upstream_parts(source,i,key));
    }
    // Первый адрес следует курсору. Следующие по возможности покрывают другие полосы.
    unsigned need = req->lanes;
    for (unsigned i = 0; i < count && i < limit; i++) {
        unsigned best = i;
        if (i && need && md_lane_count(req->lanes) > 1) {
            for (unsigned j = i+1; j < count; j++)
                if (md_lane_count(rows[j].lanes & need) > md_lane_count(rows[best].lanes & need)) best = j;
        }
        nodes[i] = rows[best];
        need &= ~nodes[i].lanes;
        rows[best] = rows[i];
    }
    unsigned options = count;
    if (count > limit) count = limit;
    if (debug_should_output(DEBUG_LEVEL_DEBUG,DEBUG_CATEGORY_MEDIA)) {
        for (unsigned i = 0; i < count; i++) {
            const struct media_alternative* n = nodes+i;
            MD_SEARCH(req->media_id,req->chunk,"recommend","id=%s receiver=%s peer=%s position=%u count=%u options=%u hint_mask=%u "
                      "parts=%u,%u,%u,%u,%u,%u,%u,%u",PROFILE_UUID(req->transfer_id),sc_public_key_hex(peer,(char[65]){0}),
                      sc_public_key_hex(n->peer,(char[65]){0}),i+1,count,options,n->lanes,n->parts[0],n->parts[1],n->parts[2],
                      n->parts[3],n->parts[4],n->parts[5],n->parts[6],n->parts[7]);
        }
        if (!count) MD_SEARCH(req->media_id,req->chunk,"recommend","id=%s receiver=%s count=0",
                              PROFILE_UUID(req->transfer_id),sc_public_key_hex(peer,(char[65]){0}));
    }
    if (count) memcpy(swarm->cursor,nodes[0].peer,32);
    return count;
}

static unsigned md_recommend(struct media_delivery_ctx* md, uint64_t group, const uint8_t peer[32],
                             const struct media_pkt_block_req* req, int busy, unsigned released) {
    struct media_pkt_block_req query = *req;
    if (released) query.lanes = released;
    uint8_t packet[MEDIA_RELAY_FULL_HDR_SIZE + MD_MAX_RELAY_DOWNSTREAM * sizeof(struct media_alternative)] = {0};
    struct media_pkt_block_relay_full* full = (void*)packet;
    unsigned n = md_neighbors(md,group,peer,&query,full->neighbors);
    if (!n && !released) return 0;
    full->subcmd = busy ? MEDIA_SUBCMD_BLOCK_RELAY_FULL : MEDIA_SUBCMD_SOURCES;
    full->released = released;
    full->chunk = req->chunk; full->num_relay_nodes = (uint16_t)n;
    memcpy(full->media_id, req->media_id, 16); memcpy(full->block_id, req->block_id, 16); memcpy(full->transfer_id, req->transfer_id, 16);
    if (md_send_key(md->inst, group, peer, packet, sizeof(*full)+n*sizeof(*full->neighbors), 1)) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "swarm recommendations unavailable block=%u", req->chunk); return 0;
    }
    if (busy) MD_EVENT(req->transfer_id, "reply", "reply=redirect");
    DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "swarm suggestions block=%u count=%u busy=%d released=%02x first=%.12s",
                req->chunk, n, busy, released, n ? sc_public_key_hex(full->neighbors[0].peer,(char[65]){0}) : "-");
    return 1;
}

static void md_record_sent(const struct stream_ctx* stream) {
    struct media_delivery_ctx* md = stream->md;
    const struct media_block_source* source = stream->source;
    struct TOPO_GROUP* group = topo_groups_find(md->inst->topo_groups, stream->group_id);
    if (!group || (source->owned && !source->persistent)) return;
    struct media_sent_block* record = &md->recent[md->recent_next++ % MEDIA_RECENT_TRANSFERS];
    record->group = stream->group_id; record->generation = group->generation;
    record->deadline = get_time_tb() + 3000000;
    record->chunk = source->chunk; record->cached = source->persistent;
    memcpy(record->peer, stream->dst_ed, 32); memcpy(record->media_id, source->media_id, 16);
    memcpy(record->block_id, source->block_id, 16); memcpy(record->transfer_id, stream->transfer_id, 16);
}

static int md_path_reserved(struct UTUN_INSTANCE* inst, const char* path) {
    for (struct media_destination* d = inst->md.destinations; d; d = d->next)
        if (!strcmp(d->path, path)) return 1;
    return 0;
}

int media_delivery_path_busy(struct UTUN_INSTANCE* inst, const char* path) {
    return md_path_reserved(inst, path) || media_delivery_path_serving(inst, path);
}

int media_delivery_path_serving(struct UTUN_INSTANCE* inst, const char* path) {
    for (struct md_reservation* r = inst->md.reservations; r; r = r->next)
        if (!strcmp(r->source->storage.temporary,path)) return 1;
    for (struct stream_ctx* s = inst->md.streams; s; s = s->next)
        if (!strcmp(s->source->storage.temporary, path)) return 1;
    return 0;
}

static void stream_pump(void* arg);

static void md_slot_wait_prune(struct media_delivery_ctx* md, uint64_t now, uint64_t removed_group) {
    unsigned keep = 0;
    for (unsigned i = 0; i < md->slot_waiter_count; i++) {
        struct media_slot_waiter* w = &md->slot_waiters[i];
        if (w->deadline > now && w->group != removed_group) md->slot_waiters[keep++] = *w;
    }
    md->slot_waiter_count = keep;
}

static void md_slot_wait(struct media_delivery_ctx* md, uint64_t group, const uint8_t peer[32], const struct media_pkt_block_req* req) {
    if (req->seed_move || req->negotiate == MEDIA_GRANT_GUIDED) return;
    uint64_t now = get_time_tb();
    md_slot_wait_prune(md, now, 0);
    unsigned i = 0;
    while (i < md->slot_waiter_count && (md->slot_waiters[i].group != group || memcmp(md->slot_waiters[i].peer,peer,32))) i++;
    if (i == MEDIA_SLOT_WAITERS) {
        DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "%s: slot hint table full, retry timer remains available", MD_ID); return;
    }
    if (i == md->slot_waiter_count) md->slot_waiter_count++;
    struct media_slot_waiter* w = &md->slot_waiters[i];
    memcpy(w->peer,peer,32);
    w->group = group;
    w->req = *req;
    w->deadline = now + (req->lanes ? MEDIA_SLOT_HINT_TB : MEDIA_REPL_TIMEOUT_MAX_TB);
    MD_SEARCH(req->media_id,req->chunk,"slot_wait","id=%s peer=%s mask=%u position=%u check=%u",
              PROFILE_UUID(req->transfer_id),sc_public_key_hex(peer,(char[65]){0}),req->lanes,i+1,req->check);
}

static int md_slot_offer(struct media_delivery_ctx* md, const struct media_slot_waiter* w);

static void md_slot_notify(struct media_delivery_ctx* md) {
    if (!md->initialized || md->tx.used_slots >= md->tx.limit || !md->slot_waiter_count) return;
    md_slot_wait_prune(md, get_time_tb(), 0);
    unsigned n = 0;
    while (n < md->slot_waiter_count) {
        struct media_slot_waiter* w = &md->slot_waiters[n++];
        if (!topo_group_chat_key_allowed(md->inst, w->group, w->peer)) continue;
        if (w->req.lanes) {
            if (!md_slot_offer(md,w)) continue;
        } else {
            const uint8_t packet = MEDIA_SUBCMD_SLOT_READY;
            md_reply_send(md,w->group,w->peer,&packet,sizeof(packet),w->deadline);
        }
        break;
    }
    md->slot_waiter_count -= n;
    memmove(md->slot_waiters, md->slot_waiters + n, md->slot_waiter_count * sizeof(md->slot_waiters[0]));
}

static void stream_account_wait(struct stream_ctx* sc) {
    if (!sc->wait_since_us) return;
    uint64_t elapsed = get_time_us() - sc->wait_since_us;
    if (sc->wait_reason == MD_TX_WAIT_CREDIT) sc->credit_wait_us += elapsed;
    else if (sc->wait_reason == MD_TX_WAIT_ROUTER) sc->router_wait_us += elapsed;
    else sc->source_us += elapsed;
    sc->wait_since_us = 0;
}

static int stream_schedule(struct stream_ctx* sc);

/* Номер действует только пока живы обе выдачи. Не держим указатель на чужой
 * stream через callbacks SQL, подключения, отмены и закрытия группы. */
static struct stream_ctx* md_seed_previous(const struct stream_ctx* next) {
    for (struct stream_ctx* old = next->md->streams; old; old = old->next)
        if (old->move.pending && old->move.offer == next->move.incoming && (old->lanes & next->lanes)) return old;
    return NULL;
}

static void md_seed_reset(struct stream_ctx* old) {
    uint64_t now = get_time_tb();
    if (old->move.held) {
        // Сохраняем простой до пробы. Другие полосы могли продвинуться во время неё.
        if (old->last_progress_tb <= old->move.held_tb) old->last_progress_tb += now-old->move.held_tb;
        old->blocked_at = 0;
    }
    old->move.held = old->move.pending = old->move.lane = 0;
    old->move.waiting = 0;
    old->move.offer = 0;
    old->move.retry_tb = now+MEDIA_DL_STALL_TIMEOUT_TB;
}

static void stream_free(struct stream_ctx* sc) {
    struct media_delivery_ctx* md = sc->md;
    if (md->initialized && sc->lanes && sc->source->owned)
        media_download_seed_report(sc->source,sc->dst_ed,sc->transfer_id,sc->lanes,NULL);
    while (sc->children) {
        struct md_seed_child* child = sc->children;
        sc->children = child->next;
        u_free(child);
    }
    if (sc->move.incoming) {
        struct stream_ctx* old = md_seed_previous(sc);
        if (old) {
            MD_EVENT(sc->transfer_id,"seed_rollback","previous_id=%s mask=%u sent=%u",PROFILE_UUID(old->transfer_id),sc->lanes,sc->offset);
            md_seed_reset(old);
            if (md->initialized) stream_schedule(old);
        }
    }
    etcp_router_cancel_send_ready(&sc->waiter);
    if (sc->pump) uasync_call_soon_cancel(md->inst->ua, sc->pump);
    if (sc->timer) uasync_cancel_timeout(md->inst->ua, sc->timer);
    struct stream_ctx** slot = &md->streams;
    while (*slot && *slot != sc) slot = &(*slot)->next;
    if (*slot) {
        *slot = sc->next;
        if (!--sc->slot->refs) md->tx.used_slots--;
        md->tx.changed = 1;
        if (!sc->slot->refs && sc->slot->paused_at) {
            DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "MD_PROBE t=%llu id=%s decision=cancelled slots=%u",
                       (unsigned long long)get_time_us(), PROFILE_UUID(sc->transfer_id), md->tx.used_slots + 1);
            md->tx.probing = 0;
            md->tx.next_probe = get_time_us() + 3000000;
        }
        if (!md->streams) md->tx.queue_sample = 0;
        if (!md->streams && md->tx.timer) {
            uasync_cancel_timeout(md->inst->ua, md->tx.timer);
            md->tx.timer = NULL;
        }
    }
    stream_account_wait(sc);
    MD_EVENT(sc->transfer_id, "release", "sent=%u credit_waits=%u tx_yields=%u tx_splits=%u queue_us=%llu source_us=%llu "
             "credit_wait_us=%llu router_wait_us=%llu",
             sc->offset - sc->start_offset, sc->credit_waits, sc->yields, sc->splits,
             (unsigned long long)(sc->credit_wait_us+sc->router_wait_us), (unsigned long long)sc->source_us,
             (unsigned long long)sc->credit_wait_us, (unsigned long long)sc->router_wait_us);
    DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "%s: TX released peer=%s chunk=%u sent=%u/%u attempt=%02x%02x",
                MD_ID, sc_public_key_hex(sc->dst_ed, (char[65]){0}), sc->source->chunk, sc->offset, sc->source->size,
                sc->transfer_id[0], sc->transfer_id[1]);
    if (!sc->slot->refs && sc->slot->indexed) {
        md_file_load_dec(md, sc->source->media_id, sc->dst_ed);
        media_delivery_stream_done(md->inst);
    }
    if (!sc->slot->refs) {
        if (sc->slot->cm) conn_mgr_close(sc->slot->cm);
        u_free(sc->slot);
        md_slot_notify(md);
    }
    md_block_release(sc->source);
    u_free(sc->buffer); u_free(sc);
}

static int stream_schedule(struct stream_ctx* sc) {
    if (!sc->pump) sc->pump = uasync_call_soon(sc->md->inst->ua, sc, stream_pump);
    if (sc->pump) return 0;
    DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "%s: cannot schedule TX peer=%s chunk=%u",
                MD_ID, sc_public_key_hex(sc->dst_ed, (char[65]){0}), sc->source->chunk);
    return -1;
}

static void stream_ready(struct ll_queue* queue, void* arg) {
    (void)queue;
    struct stream_ctx* sc = arg;
    if (stream_schedule(sc)) stream_free(sc);
}

static void md_block_wake(struct media_block_source* source, struct stream_ctx* executing) {
    struct stream_ctx* sc = source->md->streams;
    while (sc) {
        struct stream_ctx* next = sc->next;
        if (sc != executing && sc->source == source && stream_schedule(sc)) stream_free(sc);
        sc = next;
    }
}

static void stream_watchdog(void* arg) {
    struct stream_ctx* sc = arg;
    sc->timer = NULL;
    uint64_t timeout = sc->md->dl_stall_timeout_tb > 0 ? (uint64_t)sc->md->dl_stall_timeout_tb : MEDIA_DL_STALL_TIMEOUT_TB;
    // При заполненном окне новые DATA могут ждать, хотя предыдущие продолжают доходить.
    uint64_t last = sc->last_progress_tb;
    if (sc->credit_waits && sc->slot->last_ack_tb > last) last = sc->slot->last_ack_tb;
    if (!sc->move.held && !sc->slot->paused_at && get_time_tb() - last >= (sc->lanes ? 2 : 4) * timeout) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: TX stalled peer=%s chunk=%u offset=%u available=%u verified=%u",
                   MD_ID, sc_public_key_hex(sc->dst_ed, (char[65]){0}), sc->source->chunk, sc->offset,
                   sc->source->available, sc->source->verified);
        stream_free(sc); return;
    }
    sc->timer = uasync_set_timeout(sc->md->inst->ua, 2000, sc, stream_watchdog, "md_tx");
    if (!sc->timer || stream_schedule(sc)) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "%s: TX watchdog scheduling failed", MD_ID); stream_free(sc);
    }
}

/* Перепроверка ACK текущей выдачи и пробного переноса по одному таймеру.
 * После ошибки stream освобождён. Вызывающая функция сразу возвращает управление. */
static void md_credit_retry(struct stream_ctx* sc, uint64_t rtt_us) {
    unsigned retry = rtt_us / 800; // RTT / 8 в тиках 0,1 мс, в пределах 5–40 мс.
    if (sc->timer) uasync_cancel_timeout(sc->md->inst->ua,sc->timer);
    sc->timer = uasync_set_timeout(sc->md->inst->ua,retry < 50 ? 50 : retry > 400 ? 400 : retry,sc,stream_watchdog,"md_credit");
    if (!sc->timer) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA,"TX credit timer failed block=%u",sc->source->chunk);
        stream_free(sc);
    }
}

/* На слот даём один максимальный DATA плюс объём за два RTT.
 * После первого ACK автору оставляем место минимум для двух DATA.
 * При малом базовом RTT иначе каждая первая ветвь ждёт ACK между соседними DATA.
 * Пока базовый RTT неизвестен, текущий может включать секунды ожидания.
 * Не экстраполируем скорость за пределы измеренного интервала.
 * Проверяем освобождение места существующим таймером выдачи. */
static int md_tx_wait_credit(struct stream_ctx* sc, const struct ETCP_ROUTER_CONN* route, uint32_t pos, uint32_t* count) {
    md_tx_ack(sc,route->reset_id,route->tx_acked);
    uint64_t need = sc->slot->unacked + *count;
    uint64_t limit = MEDIA_BLOCK_DATA_MAX;
    if (need <= limit && sc->slot->refs == 1) return 0;
    struct route_tx_window window = {0};
    uint64_t now = get_time_us();
    uint64_t rtt = route->minrtt_window_count ? route->minrtt * 100ULL : route->rtt * 100ULL;
    if (!route_tx_meter_window(&route->delivery,now,&window) && rtt)
        limit += rtt >= ROUTE_TX_WINDOW_US / 2 ? window.bytes : window.bytes * 2 * rtt / ROUTE_TX_WINDOW_US;
    if (sc->source->author_size && sc->slot->last_ack_tb && limit < 2*MEDIA_BLOCK_DATA_MAX)
        limit = 2*MEDIA_BLOCK_DATA_MAX;
    // У одного получателя может быть несколько запросов на разные полосы.
    // Сначала обслуживаем самый давно не получавший DATA из готовых запросов.
    if (sc->slot->refs > 1 && sc->slot->unacked + MEDIA_PIECE_BYTES <= limit) {
        struct stream_ctx* next = sc;
        for (struct stream_ctx* s = sc->md->streams; s; s = s->next) {
            if (s->slot != sc->slot || !s->lanes || s->turn >= next->turn || s->source->failed) continue;
            uint32_t at;
            if (md_next_data(s,NULL,&at,NULL)) next = s;
        }
        if (next != sc && !stream_schedule(next)) {
            sc->yields++;
            DEBUG_TRACE(DEBUG_CATEGORY_MEDIA,"TX shared slot turn mask=%u next=%u unacked=%u",sc->lanes,next->lanes,sc->slot->unacked);
            // Ставим текущий запрос сразу за выбранным, не ждём очередного таймера.
            if (stream_schedule(sc)) stream_free(sc);
            return 1;
        }
    }
    if (need <= limit) return 0;
    // Склейка не задерживает первую часть, даже если у получателя всего один запрос.
    unsigned part = MEDIA_PIECE_BYTES - pos % MEDIA_PIECE_BYTES;
    if (*count > part && sc->slot->unacked + part <= limit) {
        sc->splits++;
        DEBUG_TRACE(DEBUG_CATEGORY_MEDIA,"TX split DATA mask=%u offset=%u count=%u first=%u",sc->lanes,pos,*count,part);
        *count = part;
        return 0;
    }
    if (!sc->credit_waits++)
        MD_EVENT(sc->transfer_id,"credit","unacked=%u limit_bytes=%llu rtt_us=%llu slots=%u window_bytes=%llu",
                 sc->slot->unacked,(unsigned long long)limit,(unsigned long long)rtt,sc->md->tx.used_slots,(unsigned long long)window.bytes);
    if (!sc->blocked_at) sc->blocked_at = now;
    sc->wait_since_us = now;
    sc->wait_reason = MD_TX_WAIT_CREDIT;
    md_credit_retry(sc,rtt);
    return 1;
}

/* Единственный путь выдачи готового диапазона и растущего temp. Waiter может сработать синхронно:
 * callback только ставит pump, не входит в него рекурсивно. DONE проходит тот же backpressure, что DATA. */
_Static_assert(MEDIA_BLOCK_CHUNK_MAX <= ROUTER_SIGNED_ENCRYPTED_LIMIT, "MEDIA CHUNK exceeds SVC_ROUTE");
_Static_assert((MEDIA_BLOCK_SIZE_MAX+MEDIA_STRIDE-1)/MEDIA_STRIDE <= UINT16_MAX, "lane position overflow");

/* Обход короткого списка не требует отдельных счётчиков на путях отмены,
 * смены маски, завершения и ошибки открытия CM. */
struct md_assignments {
    unsigned used, twice; // Полосы, которые сейчас отдаём одному или нескольким адресатам.
    unsigned finished;    // Полосы, которые недавно отдали до конца другому получателю.
    unsigned budget;      // Свободные назначения полос с учётом повторных выдач.
    unsigned locked;      // Уже переданные или ожидающие подтверждения у автора.
    unsigned recovery;    // Повтор префикса после обрыва первой выдачи.
    unsigned repeat;      // Допустимые для второй выдачи полосы.
    unsigned author;      // На первой раздаче только автор ограничен одной ветвью.
};

static struct md_assignments md_assignments(struct media_delivery_ctx* md, uint64_t group, const uint8_t* peer,
                                            const struct media_pkt_block_req* req) {
    struct md_swarm* swarm = md_swarm_get(md,group,req->media_id,req->block_id);
    struct md_assignments a = {.budget=2*MEDIA_LANES,.repeat=255};
    uint64_t now = get_time_tb();
    if (swarm && swarm->required) {
        if (!swarm->early) md_seed_update(md,swarm);
        a.author = 1;
        a.repeat = swarm->seeded ? 255 : swarm->early ? swarm->confirmed : 0;
        a.locked = swarm->confirmed & ~a.repeat;
    }
    for (struct md_reservation* r = md->reservations; r; r = r->next) {
        if (r->source->group_id != group || r->request.chunk != req->chunk ||
            memcmp(r->request.media_id,req->media_id,16) || memcmp(r->request.block_id,req->block_id,16)) continue;
        unsigned mask = r->lanes ? r->lanes : 255;
        a.twice |= a.used & mask;
        a.used |= mask;
        unsigned count = md_lane_count(mask);
        a.budget = a.budget > count ? a.budget-count : 0;
    }
    for (struct stream_ctx* s = md->streams; s; s = s->next) {
        if (!md_same_block(s,group,req)) continue;
        for (unsigned i = 0; i < MEDIA_LANES; i++) {
            unsigned bit = 1u<<i;
            if (s->lanes && (!(s->lanes & bit) || s->cursor.bytes[i] >= md_lane_size(s->source->size,i))) continue;
            a.twice |= a.used & bit;
            a.used |= bit;
            if (a.budget) a.budget--;
        }
    }
    for (unsigned i = 0; swarm && i < MEDIA_LANES; i++) {
        unsigned bit = 1u<<i;
        // Пока выдача жива, её защищает used. После обрыва даём пакету в пути
        // один интервал простоя. Адрес получателя префикса остаётся в рекомендациях дольше.
        if (a.author && !(a.repeat & bit) && swarm->partial_at[i] && req->from[i] < swarm->sent.bytes[i] &&
            (!peer || memcmp(swarm->downstream[i],peer,32))) {
            if (now < swarm->partial_at[i]+MEDIA_DL_STALL_TIMEOUT_TB) a.locked |= bit;
            else if (!(a.used & bit)) a.recovery |= bit;
        }
        if (swarm->forwarded_until[i] <= now) continue;
        if (!peer || memcmp(swarm->downstream[i],peer,32)) a.finished |= bit;
        if (a.author && !(a.repeat & bit) && (!peer || memcmp(swarm->downstream[i],peer,32))) a.locked |= bit;
        if (req->negotiate == MEDIA_GRANT_FREE && ((a.used & bit) || swarm->second_until[i] > now)) a.twice |= bit;
    }
    if (a.author) a.locked |= a.used & ~a.repeat;
    return a;
}

static void md_piece_hints(const struct media_block_source* source, struct media_pkt_block_done* done) {
    if (source->failed) return;
    unsigned skip = source->suspended;
    if (done->status != MEDIA_BLOCK_READY) {
        // По DONE сосед может сразу перенести другую полосу. Показываем только свободные.
        struct media_pkt_block_req req = {.chunk=source->chunk};
        memcpy(req.media_id,source->media_id,16);
        memcpy(req.block_id,source->block_id,16);
        struct md_assignments a = md_assignments(source->md,source->group_id,NULL,&req);
        skip |= a.used | a.finished | a.locked;
    }
    for (unsigned i = 0; i < MEDIA_LANES; i++)
        if (!(skip & (1u<<i))) done->ready[i] = md_lane_ready(source,i);
}

static int md_seed_drive(struct stream_ctx* s, const struct ETCP_ROUTER_CONN* route);
static void md_seed_tick(struct stream_ctx* s, uint64_t now);
static uint64_t md_lane_idle(const struct stream_ctx* s, unsigned i, uint64_t now);

struct media_lane_hop md_local_hop(struct UTUN_INSTANCE* inst, int origin) {
    uint64_t ms = ntp_time_get_us(inst)/1000;
    uint32_t node = 0;
    if (topo_address_short(inst->my_ed25519_pubkey,&node))
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA,"media path unavailable for local node");
    return (struct media_lane_hop){.node=node,.seconds=ms/1000,
        .stamp=(ms%1000) | (ntp_time_is_synced(inst) ? 0 : MEDIA_HOP_LOCAL) | (origin ? MEDIA_HOP_ORIGIN : 0)};
}

/* Даже при отдаче старой части прикладываем свежую цепочку этой полосы.
 * Время от последнего приёма и слоты замеряем заново для каждой отправки. */
unsigned md_lane_snapshot(const struct media_block_source* src, unsigned lane, struct media_lane_hop* dst, uint64_t now) {
    const struct md_tx_control* tx = &src->md->tx;
    unsigned slots = tx->limit > tx->used_slots ? tx->limit-tx->used_slots : 0;
    const struct md_lane_path* path = src->paths+lane;
    unsigned count = path->count;
    if (count) {
        memcpy(dst,path->hops,count*sizeof(*dst));
        uint64_t age = (now-path->received_tb)/10;
        dst[count-1].held_ms = age > UINT16_MAX ? UINT16_MAX : age;
    } else {
        count = 1;
        *dst = md_local_hop(src->md->inst,1);
        dst->progress = md_parts(md_lane_ready(src,lane));
    }
    struct media_lane_hop* local = dst+count-1;
    local->stamp |= (slots > 15 ? 15 : slots) << MEDIA_HOP_SLOTS;
    local->progress |= (tx->used_slots > 15 ? 15 : tx->used_slots) << MEDIA_HOP_USED;
    if (src->pressure || src->suspended) local->progress |= MEDIA_HOP_PRESSURE;
    if (tx->demand_until > now*100) local->progress |= MEDIA_HOP_DEMAND;
    local->tx_delay = tx->queue_sample;
    return count;
}

static void md_chunk_paths(struct media_pkt_block_chunk* ch, const struct media_block_source* src) {
    struct media_lane_hop* dst = (void*)((uint8_t*)(ch+1)+ch->data_len);
    uint64_t now = get_time_tb();
    unsigned begin = ch->offset/MEDIA_PIECE_BYTES;
    unsigned last = (ch->offset+ch->data_len-1)/MEDIA_PIECE_BYTES;
    for (unsigned i = 0; i <= last-begin; i++) {
        ch->hops[i] = md_lane_snapshot(src,(begin+i)%MEDIA_LANES,dst,now);
        dst += ch->hops[i];
    }
}

static void stream_pump(void* arg) {
    struct stream_ctx* sc = arg;
    struct media_delivery_ctx* md = sc->md;
    struct media_block_source* source = sc->source;
    stream_account_wait(sc);
    sc->pump = NULL;
    if (!md->initialized) { stream_free(sc); return; }
    if (!sc->slot->cm || !sc->slot->up) return;
    if (!topo_group_chat_key_allowed(md->inst, sc->group_id, sc->dst_ed)) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: TX revoked group=%llx peer=%s", MD_ID,
                   (unsigned long long)sc->group_id, sc_public_key_hex(sc->dst_ed, (char[65]){0}));
        stream_free(sc); return;
    }
    etcp_router_cancel_send_ready(&sc->waiter);
    struct ETCP_ROUTER_CONN* route = etcp_router_conn_lookup(md->inst, sc->group_id, sc->dst_ed, ETCP_RT_ID_MEDIA_DELIVERY);
    if (!route) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: TX channel lost group=%llx peer=%s", MD_ID,
                   (unsigned long long)sc->group_id, sc_public_key_hex(sc->dst_ed, (char[65]){0}));
        stream_free(sc); return;
    }
    if (sc->slot->paused_at && !source->failed) return;
    for (int budget = 0; budget < (sc->lanes && md->tx.used_slots > 1 ? 1 : 4); budget++) {
        if (sc->move.incoming && sc->offset && md_seed_drive(sc,route)) return;
        struct md_swarm* swarm = sc->lanes && md->tx.used_slots > 1 ?
            md_swarm_get(md,sc->group_id,source->media_id,source->block_id) : NULL;
        uint32_t pos, repeat = UINT32_MAX;
        uint32_t ready = md_next_data(sc,swarm ? &swarm->sent : NULL,&pos,&repeat);
        if (!ready && sc->move.held && !source->failed) return;
        int priority = repeat == 0;
        // Краткая пауза между порциями растущего файла не обрывает уже построенную ветвь.
        uint64_t gap_tb = sc->offset > sc->start_offset ? MEDIA_DL_STALL_TIMEOUT_TB : 4000;
        // У раннего RESERVE нет обещания наличия DATA. Пока поднимается вход,
        // оставляем получателю его обычный срок на обнаружение простоя и замену.
        if (sc->planned && sc->offset == sc->start_offset) gap_tb = 2*MEDIA_DL_STALL_TIMEOUT_TB;
        int gap = sc->lanes && sc->offset < sc->end && !ready && get_time_tb() - sc->last_progress_tb >= gap_tb;
        if (gap && sc->offset > sc->start_offset && media_download_feed(source,sc->dst_ed,sc->lanes)) gap = 0;
        if (!gap && !source->failed && !ready && !source->verified && (!sc->lanes || sc->offset < sc->end)) {
            if (debug_should_output(DEBUG_LEVEL_DEBUG, DEBUG_CATEGORY_MEDIA)) {
                sc->wait_since_us = get_time_us();
                sc->wait_reason = MD_TX_WAIT_SOURCE;
            }
            sc->blocked_at = 0;
            sc->starved = 1;
            return;
        }
        if (!etcp_router_conn_send_q_has_room(route)) {
            if (!sc->blocked_at) sc->blocked_at = get_time_us();
            if (debug_should_output(DEBUG_LEVEL_DEBUG, DEBUG_CATEGORY_MEDIA)) {
                sc->wait_since_us = get_time_us();
                sc->wait_reason = MD_TX_WAIT_ROUTER;
            }
            etcp_router_conn_on_send_ready(route, &sc->waiter, stream_ready, sc);
            return;
        }
        if (sc->lanes && ready && !source->failed && md_tx_wait_credit(sc,route,pos,&ready)) return;
        sc->blocked_at = 0;
        if (gap || source->failed || ((source->verified || sc->lanes) && sc->offset == sc->end)) {
            struct media_pkt_block_done done = {.subcmd = MEDIA_SUBCMD_BLOCK_DONE, .chunk = source->chunk,
                .total_size = source->size, .status = source->failed ? MEDIA_BLOCK_UNAVAILABLE : gap ? MEDIA_BLOCK_GAP : MEDIA_BLOCK_OK};
            if (gap && !source->failed) {
                MD_EVENT(sc->transfer_id,"gap","mask=%u idle_ms=%llu threshold_ms=%llu",sc->lanes,
                         (unsigned long long)((get_time_tb()-sc->last_progress_tb)/10), (unsigned long long)(gap_tb/10));
            }
            if (gap && sc->offset > sc->start_offset) md_record_sent(sc);
            if (sc->lanes) md_piece_hints(source, &done);
            memcpy(done.media_id, source->media_id, 16); memcpy(done.block_id, source->block_id, 16);
            memcpy(done.transfer_id, sc->transfer_id, 16);
            MD_EVENT(sc->transfer_id, "reply", "reply=%s", source->failed ? "unavailable" : gap ? "gap" : "ok");
            if (!etcp_router_conn_send(route, (const uint8_t*)&done, sizeof(done), ROUTE_CRYPTO_SIGN | ROUTE_CRYPTO_ENCRYPT))
                DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "%s: TX DONE peer=%s chunk=%u bytes=%u status=%u range=%u..%u relay=%u",
                           MD_ID, sc_public_key_hex(sc->dst_ed, (char[65]){0}), source->chunk, sc->offset - sc->start_offset,
                           done.status, sc->start_offset, sc->offset, source->owned);
            else DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "%s: TX DONE failed peer=%s chunk=%u",
                             MD_ID, sc_public_key_hex(sc->dst_ed, (char[65]){0}), source->chunk);
            stream_free(sc); return;
        }
        if (pos < sc->read_start || pos >= sc->read_end || (sc->lanes && pos + ready > sc->read_end)) {
            uint32_t bytes = ready;
            if (bytes > MEDIA_IO_BATCH_BYTES) bytes = MEDIA_IO_BATCH_BYTES;
            if (!sc->buffer) sc->buffer = u_malloc(sc->lanes ? MEDIA_BLOCK_DATA_MAX : MEDIA_IO_BATCH_BYTES);
            if (!sc->buffer) { DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "%s: TX buffer allocation failed", MD_ID); stream_free(sc); return; }
            FILE* file = file_io_open_read(source->storage.temporary);
            int io_error = !file;
            if (file) {
                if (fseeko(file, (off_t)(source->base + pos), SEEK_SET) || fread(sc->buffer, 1, bytes, file) != bytes) io_error = 1;
                if (fclose(file)) io_error = 1;
            }
            if (io_error) {
                DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "%s: TX read failed path=%s chunk=%u offset=%u count=%u errno=%d",
                            MD_ID, source->storage.temporary, source->chunk, pos, bytes, errno);
                source->failed = 1; md_block_detach(source); md_block_wake(source, sc);
                continue;
            }
            sc->read_start = pos; sc->read_end = pos + bytes;
            DEBUG_TRACE(DEBUG_CATEGORY_MEDIA, "%s: TX read block=%u offset=%u length=%u", MD_ID, source->chunk, pos, bytes);
        }
        uint32_t count = sc->lanes ? ready : sc->read_end - pos;
        if (count > MEDIA_BLOCK_DATA_MAX) count = MEDIA_BLOCK_DATA_MAX;
        uint8_t packet[MEDIA_BLOCK_CHUNK_MAX];
        struct media_pkt_block_chunk* ch = (struct media_pkt_block_chunk*)packet;
        memset(ch, 0, sizeof(*ch)); ch->subcmd = MEDIA_SUBCMD_BLOCK_CHUNK;
        memcpy(ch->media_id, source->media_id, 16); memcpy(ch->block_id, source->block_id, 16);
        memcpy(ch->transfer_id, sc->transfer_id, 16);
        ch->chunk = source->chunk; ch->offset = pos; ch->data_len = (uint16_t)count;
        memcpy(packet + MEDIA_BLOCK_CHUNK_HDR_SIZE, sc->buffer + (pos - sc->read_start), count);
        // Первый пакет уже прочитан, для него есть и место, и кредит.
        if (sc->move.incoming && !sc->offset && md_seed_drive(sc,route)) return;
        if (sc->lanes) md_chunk_paths(ch,source);
        uint32_t seq = route->tx_seq;
        if (etcp_router_conn_send(route, packet, media_chunk_bytes(ch), ROUTE_CRYPTO_SIGN | ROUTE_CRYPTO_ENCRYPT)) {
            DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "%s: TX DATA failed peer=%s chunk=%u offset=%u",
                        MD_ID, sc_public_key_hex(sc->dst_ed, (char[65]){0}), source->chunk, pos);
            stream_free(sc); return;
        }
        if (route->tx_seq != seq) md_tx_track(sc, route, seq, pos, count);
        if (sc->offset == sc->start_offset)
            MD_EVENT(sc->transfer_id,"enqueued","bytes=%u first_sent=%u priority=%d",count,pos,priority);
        if (sc->lanes) {
            // Маршрут на момент постановки DATA. К фактической отправке он может измениться.
            if (debug_should_output(DEBUG_LEVEL_DEBUG,DEBUG_CATEGORY_MEDIA)) {
                struct TOPO_GROUP* g = md->inst->topo_groups ? topo_groups_find(md->inst->topo_groups,sc->group_id) : NULL;
                // Как у router для MEDIA, сначала действующее подключение, затем маршрут этой пары.
                const struct ETCP_CONN* cm = g ? conn_mgr_route_conn(g->conn_mgr,sc->dst_ed,0) : NULL;
                const struct TOPO_GROUP_NODE* dst = g && !cm ? topo_node_find_by_ed(g,sc->dst_ed) : NULL;
                const struct TOPO_NODEPATH* path = dst ? topo_node_pair_path(dst,md->inst->node_id) : NULL;
                unsigned hops = path ? path->hop_count : 0;
                const uint8_t* via = hops ? path->hops[hops-1].ed : NULL;
                if (cm) {
                    via = cm->peer_ed25519_pubkey;
                    hops = memcmp(via,sc->dst_ed,32) ? 2 : 1;
                }
                const char* next = via ? sc_public_key_hex(via,(char[65]){0}) : "-";
                const char* choice = priority ? "fresh" : repeat == UINT32_MAX ? "round" : "catchup";
                MD_EVENT(sc->transfer_id,"tx","begin=%u limit=%u priority=%d tx_hops=%u next_hop=%s tx_mask=%u choice=%s repeat_bytes=%d "
                         "credit_wait_us=%llu router_wait_us=%llu source_us=%llu path_bytes=%u",
                         pos,pos+count,priority,hops,next,sc->lanes,choice,repeat == UINT32_MAX ? -1 : (int)repeat,
                         (unsigned long long)sc->credit_wait_us,(unsigned long long)sc->router_wait_us,(unsigned long long)sc->source_us,
                         (unsigned)(media_chunk_bytes(ch)-count-sizeof(*ch)+sizeof(ch->hops)));
            }
            sc->turn = ++sc->slot->turn;
            md_advance(sc,pos,count);
        }
        sc->offset += count; sc->last_progress_tb = get_time_tb();
        if (sc->offset == sc->end) {
            if (!sc->lanes && source->author_size) {
                struct md_swarm* owner = md_swarm_get(md,sc->group_id,source->media_id,source->block_id);
                for (unsigned i = 0; owner && i < MEDIA_LANES; i++)
                    if (owner->required & (1u<<i)) md_forwarded(owner,sc,i);
            }
            md_record_sent(sc);
        }
        DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "%s: TX peer=%s chunk=%u offset=%u available=%u/%u verified=%u",
                    MD_ID, sc_public_key_hex(sc->dst_ed, (char[65]){0}), source->chunk, sc->offset,
                    source->available, source->size, source->verified);
    }
    if (stream_schedule(sc)) stream_free(sc);
}

static void md_block_reply(struct media_delivery_ctx* md, uint64_t group, const uint8_t peer[32],
                           const struct media_pkt_block_req* request, int overloaded) {
    MD_EVENT(request->transfer_id, "reply", "reply=%s", overloaded ? "overloaded" : "unavailable");
    if (overloaded) {
        struct media_pkt_block_overloaded reply = {.subcmd = MEDIA_SUBCMD_BLOCK_OVERLOADED,
            .chunk = request->chunk, .retry_after_ms = 2000};
        memcpy(reply.media_id, request->media_id, 16); memcpy(reply.block_id, request->block_id, 16);
        memcpy(reply.transfer_id, request->transfer_id, 16);
        md_send_key(md->inst, group, peer, (const uint8_t*)&reply, sizeof(reply), 1);
    } else {
        struct media_pkt_block_done reply = {.subcmd = MEDIA_SUBCMD_BLOCK_DONE, .chunk = request->chunk,
            .status = MEDIA_BLOCK_UNAVAILABLE};
        memcpy(reply.media_id, request->media_id, 16); memcpy(reply.block_id, request->block_id, 16);
        memcpy(reply.transfer_id, request->transfer_id, 16);
        md_send_key(md->inst, group, peer, (const uint8_t*)&reply, sizeof(reply), 1);
    }
}

static void md_tx_tick(void* arg);

static int md_tx_arm(struct media_delivery_ctx* md) {
    struct md_tx_control* tx = &md->tx;
    if (!md->initialized || !md->streams || tx->timer) return 0;
    tx->timer = uasync_set_timeout(md->inst->ua, tx->period_ms * 10, md, md_tx_tick, "md_tx_probe");
    if (tx->timer) return 0;
    DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "TX probe timer allocation failed");
    return -1;
}

static void md_tx_redirect(struct stream_ctx* s) {
    struct media_delivery_ctx* md = s->md;
    struct media_block_source* src = s->source;
    struct media_pkt_block_req req = {.chunk=src->chunk, .lanes=s->lanes};
    memcpy(req.media_id, src->media_id, 16);
    memcpy(req.block_id, src->block_id, 16);
    memcpy(req.transfer_id, s->transfer_id, 16);
    if (!md_recommend(md, s->group_id, s->dst_ed, &req, 1, 0)) md_block_reply(md, s->group_id, s->dst_ed, &req, 1);
    if (s->offset > s->start_offset) md_record_sent(s);
    stream_free(s);
}

static void md_tx_stop(struct stream_ctx* target) {
    struct media_delivery_ctx* md = target->md;
    md->tx.limit = md->tx.used_slots - 1;
    md->tx.next_growth = get_time_us() + 5000000;
    DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "TX reduced slots=%u block=%u peer=%.12s", md->tx.limit, target->source->chunk,
               sc_public_key_hex(target->dst_ed, (char[65]){0}));
    for (struct stream_ctx* s = md->streams, *next; s; s = next) {
        next = s->next;
        if (s != target && s->slot == target->slot) md_tx_redirect(s);
    }
    md_tx_redirect(target);
}

static void md_tx_resume(struct media_delivery_ctx* md, struct md_tx_slot* slot, uint64_t now) {
    uint64_t start = slot->paused_at;
    slot->paused_at = 0;
    slot->retry_probe = now + 10000000;
    for (struct stream_ctx* s = md->streams, *next; s; s = next) {
        next = s->next;
        if (s->slot != slot) continue;
        s->last_progress_tb += now / 100 - start / 100;
        if (s->blocked_at) s->blocked_at += now - start;
        if (stream_schedule(s)) {
            int last = slot->refs == 1;
            stream_free(s);
            if (last) return;
        }
    }
}

/* Снять часть выдачи, в том числе когда пакет с двумя частями уже в пути. */
static void md_cut_stream(struct stream_ctx* s, unsigned mask) {
    unsigned removed = mask & s->lanes;
    if (removed & s->move.lane) md_seed_reset(s);
    if (!mask || !s->lanes || removed == s->lanes) {
        DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA,"swarm TX cancelled id=%s block=%u mask=%u",PROFILE_UUID(s->transfer_id),s->source->chunk,mask);
        stream_free(s);
        return;
    }
    if (!removed) return;
    if (s->source->owned) media_download_seed_report(s->source,s->dst_ed,s->transfer_id,removed,NULL);
    for (unsigned i = 0; i < MEDIA_LANES; i++)
        if (removed & (1u<<i)) s->end -= md_lane_size(s->source->size,i) - s->cursor.bytes[i];
    s->lanes &= ~removed;
    s->md->tx.changed = 1;
    MD_EVENT(s->transfer_id,"trim","removed=%u remaining=%u",removed,s->lanes);
}

/* Переключаем только после UP нового пути. Пока получатель догоняет,
 * прежняя выдача сохраняется, но эта полоса в её DATA больше не попадает.
 * Завершение — ACK первой части за всеми старыми DATA, включая очередь. */
/* A заранее связывает конкретные выдачи A → B и A → C. Уведомление B от самого C
 * не ждёт выхода старых DATA из очереди A → B. Подтверждение A — страховка от потери DGRAM. */
static int md_seed_link(struct stream_ctx* s, const struct stream_ctx* old, uint32_t frontier, int prepare) {
    struct media_pkt_seed_link link = {0};
    struct media_pkt_cancel* q = &link.request;
    q->subcmd = prepare ? MEDIA_SUBCMD_SEED_PREPARE : MEDIA_SUBCMD_SEED_COMMIT;
    q->lanes = s->lanes;
    q->chunk = s->source->chunk;
    memcpy(q->media_id,s->source->media_id,16);
    memcpy(q->block_id,s->source->block_id,16);
    memcpy(q->transfer_id,s->move.continuation,16);
    memcpy(link.previous,old->transfer_id,16);
    memcpy(link.incoming,s->transfer_id,16);
    memcpy(link.peer,prepare ? old->dst_ed : s->dst_ed,32);
    link.frontier = frontier;
    const uint8_t* dst = prepare ? s->dst_ed : old->dst_ed;
    if (!md_send_key(s->md->inst,s->group_id,dst,(const uint8_t*)&link,sizeof(link),1)) return 0;
    if (prepare) return -1;
    DEBUG_WARN(DEBUG_CATEGORY_MEDIA,"swarm seed commit retry via datagram block=%u mask=%u",q->chunk,q->lanes);
    q->subcmd = MEDIA_SUBCMD_SEED_READY;
    return md_send_key(s->md->inst,s->group_id,dst,(const uint8_t*)&link,sizeof(link),0);
}

static int md_seed_drive(struct stream_ctx* s, const struct ETCP_ROUTER_CONN* route) {
    unsigned i = 0;
    while (!(s->lanes & (1u<<i))) i++;
    struct stream_ctx* old = md_seed_previous(s);
    if (!old) {
        s->move.held = 0;
        struct md_swarm* swarm = md_swarm_get(s->md,s->group_id,s->source->media_id,s->source->block_id);
        if (!s->offset && (!swarm || (swarm->confirmed & s->lanes) || swarm->forwarded_until[i] > get_time_tb())) {
            MD_EVENT(s->transfer_id,"seed_abort","reason=previous_finished mask=%u",s->lanes);
            md_tx_redirect(s);
            return 1;
        }
        MD_EVENT(s->transfer_id,"seed_continue","mask=%u reason=previous_closed",s->lanes);
        s->move.incoming = 0;
        return 0;
    }
    uint64_t now = get_time_tb();
    uint32_t frontier = old->cursor.bytes[i];
    if (!old->move.held) {
        if (now > old->move.until_tb || frontier+MEDIA_PIECE_BYTES >= md_lane_size(s->source->size,i) ||
            (frontier > s->base.bytes[i]+6*MEDIA_PIECE_BYTES && md_lane_idle(old,i,now) < MEDIA_DL_STALL_TIMEOUT_TB)) {
            MD_EVENT(s->transfer_id,"seed_abort","reason=stale frontier=%u from=%u",frontier,s->base.bytes[i]);
            md_tx_redirect(s);
            return 1;
        }
        if (media_index_generate_uuid(s->move.continuation) || md_seed_link(s,old,frontier,1)) {
            DEBUG_WARN(DEBUG_CATEGORY_MEDIA,"swarm seed prepare failed block=%u mask=%u",s->source->chunk,s->lanes);
            md_tx_redirect(s);
            return 1;
        }
        old->move.held = s->lanes;
        old->move.held_tb = s->started_tb = now;
        MD_EVENT(s->transfer_id,"seed_pause","previous_id=%s mask=%u frontier=%u from=%u",
                 PROFILE_UUID(old->transfer_id),s->lanes,frontier,s->base.bytes[i]);
    }
    md_tx_ack(s,route->reset_id,route->tx_acked);
    if (s->acked.bytes[i] > frontier) {
        if (md_seed_link(s,old,frontier,0))
            DEBUG_WARN(DEBUG_CATEGORY_MEDIA,"swarm seed commit unreachable block=%u mask=%u",s->source->chunk,s->lanes);
        MD_EVENT(s->move.continuation,"seed_link","previous_id=%s incoming_id=%s mask=%u frontier=%u",
                 PROFILE_UUID(old->transfer_id),PROFILE_UUID(s->transfer_id),s->lanes,frontier);
        MD_EVENT(s->transfer_id,"seed_commit","previous_id=%s mask=%u acked=%u repeat_bytes=%u elapsed_ms=%llu",
                 PROFILE_UUID(old->transfer_id),s->lanes,s->acked.bytes[i],frontier-s->base.bytes[i],
                 (unsigned long long)((now-s->started_tb)/10));
        s->move.incoming = s->move.held = 0;
        s->move.retry_tb = now+MEDIA_DL_STALL_TIMEOUT_TB;
        // Пауза между попытками относится к перенесённой полосе. У соседней
        // уже мог истечь собственный срок простоя, пока шла проверка первой.
        unsigned remaining = old->lanes & ~s->lanes;
        md_cut_stream(old,s->lanes);
        if (remaining) {
            old->move.retry_tb = 0;
            md_seed_tick(old,now);
        }
        return 0;
    }
    // ACK догоняемого префикса продлевает пробу. Прежнюю выдачу держим
    // на паузе не дольше двух интервалов, даже если ACK продолжают приходить.
    uint64_t idle = md_lane_idle(s,i,now), elapsed = now-s->started_tb;
    if (s->source->failed || idle >= MEDIA_DL_STALL_TIMEOUT_TB || elapsed >= 2*MEDIA_DL_STALL_TIMEOUT_TB) {
        const char* reason = s->source->failed ? "source_failed" : idle >= MEDIA_DL_STALL_TIMEOUT_TB ? "no_progress" : "catchup_limit";
        MD_EVENT(s->transfer_id,"seed_abort","reason=%s frontier=%u acked=%u idle_ms=%llu elapsed_ms=%llu",
                 reason,frontier,s->acked.bytes[i],(unsigned long long)(idle/10),(unsigned long long)(elapsed/10));
        md_tx_redirect(s);
        return 1;
    }
    if (s->cursor.bytes[i] <= frontier) return 0;
    // Другие UUID этого слота не должны уступать ход запросу, который ждёт ACK пробы.
    s->move.held = s->lanes;
    md_credit_retry(s,route->rtt*100ULL);
    return 1;
}

/* Для каждой отдаваемой полосы ищем прежнего поставщика. Выдачу прекращаем
 * только после постановки уведомления об обходе. При ошибке вход сохраняется. */
static int md_route_around(struct media_block_source* src, unsigned mask) {
    struct media_delivery_ctx* md = src->md;
    unsigned notified = 0;
    for (struct stream_ctx *s = md->streams, *next; s; s = next) {
        next = s->next;
        unsigned cut = s->lanes & mask;
        if (s->source != src || !cut) continue;
        uint8_t packet[MEDIA_RELAY_FULL_HDR_SIZE + MD_MAX_RELAY_DOWNSTREAM*sizeof(struct media_alternative)] = {0};
        struct media_pkt_block_relay_full* r = (void*)packet;
        struct media_alternative* nodes = r->neighbors;
        for (unsigned i = 0; i < MEDIA_LANES; i++) {
            if (!(cut & (1u<<i))) continue;
            const uint8_t* up = media_download_upstream(src,i);
            if (!up || !memcmp(up,s->dst_ed,32) || !topo_group_chat_key_allowed(md->inst,s->group_id,up)) {
                DEBUG_WARN(DEBUG_CATEGORY_MEDIA,"swarm bypass missing alternative block=%u lane=%u",src->chunk,i);
                return notified != 0;
            }
            unsigned h = 0;
            while (h < r->num_relay_nodes && memcmp(up,nodes[h].peer,32)) h++;
            if (h == r->num_relay_nodes && h < MD_MAX_RELAY_DOWNSTREAM) {
                memcpy(nodes[h].peer,up,32);
                r->num_relay_nodes++;
            }
            if (h < r->num_relay_nodes) {
                nodes[h].lanes |= 1u<<i;
                nodes[h].parts[i] = md_upstream_parts(src,i,up);
            }
        }
        r->subcmd = MEDIA_SUBCMD_SOURCES;
        r->chunk = src->chunk;
        r->released = cut;
        memcpy(r->media_id,src->media_id,16);
        memcpy(r->block_id,src->block_id,16);
        memcpy(r->transfer_id,s->transfer_id,16);
        if (md_send_key(md->inst,s->group_id,s->dst_ed,packet,sizeof(*r)+sizeof(*nodes)*r->num_relay_nodes,1)) {
            DEBUG_WARN(DEBUG_CATEGORY_MEDIA,"swarm bypass unavailable block=%u mask=%u notified=%u",src->chunk,cut,notified);
            return notified != 0;
        }
        MD_SEARCH(src->media_id,src->chunk,"bypass","id=%s mask=%u peer=%s via=%s hints=%u",PROFILE_UUID(s->transfer_id),cut,
                  sc_public_key_hex(s->dst_ed,(char[65]){0}),sc_public_key_hex(nodes[0].peer,(char[65]){0}),r->num_relay_nodes);
        notified++;
        md_cut_stream(s,cut);
    }
    if (notified && !media_download_yield(src,mask))
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA,"swarm bypass without active input block=%u mask=%u",src->chunk,mask);
    return notified != 0;
}

/* Отставание считаем в готовых байтах файла перед постановкой DATA.
 * Для двух потребителей одной полосы прирост входа учитывается дважды.
 * Изменение состава, пауза или одиночное медленное направление не доказывают
 * нехватку общей отдачи. Отбираем только растущие полосы с живым входом. */
static int md_relay_pressure(struct media_block_source* src, uint64_t now, int reset) {
    if (!src->owned || src->verified || src->failed || !src->persistent || now == src->measured_us) return 0;
    struct media_delivery_ctx* md = src->md;
    uint32_t demand[MEDIA_LANES] = {0}, waiting = 0, total = 0;
    unsigned peers = 0, behind = 0;
    const struct md_tx_slot* first = NULL;
    for (struct stream_ctx* s = md->streams; s; s = s->next) {
        if (s->source != src || !s->lanes) continue;
        if (!s->slot->up || s->slot->paused_at) reset = 1;
        uint32_t lag = 0;
        for (unsigned i = 0; i < MEDIA_LANES; i++) {
            if (!(s->lanes & (1u<<i))) continue;
            uint32_t ready = md_lane_ready(src,i);
            if (ready > s->cursor.bytes[i]) {
                lag += ready - s->cursor.bytes[i];
                behind |= 1u<<i;
            }
            if (ready > src->sampled.bytes[i]) demand[i] += ready - src->sampled.bytes[i];
        }
        if (lag >= MEDIA_PIECE_BYTES) {
            if (!first) { first = s->slot; peers = 1; }
            else if (s->slot != first) peers = 2;
        }
        waiting += lag;
    }
    unsigned eligible = 0;
    for (unsigned i = 0; i < MEDIA_LANES; i++) {
        src->sampled.bytes[i] = md_lane_ready(src,i);
        total += demand[i];
        if (demand[i] && media_download_upstream(src,i)) eligible |= 1u<<i;
    }
    uint32_t growth = waiting > src->backlog ? waiting - src->backlog : 0;
    int high = !reset && peers >= 2 && !src->suspended && src->measured_us &&
               now - src->measured_us <= md->tx.period_ms * 1500ULL && now/100 >= src->recover_tb+20000 &&
               waiting >= 8*MEDIA_PIECE_BYTES && total >= 4*MEDIA_PIECE_BYTES && growth >= total/4 && growth <= total;
    if (!high) src->pressure = 0;
    else if (src->pressure < 4) src->pressure++;
    src->measured_us = now;
    src->backlog = waiting;
    unsigned mask = src->pressure >= 4 ? md_shed_mask(demand,eligible & behind,growth) : 0;
    MD_SEARCH(src->media_id,src->chunk,"pressure","queued=%u growth=%u demand=%u eligible=%u behind=%u streak=%u mask=%u",
              waiting,growth,total,eligible,behind,src->pressure,mask);
    if (!mask) return 0;
    src->pressure = 0;
    return md_route_around(src,mask);
}

void md_seed_existing(struct media_block_source* source, unsigned mask) {
    if (!source || !source->owned) return;
    for (struct stream_ctx* s = source->md->streams; s; s = s->next)
        if (s->source == source && (s->lanes & mask))
            media_download_seed_report(source,s->dst_ed,s->transfer_id,s->lanes & mask,&s->acked);
}

/* Не ждём, пока перегруженная первая ветвь доставит приглашение.
 * После регистрации знаем UUID и адрес следующего получателя. */
static int md_seed_invite_lane(struct stream_ctx* s, unsigned i, uint64_t now, int released) {
    unsigned bit = 1u<<i;
    struct md_seed_child* best = NULL;
    for (struct md_seed_child* c = s->children; c; c = c->next) {
        if (!(c->lanes & bit) || (c->invited_tb[i] && now < c->invited_tb[i]+40000) ||
            !topo_group_chat_key_allowed(s->md->inst,s->group_id,c->peer)) continue;
        if (!best || c->acked.bytes[i] > best->acked.bytes[i]) best = c;
    }
    if (!best) return 0;
    const struct media_block_source* src = s->source;
    struct media_pkt_cancel msg = {.subcmd=MEDIA_SUBCMD_SEED_HELP,.chunk=src->chunk,.lanes=bit};
    memcpy(msg.media_id,src->media_id,16);
    memcpy(msg.block_id,src->block_id,16);
    memcpy(msg.transfer_id,best->id,16);
    if (md_send_key(s->md->inst,s->group_id,best->peer,(const uint8_t*)&msg,sizeof(msg),1)) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA,"swarm seed invitation failed block=%u mask=%u",src->chunk,bit);
        return 0;
    }
    best->invited_tb[i] = now;
    MD_SEARCH(src->media_id,src->chunk,"seed_invite","id=%s previous_id=%s mask=%u peer=%s acked=%u reason=%s",
              PROFILE_UUID(best->id),PROFILE_UUID(s->transfer_id),bit,sc_public_key_hex(best->peer,(char[65]){0}),
              best->acked.bytes[i],released ? "cancel" : "lag");
    return 1;
}

static void md_seed_invite(struct stream_ctx* s, uint64_t now) {
    unsigned bit = s->move.lane;
    if (!bit || !s->move.waiting || s->move.pending || s->move.offer || now >= s->move.retry_tb) return;
    unsigned i = 0;
    while (!(bit & (1u<<i))) i++;
    if (md_seed_invite_lane(s,i,now,0)) s->move.waiting = 0;
}

static void md_seed_child_update(struct media_delivery_ctx* md, uint64_t group, const uint8_t peer[32], const uint8_t* data, size_t len) {
    const struct media_pkt_seed_child* msg = (const void*)data;
    const struct media_pkt_cancel* p = &msg->parent;
    if (len != sizeof(*msg) || !p->lanes || msg->remove > 1 || !memcmp(msg->peer,peer,32) ||
        !memcmp(msg->peer,md->inst->my_ed25519_pubkey,32) || !topo_group_chat_key_allowed(md->inst,group,peer)) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA,"swarm invalid SEED_CHILD bytes=%zu",len);
        return;
    }
    struct stream_ctx* s = md->streams;
    while (s && (s->group_id != group || !s->source->author_size || memcmp(s->dst_ed,peer,32) ||
           memcmp(s->transfer_id,p->transfer_id,16) || s->source->chunk != p->chunk ||
           memcmp(s->source->media_id,p->media_id,16) || memcmp(s->source->block_id,p->block_id,16))) s = s->next;
    if (!s || !(s->lanes & p->lanes)) {
        DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA,"swarm stale SEED_CHILD parent=%s mask=%u",PROFILE_UUID(p->transfer_id),p->lanes);
        return;
    }
    unsigned mask = s->lanes & p->lanes, count = 0;
    struct md_seed_child** slot = &s->children;
    while (*slot && (memcmp((*slot)->id,msg->id,16) || memcmp((*slot)->peer,msg->peer,32))) {
        slot = &(*slot)->next;
        count++;
    }
    struct md_seed_child* child = *slot;
    if (msg->remove) {
        if (!child) return;
        child->lanes &= ~mask;
        if (!child->lanes) {
            *slot = child->next;
            u_free(child);
        }
    } else {
        for (unsigned i = 0; i < MEDIA_LANES; i++) {
            if ((mask & (1u<<i)) && msg->acked[i] > md_lane_size(s->source->size,i)) {
                DEBUG_WARN(DEBUG_CATEGORY_MEDIA,"swarm invalid SEED_CHILD lane=%u acked=%u",i,msg->acked[i]);
                return;
            }
        }
        if (!child) {
            uint8_t x[32];
            if (count >= 15*MEDIA_LANES || !topo_group_chat_key_allowed(md->inst,group,msg->peer) ||
                sc_identity_public_x("seed child",msg->peer,x) != SC_OK) {
                DEBUG_WARN(DEBUG_CATEGORY_MEDIA,"swarm invalid child or too many registrations count=%u",count);
                return;
            }
            child = *slot = u_calloc(1,sizeof(*child));
            if (!child) {
                DEBUG_ERROR(DEBUG_CATEGORY_MEDIA,"swarm seed registration allocation failed");
                return;
            }
            memcpy(child->peer,msg->peer,32);
            memcpy(child->id,msg->id,16);
        }
        child->lanes |= mask;
        memcpy(child->acked.bytes,msg->acked,sizeof(msg->acked));
    }
    MD_SEARCH(p->media_id,p->chunk,"seed_child","id=%s previous_id=%s peer=%s mask=%u removed=%u",
              PROFILE_UUID(msg->id),PROFILE_UUID(p->transfer_id),sc_public_key_hex(msg->peer,(char[65]){0}),mask,msg->remove);
    if (!msg->remove) md_seed_invite(s,get_time_tb());
}

/* Прогресс остальных полос первой копии. Нормируем короткую последнюю часть.
 * Подтверждённое завершение учитываем и после освобождения слота. */
static uint32_t md_seed_median(const struct md_swarm* swarm, uint32_t size) {
    uint32_t progress[MEDIA_LANES];
    unsigned n = 0;
    for (unsigned i = 0; i < MEDIA_LANES; i++) {
        uint32_t length = md_lane_size(swarm->size,i);
        if (!length) continue;
        uint32_t value = swarm->confirmed & (1u<<i) ? size : (uint64_t)swarm->delivered.bytes[i]*size/length;
        unsigned j = n++;
        while (j && value < progress[j-1]) { progress[j] = progress[j-1]; j--; }
        progress[j] = value;
    }
    return n ? (progress[n/2]+progress[(n-1)/2])/2 : 0;
}

static uint64_t md_lane_idle(const struct stream_ctx* s, unsigned i, uint64_t now) {
    uint64_t last = s->lane_ack[i] ? s->lane_ack[i] : s->started_tb;
    return now > last ? now-last : 0;
}

/* Проверяем не чаще штатного среза выдач. Ищем одну полосу, продолжая отдавать обе.
 * Для медленной ветви нужны два наблюдения. Для зависшей достаточно полного интервала простоя. */
static void md_seed_tick(struct stream_ctx* s, uint64_t now) {
    const struct media_block_source* src = s->source;
    if (!src->author_size || !s->lanes || !s->slot->up || s->move.pending || s->move.incoming || now < s->move.retry_tb) return;
    if (s->slot->refs > 1) {
        for (struct stream_ctx* other = s->md->streams; other; other = other->next)
            if (other != s && other->slot == s->slot && (other->move.pending || other->move.incoming || now < other->move.retry_tb)) return;
    }
    struct md_swarm* swarm = md_swarm_get(s->md,s->group_id,src->media_id,src->block_id);
    if (!swarm || !swarm->required || swarm->seeded || now <= swarm->seed_start) return;
    unsigned worst = 0;
    uint32_t behind = 0;
    uint64_t idle = 0;
    for (unsigned i = 0; i < MEDIA_LANES; i++) {
        unsigned bit = 1u<<i;
        uint32_t size = md_lane_size(src->size,i), at = s->acked.bytes[i];
        if (!(s->lanes & bit) || (swarm->confirmed & bit) || s->cursor.bytes[i]+MEDIA_PIECE_BYTES >= size) continue;
        uint32_t median = md_seed_median(swarm,size);
        uint32_t gap = median > at ? median-at : 0;
        uint64_t age = md_lane_idle(s,i,now);
        int slow = gap >= 4*MEDIA_PIECE_BYTES && now >= s->started_tb+10000 &&
            (at-s->base.bytes[i])*5ULL*(now-swarm->seed_start) < median*4ULL*(now-s->started_tb);
        if (!slow && (age < MEDIA_DL_STALL_TIMEOUT_TB || s->cursor.bytes[i] == at)) continue;
        if (!worst || gap > behind || (gap == behind && age > idle)) {
            worst = bit;
            behind = gap;
            idle = age;
        }
    }
    if (!worst || worst != s->move.lane) {
        s->move.lag_tb = now;
        s->move.lane = worst;
        s->move.offer = 0;
    }
    if (!worst || (idle < MEDIA_DL_STALL_TIMEOUT_TB && now < s->move.lag_tb+5000)) return;
    // Повторный поиск не отменяет предыдущую ветвь и не занимает слот.
    s->move.offer = 0;
    s->move.retry_tb = now+MEDIA_DL_STALL_TIMEOUT_TB;
    MD_SEARCH(src->media_id,src->chunk,"seed_lag","id=%s mask=%u behind=%u idle_ms=%llu",
              PROFILE_UUID(s->transfer_id),worst,behind,(unsigned long long)(idle/10));
    s->move.waiting = 1;
    md_seed_invite(s,now);
}

/* Стенд. Считаем все UUID одного блока у получателя один раз.
 * ready — готовые части перед DATA, queued — общая очередь канала media к этому узлу.
 * Уже ушедшие пакеты идут отдельно и не увеличивают ни одну из этих очередей. */
static void md_trace_slot(const struct stream_ctx* first, const struct ETCP_ROUTER_TX_STATS* stats, uint64_t now, uint64_t dt) {
    const struct md_tx_slot* slot = first->slot;
    unsigned mask = 0, ready = 0, paused = !!slot->paused_at;
    for (const struct stream_ctx* s = first; s; s = s->next) {
        if (s->slot != slot) continue;
        mask |= s->lanes;
        if (s->move.held || s->move.pending || s->move.incoming) paused = 1;
        if (!s->lanes) {
            uint32_t end = s->end < s->source->available ? s->end : s->source->available;
            if (end > s->offset) ready += end - s->offset;
        }
        for (unsigned i = 0; i < MEDIA_LANES; i++) {
            uint32_t pos;
            if (!md_part(s,i,&pos)) continue;
            uint32_t end = md_lane_ready(s->source,i);
            if (end < md_lane_size(s->source->size,i)) end -= end % MEDIA_PIECE_BYTES;
            ready += end - s->cursor.bytes[i];
        }
        if (slot->refs == 1) break;
    }
    DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "MD_SLOT t=%llu dt_us=%llu peer=%s block=%u id=%s refs=%u mask=%u slots=%u limit=%u "
                "ready=%u queued=%llu queue_us=%llu inflight=%llu ack=%llu paused=%u up=%d",
                (unsigned long long)now,(unsigned long long)dt,sc_public_key_hex(first->dst_ed,(char[65]){0}),
                first->source->chunk,PROFILE_UUID(first->transfer_id),slot->refs,mask,first->md->tx.used_slots,first->md->tx.limit,
                ready,(unsigned long long)stats->queued_bytes,(unsigned long long)stats->queued_age_us,
                (unsigned long long)stats->inflight_bytes,(unsigned long long)slot->sample_bytes,paused,
                slot->up && stats->ready && !stats->no_route && !stats->receive_busy);
}

/* Сокращение закрывает весь слот блока. Пока хотя бы по одной его полосе
 * нет LANE_STORED, сменить первую выдачу автора можно только через перенос.
 * Успешный ACK транспорта или достижение 90% ещё не подтверждают запись. */
static unsigned md_first_copy_mask(const struct stream_ctx* s) {
    const struct media_block_source* src = s->source;
    if (!src->author_size) return 0;
    const struct md_swarm* owner = md_swarm_get(s->md,s->group_id,src->media_id,src->block_id);
    if (owner && owner->seeded) return 0;
    unsigned mask = s->lanes ? s->lanes : 255;
    if (s->slot->refs > 1) {
        for (const struct stream_ctx* other = s->md->streams; other; other = other->next)
            if (other->slot == s->slot) mask |= other->lanes ? other->lanes : 255;
    }
    if (!owner || !owner->required) return mask;
    return mask & owner->required & ~owner->confirmed;
}

static int md_lag_worse(const struct media_plan_lag* a, const struct media_plan_lag* b) {
    if (!a->mask) return 0;
    if (!b->mask) return 1;
    if (a->idle_ms != b->idle_ms) return a->idle_ms > b->idle_ms;
    return a->ready-a->acked > b->ready-b->acked;
}

static void md_plan_measure(struct stream_ctx* s, uint64_t now, int valid) {
    struct media_plan_lag worst = {0};
    for (unsigned i = 0; i < MEDIA_LANES; i++) {
        unsigned bit = 1u<<i;
        if (!valid || !(s->lanes & bit) || (s->move.held & bit)) {
            s->watch[i] = (struct md_plan_watch){0};
            continue;
        }
        struct media_plan_lag lag;
        unsigned ready = (md_lane_ready(s->source,i)+MEDIA_PIECE_BYTES-1)/MEDIA_PIECE_BYTES;
        unsigned acked = (s->acked.bytes[i]+MEDIA_PIECE_BYTES-1)/MEDIA_PIECE_BYTES;
        if (md_plan_observe(s->watch+i,i,ready,acked,now,&lag) && md_lag_worse(&lag,&worst)) worst = lag;
    }
    if (worst.mask) memcpy(worst.child,s->dst_ed,sizeof(worst.child));
    if (worst.mask != s->lag.mask)
        MD_SEARCH(s->source->media_id,s->source->chunk,"plan_pressure","id=%s peer=%s mask=%u old_mask=%u ready=%u acked=%u "
                  "growth=%u span_ms=%u idle_ms=%u",PROFILE_UUID(s->transfer_id),sc_public_key_hex(s->dst_ed,(char[65]){0}),
                  worst.mask,s->lag.mask,worst.ready,worst.acked,worst.growth,worst.span_ms,worst.idle_ms);
    s->lag = worst;
}

/* У автора и готовой копии больше нет периодического отчёта загрузчика.
 * Публикуем только при отставании. Если поток закрылся, сигнал истечёт сам. */
static void md_plan_complete_lag(struct stream_ctx* s, uint64_t now) {
    const struct media_block_source* src = s->source;
    struct md_swarm* owner = md_swarm_get(s->md,s->group_id,src->media_id,src->block_id);
    if (!owner || (owner->lag_sent && now < owner->lag_sent+MD_TREE_LEASE)) return;
    uint64_t session = src->author_size ? owner->leader.version : owner->completed_session;
    const uint8_t* leader = src->author_size ? owner->leader.peer : owner->completed_leader;
    if (!session || md_group_role(s->md,s->group_id,leader) != 1) return;
    struct media_plan_status report = {.subcmd=MEDIA_SUBCMD_PLAN_STATUS,.session=session,.serial=get_time_us(),
        .key={.size=src->size,.chunk=src->chunk},.complete=1};
    memcpy(report.key.media,src->media_id,16);
    memcpy(report.key.block,src->block_id,16);
    // У автора это только сигнал отставания. Его собственный файл не
    // доказывает, что в дереве получателей уже есть копия полосы.
    for (unsigned i = 0; !src->author_size && i < MEDIA_LANES; i++)
        report.parts[i] = (md_lane_size(src->size,i)+MEDIA_PIECE_BYTES-1)/MEDIA_PIECE_BYTES;
    md_plan_capacity(s->md,s->group_id,&report);
    if (src->author_size) report.free_slots = 0; // Первая копия по-прежнему управляется автором.
    owner->lag_sent = now;
    if (md_plan_publish(s->md,s->group_id,leader,&report))
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA,"media plan feedback unavailable block=%u mask=%u",src->chunk,report.lag.mask);
}

/* Таймер общий для узла. Проба сохраняет слот и останавливает только новые DATA. */
static void md_tx_tick(void* arg) {
    struct media_delivery_ctx* md = arg;
    struct md_tx_control* tx = &md->tx;
    tx->timer = NULL;
    if (!md->initialized || !md->streams) return;
    uint64_t now = get_time_us(), dt = now - tx->sampled, delay = 0, total = 0, max_rtt = 0;
    struct stream_ctx *candidate = NULL, *paused = NULL;
    const char* invalid = tx->changed ? "membership" : dt > tx->period_ms * 1250ULL ? "timer" : NULL;
    uint64_t best = 0;
    for (struct stream_ctx* s = md->streams; s; s = s->next) s->slot->measured = 0;
    for (struct stream_ctx* s = md->streams; s; s = s->next) {
        struct ETCP_ROUTER_TX_STATS stats = {0};
        if (s->slot->paused_at) paused = s;
        int route = !etcp_router_tx_stats_key(md->inst,s->group_id,s->dst_ed,ETCP_RT_ID_MEDIA_DELIVERY,now,&stats) &&
            stats.ready && !stats.no_route && !stats.receive_busy && s->slot->epoch == stats.local_epoch &&
            (!s->peer_epoch || s->peer_epoch == stats.peer_epoch);
        if (!route) invalid = "route";
        s->peer_epoch = stats.peer_epoch;
        md_tx_ack(s, stats.local_epoch, stats.ack_next_seq);
        if (md->planner && s->lanes)
            md_plan_measure(s,now/100,route && s->slot->up && !s->slot->paused_at && !s->move.incoming && !s->move.pending);
        if (s->source->owned && s->lanes) {
            // Обновление позиции не чаще одного раза за 32 КиБ продвижения.
            uint32_t progress = 0;
            for (unsigned i = 0; i < MEDIA_LANES; i++) progress += s->acked.bytes[i]-s->base.bytes[i];
            if (progress >= s->reported+MEDIA_STRIDE) {
                media_download_seed_report(s->source,s->dst_ed,s->transfer_id,s->lanes,&s->acked);
                s->reported = progress;
            }
        }
        if (md->trace_routes && s->slot->traced_us != now) {
            s->slot->traced_us = now;
            md_trace_slot(s,&stats,now,dt);
            const struct ETCP_ROUTER_CONN* c = NULL;
            if (stats.queued_age_us >= 500000 || stats.inflight_age_us >= 500000)
                c = etcp_router_conn_lookup(md->inst,s->group_id,s->dst_ed,ETCP_RT_ID_MEDIA_DELIVERY);
            if (c) MD_SEARCH(s->source->media_id,s->source->chunk,"tx_wait",
                "id=%s peer=%s unacked=%u ack=%u sent=%u enqueued=%u queue_ms=%llu flight_ms=%llu queued=%llu inflight=%llu "
                "pair_used=%llu pair_window=%llu pair_blocked=%d transit=%u no_route=%d remote_busy=%d probing=%d "
                "preparing=%u crypto_wait=%u waiter=%u link_q=%d watchdog=%u",
                PROFILE_UUID(s->transfer_id),sc_public_key_hex(s->dst_ed,(char[65]){0}),s->slot->unacked,stats.ack_next_seq,c->tx_sent,c->tx_seq,
                (unsigned long long)(stats.queued_age_us/1000),(unsigned long long)(stats.inflight_age_us/1000),
                (unsigned long long)stats.queued_bytes,(unsigned long long)stats.inflight_bytes,
                (unsigned long long)stats.pair_inflight_bytes,(unsigned long long)stats.pair_window_bytes,stats.pair_blocked,
                stats.transit_bytes,stats.no_route,stats.receive_busy,stats.probing,c->preparing,c->crypto_waiting,
                !!(c->send_waiter.internal || c->send_waiter.call_soon_id),c->send_waiter_q ? c->send_waiter_q->count : -1,!!c->watchdog_timer);
        }
        s->slot->measured += s->slot->sample_bytes;
        total += s->slot->sample_bytes;
        s->slot->sample_bytes = 0;
        if (stats.rtt_us > max_rtt) max_rtt = stats.rtt_us;
        uint32_t pos;
        if (!invalid && stats.pair_blocked) invalid = "router_window";
        if (s->move.pending || s->move.incoming) invalid = "seed_move";
        if (!invalid && s->offset >= s->end) invalid = "end";
        if (!invalid && (s->starved || !md_next_data(s,NULL,&pos,NULL))) invalid = "source";
        s->starved = 0;
        uint64_t age = stats.queued_age_us;
        if (s->blocked_at && now - s->blocked_at > age) age = now - s->blocked_at;
        if (age > delay) delay = age;
        if (!tx->probing && !s->slot->paused_at && now >= s->slot->retry_probe && s->slot->measured >= 16384 && (!candidate || age > best)) {
            unsigned protected_mask = md_first_copy_mask(s);
            if (protected_mask) {
                if (md->trace_routes)
                    MD_SEARCH(s->source->media_id,s->source->chunk,"seed_protect","id=%s mask=%u delay_us=%llu",
                              PROFILE_UUID(s->transfer_id),protected_mask,(unsigned long long)age);
                continue;
            }
            candidate = s;
            best = age;
        }
    }
    if (md->planner) {
        for (struct stream_ctx* s = md->streams; s; s = s->next)
            if (s->source->verified && s->lag.mask) md_plan_complete_lag(s,now/100);
    }
    tx->queue_sample = md_time_sample(delay/1000);
    if (!tx->probing) {
        for (struct stream_ctx* s = md->streams; s; s = s->next) md_seed_tick(s,now/100);
    }
    if (!tx->mode) {
        for (struct stream_ctx* s = md->streams; s; s = s->next) {
            if (!md_relay_pressure(s->source,now,tx->changed || tx->probing)) continue;
            tx->sampled = now;
            tx->next_probe = now + 3000000;
            md_tx_arm(md);
            return;
        }
    }
    int stable = !invalid;
    tx->changed = 0;
    tx->sampled = now;
    DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "MD_TX t=%llu slots=%u limit=%u delay_us=%llu rtt_us=%llu ack=%llu dt_us=%llu stable=%d reason=%s",
        (unsigned long long)now, tx->used_slots, tx->limit, (unsigned long long)delay, (unsigned long long)max_rtt,
        (unsigned long long)total, (unsigned long long)dt, stable, invalid ? invalid : "ok");
    if (tx->probing) {
        tx->probing = 0;
        tx->next_probe = now + 3000000;
        tx->high = tx->rising = tx->quiet = 0;
        if (paused) {
            double gain = 0;
            uint64_t residual = paused->slot->measured;
            enum md_probe_result result = md_probe_decide(tx->candidate, tx->others, tx->base_time,
                residual, total-residual, dt, tx->percent, &gain);
            if (!stable) result = MD_PROBE_INVALID;
            DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "MD_PROBE t=%llu id=%s peer=%s slots=%u base_us=%llu pause_us=%llu delay_us=%llu "
                "candidate=%llu others=%llu residual=%llu after=%llu gain_pct=%.2f reason=%s decision=%s",
                (unsigned long long)now, PROFILE_UUID(paused->transfer_id), sc_public_key_hex(paused->dst_ed, (char[65]){0}),
                tx->used_slots, (unsigned long long)tx->base_time, (unsigned long long)dt, (unsigned long long)tx->delay,
                (unsigned long long)tx->candidate, (unsigned long long)tx->others, (unsigned long long)residual,
                (unsigned long long)(total-residual), gain, invalid ? invalid : result == MD_PROBE_INVALID ? "residual" : "ok",
                result == MD_PROBE_DROP ? "drop" : result == MD_PROBE_RESUME ? "resume" : stable ? "residual" : "invalid");
            if (result == MD_PROBE_DROP) {
                paused->slot->paused_at = 0;
                md_tx_stop(paused);
            } else md_tx_resume(md, paused->slot, now);
        }
    } else {
        tx->rising = delay > 100000 && delay > tx->delay ? tx->rising + 1 : 0;
        tx->high = delay > 250000 ? tx->high + 1 : 0;
        tx->quiet = delay < 100000 && tx->used_slots == tx->limit ? tx->quiet + 1 : 0;
        if (tx->mode != 1 && stable && candidate && tx->used_slots >= 2 && now >= tx->next_probe &&
            (tx->high >= 2 || tx->rising >= 2)) {
            if (tx->mode == 2) {
                tx->next_probe = now + 3000000;
                md_tx_stop(candidate);
            } else {
                tx->probing = 1;
                tx->base_time = dt;
                tx->candidate = candidate->slot->measured;
                tx->others = total - tx->candidate;
                for (struct stream_ctx* s = md->streams; s; s = s->next)
                    if (s->slot == candidate->slot) stream_account_wait(s);
                candidate->slot->paused_at = now;
                DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "TX probe start id=%s slots=%u delay_us=%llu", PROFILE_UUID(candidate->transfer_id),
                            tx->used_slots, (unsigned long long)delay);
            }
        } else if (tx->mode != 1 && tx->quiet * tx->period_ms >= 3000 && now < tx->demand_until &&
                   now >= tx->next_growth && tx->limit < 15) {
            tx->limit++;
            tx->quiet = 0;
            DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "TX increased slots=%u delay_us=%llu", tx->limit, (unsigned long long)delay);
            md_slot_notify(md);
        }
    }
    tx->delay = delay;
    if (md_tx_arm(md) && tx->probing) {
        tx->probing = 0;
        md_tx_resume(md, candidate->slot, now);
    }
}

static void md_reservation_finish(struct md_reservation* r, const char* why);
static int md_bad_blocked(struct media_delivery_ctx* md, uint64_t group, const struct media_pkt_block_req* request);
static void md_reservation_try(struct md_reservation* r);

/* BLOCK_REQ подтверждает UP получателя. После DOWN старые UUID больше не выдаём. */
static void md_tx_connected(struct CONN_MGR_HANDLE* h, const uint8_t peer[32], uint64_t group,
                            enum conn_mgr_event event, void* arg) {
    struct md_tx_slot* slot = arg;
    if (!h || slot->cm != h) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA,"media: stale TX CM event group=%llx",(unsigned long long)group);
        return;
    }
    slot->up = event == CONN_EVENT_UP;
    if (slot->reservation) {
        struct md_reservation* r = slot->reservation;
        MD_EVENT(r->request.transfer_id,"tx_cm","peer=%s event_code=%d up=%d",sc_public_key_hex(peer,(char[65]){0}),event,slot->up);
        if (slot->up) {
            MD_EVENT(r->request.transfer_id,"tx_up","tx_path=%s",md_cm_path(slot->md->inst,group,peer));
            md_reservation_try(r);
        } else {
            DEBUG_WARN(DEBUG_CATEGORY_MEDIA,"media: reserved TX connection unavailable event=%d",event);
            md_block_reply(slot->md,group,peer,&r->request,1);
            md_reservation_finish(r,"connection_lost");
        }
        return;
    }
    for (struct stream_ctx *sc = slot->md->streams, *next; sc; sc = next) {
        next = sc->next;
        if (sc->slot != slot) continue;
        MD_EVENT(sc->transfer_id,"tx_cm","peer=%s event_code=%d up=%d",sc_public_key_hex(peer,(char[65]){0}),event,slot->up);
        if (slot->up) {
            MD_EVENT(sc->transfer_id,"tx_up","tx_path=%s",md_cm_path(sc->md->inst,group,peer));
            if (!stream_schedule(sc)) continue;
        }
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA,"media: TX CM stopped block=%u event=%d",sc->source->chunk,event);
        int last = slot->refs == 1;
        stream_free(sc);
        if (last) return;
    }
}

/* При равном числе адресатов сравниваем записанные полосы. Равенство
 * разрешает стартовая позиция получателя. */
static unsigned md_best_lane(const struct media_block_source* src, unsigned mask, unsigned first) {
    unsigned best = MEDIA_LANES;
    uint32_t score = 0;
    for (unsigned k = 0; k < MEDIA_LANES; k++) {
        unsigned i = (first+k) % MEDIA_LANES;
        if (!(mask & (1u<<i))) continue;
        if (!src || src->author_size) return i;
        uint32_t value = md_lane_ready(src,i);
        if (best == MEDIA_LANES || value > score) { best = i; score = value; }
    }
    return best;
}

/* CHECK ничего не резервирует. REQ повторно выбирает маску, в том числе после SQL.
 * Разветвляем полосу только после исчерпания свободных. */
static unsigned md_offer(struct media_delivery_ctx* md, uint64_t group, const uint8_t peer[32], const struct media_pkt_block_req* req,
                         const struct media_block_source* source, unsigned ready) {
    struct md_assignments a = md_assignments(md,group,peer,req);
    unsigned blocked = a.locked | (source ? source->suspended : 0);
    // Всплеск CHECK может прийти между двумя REQ даже у автора. Следующим
    // соседям предлагаем другие полосы или адреса. Точный CHECK и REQ не задерживаем.
    struct md_swarm* advice = req->check && req->negotiate != MEDIA_GRANT_EXACT && ready ?
        md_swarm_get(md,group,req->media_id,req->block_id) : NULL;
    uint64_t now = get_time_tb();
    uint64_t interval = req->check == MEDIA_CHECK_AUTHOR ? 5000 : 2000;
    unsigned recent = 0;
    for (unsigned i = 0; advice && i < MEDIA_LANES; i++)
        if (advice->advised[i] && now < advice->advised[i]+interval) recent |= 1u<<i;
    // При восстановлении сразу предлагаем свободную полосу. Если её уже
    // раздаём, не направляем весь всплеск CHECK за одной повторной выдачей.
    if (req->negotiate == MEDIA_GRANT_REPAIR) recent &= a.used;
    blocked |= recent;
    unsigned selected = 0, offer = 0, pressure_mask = 0;
    if (req->negotiate == MEDIA_GRANT_EXACT) {
        if (!(req->lanes & blocked)) selected = req->lanes;
    } else if (a.budget) {
        unsigned free = ~(blocked | a.used | a.finished);
        offer = ready & free;
        unsigned allowed = free;
        if (!offer) {
            allowed = a.repeat & ~(blocked | a.twice);
            if (ready & allowed & ~a.used) allowed &= ~a.used;
            if (source && source->pressure) pressure_mask = ready & allowed;
            else offer = ready & allowed;
        }
        unsigned i = md_best_lane(source,offer,req->first);
        if (i < MEDIA_LANES) {
            unsigned bit = 1u<<i, other = 1u<<(i^1);
            selected = bit;
            if (a.budget >= 2 && (req->lanes & allowed & other) &&
                ((offer & other) || (source && !req->from[i^1] && (media_download_feed(source,peer,bit) & other)))) selected |= other;
        }
    }
    for (unsigned i = 0; advice && i < MEDIA_LANES; i++)
        if (selected & (1u<<i)) advice->advised[i] = now;
    MD_SEARCH(req->media_id,req->chunk,"grant","id=%s check=%u requested=%u ready=%u used=%u twice=%u finished=%u selected=%u mode=%u "
              "owner=%u locked=%u repeat_ok=%u candidates=%u recovery=%u advised=%u policy=%s "
              "budget=%u suspended=%u streak=%u backlog=%u pressure_mask=%u",PROFILE_UUID(req->transfer_id),req->check,req->lanes,ready,
              a.used,a.twice,a.finished,selected,req->negotiate,a.author,a.locked,a.repeat,offer,selected & a.recovery,recent,
              a.author ? "owner" : "progress",a.budget,source ? source->suspended : 0,
              source ? source->pressure : 0,source ? source->backlog : 0,pressure_mask);
    return selected;
}

/* На растущем файле учитываем только записанную следующую часть. */
static unsigned md_available_mask(const struct media_pkt_block_req* req, const struct media_block_source* src) {
    unsigned ready = 0;
    for (unsigned i = 0; i < MEDIA_LANES; i++) {
        if (!(req->lanes & (1u<<i))) continue;
        uint32_t size = md_lane_size(src->size,i), pos = req->from[i];
        if (pos >= size) continue;
        uint32_t next = pos + MEDIA_PIECE_BYTES - pos % MEDIA_PIECE_BYTES;
        if (md_lane_ready(src,i) >= (next < size ? next : size)) ready |= 1u<<i;
    }
    return ready;
}

/* Одно уведомление на назначение, а не на каждый запрос к автору. Передача
 * без содержимого файла. Получатель проверит позицию и доступность через CHECK. */
static void md_announce_branch(struct stream_ctx* sc) {
    struct media_block_source* src = sc->source;
    if (!src->author_size || !sc->lanes) return;
    struct md_swarm* swarm = md_swarm_get(sc->md,sc->group_id,src->media_id,src->block_id);
    if (!swarm || swarm->seeded) return;
    unsigned mask = sc->lanes & ~swarm->confirmed;
    for (unsigned i = 0; i < MEDIA_LANES; i++)
        if (!memcmp(swarm->downstream[i],sc->dst_ed,32)) mask &= ~(1u<<i);
    if (!mask) return;
    // Первый получатель ещё не знал о следующем. Замыкаем цепочку одним
    // встречным SOURCES на новую ветвь, без отмены или резервирования.
    struct media_pkt_block_req hint = {.chunk=src->chunk,.lanes=mask};
    memcpy(hint.media_id,src->media_id,16);
    memcpy(hint.block_id,src->block_id,16);
    for (struct stream_ctx* other = sc->md->streams; other; other = other->next) {
        if (!other->lanes || !md_same_block(other,sc->group_id,&hint) || !memcmp(other->dst_ed,sc->dst_ed,32)) continue;
        memcpy(hint.transfer_id,other->transfer_id,16);
        md_recommend(sc->md,sc->group_id,other->dst_ed,&hint,0,0);
        break;
    }
    uint8_t supers[10][32];
    int count = md_collect_supernodes(sc->md->inst,sc->group_id,supers);
    struct media_pkt_branch packet = {.subcmd=MEDIA_SUBCMD_BRANCH,.lanes=mask};
    memcpy(packet.media_id,src->media_id,16);
    memcpy(packet.block_id,src->block_id,16);
    memcpy(packet.peer,sc->dst_ed,32);
    for (int i = 0; i < count; i++) {
        if (md_send_key(sc->md->inst,sc->group_id,supers[i],(const uint8_t*)&packet,sizeof(packet),1))
            DEBUG_WARN(DEBUG_CATEGORY_MEDIA,"swarm branch notification failed block=%u mask=%u",src->chunk,mask);
        else MD_SEARCH(src->media_id,src->chunk,"branch","peer=%s via=%s mask=%u",
                       sc_public_key_hex(sc->dst_ed,(char[65]){0}),sc_public_key_hex(supers[i],(char[65]){0}),mask);
    }
}

static void md_receive_branch(struct media_delivery_ctx* md, uint64_t group, const uint8_t sender[32], const uint8_t* data, size_t len) {
    const struct media_pkt_branch* r = (const void*)data;
    uint8_t x[32];
    if (len != sizeof(*r) || !r->lanes || !memcmp(sender,r->peer,32) ||
        sc_identity_public_x("media branch",r->peer,x) != SC_OK ||
        md_group_role(md,group,md->inst->my_ed25519_pubkey) != 1 ||
        !topo_group_chat_key_allowed(md->inst,group,sender) || !topo_group_chat_key_allowed(md->inst,group,r->peer)) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA,"swarm branch invalid peer, role or length=%zu",len);
        return;
    }
    struct md_swarm* s = md_swarm_get(md,group,r->media_id,r->block_id);
    if (!s) return;
    uint64_t now = get_time_tb();
    if (now >= s->branch_until) s->branches = 0;
    s->branch_until = now+120000;
    s->branches |= r->lanes;
    for (unsigned i = 0; i < MEDIA_LANES; i++)
        if (r->lanes & (1u<<i)) memcpy(s->branch_peer[i],r->peer,32);
    DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA,"swarm branch %.8s peer=%.12s mask=%u",PROFILE_UUID(r->block_id),
                sc_public_key_hex(r->peer,(char[65]){0}),r->lanes);
}

static uint32_t md_tx_serial(struct media_delivery_ctx* md) {
    if (!++md->tx.serial) md->tx.serial++;
    return md->tx.serial;
}

/* Если кандидат уже получает другие полосы от нас, оцениваем его долю
 * после добавления ещё одной. Не выдаём за скорость DATA время ответа на CHECK. */
static uint64_t md_seed_rate(struct media_delivery_ctx* md, struct md_tx_slot* slot, uint64_t now) {
    if (!slot) return 0;
    uint64_t rate = 0;
    unsigned count = 0;
    for (struct stream_ctx* s = md->streams; s; s = s->next) {
        if (s->slot != slot) continue;
        for (unsigned i = 0; i < MEDIA_LANES; i++) {
            if (!(s->lanes & (1u<<i)) || s->acked.bytes[i] >= md_lane_size(s->source->size,i)) continue;
            count++;
            if (now > s->started_tb+5000)
                rate += (s->acked.bytes[i]-s->base.bytes[i])*10000ULL/(now-s->started_tb);
        }
    }
    return rate/(count+1);
}

/* Одно адресное предложение без резерва. Даже после SQL у автора должны
 * совпасть адресат, блок, поколение предложения и единственная полоса. */
static struct stream_ctx* md_seed_match(struct media_delivery_ctx* md, uint64_t group, const uint8_t peer[32],
                                        const struct media_pkt_block_req* req) {
    uint64_t now = get_time_tb();
    for (struct stream_ctx* s = md->streams; s; s = s->next) {
        unsigned bit = s->move.lane;
        if (!(req->lanes & bit) || !(s->lanes & bit) || !s->slot->up || s->slot->paused_at || s->move.pending ||
            !md_same_block(s,group,req) || !memcmp(peer,s->dst_ed,32)) continue;
        if (req->check) {
            if (s->move.retry_tb <= now || s->move.offer || md->tx.probing) continue;
        } else if (req->seed_move != s->move.offer || now >= s->move.until_tb || memcmp(s->move.peer,peer,32)) continue;
        unsigned i = 0;
        while (!(bit & (1u<<i))) i++;
        uint32_t size = md_lane_size(s->source->size,i), at = s->acked.bytes[i], from = req->from[i];
        if (from > s->cursor.bytes[i] || s->cursor.bytes[i]+MEDIA_PIECE_BYTES >= size) continue;
        uint64_t old_rate = (at-s->base.bytes[i])*10000ULL/(now-s->started_tb+1);
        struct md_tx_slot* slot = md_find_slot(md,group,peer,req);
        uint64_t rate = md_seed_rate(md,slot,now);
        int stalled = md_lane_idle(s,i,now) >= MEDIA_DL_STALL_TIMEOUT_TB;
        uint64_t eta = old_rate ? (size-at)*1000ULL/old_rate : 0;
        uint64_t next = rate ? (size-from)*1000ULL/rate : 0;
        int near_ack = from+4*MEDIA_PIECE_BYTES >= at;
        uint32_t catchup = s->cursor.bytes[i]-from+MEDIA_PIECE_BYTES;
        int fits = !slot || (rate && catchup*10000ULL <= rate*MEDIA_DL_STALL_TIMEOUT_TB);
        // Если не пришло ни одного ACK за полный интервал простоя, допускаем
        // дальнего кандидата. Догонять префикс дольше можно только при поступлении ACK.
        int take = stalled || (fits && catchup <= 7*MEDIA_PIECE_BYTES && (rate ? next*10 < eta*9 : near_ack));
        MD_SEARCH(req->media_id,req->chunk,"seed_choice","id=%s previous_id=%s mask=%u acked=%u from=%u eta_ms=%llu next_ms=%llu "
                  "stalled=%d catchup=%u fits=%d decision=%s",PROFILE_UUID(req->transfer_id),PROFILE_UUID(s->transfer_id),bit,at,from,
                  (unsigned long long)eta,(unsigned long long)next,stalled,catchup,fits,take ? "try" : "keep");
        if (!take) continue;
        if (req->check) {
            s->move.offer = md_tx_serial(md);
            s->move.until_tb = now+MEDIA_DL_STALL_TIMEOUT_TB;
            s->move.retry_tb = s->move.until_tb;
            memcpy(s->move.peer,peer,32);
        }
        return s;
    }
    return NULL;
}

/* Если прежняя цепочка уже содержит адрес с продолжением, уточняем его
 * состояние напрямую. Иначе спрашиваем первый узел известной координатору ветви. */
static const uint8_t* md_path_target(struct media_delivery_ctx* md, const struct md_swarm* s, unsigned lane,
                                     const struct media_pkt_path_state* msg, const uint8_t peer[32], uint64_t now) {
    struct TOPO_GROUP* g = topo_groups_find(md->inst->topo_groups,s->group);
    const uint8_t* best = NULL;
    unsigned score = 0, current = msg->hops[msg->count-1].progress & MEDIA_HOP_PARTS;
    for (unsigned j = 0; g && j+2 < msg->count; j++) {
        const struct media_lane_hop* hop = msg->hops+j;
        unsigned parts = hop->progress & MEDIA_HOP_PARTS;
        if (parts <= current || (hop->stamp & MEDIA_HOP_ORIGIN)) continue;
        const struct TOPO_GROUP_NODE* node = topo_address_find(g,hop->node,NULL);
        unsigned rank = parts*16+(hop->stamp >> MEDIA_HOP_SLOTS);
        if (!node || rank <= score || !memcmp(node->ed25519,peer,32) ||
            !memcmp(node->ed25519,md->inst->my_ed25519_pubkey,32) ||
            !topo_group_chat_key_allowed(md->inst,s->group,node->ed25519)) continue;
        score = rank;
        best = node->ed25519;
    }
    if (best) return best;
    if (s->branch_until > now && (s->branches & (1u<<lane))) return s->branch_peer[lane];
    if (s->author_size && (s->partial_at[lane] || s->forwarded_until[lane] > now)) return s->downstream[lane];
    return NULL;
}

static struct md_path_coordination* md_coordination(struct md_swarm* s) {
    if (!s->coordination) {
        s->coordination = u_calloc(1,sizeof(*s->coordination));
        if (!s->coordination) DEBUG_ERROR(DEBUG_CATEGORY_MEDIA,"swarm path control allocation failed");
    }
    return s->coordination;
}

static int md_path_granted(struct media_delivery_ctx* md, uint64_t group, const uint8_t peer[32],
                           const struct media_pkt_block_req* req, const struct media_block_source* src) {
    if (!src || src->author_size || req->seed_move || req->check || md_lane_count(req->lanes) != 1) return 0;
    struct md_swarm* s = md_swarm_get(md,group,req->media_id,req->block_id);
    if (!s || !s->coordination) return 0;
    unsigned lane = 0;
    while (!(req->lanes & (1u<<lane))) lane++;
    struct md_path_grant* grant = s->coordination->grants+lane;
    struct media_pkt_cancel identity = {.chunk=req->chunk};
    memcpy(identity.media_id,req->media_id,16);
    memcpy(identity.block_id,req->block_id,16);
    if (get_time_tb() >= grant->until || memcmp(grant->receiver,peer,32) || memcmp(grant->id,req->transfer_id,16) ||
        !topo_group_chat_key_allowed(md->inst,group,grant->coordinator) ||
        media_download_path_source(md->inst,group,grant->coordinator,&identity,
                                   md_group_role(md,group,grant->coordinator) == 1) != src) return 0;
    grant->until = 0;
    MD_SEARCH(req->media_id,req->chunk,"path_priority","id=%s mask=%u active=%u slot_limit=%u",
              PROFILE_UUID(req->transfer_id),req->lanes,md->tx.used_slots,md->tx.limit);
    return 1;
}

static void md_path_control(struct media_delivery_ctx* md, uint64_t group, const uint8_t peer[32], const uint8_t* data, size_t len) {
    struct UTUN_INSTANCE* inst = md->inst;
    const struct media_pkt_cancel* q = (const void*)data;
    if (!md->path_coordination) return;
    if (len < sizeof(*q) || md_lane_count(q->lanes) != 1 || !memcmp(q->transfer_id,(uint8_t[16]){0},16) ||
        !topo_group_chat_key_allowed(inst,group,peer) || !memcmp(peer,inst->my_ed25519_pubkey,32)) goto invalid;
    unsigned lane = 0;
    while (!(q->lanes & (1u<<lane))) lane++;
    uint64_t now = get_time_tb();
    if (q->subcmd == MEDIA_SUBCMD_PATH_GUIDE) {
        if (len != sizeof(struct media_pkt_path_guide)) goto invalid;
        media_download_path_guide(inst,group,peer,(const void*)data,md_group_role(md,group,peer) == 1);
        return;
    }
    if (q->subcmd == MEDIA_SUBCMD_PATH_QUERY) {
        const struct media_pkt_path_query* query = (const void*)data;
        if (len != sizeof(*query) || !memcmp(query->receiver,inst->my_ed25519_pubkey,32) ||
            !topo_group_chat_key_allowed(inst,group,query->receiver)) goto invalid;
        struct media_block_source* src = media_download_path_source(inst,group,peer,q,md_group_role(md,group,peer) == 1);
        if (!src || !src->owned || src->author_size) {
            MD_SEARCH(q->media_id,q->chunk,"path_skip","id=%s reason=no_active_source_or_role",PROFILE_UUID(q->transfer_id));
            return;
        }
        struct md_swarm* s = md_swarm_get(md,group,q->media_id,q->block_id);
        if (!s || !md_coordination(s)) return;
        struct md_path_grant* grant = s->coordination->grants+lane;
        if (now < grant->until) {
            MD_SEARCH(q->media_id,q->chunk,"path_skip","id=%s reason=grant_pending",PROFILE_UUID(q->transfer_id));
            return;
        }
        uint8_t buf[sizeof(struct media_pkt_path_state)+MEDIA_PATH_HOPS*sizeof(struct media_lane_hop)] = {0};
        struct media_pkt_path_state* state = (void*)buf;
        state->query = *q;
        state->query.subcmd = MEDIA_SUBCMD_PATH_STATE;
        state->count = md_lane_snapshot(src,lane,state->hops,now);
        // Для выдачи обещаем только части, которые уже можно прочитать с диска.
        struct media_lane_hop* tail = state->hops+state->count-1;
        unsigned ready = md_parts(md_lane_ready(src,lane));
        tail->progress = (tail->progress & ~MEDIA_HOP_PARTS) | ready;
        unsigned bytes = sizeof(*state)+state->count*sizeof(*tail);
        if (md_send_key(inst,group,peer,buf,bytes,1)) goto failed;
        memcpy(grant->id,q->transfer_id,16);
        memcpy(grant->receiver,query->receiver,32);
        memcpy(grant->coordinator,peer,32);
        grant->until = now+40000;
        MD_SEARCH(q->media_id,q->chunk,"path_state","id=%s mask=%u parts=%u slots=%u hops=%u control_bytes=%u",
                  PROFILE_UUID(q->transfer_id),q->lanes,ready,tail->stamp >> MEDIA_HOP_SLOTS,state->count,bytes);
        return;
    }
    const struct media_pkt_path_state* msg = (const void*)data;
    uint32_t sender;
    if (len < sizeof(*msg) || !msg->count || msg->count > MEDIA_PATH_HOPS ||
        len != sizeof(*msg)+msg->count*sizeof(*msg->hops) || topo_address_short(peer,&sender) ||
        msg->hops[msg->count-1].node != sender) goto invalid;
    for (unsigned j = 0; j < msg->count; j++) {
        const struct media_lane_hop* hop = msg->hops+j;
        if (hop->node > INT32_MAX || (hop->stamp & MEDIA_HOP_MS) >= 1000 ||
            (hop->progress & MEDIA_HOP_PARTS) > MEDIA_BLOCK_SIZE_MAX/MEDIA_STRIDE) goto invalid;
    }
    struct md_swarm* s = md_swarm_get(md,group,q->media_id,q->block_id);
    if (!s || (!s->author_size && md_group_role(md,group,inst->my_ed25519_pubkey) != 1)) goto invalid;
    if (!md_coordination(s)) return;
    struct md_path_round* round = s->coordination->rounds+lane;
    const struct media_lane_hop* last = msg->hops+msg->count-1;
    unsigned parts = last->progress & MEDIA_HOP_PARTS;
    if (q->subcmd == MEDIA_SUBCMD_PATH_ALERT) {
        if (round->started && now < round->started+20000) {
            MD_SEARCH(q->media_id,q->chunk,"path_skip","id=%s reason=recent_query",PROFILE_UUID(q->transfer_id));
            return;
        }
        const uint8_t* target = md_path_target(md,s,lane,msg,peer,now);
        uint32_t short_id;
        if (!target || !memcmp(target,peer,32) || !memcmp(target,inst->my_ed25519_pubkey,32) ||
            !topo_group_chat_key_allowed(inst,group,target) || topo_address_short(target,&short_id) ||
            (msg->count >= 2 && msg->hops[msg->count-2].node == short_id)) {
            MD_SEARCH(q->media_id,q->chunk,"path_skip","id=%s reason=no_alternative",PROFILE_UUID(q->transfer_id));
            return;
        }
        struct media_pkt_path_query query = {.query=*q};
        query.query.subcmd = MEDIA_SUBCMD_PATH_QUERY;
        memcpy(query.receiver,peer,32);
        if (md_send_key(inst,group,target,(const uint8_t*)&query,sizeof(query),1)) goto failed;
        memcpy(round->id,q->transfer_id,16);
        memcpy(round->receiver,peer,32);
        memcpy(round->target,target,32);
        round->parts = parts;
        round->started = now;
        MD_SEARCH(q->media_id,q->chunk,"path_query","id=%s peer=%s mask=%u parts=%u control_bytes=%zu",
                  PROFILE_UUID(q->transfer_id),sc_public_key_hex(target,(char[65]){0}),q->lanes,parts,sizeof(query));
        return;
    }
    if (!round->started || now >= round->started+20000 || memcmp(q->transfer_id,round->id,16) ||
        memcmp(round->target,peer,32)) {
        MD_SEARCH(q->media_id,q->chunk,"path_skip","id=%s reason=stale_reply",PROFILE_UUID(q->transfer_id));
        return;
    }
    memset(round->id,0,sizeof(round->id));
    if (parts <= round->parts) {
        MD_SEARCH(q->media_id,q->chunk,"path_skip","id=%s reason=no_lead parts=%u",PROFILE_UUID(q->transfer_id),parts);
        return;
    }
    struct media_pkt_path_guide guide = {.query=*q};
    guide.query.subcmd = MEDIA_SUBCMD_PATH_GUIDE;
    memcpy(guide.candidate.peer,peer,32);
    guide.candidate.parts[lane] = parts;
    guide.candidate.lanes = q->lanes;
    if (md_send_key(inst,group,round->receiver,(const uint8_t*)&guide,sizeof(guide),1)) goto failed;
    MD_SEARCH(q->media_id,q->chunk,"path_guide","id=%s peer=%s mask=%u lead_parts=%u control_bytes=%zu",
              PROFILE_UUID(q->transfer_id),sc_public_key_hex(peer,(char[65]){0}),q->lanes,parts-round->parts,sizeof(guide));
    return;
invalid:
    DEBUG_WARN(DEBUG_CATEGORY_MEDIA,"swarm invalid path control cmd=%u len=%zu",data[0],len);
    return;
failed:
    DEBUG_WARN(DEBUG_CATEGORY_MEDIA,"swarm path control send failed cmd=%u block=%u",q->subcmd,q->chunk);
}

static struct md_reservation* md_reserved(struct media_delivery_ctx* md, uint64_t group, const uint8_t peer[32],
                                          const struct media_pkt_block_req* req) {
    for (struct md_reservation* r = md->reservations; r; r = r->next)
        if (r->source->group_id == group && !memcmp(r->peer,peer,32) && r->request.chunk == req->chunk &&
            !memcmp(r->request.media_id,req->media_id,16) && !memcmp(r->request.block_id,req->block_id,16)) return r;
    return NULL;
}

static void md_retire_id(struct media_delivery_ctx* md, uint64_t group, const uint8_t peer[32], const uint8_t id[16]) {
    unsigned i = md->retired_next++ % (sizeof(md->retired)/sizeof(md->retired[0]));
    md->retired[i].group = group;
    md->retired[i].until = get_time_tb()+2*MEDIA_RESERVE_TTL_TB;
    memcpy(md->retired[i].peer,peer,32);
    memcpy(md->retired[i].id,id,16);
}

static void md_unlink_reservation(struct md_reservation* r) {
    struct media_delivery_ctx* md = r->slot->md;
    struct md_reservation** link = &md->reservations;
    while (*link != r) link = &(*link)->next;
    *link = r->next;
    if (r->timer) uasync_cancel_timeout(md->inst->ua,r->timer);
    r->slot->reservation = NULL;
    md_retire_id(md,r->source->group_id,r->peer,r->request.transfer_id);
}

static void md_reservation_finish(struct md_reservation* r, const char* why) {
    struct media_delivery_ctx* md = r->slot->md;
    md_unlink_reservation(r);
    MD_SEARCH(r->request.media_id,r->request.chunk,"reserve_end","id=%s reason=%s",PROFILE_UUID(r->request.transfer_id),why);
    if (r->slot->cm) conn_mgr_close(r->slot->cm);
    md->tx.used_slots--;
    md_block_release(r->source);
    u_free(r->slot);
    u_free(r);
    if (md->initialized) md_slot_notify(md);
}

static void md_reservation_timeout(void* arg) {
    struct md_reservation* r = arg;
    r->timer = NULL;
    DEBUG_WARN(DEBUG_CATEGORY_MEDIA,"media reserve expired id=%s confirmed=%u up=%d",
               PROFILE_UUID(r->request.transfer_id),!!r->confirm.subcmd,r->slot->up);
    md_reservation_finish(r,"timeout");
}

static void md_clear_reservations(struct media_delivery_ctx* md, uint64_t group) {
    for (struct md_reservation *r = md->reservations, *next; r; r = next) {
        next = r->next;
        if (!group || r->source->group_id == group) md_reservation_finish(r,"shutdown");
    }
}

static int md_send_grant(struct md_reservation* r) {
    struct media_pkt_block_req grant = r->request;
    grant.subcmd = MEDIA_SUBCMD_GRANTED;
    grant.lanes = r->lanes;
    memcpy(grant.slot,r->slot->id,16);
    MD_SEARCH(grant.media_id,grant.chunk,"reserved","id=%s peer=%s mask=%u",PROFILE_UUID(grant.transfer_id),
              sc_public_key_hex(r->peer,(char[65]){0}),grant.lanes);
    return md_send_key(r->slot->md->inst,r->source->group_id,r->peer,(const uint8_t*)&grant,sizeof(grant),0);
}

static void md_reserve(struct media_delivery_ctx* md, uint64_t group, const uint8_t peer[32],
                       const struct media_pkt_block_req* req, struct media_block_source* source, unsigned lanes) {
    struct md_reservation* r = u_calloc(1,sizeof(*r));
    struct md_tx_slot* slot = r ? u_calloc(1,sizeof(*slot)) : NULL;
    if (!slot || media_index_generate_uuid(slot->id)) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA,"media reserve allocation or UUID failed");
        u_free(slot); u_free(r); md_block_release(source); md_block_reply(md,group,peer,req,1); return;
    }
    slot->md = md; slot->reservation = r;
    r->slot = slot; r->source = source; r->request = *req; r->lanes = lanes;
    memcpy(r->peer,peer,32);
    r->next = md->reservations; md->reservations = r;
    md->tx.used_slots++;
    r->deadline = get_time_tb()+MEDIA_RESERVE_TTL_TB;
    r->timer = uasync_set_timeout(md->inst->ua,MEDIA_RESERVE_TTL_TB,r,md_reservation_timeout,"md_reserve");
    if (!r->timer || md_send_grant(r)) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA,"media reserve grant failed chunk=%u",req->chunk);
        md_reservation_finish(r,"grant_failed"); return;
    }
    MD_EVENT(req->transfer_id,"tx_cm_open","peer=%s",sc_public_key_hex(peer,(char[65]){0}));
    if (conn_mgr_open(md->inst,group,peer,md_tx_connected,slot,&slot->cm) || !slot->cm) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA,"media reserve TX CM failed chunk=%u",req->chunk);
        md_reservation_finish(r,"cm_failed"); md_block_reply(md,group,peer,req,1);
    }
}

/* Ссылка на источник переходит выдаче. Для нового слота место уже учтено при RESERVE. */
static void md_begin_stream(struct media_delivery_ctx* md, uint64_t group_id, const uint8_t peer[32],
    const struct media_pkt_block_req* req, struct media_block_source* source, struct md_tx_slot* slot,
    unsigned lanes, struct stream_ctx* previous) {
    uint32_t start = media_block_req_offset(req), end = lanes ? 0 : source->size;
    for (unsigned i = 0; i < MEDIA_LANES; i++)
        if (lanes & (1u<<i)) end += md_lane_size(source->size,i)-req->from[i];
    struct stream_ctx* sc = u_calloc(1,sizeof(*sc));
    if (!sc || !etcp_router_conn_get_key(md->inst,group_id,peer,ETCP_RT_ID_MEDIA_DELIVERY) ||
        (!slot->refs && !source->owned && md_file_load_inc(md,req->media_id,peer) < 0)) {
        if (!slot->refs) {
            conn_mgr_close(slot->cm); u_free(slot);
            md->tx.used_slots--;
            md_slot_notify(md);
        }
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA,"media cannot start confirmed TX chunk=%u",req->chunk);
        u_free(sc); md_block_release(source); md_block_reply(md,group_id,peer,req,0); return;
    }
    sc->md = md; sc->source = source; sc->group_id = group_id;
    sc->offset = sc->start_offset = start; sc->end = end; sc->lanes = lanes;
    sc->planned = req->negotiate == MEDIA_GRANT_PLAN;
    sc->serial = md_tx_serial(md);
    sc->started_tb = get_time_tb();
    memcpy(sc->base.bytes,req->from,sizeof(req->from));
    sc->acked = sc->base;
    sc->next_lane = req->first;
    if (lanes && (lanes & (3u << (req->first & ~1u))) == (3u << (req->first & ~1u))) sc->next_lane &= ~1u;
    memcpy(sc->cursor.bytes, req->from, sizeof(req->from));
    memcpy(sc->dst_ed, peer, 32);
    memcpy(sc->transfer_id, req->transfer_id, 16); sc->last_progress_tb = get_time_tb();
    sc->next = md->streams; md->streams = sc;
    sc->slot = slot;
    if (previous) {
        previous->move.pending = 1;
        sc->move.incoming = previous->move.offer;
    }
    if (!slot->refs++) {
        // Пока ждали место, обычный повтор или перенос мог успеть первым.
        for (unsigned i = 0; i < md->slot_waiter_count; i++) {
            struct media_slot_waiter* w = md->slot_waiters+i;
            if (w->group != group_id || memcmp(w->peer,peer,32) || memcmp(w->req.media_id,req->media_id,16) ||
                memcmp(w->req.block_id,req->block_id,16)) continue;
            MD_SEARCH(req->media_id,req->chunk,"slot_served","id=%s next_id=%s",PROFILE_UUID(w->req.transfer_id),PROFILE_UUID(req->transfer_id));
            w->deadline = 0;
            md_slot_wait_prune(md,get_time_tb(),0);
            break;
        }
        slot->indexed = !source->owned;
        if (slot->indexed) md->active_streams++;
    }
    md->tx.changed = 1;
    if (md->tx.used_slots == 1 && slot->refs == 1) {
        md->tx.sampled = get_time_us();
        md->tx.delay = md->tx.quiet = md->tx.high = md->tx.rising = 0;
    }
    if (slot->refs > 1 && slot->up) MD_EVENT(sc->transfer_id,"tx_up","tx_path=%s",md_cm_path(md->inst,group_id,peer));
    md_tx_arm(md);
    md->streams_started++;
    sc->timer = uasync_set_timeout(md->inst->ua, 2000, sc, stream_watchdog, "md_tx");
    MD_EVENT(sc->transfer_id, "start", "actual_start=%u actual_end=%u relay=%u mask=%u", start, source->size, source->owned, sc->lanes);
    DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "%s: TX started peer=%s group=%016llx chunk=%u size=%u available=%u relay=%u range=%u..%u",
               MD_ID, sc_public_key_hex(peer, (char[65]){0}), (unsigned long long)group_id, source->chunk,
               source->size, source->available, source->owned, start, end);
    if (!sc->timer || (slot->up && stream_schedule(sc))) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "%s: TX startup scheduling failed", MD_ID); stream_free(sc);
    } else if (source->owned && lanes) {
        media_download_seed_report(source,sc->dst_ed,sc->transfer_id,lanes,&sc->acked);
    } else if (!previous) md_announce_branch(sc);
}


/* Дерево относится к поколению группы. Один проход диспетчера объединяет
 * отчёты, полученные вместе, без отдельной задержки на сбор пакета. */
static void md_plan_prune(struct media_delivery_ctx* md, uint64_t remove, uint64_t now) {
    for (struct md_tree** link = &md->trees; *link;) {
        struct md_tree* t = *link;
        struct TOPO_GROUP* g = md->inst->topo_groups ? topo_groups_find(md->inst->topo_groups,t->group) : NULL;
        if (now && t->group != remove && g && !g->stopping && t->generation == g->generation && now < t->touched+2*MD_TREE_STALE) {
            link = &t->next;
            continue;
        }
        *link = t->next;
        u_free(t);
    }
}

int md_plan_managing(struct media_delivery_ctx* md, uint64_t group, const uint8_t media[16]) {
    if (!md->trees) return 0;
    md_plan_prune(md,0,get_time_tb());
    for (const struct md_tree* t = md->trees; t; t = t->next)
        if (t->group == group && !memcmp(t->key.media,media,16)) return 1;
    return 0;
}

static void md_plan_dispatch(void* arg) {
    struct media_delivery_ctx* md = arg;
    md->tree_pump = NULL;
    uint64_t now = get_time_tb();
    md_plan_prune(md,0,now);
    for (struct md_tree* t = md->trees; t; t = t->next) {
        if (!t->dirty) continue;
        t->dirty = 0;
        if (md_group_role(md,t->group,md->inst->my_ed25519_pubkey) != 1) continue;
        md_tree_build(t,now);
        for (unsigned j = 0; j < t->count; j++) {
            struct md_tree_peer* p = t->peers+j;
            struct media_pkt_plan* out = &p->out;
            if (p->status.leave || p->status.complete || now >= p->updated+MD_TREE_STALE) continue;
            // Очередь может доставить старую и свежую проверки подряд. Ограничиваем
            // квитанции по интервалу между снимками на одних часах получателя.
            if (!out->count && p->replied && out->report-p->replied < MD_TREE_LEASE*100) continue;
            if (!topo_group_chat_key_allowed(md->inst,t->group,p->key)) continue;
            out->serial = get_time_us();
            size_t bytes = MEDIA_PLAN_HEADER+out->count*sizeof(*out->edges);
            for (unsigned k = 0; k < out->count; k++) {
                struct media_plan_edge* edge = out->edges+k;
                char key[65];
                const char* provider = !memcmp(edge->peer,(uint8_t[32]){0},32) ? "author" : sc_public_key_hex(edge->peer,key);
                MD_SEARCH(t->key.media,t->key.chunk,"plan_edge","receiver=%s peer=%s mask=%u repair=%u serial=%llu report=%llu",
                          sc_public_key_hex(p->key,(char[65]){0}),provider,edge->lanes,edge->repair,
                          (unsigned long long)out->serial,(unsigned long long)p->status.serial);
            }
            if (md_send_key(md->inst,t->group,p->key,(const uint8_t*)out,bytes,1)) {
                DEBUG_WARN(DEBUG_CATEGORY_MEDIA,"media plan send failed block=%u count=%u",t->key.chunk,out->count);
                continue;
            }
            p->replied = out->report;
            if (!out->count)
                MD_SEARCH(t->key.media,t->key.chunk,"plan_ack","receiver=%s serial=%llu report=%llu",
                          sc_public_key_hex(p->key,(char[65]){0}),(unsigned long long)out->serial,(unsigned long long)out->report);
        }
    }
}

// Не совмещаем управление вложением и передачу его содержимого. Проверяем
// действующие операции до создания дерева, включая резерв без первого DATA.
static int md_plan_transferring(struct media_delivery_ctx* md, uint64_t group, const uint8_t media[16]) {
    for (struct ll_entry* e = md->downloads ? md->downloads->head : NULL; e; e = e->next) {
        const struct media_download* dl = (const void*)e->data;
        if (dl->group_id == group && !memcmp(dl->media_id,media,16)) return 1;
    }
    for (const struct md_reservation* r = md->reservations; r; r = r->next)
        if (r->source->group_id == group && !memcmp(r->source->media_id,media,16)) return 1;
    for (const struct stream_ctx* s = md->streams; s; s = s->next)
        if (s->group_id == group && !memcmp(s->source->media_id,media,16)) return 1;
    return 0;
}

static int md_plan_accept(struct media_delivery_ctx* md, uint64_t group, const uint8_t peer[32], const struct media_plan_status* s) {
    if (!md->planner || !md->initialized || md_group_role(md,group,md->inst->my_ed25519_pubkey) != 1) return -1;
    if (!memcmp(peer,md->inst->my_ed25519_pubkey,32)) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA,"media plan rejected self registration file=%s",PROFILE_UUID(s->key.media));
        return -1;
    }
    struct TOPO_GROUP* g = topo_groups_find(md->inst->topo_groups,group);
    if (!g || !s->session || !s->serial || !s->key.size || s->key.size > MEDIA_BLOCK_SIZE_MAX ||
        (s->want & (s->repair | s->reserved)) || (s->root & ~s->reserved) || (s->lag.mask & (s->lag.mask-1))) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA,"media plan invalid snapshot block=%u",s->key.chunk);
        return -1;
    }
    for (unsigned i = 0; i < MEDIA_LANES; i++) {
        unsigned parts = (md_lane_size(s->key.size,i)+MEDIA_PIECE_BYTES-1)/MEDIA_PIECE_BYTES;
        if (s->parts[i] > parts || (!parts && ((s->want | s->repair | s->reserved) & (1u<<i))) ||
            ((s->lag.mask & (1u<<i)) && (s->lag.ready > parts || s->lag.acked >= s->lag.ready ||
             s->lag.growth > s->lag.ready-s->lag.acked || !s->lag.span_ms))) {
            DEBUG_WARN(DEBUG_CATEGORY_MEDIA,"media plan invalid lane=%u parts=%u max=%u",i,s->parts[i],parts);
            return -1;
        }
    }
    uint64_t now = get_time_tb();
    md_plan_prune(md,0,now);
    unsigned count = 0;
    struct md_tree* t = md->trees;
    for (; t; t = t->next, count++)
        if (t->group == group && !memcmp(&t->key,&s->key,sizeof(t->key))) break;
    if (!t) {
        if (s->leave) return 0;
        if (md_plan_transferring(md,group,s->key.media)) {
            MD_SEARCH(s->key.media,s->key.chunk,"plan_decline","reason=transferring");
            return -1;
        }
        if (count >= 32 || !(t = u_calloc(1,sizeof(*t)))) {
            DEBUG_WARN(DEBUG_CATEGORY_MEDIA,"media plan unavailable trees=%u",count);
            return -1;
        }
        t->key = s->key;
        t->group = group;
        t->generation = g->generation;
        t->next = md->trees;
        md->trees = t;
    }
    int rc = md_tree_report(t,peer,s,now);
    MD_SEARCH(s->key.media,s->key.chunk,"plan_seen","peer=%s serial=%llu want=%u repair=%u reserved=%u root=%u rx_full=%u rc=%d",
              sc_public_key_hex(peer,(char[65]){0}),(unsigned long long)s->serial,s->want,s->repair,s->reserved,s->root,s->rx_full,rc);
    if (rc <= 0) return rc;
    if (s->lag.mask)
        MD_SEARCH(s->key.media,s->key.chunk,"plan_lag","peer=%s child=%02x%02x%02x%02x mask=%u ready=%u acked=%u "
                  "growth=%u span_ms=%u idle_ms=%u serial=%llu",sc_public_key_hex(peer,(char[65]){0}),
                  s->lag.child[0],s->lag.child[1],s->lag.child[2],s->lag.child[3],s->lag.mask,s->lag.ready,
                  s->lag.acked,s->lag.growth,s->lag.span_ms,s->lag.idle_ms,(unsigned long long)s->serial);
    t->dirty = 1;
    if (!md->tree_pump) md->tree_pump = uasync_call_soon(md->inst->ua,md,md_plan_dispatch);
    if (!md->tree_pump) DEBUG_ERROR(DEBUG_CATEGORY_MEDIA,"media plan dispatch scheduling failed");
    return md->tree_pump ? 0 : -1;
}

int md_plan_publish(struct media_delivery_ctx* md, uint64_t group, const uint8_t leader[32], const struct media_plan_status* s) {
    if (!memcmp(leader,md->inst->my_ed25519_pubkey,32)) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA,"media plan refused self assignment file=%s",PROFILE_UUID(s->key.media));
        return -1;
    }
    if (s->complete && !s->leave) {
        struct md_swarm* owner = md_swarm_get(md,group,s->key.media,s->key.block);
        if (owner) {
            owner->completed_session = s->session;
            if (owner->completed_leader != leader) memcpy(owner->completed_leader,leader,32);
        }
    }
    int rc = md_send_key(md->inst,group,leader,(const uint8_t*)s,sizeof(*s),1);
    MD_SEARCH(s->key.media,s->key.chunk,"plan_status","peer=%s want=%u repair=%u root=%u reserved=%u connected=%u active=%u free=%u "
              "done=%u leave=%u rc=%d serial=%llu rx_full=%u",sc_public_key_hex(leader,(char[65]){0}),s->want,s->repair,s->root,
              s->reserved,s->connected,s->active,s->free_slots,s->complete,s->leave,rc,(unsigned long long)s->serial,s->rx_full);
    return rc;
}

void md_plan_capacity(struct media_delivery_ctx* md, uint64_t group, struct media_plan_status* s) {
    struct media_pkt_block_req req = {.chunk=s->key.chunk,.lanes=255,.negotiate=MEDIA_GRANT_FREE};
    memcpy(req.media_id,s->key.media,16);
    memcpy(req.block_id,s->key.block,16);
    struct md_assignments a = md_assignments(md,group,NULL,&req);
    struct media_block_source* src = md_block_find(md,group,req.media_id,req.block_id);
    s->used = a.used;
    s->twice = a.twice;
    s->blocked = a.locked | (src ? src->suspended : 0);
    if (md->tx.limit > md->tx.used_slots && a.budget) s->free_slots = md->tx.limit-md->tx.used_slots;
    for (struct stream_ctx* stream = md->streams; stream; stream = stream->next) {
        if (stream->group_id != group || stream->source->chunk != s->key.chunk || !(stream->lanes & stream->lag.mask) ||
            !stream->slot->up || stream->slot->paused_at || !md_lag_worse(&stream->lag,&s->lag) ||
            memcmp(stream->source->media_id,s->key.media,16) || memcmp(stream->source->block_id,s->key.block,16)) continue;
        s->lag = stream->lag;
    }
}

static void md_reservation_try(struct md_reservation* r) {
    if (!r->slot->up || !r->confirm.subcmd) return;
    struct media_delivery_ctx* md = r->slot->md;
    const struct media_pkt_block_req* req = &r->confirm;
    struct media_block_source* source = r->source;
    uint64_t group = source->group_id;
    struct stream_ctx* previous = req->seed_move ? md_seed_match(md,group,r->peer,req) : NULL;
    if (get_time_tb() >= r->deadline || source->failed || md_bad_blocked(md,group,req) || !topo_group_chat_key_allowed(md->inst,group,r->peer) ||
        (req->seed_move && !previous) || (req->lanes ?
            (req->negotiate != MEDIA_GRANT_PLAN && !md_available_mask(req,source)) : media_block_req_offset(req) > source->available)) {
        DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA,"media reserve stale id=%s",PROFILE_UUID(req->transfer_id));
        md_block_reply(md,group,r->peer,req,1);
        md_reservation_finish(r,"stale"); return;
    }
    // Подсказки о других полосах идут уже по каналу подтверждённой выдачи.
    if (req->lanes && !req->seed_move && req->negotiate < MEDIA_GRANT_GUIDED) {
        struct media_pkt_block_req hint = r->request;
        if (hint.lanes != req->lanes) hint.lanes &= ~req->lanes;
        md_recommend(md,group,r->peer,&hint,0,0);
    }
    md_unlink_reservation(r);
    md_begin_stream(md,group,r->peer,req,source,r->slot,req->lanes,previous);
    u_free(r);
}

/* Подтверждение может сузить маску и продвинуть позиции. Открывать новый слот им нельзя. */
static int md_confirm(struct md_reservation* r, const struct media_pkt_block_req* req) {
    if (memcmp(r->slot->id,req->slot,16) || memcmp(r->request.transfer_id,req->transfer_id,16) ||
        req->first >= MEDIA_LANES || req->seed_move != r->request.seed_move || req->negotiate != r->request.negotiate ||
        !!req->lanes != !!r->lanes ||
        (req->lanes & ~r->lanes) || media_block_req_offset(req) != media_block_req_offset(&r->request)) return -1;
    for (unsigned i = 0; i < MEDIA_LANES; i++) {
        if (!(req->lanes & (1u<<i))) continue;
        if (req->from[i] < r->request.from[i] || req->from[i] >= md_lane_size(r->source->size,i)) return -1;
    }
    if (r->confirm.subcmd) return memcmp(&r->confirm,req,sizeof(*req)) ? -1 : 0;
    r->confirm = *req;
    r->lanes = req->lanes;
    md_reservation_try(r);
    return 0;
}

static void md_stream_start(struct media_delivery_ctx* md, uint64_t group_id, const uint8_t peer[32],
    const struct media_pkt_block_req* req, struct media_block_source* source) {
    // В том числе после асинхронного поиска файла, пока назначали координатора.
    if (md_plan_managing(md,group_id,req->media_id)) {
        MD_SEARCH(req->media_id,req->chunk,"plan_decline","reason=coordinator_tx");
        md_block_release(source);
        md_block_reply(md,group_id,peer,req,0);
        return;
    }
    if (source->verified) {
        struct md_swarm* swarm = md_swarm_get(md,group_id,req->media_id,req->block_id);
        if (!swarm) {
            md_block_release(source);
            md_block_reply(md,group_id,peer,req,1);
            return;
        }
        swarm->chunk = source->chunk;
        swarm->complete = 1;
        if (source->author_size && !swarm->required) {
            swarm->seed_start = get_time_tb();
            swarm->size = source->size;
            swarm->author_size = source->author_size;
            for (unsigned i = 0; i < MEDIA_LANES; i++)
                if (md_lane_size(source->size,i)) swarm->required |= 1u<<i;
            MD_SEARCH(req->media_id,source->chunk,"seed_begin","required=%u size=%llu",swarm->required,(unsigned long long)swarm->author_size);
        }
    }
    uint32_t start = media_block_req_offset(req);
    if (start >= source->size || source->failed) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: invalid TX block offset=%u size=%u failed=%d", MD_ID, start, source->size, source->failed);
        md_block_release(source); md_block_reply(md, group_id, peer, req, 0); return;
    }
    unsigned lanes = req->lanes;
    struct stream_ctx* previous = NULL;
    if (req->lanes) {
        unsigned available = md_available_mask(req,source);
        if (req->negotiate == MEDIA_GRANT_PLAN) {
            int feed = media_download_feed_reserved(md->inst,group_id,peer,req);
            if (feed > 0) available |= feed;
        }
        for (unsigned i = 0; i < MEDIA_LANES; i++) {
            if (!(req->lanes & (1u<<i))) continue;
            uint32_t n = md_lane_size(source->size, i);
            if (start || req->first >= MEDIA_LANES || req->from[i] >= n) {
                DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "invalid stripe request block=%u lane=%u from=%u size=%u", req->chunk, i, req->from[i], n);
                md_block_release(source); md_block_reply(md, group_id, peer, req, 0); return;
            }
        }
        if (!available) {
            struct media_pkt_block_done reply = {.subcmd=MEDIA_SUBCMD_BLOCK_DONE, .chunk=req->chunk,
                .total_size=source->size, .status=MEDIA_BLOCK_GAP};
            memcpy(reply.media_id, req->media_id, 16); memcpy(reply.block_id, req->block_id, 16);
            memcpy(reply.transfer_id, req->transfer_id, 16);
            md_piece_hints(source, &reply);
            MD_EVENT(req->transfer_id, "reply", "reply=gap");
            DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "swarm availability chunk=%u mask=%02x check=%u", req->chunk, req->lanes, req->check);
            if (md_send_key(md->inst, group_id, peer, (const uint8_t*)&reply, sizeof(reply), 1))
                DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "swarm gap reply failed block=%u", req->chunk);
            md_block_release(source); return;
        }
        // READY не резервирует ресурсы. Решение принимаем здесь, в том числе после асинхронного SQL.
        if (req->seed_move && source->author_size) previous = md_seed_match(md,group_id,peer,req);
        if (req->seed_move) lanes = previous ? previous->move.lane : 0;
        else if (req->negotiate == MEDIA_GRANT_GUIDED) lanes = available & req->lanes;
        else lanes = md_offer(md,group_id,peer,req,source,available);
        if (!lanes) {
            if (!md_recommend(md,group_id,peer,req,1,0)) md_block_reply(md,group_id,peer,req,1);
            md_block_release(source);
            return;
        }
        unsigned released = req->lanes & ~lanes;
        if (req->subcmd != MEDIA_SUBCMD_RESERVE && !md_recommend(md,group_id,peer,req,0,released) && released) {
            md_block_reply(md,group_id,peer,req,1);
            md_block_release(source);
            return;
        }
    } else if (source->author_size && md_assignments(md,group_id,peer,req).locked) {
        if (!md_recommend(md,group_id,peer,req,1,0)) md_block_reply(md,group_id,peer,req,1);
        md_block_release(source);
        return;
    } else if (start > source->available) {
        DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "relay not ready block=%u", req->chunk);
        md_block_release(source); md_block_reply(md, group_id, peer, req, 1); return;
    }
    struct md_tx_slot* slot = md_find_slot(md, group_id, peer, req);
    int reserving = req->subcmd == MEDIA_SUBCMD_RESERVE;
    if (reserving ? (slot || md_reserved(md,group_id,peer,req) || (req->negotiate != MEDIA_GRANT_GUIDED && !md_admit(md)))
                  : (!slot || !slot->up || slot->refs >= 8 || slot->paused_at || memcmp(slot->id,req->slot,16))) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: indexed admission changed while snapshot was pending", MD_ID);
        if (!slot) md_slot_wait(md,group_id,peer,req);
        md_block_release(source); md_block_reply(md, group_id, peer, req, 1); return;
    }
    if (reserving) md_reserve(md,group_id,peer,req,source,lanes);
    else md_begin_stream(md,group_id,peer,req,source,slot,lanes,previous);
}

struct md_provider_sql {
    char channel[65];
    uint64_t group;
    uint8_t peer[32], self_ed[32];
    struct media_pkt_block_req request;
    char path[MEDIA_PATH_MAX];
    int64_t size, offset, file_size, row_id;
    int found, author;
    uint8_t cancelled_lanes; // Только uasync, SQL читает неизменный запрос.
};
// Публикация полной копии получателем не делает его автором.
#define MD_IS_AUTHOR "(SELECT author=holder FROM attachment_public_objects WHERE namespace=chat_id AND id=media_id)"
static int md_provider_read(sqlite3* db, void* arg) {
    struct md_provider_sql* data = arg; data->found = 0; data->path[0] = 0;
    char location[MEDIA_PATH_MAX]; const char* channel = data->channel;
    sqlite3_stmt* st = NULL;
    int rc = sqlite3_prepare_v2(db, "SELECT location,chunk_size,chunk,offset,file_size,id," MD_IS_AUTHOR " FROM media_public_files"
        " WHERE block_id=? AND media_id=? AND holder=? AND chat_id=? AND chunk=? LIMIT 1", -1, &st, NULL);
    if (!rc) rc = sqlite3_bind_blob(st, 1, data->request.block_id, 16, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_blob(st, 2, data->request.media_id, 16, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_blob(st, 3, data->self_ed, 32, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_text(st, 4, channel, -1, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_int64(st, 5, data->request.chunk);
    if (!rc) rc = sqlite3_step(st);
    if (rc == SQLITE_ROW) {
        const char* value = (const char*)sqlite3_column_text(st, 0); int bytes = sqlite3_column_bytes(st, 0);
        data->size = sqlite3_column_int64(st, 1); data->offset = sqlite3_column_int64(st, 3); data->file_size = sqlite3_column_int64(st, 4);
        data->row_id = sqlite3_column_int64(st, 5);
        data->author = sqlite3_column_int(st, 6);
        int valid = sqlite3_column_type(st, 0) == SQLITE_TEXT && value && bytes > 0 && bytes < MEDIA_PATH_MAX &&
            !memchr(value, 0, (size_t)bytes) && sqlite3_column_type(st, 1) == SQLITE_INTEGER &&
            sqlite3_column_type(st, 2) == SQLITE_INTEGER &&
            sqlite3_column_type(st, 3) == SQLITE_INTEGER && sqlite3_column_type(st, 4) == SQLITE_INTEGER &&
            data->size > 0 && data->size <= MEDIA_BLOCK_SIZE_MAX && data->offset >= 0 && data->offset < data->file_size &&
            data->size <= data->file_size - data->offset;
        if (!valid) rc = SQLITE_CORRUPT;
        else { memcpy(location, value, (size_t)bytes); location[bytes] = 0; data->found = 1; rc = sqlite3_step(st); }
    }
    rc = md_sql_result(db, st, rc, "indexed provider snapshot"); if (rc || !data->found) return rc;
    char base[MEDIA_BASE_MAX];
    rc = media_index_base_read(db, base);
    if (rc) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "%s: provider media base rc=%d", MD_ID, rc); return rc;
    }
    return media_index_path(base, location, data->path) ? SQLITE_MISMATCH : SQLITE_OK;
}
static int md_provider_guard(struct md_sql_job* job) {
    struct md_provider_sql* data = (void*)(job + 1);
    return topo_group_chat_key_allowed(job->inst, data->group, data->peer);
}
static void md_probe_reply(struct media_delivery_ctx* md, uint64_t group, const uint8_t peer[32],
                           const struct media_pkt_block_req* req, const struct media_block_source* source);

static void md_provider_done(struct md_sql_job* job, const struct db_async_result* result) {
    struct md_provider_sql* data = (void*)(job + 1); struct media_delivery_ctx* md = &job->inst->md;
    if (!md_provider_guard(job)) return;
    struct file_io_info info;
    int valid = !result->status && data->found && !md_bad_blocked(md, data->group, &data->request) &&
        !file_io_inspect(data->path, 1, &info) && info.type == FILE_IO_REGULAR && info.size == data->file_size;
    const struct media_pkt_block_req* req = &data->request;
    if (!result->status && (!valid || req->check)) {
        struct md_swarm* swarm = md_swarm_get(md,data->group,req->media_id,req->block_id);
        if (swarm && valid) { swarm->chunk = req->chunk; swarm->complete = 1; }
        else if (swarm && swarm->complete && swarm->chunk == req->chunk) {
            swarm->complete = 0;
            DEBUG_WARN(DEBUG_CATEGORY_MEDIA,"media: full copy unavailable, clearing READY file=%s block=%u",PROFILE_UUID(req->media_id),req->chunk);
        }
    }
    if (req->check) {
        if (data->found && !valid)
            DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "media: indexed block unavailable for CHECK file=%s block=%u",PROFILE_UUID(req->media_id),req->chunk);
        MD_SEARCH(req->media_id,req->chunk,"index_check","id=%s peer=%s complete=%u",PROFILE_UUID(req->transfer_id),
                  sc_public_key_hex(data->peer,(char[65]){0}),valid);
        md_probe_reply(md,data->group,data->peer,req,NULL);
        return;
    }
    if (!valid) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: indexed provider unavailable group=%llx peer=%s found=%d status=%d rc=%d", MD_ID,
            (unsigned long long)data->group, sc_public_key_hex(data->peer, (char[65]){0}), data->found, result->status, result->sqlite_code);
        md_block_reply(md, data->group, data->peer, &data->request, 0); return;
    }
    struct ll_entry* entry = queue_entry_new(sizeof(struct media_block_source));
    if (!entry) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "%s: indexed provider source allocation failed", MD_ID);
        md_block_reply(md, data->group, data->peer, &data->request, 1); return;
    }
    struct media_block_source* source = (void*)entry->data; memset(source, 0, sizeof(*source));
    source->entry = entry; source->md = md; source->refs = 1; source->verified = 1;
    source->group_id = data->group; source->chunk = data->request.chunk; source->size = source->available = (uint32_t)data->size;
    source->base = (uint64_t)data->offset;
    source->author_size = data->author ? data->file_size : 0;
    memcpy(source->block_id, data->request.block_id, 16); memcpy(source->media_id, data->request.media_id, 16);
    memcpy(source->storage.temporary, data->path, strlen(data->path) + 1);
    data->request.lanes &= ~data->cancelled_lanes;
    md_stream_start(md, data->group, data->peer, &data->request, source);
}
static int md_provider_submit(struct media_delivery_ctx* md, uint64_t group, const uint8_t peer[32], const struct media_pkt_block_req* request) {
    for (struct md_sql_job* job = md->sql_jobs; job; job = job->next) {
        if (job->work != md_provider_read || job->group != group || job->cancelled) continue;
        const struct md_provider_sql* data = (const void*)(job + 1);
        if (!memcmp(data->peer, peer, 32) && !memcmp(data->request.transfer_id, request->transfer_id, 16)) {
            if (memcmp(&data->request, request, sizeof(*request))) DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: conflicting pending BLOCK_REQ", MD_ID);
            return 0;
        }
    }
    struct md_sql_job* job = md_sql_new(md, group, sizeof(struct md_provider_sql), "media provider", DB_ASYNC_READ, md_provider_read, md_provider_done);
    if (!job) return -1;
    struct md_provider_sql* data = (void*)(job + 1);
    data->group = group;
    strcpy(data->channel, topo_groups_channel(job->inst->topo_groups, group));
    memcpy(data->peer, peer, sizeof(data->peer));
    memcpy(data->self_ed, md->inst->my_ed25519_pubkey, 32);
    data->request = *request;
    job->guard = md_provider_guard;
    if (db_async_can_write(md->inst->db_worker)) md_sql_dispatch(job);
    else {
        job->no_retry = 1;
        struct db_async_result result = {.sqlite_code=md_provider_read(md->db,data)};
        if (result.sqlite_code) result.status = DB_ASYNC_SQL;
        md_sql_done(job,&result);
    }
    return 0;
}
static int md_provider_cancel(struct media_delivery_ctx* md, uint64_t group, const uint8_t peer[32], const struct media_pkt_cancel* request) {
    int cancelled = 0;
    for (struct md_sql_job* job = md->sql_jobs, *next; job; job = next) {
        next = job->next;
        if (job->work != md_provider_read || job->group != group) continue;
        struct md_provider_sql* data = (void*)(job + 1);
        if (memcmp(data->peer, peer, 32) || data->request.chunk != request->chunk || memcmp(data->request.transfer_id, request->transfer_id, 16) ||
            memcmp(data->request.media_id, request->media_id, 16) || memcmp(data->request.block_id, request->block_id, 16)) continue;
        cancelled++;
        data->cancelled_lanes |= request->lanes;
        if (request->lanes && (data->request.lanes & ~data->cancelled_lanes)) continue;
        job->cancelled = 1;
        if (job->retry) md_sql_free(job);
    }
    if (cancelled) DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "%s: pending indexed provider cancelled group=%llx peer=%s count=%d", MD_ID,
        (unsigned long long)group, sc_public_key_hex(peer, (char[65]){0}), cancelled);
    return cancelled;
}

/* Жалоба не доказывает порчу. SQL находит подписанный манифест, worker проверяет только этот диапазон. */
struct md_bad_check {
    struct md_provider_sql copy;
    struct UTUN_INSTANCE* inst;
    uint64_t group_generation;
    uint8_t author[32], signature[64], cached;
    struct file_io_info inspected;
    int result; // 0 — исправен, 1 — испорчен, -1 — не удалось проверить.
};

static int md_bad_current(const struct md_bad_check* check) {
    struct UTUN_INSTANCE* inst = check->inst;
    if (!inst->md.initialized || inst->destroying) return 0;
    struct TOPO_GROUP* group = topo_groups_find(inst->topo_groups, check->copy.group);
    return group && !group->stopping && group->generation == check->group_generation;
}

static int md_bad_guard(struct md_sql_job* job) {
    return md_bad_current((const void*)(job + 1));
}

static int md_bad_read(sqlite3* db, void* arg) {
    struct md_bad_check* check = arg; struct md_provider_sql* copy = &check->copy;
    uint32_t chunk = copy->request.chunk;
    sqlite3_stmt* st = NULL;
    int rc = sqlite3_prepare_v2(db, "SELECT author,manifest FROM attachment_public_objects WHERE namespace=? AND id=?", -1, &st, NULL);
    if (!rc) rc = sqlite3_bind_text(st, 1, copy->channel, -1, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_blob(st, 2, copy->request.media_id, 16, SQLITE_STATIC);
    if (!rc) rc = sqlite3_step(st);
    struct media_index_result manifest = {0};
    if (rc == SQLITE_ROW) {
        const void* body = sqlite3_column_blob(st, 1); int len = sqlite3_column_bytes(st, 1);
        if (sqlite3_column_bytes(st, 0) != 32 || !body || len <= 0 || len > ATTACHMENT_MANIFEST_BODY_MAX || memchr(body, 0, len))
            rc = SQLITE_CORRUPT;
        else {
            char text[ATTACHMENT_MANIFEST_BODY_MAX + 1];
            memcpy(text, body, len); text[len] = 0;
            int parsed = attachment_manifest_parse(text, &manifest);
            if (parsed) rc = parsed == -2 ? SQLITE_NOMEM : SQLITE_CORRUPT;
            else { memcpy(check->author, sqlite3_column_blob(st, 0), 32); rc = sqlite3_step(st); }
        }
    }
    rc = md_sql_result(db, st, rc, "block integrity manifest");
    if (rc || !manifest.num_blocks) goto done;
    if (manifest.block_size > MEDIA_BLOCK_SIZE_MAX || chunk >= (uint32_t)manifest.num_blocks
        || memcmp(copy->request.media_id, manifest.media_id, 16) || memcmp(copy->request.block_id, manifest.block_ids + (size_t)chunk * 16, 16)) {
        rc = SQLITE_MISMATCH; goto done;
    }
    int64_t offset = (int64_t)chunk * manifest.block_size;
    int64_t size = manifest.file_size - offset;
    if (size > manifest.block_size) size = manifest.block_size;
    memcpy(check->signature, manifest.block_sigs + (size_t)chunk * 64, 64);
    if (check->cached) {
        char base[MEDIA_BASE_MAX]; rc = media_index_base_read(db, base);
        if (!rc && media_index_block_path(base, copy->channel, manifest.media_id, manifest.content_hash, chunk, copy->request.block_id, copy->path))
            rc = SQLITE_MISMATCH;
        copy->found = !rc; copy->size = copy->file_size = size; copy->offset = 0;
    } else {
        rc = md_provider_read(db, copy);
        if (!rc && copy->found && (copy->size != size || copy->offset != offset || copy->file_size != manifest.file_size)) rc = SQLITE_MISMATCH;
    }
done:
    media_index_result_free(&manifest);
    return rc;
}

static int md_bad_same_file(const struct md_bad_check* check) {
    struct file_io_info now;
    const struct file_io_info* before = &check->inspected;
    return !file_io_inspect(check->copy.path, !check->cached, &now) && now.type == FILE_IO_REGULAR
        && now.size == before->size && now.modified_ms == before->modified_ms && !memcmp(now.identity, before->identity, sizeof(now.identity));
}

static void md_bad_work(void* arg) {
    struct md_bad_check* check = arg; const struct md_provider_sql* copy = &check->copy;
    check->result = -1;
    if (file_io_inspect(copy->path, !check->cached, &check->inspected) || check->inspected.type != FILE_IO_REGULAR) return;
    if (check->cached && check->inspected.size != copy->size) return; // Новый неполный префикс не является порчей.
    if (check->inspected.size < copy->offset + copy->size) {
        check->result = 1; return;
    }
    uint8_t* bytes = u_malloc((size_t)copy->size);
    FILE* file = bytes ? file_io_open_read(copy->path) : NULL;
    int failed = !file;
    if (file) {
        if (fseeko(file, (off_t)copy->offset, SEEK_SET) || fread(bytes, 1, (size_t)copy->size, file) != (size_t)copy->size) failed = 1;
        if (fclose(file)) failed = 1;
    }
    int rc = failed ? SC_ERR_CRYPTO : sc_ed25519_verify(check->author, bytes, (size_t)copy->size, check->signature);
    u_free(bytes);
    if (rc == SC_OK) check->result = 0;
    else if (rc == SC_ERR_AUTH_FAILED) check->result = 1;
}

static int md_bad_unindex(sqlite3* db, void* arg) {
    struct md_bad_check* check = arg; const struct md_provider_sql* copy = &check->copy;
    sqlite3_stmt* st = NULL;
    int rc = sqlite3_prepare_v2(db, "DELETE FROM media_files WHERE id=? AND block_id=? AND media_id=? AND holder=? AND chat_id=?", -1, &st, NULL);
    if (!rc) rc = sqlite3_bind_int64(st, 1, copy->row_id);
    if (!rc) rc = sqlite3_bind_blob(st, 2, copy->request.block_id, 16, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_blob(st, 3, copy->request.media_id, 16, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_blob(st, 4, copy->self_ed, 32, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_text(st, 5, copy->channel, -1, SQLITE_STATIC);
    if (!rc) rc = sqlite3_step(st);
    rc = md_sql_result(db, st, rc, "remove corrupt block index");
    if (rc || !sqlite3_changes(db)) return rc;
    st = NULL;
    rc = sqlite3_prepare_v2(db, "DELETE FROM block_availability WHERE group_id=? AND block_uuid=? AND holder=?", -1, &st, NULL);
    if (!rc) rc = sqlite3_bind_text(st, 1, copy->channel, -1, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_blob(st, 2, copy->request.block_id, 16, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_blob(st, 3, copy->self_ed, 32, SQLITE_STATIC);
    if (!rc) rc = sqlite3_step(st);
    return md_sql_result(db, st, rc, "remove corrupt block availability");
}

static int md_bad_blocked(struct media_delivery_ctx* md, uint64_t group, const struct media_pkt_block_req* request) {
    for (struct md_sql_job* job = md->sql_jobs; job; job = job->next) {
        if (job->work != md_bad_unindex || job->group != group || !md_sql_current(job)) continue;
        const struct md_bad_check* check = (const void*)(job + 1);
        const struct media_pkt_block_req* bad = &check->copy.request;
        if (bad->chunk == request->chunk && !memcmp(bad->media_id, request->media_id, 16) && !memcmp(bad->block_id, request->block_id, 16)) return 1;
    }
    return 0;
}

static int md_bad_unindex_guard(struct md_sql_job* job) {
    const struct md_bad_check* check = (const void*)(job + 1);
    return md_bad_guard(job) && !md_path_reserved(job->inst, check->copy.path) && md_bad_same_file(check);
}

static void md_bad_unindexed(struct md_sql_job* job, const struct db_async_result* result) {
    const struct md_bad_check* check = (const void*)(job + 1);
    if (!result->status) DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "%s: corrupt block unindexed chunk=%u path=%s", MD_ID,
        check->copy.request.chunk, check->copy.path);
}

static void md_bad_abort_streams(struct media_delivery_ctx* md, const struct md_provider_sql* copy) {
    for (;;) {
        struct stream_ctx* stream = md->streams;
        for (; stream; stream = stream->next) {
            struct media_block_source* source = stream->source;
            if (!source->failed && stream->group_id == copy->group && source->chunk == copy->request.chunk
                && !memcmp(source->media_id, copy->request.media_id, 16) && !memcmp(source->block_id, copy->request.block_id, 16)
                && !strcmp(source->storage.temporary, copy->path)) break;
        }
        if (!stream) return;
        struct media_block_source* source = stream->source;
        source->refs++; md_block_abort(source); md_block_release(source);
    }
}

static void md_bad_remove_cache(struct UTUN_INSTANCE* inst, const char* path) {
    for (struct media_destination* d = inst->md.destinations; d; d = d->next) {
        if (strcmp(d->path, path)) continue;
        d->discard = 1;
        DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "%s: corrupt cache will be removed when its worker releases path=%s", MD_ID, path);
        return;
    }
    file_io_remove_orphan(path);
}

static void md_bad_done(void* arg, int error) {
    struct md_bad_check* check = arg; const struct md_provider_sql* copy = &check->copy;
    struct UTUN_INSTANCE* inst = check->inst;
    if (!md_bad_current(check) || error || check->result < 0 || !md_bad_same_file(check)) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: BLOCK_BAD recheck inconclusive error=%d result=%d chunk=%u path=%s",
            MD_ID, error, check->result, copy->request.chunk, copy->path);
    } else if (!check->result) {
        DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "%s: BLOCK_BAD local copy valid chunk=%u path=%s", MD_ID, copy->request.chunk, copy->path);
    } else {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: BLOCK_BAD confirmed chunk=%u cache=%u path=%s", MD_ID, copy->request.chunk, check->cached, copy->path);
        md_bad_abort_streams(&inst->md, copy);
        if (check->cached) {
            if (!media_download_invalidate_cache(inst, copy->group, copy->request.media_id, copy->request.chunk, copy->path))
                md_bad_remove_cache(inst, copy->path);
        } else if (!md_bad_blocked(&inst->md, copy->group, &copy->request)) {
            struct md_sql_job* job = md_sql_new(&inst->md, copy->group, sizeof(*check), "remove corrupt block",
                DB_ASYNC_WRITE, md_bad_unindex, md_bad_unindexed);
            if (job) { *(struct md_bad_check*)(job + 1) = *check; job->guard = md_bad_unindex_guard; md_sql_dispatch(job); }
        }
    }
    u_free(check);
}

static void md_bad_read_done(struct md_sql_job* job, const struct db_async_result* result) {
    const struct md_bad_check* check = (const void*)(job + 1);
    if (result->status || !md_bad_current(check)) return;
    if (!check->copy.found) {
        DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "%s: BLOCK_BAD copy no longer published chunk=%u", MD_ID, check->copy.request.chunk); return;
    }
    struct md_bad_check* work = u_malloc(sizeof(*work));
    if (!work) { DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "%s: block integrity allocation failed", MD_ID); return; }
    *work = *check;
    media_async_submit(attachment_service_workers(job->inst), job->inst->ua, md_bad_work, work, md_bad_done, work);
}

static void md_handle_block_bad(struct media_delivery_ctx* md, uint64_t group, const uint8_t peer[32], const uint8_t* data, size_t len) {
    if (len != sizeof(struct media_pkt_cancel)) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: malformed BLOCK_BAD bytes=%zu", MD_ID, len); return;
    }
    if (!db_async_can_write(md->inst->db_worker) || !attachment_service_workers(md->inst)) {
        DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "%s: BLOCK_BAD ignored without background workers", MD_ID); return;
    }
    const struct media_pkt_cancel* bad = (const struct media_pkt_cancel*)data;
    uint64_t now = get_time_tb();
    for (unsigned i = 0; i < MEDIA_RECENT_TRANSFERS; i++) {
        struct media_sent_block* record = &md->recent[i];
        if (record->deadline <= now || record->group != group || record->chunk != bad->chunk || memcmp(record->peer, peer, 32)
            || memcmp(record->transfer_id, bad->transfer_id, 16) || memcmp(record->media_id, bad->media_id, 16)
            || memcmp(record->block_id, bad->block_id, 16)) continue;
        struct md_sql_job* job = md_sql_new(md, group, sizeof(struct md_bad_check), "block integrity", DB_ASYNC_READ, md_bad_read, md_bad_read_done);
        if (!job) return;
        struct md_bad_check* check = (void*)(job + 1);
        check->inst = md->inst; check->group_generation = record->generation; check->cached = record->cached;
        record->deadline = 0; job->guard = md_bad_guard;
        struct md_provider_sql* copy = &check->copy; copy->group = group; copy->request.chunk = bad->chunk;
        strcpy(copy->channel, topo_groups_channel(md->inst->topo_groups, group));
        memcpy(copy->request.media_id, bad->media_id, 16); memcpy(copy->request.block_id, bad->block_id, 16);
        memcpy(copy->self_ed, md->inst->my_ed25519_pubkey, 32);
        DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "%s: BLOCK_BAD accepted peer=%s chunk=%u cache=%u", MD_ID,
            sc_public_key_hex(peer, (char[65]){0}), bad->chunk, check->cached);
        md_sql_dispatch(job); return;
    }
    DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "%s: BLOCK_BAD ignored without recent transfer peer=%s chunk=%u", MD_ID,
        sc_public_key_hex(peer, (char[65]){0}), bad->chunk);
}

/* Общая проверка для CHECK и освобождения слота. Позиции, ограничения автора и состав
 * выдач могли измениться. Отложенное предложение не открывает файл и не занимает слот. */
static void md_prepare_offer(struct media_delivery_ctx* md, uint64_t group, const uint8_t peer[32],
                             const struct media_pkt_block_req* req, const struct media_block_source* source,
                             struct media_pkt_probe_reply* r, int notice) {
    struct media_pkt_block_done* done = &r->done;
    done->subcmd = notice ? MEDIA_SUBCMD_SLOT_READY : MEDIA_SUBCMD_BLOCK_DONE;
    done->status = MEDIA_BLOCK_READY;
    done->chunk = req->chunk;
    memcpy(done->media_id,req->media_id,16); memcpy(done->block_id,req->block_id,16);
    memcpy(done->transfer_id,req->transfer_id,16);
    if (md_plan_managing(md,group,req->media_id)) return;
    struct md_swarm* swarm = md_swarm_get(md,group,req->media_id,req->block_id);
    if (!md_bad_blocked(md,group,req)) {
        if (source && !source->failed) {
            done->total_size = source->size;
            r->complete = source->verified;
            md_piece_hints(source,done);
        } else if (!source && swarm && swarm->chunk == req->chunk) r->complete = swarm->complete;
        struct md_tx_slot* slot = md_find_slot(md,group,peer,req);
        r->available = slot ? !slot->paused_at && slot->refs < MEDIA_LANES : md->tx.used_slots < md->tx.limit;
        if (req->check == MEDIA_CHECK_AUTHOR && !source && !r->complete) r->available = 0;
        unsigned ready = r->complete ? req->lanes : source && !source->failed ? md_available_mask(req,source) : 0;
        if (!notice && !slot && md->tx.used_slots >= md->tx.limit && ready) md_slot_wait(md,group,peer,req);
        if (notice && (!ready || (req->negotiate == MEDIA_GRANT_EXACT && ready != req->lanes))) return;
        if (r->available && (notice || req->negotiate || (swarm && swarm->required))) {
            r->offer = md_offer(md,group,peer,req,source,ready);
            if (!notice && ready && !r->offer && swarm && swarm->required && !swarm->seeded && r->complete) {
                struct stream_ctx* old = md_seed_match(md,group,peer,req);
                if (old) {
                    r->offer = old->move.lane;
                    r->seed_move = old->move.offer;
                }
            }
            if (ready && !r->offer) r->available = 0;
        }
    }
}

/* Один освободившийся слот — одно актуальное предложение. Пропускаем уже обслуженных
 * адресатов и запросы, по которым сейчас нечего отдать. Не повторяем список соседей. */
static int md_slot_offer(struct media_delivery_ctx* md, const struct media_slot_waiter* w) {
    const struct media_pkt_block_req* req = &w->req;
    if (md_find_slot(md,w->group,w->peer,req)) return 0;
    struct media_block_source* src = md_block_find(md,w->group,req->media_id,req->block_id);
    if (src && (src->failed || src->chunk != req->chunk)) return 0;
    struct media_pkt_probe_reply r = {0};
    md_prepare_offer(md,w->group,w->peer,req,src,&r,1);
    if (!r.offer) return 0;
    MD_SEARCH(req->media_id,req->chunk,"slot_offer","id=%s peer=%s mask=%u elapsed_ms=%llu control_bytes=%u",
              PROFILE_UUID(req->transfer_id),sc_public_key_hex(w->peer,(char[65]){0}),r.offer,
              (unsigned long long)((get_time_tb()+MEDIA_SLOT_HINT_TB-w->deadline)/10),(unsigned)sizeof(r));
    md_reply_send(md,w->group,w->peer,&r,sizeof(r),w->deadline);
    return 1;
}

int md_plan_candidate(struct media_delivery_ctx* md, uint64_t group, const uint8_t media[16], uint8_t peer[32]) {
    if (!md->planner || !md->initialized) return 0;
    struct TOPO_GROUP* g = topo_groups_find(md->inst->topo_groups,group);
    if (!g || g->stopping) return 0;
    uint8_t supers[10][32];
    int n = md_collect_supernodes(md->inst,group,supers);
    const uint8_t* best = NULL;
    for (int i = 0; i < n; i++)
        if (md_plan_prefer(media,supers[i],best) && topo_node_best_path(topo_node_find_by_ed(g,supers[i]))) best = supers[i];
    if (!best) return 0;
    memcpy(peer,best,32);
    return 1;
}

static void md_probe_reply(struct media_delivery_ctx* md, uint64_t group, const uint8_t peer[32],
                           const struct media_pkt_block_req* req, const struct media_block_source* source) {
    uint8_t buf[sizeof(struct media_pkt_probe_reply)+MEDIA_QUERY_MAX_HOLDERS*sizeof(struct media_alternative)+sizeof(struct media_plan_leader)] = {0};
    struct media_pkt_probe_reply* r = (void*)buf;
    md_prepare_offer(md,group,peer,req,source,r,0);
    struct media_pkt_block_req query = *req;
    if (r->offer && (query.lanes & ~r->offer)) query.lanes &= ~r->offer;
    r->count = md_neighbors(md,group,peer,&query,r->neighbors);
    MD_EVENT(req->transfer_id,"reply","reply=ready available=%u complete=%u hints=%u",r->available,r->complete,r->count);
    size_t bytes = sizeof(*r)+r->count*sizeof(*r->neighbors);
    if (md->planner && req->check == MEDIA_CHECK_AUTHOR && r->complete) {
        struct TOPO_GROUP* g = topo_groups_find(md->inst->topo_groups,group);
        struct md_swarm* owner = md_swarm_get(md,group,req->media_id,req->block_id);
        if (g && owner) {
            for (struct md_swarm* s = md->swarms; s; s = s->next)
                if (s->group == group && s->generation == g->generation && !memcmp(s->media,req->media_id,16) &&
                    s->leader.version > owner->leader.version) owner->leader = s->leader;
            struct media_plan_leader* leader = &owner->leader;
            if (!leader->version || !topo_node_best_path(topo_node_find_by_ed(g,leader->peer)) ||
                md_group_role(md,group,leader->peer) != 1) {
                leader->version = md_plan_candidate(md,group,req->media_id,leader->peer) ? get_time_us() : 0;
                if (leader->version)
                    MD_SEARCH(req->media_id,req->chunk,"plan_leader","peer=%s",sc_public_key_hex(leader->peer,(char[65]){0}));
            }
            if (leader->version) {
                memcpy(buf+bytes,leader,sizeof(*leader));
                bytes += sizeof(*leader);
            }
        }
    }
    if (md_send_key(md->inst,group,peer,buf,bytes,1))
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "swarm probe reply failed block=%u",req->chunk);
}

/* Встречный RESERVE может обогнать наше GRANTED. Пока нет входа,
 * храним только датаграмму. Не открываем conn_mgr и не занимаем слот. */
static int md_plan_defer(struct media_delivery_ctx* md, uint64_t group, const uint8_t peer[32],
                         const struct media_pkt_block_req* req, uint64_t now) {
    struct media_slot_waiter* free = NULL;
    for (unsigned i = 0; i < sizeof(md->future)/sizeof(*md->future); i++) {
        struct media_slot_waiter* item = md->future+i;
        if (item->deadline <= now) free = item;
        else if (item->group == group && !memcmp(item->peer,peer,32) && !memcmp(item->req.transfer_id,req->transfer_id,16))
            return !memcmp(req,&item->req,sizeof(*req));
    }
    if (!free) return 0;
    *free = (struct media_slot_waiter){.group=group,.deadline=now+2*MEDIA_DL_STALL_TIMEOUT_TB,.req=*req};
    memcpy(free->peer,peer,32);
    MD_SEARCH(req->media_id,req->chunk,"plan_defer","id=%s mask=%u",PROFILE_UUID(req->transfer_id),req->lanes);
    return 1;
}

static void md_handle_block_req(struct media_delivery_ctx* md, uint64_t group_id, const uint8_t peer[32],
                                const uint8_t* data, size_t len) {
    if (len != MEDIA_BLOCK_REQ_SIZE) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: malformed BLOCK_REQ bytes=%zu", MD_ID, len); return;
    }
    const struct media_pkt_block_req* req = (const struct media_pkt_block_req*)data;
    if (req->subcmd == MEDIA_SUBCMD_RESERVE) {
        MD_EVENT(req->transfer_id,"reserve_rx","active=%u slot_limit=%u",md->tx.used_slots,md->tx.limit);
    } else MD_EVENT(req->transfer_id,"received","active=%u slot_limit=%u",md->tx.used_slots,md->tx.limit);
    if ((req->subcmd == MEDIA_SUBCMD_RESERVE && (req->check || memcmp(req->slot,(uint8_t[16]){0},16))) ||
        req->check > MEDIA_CHECK_AUTHOR || req->negotiate > MEDIA_GRANT_PLAN ||
        (req->negotiate >= MEDIA_GRANT_GUIDED && req->check) || ((req->check || req->negotiate) && !req->lanes) ||
        (req->seed_move && (req->check || req->negotiate != MEDIA_GRANT_EXACT || md_lane_count(req->lanes) != 1))) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "invalid stripe request block=%u check=%u negotiate=%u",req->chunk,req->check,req->negotiate);
        md_block_reply(md, group_id, peer, req, 0); return;
    }
    // Устаревший адрес не должен занимать даже очередь ранних RESERVE.
    if (!req->check && md_plan_managing(md,group_id,req->media_id)) {
        MD_SEARCH(req->media_id,req->chunk,"plan_decline","reason=coordinator_reserve");
        md_block_reply(md,group_id,peer,req,0);
        return;
    }
    struct media_block_source* source = md_block_find(md, group_id, req->media_id, req->block_id);
    if (source && source->chunk != req->chunk) source = NULL;
    if (source && source->owned && req->lanes) media_download_observe_request(md->inst,group_id,peer,req);
    if (req->check) {
        // После перезапуска или вытеснения из карты у автора остаётся опубликованный файл.
        if (req->check == MEDIA_CHECK_AUTHOR && !source && !md_bad_blocked(md,group_id,req)) {
            struct md_swarm* swarm = md_swarm_get(md,group_id,req->media_id,req->block_id);
            if (swarm && !swarm->complete && !md_provider_submit(md,group_id,peer,req)) return;
        }
        md_probe_reply(md,group_id,peer,req,source);
        return;
    }
    if (md_bad_blocked(md, group_id, req)) { md_block_reply(md, group_id, peer, req, 0); return; }
    for (struct stream_ctx* sc = md->streams; sc; sc = sc->next) {
        if (sc->group_id != group_id || memcmp(sc->dst_ed, peer, 32) || memcmp(sc->transfer_id, req->transfer_id, 16)) continue;
        if (sc->source->chunk != req->chunk || sc->start_offset != media_block_req_offset(req) || memcmp(sc->source->media_id, req->media_id, 16)
            || memcmp(sc->source->block_id, req->block_id, 16))
            DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: conflicting BLOCK_REQ attempt peer=%s", MD_ID, sc_public_key_hex(peer, (char[65]){0}));
        return;
    }
    struct md_reservation* pending = md_reserved(md,group_id,peer,req);
    if (req->subcmd == MEDIA_SUBCMD_RESERVE) {
        uint64_t now = get_time_tb();
        for (unsigned i = 0; i < sizeof(md->retired)/sizeof(md->retired[0]); i++) {
            if (now < md->retired[i].until && md->retired[i].group == group_id && !memcmp(md->retired[i].peer,peer,32) &&
                !memcmp(md->retired[i].id,req->transfer_id,16)) {
                DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA,"media: retired RESERVE id=%s",PROFILE_UUID(req->transfer_id)); return;
            }
        }
        if (pending) {
            if (!memcmp(req,&pending->request,sizeof(*req)) && now < pending->deadline) md_send_grant(pending);
            else md_block_reply(md,group_id,peer,req,1);
            return;
        }
        if (req->negotiate == MEDIA_GRANT_PLAN && (!source || !md_available_mask(req,source)) &&
            !media_download_feed_reserved(md->inst,group_id,peer,req) && md_plan_defer(md,group_id,peer,req,now)) return;
    } else {
        if (pending) {
            if (md_confirm(pending,req)) {
                DEBUG_WARN(DEBUG_CATEGORY_MEDIA,"media conflicting slot confirmation id=%s",PROFILE_UUID(req->transfer_id));
                md_block_reply(md,group_id,peer,req,1);
            }
            return;
        }
        struct md_tx_slot* slot = md_find_slot(md,group_id,peer,req);
        if (!slot || !slot->up || memcmp(slot->id,req->slot,16)) {
            DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA,"media BLOCK_REQ without active slot id=%s",PROFILE_UUID(req->transfer_id));
            md_block_reply(md,group_id,peer,req,1); return;
        }
        for (struct stream_ctx* sc = md->streams; sc; sc = sc->next)
            if (sc->slot == slot) { source = sc->source; break; }
    }
    if (req->negotiate == MEDIA_GRANT_GUIDED) {
        if (!media_download_seed_granted(source,peer,req) &&
            (!md->path_coordination || !md_path_granted(md,group_id,peer,req,source))) {
            DEBUG_WARN(DEBUG_CATEGORY_MEDIA,"swarm expired or invalid priority grant block=%u",req->chunk);
            md_block_reply(md,group_id,peer,req,1);
            return;
        }
    } else if (!md_find_slot(md, group_id, peer, req) && !md_admit(md)) {
        DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "swarm busy block=%u active=%u", req->chunk, md->active_streams);
        if (req->lanes) md_slot_wait(md,group_id,peer,req);
        if (md_recommend(md, group_id, peer, req, 1, 0)) return;
        if (!req->lanes && !source) md_slot_wait(md,group_id,peer,req);
        md_block_reply(md, group_id, peer, req, 1); return;
    }
    if (!source) {
        if (md_provider_submit(md,group_id,peer,req)) md_block_reply(md,group_id,peer,req,1);
        return;
    }
    source->refs++;
    md_stream_start(md, group_id, peer, req, source);
}
void md_plan_resume(struct media_delivery_ctx* md, uint64_t group, const uint8_t media[16], uint32_t chunk) {
    uint64_t now = get_time_tb();
    for (unsigned i = 0; i < sizeof(md->future)/sizeof(*md->future); i++) {
        struct media_slot_waiter* item = md->future+i;
        if (item->deadline <= now || item->group != group || item->req.chunk != chunk || memcmp(item->req.media_id,media,16)) continue;
        if (!topo_group_chat_key_allowed(md->inst,group,item->peer)) { item->deadline = 0; continue; }
        if (media_download_feed_reserved(md->inst,group,item->peer,&item->req) <= 0) continue;
        struct media_slot_waiter saved = *item;
        item->deadline = 0;
        MD_SEARCH(media,chunk,"plan_resume","id=%s mask=%u",PROFILE_UUID(saved.req.transfer_id),saved.req.lanes);
        md_handle_block_req(md,group,saved.peer,(const uint8_t*)&saved.req,sizeof(saved.req));
    }
}

static void md_handle_cancel(struct media_delivery_ctx* md, uint64_t group, const uint8_t peer[32],
                             const uint8_t* data, size_t len) {
    if (len != sizeof(struct media_pkt_cancel)) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: malformed CANCEL bytes=%zu", MD_ID, len); return;
    }
    const struct media_pkt_cancel* can = (const struct media_pkt_cancel*)data;
    for (unsigned i = 0; i < sizeof(md->future)/sizeof(*md->future); i++) {
        struct media_slot_waiter* item = md->future+i;
        if (item->deadline <= get_time_tb() || item->group != group || memcmp(item->peer,peer,32) ||
            item->req.chunk != can->chunk || memcmp(item->req.media_id,can->media_id,16) ||
            memcmp(item->req.block_id,can->block_id,16) || memcmp(item->req.transfer_id,can->transfer_id,16)) continue;
        item->req.lanes &= ~can->lanes;
        if (!can->lanes || !item->req.lanes) {
            item->deadline = 0;
            md_retire_id(md,group,peer,can->transfer_id);
        }
        MD_SEARCH(can->media_id,can->chunk,"plan_cancel","id=%s mask=%u",PROFILE_UUID(can->transfer_id),can->lanes);
        return;
    }
    int pending = md_provider_cancel(md, group, peer, can);
    for (struct md_reservation* r = md->reservations; r; r = r->next) {
        if (r->source->group_id != group || memcmp(r->peer,peer,32) || memcmp(r->request.transfer_id,can->transfer_id,16) ||
            r->request.chunk != can->chunk || memcmp(r->request.media_id,can->media_id,16) || memcmp(r->request.block_id,can->block_id,16)) continue;
        if (can->subcmd == MEDIA_SUBCMD_RELEASE && r->confirm.subcmd) return;
        if (can->lanes && (r->lanes & ~can->lanes)) {
            r->lanes &= ~can->lanes;
            if (r->confirm.subcmd) r->confirm.lanes = r->lanes;
        } else md_reservation_finish(r,"cancel");
        return;
    }
    if (can->subcmd == MEDIA_SUBCMD_RELEASE) {
        md_retire_id(md,group,peer,can->transfer_id);
        return;
    }
    // Конец полосы мог остаться в очереди. Снимаем запрет повторной выдачи,
    // сохраняя UUID для встречной квитанции о записи до новой выдачи.
    struct md_swarm* seed = md_pending_seed(md,group,can);
    unsigned released = 0;
    uint64_t now = get_time_tb();
    for (unsigned i = 0; seed && i < MEDIA_LANES; i++) {
        unsigned bit = 1u<<i;
        if ((can->lanes && !(can->lanes & bit)) || (seed->confirmed & bit) || seed->forwarded_until[i] <= now) continue;
        if (!md_receipt_matches(seed,i,peer,can->transfer_id)) continue;
        seed->forwarded_until[i] = now;
        released |= bit;
    }
    if (released) MD_SEARCH(can->media_id,can->chunk,"seed_cancel","id=%s peer=%s mask=%u confirmed=%u",
                            PROFILE_UUID(can->transfer_id),sc_public_key_hex(peer,(char[65]){0}),released,seed->confirmed);
    MD_EVENT(can->transfer_id,"cancel_rx","cancel_mask=%u pending=%d",can->lanes,pending);
    for (struct stream_ctx* sc = md->streams; sc; sc = sc->next) {
        if (sc->group_id == group && !memcmp(sc->dst_ed, peer, 32) && sc->source->chunk == can->chunk
            && !memcmp(sc->transfer_id, can->transfer_id, 16) && !memcmp(sc->source->media_id, can->media_id, 16)
            && !memcmp(sc->source->block_id, can->block_id, 16)) {
            // Только CANCEL действующего UUID освобождает его незавершённый
            // префикс сразу. До удаления списка детей будим по одному на полосу.
            // CHECK ничего не резервирует, новый REQ ещё раз проверит занятость.
            if (seed && sc->source->author_size && !sc->move.incoming) {
                unsigned lost = sc->lanes & ~seed->confirmed;
                if (can->lanes) lost &= can->lanes;
                if (sc->move.pending) lost &= ~sc->move.lane;
                for (unsigned i = 0; i < MEDIA_LANES; i++) {
                    if (!(lost & (1u<<i)) || sc->cursor.bytes[i] >= md_lane_size(sc->source->size,i)) continue;
                    if (md_seed_invite_lane(sc,i,now,1) && !memcmp(seed->downstream[i],peer,32)) seed->partial_at[i] = 0;
                }
            }
            md_cut_stream(sc,can->lanes);
            return;
        }
    }
    if (!pending && !released) DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "%s: stale CANCEL peer=%s chunk=%u", MD_ID, sc_public_key_hex(peer, (char[65]){0}), can->chunk);
}

/* ── decrement stream counter (called when stream finished/cancelled internally) ── */

void media_delivery_stream_done(struct UTUN_INSTANCE* inst) {
    if (inst) { struct media_delivery_ctx* md = &inst->md; if (md->active_streams > 0) md->active_streams--; md->stream_completed = 1; }
}

static void md_super_connect(struct media_delivery_ctx* md, const uint8_t ed[32], uint64_t group_id) {
    if (!memcmp(ed, md->inst->my_ed25519_pubkey, 32)) return;
    struct media_super_peer* peer = md_super_peer_add(md, ed, group_id);
    if (!peer) { DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "%s: cannot allocate replication peer", MD_ID); return; }
    if (peer->connection || peer->connected || get_time_tb() < peer->deadline_tb) return;

    if (topo_group_chat_key_allowed(md->inst, group_id, ed) &&
        !conn_mgr_open(md->inst, group_id, ed, md_super_conn_cb, peer, &peer->connection)) return;
    if (etcp_router_peer_reachable(md->inst, group_id, ed, ETCP_RT_ID_MEDIA_DELIVERY)) {
        peer->connected = 1;
        if (md_repl_request(peer)) peer->deadline_tb = get_time_tb() + peer->timeout_tb;
        md_repl_schedule(peer);
        return;
    }
    DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: replication path unavailable group=%llx peer=%s", MD_ID,
        (unsigned long long)group_id, sc_public_key_hex(ed, (char[65]){0}));
    peer->deadline_tb = get_time_tb() + peer->timeout_tb;
}

/* Подписанные adm_tags — источник роли; node_type/deleted являются производными кешами. */
static int md_tags_super(const char* tags) {
    char value[16], deleted[16];
    return tags && json_flat_get(tags, "supernode", value, sizeof(value)) == 0 && !strcmp(value, "yes")
        && !(json_flat_get(tags, "deleted", deleted, sizeof(deleted)) == 0 && !strcmp(deleted, "yes"));
}

/* 1/0 — актуальная роль в существующей CHAT-группе; -1 — ошибка SQL, не повод удалять кеш. */
static int md_group_role(struct media_delivery_ctx* md, uint64_t group_id, const uint8_t ed[32]) {
    struct TOPO_GROUP* group = md->inst->topo_groups ? topo_groups_find(md->inst->topo_groups, group_id) : NULL;
    if (!group || group->group_type != TOPO_GROUP_TYPE_CHAT || group->stopping || !group->channel_id[0]) return 0;
    return group_policy_member_role_key(md->inst, group->channel_id, ed, GROUP_MEMBER_SUPERNODE);
}

/* Удалённые данные и RX-позиции всегда очищаются вместе; собственные объявления сохраняются при потере роли. */
static int md_purge_group(struct media_delivery_ctx* md, uint64_t group_id, int all) {
    if (db_async_can_write(md->inst->db_worker)) return md_role_submit(md, group_id, 0, all);
    if (md_sql_begin(md->db, "BEGIN IMMEDIATE")) return -1;
    sqlite3_stmt* st = NULL;
    int rc = sqlite3_prepare_v2(md->db,
        "DELETE FROM block_availability WHERE group_id=? AND (? OR holder!=?)", -1, &st, NULL);
    if (rc == SQLITE_OK) rc = sqlite3_bind_text(st, 1, topo_groups_channel(md->inst->topo_groups, group_id), -1, SQLITE_STATIC);
    if (rc == SQLITE_OK) rc = sqlite3_bind_int(st, 2, all);
    if (rc == SQLITE_OK) rc = sqlite3_bind_blob(st, 3, md->inst->my_ed25519_pubkey, 32, SQLITE_STATIC);
    if (rc == SQLITE_OK) rc = sqlite3_step(st);
    if (md_sql_finish(md->db, st, rc, "purge group rows")) goto failed;
    int removed = sqlite3_changes(md->db);
    st = NULL;
    rc = sqlite3_prepare_v2(md->db, "DELETE FROM super_sync WHERE group_id=?", -1, &st, NULL);
    if (rc == SQLITE_OK) rc = sqlite3_bind_text(st, 1, topo_groups_channel(md->inst->topo_groups, group_id), -1, SQLITE_STATIC);
    if (rc == SQLITE_OK) rc = sqlite3_step(st);
    if (md_sql_finish(md->db, st, rc, "purge group cursors") || md_sql_exec(md->db, "COMMIT")) goto failed;
    if (removed) DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "%s: group cache reset group=%llx rows=%d all=%d",
                           MD_ID, (unsigned long long)group_id, removed, all);
    return 0;
failed:
    md_sql_rollback(md->db); return -1;
}

/* Единственный суперузел тоже должен реплицировать собственные зарегистрированные блоки.
 * Стабильный timestamp из media_files исключает новые ID при каждом перечитывании ролей. */
static int md_seed_local(struct media_delivery_ctx* md, uint64_t group_id) {
    if (db_async_can_write(md->inst->db_worker)) return md_role_submit(md, group_id, 1, 0);
    const char* channel = topo_groups_channel(md->inst->topo_groups, group_id);
    if (md_sql_begin(md->db, "BEGIN IMMEDIATE")) return -1;
    sqlite3_stmt* st = NULL;
    int rc = sqlite3_prepare_v2(md->db, "SELECT block_id,chunk,timestamp,media_id FROM media_public_files WHERE chat_id=? AND holder=?",
                               -1, &st, NULL);
    if (rc == SQLITE_OK) rc = sqlite3_bind_text(st, 1, channel, -1, SQLITE_STATIC);
    if (rc == SQLITE_OK) rc = sqlite3_bind_blob(st, 2, md->inst->my_ed25519_pubkey, 32, SQLITE_STATIC);
    int changed = 0;
    if (rc == SQLITE_OK) while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
        sqlite3_int64 chunk = sqlite3_column_int64(st, 1), ts = sqlite3_column_int64(st, 2);
        if (sqlite3_column_bytes(st, 0) != 16 || chunk < 0 || chunk > UINT32_MAX || ts < 0) { rc = SQLITE_CORRUPT; break; }
        struct media_pkt_sync_entry row;
        int applied = md_holder_own(md, group_id, sqlite3_column_blob(st, 3), sqlite3_column_blob(st, 0), (uint32_t)chunk, ts, 1, &row);
        if (applied < 0) { rc = SQLITE_ERROR; break; }
        changed += applied;
    }
    if (md_sql_finish(md->db, st, rc, "seed own blocks") || md_sql_exec(md->db, "COMMIT")) {
        md_sql_rollback(md->db); return -1;
    }
    if (changed) {
        DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "%s: own blocks seeded group=%llx changed=%d", MD_ID,
                    (unsigned long long)group_id, changed);
        md_repl_notify(md, group_id);
    }
    return 0;
}

/* Согласование идемпотентно, в том числе при новой группе после init. Ошибка роли сохраняет прежний контекст. */
void media_delivery_refresh_roles(struct UTUN_INSTANCE* inst) {
    if (!inst || !inst->md.initialized || !inst->topo_groups) return;
    struct media_delivery_ctx* md = &inst->md;
    int rw = db_async_can_write(inst->db_worker);
    if (!rw && (!md->db || !sqlite3_get_autocommit(md->db))) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: role reconciliation deferred during SQL transaction", MD_ID); return;
    }
    for (struct ll_entry* e = md->super_peers ? md->super_peers->head : NULL; e;) {
        struct media_super_peer* peer = (struct media_super_peer*)e->data;
        e = e->next;
        int own = md_group_role(md, peer->group_id, md->inst->my_ed25519_pubkey);
        int other = md_group_role(md, peer->group_id, peer->peer_ed);
        if (own == 0 || other == 0) md_super_peer_remove(md, peer->peer_ed, peer->group_id);
    }
    int any = 0;
    for (struct ll_entry* e = inst->topo_groups->group_list->head; e; e = e->next) {
        struct TOPO_GROUP* group = (struct TOPO_GROUP*)e;
        if (group->group_type != TOPO_GROUP_TYPE_CHAT || group->stopping) continue;
        int own = md_group_role(md, group->group_id, inst->my_ed25519_pubkey);
        if (own < 0) { any |= md->is_supernode; continue; }
        if (!own) { md_purge_group(md, group->group_id, 0); continue; }
        any = 1;
        md_seed_local(md, group->group_id);
        if (rw) {
            size_t cursor = 0; uint8_t ed[32];
            while (group_policy_role_key_next(inst, group->channel_id, GROUP_MEMBER_SUPERNODE, &cursor, ed))
                md_super_connect(md, ed, group->group_id);
            continue;
        }
        char sql[256];
        sqlite3_snprintf(sizeof(sql), sql,
            "SELECT ed25519_pubkey,adm_tags FROM \"peers_%w\" WHERE ed25519_pubkey!=?"
            " AND record_state=0 AND source=0 AND identity_verified=1 AND deleted=0 AND admitted=1", group->channel_id);
        sqlite3_stmt* st = NULL;
        int rc = sqlite3_prepare_v2(md->db, sql, -1, &st, NULL);
        if (rc == SQLITE_OK) rc = sqlite3_bind_blob(st, 1, inst->my_ed25519_pubkey, 32, SQLITE_STATIC);
        if (rc == SQLITE_OK) while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
            const uint8_t* ed = sqlite3_column_blob(st, 0);
            if (ed && sqlite3_column_bytes(st, 0) == 32 && md_tags_super((const char*)sqlite3_column_text(st, 1)))
                md_super_connect(md, ed, group->group_id);
        }
        md_sql_finish(md->db, st, rc, "enumerate supernodes");
    }
    if (md->is_supernode != any) DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "%s: aggregate supernode role=%d", MD_ID, any);
    md->is_supernode = (uint8_t)any;
}

static void md_reconcile_timer(void* arg) {
    struct media_delivery_ctx* md = arg;
    md->reconcile_timer = NULL;
    md_sql_retry(md);
    media_delivery_refresh_roles(md->inst);
    md->reconcile_timer = uasync_set_timeout(md->inst->ua, MEDIA_REPL_POLL_TB, md, md_reconcile_timer, "md_roles");
    if (!md->reconcile_timer) DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "%s: role reconciliation timer allocation failed", MD_ID);
}

/* BGP может вернуть путь к известному суперузлу. Допуск и роли меняются только после commit. */
static void md_on_props_changed(const uint8_t ed[32], const char* channel_id, enum member_change change, void* arg) {
    struct media_delivery_ctx* md = arg;
    if (!md->initialized || change == MEMBER_CHANGE_ROUTE_LOST) return;
    uint64_t group = topo_groups_channel_slot(md->inst->topo_groups, channel_id);
    if (!group) return;
    if (!db_async_can_write(md->inst->db_worker) && (!md->db || !sqlite3_get_autocommit(md->db))) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: access reconciliation deferred during SQL transaction", MD_ID); return;
    }
    if (change == MEMBER_CHANGE_ROUTE) {
        struct media_super_peer* peer = md_super_peer_find(md, ed, group);
        if (!peer || peer->connection || peer->connected || get_time_tb() < peer->deadline_tb) return;
        if (md_group_role(md, group, md->inst->my_ed25519_pubkey) != 1 || md_group_role(md, group, ed) != 1) return;
        DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "%s: replication route restored group=%llx peer=%s", MD_ID,
            (unsigned long long)group, sc_public_key_hex(ed, (char[65]){0}));
        md_super_connect(md, ed, group);
        return;
    }
    DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "%s: revalidate committed membership group=%llx peer=%s", MD_ID,
        (unsigned long long)group, sc_public_key_hex(ed, (char[65]){0}));
    etcp_router_revalidate_group(md->inst, group);
    if (!topo_group_chat_key_allowed(md->inst, group, md->inst->my_ed25519_pubkey)) {
        media_delivery_cancel_channel(md->inst, group);
    } else {
        for (struct md_reservation *r = md->reservations, *next; r; r = next) {
            next = r->next;
            if (r->source->group_id == group && !topo_group_chat_key_allowed(md->inst,group,r->peer))
                md_reservation_finish(r,"membership");
        }
    }
    media_delivery_refresh_roles(md->inst);
}

static void md_on_conn_status(struct ETCP_CONN* conn, int status, void* arg) {
    struct media_delivery_ctx* md = (struct media_delivery_ctx*)arg;
    if (!conn || !md->initialized) return;
    switch (status) {
    case ETCP_CONN_STATUS_DOWN:
    case ETCP_CONN_STATUS_DELETE:
        for (struct ll_entry* e = md->served_nodes ? md->served_nodes->head : NULL; e;) {
            struct ll_entry* next = e->next;
            if (!memcmp(((struct media_served_node*)e->data)->peer_ed, conn->peer_ed25519_pubkey, 32)) {
                queue_remove_data(md->served_nodes, e); queue_entry_free(e);
            }
            e = next;
        }
        break;
    default: break;
    }
}

/* ── main dispatch ── */

static void md_etcp_recv(struct ETCP_CONN* conn, struct ll_entry* entry) {
    if (!conn || !entry || !entry->dgram || entry->len < 1) {
        if (entry) { queue_dgram_free(entry); queue_entry_free(entry); }
        return;
    }

    struct UTUN_INSTANCE* inst = conn->instance;
    if (!inst) { queue_dgram_free(entry); queue_entry_free(entry); return; }
    struct media_delivery_ctx* md = &inst->md;
    if (!md->initialized) { DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: recv before init", MD_ID); queue_dgram_free(entry); queue_entry_free(entry); return; }

    const uint8_t* data = entry->dgram;
    size_t len = entry->len;
    if (len < ROUTER_SVC_PAYLOAD_OFF) { queue_dgram_free(entry); queue_entry_free(entry); return; }
    uint64_t group_id;
    memcpy(&group_id, data + ROUTER_SVC_GROUP_OFF, 8);
    const uint8_t* from_ed = data + ROUTER_SVC_SRC_ED_OFF;
    if (len == ROUTER_SVC_PAYLOAD_OFF) {
        DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "%s: channel closed group=%llx peer=%s", MD_ID,
                   (unsigned long long)group_id, sc_public_key_hex(from_ed, (char[65]){0}));
        uint8_t key[40]; md_peer_key(key, group_id, from_ed);
        struct ll_entry* served = md->served_nodes ? queue_find_data_by_index(md->served_nodes, key) : NULL;
        if (served) { queue_remove_data(md->served_nodes, served); queue_entry_free(served); }
        for (struct stream_ctx* sc = md->streams; sc;) {
            struct stream_ctx* next = sc->next;
            if (sc->group_id == group_id && !memcmp(sc->dst_ed, from_ed, 32)) stream_free(sc);
            sc = next;
        }
        media_download_peer_closed(inst, group_id, from_ed);
        queue_dgram_free(entry); queue_entry_free(entry); return;
    }
    uint8_t subcmd = data[ROUTER_SVC_PAYLOAD_OFF];
    data += ROUTER_SVC_PAYLOAD_OFF; len -= ROUTER_SVC_PAYLOAD_OFF;

    DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "%s: recv %s(%02x) from %s len=%zu",
                MD_ID, md_subcmd_name(subcmd), subcmd, sc_public_key_hex(from_ed, (char[65]){0}), len);

    if (subcmd == MEDIA_SUBCMD_SYNC_REQ || subcmd == MEDIA_SUBCMD_SYNC_RESP || subcmd == MEDIA_SUBCMD_CHANGED) {
        if (!memcmp(from_ed, md->inst->my_ed25519_pubkey, 32) || md_group_role(md, group_id, md->inst->my_ed25519_pubkey) != 1
            || md_group_role(md, group_id, from_ed) != 1) {
            DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: replication role rejected group=%llx peer=%s cmd=%u", MD_ID,
                       (unsigned long long)group_id, sc_public_key_hex(from_ed, (char[65]){0}), subcmd);
            queue_dgram_free(entry); queue_entry_free(entry); return;
        }
    }
    switch (subcmd) {
    case MEDIA_SUBCMD_SERVE_REG:
        md_handle_serve_reg(md, group_id, from_ed, data, len);
        break;
    case MEDIA_SUBCMD_SERVE_LEAVE: {
        const uint8_t* group_ed = md_group_key(inst, group_id);
        if (len != sizeof(struct media_pkt_serve_leave) || !group_ed ||
            memcmp(((const struct media_pkt_serve_leave*)data)->group_ed, group_ed, 32)) {
            DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: SERVE_LEAVE invalid size/group bytes=%zu group=%llx", MD_ID, len,
                       (unsigned long long)group_id); break;
        }
        DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "%s: SERVE_LEAVE from %s",
                   MD_ID, sc_public_key_hex(from_ed, (char[65]){0}));
        if (md->served_nodes) {
            uint8_t key[40]; md_peer_key(key, group_id, from_ed);
            struct ll_entry* e = queue_find_data_by_index(md->served_nodes, key);
            if (e) { queue_remove_data(md->served_nodes, e); queue_entry_free(e); }
        }
        break;
    }
    case MEDIA_SUBCMD_BRANCH:
        md_receive_branch(md,group_id,from_ed,data,len);
        break;
    case MEDIA_SUBCMD_QUERY:
        md_handle_query(md, group_id, from_ed, data, len);
        break;
    case MEDIA_SUBCMD_HAVE_BLOCK:
        md_handle_announcement(md, group_id, from_ed, data, len, 1);
        break;
    case MEDIA_SUBCMD_BLOCK_PROCESSING:
        md_handle_announcement(md, group_id, from_ed, data, len, 0);
        break;
    case MEDIA_SUBCMD_SYNC_REQ:
        md_handle_sync_req(md, group_id, from_ed, data, len);
        break;
    case MEDIA_SUBCMD_SYNC_RESP:
        md_handle_sync_resp(md, group_id, from_ed, data, len);
        break;
    case MEDIA_SUBCMD_CHANGED: {
        if (len != 1) { DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: malformed CHANGED bytes=%zu", MD_ID, len); break; }
        struct media_super_peer* peer = md_super_peer_find(md, from_ed, group_id);
        if (!peer) { md_super_connect(md, from_ed, group_id); peer = md_super_peer_find(md, from_ed, group_id); }
        if (peer) {
            if (peer->request_pending) peer->dirty = 1;
            else peer->deadline_tb = 0;
        }
        break;
    }
    case MEDIA_SUBCMD_QUERY_RESP:
        media_download_handle_query_resp(inst, group_id, from_ed, data, len);
        break;
    case MEDIA_SUBCMD_DISCOVERY_OFFER:
        media_download_handle_discovery_offer(inst, group_id, from_ed, data, len);
        break;
    case MEDIA_SUBCMD_HAVE_BLOCK_ACK:
        /* handled by download module */
        break;
    case MEDIA_SUBCMD_SERVE_ACK:
        break;
    case MEDIA_SUBCMD_GRANTED:
        if (len == MEDIA_BLOCK_REQ_SIZE) media_download_granted(inst,group_id,from_ed,(const void*)data);
        else DEBUG_WARN(DEBUG_CATEGORY_MEDIA,"media malformed GRANTED size=%zu",len);
        break;
    case MEDIA_SUBCMD_RESERVE:
    case MEDIA_SUBCMD_BLOCK_REQ:
        md_handle_block_req(md, group_id, from_ed, data, len);
        break;
    case MEDIA_SUBCMD_BLOCK_OVERLOADED:
        media_download_handle_overloaded(inst, group_id, from_ed, data, len);
        break;
    case MEDIA_SUBCMD_SLOT_READY:
        if (len == 1) media_download_slot_ready(inst, group_id, from_ed);
        else if (len == sizeof(struct media_pkt_probe_reply) && ((const struct media_pkt_probe_reply*)data)->done.status == MEDIA_BLOCK_READY)
            media_download_handle_done(inst,group_id,from_ed,data,len);
        else DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: malformed SLOT_READY len=%zu", MD_ID, len);
        break;
    case MEDIA_SUBCMD_BLOCK_BAD:
        md_handle_block_bad(md, group_id, from_ed, data, len);
        break;
    case MEDIA_SUBCMD_PLAN_STATUS:
        if (len == sizeof(struct media_plan_status)) md_plan_accept(md,group_id,from_ed,(const void*)data);
        else DEBUG_WARN(DEBUG_CATEGORY_MEDIA,"media plan bad status size=%zu",len);
        break;
    case MEDIA_SUBCMD_PLAN:
        media_download_plan(inst,group_id,from_ed,(const void*)data,len);
        break;
    case MEDIA_SUBCMD_STATUS:
        md_status_receive(md, group_id, from_ed, data, len);
        break;
    case MEDIA_SUBCMD_PATH_ALERT:
    case MEDIA_SUBCMD_PATH_QUERY:
    case MEDIA_SUBCMD_PATH_STATE:
    case MEDIA_SUBCMD_PATH_GUIDE:
        md_path_control(md,group_id,from_ed,data,len);
        break;
    case MEDIA_SUBCMD_SEED_PREPARE:
    case MEDIA_SUBCMD_SEED_READY:
    case MEDIA_SUBCMD_SEED_COMMIT:
        if (len == sizeof(struct media_pkt_seed_link)) media_download_seed_link(inst,group_id,from_ed,(const void*)data);
        else DEBUG_WARN(DEBUG_CATEGORY_MEDIA,"swarm invalid seed link bytes=%zu",len);
        break;
    case MEDIA_SUBCMD_SEED_CHILD:
        md_seed_child_update(md,group_id,from_ed,data,len);
        break;
    case MEDIA_SUBCMD_SEED_HELP:
        if (len == sizeof(struct media_pkt_cancel))
            media_download_seed_help(inst,group_id,from_ed,(const void*)data);
        else DEBUG_WARN(DEBUG_CATEGORY_MEDIA,"swarm invalid SEED_HELP bytes=%zu",len);
        break;
    case MEDIA_SUBCMD_LANE_STORED:
        md_lane_stored(md,group_id,from_ed,data,len);
        break;
    case MEDIA_SUBCMD_SOURCES:
    case MEDIA_SUBCMD_BLOCK_RELAY_FULL:
        media_download_handle_relay_full(inst, group_id, from_ed, data, len);
        break;
    case MEDIA_SUBCMD_BLOCK_CHUNK:
        media_download_handle_chunk(inst, group_id, from_ed, data, len);
        break;
    case MEDIA_SUBCMD_BLOCK_DONE:
        media_download_handle_done(inst, group_id, from_ed, data, len);
        break;
    case MEDIA_SUBCMD_RELEASE:
    case MEDIA_SUBCMD_CANCEL:
        md_handle_cancel(md, group_id, from_ed, data, len);
        break;
    default:
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: unknown subcmd 0x%02x from %s",
                   MD_ID, subcmd, sc_public_key_hex(from_ed, (char[65]){0}));
    }
    queue_dgram_free(entry); queue_entry_free(entry);
}

/* ── table creation ── */

/* Каталог создаётся только в актуальном формате; старые данные не сбрасываются. */
int media_delivery_prepare_write(sqlite3* db, uint8_t output[16]) {
    if (!db || !output || sqlite3_get_autocommit(db)) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "%s: prepare requires caller transaction", MD_ID); return SQLITE_MISUSE;
    }
    const char* names[] = {"media_replication_meta", "block_availability", "super_sync"};
    for (unsigned i = 0; i < 3; i++) if (db_schema_table(db, names[i], NULL)) {
        int error = sqlite3_extended_errcode(db); return error ? error : SQLITE_ERROR;
    }
    sqlite3_stmt* st = NULL;
    int rc = sqlite3_prepare_v2(db, "SELECT version,source_epoch FROM media_replication_meta WHERE singleton=1", -1, &st, NULL);
    uint8_t epoch[16] = {0}; int created = 0;
    if (rc == SQLITE_OK) rc = sqlite3_step(st);
    if (rc == SQLITE_ROW) {
        if (sqlite3_column_int(st, 0) != 3 || sqlite3_column_bytes(st, 1) != 16) {
            DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "%s: incompatible catalog metadata; startup stopped without resetting data", MD_ID);
            sqlite3_finalize(st); return SQLITE_SCHEMA;
        }
        memcpy(epoch, sqlite3_column_blob(st, 1), 16); rc = sqlite3_step(st);
    } else if (rc == SQLITE_DONE) created = 1;
    rc = md_sql_result(db, st, rc, "catalog metadata"); if (rc) return rc;
    if (created) {
        if (media_index_generate_uuid(epoch)) return SQLITE_ERROR;
        st = NULL;
        rc = sqlite3_prepare_v2(db, "INSERT INTO media_replication_meta VALUES(1,3,?)", -1, &st, NULL);
        if (rc == SQLITE_OK) rc = sqlite3_bind_blob(st, 1, epoch, 16, SQLITE_STATIC);
        if (rc == SQLITE_OK) rc = sqlite3_step(st);
        rc = md_sql_result(db, st, rc, "write catalog epoch"); if (rc) return rc;
    }
    memcpy(output, epoch, 16);
    DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "%s: catalog initialized new=%d epoch=%02x%02x", MD_ID, created, epoch[0], epoch[1]);
    return SQLITE_OK;
}

/* ── public API ── */

int media_delivery_init(struct UTUN_INSTANCE* inst) {
    if (!inst || db_async_can_write(inst->db_worker)) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "%s: init needs prepared RW activation", MD_ID); return -1;
    }
    if (inst->md.inst) { DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "%s: init requires destroyed previous runtime", MD_ID); return -1; }
    inst->md.db = inst->topo_sqlite_db;
    sqlite3* db = inst->topo_sqlite_db; uint8_t epoch[16];
    if (md_sql_begin(db, "BEGIN IMMEDIATE")) return -1;
    if (media_delivery_prepare_write(db, epoch) || md_sql_exec(db, "COMMIT")) { md_sql_rollback(db); return -1; }
    return media_delivery_activate(inst, epoch);
}

int media_delivery_activate(struct UTUN_INSTANCE* inst, const uint8_t epoch[16]) {
    if (!inst) { DEBUG_ERROR(DEBUG_CATEGORY_GENERAL, "%s: init with NULL inst", MD_ID); return -1; }
    struct media_delivery_ctx* md = &inst->md;
    if (!epoch || md->initialized || md->inst) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "%s: activation requires fresh runtime and prepared epoch", MD_ID); return -1;
    }
    memset(md, 0, sizeof(*md));
    md->inst = inst;
    md->db = inst->topo_sqlite_db;
    md->trace_routes = getenv("UTUN_MEDIA_ROUTE_LAB") != NULL;
    const char* assist = getenv("UTUN_MEDIA_COORDINATOR_LAB");
    if (assist && !strcmp(assist,"super")) md->path_coordination = 1;
    if (assist && !strcmp(assist,"author")) md->path_coordination = 2;
    if (md->path_coordination) DEBUG_INFO(DEBUG_CATEGORY_MEDIA,"swarm path coordinator lab=%s",assist);
    md->search_width = MD_SEARCH_MAX;
    md->suggestions = 2;
    const char* search = getenv("UTUN_MEDIA_SEARCH_LAB");
    if (search) {
        unsigned width, hints;
        if (sscanf(search,"%u,%u",&width,&hints) == 2 && width && width <= MD_SEARCH_MAX && hints && hints <= MEDIA_QUERY_MAX_HOLDERS) {
            md->search_width = width;
            md->suggestions = hints;
            DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "swarm lab checks=%u hints=%u", width, hints);
        } else DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "invalid UTUN_MEDIA_SEARCH_LAB");
    }
    const char* planner = getenv("UTUN_MEDIA_PLANNER");
    // Массовый старт ещё чувствителен к перегрузке суперузла. До завершения
    // сравнительных прогонов включаем планирование явно на участниках опыта.
    md->planner = planner && !strcmp(planner,"1");
    if (md->planner) DEBUG_INFO(DEBUG_CATEGORY_MEDIA,"media plan enabled, author selects coordinator, autonomous fallback");
    else if (planner && strcmp(planner,"0")) DEBUG_WARN(DEBUG_CATEGORY_MEDIA,"invalid UTUN_MEDIA_PLANNER, using local search");
    md->tx.limit = MEDIA_INDEXED_TX_SLOTS;
    md->tx.period_ms = 500;
    md->tx.percent = 80;
    const char* lab = getenv("UTUN_MEDIA_TX_LAB");
    if (lab) {
        unsigned mode, ms, percent, slots;
        if (sscanf(lab, "%u,%u,%u,%u", &mode, &ms, &percent, &slots) == 4 && mode <= 2 &&
            (ms == 250 || ms == 500 || ms == 1000) && percent >= 1 && percent <= 100 && slots && slots <= 15) {
            md->tx.mode = mode;
            md->tx.period_ms = ms;
            md->tx.percent = percent;
            md->tx.limit = slots;
            DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "TX lab mode=%u interval_ms=%u gain_pct=%u slots=%u", mode, ms, percent, slots);
        } else DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "Ignoring invalid UTUN_MEDIA_TX_LAB");
    }
    md->dl_stall_timeout_tb = MEDIA_DL_STALL_TIMEOUT_TB;
    md->dl_max_attempts = MEDIA_DL_MAX_ATTEMPTS;
    memcpy(md->source_epoch, epoch, 16);

    if (etcp_router_bind(inst, ETCP_RT_ID_MEDIA_DELIVERY, md_etcp_recv) != 0) {
        DEBUG_ERROR(DEBUG_CATEGORY_GENERAL, "%s: failed to bind ETCP_RT_ID_MEDIA_DELIVERY", MD_ID);
        memset(md, 0, sizeof(*md)); return -1;
    }
    if (etcp_router_bind_datagram(inst, ETCP_RT_ID_MEDIA_DELIVERY, md_datagram_recv) ||
        etcp_router_require_crypto(inst, ETCP_RT_ID_MEDIA_DELIVERY, ROUTE_CRYPTO_SIGN | ROUTE_CRYPTO_ENCRYPT) ||
        etcp_router_set_authorize(inst, ETCP_RT_ID_MEDIA_DELIVERY, topo_group_chat_key_allowed)) {
        etcp_router_unbind(inst, ETCP_RT_ID_MEDIA_DELIVERY); memset(md, 0, sizeof(*md)); return -1;
    }

    if (member_sync_add_props_cbk(inst, md_on_props_changed, md)) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "%s: cannot subscribe to member roles", MD_ID);
        etcp_router_unbind(inst, ETCP_RT_ID_MEDIA_DELIVERY); memset(md, 0, sizeof(*md)); return -1;
    }
    etcp_add_conn_status_cbk(inst, md_on_conn_status, md);

    md->initialized = 1;
    media_delivery_refresh_roles(inst);
    md->reconcile_timer = uasync_set_timeout(inst->ua, MEDIA_REPL_POLL_TB, md, md_reconcile_timer, "md_roles");
    if (!md->reconcile_timer) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "%s: role reconciliation timer allocation failed", MD_ID);
        media_delivery_destroy(inst); return -1;
    }
    DEBUG_INFO(DEBUG_CATEGORY_GENERAL, "%s: initialized holder=%s super=%d",
               MD_ID, sc_public_key_hex(inst->my_ed25519_pubkey, (char[65]){0}), md->is_supernode);
    return 0;
}

void media_delivery_destroy(struct UTUN_INSTANCE* inst) {
    if (!inst || !inst->md.inst) return;
    struct media_delivery_ctx* md = &inst->md;
    media_delivery_quiesce(inst);
    while (md->streams) stream_free(md->streams);
    while (md->swarms) {
        struct md_swarm* next = md->swarms->next;
        u_free(md->swarms->coordination);
        u_free(md->swarms); md->swarms = next;
    }
    while (md->directory) {
        struct md_directory* next = md->directory->next;
        u_free(md->directory); md->directory = next;
    }

    etcp_router_unbind(inst, ETCP_RT_ID_MEDIA_DELIVERY);
    etcp_remove_conn_status_cbk(inst, md_on_conn_status, md);
    member_sync_remove_props_cbk(inst, md_on_props_changed, md);

    if (md->super_peers) {
        while (md->super_peers->head) {
            struct media_super_peer* peer = (struct media_super_peer*)md->super_peers->head->data;
            md_super_peer_remove(md, peer->peer_ed, peer->group_id);
        }
        queue_free(md->super_peers);
        md->super_peers = NULL;
    }
    if (md->served_nodes) { queue_free(md->served_nodes); md->served_nodes = NULL; }
    if (md->downloads) {
        while (md->downloads->head) {
            struct media_download* dl = (struct media_download*)md->downloads->head->data;
            media_download_cancel_group_object(inst, dl->group_id, dl->media_id);
        }
        queue_free(md->downloads); md->downloads = NULL;
    }
    if (md->block_sources) { queue_free(md->block_sources); md->block_sources = NULL; }
    if (md->file_loads)   { queue_free(md->file_loads);   md->file_loads   = NULL; }

    while (md->destinations) {
        struct media_destination* destination = md->destinations; md->destinations = destination->next;
        destination->owner = NULL; destination->next = NULL;
        DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "%s: detached pending SQL destination=%s", MD_ID, destination->path);
    }
    memset(md, 0, sizeof(*md));
    DEBUG_INFO(DEBUG_CATEGORY_GENERAL, "%s: destroyed", MD_ID);
}

void media_delivery_quiesce(struct UTUN_INSTANCE* inst) {
    if (!inst || !inst->md.inst) return;
    struct media_delivery_ctx* md = &inst->md;
    if (md->tx.timer) { uasync_cancel_timeout(inst->ua, md->tx.timer); md->tx.timer = NULL; }
    if (md->tree_pump) { uasync_call_soon_cancel(inst->ua,md->tree_pump); md->tree_pump = NULL; }
    md_plan_prune(md,0,0);
    memset(md->future,0,sizeof(md->future));
    md->initialized = 0; md_clear_reservations(md,0); md_sql_detach(md);
    if (md->reconcile_timer) { uasync_cancel_timeout(inst->ua, md->reconcile_timer); md->reconcile_timer = NULL; }
    DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "%s: SQL producers quiesced before media drain", MD_ID);
}

void media_delivery_cancel_channel(struct UTUN_INSTANCE* inst, uint64_t group_id) {
    if (!inst || !inst->md.initialized) return;
    struct media_delivery_ctx* md = &inst->md;
    md_slot_wait_prune(md, get_time_tb(), group_id);
    md_plan_prune(md,group_id,get_time_tb());
    for (unsigned i = 0; i < sizeof(md->future)/sizeof(*md->future); i++)
        if (md->future[i].group == group_id) md->future[i].deadline = 0;
    md_clear_reservations(md,group_id);

    struct stream_ctx* stream = md->streams;
    while (stream) {
        struct stream_ctx* next = stream->next;
        if (stream->group_id == group_id) stream_free(stream);
        stream = next;
    }
    /* Callback отмены может изменить остальные загрузки: каждый раз ищем следующую заново. */
    int nm = 0;
    for (;;) {
        struct media_download* found = NULL;
        for (struct ll_entry* e = md->downloads ? md->downloads->head : NULL; e; e = e->next) {
            struct media_download* dl = (struct media_download*)e->data;
            if (dl->group_id == group_id) { found = dl; break; }
        }
        if (!found) break;
        media_download_cancel_group_object(inst, group_id, found->media_id); nm++;
    }

    /* 3. удалить super_peers этой группы */
    if (md->super_peers) {
        struct ll_entry* se = md->super_peers->head;
        while (se) {
            struct media_super_peer* sp = (struct media_super_peer*)se->data;
            struct ll_entry* next = se->next;
            if (sp->group_id == group_id)
                md_super_peer_remove(md, sp->peer_ed, group_id);
            se = next;
        }
    }

    md_purge_group(md, group_id, 1);
    DEBUG_INFO(DEBUG_CATEGORY_GENERAL, "%s: cancel_channel group=%016llx downloads=%d",
               MD_ID, (unsigned long long)group_id, nm);
}

int media_delivery_bind(struct UTUN_INSTANCE* inst) {
    return media_delivery_init(inst);
}

/* Адресаты только этой группы, роли читаем из подписанных adm_tags, не из node_type. */
static int md_collect_supernodes(struct UTUN_INSTANCE* inst, uint64_t group_id, uint8_t supers[10][32]) {
    struct TOPO_GROUP* g = inst->topo_groups ? topo_groups_find(inst->topo_groups, group_id) : NULL;
    if (!g || g->group_type != TOPO_GROUP_TYPE_CHAT || g->stopping || !g->channel_id[0]) return 0;
    if (db_async_can_write(inst->db_worker)) {
        size_t cursor = 0; int count = 0; uint8_t ed[32];
        while (count < 10 && group_policy_role_key_next(inst, g->channel_id, GROUP_MEMBER_SUPERNODE, &cursor, ed))
            if (memcmp(ed, inst->my_ed25519_pubkey, 32)) memcpy(supers[count++], ed, 32);
        return count;
    }
    char sql[256];
    sqlite3_snprintf(sizeof(sql), sql, "SELECT ed25519_pubkey,adm_tags FROM \"peers_%w\" WHERE ed25519_pubkey!=?"
        " AND record_state=0 AND source=0 AND identity_verified=1 AND deleted=0 AND admitted=1 ORDER BY ed25519_pubkey", g->channel_id);
    sqlite3_stmt* st = NULL;
    int rc = sqlite3_prepare_v2(inst->md.db, sql, -1, &st, NULL);
    if (rc == SQLITE_OK) rc = sqlite3_bind_blob(st, 1, inst->my_ed25519_pubkey, 32, SQLITE_STATIC);
    int count = 0;
    if (rc == SQLITE_OK) while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
        const uint8_t* ed = sqlite3_column_blob(st, 0);
        if (ed && sqlite3_column_bytes(st, 0) == 32 && md_tags_super((const char*)sqlite3_column_text(st, 1)) && count < 10)
            memcpy(supers[count++], ed, 32);
    }
    return md_sql_finish(inst->md.db, st, rc, "announcement recipients") ? 0 : count;
}

static void md_send_own_holder(struct UTUN_INSTANCE* inst, uint64_t group_id, const uint8_t peer[32],
    const uint8_t* media_id, const uint8_t* block_id, uint32_t chunk, int status) {
    if (!inst || !peer || !media_id || !block_id) {
        DEBUG_ERROR(DEBUG_CATEGORY_GENERAL, "%s: send_have_block invalid args inst=%p media=%p block=%p",
                    MD_ID, (void*)inst, (void*)media_id, (void*)block_id);
        return;
    }
    struct media_pkt_have_block hb;
    memset(&hb, 0, sizeof(hb));
    hb.subcmd = MEDIA_SUBCMD_HAVE_BLOCK;
    const uint8_t* group_ed = md_group_key(inst, group_id);
    if (!group_ed) { DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "%s: announcement group key unavailable group=%llx", MD_ID, (unsigned long long)group_id); return; }
    memcpy(hb.group_ed, group_ed, 32);
    memcpy(hb.media_id, media_id, 16);
    memcpy(hb.block_id, block_id, 16);
    hb.chunk = chunk;
    hb.timestamp = (int64_t)time(NULL);
    if (db_async_can_write(inst->db_worker)) { md_announce_submit(&inst->md, group_id, peer, &hb, NULL, status); return; }
    /* Зарегистрированный блок переанонсируется с прежним временем, не создавая новое событие. */
    sqlite3_stmt* st = NULL;
    const char* channel = topo_groups_channel(inst->topo_groups, group_id);
    int rc = sqlite3_prepare_v2(inst->md.db, "SELECT timestamp FROM media_public_files"
        " WHERE chat_id=? AND media_id=? AND block_id=? AND holder=? AND chunk=?", -1, &st, NULL);
    if (rc == SQLITE_OK) rc = sqlite3_bind_text(st, 1, channel, -1, SQLITE_STATIC);
    if (rc == SQLITE_OK) rc = sqlite3_bind_blob(st, 2, media_id, 16, SQLITE_STATIC);
    if (rc == SQLITE_OK) rc = sqlite3_bind_blob(st, 3, block_id, 16, SQLITE_STATIC);
    if (rc == SQLITE_OK) rc = sqlite3_bind_blob(st, 4, inst->my_ed25519_pubkey, 32, SQLITE_STATIC);
    if (rc == SQLITE_OK) rc = sqlite3_bind_int64(st, 5, chunk);
    if (rc == SQLITE_OK) {
        rc = sqlite3_step(st);
        if (rc == SQLITE_ROW) { hb.timestamp = sqlite3_column_int64(st, 0); rc = sqlite3_step(st); }
    }
    if (md_sql_finish(inst->md.db, st, rc, "read own announcement timestamp")) return;

    if (!inst->md.initialized || md_sql_begin(inst->md.db, "BEGIN IMMEDIATE")) return;
    struct media_pkt_sync_entry row;
    int changed = md_holder_own(&inst->md, group_id, media_id, block_id, chunk, hb.timestamp, status, &row);
    if (changed < 0 || md_sql_exec(inst->md.db, "COMMIT")) { md_sql_rollback(inst->md.db); return; }
    hb.subcmd = row.status ? MEDIA_SUBCMD_HAVE_BLOCK : MEDIA_SUBCMD_BLOCK_PROCESSING;
    hb.chunk = (uint32_t)md_read_le(&row.chunk, 4); hb.timestamp = (int64_t)md_read_le(&row.timestamp, 8);
    memcpy(&hb.version, &row.version, 8); memcpy(hb.signature, row.signature, 64);
    if (changed) md_repl_notify(&inst->md, group_id);
    md_send_key(inst, group_id, peer, (const uint8_t*)&hb, sizeof(hb), 1);
}

void media_delivery_send_have_block(struct UTUN_INSTANCE* inst, uint64_t group, const uint8_t peer[32],
    const uint8_t* media, const uint8_t* block, uint32_t chunk) {
    md_send_own_holder(inst, group, peer, media, block, chunk, 1);
}

void media_delivery_send_processing(struct UTUN_INSTANCE* inst, uint64_t group, const uint8_t peer[32],
    const uint8_t media[16], const uint8_t block[16], uint32_t chunk) {
    md_send_own_holder(inst, group, peer, media, block, chunk, 0);
}

void media_delivery_announce_media(struct UTUN_INSTANCE* inst, uint64_t group_id,
                                   const uint8_t* media_id, const uint8_t* block_ids,
                                   int num_blocks) {
    if (!inst || !media_id || !block_ids || num_blocks <= 0) {
        DEBUG_ERROR(DEBUG_CATEGORY_GENERAL, "%s: announce invalid args inst=%p media=%p blocks=%p n=%d",
                    MD_ID, (void*)inst, (void*)media_id, (void*)block_ids, num_blocks);
        return;
    }
    struct media_delivery_ctx* md = &inst->md;
    if (!md->initialized) return;

    // Вызов анонса сам по себе не подтверждает публикацию. Первый CHECK автора
    // и выдача проверяют один и тот же индекс и размер файла.
    md_seed_local(md, group_id);
    uint8_t supers[10][32]; int nsup = md_collect_supernodes(inst, group_id, supers);
    if (nsup == 0) {
        DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "%s: announce — no supernodes for group 0x%016llx",
                   MD_ID, (unsigned long long)group_id);
        return;
    }

    for (int s = 0; s < nsup; s++)
        for (int n = 0; n < num_blocks; n++)
            media_delivery_send_have_block(inst, group_id, supers[s], media_id,
                                           block_ids + (size_t)n * 16, (uint32_t)n);
    DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "%s: announce media=%02x%02x... blocks=%d supers=%d",
               MD_ID, media_id[0], media_id[1], num_blocks, nsup);
}

void media_delivery_announce_local_blocks(struct UTUN_INSTANCE* inst) {
    if (!inst) return;
    struct media_delivery_ctx* md = &inst->md;
    if (!md->initialized) { DEBUG_WARN(DEBUG_CATEGORY_GENERAL, "%s: announce_local_blocks — media_delivery not initialized", MD_ID); return; }
    if (db_async_can_write(inst->db_worker)) { media_delivery_refresh_roles(inst); md_local_submit(md); return; }
    sqlite3* db = inst->topo_sqlite_db;
    if (!db) { DEBUG_WARN(DEBUG_CATEGORY_GENERAL, "%s: announce_local_blocks — no DB", MD_ID); return; }

    media_delivery_refresh_roles(inst);

    sqlite3_stmt* st = NULL;
    int rc = sqlite3_prepare_v2(db, "SELECT id,media_id,block_id,chunk,chat_id FROM media_public_files WHERE holder=?", -1, &st, NULL);
    if (rc != SQLITE_OK) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "%s: announce_local_blocks prepare failed rc=%d: %s", MD_ID, rc, sqlite3_errmsg(db));
        return;
    }
    rc = sqlite3_bind_blob(st, 1, inst->my_ed25519_pubkey, 32, SQLITE_STATIC);

    uint64_t rows = 0, eligible = 0, skipped = 0;
    if (rc == SQLITE_OK) while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
        rows++;
        sqlite3_int64 row = sqlite3_column_int64(st, 0);
        int media_type = sqlite3_column_type(st, 1), block_type = sqlite3_column_type(st, 2);
        int chunk_type = sqlite3_column_type(st, 3), chat_type = sqlite3_column_type(st, 4);
        sqlite3_int64 chunk = sqlite3_column_int64(st, 3);
        int media_bytes = sqlite3_column_bytes(st, 1), block_bytes = sqlite3_column_bytes(st, 2);
        int chat_bytes = sqlite3_column_bytes(st, 4);
        const uint8_t* media = media_type == SQLITE_BLOB && media_bytes == 16 ? sqlite3_column_blob(st, 1) : NULL;
        const uint8_t* block = block_type == SQLITE_BLOB && block_bytes == 16 ? sqlite3_column_blob(st, 2) : NULL;
        const char* chat = chat_type == SQLITE_TEXT ? (const char*)sqlite3_column_text(st, 4) : NULL;
        int valid_chat = chat_bytes == 64 && chat_channel_valid(chat);
        uint64_t gid = valid_chat ? topo_groups_channel_slot(inst->topo_groups, chat) : 0;
        const char* invalid = !media ? "media_id" : !block ? "block_id"
            : chunk_type != SQLITE_INTEGER || chunk < 0 || chunk > UINT32_MAX ? "chunk" : !valid_chat ? "chat_id" : NULL;
        if (invalid) {
            skipped++;
            DEBUG_WARN(DEBUG_CATEGORY_MEDIA,
                       "%s: invalid local block row=%lld field=%s media_type=%d media_bytes=%d block_type=%d block_bytes=%d "
                       "chunk_type=%d chunk=%lld chat_type=%d chat_bytes=%d", MD_ID, (long long)row, invalid,
                       media_type, media_bytes, block_type, block_bytes, chunk_type, (long long)chunk, chat_type, chat_bytes);
            continue;
        }
        uint8_t media_id[16], block_id[16];
        memcpy(media_id, media, sizeof(media_id)); memcpy(block_id, block, sizeof(block_id));
        uint8_t supers[10][32]; int nsup = md_collect_supernodes(inst, gid, supers);
        for (int s = 0; s < nsup; s++)
            media_delivery_send_have_block(inst, gid, supers[s], media_id, block_id, (uint32_t)chunk);
        eligible++;
    }
    if (md_sql_finish(db, st, rc, "enumerate local blocks")) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "%s: local block scan incomplete rows=%llu eligible=%llu skipped=%llu",
                    MD_ID, (unsigned long long)rows, (unsigned long long)eligible, (unsigned long long)skipped);
        return;
    }
    DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "%s: local block scan complete rows=%llu eligible=%llu skipped=%llu",
               MD_ID, (unsigned long long)rows, (unsigned long long)eligible, (unsigned long long)skipped);
}
