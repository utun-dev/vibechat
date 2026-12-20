/* Runtime CHAT: допуск, PUSH/ACK личного журнала и callbacks после commit. */
#include "db_sync.h"
#include "chat_core_priv.h"
#include "chat_event.h"
#include "chat_log.h"
#include "member_sync.h"
#include "merkle_sync.h"
#include "../group/group_protocol.h"
#include "../ntp_time.h"
#include "../routing_layer/topo_group.h"
#include "../transport_layer/etcp_api.h"
#include "../transport_layer/etcp.h"
#include "../transport_layer/pkt_normalizer.h"
#include "../transport_layer/secure_channel.h"
#include "../utun_instance.h"
#include "../../lib/debug_config.h"
#include "../../lib/mem.h"
#include "../../lib/platform_compat.h"
#include <string.h>

enum { OWN_OFFLINE, OWN_CHECKING, OWN_CHECKED };
struct SI_PEER {
    uint8_t ed[32];
    uint8_t sound_on;
    uint8_t own; /* Состояние проверки за текущее подключение, повторный MEMBERS не запускает её заново. */
};
struct own_write {
    db_sync_own_write_fn run;
    void* arg;
    struct own_write* next;
};
struct DB_SYNC_INSTANCE {
    struct DB_SYNC* db_sync;
    uint64_t group_id, last_timestamp_ms, generation;
    char ns[65];
    uint8_t enabled;
    uint8_t own_syncing, own_checked; /* Запрет до первой сверки после JOIN и при каждом новом READY. */
    unsigned own_pending; /* Сколько подключённых пиров ещё не проверили личную цепочку. */
    unsigned own_write_count;
    struct own_write *own_write_first, *own_write_last; /* Команды ждут окончания проверки или отмены группы. */
    unsigned holds;
    struct SI_PEER* peers;
    int peer_count, peer_capacity;
    db_sync_insert_cb on_insert;
    void* on_insert_arg;
};
struct db_sync_done_cbk_entry {
    db_sync_done_fn fn;
    void* arg;
    uint8_t removed;
    struct db_sync_done_cbk_entry* next;
};
struct DB_SYNC {
    struct UTUN_INSTANCE* inst;
    sqlite3* db;
    uint8_t enabled, quiescing;
    uint64_t generation;
    struct DB_SYNC_INSTANCE** instances;
    int instance_count, instance_capacity;
    struct db_sync_done_cbk_entry* done_cbks;
    unsigned dispatch_depth;
};

static void db_release(struct DB_SYNC_INSTANCE* si) {
    if (--si->holds == 0 && !si->enabled) u_free(si);
}

static struct DB_SYNC_INSTANCE* db_instance_find(struct DB_SYNC* db, uint64_t group) {
    for (int i = 0; db && i < db->instance_count; i++)
        if (db->instances[i]->enabled && db->instances[i]->group_id == group) return db->instances[i];
    return NULL;
}
struct DB_SYNC_INSTANCE* db_sync_instance_find(struct UTUN_INSTANCE* inst, uint64_t group) {
    return db_instance_find(inst ? inst->db_sync : NULL, group);
}
struct DB_SYNC_INSTANCE* si_find(struct UTUN_INSTANCE* inst, const char* ch_id) {
    struct DB_SYNC* db = inst ? inst->db_sync : NULL;
    if (!db || !chat_channel_valid(ch_id)) return NULL;
    for (int i = 0; i < db->instance_count; i++) {
        struct DB_SYNC_INSTANCE* history = db->instances[i];
        if (history->enabled && !strcmp(history->ns, ch_id)) return history;
    }
    return NULL;
}

uint64_t db_sync_instance_group_id(struct DB_SYNC_INSTANCE* si) { return si ? si->group_id : 0; }
const char* db_sync_instance_channel(struct DB_SYNC_INSTANCE* si) { return si ? si->ns : ""; }
// Ищет пира в инстансе по полному Ed25519.
static struct SI_PEER* si_peer_find(struct DB_SYNC_INSTANCE* si, const uint8_t ed[32])
{
    for (int i = 0; i < si->peer_count; i++) {
        if (ed && !memcmp(si->peers[i].ed, ed, 32)) return &si->peers[i];
    }
    return NULL;
}

// Добавляет пира в инстанс (если уже существует — возвращает существующего)
static struct SI_PEER* si_peer_add(struct DB_SYNC_INSTANCE* si, const uint8_t ed[32])
{
    if (!ed) { DEBUG_ERROR(DEBUG_CATEGORY_CHAT_SYNC, "history missing peer Ed25519"); return NULL; }
    struct SI_PEER* p = si_peer_find(si, ed);
    if (p) return p;
    if (si->peer_count >= si->peer_capacity) {
        int nc = si->peer_capacity ? si->peer_capacity * 2 : 8;
        struct SI_PEER* np = u_realloc(si->peers, nc * sizeof(*si->peers));
        if (!np) { DEBUG_ERROR(DEBUG_CATEGORY_CHAT_SYNC, "history peer allocation failed group=%016llx", si->group_id); return NULL; }
        si->peers = np;
        si->peer_capacity = nc;
    }
    p = &si->peers[si->peer_count++];
    memset(p, 0, sizeof(*p));
    memcpy(p->ed, ed, sizeof(p->ed));
    p->sound_on = 1;
    return p;
}

int db_sync_scope_snapshot(struct DB_SYNC_INSTANCE* si, struct db_sync_scope* out) {
    if (!si || !si->enabled || !out) {
        DEBUG_ERROR(DEBUG_CATEGORY_CHAT_SYNC, "history scope snapshot requires live instance/output");
        return -1;
    }
    memset(out, 0, sizeof(*out));
    out->group_id = si->group_id;
    out->instance_id = si->generation;
    strcpy(out->channel, si->ns);
    return 0;
}

static uint64_t db_now_ms(struct DB_SYNC_INSTANCE* si) {
    int64_t us;
    if (si->db_sync->inst->ntp.synced) us = ntp_time_get_us(si->db_sync->inst);
    else { struct timeval tv; utun_gettimeofday(&tv, NULL); us = (int64_t)tv.tv_sec * 1000000LL + tv.tv_usec; }
    if (us < 0) { DEBUG_ERROR(DEBUG_CATEGORY_CHAT_SYNC, "history wall clock before epoch"); return 0; }
    return (uint64_t)us / 1000;
}
int db_sync_record_reserve(struct DB_SYNC_INSTANCE* si, struct db_sync_scope* scope, struct db_sync_record* record) {
    if (!record || db_sync_scope_snapshot(si, scope) < 0 || si->last_timestamp_ms >= INT64_MAX) {
        DEBUG_ERROR(DEBUG_CATEGORY_CHAT_SYNC, "history local reservation failed");
        return -1;
    }
    uint64_t now = db_now_ms(si);
    if (now <= si->last_timestamp_ms) now = si->last_timestamp_ms + 1;
    record->timestamp = si->last_timestamp_ms = now;
    return 0;
}

static void db_done_sweep(struct DB_SYNC* db) {
    if (db->dispatch_depth) return;
    struct db_sync_done_cbk_entry** link = &db->done_cbks;
    while (*link) {
        struct db_sync_done_cbk_entry* e = *link;
        if (e->removed) { *link = e->next; u_free(e); } else link = &e->next;
    }
}
int db_sync_add_done_cbk(struct UTUN_INSTANCE* inst, db_sync_done_fn fn, void* arg) {
    struct DB_SYNC* db = inst ? inst->db_sync : NULL;
    if (!db || !fn) { DEBUG_ERROR(DEBUG_CATEGORY_CHAT_SYNC, "history done subscription requires context/callback"); return -1; }
    for (struct db_sync_done_cbk_entry* current = db->done_cbks; current; current = current->next)
        if (!current->removed && current->fn == fn && current->arg == arg) return 0;
    struct db_sync_done_cbk_entry* e = u_calloc(1, sizeof(*e));
    if (!e) { DEBUG_ERROR(DEBUG_CATEGORY_CHAT_SYNC, "history done subscription allocation"); return -1; }
    e->fn = fn; e->arg = arg; e->next = db->done_cbks; db->done_cbks = e;
    return 0;
}
void db_sync_remove_done_cbk(struct UTUN_INSTANCE* inst, db_sync_done_fn fn, void* arg) {
    struct DB_SYNC* db = inst ? inst->db_sync : NULL;
    if (!db) return;
    for (struct db_sync_done_cbk_entry* e = db->done_cbks; e; e = e->next)
        if (!e->removed && e->fn == fn && e->arg == arg) { e->removed = 1; break; }
    db_done_sweep(db);
}
/* Сверка с одним пиром не завершает проверку другого. */
void db_sync_own_begin(struct UTUN_INSTANCE* inst, const char* channel, const uint8_t peer[32]) {
    struct DB_SYNC_INSTANCE* si = si_find(inst, channel);
    if (!si) return;
    struct SI_PEER* p = si_peer_add(si, peer);
    if (p && p->own != OWN_OFFLINE) return;
    si->own_syncing = 1;
    si->own_checked = 0;
    if (!p) return;
    p->own = OWN_CHECKING;
    si->own_pending++;
    DEBUG_DEBUG(DEBUG_CATEGORY_CHAT_SYNC, "own journal check started ch=%s peer=%s pending=%u",
        channel, sc_public_key_hex(peer, (char[65]){0}), si->own_pending);
}
int db_sync_own_defer(struct UTUN_INSTANCE* inst, const char* channel, db_sync_own_write_fn run, void* arg) {
    struct DB_SYNC_INSTANCE* si = si_find(inst, channel);
    if (!si || !si->own_syncing) return 0;
    if (!db_async_can_write(inst->db_worker)) {
        DEBUG_WARN(DEBUG_CATEGORY_CHAT_SYNC, "own journal not verified, synchronous write refused ch=%s", channel);
        return -1;
    }
    struct own_write* write = si->own_write_count < 64 ? u_calloc(1, sizeof(*write)) : NULL;
    if (!write) {
        DEBUG_WARN(DEBUG_CATEGORY_CHAT_SYNC, "own journal write queue unavailable ch=%s count=%u", channel, si->own_write_count);
        return -1;
    }
    write->run = run;
    write->arg = arg;
    if (si->own_write_last) si->own_write_last->next = write;
    else si->own_write_first = write;
    si->own_write_last = write;
    si->own_write_count++;
    DEBUG_DEBUG(DEBUG_CATEGORY_CHAT_SYNC, "unsigned CHAT action queued ch=%s count=%u", channel, si->own_write_count);
    return 1;
}
static void launch_own_writes(struct DB_SYNC_INSTANCE* si, int resume) {
    struct own_write* pending = si->own_write_first;
    if (pending) DEBUG_INFO(DEBUG_CATEGORY_CHAT_SYNC, "unsigned CHAT actions ch=%s count=%u resume=%d", si->ns, si->own_write_count, resume);
    si->own_write_first = si->own_write_last = NULL;
    si->own_write_count = 0;
    while (pending) {
        struct own_write* next = pending->next;
        pending->run(pending->arg, resume);
        u_free(pending);
        pending = next;
    }
}
/* Выдача номеров и подпись только теперь, по актуальной голове, в порядке поступления команд. */
void db_sync_own_decision(struct UTUN_INSTANCE* inst, const char* channel, int confirmed) {
    struct DB_SYNC_INSTANCE* si = si_find(inst, channel);
    if (!si || (confirmed && si->own_syncing)) return;
    si->holds++;
    if (confirmed) member_sync_audit_invitation(inst, channel, NULL);
    if (si->enabled) launch_own_writes(si, confirmed);
    db_release(si);
}
/* Публикуется только после COMMIT. При ожидании решения очередь остаётся неподписанной. */
void db_sync_own_finish(struct UTUN_INSTANCE* inst, const char* channel, const uint8_t peer[32], int status) {
    struct DB_SYNC_INSTANCE* si = si_find(inst, channel);
    struct SI_PEER* p = si ? si_peer_find(si, peer) : NULL;
    if (!p || p->own == OWN_OFFLINE || si->own_checked) return;
    if (p->own == OWN_CHECKING) {
        p->own = OWN_CHECKED;
        si->own_pending--;
    }
    DEBUG_DEBUG(DEBUG_CATEGORY_CHAT_SYNC, "own journal checked ch=%s peer=%s remaining=%u status=%d queued=%u",
        channel, sc_public_key_hex(peer, (char[65]){0}), si->own_pending, status, si->own_write_count);
    if (si->own_pending || status == SQLITE_BUSY_RECOVERY) return;
    si->own_syncing = 0;
    si->own_checked = 1;
    si->holds++;
    if (status != SQLITE_BUSY) db_sync_own_decision(inst, channel, status == SQLITE_OK);
    if (si->enabled) chat_event_post_access_changed(inst, si->ns);
    db_release(si);
}
void db_sync_own_peer_down(struct UTUN_INSTANCE* inst, const char* channel, const uint8_t peer[32]) {
    struct DB_SYNC_INSTANCE* si = si_find(inst, channel);
    struct SI_PEER* p = si ? si_peer_find(si, peer) : NULL;
    if (!p || p->own == OWN_OFFLINE) return;
    int interrupted = p->own == OWN_CHECKING;
    p->own = OWN_OFFLINE;
    if (!si->own_syncing) {
        for (int i = 0; i < si->peer_count; i++) if (si->peers[i].own == OWN_CHECKED) return;
        si->own_checked = 0;
        return;
    }
    if (interrupted) si->own_pending--;
    DEBUG_WARN(DEBUG_CATEGORY_CHAT_SYNC, "own journal check interrupted ch=%s peer=%s pending=%u queued=%u",
        channel, sc_public_key_hex(peer, (char[65]){0}), si->own_pending, si->own_write_count);
    if (si->own_pending) return;
    for (int i = 0; i < si->peer_count; i++) {
        if (si->peers[i].own != OWN_CHECKED) continue;
        struct ETCP_CONN* conn = instance_find_conn_by_ed(inst, si->peers[i].ed);
        if (!db_sync_journal_can_run(inst, channel, conn)) continue;
        /* Если последняя проверка оборвалась, перечитать актуальный статус с другим пиром.
         * При уже проверенной короткой копии дождаться изменения её головы. */
        if (interrupted) chat_log_peer_ready(inst, channel, si->peers[i].ed);
        return;
    }
    /* Нет источника для продолжения. Команды не подписываем. SQL-запрет восстановления
     * остаётся в БД, а в обычной группе сохраняется возможность работы без сети. */
    si->own_syncing = 0;
    launch_own_writes(si, 0);
}
int db_sync_own_syncing(struct UTUN_INSTANCE* inst, const char* channel) {
    struct DB_SYNC_INSTANCE* si = si_find(inst, channel);
    return si && si->own_syncing;
}
int db_sync_own_checked(struct UTUN_INSTANCE* inst, const char* channel) {
    struct DB_SYNC_INSTANCE* si = si_find(inst, channel);
    return si && si->own_checked;
}
void db_sync_journal_synchronized(struct UTUN_INSTANCE* inst, const char* channel, const uint8_t peer[32]) {
    struct DB_SYNC_INSTANCE* si = si_find(inst, channel);
    if (!si || si->db_sync->quiescing) return;
    struct DB_SYNC* db = si->db_sync;
    si->holds++;
    db->dispatch_depth++;
    for (struct db_sync_done_cbk_entry* e = db->done_cbks; e && si->enabled; e = e->next)
        if (!e->removed) e->fn(si, peer, e->arg);
    db->dispatch_depth--;
    db_done_sweep(db);
    db_release(si);
}

/* Текущий допуск CHAT и точный ключ ETCP обязательны даже при старом READY.
 * Настройки разрешены до готовности истории, но не через исключение MEMBERS/JOIN. */
static int db_peer_allowed(struct DB_SYNC_INSTANCE* si, struct ETCP_CONN* conn) {
    if (!si || !si->enabled || si->db_sync->quiescing) return 0;
    struct UTUN_INSTANCE* inst = si->db_sync->inst;
    return conn && conn->links_up && !conn->close_requested && topo_group_chat_connection_allowed(topo_groups_find(inst->topo_groups, si->group_id), conn);
}

int db_sync_journal_can_run(void* ctx, const char* ns, struct ETCP_CONN* conn) {
    struct DB_SYNC_INSTANCE* si = si_find(ctx, ns);
    if (!si || !db_peer_allowed(si, conn)) return 0;
    struct SI_PEER* p = si_peer_find(si, conn->peer_ed25519_pubkey);
    return !p || p->sound_on || !conn->peer_sleep_phase;
}

static int send_journal(struct DB_SYNC_INSTANCE* si, struct ETCP_CONN* conn, uint8_t type, const uint8_t* data, size_t len) {
    const uint8_t* key = topo_group_wire_id(topo_groups_find(conn->instance->topo_groups, si->group_id));
    if (!key || len > PKTNORM_MAX_DGRAM_SIZE - DB_SYNC_HEADER_SIZE) {
        DEBUG_WARN(DEBUG_CATEGORY_CHAT_SYNC, "journal send invalid group key or packet size ch=%s bytes=%zu", si->ns, len);
        return -1;
    }
    struct ll_entry* entry = ll_alloc_lldgram((uint16_t)(DB_SYNC_HEADER_SIZE + len));
    if (!entry) { DEBUG_ERROR(DEBUG_CATEGORY_CHAT_SYNC, "journal packet allocation"); return -1; }
    entry->dgram[0] = ETCP_ID_DB_SYNC;
    memcpy(entry->dgram + DB_SYNC_SCOPE_OFF, key, 32);
    entry->dgram[DB_SYNC_TYPE_OFF] = type;
    if (len) memcpy(entry->dgram + DB_SYNC_HEADER_SIZE, data, len);
    entry->len = (uint16_t)(DB_SYNC_HEADER_SIZE + len);
    int rc = etcp_send(conn, entry);
    if (rc) {
        queue_dgram_free(entry);
        queue_entry_free(entry);
        DEBUG_WARN(DEBUG_CATEGORY_CHAT_SYNC, "journal send failed ch=%s peer=%s rc=%d", si->ns,
            sc_public_key_hex(conn->peer_ed25519_pubkey, (char[65]){0}), rc);
    }
    return rc;
}

int db_sync_journal_send(struct UTUN_INSTANCE* inst,const char* channel,const uint8_t peer[32],uint8_t type,const uint8_t* data,size_t len) {
    struct DB_SYNC_INSTANCE* si=si_find(inst, channel);
    if(!si || (type != CHAT_LOG_PUSH && type != CHAT_LOG_ACK) || len>PKTNORM_MAX_DGRAM_SIZE-DB_SYNC_HEADER_SIZE) {
        DEBUG_WARN(DEBUG_CATEGORY_CHAT_SYNC,"CHAT journal send invalid context"); return -1;
    }
    struct ETCP_CONN* conn = instance_find_conn_by_ed(inst, peer);
    if (!db_sync_journal_can_run(inst, channel, conn)) return -1;
    return send_journal(si, conn, type, data, len);
}
void db_sync_project_committed(struct UTUN_INSTANCE* inst,const char* channel,const struct db_sync_record* r,int initial,int updated) {
    struct DB_SYNC_INSTANCE* si=si_find(inst, channel);
    if(!si || si->db_sync->quiescing) return;
    si->holds++;
    if (!memcmp(r->author_ed, inst->my_ed25519_pubkey, 32)) {
        if (si->last_timestamp_ms < r->timestamp) si->last_timestamp_ms = r->timestamp;
        if (si->last_timestamp_ms < r->revision.edited_at) si->last_timestamp_ms = r->revision.edited_at;
    }
    if (si->on_insert && si->on_insert != on_msg_inserted)
        si->on_insert(si, r->message_id, r->timestamp, r->data, r->size, r->author, r->author_ed, initial, updated, si->on_insert_arg);
    db_release(si);
}

int db_sync_journal_ack_write(sqlite3* db,const char* channel,const uint8_t self[32],const uint8_t message[32],uint64_t ver,const uint8_t peer[32]) {
    char hex[65];
    sc_public_key_hex(peer, hex);
    sqlite3_stmt* st = NULL;
    int rc = sqlite3_prepare_v2(db, "UPDATE chat_message_local AS l SET"
        " flags=flags | EXISTS(SELECT 1 FROM chat_messages m WHERE m.group_id=l.group_id AND m.message_id=l.message_id AND m.author_ed=?3),"
        " delivered_peers=delivered_peers+(instr(','||delivery_chain||',',','||?1||',')=0),"
        " delivery_chain=CASE WHEN instr(','||delivery_chain||',',','||?1||',')>0 THEN delivery_chain"
        " WHEN delivery_chain='' THEN ?1 ELSE delivery_chain||','||?1 END"
        " WHERE group_id=(SELECT ed25519_pubkey FROM channels WHERE channel_id=?5) AND message_id=?2"
        " AND EXISTS(SELECT 1 FROM chat_messages m WHERE m.group_id=l.group_id AND m.message_id=l.message_id AND m.author_seq=?4)",
        -1, &st, NULL);
    if (!rc) rc = sqlite3_bind_text(st, 1, hex, -1, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_blob(st, 2, message, 32, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_blob(st, 3, self, 32, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_int64(st, 4, (sqlite3_int64)ver);
    if (!rc) rc = sqlite3_bind_text(st, 5, channel, -1, SQLITE_STATIC);
    if (!rc) rc = sqlite3_step(st);
    int final = sqlite3_finalize(st);
    if (rc == SQLITE_DONE) rc = final;
    if (rc) DEBUG_ERROR(DEBUG_CATEGORY_CHAT_SYNC, "CHAT journal ACK ch=%s rc=%d: %s", channel, rc, sqlite3_errmsg(db));
    return rc;
}
static void db_sync_recv_cb(struct ETCP_CONN* conn, struct ll_entry* entry) {
    if (!entry) return;
    struct UTUN_INSTANCE* inst = conn ? conn->instance : NULL;
    if (!inst || !entry->dgram || entry->len < DB_SYNC_HEADER_SIZE || entry->len > PKTNORM_MAX_DGRAM_SIZE) {
        DEBUG_WARN(DEBUG_CATEGORY_CHAT_SYNC, "journal invalid frame bytes=%u", entry->len);
    } else {
        const uint8_t* key = entry->dgram + DB_SYNC_SCOPE_OFF;
        struct TOPO_GROUP* group = topo_groups_find_wire(inst->topo_groups, key);
        struct DB_SYNC_INSTANCE* si = group ? db_sync_instance_find(inst, group->group_id) : NULL;
        uint8_t type = entry->dgram[DB_SYNC_TYPE_OFF];
        if (si && (type == CHAT_LOG_PUSH || type == CHAT_LOG_ACK))
            chat_log_receive(conn, si->ns, type, entry->dgram + DB_SYNC_HEADER_SIZE, entry->len - DB_SYNC_HEADER_SIZE);
        else DEBUG_WARN(DEBUG_CATEGORY_CHAT_SYNC, "journal frame rejected type=%u group=%s bytes=%u",
            type, sc_public_key_hex(key, (char[65]){0}), entry->len);
    }
    queue_dgram_free(entry);
    queue_entry_free(entry);
}

int db_sync_init(struct UTUN_INSTANCE* inst) {
    if (!inst || inst->db_sync) { DEBUG_ERROR(DEBUG_CATEGORY_CHAT_SYNC, "history invalid init"); return -1; }
    struct DB_SYNC* db = u_calloc(1, sizeof(*db));
    if (!db) { DEBUG_ERROR(DEBUG_CATEGORY_CHAT_SYNC, "history allocation"); return -1; }
    db->inst = inst; db->db = inst->topo_sqlite_db; inst->db_sync = db;
    return inst->config->global.db_sync_enabled ? db_sync_enable(inst) : 0;
}
int db_sync_enable(struct UTUN_INSTANCE* inst) {
    struct DB_SYNC* db = inst ? inst->db_sync : NULL;
    if (!db || (!inst->topo_sqlite_db && !db_async_can_write(inst->db_worker))) {
        DEBUG_ERROR(DEBUG_CATEGORY_CHAT_SYNC, "history requires core SQLite owner"); return -1;
    }
    db->quiescing = 0;
    if (db->enabled) return 0;
    db->db = inst->topo_sqlite_db; db->enabled = 1;
    etcp_bind(inst, ETCP_ID_DB_SYNC, db_sync_recv_cb);
    DEBUG_INFO(DEBUG_CATEGORY_CHAT_SYNC, "history enabled on shared core SQLite");
    return 0;
}
int db_sync_instance_prepare(sqlite3* db, const char* channel, struct db_sync_bootstrap* out) {
    if (!db || !chat_channel_valid(channel) || !out) {
        DEBUG_ERROR(DEBUG_CATEGORY_CHAT_SYNC, "journal bootstrap invalid arguments");
        return SQLITE_MISUSE;
    }
    int type = group_protocol_type(db, channel);
    if (type != GROUP_PROTOCOL_CHAT) {
        DEBUG_WARN(DEBUG_CATEGORY_CHAT_SYNC, "journal bootstrap ch=%s type=%d", channel, type);
        return type < 0 ? SQLITE_ERROR : SQLITE_MISMATCH;
    }
    struct db_sync_bootstrap prepared = {0};
    strcpy(prepared.channel, channel);
    *out = prepared;
    return SQLITE_OK;
}

struct DB_SYNC_INSTANCE* db_sync_instance_activate(struct UTUN_INSTANCE* inst, const struct db_sync_bootstrap* prepared) {
    struct DB_SYNC* db = inst ? inst->db_sync : NULL;
    uint64_t group_id = db && prepared ? topo_groups_channel_slot(inst->topo_groups, prepared->channel) : 0;
    if (!db || !db->enabled || !prepared || !group_id) {
        DEBUG_ERROR(DEBUG_CATEGORY_CHAT_SYNC, "history activation requires committed snapshot/topology"); return NULL;
    }
    struct DB_SYNC_INSTANCE* si = db_instance_find(db, group_id);
    if (si) return si;
    if (db->instance_count == db->instance_capacity) {
        int cap = db->instance_capacity ? db->instance_capacity * 2 : 4;
        void* entries = u_realloc(db->instances, (size_t)cap * sizeof(*db->instances));
        if (!entries) { DEBUG_ERROR(DEBUG_CATEGORY_CHAT_SYNC, "history registry allocation"); return NULL; }
        db->instances = entries; db->instance_capacity = cap;
    }
    si = u_calloc(1, sizeof(*si));
    if (!si) { DEBUG_ERROR(DEBUG_CATEGORY_CHAT_SYNC, "history table allocation"); return NULL; }
    if (db->generation == UINT64_MAX) { u_free(si); DEBUG_ERROR(DEBUG_CATEGORY_CHAT_SYNC, "history generation exhausted"); return NULL; }
    si->db_sync = db; si->group_id = group_id; si->generation = ++db->generation; si->enabled = 1;
    si->own_syncing = prepared->wait_own;
    strcpy(si->ns, prepared->channel);
    db->instances[db->instance_count++] = si;
    DEBUG_INFO(DEBUG_CATEGORY_CHAT_SYNC, "CHAT journal attached ch=%s generation=%llu", si->ns, (unsigned long long)si->generation);
    return si;
}

void db_sync_instance_remove(struct DB_SYNC_INSTANCE* si) {
    if (!si || !si->enabled) return;
    struct DB_SYNC* db = si->db_sync;
    si->enabled = 0;
    merkle_sync_cancel_dataset_ns(db->inst, MT_DATA_CHAT_LOG, si->ns);
    for (int i = 0; i < db->instance_count; i++) if (db->instances[i] == si) {
        memmove(db->instances + i, db->instances + i + 1, (size_t)(db->instance_count - i - 1) * sizeof(*db->instances));
        db->instance_count--;
        break;
    }
    launch_own_writes(si, 0);
    u_free(si->peers);
    if (!si->holds) u_free(si);
}

void db_sync_destroy(struct UTUN_INSTANCE* inst) {
    struct DB_SYNC* db = inst ? inst->db_sync : NULL;
    if (!db) return;
    while (db->instance_count) db_sync_instance_remove(db->instances[db->instance_count - 1]);
    while (db->done_cbks) {
        struct db_sync_done_cbk_entry* e = db->done_cbks;
        db->done_cbks = e->next;
        u_free(e);
    }
    etcp_unbind(inst, ETCP_ID_DB_SYNC);
    inst->db_sync = NULL;
    u_free(db->instances);
    u_free(db);
}

void db_sync_quiesce(struct UTUN_INSTANCE* inst) {
    if (inst && inst->db_sync) inst->db_sync->quiescing = 1;
}

uint32_t db_sync_count(struct DB_SYNC_INSTANCE* si) {
    if (!si || !si->enabled) return 0;
    sqlite3* db = si->db_sync->db;
    sqlite3_stmt* stmt = NULL;
    int rc = sqlite3_prepare_v2(db, "SELECT count(*) FROM chat_messages WHERE group_id="
        "(SELECT ed25519_pubkey FROM channels WHERE channel_id=?1) AND hidden=0", -1, &stmt, NULL);
    if (!rc) rc = sqlite3_bind_text(stmt, 1, si->ns, -1, SQLITE_STATIC);
    if (!rc) rc = sqlite3_step(stmt);
    uint32_t count = rc == SQLITE_ROW ? (uint32_t)sqlite3_column_int64(stmt, 0) : 0;
    int final = sqlite3_finalize(stmt);
    if (rc != SQLITE_ROW || final) DEBUG_ERROR(DEBUG_CATEGORY_CHAT_SYNC, "journal count failed ch=%s rc=%d final=%d", si->ns, rc, final);
    return count;
}

void db_sync_set_insert_cb(struct DB_SYNC_INSTANCE* si, db_sync_insert_cb fn, void* arg) {
    if (si) { si->on_insert = fn; si->on_insert_arg = arg; }
}

int db_sync_read_root(struct DB_SYNC_INSTANCE* si, uint8_t root[32]) {
    if (!si || !si->enabled || !root) return -1;
    return merkle_sync_read_hash(si->db_sync->inst, MT_DATA_CHAT_LOG, si->ns, 0, 0, root);
}

void db_sync_peer_policy_changed(struct ETCP_CONN* conn) {
    if (conn) merkle_sync_recheck_peer(conn);
}

void db_sync_set_peer_sound(struct UTUN_INSTANCE* inst, uint64_t group, const uint8_t peer[32], int sound) {
    struct DB_SYNC_INSTANCE* si = db_sync_instance_find(inst, group);
    if (!db_peer_allowed(si, instance_find_conn_by_ed(inst, peer))) {
        DEBUG_WARN(DEBUG_CATEGORY_CHAT_SYNC, "history SOUND_SETTING denied group=%llu peer=%s: no current CHAT admission",
            (unsigned long long)group, sc_public_key_hex(peer, (char[65]){0})); return;
    }
    struct SI_PEER* p = si_peer_add(si, peer);
    if (!p) return;
    p->sound_on = !!sound;
    DEBUG_DEBUG(DEBUG_CATEGORY_CHAT_SYNC, "history SOUND_SETTING accepted group=%llu peer=%s sound=%u",
        (unsigned long long)group, sc_public_key_hex(peer, (char[65]){0}), p->sound_on);
    db_sync_peer_policy_changed(instance_find_conn_by_ed(inst, peer));
}
