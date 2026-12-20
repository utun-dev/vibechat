/* Сверка проверенных голов через Merkle; блоки передаются непрерывными ограниченными хвостами.
 * Непроверенные заявления головы живут только в staging текущего pull. */
#include "../../lib/chat_timing.h"
#include "chat_log_priv.h"
#include "../db_changes.h"

#include "chat_event.h"
#include "chat_recovery.h"
#include "../group/admin_log.h"
#include "../group/group_protocol.h"
#include "../routing_layer/topo_group.h"
#include "../transport_layer/etcp_connections.h"
#include "../transport_layer/etcp.h"
#include "../../lib/db_async.h"
#include <openssl/rand.h>
#include <limits.h>

/* Запросы Merkle: тип, ключ автора, далее числа BE и хеши. TAIL содержит несколько
 * диапазонов (автор, from, upto, anchor, hash) по порядку. Ответ — префикс их
 * конкатенации, только целые блоки. Границу задаёт запрошенный upto. Чем закончился
 * последний диапазон, определяем при следующей сверке с фактически принятой цепочкой.
 * Ответ начинается с того же типа. Объём/идентичность запроса хранятся в сессии Merkle. */
enum { CL_FETCH_TAIL = 1, CL_FETCH_PROOF, CL_FETCH_POSITION };
enum { CL_SUBJECT = 33, CL_PROOF_QUERY_SIZE = 106, CL_POSITION_QUERY_SIZE = 89 };
/* Диапазон TAIL начинается с Ed25519 автора. Смещения полей внутри диапазона. */
enum { JL_FROM = 32, JL_UPTO = 40, JL_ANCHOR = 48, JL_HASH = 56, CL_TAIL_RANGE_SIZE = 88 };
enum { JL_MAX_RANGES = (MT_DEPENDENCY_MAX - 1) / CL_TAIL_RANGE_SIZE };
struct jl_range {
    const uint8_t *author, *hash; /* Ссылки на зафиксированный запрос, только на время его обработки. */
    uint64_t from, upto, anchor;
};
typedef char jl_proof_fits_merkle[(MS_HEADER + 1 + 4 + 2 * MEMBER_LOG_WIRE_MAX <= MT_PAGE_SIZE) ? 1 : -1];
#define JL_STAGE_LIMIT (32u * 1024u * 1024u)
struct jl_pull {
    char group[65];
    uint8_t peer[32]; /* Адресат результата синхронного прохода после выхода из автомата Merkle. */
    uint8_t id[16]; /* Только ключ временных SQL-строк. */
    struct merkle_sync_dependency fetch;
    size_t staged_bytes; /* Тела, ключи, поля головы. */
    int own_checked; /* В текущем проходе собственный хвост уже обработан. */
    int own_status; /* Разрешение подписи в транзакции первой завершённой проверки. */
    int own_publish; /* Передать результат проверки только один раз за проход. */
    int review; /* После проверки контрольной точки нужен диалог о действиях или конфликте. */
};
static int eligible(void* ctx, const char* group, struct ETCP_CONN* conn) {
    struct UTUN_INSTANCE* inst = ctx;
    if (!inst || !inst->chat_content_started || inst->destroying) return 0;
    struct TOPO_GROUP* topology = inst->topo_groups ? topo_groups_find_channel(inst->topo_groups, group) : NULL;
    return group_protocol_current(inst, group) == GROUP_PROTOCOL_CHAT && topo_group_connection_ready(topology, conn) && conn && conn->initialized &&
           conn->links_up && !conn->close_requested && topo_group_chat_connection_allowed(topology, conn);
}
static int leaf(void* ctx, const char* group, uint8_t level, uint64_t prefix, EVP_MD_CTX* hash) {
    return level == MT_MAX_LEVEL ? cl_leaf(((struct UTUN_INSTANCE*)ctx)->topo_sqlite_db, group, prefix, hash) : -SQLITE_MISUSE;
}
static int jl_page_read(sqlite3* db, const char* group, uint8_t level, uint64_t prefix, int av, const merkle_key_t* after,
                        uint8_t* out, size_t* len, merkle_key_t* next, int* more) {
    sqlite3_stmt* st = NULL;
    size_t used = 0;
    *more = 0;
    memset(next, 0, sizeof(*next));
    merkle_key_t low = {{0}}, high;
    memset(high.bytes, 0xff, sizeof(high.bytes));
    cl_write64(low.bytes, prefix);
    cl_write64(high.bytes, prefix | ~merkle_sync_level_prefix(UINT64_MAX, level));
    const char* query = av ?
        "SELECT id,wire FROM chat_heads WHERE group_id=(SELECT ed25519_pubkey FROM channels WHERE channel_id=?1) AND id>?2 AND id<=?3 ORDER BY id" :
        "SELECT id,wire FROM chat_heads WHERE group_id=(SELECT ed25519_pubkey FROM channels WHERE channel_id=?1) AND id>=?2 AND id<=?3 ORDER BY id";
    int rc = sqlite3_prepare_v2(db, query, -1, &st, NULL);
    if (!rc) rc = sqlite3_bind_text(st, 1, group, -1, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_blob(st, 2, av ? after->bytes : low.bytes, 32, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_blob(st, 3, high.bytes, 32, SQLITE_STATIC);
    if (!rc)
        while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
            size_t n = (size_t)sqlite3_column_bytes(st, 1);
            if (n != CL_HEAD_SIZE) {
                rc = SQLITE_CORRUPT;
                break;
            }
            if (n + 2 > *len - used) {
                *more = 1;
                rc = used ? SQLITE_DONE : SQLITE_TOOBIG;
                break;
            }
            out[used++] = (uint8_t)(n >> 8);
            out[used++] = (uint8_t)n;
            memcpy(out + used, sqlite3_column_blob(st, 1), n);
            used += n;
            memcpy(next->bytes, sqlite3_column_blob(st, 0), 32);
        }
    int code = cl_finish(db, st, rc, "head page");
    if (!code) *len = used;
    return code;
}
static int page(void* ctx, const char* group, uint64_t prefix, int av, const merkle_key_t* after, uint8_t* out, size_t* len, merkle_key_t* next,
                int* more) {
    return jl_page_read(((struct UTUN_INSTANCE*)ctx)->topo_sqlite_db, group, MT_MAX_LEVEL, prefix, av, after, out, len, next, more);
}
static int jl_read_request(sqlite3* db, struct merkle_sync_sql_request* r) {
    r->length = r->capacity;
    return jl_page_read(db, r->ns, MT_MAX_LEVEL - r->range_levels, r->prefix, r->after_valid, &r->after, r->data, &r->length, &r->next, &r->more);
}
static int jl_get_range(void* ctx, struct merkle_sync_sql_request* r) {
    return jl_read_request(((struct UTUN_INSTANCE*)ctx)->topo_sqlite_db, r);
}
int cl_stage_tables(sqlite3* db) {
    int code = cl_exec(db, "CREATE TEMP TABLE IF NOT EXISTS chat_head_stage(pull BLOB,own INTEGER,id BLOB,wire BLOB,same INTEGER NOT NULL DEFAULT 0,"
                           "different INTEGER NOT NULL DEFAULT 0,"
                           "PRIMARY KEY(pull,own DESC,id)) WITHOUT ROWID;"
                           "CREATE INDEX IF NOT EXISTS temp.chat_stage_author ON chat_head_stage(pull,substr(wire,2,32))");
    return code;
}
static int jl_begin_write(sqlite3* db, const char* group, void** out) {
    *out = NULL;
    struct jl_pull* p = u_calloc(1, sizeof(*p));
    if (!p) return cl_error(db, "pull allocation", SQLITE_NOMEM);
    if (!chat_channel_valid(group) || RAND_bytes(p->id, 16) != 1) {
        u_free(p);
        return cl_error(db, "pull token", SQLITE_ERROR);
    }
    strcpy(p->group, group);
    int code = cl_stage_tables(db);
    if (code) {
        u_free(p);
        return code;
    }
    *out = p;
    return 0;
}
static int begin(void* ctx, const char* group, const uint8_t peer[32], uint64_t round, void** out) {
    (void)round;
    int code = jl_begin_write(((struct UTUN_INSTANCE*)ctx)->topo_sqlite_db, group, out);
    if (!code) memcpy(((struct jl_pull*)*out)->peer, peer, 32);
    return code;
}
static int jl_bad_page(sqlite3* db, const char* group, const char* reason, const uint8_t* author) {
    db_changes_warn(db, NULL, group, "Chat journal page", reason, author, NULL, NULL);
    return cl_error(db, reason, SQLITE_MISMATCH);
}
static int jl_stage_write(sqlite3* db, struct jl_pull* p, uint8_t level, uint64_t prefix, int av, const merkle_key_t* after, const merkle_key_t* next, int more,
                          const uint8_t* data, size_t len, int* result) {
    *result = MT_ERR_DATA;
    uint8_t previous[32] = {0};
    if (av) memcpy(previous, after->bytes, 32);
    size_t off = 0, staged = p->staged_bytes;
    unsigned count = 0;
    while (off < len) {
        if (len - off < 2) return jl_bad_page(db, p->group, "invalid head length", NULL);
        size_t n = (size_t)data[off] * 256 + data[off + 1];
        off += 2;
        uint8_t key[32];
        if (n > len - off || cl_inventory_key(data + off, n, key) || merkle_sync_level_prefix(cl_read64(key), level) != prefix ||
            ((count || av) && memcmp(key, previous, 32) <= 0))
            return jl_bad_page(db, p->group, "invalid head or page position", NULL);
        size_t charge = n + sizeof(p->id) + sizeof(key) + 2 * sizeof(uint64_t) + 1;
        if (charge > JL_STAGE_LIMIT - staged) {
            DEBUG_WARN(DEBUG_CATEGORY_CHAT_SYNC, "journal staging limit ch=%s bytes=%zu next=%zu max=%u",
                p->group, staged, charge, JL_STAGE_LIMIT);
            *result = MT_ERR_LIMIT;
            return -SQLITE_TOOBIG;
        }
        if (n == CL_HEAD_SIZE) {
            const uint8_t* head = data + off;
            const uint8_t zero[64] = {0};
            const uint8_t* hashes = head + CL_HEAD_FAULT_HASHES;
            uint64_t seq = cl_read64(head + CL_HEAD_SEQ), fault = cl_read64(head + CL_HEAD_FAULT);
            int kind = head[CL_HEAD_FAULT_KIND];
            if (!memcmp(head + 1, zero, 32) || seq > INT64_MAX || fault > INT64_MAX ||
                (fault && (seq >= fault || memcmp(hashes, hashes + 32, 32) >= 0 ||
                    (kind != ADMIN_LOG_PROOF_TIME && (kind != ADMIN_LOG_PROOF_FORK || seq != fault - 1)))) ||
                (!fault && (kind || memcmp(hashes, zero, 64))) || (!seq && memcmp(head + CL_HEAD_HASH, zero, 32))) {
                DEBUG_WARN(DEBUG_CATEGORY_CHAT_SYNC, "journal invalid head ch=%s member=%s seq=%llu fault=%llu",
                    p->group, sc_public_key_hex(head + 1, (char[65]){0}), (unsigned long long)seq, (unsigned long long)fault);
                return jl_bad_page(db, p->group, "inconsistent head or fork fields", head + 1);
            }
        }
        sqlite3_stmt* st = NULL;
        int rc = sqlite3_prepare_v2(db, "INSERT INTO chat_head_stage(pull,id,wire,own)"
            " VALUES(?1,?2,?3,COALESCE(substr(?3,2,32)=(SELECT ed25519_pubkey FROM local_identity WHERE id=1),0)) ON CONFLICT DO NOTHING",
            -1, &st, NULL);
        if (!rc) rc = sqlite3_bind_blob(st, 1, p->id, 16, SQLITE_STATIC);
        if (!rc) rc = sqlite3_bind_blob(st, 2, key, 32, SQLITE_STATIC);
        if (!rc) rc = sqlite3_bind_blob(st, 3, data + off, (int)n, SQLITE_STATIC);
        if (!rc) rc = sqlite3_step(st);
        int code = cl_finish(db, st, rc, "stage head");
        if (code) { *result = MT_ERR_IO; return code; }
        if (sqlite3_changes(db)) staged += charge;
        memcpy(previous, key, 32);
        off += n;
        count++;
    }
    if (memcmp(previous, next->bytes, 32) || (!count && more)) return jl_bad_page(db, p->group, "invalid head page cursor", NULL);
    p->staged_bytes = staged;
    *result = MT_OK; return 0;
}
static int jl_stage_request(sqlite3* db, struct merkle_sync_sql_request* r) {
    return jl_stage_write(db, r->pull, MT_MAX_LEVEL - r->range_levels, r->prefix, r->after_valid, &r->after, &r->next,
                          r->more, r->data, r->length, &r->result);
}
static int stage(void* ctx, struct merkle_sync_sql_request* r) {
    sqlite3* db = ((struct UTUN_INSTANCE*)ctx)->topo_sqlite_db;
    if (cl_exec(db, "BEGIN IMMEDIATE")) return MT_ERR_IO;
    int code = jl_stage_request(db, r);
    int result = r->result;
    if (!code) {
        code = cl_exec(db, "COMMIT");
        if (code) result = MT_ERR_IO;
    }
    if (code && !sqlite3_get_autocommit(db) && cl_exec(db, "ROLLBACK")) return MT_ERR_IO;
    return result;
}
static uint8_t* jl_fetch(struct jl_pull* p, uint8_t kind, size_t size, const uint8_t subject[32]) {
    p->fetch.length = size;
    p->fetch.data[0] = kind;
    memcpy(p->fetch.data + 1, subject, 32);
    return p->fetch.data + CL_SUBJECT;
}
static int jl_commit_write(sqlite3* db, struct jl_pull* p) {
    int checked = p->own_checked;
    p->own_publish = p->review = 0;
    p->fetch.length = 0;
    sqlite3_stmt* st = NULL;
    /* Совпадающие головы (включая proof) уже проверены при записи. После каждого ответа
     * повторно учитываем текущий индекс, в том числе блоки, доставленные по другому пути. */
    int rc = sqlite3_prepare_v2(db, "SELECT s.wire,s.same,s.different,s.own FROM chat_head_stage s WHERE s.pull=?1"
        " AND NOT EXISTS(SELECT 1 FROM chat_heads h WHERE h.group_id=(SELECT ed25519_pubkey FROM channels WHERE channel_id=?2)"
        " AND h.id=s.id AND h.wire=s.wire) ORDER BY s.own DESC,s.id", -1, &st, NULL);
    if (!rc) rc = sqlite3_bind_blob(st, 1, p->id, 16, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_text(st, 2, p->group, -1, SQLITE_STATIC);
    if (!rc)
        while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
            int own = sqlite3_column_int(st, 3);
            if (!own) p->own_checked = 1;
            const uint8_t* w = sqlite3_column_blob(st, 0);
            if (!w || sqlite3_column_bytes(st, 0) != CL_HEAD_SIZE) { rc = SQLITE_CORRUPT; break; }
            const uint8_t* member = w + 1;
            uint64_t seq = cl_read64(w + CL_HEAD_SEQ), fault = cl_read64(w + CL_HEAD_FAULT), ours = 0;
            struct member_log_head head;
            int code = member_log_valid_head(db, p->group, member, &head, &ours);
            if (code) {
                rc = -code;
                break;
            }
            int fetch_proof = fault && (!ours || fault < ours);
            int kind = w[CL_HEAD_FAULT_KIND];
            if (fault && fault == ours) {
                uint8_t local[64];
                int local_kind;
                if (member_log_fault_info(db, p->group, member, &ours, local, &local_kind) != 1) {
                    rc = SQLITE_CORRUPT;
                    break;
                }
                const uint8_t* remote = w + CL_HEAD_FAULT_HASHES;
                if (kind != local_kind) fetch_proof = kind == ADMIN_LOG_PROOF_TIME;
                else if (kind == ADMIN_LOG_PROOF_TIME) fetch_proof = memcmp(remote, local, 64) < 0;
                else {
                    /* Первый удалённый хеш, который ещё может войти в локальную пару. */
                    const uint8_t* candidate = !memcmp(remote, local, 32) ? remote + 32 : remote;
                    fetch_proof = memcmp(candidate, local + 32, 32) < 0;
                }
            }
            if (fetch_proof && kind == ADMIN_LOG_PROOF_FORK) {
                int parent = member_log_checkpoint(db, p->group, member, fault - 1, w + CL_HEAD_HASH);
                if (parent < 0) { rc = -parent; break; }
                fetch_proof = parent; /* Сначала сверяется подписанный префикс до общего родителя. */
            }
            if (fetch_proof) {
                if (p->fetch.length) break;
                uint8_t* args = jl_fetch(p, CL_FETCH_PROOF, CL_PROOF_QUERY_SIZE, member);
                cl_write64(args, fault);
                memcpy(args + 8, w + CL_HEAD_FAULT_HASHES, 64);
                args[72] = (uint8_t)kind;
                break;
            }
            /* При компрометации сравниваем только разрешённый префикс. Другой узел также получит proof через обратный проход. */
            uint64_t upto = ours && seq >= ours ? ours - 1 : seq;
            int checkpoint = seq == upto ? member_log_checkpoint(db, p->group, member, seq, w + CL_HEAD_HASH) : head.seq >= upto;
            if (checkpoint < 0) {
                rc = -checkpoint;
                break;
            }
            if (!checkpoint && upto) {
                uint64_t same = (uint64_t)sqlite3_column_int64(st, 1);
                uint64_t different = (uint64_t)sqlite3_column_int64(st, 2);
                if (!different || different > upto || different > head.seq) {
                    same = 0;
                    different = head.seq >= upto ? upto : 0;
                }
                if (different) {
                    if (p->fetch.length) break;
                    uint8_t* args = jl_fetch(p, CL_FETCH_POSITION, CL_POSITION_QUERY_SIZE, member);
                    cl_write64(args, different);
                    cl_write64(args + 8, same);
                    cl_write64(args + 16, seq);
                    memcpy(args + 24, w + CL_HEAD_HASH, 32);
                    break;
                }
                if (!p->fetch.length) {
                    p->fetch.data[0] = CL_FETCH_TAIL;
                    p->fetch.length = 1;
                }
                uint8_t* range = p->fetch.data + p->fetch.length;
                memcpy(range, member, 32);
                cl_write64(range + JL_FROM, head.seq + 1);
                cl_write64(range + JL_UPTO, upto);
                cl_write64(range + JL_ANCHOR, seq);
                memcpy(range + JL_HASH, w + CL_HEAD_HASH, 32);
                p->fetch.length += CL_TAIL_RANGE_SIZE;
                /* Локальную цепочку нужно проверить до разрешения собственной записи. */
                if (own || sizeof(p->fetch.data) - p->fetch.length < CL_TAIL_RANGE_SIZE) break;
            }
        }
    if (rc == SQLITE_DONE) p->own_checked = 1;
    if (p->fetch.length && rc == SQLITE_ROW) rc = SQLITE_DONE;
    int code = cl_finish(db, st, rc, "verify advertised heads");
    if (code || checked || !p->own_checked) return code;
    p->review = chat_recovery_checked(db, p->group, &p->own_status);
    if (p->review < 0) return p->review;
    p->own_publish = 1;
    return 0;
}
static void publish_pull(void* ctx, void* data) {
    struct jl_pull* p = data;
    if (p->review) chat_recovery_publish(ctx);
    if (p->own_publish) db_sync_own_finish(ctx, p->group, p->peer, p->own_status);
}
static int commit(void* ctx, void* p) {
    struct UTUN_INSTANCE* inst = ctx;
    sqlite3* db = inst->topo_sqlite_db;
    int code = cl_exec(db, "BEGIN IMMEDIATE");
    if (!code) code = jl_commit_write(db, p);
    if (!code) code = cl_exec(db, "COMMIT");
    if (code && !sqlite3_get_autocommit(db)) cl_exec(db, "ROLLBACK");
    return code ? MT_ERR_DATA : ((struct jl_pull*)p)->fetch.length ? MT_APPLY_PENDING : MT_OK;
}
static const struct merkle_sync_dependency* jl_dependency(const void* pull) {
    return &((const struct jl_pull*)pull)->fetch;
}
static int jl_abort_write(sqlite3* db, struct jl_pull* p) {
    sqlite3_stmt* st = NULL;
    int rc = sqlite3_prepare_v2(db, "DELETE FROM chat_head_stage WHERE pull=?", -1, &st, NULL);
    if (!rc) rc = sqlite3_bind_blob(st, 1, p->id, 16, SQLITE_STATIC);
    if (!rc) rc = sqlite3_step(st);
    return cl_finish(db, st, rc, "abort head pull");
}
static void abort_pull(void* ctx, void* p) {
    jl_abort_write(((struct UTUN_INSTANCE*)ctx)->topo_sqlite_db, p);
    u_free(p);
}
static void result(void* ctx, const char* group, const uint8_t peer[32], int status) {
    CHAT_PROFILE(DEBUG_CATEGORY_CHAT_SYNC, "synced ch=%s peer=%.8s rc=%d", group, sc_public_key_hex(peer, (char[65]){0}), status);
    if (status == MT_OK) {
        DEBUG_DEBUG(DEBUG_CATEGORY_CHAT_SYNC, "CHAT journal synchronized ch=%s peer=%s", group, sc_public_key_hex(peer, (char[65]){0}));
        cl_effects_start(ctx, group);
        db_sync_journal_synchronized(ctx, group, peer);
    } else {
        DEBUG_WARN(DEBUG_CATEGORY_CHAT_SYNC, "CHAT journal sync failed ch=%s peer=%s result=%d", group, sc_public_key_hex(peer, (char[65]){0}), status);
        /* Отзыв допуска или переход в сон могут остановить Merkle раньше DOWN. */
        struct ETCP_CONN* conn = instance_find_conn_by_ed(ctx, peer);
        if (!eligible(ctx, group, conn) || !db_sync_journal_can_run(ctx, group, conn)) db_sync_own_peer_down(ctx, group, peer);
    }
}
struct jl_sql_scope {
    uint64_t generation;
};
static int jl_dependency_sql(sqlite3* db, struct merkle_sync_sql_request* r);
static int jl_dependency_work(void* ctx, struct merkle_sync_sql_request* r);
static void jl_dependency_committed(void* ctx, const struct merkle_sync_sql_request* r);
static int jl_sql_snapshot(void* ctx, const char* group, void** out) {
    struct UTUN_INSTANCE* inst = ctx;
    *out = NULL;
    if (!inst->chat_content_started || group_protocol_current(inst, group) != GROUP_PROTOCOL_CHAT) return -1;
    struct jl_sql_scope* s = u_calloc(1, sizeof(*s));
    if (!s) {
        DEBUG_ERROR(DEBUG_CATEGORY_CHAT_SYNC, "journal snapshot allocation");
        return -1;
    }
    s->generation = chat_core_generation(inst);
    *out = s;
    return 0;
}
static int jl_sql_work(sqlite3* db, void* data, struct merkle_sync_sql_request* r) {
    (void)data;
    int code = 0;
    switch (r->action) {
    case MT_SQL_PAGE:
        code = jl_read_request(db, r);
        break;
    case MT_SQL_BEGIN_PULL:
        code = jl_begin_write(db, r->ns, &r->pull);
        break;
    case MT_SQL_STAGE_PAGE:
        code = jl_stage_request(db, r);
        return code < 0 ? -code : code;
    case MT_SQL_COMMIT_PULL:
        code = jl_commit_write(db, r->pull);
        break;
    case MT_SQL_ABORT_PULL:
        code = jl_abort_write(db, r->pull);
        break;
    case MT_SQL_FINISH:
        break;
    case MT_SQL_SERVE_DEPENDENCY:
    case MT_SQL_APPLY_DEPENDENCY:
        return jl_dependency_sql(db, r);
    default:
        code = cl_error(db, "unknown journal SQL action", SQLITE_MISUSE);
        break;
    }
    if (code && (r->action == MT_SQL_PAGE || r->action == MT_SQL_BEGIN_PULL)) r->result = MT_ERR_IO;
    else r->result = code ? MT_ERR_DATA : r->action == MT_SQL_COMMIT_PULL && ((struct jl_pull*)r->pull)->fetch.length ? MT_APPLY_PENDING : MT_OK;
    return code < 0 ? -code : code;
}
static void jl_sql_publish(void* ctx, void* data, struct merkle_sync_sql_request* r) {
    struct jl_sql_scope* scope = data;
    struct UTUN_INSTANCE* inst = ctx;
    if (!inst->chat_content_started || inst->destroying || chat_core_generation(inst) != scope->generation) return;
    if (r->action == MT_SQL_COMMIT_PULL) {
        struct jl_pull* pull = r->pull;
        if (r->detached) pull->own_publish = 0;
        memcpy(pull->peer, r->peer, 32);
        publish_pull(inst, pull);
    }
    if (r->action == MT_SQL_APPLY_DEPENDENCY) jl_dependency_committed(ctx, r);
}
static void free_data(void* data) {
    u_free(data);
}
static const struct merkle_sync_sql_ops sql_ops = {
    .snapshot = jl_sql_snapshot, .work = jl_sql_work, .publish = jl_sql_publish, .free = free_data, .pull_free = free_data};
static const struct merkle_sync_data_ops ops = {.group_scoped = 1, .update_bucket_hash = leaf,
                                                .get_page = page,
                                                .validate_peer = eligible,
                                                .can_run = db_sync_journal_can_run,
                                                .on_result = result,
                                                .begin_pull = begin,
                                                /* 10 старших бит дают 1024 диапазона сводок. */
                                                .get_range = jl_get_range, .range_level = 2,
                                                .stage_page_request = stage,
                                                .commit_pull = commit,
                                                .publish_pull = publish_pull,
                                                .abort_pull = abort_pull,
                                                .dependency = jl_dependency,
                                                .dependency_work = jl_dependency_work,
                                                .dependency_committed = jl_dependency_committed,
                                                .sql = &sql_ops};

/* Каждый сетевой SQL job содержит только скопированный вход; runtime проверяется до dispatch и после commit. */
struct net_job {
    struct UTUN_INSTANCE* inst;
    uint64_t generation;
    uint8_t self_ed[32];
    uint8_t peer[32];
    uint64_t peer_node;
    char group[65];
    uint8_t type, reply;
    size_t size, output_size;
    int changes, gap;
    uint8_t input[MEMBER_LOG_WIRE_MAX], output[MEMBER_LOG_WIRE_MAX];
};
static int net_guard(void* data) {
    struct net_job* j = data;
    return chat_core_generation(j->inst) == j->generation && eligible(j->inst, j->group, instance_find_conn_by_ed(j->inst, j->peer));
}
static int accept_live(sqlite3* db, struct net_job* j) {
    int code = 0;
    code = cl_accept(db, j->group, j->input, j->size, 0, &j->changes);
    if (code == MEMBER_LOG_DEFERRED || code == CL_DIVERGED) {
        j->gap = 1;
        code = 0;
    }
    if (!code && !j->gap && j->size > MEMBER_LOG_HEADER_SIZE + 64 && j->input[MEMBER_LOG_HEADER_SIZE] != CL_FEEDBACK &&
        j->input[MEMBER_LOG_HEADER_SIZE] != MEMBER_LOG_INVITATION) {
        uint64_t seq = cl_read64(j->input + MEMBER_LOG_SEQUENCE_OFFSET);
        int visible = chat_log_effect_current(db, j->group, j->input + MEMBER_LOG_SCOPE_OFFSET, seq);
        if (visible < 0) return -visible;
        if (visible) {
            memcpy(j->output, j->input + MEMBER_LOG_SCOPE_OFFSET, 32);
            cl_write64(j->output + 32, seq);
            j->output_size = 40;
            j->reply = CHAT_LOG_ACK;
        }
    }
    return code < 0 ? -code : code;
}
static int staged_author(sqlite3* db, const uint8_t id[16], const uint8_t member[32]) {
    sqlite3_stmt* st = NULL;
    int rc = sqlite3_prepare_v2(db, "SELECT 1 FROM chat_head_stage WHERE pull=? AND substr(wire,2,32)=? AND substr(wire,1,1)=x'01'", -1, &st, NULL);
    if (!rc) rc = sqlite3_bind_blob(st, 1, id, 16, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_blob(st, 2, member, 32, SQLITE_STATIC);
    if (!rc) rc = sqlite3_step(st);
    int found = rc == SQLITE_ROW;
    int final = sqlite3_finalize(st);
    return (rc == SQLITE_ROW || rc == SQLITE_DONE) && !final ? found : cl_error(db, "tail stage cursor", rc);
}
static int jl_stale(struct merkle_sync_sql_request* r, const char* reason) {
    DEBUG_INFO(DEBUG_CATEGORY_CHAT_SYNC, "journal dependency changed ch=%s kind=%u: %s", r->ns, r->fetch.data[0], reason);
    r->result = MT_ERR_STALE;
    return SQLITE_ABORT;
}
static int check_source_head(sqlite3* db, struct merkle_sync_sql_request* r, const uint8_t author[32], uint64_t anchor, const uint8_t hash[32]) {
    struct member_log_head head;
    int code = member_log_valid_head(db, r->ns, author, &head, NULL);
    if (code) return -code;
    if (anchor > head.seq) return jl_stale(r, "anchor exceeds current prefix");
    int matches = member_log_checkpoint(db, r->ns, author, anchor, hash);
    if (matches < 0) return -matches;
    if (!matches) return jl_stale(r, "anchor hash changed");
    return SQLITE_OK;
}
static int jl_serve_tail(sqlite3* db, struct merkle_sync_sql_request* r, const struct jl_range* ranges, size_t count) {
    size_t off = 1;
    for (size_t i = 0; i < count; i++) {
        const struct jl_range* range = &ranges[i];
        int rc = check_source_head(db, r, range->author, range->anchor, range->hash);
        if (rc) return rc;
        for (uint64_t seq = range->from; seq <= range->upto; seq++) {
            uint8_t wire[MEMBER_LOG_WIRE_MAX];
            size_t n = sizeof(wire);
            if (member_log_get(db, r->ns, range->author, seq, wire, &n) != 1)
                return -cl_error(db, "tail source missing block", SQLITE_CORRUPT);
            if (n + 2 > r->capacity - off) {
                if (off == 1) return -cl_error(db, "tail page cannot advance", SQLITE_TOOBIG);
                r->length = off;
                return SQLITE_OK;
            }
            r->data[off++] = (uint8_t)(n >> 8);
            r->data[off++] = (uint8_t)n;
            memcpy(r->data + off, wire, n);
            off += n;
        }
    }
    r->length = off;
    return SQLITE_OK;
}
static int fork_bounds(sqlite3* db, const struct jl_pull* pull, const uint8_t author[32], uint64_t same, uint64_t different) {
    sqlite3_stmt* st = NULL;
    int rc = sqlite3_prepare_v2(db, "UPDATE chat_head_stage SET same=?3,different=?4"
                                " WHERE pull=?1 AND substr(wire,2,32)=?2 AND substr(wire,1,1)=x'01'", -1, &st, NULL);
    if (!rc) rc = sqlite3_bind_blob(st, 1, pull->id, 16, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_blob(st, 2, author, 32, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_int64(st, 3, (sqlite3_int64)same);
    if (!rc) rc = sqlite3_bind_int64(st, 4, (sqlite3_int64)different);
    if (!rc) rc = sqlite3_step(st);
    return -cl_finish(db, st, rc, "fork bounds");
}
static int jl_apply_range(sqlite3* db, struct merkle_sync_sql_request* r, const struct jl_range* range, size_t* cursor) {
    struct jl_pull* pull = r->pull;
    const uint8_t* author = range->author;
    size_t start = *cursor, end = start;
    uint64_t from = range->from;
    int known = staged_author(db, pull->id, author);
    if (known <= 0) return known < 0 ? -known : -cl_error(db, "tail author was not staged", SQLITE_MISMATCH);
    if (r->length - start < 2 + MEMBER_LOG_WIRE_MIN) return -jl_bad_page(db, r->ns, "empty tail response", author);
    /* Проверяем блоки одного автора до записи и до перехода к поиску развилки. */
    for (uint64_t seq = from; end < r->length && seq <= range->upto; seq++) {
        if (r->length - end < 2) return -jl_bad_page(db, r->ns, "invalid tail item length", author);
        size_t n = (size_t)r->data[end] * 256 + r->data[end + 1];
        end += 2;
        const uint8_t* wire = r->data + end;
        if (n < MEMBER_LOG_WIRE_MIN || n > MEMBER_LOG_WIRE_MAX || n > r->length - end ||
            cl_read64(wire + MEMBER_LOG_SEQUENCE_OFFSET) != seq || memcmp(wire + MEMBER_LOG_MEMBER_OFFSET, author, 32))
            return -jl_bad_page(db, r->ns, "tail outside requested author or sequence range", author);
        if (seq == range->anchor) {
            struct member_log_record block;
            if (member_log_decode_group(db, r->ns, wire, n, author, &block)) return -cl_error(db, "tail anchor validation", SQLITE_AUTH);
            if (memcmp(block.hash, range->hash, 32)) {
                db_changes_warn_hash(db, NULL, r->ns, "Chat tail", "anchor hash mismatch", author, block.signature, range->hash, block.hash);
                return -cl_error(db, "tail response anchor hash", SQLITE_AUTH);
            }
        }
        end += n;
    }
    *cursor = end;
    struct member_log_record first;
    size_t first_size = (size_t)r->data[start] * 256 + r->data[start + 1];
    if (member_log_decode_group(db, r->ns, r->data + start + 2, first_size, author, &first)) return -jl_bad_page(db, r->ns, "tail start signature", author);
    int parent = member_log_checkpoint(db, r->ns, author, from - 1, first.previous);
    if (parent < 0) return -parent;
    if (!parent) {
        struct member_log_head head;
        int rc = member_log_valid_head(db, r->ns, author, &head, NULL);
        if (rc) return -rc;
        if (from - 1 > head.seq) return jl_stale(r, "local tail prefix changed");
        if (from == 1) return -jl_bad_page(db, r->ns, "tail initial block has a parent", author);
        DEBUG_DEBUG(DEBUG_CATEGORY_CHAT_SYNC, "journal tail requires fork search ch=%s member=%s different=%llu", r->ns,
            sc_public_key_hex(author, (char[65]){0}), (unsigned long long)(from - 1));
        r->length = start; /* Не публиковать хвост с другим родителем. */
        return fork_bounds(db, pull, author, 0, from - 1);
    }
    for (size_t off = start; off < end;) {
        size_t n = (size_t)r->data[off] * 256 + r->data[off + 1];
        off += 2;
        int changes = 0;
        int code = cl_accept(db, r->ns, r->data + off, n, 1, &changes);
        if (code == CL_DIVERGED) return -cl_error(db, "tail page is discontinuous", SQLITE_MISMATCH);
        if (code) return code == MEMBER_LOG_DEFERRED ? -cl_error(db, "tail response has gap", SQLITE_CONSTRAINT) : code < 0 ? -code : code;
        r->changes |= changes;
        off += n;
        if (changes & CL_CHANGE_PROOF) { r->length = off - n - 2; break; }
    }
    return SQLITE_OK;
}

/* Один раз декодируем и проверяем весь запрос, включая диапазоны за границей ответа.
 * Ответ — непустой префикс запрошенных блоков. Последний автор может прийти частично. */
static int jl_tail_batch(sqlite3* db, struct merkle_sync_sql_request* r, int serve) {
    struct jl_range ranges[JL_MAX_RANGES];
    size_t count = (r->fetch.length - 1) / CL_TAIL_RANGE_SIZE;
    for (size_t i = 0; i < count; i++) {
        const uint8_t* p = r->fetch.data + 1 + i * CL_TAIL_RANGE_SIZE;
        struct jl_range* range = &ranges[i];
        range->author = p;
        range->from = cl_read64(p + JL_FROM);
        range->upto = cl_read64(p + JL_UPTO);
        range->anchor = cl_read64(p + JL_ANCHOR);
        range->hash = p + JL_HASH;
        if (!range->from || range->from > range->upto || range->upto > range->anchor || range->anchor > INT64_MAX) {
            DEBUG_WARN(DEBUG_CATEGORY_CHAT_SYNC, "invalid CHAT tail range ch=%s index=%zu from=%llu upto=%llu anchor=%llu",
                r->ns, i, (unsigned long long)range->from, (unsigned long long)range->upto, (unsigned long long)range->anchor);
            r->result = MT_ERR_PROTOCOL;
            return -cl_error(db, "journal dependency tail range", SQLITE_MISMATCH);
        }
    }
    if (serve) return jl_serve_tail(db, r, ranges, count);
    size_t cursor = 1;
    for (size_t i = 0; i < count && cursor < r->length; i++) {
        int rc = jl_apply_range(db, r, &ranges[i], &cursor);
        if (rc) return rc;
    }
    if (cursor < r->length) return -jl_bad_page(db, r->ns, "tail response exceeds requested ranges", NULL);
    return SQLITE_OK;
}

/* Для поиска читаем одну индексированную позицию. При соседних границах нужен первый расходящийся блок. */
static int jl_position(sqlite3* db, struct merkle_sync_sql_request* r, int serve) {
    const uint8_t* author = r->fetch.data + 1;
    const uint8_t* args = r->fetch.data + CL_SUBJECT;
    uint64_t different = cl_read64(args), same = cl_read64(args + 8), anchor = cl_read64(args + 16);
    uint64_t seq = different - same == 1 ? different : same + (different - same) / 2;
    if (serve) {
        int rc = check_source_head(db, r, author, anchor, args + 24);
        if (rc) return rc;
        if (r->capacity <= 3) return -cl_error(db, "fork position capacity", SQLITE_TOOBIG);
        size_t bytes = r->capacity - 3;
        int found = member_log_get(db, r->ns, author, seq, r->data + 3, &bytes);
        if (found != 1) return -cl_error(db, "fork position unavailable", found < 0 ? -found : SQLITE_CORRUPT);
        r->data[1] = (uint8_t)(bytes >> 8);
        r->data[2] = (uint8_t)bytes;
        r->length = 3 + bytes;
        return SQLITE_OK;
    }

    struct jl_pull* pull = r->pull;
    int known = staged_author(db, pull->id, author);
    if (known <= 0) return known < 0 ? -known : -cl_error(db, "fork author was not staged", SQLITE_MISMATCH);
    if (r->length < 3 || (size_t)r->data[1] * 256 + r->data[2] != r->length - 3)
        return -jl_bad_page(db, r->ns, "invalid fork position size", author);
    struct member_log_record block;
    if (member_log_decode_group(db, r->ns, r->data + 3, r->length - 3, author, &block) || block.seq != seq ||
        (seq == anchor && memcmp(block.hash, args + 24, 32))) return -jl_bad_page(db, r->ns, "fork position signature or anchor", author);
    struct member_log_head head;
    int rc = member_log_valid_head(db, r->ns, author, &head, NULL);
    if (rc) return -rc;
    if (different > head.seq) return jl_stale(r, "local fork search prefix changed");
    int match = member_log_checkpoint(db, r->ns, author, seq, block.hash);
    if (match < 0) return -match;
    DEBUG_DEBUG(DEBUG_CATEGORY_CHAT_SYNC, "journal fork position ch=%s member=%s same=%llu different=%llu seq=%llu match=%d", r->ns,
        sc_public_key_hex(author, (char[65]){0}), (unsigned long long)same, (unsigned long long)different, (unsigned long long)seq, match);
    if (different - same > 1) return fork_bounds(db, pull, author, match ? seq : same, match ? different : seq);

    int parent = member_log_checkpoint(db, r->ns, author, same, block.previous);
    if (parent < 0) return -parent;
    if (match || !parent) return -jl_bad_page(db, r->ns, "fork siblings do not share the confirmed parent", author);
    int changes = 0;
    rc = cl_accept(db, r->ns, r->data + 3, r->length - 3, 1, &changes);
    if (rc < 0) return -rc;
    if (rc || !(changes & CL_CHANGE_PROOF)) return -jl_bad_page(db, r->ns, "fork position did not produce proof", author);
    r->changes |= changes;
    return SQLITE_OK;
}

static int jl_serve_proof(sqlite3* db, struct merkle_sync_sql_request* r) {
    if (r->capacity < 1 + 4 + 2 * MEMBER_LOG_WIRE_MAX) return -cl_error(db, "fork proof capacity", SQLITE_TOOBIG);
    const uint8_t* author = r->fetch.data + 1;
    const uint8_t* args = r->fetch.data + CL_SUBJECT;
    uint8_t hashes[64];
    uint64_t fault;
    int kind;
    int found = member_log_fault_info(db, r->ns, author, &fault, hashes, &kind);
    if (found < 0) return SQLITE_ERROR;
    if (!found || kind != args[72] || fault != cl_read64(args) || memcmp(hashes, args + 8, 64)) return jl_stale(r, "canonical member proof");
    size_t a = MEMBER_LOG_WIRE_MAX, b = MEMBER_LOG_WIRE_MAX;
    uint8_t second[MEMBER_LOG_WIRE_MAX];
    if (member_log_fault(db, r->ns, author, &fault, r->data + 3, &a, second, &b) != 1)
        return -cl_error(db, "read verified fork proof", SQLITE_CORRUPT);
    r->data[1] = (uint8_t)(a >> 8); r->data[2] = (uint8_t)a;
    r->data[3 + a] = (uint8_t)(b >> 8); r->data[4 + a] = (uint8_t)b;
    memcpy(r->data + 5 + a, second, b);
    r->length = 5 + a + b;
    return SQLITE_OK;
}
static int jl_apply_proof(sqlite3* db, struct merkle_sync_sql_request* r) {
    const uint8_t* author = r->fetch.data + 1;
    const uint8_t* args = r->fetch.data + CL_SUBJECT;
    if (r->length < 5) return -cl_error(db, "fork proof framing", SQLITE_MISMATCH);
    size_t a = (size_t)r->data[1] * 256 + r->data[2];
    if (a > r->length - 5) return -cl_error(db, "fork proof first length", SQLITE_MISMATCH);
    size_t b = (size_t)r->data[3 + a] * 256 + r->data[4 + a];
    if (b != r->length - 5 - a) return -cl_error(db, "fork proof second length", SQLITE_MISMATCH);
    const uint8_t *first = r->data + 3, *second = r->data + 5 + a;
    struct member_log_record left, right;
    uint64_t local_id, fault = cl_read64(args);
    if (topo_node_sqlite_member_local_id(db, r->ns, author, 0, &local_id, NULL) ||
        member_log_decode_group(db, r->ns, first, a, author, &left) || member_log_decode_group(db, r->ns, second, b, author, &right) ||
        (args[72] == ADMIN_LOG_PROOF_FORK ? left.seq != fault || right.seq != fault :
            !((left.seq == fault && right.seq == fault - 1) || (right.seq == fault && left.seq == fault - 1))) ||
        memcmp(left.hash, args + 8, 32) || memcmp(right.hash, args + 40, 32))
        return -cl_error(db, "member proof differs from advertised kind, sequence or hashes", SQLITE_AUTH);
    uint64_t prior_fault = 0;
    if (member_log_fault(db, r->ns, author, &prior_fault, NULL, NULL, NULL, NULL) < 0) return SQLITE_ERROR;
    int changed = member_log_prove(db, r->ns, author, first, a, second, b);
    if (changed == MEMBER_LOG_DEFERRED) return jl_stale(r, "common parent is no longer available");
    if (changed <= 0) return changed < 0 ? SQLITE_CONSTRAINT : SQLITE_OK;
    return -cl_refresh_fault(db, r->ns, author, prior_fault, fault, &r->changes);
}
static int jl_dependency_sql(sqlite3* db, struct merkle_sync_sql_request* r) {
    int serve = r->action == MT_SQL_SERVE_DEPENDENCY;
    uint8_t kind = r->fetch.data[0];
    size_t len = r->fetch.length;
    int valid = (kind == CL_FETCH_TAIL && len > 1 && len <= sizeof(r->fetch.data) && !((len - 1) % CL_TAIL_RANGE_SIZE)) ||
                (kind == CL_FETCH_PROOF && len == CL_PROOF_QUERY_SIZE) || (kind == CL_FETCH_POSITION && len == CL_POSITION_QUERY_SIZE);
    if (!valid ||
        (serve ? !r->capacity || r->capacity > sizeof(r->data) : !r->pull || !r->length || r->length > sizeof(r->data) || r->data[0] != kind)) {
        r->result = MT_ERR_PROTOCOL;
        return -cl_error(db, "journal dependency framing", SQLITE_MISMATCH);
    }
    r->result = serve ? MT_ERR_IO : MT_ERR_DATA;
    if (serve) r->data[0] = kind;
    const uint8_t* args = r->fetch.data + CL_SUBJECT;
    int rc;
    if (kind == CL_FETCH_TAIL) {
        if (!serve && r->length <= 1) return -cl_error(db, "empty tail reply", SQLITE_MISMATCH);
        rc = jl_tail_batch(db, r, serve);
        DEBUG_DEBUG(DEBUG_CATEGORY_CHAT_SYNC, "CHAT tail %s ch=%s requested=%zu bytes=%zu changes=%x rc=%d",
            serve ? "serve" : "apply", r->ns, (r->fetch.length - 1) / CL_TAIL_RANGE_SIZE, r->length, r->changes, rc);
    } else if (kind == CL_FETCH_POSITION) {
        uint64_t seq = cl_read64(args), same = cl_read64(args + 8), anchor = cl_read64(args + 16);
        if (same >= seq || seq > anchor || anchor > INT64_MAX) return -cl_error(db, "journal dependency fork bounds", SQLITE_MISMATCH);
        rc = jl_position(db, r, serve);
    } else {
        uint64_t fault = cl_read64(args);
        if (!fault || fault > INT64_MAX) return -cl_error(db, "journal dependency proof sequence", SQLITE_MISMATCH);
        if ((args[72] != ADMIN_LOG_PROOF_FORK && args[72] != ADMIN_LOG_PROOF_TIME) || memcmp(args + 8, args + 40, 32) >= 0)
            return -cl_error(db, "journal dependency proof kind/hash order", SQLITE_MISMATCH);
        rc = serve ? jl_serve_proof(db, r) : jl_apply_proof(db, r);
    }
    if (!rc) r->result = MT_OK;
    return rc;
}
static int jl_dependency_work(void* ctx, struct merkle_sync_sql_request* r) {
    sqlite3* db = ((struct UTUN_INSTANCE*)ctx)->topo_sqlite_db;
    int code = cl_exec(db, r->action == MT_SQL_SERVE_DEPENDENCY ? "BEGIN" : "BEGIN IMMEDIATE");
    if (code) return -code;
    code = jl_dependency_sql(db, r);
    if (!code) code = -cl_exec(db, "COMMIT");
    if (code && !sqlite3_get_autocommit(db)) cl_exec(db, "ROLLBACK");
    return code;
}
/* ACK хранит номер блока в знаковом INTEGER SQLite. */
static int journal_ack_valid(const uint8_t* data, size_t size) {
    if (size != 40) return 0;
    uint64_t seq = cl_read64(data + 32);
    return seq && seq <= INT64_MAX;
}
static int accept_ack(sqlite3* db, struct net_job* j) {
    if (!journal_ack_valid(j->input, j->size)) return -cl_error(db, "journal ACK framing", SQLITE_MISMATCH);
    return db_sync_journal_ack_write(db, j->group, j->self_ed, j->input, cl_read64(j->input + 32), j->peer);
}
static int net_work(sqlite3* db, void* data) {
    struct net_job* j = data;
    j->output_size = 0;
    j->reply = 0;
    struct db_changes_origin source = db_changes_source(db, j->peer, j->peer_node, j->type == CHAT_LOG_ACK ? "chat delivery ACK" : "chat push");
    int code = j->type == CHAT_LOG_PUSH ? accept_live(db, j) : j->type == CHAT_LOG_ACK ? accept_ack(db, j)
        : -cl_error(db, "unknown journal packet", SQLITE_MISMATCH);
    db_changes_restore(db, source);
    return code;
}
static void publish_block(struct UTUN_INSTANCE* inst, const char* group, const uint8_t* wire, size_t size) {
    if (size >= MEMBER_LOG_HEADER_SIZE + 2 + 64 && wire[MEMBER_LOG_HEADER_SIZE] == CL_FEEDBACK) {
        struct chat_feedback_record record = {.kind = wire[MEMBER_LOG_HEADER_SIZE + 1]};
        memcpy(record.message_id, wire + MEMBER_LOG_SCOPE_OFFSET, 32);
        chat_feedback_received(inst, group, &record);
    }
}
static void publish_history_event(struct UTUN_INSTANCE* inst, const char* group) {
    if (inst && inst->chat_content_started && !inst->destroying) chat_event_message(inst, group, NULL, 1);
}
static void jl_dependency_committed(void* ctx, const struct merkle_sync_sql_request* r) {
    struct UTUN_INSTANCE* inst = ctx;
    if (!r->changes) return;
    CHAT_PROFILE(DEBUG_CATEGORY_CHAT_SYNC, "history ch=%s bytes=%zu changes=%u kind=%u requested_authors=%zu",
        r->ns, r->length, (unsigned)r->changes, r->fetch.data[0], r->fetch.data[0] == CL_FETCH_TAIL ? (r->fetch.length - 1) / CL_TAIL_RANGE_SIZE : (size_t)1);
    if (r->changes & CL_CHANGE_REVIEW) chat_recovery_publish(inst);
    if (r->changes & (CL_CHANGE_REVIEW | CL_CHANGE_PROOF)) chat_event_post_access_changed(inst, r->ns);
    chat_log_changed(inst, r->ns);
    cl_effects_start(inst, r->ns);
    uint64_t generation = chat_core_generation(inst);
    for (size_t off = 1; (r->changes & CL_CHANGE_BLOCK) && off + 2 < r->length && inst->chat_content_started && !inst->destroying &&
        chat_core_generation(inst) == generation && group_protocol_current(inst, r->ns) == GROUP_PROTOCOL_CHAT;) {
        size_t n = (size_t)r->data[off] * 256 + r->data[off + 1];
        off += 2;
        publish_block(inst, r->ns, r->data + off, n);
        off += n;
    }
    if ((r->changes & CL_CHANGE_HISTORY) && chat_core_generation(inst) == generation) publish_history_event(inst, r->ns);
}
static int start_merkle(struct UTUN_INSTANCE* inst, const char* group, struct ETCP_CONN* conn) {
    int rc = merkle_sync_start(inst, MT_DATA_CHAT_LOG, conn, group, NULL, NULL);
    CHAT_PROFILE(DEBUG_CATEGORY_CHAT_SYNC, "merkle ch=%s peer=%.8s rc=%d", group, sc_public_key_hex(conn->peer_ed25519_pubkey, (char[65]){0}), rc);
    if (rc < 0)
        DEBUG_WARN(DEBUG_CATEGORY_CHAT_SYNC, "journal sync unavailable ch=%s peer=%s", group,
            sc_public_key_hex(conn->peer_ed25519_pubkey, (char[65]){0}));
    return rc;
}
static void net_done(void* data, const struct db_async_result* r) {
    struct net_job* j = data;
    if (!r->status && (j->changes & CL_CHANGE_REVIEW) && chat_core_generation(j->inst) == j->generation)
        chat_recovery_publish(j->inst);
    if (!net_guard(j)) return;
    if (r->status) {
        DEBUG_WARN(DEBUG_CATEGORY_CHAT_SYNC, "journal packet failed ch=%s peer=%s type=%u rc=%d: %s", j->group, sc_public_key_hex(j->peer, (char[65]){0}),
                   j->type, r->sqlite_code, r->message);
        return;
    }
    if (j->reply) db_sync_journal_send(j->inst, j->group, j->peer, j->reply, j->output, j->output_size);
    if (j->changes) {
        if (j->changes & (CL_CHANGE_REVIEW | CL_CHANGE_PROOF)) chat_event_post_access_changed(j->inst, j->group);
        DEBUG_DEBUG(DEBUG_CATEGORY_CHAT_SYNC, "journal packet committed ch=%s peer=%s type=%u", j->group, sc_public_key_hex(j->peer, (char[65]){0}), j->type);
        chat_log_changed(j->inst, j->group);
        cl_effects_start(j->inst, j->group);
        if (j->changes & CL_CHANGE_BLOCK) {
            publish_block(j->inst, j->group, j->input, j->size);
            cl_broadcast(j->inst, j->group, j->peer, j->input, j->size);
        }
        if ((j->changes & CL_CHANGE_HISTORY) && chat_core_generation(j->inst) == j->generation)
            publish_history_event(j->inst, j->group);
    }
    if (j->gap) {
        struct ETCP_CONN* conn = instance_find_conn_by_ed(j->inst, j->peer);
        if (eligible(j->inst, j->group, conn)) start_merkle(j->inst, j->group, conn);
    }
}
static void net_run(struct net_job* j) {
    if (db_async_can_write(j->inst->db_worker)) {
        struct db_async_task task = {.name = "chat-journal-packet",
                                     .mode = DB_ASYNC_WRITE,
                                     .work = net_work,
                                     .guard = net_guard,
                                     .done = net_done,
                                     .cleanup = free_data,
                                     .data = j};
        db_async_run(j->inst->db_worker, &task);
        return;
    }
    sqlite3* db = j->inst->topo_sqlite_db;
    int code = cl_exec(db, "BEGIN IMMEDIATE");
    if (!code) code = net_work(db, j);
    if (!code) code = cl_exec(db, "COMMIT");
    if (code && !sqlite3_get_autocommit(db)) cl_exec(db, "ROLLBACK");
    struct db_async_result r = {.status = code ? DB_ASYNC_SQL : 0, .sqlite_code = code < 0 ? -code : code};
    net_done(j, &r);
    u_free(j);
}
void chat_log_receive(struct ETCP_CONN* conn, const char* group, uint8_t type, const uint8_t* data, size_t size) {
    struct UTUN_INSTANCE* inst = conn ? conn->instance : NULL;
    if (!data || (type == CHAT_LOG_PUSH ? size < MEMBER_LOG_WIRE_MIN || size > MEMBER_LOG_WIRE_MAX
                                      : type != CHAT_LOG_ACK || !journal_ack_valid(data, size))) {
        if (conn) {
            struct db_changes_origin source = {.node=conn->peer_node_id, .via="chat journal"};
            memcpy(source.ed, conn->peer_ed25519_pubkey, 32);
            db_changes_warn(NULL, &source, group, "Chat journal packet", "invalid push or ACK frame", NULL, NULL, NULL);
        }
        DEBUG_WARN(DEBUG_CATEGORY_CHAT_SYNC, "journal packet framing denied ch=%s peer=%s type=%u bytes=%zu",
            group ? group : "?", sc_public_key_hex(conn ? conn->peer_ed25519_pubkey : NULL, (char[65]){0}), type, size);
        return;
    }
    if (!eligible(inst, group, conn) || !db_sync_journal_can_run(inst, group, conn)) {
        DEBUG_WARN(DEBUG_CATEGORY_CHAT_SYNC, "journal packet admission denied ch=%s peer=%s type=%u",
            group ? group : "?", sc_public_key_hex(conn ? conn->peer_ed25519_pubkey : NULL, (char[65]){0}), type);
        return;
    }
    struct net_job* j = u_calloc(1, sizeof(*j));
    if (!j) {
        DEBUG_ERROR(DEBUG_CATEGORY_CHAT_SYNC, "journal packet allocation");
        return;
    }
    j->inst = inst;
    j->generation = chat_core_generation(inst);
    memcpy(j->self_ed, inst->my_ed25519_pubkey, 32);
    memcpy(j->peer, conn->peer_ed25519_pubkey, 32);
    j->peer_node = conn->peer_node_id;
    j->type = type;
    j->size = size;
    strcpy(j->group, group);
    memcpy(j->input, data, size);
    net_run(j);
}
void cl_broadcast(struct UTUN_INSTANCE* inst, const char* group, const uint8_t except[32], const uint8_t* wire, size_t size) {
    struct TOPO_GROUP* topology = inst->topo_groups ? topo_groups_find_channel(inst->topo_groups, group) : NULL;
    /* READY-пиры доступны через общий registry; send дополнительно проверяет актуальные права и sleep. */
    (void)topology;
    for (struct ll_entry* entry = inst->connections ? inst->connections->head : NULL; entry; entry = entry->next) {
        struct ETCP_CONN* conn = ((struct conn_queue_entry*)entry->data)->conn;
        if (conn && (!except || memcmp(conn->peer_ed25519_pubkey, except, 32)) && eligible(inst, group, conn))
            db_sync_journal_send(inst, group, conn->peer_ed25519_pubkey, CHAT_LOG_PUSH, wire, size);
    }
}
static int own_work(sqlite3* db, void* data) {
    struct net_job* j = data;
    j->output_size = MEMBER_LOG_WIRE_MAX;
    uint64_t seq = cl_read64(j->input);
    int found = member_log_get(db, j->group, j->self_ed, seq, j->output, &j->output_size);
    if (found == 1) return SQLITE_OK;
    DEBUG_ERROR(DEBUG_CATEGORY_CHAT_SYNC, "committed CHAT block missing or unreadable ch=%s author=%s seq=%llu result=%d",
        j->group, sc_public_key_hex(j->self_ed, (char[65]){0}), (unsigned long long)seq, found);
    return found < 0 ? -found : SQLITE_NOTFOUND;
}
static int own_guard(void* data) {
    struct net_job* j = data;
    return j->inst->chat_content_started && !j->inst->destroying && chat_core_generation(j->inst) == j->generation;
}
static void own_done(void* data, const struct db_async_result* r) {
    struct net_job* j = data;
    if (!own_guard(j)) return;
    if (r->status) {
        DEBUG_ERROR(DEBUG_CATEGORY_CHAT_SYNC, "committed CHAT block read failed ch=%s rc=%d", j->group, r->sqlite_code);
        return;
    }
    cl_broadcast(j->inst, j->group, 0, j->output, j->output_size);
}
static void publish_local_block(struct UTUN_INSTANCE* inst, const char* group, uint64_t seq) {
    DEBUG_DEBUG(DEBUG_CATEGORY_CHAT_SYNC, "CHAT action durable ch=%s author=%s seq=%llu", group, sc_public_key_hex(inst->my_ed25519_pubkey, (char[65]){0}),
                (unsigned long long)seq);
    struct net_job* j = u_calloc(1, sizeof(*j));
    if (!j) {
        DEBUG_ERROR(DEBUG_CATEGORY_CHAT_SYNC, "own CHAT block allocation");
        return;
    }
    j->inst = inst;
    j->generation = chat_core_generation(inst);
    memcpy(j->self_ed, inst->my_ed25519_pubkey, 32);
    strcpy(j->group, group);
    cl_write64(j->input, seq);
    if (db_async_can_write(inst->db_worker)) {
        struct db_async_task task = {.name = "chat-journal-live",
                                     .mode = DB_ASYNC_READ,
                                     .work = own_work,
                                     .guard = own_guard,
                                     .done = own_done,
                                     .cleanup = free_data,
                                     .data = j};
        db_async_run(inst->db_worker, &task);
    } else {
        int code = own_work(inst->topo_sqlite_db, j);
        struct db_async_result r = {.status = code ? DB_ASYNC_SQL : 0, .sqlite_code = code};
        own_done(j, &r);
        u_free(j);
    }
}
void chat_log_local_committed(struct UTUN_INSTANCE* inst, const char* group, uint64_t seq, int history_changed) {
    chat_log_changed(inst, group);
    cl_effects_start(inst, group);
    if (seq) publish_local_block(inst, group, seq);
    if (history_changed) publish_history_event(inst, group);
}
int chat_log_activate(struct UTUN_INSTANCE* inst) {
    int rc = merkle_sync_registered(inst, MT_DATA_CHAT_LOG) ? 0 : merkle_sync_register(inst, MT_DATA_CHAT_LOG, &ops, inst);
    if (!rc && inst->chat_started) {
        cl_effects_start(inst, NULL);
        chat_recovery_publish(inst);
    }
    return rc;
}
void chat_log_peer_ready(struct UTUN_INSTANCE* inst, const char* group, const uint8_t peer[32]) {
    struct ETCP_CONN* conn = instance_find_conn_by_ed(inst, peer);
    if (eligible(inst, group, conn) && merkle_sync_registered(inst, MT_DATA_CHAT_LOG) && db_sync_journal_can_run(inst, group, conn)) {
        db_sync_own_begin(inst, group, peer);
        start_merkle(inst, group, conn);
    }
    cl_effects_start(inst, group);
}
void chat_log_changed(struct UTUN_INSTANCE* inst, const char* group) {
    if (inst && inst->chat_content_started && !inst->destroying) merkle_sync_changed(inst, MT_DATA_CHAT_LOG, group);
}
void chat_log_publish(struct UTUN_INSTANCE* inst, const char* group) {
    chat_log_changed(inst, group);
    cl_effects_start(inst, group);
    publish_history_event(inst, group);
}
