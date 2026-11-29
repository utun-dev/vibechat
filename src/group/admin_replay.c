#include "admin_replay.h"
#include "admin_state.h"
#include "../transport_layer/secure_channel.h"
#include "../../lib/debug_config.h"
#include "../../lib/mem.h"
#include <limits.h>
#include <string.h>

struct replay_unit {
    uint8_t first[64], last[64];
    uint64_t first_seq, last_seq;
    int proof;
};

static int finish(sqlite3_stmt* stmt, int rc) {
    int final = sqlite3_finalize(stmt);
    return rc == SQLITE_OK || rc == SQLITE_DONE ? final : rc;
}

static int is_removal(unsigned action) {
    return action == ADMIN_LOG_LEAVE || action == ADMIN_LOG_EXCLUDE;
}

int admin_replay_archive(sqlite3* db, const struct admin_log_record* original, const struct admin_log_frame* frame) {
    sqlite3_stmt* stmt = NULL;
    int rc = sqlite3_prepare_v2(db, "INSERT INTO group_admin_records VALUES(?1,?2,?3,?4)"
        " ON CONFLICT(group_id,signature) DO UPDATE SET wire=excluded.wire WHERE wire=excluded.wire AND signer=excluded.signer", -1, &stmt, NULL);
    if (!rc) rc = sqlite3_bind_blob(stmt, 1, original->group, 32, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_blob(stmt, 2, original->signature, 64, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_blob(stmt, 3, original->signer, 32, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_blob(stmt, 4, frame->data, (int)frame->size, SQLITE_STATIC);
    if (!rc) rc = sqlite3_step(stmt);
    if (rc == SQLITE_DONE && sqlite3_changes(db) != 1) rc = SQLITE_CORRUPT;
    return finish(stmt, rc);
}

static int enqueue(sqlite3_stmt* stmt, const uint8_t group[32], const struct replay_unit* unit) {
    int rc = sqlite3_bind_blob(stmt, 1, group, 32, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_blob(stmt, 2, unit->first, 64, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_blob(stmt, 3, unit->last, 64, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_int64(stmt, 4, (sqlite3_int64)unit->first_seq);
    if (!rc) rc = sqlite3_bind_int64(stmt, 5, (sqlite3_int64)unit->last_seq);
    if (!rc) rc = sqlite3_bind_int(stmt, 6, unit->proof);
    if (!rc) rc = sqlite3_step(stmt);
    int reset = sqlite3_reset(stmt);
    sqlite3_clear_bindings(stmt);
    return rc == SQLITE_DONE ? reset : rc;
}

int admin_replay_capture(sqlite3* db, const uint8_t group[32], uint64_t boundary) {
    sqlite3_stmt *tail = NULL, *pending = NULL;
    int rc = sqlite3_prepare_v2(db, "SELECT r.wire FROM group_admin_chain c JOIN group_admin_records r USING(group_id,signature)"
        " WHERE c.group_id=?1 AND c.seq>?2 ORDER BY c.seq", -1, &tail, NULL);
    if (!rc) rc = sqlite3_prepare_v2(db, "INSERT INTO group_admin_replay VALUES(?1,?2,?3,?4,?5,?6) ON CONFLICT DO NOTHING",
        -1, &pending, NULL);
    if (!rc) rc = sqlite3_bind_blob(tail, 1, group, 32, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_int64(tail, 2, (sqlite3_int64)boundary);
    struct replay_unit transaction = {0};
    int portable = 0;
    unsigned queued = 0;
    if (!rc) while ((rc = sqlite3_step(tail)) == SQLITE_ROW) {
        struct admin_log_frame frame = {sqlite3_column_blob(tail, 0), (size_t)sqlite3_column_bytes(tail, 0)}, nested = {0};
        struct admin_log_record row, original;
        rc = admin_log_decode(&frame, group, &row);
        if (!rc && (row.action == ADMIN_LOG_BEGIN || row.action == ADMIN_LOG_END || row.action == ADMIN_LOG_TRANSFER))
            rc = admin_transfer_decode(db, &row, &nested, &original);
        const struct admin_log_record* r = nested.data ? &original : &row;
        if (!rc && row.action == ADMIN_LOG_BEGIN) {
            transaction.first_seq = r->seq;
            memcpy(transaction.first, r->signature, 64);
            portable = 1;
        } else if (!rc && row.action == ADMIN_LOG_END) {
            if (portable) {
                transaction.last_seq = r->seq;
                memcpy(transaction.last, r->signature, 64);
                rc = enqueue(pending, group, &transaction);
                if (!rc) queued++;
            }
        } else if (!rc) {
            int proof = r->action == ADMIN_LOG_PROOF;
            int removal = is_removal(r->action);
            if (row.tx_start && !removal) portable = 0;
            if (proof || (removal && !row.tx_start)) {
                struct replay_unit unit = {.first_seq=r->seq,.last_seq=r->seq,.proof=proof};
                memcpy(unit.first, r->signature, 64);
                memcpy(unit.last, r->signature, 64);
                rc = enqueue(pending, group, &unit);
                if (!rc) queued++;
            }
        }
        u_free((void*)nested.data);
        if (rc) break;
    }
    rc = finish(pending, finish(tail, rc));
    if (rc || queued) DEBUG_DEBUG(DEBUG_CATEGORY_GROUP, "admin replay capture group=%s boundary=%llu candidates=%u rc=%d",
        sc_public_key_hex(group, (char[65]){0}), (unsigned long long)boundary, queued, rc);
    return rc;
}

static int next_unit(sqlite3* db, const uint8_t group[32], struct replay_unit* unit, int* found) {
    sqlite3_stmt* stmt = NULL;
    int rc = sqlite3_prepare_v2(db, "SELECT first_sig,last_sig,first_seq,last_seq,proof FROM group_admin_replay"
        " WHERE group_id=?1 ORDER BY proof DESC,first_seq,last_sig LIMIT 1", -1, &stmt, NULL);
    if (!rc) rc = sqlite3_bind_blob(stmt, 1, group, 32, SQLITE_STATIC);
    if (!rc) rc = sqlite3_step(stmt);
    *found = rc == SQLITE_ROW;
    if (*found) {
        if (sqlite3_column_bytes(stmt, 0) != 64 || sqlite3_column_bytes(stmt, 1) != 64) rc = SQLITE_CORRUPT;
        else {
            memcpy(unit->first, sqlite3_column_blob(stmt, 0), 64);
            memcpy(unit->last, sqlite3_column_blob(stmt, 1), 64);
            unit->first_seq = (uint64_t)sqlite3_column_int64(stmt, 2);
            unit->last_seq = (uint64_t)sqlite3_column_int64(stmt, 3);
            unit->proof = sqlite3_column_int(stmt, 4);
            rc = SQLITE_OK;
        }
    }
    return finish(stmt, rc);
}

static int remove_unit(sqlite3* db, const uint8_t group[32], const struct replay_unit* unit) {
    sqlite3_stmt* stmt = NULL;
    int rc = sqlite3_prepare_v2(db, "DELETE FROM group_admin_replay WHERE group_id=?1 AND last_sig=?2", -1, &stmt, NULL);
    if (!rc) rc = sqlite3_bind_blob(stmt, 1, group, 32, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_blob(stmt, 2, unit->last, 64, SQLITE_STATIC);
    if (!rc) rc = sqlite3_step(stmt);
    return finish(stmt, rc);
}

/* В архиве читаем нужную транзакцию по её подписям, без поиска по префиксу или по другим веткам. */
static int load_unit(sqlite3* db, const uint8_t group[32], const struct replay_unit* unit, struct admin_log_frame* frames, size_t count) {
    sqlite3_stmt* stmt = NULL;
    int rc = sqlite3_prepare_v2(db, "SELECT wire FROM group_admin_records WHERE group_id=?1 AND signature=?2", -1, &stmt, NULL);
    if (!rc) rc = sqlite3_bind_blob(stmt, 1, group, 32, SQLITE_STATIC);
    uint8_t signature[64];
    memcpy(signature, unit->last, 64);
    for (size_t i = count; !rc && i; i--) {
        rc = sqlite3_bind_blob(stmt, 2, signature, 64, SQLITE_TRANSIENT);
        if (!rc) rc = sqlite3_step(stmt);
        if (rc != SQLITE_ROW) { if (rc == SQLITE_DONE) rc = SQLITE_CORRUPT; break; }
        struct admin_log_frame source = {sqlite3_column_blob(stmt, 0), (size_t)sqlite3_column_bytes(stmt, 0)};
        struct admin_log_record r;
        rc = admin_log_decode(&source, group, &r);
        if (!rc && (r.seq != unit->first_seq + i - 1 || memcmp(r.signature, signature, 64) ||
            (i == 1 && memcmp(r.signature, unit->first, 64)))) rc = SQLITE_CORRUPT;
        if (rc) break;
        uint8_t* wire = u_malloc(source.size);
        if (!wire) { rc = SQLITE_NOMEM; break; }
        memcpy(wire, source.data, source.size);
        frames[i - 1] = (struct admin_log_frame){wire, source.size};
        memcpy(signature, r.prev_signature, 64);
        rc = sqlite3_reset(stmt);
    }
    return finish(stmt, rc);
}

static int sign_replay(const struct admin_log_record* original, const struct admin_log_frame* frame, const struct admin_log_head* prev,
    uint64_t start, const uint8_t signer[32], const uint8_t seed[32], uint64_t timestamp, struct admin_log_frame* out) {
    if (prev->seq == INT64_MAX) return SQLITE_FULL;
    struct admin_log_record row = *original;
    row.seq = prev->seq + 1;
    row.prev_seq = prev->seq;
    row.timestamp = timestamp;
    row.tx_start = start;
    memcpy(row.signer, signer, 32);
    memcpy(row.prev_signature, prev->signature, 64);
    char* wrapped = NULL;
    if (original->action != ADMIN_LOG_PROOF) {
        static const char hex[] = "0123456789abcdef";
        if (frame->size > ADMIN_LOG_ORIGINAL_FRAME_MAX) return SQLITE_CORRUPT;
        row.body_size = 2 * frame->size + 13;
        wrapped = u_malloc(row.body_size);
        if (!wrapped) return SQLITE_NOMEM;
        memcpy(wrapped, "{\"record\":\"", 11);
        for (size_t i = 0; i < frame->size; i++) {
            wrapped[11 + 2 * i] = hex[frame->data[i] >> 4];
            wrapped[12 + 2 * i] = hex[frame->data[i] & 15];
        }
        memcpy(wrapped + row.body_size - 2, "\"}", 2);
        row.body = (const uint8_t*)wrapped;
        if (is_removal(row.action)) row.action = ADMIN_LOG_TRANSFER;
    }
    size_t bytes = ADMIN_LOG_HEADER_SIZE + row.body_size + ADMIN_LOG_SIGNATURE_SIZE;
    uint8_t* wire = u_malloc(bytes);
    int rc = wire ? admin_log_sign(&row, seed, wire, &bytes) : SQLITE_NOMEM;
    u_free(wrapped);
    if (rc) u_free(wire);
    else *out = (struct admin_log_frame){wire, bytes};
    return rc;
}

int admin_replay_transfer(sqlite3* db, const struct admin_log_record* original, const struct admin_log_frame* frame,
    const uint8_t signer[32], const uint8_t seed[32], uint64_t timestamp, int* changed) {
    struct admin_log_head head;
    struct admin_log_frame replay = {0};
    int rc = admin_log_head(db, original->group, &head);
    if (!rc) rc = sign_replay(original, frame, &head, 0, signer, seed, timestamp, &replay);
    if (!rc) rc = admin_state_update(db, original->group, head.seq, &replay, 1, changed);
    u_free((void*)replay.data);
    return rc;
}

static int apply_unit(sqlite3* db, const uint8_t group[32], const struct replay_unit* unit, const uint8_t signer[32],
    const uint8_t seed[32], uint64_t timestamp, int* changed) {
    uint64_t length = unit->last_seq - unit->first_seq + 1;
    if (!length || length > UINT32_MAX / (2 * sizeof(struct admin_log_frame))) return SQLITE_TOOBIG;
    size_t count = (size_t)length;
    struct admin_log_frame* originals = u_calloc(2 * count, sizeof(*originals));
    if (!originals) return SQLITE_NOMEM;
    struct admin_log_frame* replay = originals + count;
    struct admin_log_head prev;
    int rc = admin_log_head(db, group, &prev);
    if (!rc) rc = load_unit(db, group, unit, originals, count);
    uint64_t base = rc ? 0 : prev.seq;
    for (size_t i = 0; !rc && i < count; i++) {
        struct admin_log_record original;
        rc = admin_log_decode(&originals[i], group, &original);
        if (!rc && unit->proof) {
            struct admin_member_state target;
            uint64_t invalid_from = 0;
            rc = admin_state_member(db, group, original.subject, &target);
            if (!rc && target.banned) {
                rc = admin_state_proof_cut(db, &original, &invalid_from);
                if (!rc && target.invalid_from <= invalid_from) break;
            }
        }
        if (!rc) rc = sign_replay(&original, &originals[i], &prev, count > 1 ? base + 1 : 0, signer, seed, timestamp, &replay[i]);
        if (!rc) {
            prev.seq++;
            memcpy(prev.signature, replay[i].data + replay[i].size - 64, 64);
        }
    }
    if (!rc && prev.seq > base) rc = admin_state_update(db, group, base, replay, count, changed);
    for (size_t i = 0; i < 2 * count; i++) u_free((void*)originals[i].data);
    u_free(originals);
    return rc;
}

int admin_state_replay(sqlite3* db, const uint8_t group[32], const uint8_t signer[32], const uint8_t seed[32],
    uint64_t timestamp, int* appended) {
    if (!db || sqlite3_get_autocommit(db) || !group || !signer || !seed || !timestamp || !appended || !memcmp(group, signer, 32)) {
        DEBUG_ERROR(DEBUG_CATEGORY_GROUP, "admin replay requires WRITE and personal signer");
        return SQLITE_MISUSE;
    }
    *appended = 0;
    int rc;
    for (;;) {
        struct replay_unit unit;
        int found;
        rc = next_unit(db, group, &unit, &found);
        if (rc || !found) break;
        struct admin_member_state witness;
        rc = admin_state_member(db, group, signer, &witness);
        if (rc || !witness.active) {
            if (!rc) DEBUG_DEBUG(DEBUG_CATEGORY_GROUP, "admin replay deferred after loss of access group=%s seq=%llu",
                sc_public_key_hex(group, (char[65]){0}), (unsigned long long)unit.first_seq);
            break;
        }
        int changed = 0;
        rc = apply_unit(db, group, &unit, signer, seed, timestamp, &changed);
        if (rc && (unit.proof || (rc != SQLITE_AUTH && rc != SQLITE_CONSTRAINT))) break;
        DEBUG_DEBUG(DEBUG_CATEGORY_GROUP, "admin replay decided group=%s source=%llu..%llu proof=%d changed=%d rc=%d",
            sc_public_key_hex(group, (char[65]){0}), (unsigned long long)unit.first_seq, (unsigned long long)unit.last_seq, unit.proof, changed, rc);
        rc = remove_unit(db, group, &unit);
        if (rc) break;
        *appended |= changed;
    }
    if (rc) DEBUG_WARN(DEBUG_CATEGORY_GROUP, "admin replay failed group=%s rc=%d", sc_public_key_hex(group, (char[65]){0}), rc);
    return rc;
}
