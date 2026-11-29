#include "admin_log.h"
#include "../transport_layer/secure_channel.h"
#include "../../lib/debug_config.h"
#include "../../lib/mem.h"
#include <limits.h>
#include <string.h>

struct admin_log_entry {
    struct admin_log_record record;
    uint64_t unit_start;
    int boundary;
};

static int finish(sqlite3_stmt* stmt, int rc) {
    int final = sqlite3_finalize(stmt);
    return rc ? rc : final;
}

static int done(sqlite3_stmt* stmt) {
    int rc = sqlite3_step(stmt);
    return rc == SQLITE_DONE ? SQLITE_OK : rc;
}

static int bind_group(sqlite3_stmt* stmt, const uint8_t group[32], uint64_t seq) {
    int rc = sqlite3_bind_blob(stmt, 1, group, 32, SQLITE_STATIC);
    return rc ? rc : sqlite3_bind_int64(stmt, 2, (sqlite3_int64)seq);
}

/* Прочитать метаданные одной позиции без чтения её тела. */
static const char position_sql[] = "SELECT c.signature,r.signer,c.boundary,c.unit_start FROM group_admin_chain c"
    " JOIN group_admin_records r USING(group_id,signature) WHERE c.group_id=?1 AND c.seq=?2";

static int chain_position(sqlite3_stmt* stmt, const uint8_t group[32], uint64_t seq,
    struct admin_log_record* record, uint64_t* boundary) {
    int rc = bind_group(stmt, group, seq);
    if (!rc) rc = sqlite3_step(stmt);
    if (rc == SQLITE_ROW && sqlite3_column_bytes(stmt, 0) == 64 && sqlite3_column_bytes(stmt, 1) == 32) {
        memcpy(record->signature, sqlite3_column_blob(stmt, 0), 64);
        memcpy(record->signer, sqlite3_column_blob(stmt, 1), 32);
        memcpy(record->group, group, 32);
        uint64_t start = (uint64_t)sqlite3_column_int64(stmt, 3);
        *boundary = sqlite3_column_int(stmt, 2) ? seq : start - 1;
        rc = SQLITE_OK;
    } else if (rc == SQLITE_ROW) rc = SQLITE_CORRUPT;
    else if (rc == SQLITE_DONE) rc = SQLITE_NOTFOUND;
    int reset = sqlite3_reset(stmt);
    return rc ? rc : reset;
}

int admin_log_position(sqlite3* db, const uint8_t group[32], uint64_t seq, struct admin_log_head* out, uint64_t* boundary) {
    if (!db || !group || !out || !boundary || seq > INT64_MAX) {
        DEBUG_ERROR(DEBUG_CATEGORY_GROUP, "admin log position invalid arguments");
        return SQLITE_MISUSE;
    }
    struct admin_log_record record = {0};
    uint64_t complete = 0;
    int rc = SQLITE_OK;
    if (seq) {
        sqlite3_stmt* stmt = NULL;
        rc = sqlite3_prepare_v2(db, position_sql, -1, &stmt, NULL);
        if (!rc) rc = chain_position(stmt, group, seq, &record, &complete);
        rc = finish(stmt, rc);
    }
    if (!rc) {
        out->seq = seq;
        memcpy(out->signature, record.signature, 64);
        *boundary = complete;
    } else if (rc != SQLITE_NOTFOUND)
        DEBUG_ERROR(DEBUG_CATEGORY_GROUP, "admin log position failed seq=%llu rc=%d", (unsigned long long)seq, rc);
    return rc;
}

int admin_log_head(sqlite3* db, const uint8_t group[32], struct admin_log_head* out) {
    struct admin_log_head result = {0};
    sqlite3_stmt* stmt = NULL;
    int rc = !db || !group || !out ? SQLITE_MISUSE : sqlite3_prepare_v2(db,
        "SELECT seq,signature,boundary FROM group_admin_chain WHERE group_id=? ORDER BY seq DESC LIMIT 1", -1, &stmt, NULL);
    if (!rc) rc = sqlite3_bind_blob(stmt, 1, group, 32, SQLITE_STATIC);
    if (!rc) rc = sqlite3_step(stmt);
    if (rc == SQLITE_ROW && sqlite3_column_bytes(stmt, 1) == 64 && sqlite3_column_int(stmt, 2)) {
        result.seq = (uint64_t)sqlite3_column_int64(stmt, 0);
        memcpy(result.signature, sqlite3_column_blob(stmt, 1), 64);
        rc = SQLITE_OK;
    } else if (rc == SQLITE_ROW) rc = SQLITE_CORRUPT;
    else if (rc == SQLITE_DONE) rc = SQLITE_OK;
    rc = finish(stmt, rc);
    if (!rc) *out = result;
    else DEBUG_ERROR(DEBUG_CATEGORY_GROUP, "admin log head failed rc=%d", rc);
    return rc;
}

int admin_log_get(sqlite3* db, const uint8_t group[32], uint64_t seq, uint8_t* wire, size_t* size) {
    sqlite3_stmt* stmt = NULL;
    int rc = !db || !group || !seq || seq > INT64_MAX || !wire || !size ? SQLITE_MISUSE : sqlite3_prepare_v2(db,
        "SELECT r.wire FROM group_admin_chain c JOIN group_admin_records r USING(group_id,signature)"
        " WHERE c.group_id=?1 AND c.seq=?2", -1, &stmt, NULL);
    if (!rc) rc = bind_group(stmt, group, seq);
    if (!rc) rc = sqlite3_step(stmt);
    int bytes = rc == SQLITE_ROW ? sqlite3_column_bytes(stmt, 0) : 0;
    if (rc == SQLITE_ROW) {
        const void* value = sqlite3_column_blob(stmt, 0);
        if (!value || bytes <= 0 || (size_t)bytes > ADMIN_LOG_FRAME_MAX) rc = SQLITE_CORRUPT;
        else if ((size_t)bytes > *size) rc = SQLITE_TOOBIG;
        else { memcpy(wire, value, (size_t)bytes); rc = SQLITE_OK; }
    } else if (rc == SQLITE_DONE) rc = SQLITE_NOTFOUND;
    rc = finish(stmt, rc);
    if (!rc) *size = (size_t)bytes;
    else if (rc != SQLITE_NOTFOUND) DEBUG_ERROR(DEBUG_CATEGORY_GROUP, "admin log read failed seq=%llu rc=%d", (unsigned long long)seq, rc);
    return rc;
}

static void page_number(uint8_t* out, size_t size, uint64_t number) {
    while (size) {
        out[--size] = (uint8_t)number;
        number >>= 8;
    }
}

int admin_log_page(sqlite3* db, const uint8_t group[32], const struct admin_log_head* pinned, struct admin_log_cursor cursor,
    uint8_t* wire, size_t* size, struct admin_log_cursor* next) {
    const size_t header = 18;
    if (!db || sqlite3_get_autocommit(db) || !group || !pinned || pinned->seq > INT64_MAX || !cursor.seq ||
        cursor.seq > pinned->seq + 1 || (cursor.seq > pinned->seq && cursor.offset) || !wire || !size || *size <= header || !next) {
        DEBUG_ERROR(DEBUG_CATEGORY_GROUP, "admin log page requires valid cursor, output and SQLite snapshot");
        return SQLITE_MISUSE;
    }
    struct admin_log_head actual;
    uint64_t boundary;
    int rc = admin_log_position(db, group, pinned->seq, &actual, &boundary);
    if (rc == SQLITE_NOTFOUND || (!rc && (boundary != pinned->seq || memcmp(actual.signature, pinned->signature, 64)))) {
        DEBUG_DEBUG(DEBUG_CATEGORY_GROUP, "admin log page head changed pinned=%llu", (unsigned long long)pinned->seq);
        return SQLITE_BUSY;
    }
    if (rc) return rc;
    if (cursor.seq > pinned->seq) { *size = 0; *next = cursor; return SQLITE_OK; }
    sqlite3_stmt* stmt = NULL;
    rc = sqlite3_prepare_v2(db, "SELECT c.seq,r.wire FROM group_admin_chain c JOIN group_admin_records r USING(group_id,signature)"
        " WHERE c.group_id=?1 AND c.seq BETWEEN ?2 AND ?3 ORDER BY c.seq", -1, &stmt, NULL);
    if (!rc) rc = bind_group(stmt, group, cursor.seq);
    if (!rc) rc = sqlite3_bind_int64(stmt, 3, (sqlite3_int64)pinned->seq);
    size_t used = 0;
    while (!rc && *size - used > header && cursor.seq <= pinned->seq) {
        int step = sqlite3_step(stmt);
        if (step != SQLITE_ROW) { rc = step == SQLITE_DONE ? SQLITE_CORRUPT : step; break; }
        uint64_t seq = (uint64_t)sqlite3_column_int64(stmt, 0);
        int bytes = sqlite3_column_bytes(stmt, 1);
        const uint8_t* value = sqlite3_column_blob(stmt, 1);
        if (seq != cursor.seq || !value || bytes <= 0 || (size_t)bytes > ADMIN_LOG_FRAME_MAX) { rc = SQLITE_CORRUPT; break; }
        if (cursor.offset >= (uint32_t)bytes) { rc = SQLITE_MISMATCH; break; }
        size_t available = *size - used - header;
        if (available > UINT16_MAX) available = UINT16_MAX;
        size_t fragment = (size_t)bytes - cursor.offset;
        if (fragment > available) fragment = available;
        page_number(wire + used, 8, seq);
        page_number(wire + used + 8, 4, cursor.offset);
        page_number(wire + used + 12, 4, (unsigned)bytes);
        page_number(wire + used + 16, 2, fragment);
        memcpy(wire + used + header, value + cursor.offset, fragment);
        used += header + fragment;
        cursor.offset += (uint32_t)fragment;
        if (cursor.offset < (uint32_t)bytes) break;
        cursor.seq++;
        cursor.offset = 0;
    }
    rc = finish(stmt, rc);
    if (!rc) { *size = used; *next = cursor; }
    else DEBUG_WARN(DEBUG_CATEGORY_GROUP, "admin log page rejected seq=%llu offset=%u rc=%d",
                    (unsigned long long)cursor.seq, cursor.offset, rc);
    return rc;
}

int admin_log_probe_begin(sqlite3* db, const uint8_t group[32], const struct admin_log_head* remote, struct admin_log_probe* probe) {
    const uint8_t zero[64] = {0};
    if (!remote || !probe || remote->seq > INT64_MAX || ((!remote->seq) != (!memcmp(remote->signature, zero, 64)))) {
        DEBUG_WARN(DEBUG_CATEGORY_GROUP, "admin log probe invalid remote head");
        return SQLITE_MISMATCH;
    }
    struct admin_log_probe result = {.remote=*remote};
    int rc = admin_log_head(db, group, &result.local);
    if (rc) return rc;
    if (result.local.seq == remote->seq && !memcmp(result.local.signature, remote->signature, 64)) {
        result.same = result.common = remote->seq;
    } else if (result.local.seq && remote->seq) {
        uint64_t overlap = result.local.seq < remote->seq ? result.local.seq : remote->seq;
        result.different = overlap + 1;
        result.query = overlap;
    }
    *probe = result;
    return SQLITE_OK;
}

int admin_log_probe_reply(sqlite3* db, const uint8_t group[32], struct admin_log_probe* probe, const struct admin_log_head* reply) {
    if (!db || sqlite3_get_autocommit(db)) {
        DEBUG_ERROR(DEBUG_CATEGORY_GROUP, "admin log probe reply requires SQLite snapshot");
        return SQLITE_MISUSE;
    }
    if (!probe || !reply || !probe->query || reply->seq != probe->query) {
        DEBUG_WARN(DEBUG_CATEGORY_GROUP, "admin log probe reply position mismatch");
        return SQLITE_MISMATCH;
    }
    if (reply->seq == probe->remote.seq && memcmp(reply->signature, probe->remote.signature, 64)) {
        DEBUG_WARN(DEBUG_CATEGORY_GROUP, "admin log probe reply remote head mismatch");
        return SQLITE_MISMATCH;
    }
    struct admin_log_head local;
    uint64_t boundary;
    int rc = admin_log_position(db, group, probe->local.seq, &local, &boundary);
    if (rc == SQLITE_NOTFOUND || (!rc && memcmp(local.signature, probe->local.signature, 64))) {
        DEBUG_DEBUG(DEBUG_CATEGORY_GROUP, "admin log probe local branch changed seq=%llu", (unsigned long long)probe->local.seq);
        return SQLITE_BUSY;
    }
    if (rc) return rc;
    rc = admin_log_position(db, group, reply->seq, &local, &boundary);
    if (rc) return rc;
    if (!memcmp(local.signature, reply->signature, 64)) {
        probe->same = reply->seq;
        probe->common = boundary;
    } else probe->different = reply->seq;
    uint64_t size = probe->different - probe->same;
    probe->query = size == 1 ? 0 : probe->same + size / 2;
    DEBUG_DEBUG(DEBUG_CATEGORY_GROUP, "admin log probe seq=%llu same=%llu different=%llu common=%llu",
        (unsigned long long)reply->seq, (unsigned long long)probe->same, (unsigned long long)probe->different,
        (unsigned long long)probe->common);
    return SQLITE_OK;
}

/* Проверить точный JSON и отклонить повторяющиеся ключи, включая вложенные объекты. */
static const char body_sql[] = "SELECT CASE WHEN json_valid(?1) THEN json_type(?1)='object' AND NOT EXISTS("
    "SELECT 1 FROM json_tree(?1) WHERE typeof(key)='text' GROUP BY parent,key HAVING count(*)>1) ELSE 0 END";

static int body_valid(sqlite3_stmt* stmt, const struct admin_log_record* record) {
    int rc = sqlite3_bind_text(stmt, 1, (const char*)record->body, (int)record->body_size, SQLITE_STATIC);
    if (!rc) rc = sqlite3_step(stmt);
    if (rc == SQLITE_ROW) rc = sqlite3_column_int(stmt, 0) ? SQLITE_OK : SQLITE_MISMATCH;
    else if (rc == SQLITE_DONE) rc = SQLITE_ERROR;
    int reset = sqlite3_reset(stmt);
    sqlite3_clear_bindings(stmt);
    return rc ? rc : reset;
}

int admin_log_validate_body(sqlite3* db, const struct admin_log_record* record) {
    sqlite3_stmt* stmt = NULL;
    int rc = sqlite3_prepare_v2(db, body_sql, -1, &stmt, NULL);
    if (!rc) rc = body_valid(stmt, record);
    return finish(stmt, rc);
}

/* Проверить связность и границы ветки. Одинаковые завершённые единицы остаются на месте. */
static int check_tail(sqlite3* db, const uint8_t group[32], uint64_t common, const struct admin_log_head* head,
    const struct admin_log_frame* frames, size_t count, struct admin_log_entry* entries, size_t* shared, int* preference) {
    sqlite3_stmt *position = NULL, *json = NULL;
    int rc = sqlite3_prepare_v2(db, position_sql, -1, &position, NULL);
    if (!rc) rc = sqlite3_prepare_v2(db, body_sql, -1, &json, NULL);
    struct admin_log_record previous = {0};
    uint64_t boundary = 0;
    if (!rc && common) rc = chain_position(position, group, common, &previous, &boundary);
    if (!rc && boundary != common) rc = SQLITE_CONSTRAINT;
    uint64_t begin = 0;
    uint8_t transaction_signer[32];
    for (size_t i = 0; !rc && i < count; i++) {
        struct admin_log_entry* entry = &entries[i];
        struct admin_log_record* record = &entry->record;
        rc = admin_log_decode(&frames[i], group, record);
        if (rc) break;
        if (record->seq != common + i + 1 || memcmp(record->prev_signature, previous.signature, 64)) {
            rc = SQLITE_CONSTRAINT; break;
        }
        rc = body_valid(json, record);
        if (rc) break;
        if (record->action == ADMIN_LOG_BEGIN) {
            if (begin) { rc = SQLITE_CONSTRAINT; break; }
            begin = record->seq;
            memcpy(transaction_signer, record->signer, 32);
        }
        if (record->tx_start != begin) { rc = SQLITE_CONSTRAINT; break; }
        if (begin && memcmp(transaction_signer, record->signer, 32)) { rc = SQLITE_AUTH; break; }
        entry->unit_start = begin ? begin : record->seq;
        if (record->action == ADMIN_LOG_END) {
            if (!begin || begin + 1 == record->seq) { rc = SQLITE_CONSTRAINT; break; }
            begin = 0;
        }
        entry->boundary = !begin;
        if (!*preference && record->seq > head->seq) *preference = 1;
        if (!*preference) {
            struct admin_log_record stored;
            rc = chain_position(position, group, record->seq, &stored, &boundary);
            if (rc) break;
            *preference = admin_log_preference(record, &stored);
            if (!*preference && entry->boundary) *shared = i + 1;
        }
        previous = *record;
    }
    if (!rc && begin) rc = SQLITE_CONSTRAINT;
    rc = finish(json, rc);
    return finish(position, rc);
}

/* Откатить только хвост, который проиграл выбор. */
static int undo_tail(sqlite3* db, const uint8_t group[32], uint64_t boundary, const struct admin_log_projection* projection) {
    sqlite3_stmt* stmt = NULL;
    int rc = sqlite3_prepare_v2(db, "SELECT r.wire FROM group_admin_chain c JOIN group_admin_records r USING(group_id,signature)"
        " WHERE c.group_id=?1 AND c.seq>?2 ORDER BY c.seq DESC", -1, &stmt, NULL);
    if (!rc) rc = bind_group(stmt, group, boundary);
    if (!rc) {
        while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
            struct admin_log_frame frame = {sqlite3_column_blob(stmt, 0), (size_t)sqlite3_column_bytes(stmt, 0)};
            struct admin_log_record record;
            rc = admin_log_decode(&frame, group, &record);
            if (!rc) rc = projection->undo(db, &record, projection->context);
            if (rc) break;
        }
    }
    rc = finish(stmt, rc == SQLITE_DONE ? SQLITE_OK : rc);
    if (rc) return rc;
    stmt = NULL;
    rc = sqlite3_prepare_v2(db, "DELETE FROM group_admin_chain WHERE group_id=?1 AND seq>?2", -1, &stmt, NULL);
    if (!rc) rc = bind_group(stmt, group, boundary);
    if (!rc) rc = done(stmt);
    return finish(stmt, rc);
}

/* Сохранить подписанные байты и последовательно применить проверку предметных полномочий. */
static int apply_tail(sqlite3* db, const struct admin_log_frame* frames, const struct admin_log_entry* entries, size_t count,
    const struct admin_log_projection* projection) {
    sqlite3_stmt *archive = NULL, *chain = NULL;
    int rc = sqlite3_prepare_v2(db, "INSERT INTO group_admin_records VALUES(?1,?2,?3,?4)"
        " ON CONFLICT(group_id,signature) DO UPDATE SET wire=excluded.wire"
        " WHERE wire=excluded.wire AND signer=excluded.signer", -1, &archive, NULL);
    if (!rc) rc = sqlite3_prepare_v2(db, "INSERT INTO group_admin_chain VALUES(?1,?2,?3,?4,?5)", -1, &chain, NULL);
    for (size_t i = 0; !rc && i < count; i++) {
        const struct admin_log_entry* entry = &entries[i];
        const struct admin_log_record* r = &entry->record;
        rc = projection->apply(db, r, projection->context);
        if (!rc) rc = sqlite3_bind_blob(archive, 1, r->group, 32, SQLITE_STATIC);
        if (!rc) rc = sqlite3_bind_blob(archive, 2, r->signature, 64, SQLITE_STATIC);
        if (!rc) rc = sqlite3_bind_blob(archive, 3, r->signer, 32, SQLITE_STATIC);
        if (!rc) rc = sqlite3_bind_blob(archive, 4, frames[i].data, (int)frames[i].size, SQLITE_STATIC);
        if (!rc) rc = done(archive);
        if (!rc && sqlite3_changes(db) != 1) rc = SQLITE_CONSTRAINT;
        if (!rc) rc = sqlite3_reset(archive);
        if (!rc) rc = bind_group(chain, r->group, r->seq);
        if (!rc) rc = sqlite3_bind_blob(chain, 3, r->signature, 64, SQLITE_STATIC);
        if (!rc) rc = sqlite3_bind_int64(chain, 4, (sqlite3_int64)entry->unit_start);
        if (!rc) rc = sqlite3_bind_int(chain, 5, entry->boundary);
        if (!rc) rc = done(chain);
        if (!rc) rc = sqlite3_reset(chain);
        if (rc) DEBUG_WARN(DEBUG_CATEGORY_GROUP, "admin log apply failed seq=%llu action=%u rc=%d",
                           (unsigned long long)r->seq, r->action, rc);
    }
    rc = finish(archive, rc);
    return finish(chain, rc);
}

int admin_log_update(sqlite3* db, const uint8_t group[32], uint64_t common, const struct admin_log_frame* frames, size_t count,
    const struct admin_log_projection* projection, int* changed) {
    if (changed) *changed = 0;
    if (!db || sqlite3_get_autocommit(db) || !group || !frames || !count || common > INT64_MAX || count > INT64_MAX - common ||
        count > SIZE_MAX / sizeof(struct admin_log_entry) || !projection || !projection->apply || !projection->undo || !changed) {
        DEBUG_ERROR(DEBUG_CATEGORY_GROUP, "admin log update requires valid tail, projection and WRITE");
        return SQLITE_MISUSE;
    }
    struct admin_log_head head;
    int rc = admin_log_head(db, group, &head);
    if (!rc && common > head.seq) rc = SQLITE_NOTFOUND;
    struct admin_log_entry* entries = rc ? NULL : u_malloc(count * sizeof(*entries));
    if (!rc && !entries) rc = SQLITE_NOMEM;
    size_t shared = 0;
    int preference = 0;
    const char* stage = "validate";
    if (!rc) rc = check_tail(db, group, common, &head, frames, count, entries, &shared, &preference);
    if (!rc && preference > 0) {
        stage = "savepoint";
        rc = sqlite3_exec(db, "SAVEPOINT admin_log_update", NULL, NULL, NULL);
        if (!rc) {
            stage = "undo";
            if (common + shared < head.seq) {
                if (projection->preserve) rc = projection->preserve(db, group, common + shared);
                if (!rc) rc = undo_tail(db, group, common + shared, projection);
            }
            if (!rc) {
                stage = "apply";
                rc = apply_tail(db, frames + shared, entries + shared, count - shared, projection);
            }
            if (!rc) {
                stage = "release";
                rc = sqlite3_exec(db, "RELEASE admin_log_update", NULL, NULL, NULL);
            }
            if (rc) {
                int rollback = sqlite3_exec(db, "ROLLBACK TO admin_log_update; RELEASE admin_log_update", NULL, NULL, NULL);
                if (rollback) DEBUG_ERROR(DEBUG_CATEGORY_GROUP, "admin log savepoint rollback failed rc=%d", rollback);
            }
        }
        if (!rc) {
            *changed = 1;
            DEBUG_DEBUG(DEBUG_CATEGORY_GROUP, "admin log staged group=%s common=%llu removed=%llu added=%zu",
                sc_public_key_hex(group, (char[65]){0}), (unsigned long long)(common + shared),
                (unsigned long long)(head.seq - common - shared), count - shared);
        }
    }
    u_free(entries);
    if (rc) DEBUG_WARN(DEBUG_CATEGORY_GROUP, "admin log update rejected group=%s common=%llu count=%zu stage=%s rc=%d",
                        sc_public_key_hex(group, (char[65]){0}), (unsigned long long)common, count, stage, rc);
    return rc;
}
