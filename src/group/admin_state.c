#include "admin_state.h"
#include "admin_replay.h"
#include "member_log.h"
#include "../chat/member_sync.h"
#include "../chat/db_sync.h"
#include "../transport_layer/secure_channel.h"
#include "../../lib/debug_config.h"
#include "../../lib/mem.h"
#include "../../lib/strbuf.h"
#include <limits.h>
#include <openssl/evp.h>
#include <stdio.h>
#include <string.h>

enum state_kind { STATE_MEMBER = 1, STATE_POLICY, STATE_INFO, STATE_AVATAR, STATE_MODERATION, STATE_JOIN_ATTEMPT };

struct transfer_context {
    uint64_t start, last;
    uint8_t signer[32], signature[64];
    uint64_t cutoff_tx;
    unsigned cutoff_policy;
};

#define JOIN_CONSENT_SIZE 120u

static int join_consent_message(const uint8_t group[32], const uint8_t inviter[32], const uint8_t guest[32], uint64_t attempt,
    uint8_t message[JOIN_CONSENT_SIZE]) {
    static const uint8_t domain[16] = "utun.join.try.v1";
    if (!group || !inviter || !guest || !attempt) {
        DEBUG_WARN(DEBUG_CATEGORY_GROUP, "admin JOIN consent requires group, inviter, guest and nonzero attempt");
        return SQLITE_MISUSE;
    }
    memcpy(message, domain, sizeof(domain));
    memcpy(message + 16, group, 32);
    memcpy(message + 48, inviter, 32);
    memcpy(message + 80, guest, 32);
    for (unsigned i = 0; i < 8; i++) message[112 + i] = (uint8_t)(attempt >> ((7 - i) * 8));
    return SQLITE_OK;
}

int admin_join_consent_sign(const uint8_t group[32], const uint8_t inviter[32], const uint8_t guest[32],
    const uint8_t guest_seed[32], struct admin_join_consent* consent) {
    uint8_t message[JOIN_CONSENT_SIZE];
    int rc = guest_seed && consent ? join_consent_message(group, inviter, guest, consent->attempt, message) : SQLITE_MISUSE;
    if (rc || sc_ed25519_sign(guest_seed, message, sizeof(message), consent->signature) != SC_OK) {
        DEBUG_ERROR(DEBUG_CATEGORY_GROUP, "admin JOIN consent signing failed rc=%d", rc);
        return rc ? rc : SQLITE_ERROR;
    }
    return SQLITE_OK;
}

int admin_join_consent_verify(const uint8_t group[32], const uint8_t inviter[32], const uint8_t guest[32],
    const struct admin_join_consent* consent) {
    uint8_t message[JOIN_CONSENT_SIZE];
    int rc = consent ? join_consent_message(group, inviter, guest, consent->attempt, message) : SQLITE_MISUSE;
    if (rc || sc_ed25519_verify(guest, message, sizeof(message), consent->signature) != SC_OK) {
        DEBUG_WARN(DEBUG_CATEGORY_GROUP, "admin JOIN consent rejected attempt=%016llx guest=%s rc=%d",
            (unsigned long long)(consent ? consent->attempt : 0), sc_public_key_hex(guest, (char[65]){0}), rc ? rc : SQLITE_AUTH);
        return rc ? rc : SQLITE_AUTH;
    }
    return SQLITE_OK;
}

static int finish(sqlite3_stmt* stmt, int rc) {
    int final = sqlite3_finalize(stmt);
    return rc ? rc : final;
}

static int done(sqlite3_stmt* stmt) {
    int rc = sqlite3_step(stmt);
    return rc == SQLITE_DONE ? SQLITE_OK : rc;
}

static int state_bind(sqlite3_stmt* stmt, const uint8_t group[32], int kind, const uint8_t subject[32]) {
    int rc = sqlite3_bind_blob(stmt, 1, group, 32, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_int(stmt, 2, kind);
    if (!rc) rc = sqlite3_bind_blob(stmt, 3, subject, 32, SQLITE_STATIC);
    return rc;
}

/* Сохранить прежнее значение и применить новое в транзакции журнала. */
static int state_save(sqlite3* db, const struct admin_log_record* r, int kind, const uint8_t subject[32],
    const char* value, size_t size) {
    sqlite3_stmt* stmt = NULL;
    int rc = sqlite3_prepare_v2(db, "INSERT INTO group_admin_undo(group_id,kind,subject,seq,value) VALUES("
        "?1,?2,?3,?4,(SELECT value FROM group_admin_state WHERE group_id=?1 AND kind=?2 AND subject=?3))", -1, &stmt, NULL);
    if (!rc) rc = state_bind(stmt, r->group, kind, subject);
    if (!rc) rc = sqlite3_bind_int64(stmt, 4, (sqlite3_int64)r->seq);
    if (!rc) rc = done(stmt);
    rc = finish(stmt, rc);
    if (rc) return rc;
    stmt = NULL;
    rc = sqlite3_prepare_v2(db, "INSERT INTO group_admin_state VALUES(?1,?2,?3,?4)"
        " ON CONFLICT(group_id,kind,subject) DO UPDATE SET value=excluded.value", -1, &stmt, NULL);
    if (!rc) rc = state_bind(stmt, r->group, kind, subject);
    if (!rc) rc = sqlite3_bind_text(stmt, 4, value, (int)size, SQLITE_STATIC);
    if (!rc) rc = done(stmt);
    return finish(stmt, rc);
}

static int chat_grants_undo(sqlite3* db, const struct admin_log_record* r);
static int mark_moderation(sqlite3* db, const struct admin_log_record* r);
static int mark_proof(sqlite3* db, const struct admin_log_record* r, uint64_t invalid_from);
static int chat_group(sqlite3* db, const uint8_t group[32], int* chat) {
    sqlite3_stmt* stmt = NULL;
    int rc = sqlite3_prepare_v2(db, "SELECT coalesce(group_type='chat',0) FROM channels WHERE ed25519_pubkey=?1", -1, &stmt, NULL);
    if (!rc) rc = sqlite3_bind_blob(stmt, 1, group, 32, SQLITE_STATIC);
    if (!rc) rc = sqlite3_step(stmt);
    if (rc == SQLITE_ROW) {
        *chat = sqlite3_column_int(stmt, 0);
        rc = SQLITE_OK;
    }
    return finish(stmt, rc);
}

/* Восстановить состояние непосредственно перед этой административной записью. */
static int state_undo(sqlite3* db, const struct admin_log_record* r, void* context) {
    (void)context;
    int rc = chat_grants_undo(db, r);
    if (!rc && (r->action == ADMIN_LOG_MESSAGE_EDIT || r->action == ADMIN_LOG_MESSAGE_DELETE)) rc = mark_moderation(db, r);
    if (!rc && r->action == ADMIN_LOG_PROOF) {
        uint64_t invalid_from;
        rc = admin_state_proof_cut(db, r, &invalid_from);
        if (!rc) rc = mark_proof(db, r, invalid_from);
    }
    const char* queries[] = {
        "DELETE FROM group_admin_state WHERE (group_id,kind,subject) IN(SELECT group_id,kind,subject FROM group_admin_undo"
        " WHERE group_id=?1 AND seq=?2 AND value IS NULL)",
        "INSERT INTO group_admin_state SELECT group_id,kind,subject,value FROM group_admin_undo"
        " WHERE group_id=?1 AND seq=?2 AND value IS NOT NULL"
        " ON CONFLICT(group_id,kind,subject) DO UPDATE SET value=excluded.value",
        "DELETE FROM group_admin_undo WHERE group_id=?1 AND seq=?2"
    };
    for (unsigned i = 0; !rc && i < sizeof(queries) / sizeof(queries[0]); i++) {
        sqlite3_stmt* stmt = NULL;
        rc = sqlite3_prepare_v2(db, queries[i], -1, &stmt, NULL);
        if (!rc) rc = sqlite3_bind_blob(stmt, 1, r->group, 32, SQLITE_STATIC);
        if (!rc) rc = sqlite3_bind_int64(stmt, 2, (sqlite3_int64)r->seq);
        if (!rc) rc = done(stmt);
        rc = finish(stmt, rc);
    }
    return rc;
}

static void format_hex(const uint8_t* input, size_t size, char* output) {
    static const char digits[] = "0123456789abcdef";
    for (size_t i = 0; i < size; i++) {
        output[i * 2] = digits[input[i] >> 4];
        output[i * 2 + 1] = digits[input[i] & 15];
    }
    output[size * 2] = 0;
}

int admin_state_member(sqlite3* db, const uint8_t group[32], const uint8_t subject[32], struct admin_member_state* out) {
    sqlite3_stmt* stmt = NULL;
    struct admin_member_state result = {0};
    int rc = !db || !group || !subject || !out ? SQLITE_MISUSE : sqlite3_prepare_v2(db,
        "SELECT json_extract(value,'$[0]'),json_extract(value,'$[1]'),json_extract(value,'$[2]'),"
        "json_extract(value,'$[3]'),json_extract(value,'$[4]'),json_extract(value,'$[5]'),"
        "json_extract(value,'$[6]'),json_extract(value,'$[7]'),json_extract(value,'$[8]'),json_extract(value,'$[9]')"
        " FROM group_admin_state WHERE group_id=?1 AND kind=?2 AND subject=?3", -1, &stmt, NULL);
    if (!rc) rc = state_bind(stmt, group, STATE_MEMBER, subject);
    if (!rc) rc = sqlite3_step(stmt);
    if (rc == SQLITE_ROW) {
        const char* join = (const char*)sqlite3_column_text(stmt, 0);
        if (!join || sqlite3_column_bytes(stmt, 0) != 128 || sc_hex_to_binary(join, result.join, 64)) rc = SQLITE_CORRUPT;
        else {
            result.active = sqlite3_column_int(stmt, 1);
            result.verified = sqlite3_column_int(stmt, 2);
            result.supernode = sqlite3_column_int(stmt, 3);
            result.storage = sqlite3_column_int(stmt, 4);
            result.banned = sqlite3_column_int(stmt, 5);
            result.owner_rights = (unsigned)sqlite3_column_int(stmt, 6);
            result.delegated_rights = (unsigned)sqlite3_column_int(stmt, 7);
            result.denied = (unsigned)sqlite3_column_int(stmt, 8);
            result.invalid_from = (uint64_t)sqlite3_column_int64(stmt, 9);
            rc = SQLITE_OK;
        }
    } else if (rc == SQLITE_DONE) rc = SQLITE_OK;
    rc = finish(stmt, rc);
    if (!rc) *out = result;
    else DEBUG_ERROR(DEBUG_CATEGORY_GROUP, "admin projection member read failed rc=%d", rc);
    return rc;
}

int admin_state_policy(sqlite3* db, const uint8_t group[32], unsigned* flags) {
    sqlite3_stmt* stmt = NULL;
    int rc = !db || !group || !flags ? SQLITE_MISUSE : sqlite3_prepare_v2(db,
        "SELECT json_extract(value,'$') FROM group_admin_state WHERE group_id=?1 AND kind=?2 AND subject=?3", -1, &stmt, NULL);
    if (!rc) rc = state_bind(stmt, group, STATE_POLICY, group);
    if (!rc) rc = sqlite3_step(stmt);
    int value = 0;
    if (rc == SQLITE_ROW) { value = sqlite3_column_int(stmt, 0); rc = SQLITE_OK; }
    else if (rc == SQLITE_DONE) rc = SQLITE_NOTFOUND;
    rc = finish(stmt, rc);
    if (!rc) *flags = (unsigned)value;
    else if (rc != SQLITE_NOTFOUND) DEBUG_ERROR(DEBUG_CATEGORY_GROUP, "admin projection policy read failed rc=%d", rc);
    return rc;
}

static int member_save(sqlite3* db, const struct admin_log_record* r, const struct admin_member_state* m) {
    char join[129], json[224];
    format_hex(m->join, sizeof(m->join), join);
    int size = snprintf(json, sizeof(json), "[\"%s\",%d,%d,%d,%d,%d,%u,%u,%u,%llu]", join, m->active, m->verified,
        m->supernode, m->storage, m->banned, m->owner_rights, m->delegated_rights, m->denied, (unsigned long long)m->invalid_from);
    return size > 0 && (size_t)size < sizeof(json) ? state_save(db, r, STATE_MEMBER, r->subject, json, (size_t)size) : SQLITE_TOOBIG;
}

static int policy_save(sqlite3* db, const struct admin_log_record* r, unsigned flags) {
    char json[16];
    int size = snprintf(json, sizeof(json), "%u", flags);
    return size > 0 && (size_t)size < sizeof(json) ? state_save(db, r, STATE_POLICY, r->group, json, (size_t)size) : SQLITE_TOOBIG;
}

static unsigned chat_rights(const struct admin_member_state* member, unsigned flags) {
    if (!member->active || member->banned) return 0;
    unsigned rights = member->verified || !(flags & ADMIN_POLICY_VERIFIED_WRITE) ? ADMIN_CHAT_WRITE : 0;
    if (flags & ADMIN_POLICY_EDIT_OWN) rights |= ADMIN_CHAT_EDIT;
    if (flags & ADMIN_POLICY_DELETE_OWN) rights |= ADMIN_CHAT_DELETE;
    return rights;
}

static int mark_grant_change(sqlite3* db, const struct admin_log_record* r) {
    const char* sql = "INSERT OR IGNORE INTO chat_dirty_messages SELECT b.group_id,b.scope_id,b.feedback_author,b.feedback_kind FROM chat_grants g JOIN chat_action_scopes b"
          " ON b.group_id=g.group_id AND b.member_id=g.member_id AND b.grant_id=g.grant_id"
          " WHERE g.group_id=?1 AND (g.opened=?2 OR (g.closed=?2 AND b.seq>g.to_seq))";
    sqlite3_stmt* stmt = NULL;
    int rc = sqlite3_prepare_v2(db, sql, -1, &stmt, NULL);
    if (!rc) rc = sqlite3_bind_blob(stmt, 1, r->group, 32, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_int64(stmt, 2, (sqlite3_int64)r->seq);
    if (!rc) rc = done(stmt);
    return finish(stmt, rc);
}

static int chat_grants_undo(sqlite3* db, const struct admin_log_record* r) {
    int rc = mark_grant_change(db, r);
    const char* sql[] = {
        "DELETE FROM chat_grants WHERE group_id=?1 AND opened=?2",
        "UPDATE chat_grants SET closed=NULL,to_seq=NULL,to_hash=NULL WHERE group_id=?1 AND closed=?2"
    };
    for (unsigned i = 0; !rc && i < sizeof(sql) / sizeof(sql[0]); i++) {
        sqlite3_stmt* stmt = NULL;
        rc = sqlite3_prepare_v2(db, sql[i], -1, &stmt, NULL);
        if (!rc) rc = sqlite3_bind_blob(stmt, 1, r->group, 32, SQLITE_STATIC);
        if (!rc) rc = sqlite3_bind_int64(stmt, 2, (sqlite3_int64)r->seq);
        if (!rc) rc = done(stmt);
        rc = finish(stmt, rc);
    }
    return rc;
}

/* Новое право связано с подписью выдачи и конкретным видом личного действия. */
static int chat_grant_change(sqlite3* db, const struct admin_log_record* r, unsigned before, unsigned after,
    uint64_t cutoff, const uint8_t* hash) {
    int rc = SQLITE_OK;
    for (unsigned right = ADMIN_CHAT_WRITE; !rc && right <= ADMIN_CHAT_DELETE; right <<= 1) {
        if (!((before ^ after) & right)) continue;
        int open = (after & right) != 0;
        uint8_t id[32];
        if (open) {
            uint8_t seed[97];
            memcpy(seed, r->signature, 64);
            memcpy(seed + 64, r->subject, 32);
            seed[96] = right;
            if (EVP_Digest(seed, sizeof(seed), id, NULL, EVP_sha256(), NULL) != 1) return SQLITE_ERROR;
        }
        sqlite3_stmt* stmt = NULL;
        const char* sql = open
            ? "INSERT INTO chat_grants(group_id,member_id,right,opened,from_seq,from_hash,grant_id) VALUES(?1,?2,?3,?4,?5,?6,?7)"
            : "UPDATE chat_grants SET closed=?4,to_seq=?5,to_hash=?6 WHERE group_id=?1 AND member_id=?2 AND right=?3 AND closed IS NULL";
        rc = sqlite3_prepare_v2(db, sql, -1, &stmt, NULL);
        if (!rc) rc = sqlite3_bind_blob(stmt, 1, r->group, 32, SQLITE_STATIC);
        if (!rc) rc = sqlite3_bind_blob(stmt, 2, r->subject, 32, SQLITE_STATIC);
        if (!rc) rc = sqlite3_bind_int(stmt, 3, right);
        if (!rc) rc = sqlite3_bind_int64(stmt, 4, (sqlite3_int64)r->seq);
        if (!rc) rc = sqlite3_bind_int64(stmt, 5, (sqlite3_int64)cutoff);
        if (!rc) rc = hash ? sqlite3_bind_blob(stmt, 6, hash, 32, SQLITE_STATIC) : sqlite3_bind_null(stmt, 6);
        if (!rc && open) rc = sqlite3_bind_blob(stmt, 7, id, 32, SQLITE_STATIC);
        if (!rc) rc = done(stmt);
        if (!rc && sqlite3_changes(db) != 1) rc = SQLITE_CONSTRAINT;
        rc = finish(stmt, rc);
    }
    if (!rc && before != after) rc = mark_grant_change(db, r);
    if (rc) DEBUG_WARN(DEBUG_CATEGORY_GROUP, "CHAT grant transition ch=%s author=%s seq=%llu before=%u after=%u rc=%d",
        sc_public_key_hex(r->group, (char[65]){0}), sc_public_key_hex(r->subject, (char[65]){0}),
        (unsigned long long)r->seq, before, after, rc);
    return rc;
}

static const char chat_grant_columns[] = "SELECT g.grant_id,g.from_seq,g.from_hash,g.to_seq,g.to_hash,"
    " coalesce(json_extract(m.value,'$[9]'),0),coalesce(json_extract(m.value,'$[1]'),0),coalesce(f.seq,0)"
    " FROM chat_grants g JOIN channels c ON c.ed25519_pubkey=g.group_id"
    " JOIN group_admin_state m ON m.group_id=g.group_id AND m.kind=1 AND m.subject=g.member_id"
    " LEFT JOIN member_faults f ON f.group_id=g.group_id AND f.member_id=g.member_id"
    " WHERE c.channel_id=?1 AND g.member_id=?2 AND g.right=?3";

static int chat_grant_read(sqlite3* db, const char* channel, const uint8_t member[32], unsigned right, uint64_t seq,
    const uint8_t* expected, uint8_t* out) {
    char sql[768];
    snprintf(sql, sizeof(sql), "%s%s", chat_grant_columns, expected ? " AND g.grant_id=?4" : " AND g.closed IS NULL");
    sqlite3_stmt* stmt = NULL;
    int rc = sqlite3_prepare_v2(db, sql, -1, &stmt, NULL);
    if (!rc) rc = sqlite3_bind_text(stmt, 1, channel, -1, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_blob(stmt, 2, member, 32, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_int(stmt, 3, right);
    if (!rc && expected) rc = sqlite3_bind_blob(stmt, 4, expected, 32, SQLITE_STATIC);
    if (!rc) rc = sqlite3_step(stmt);
    int allowed = 0;
    if (rc == SQLITE_ROW) {
        uint64_t start = (uint64_t)sqlite3_column_int64(stmt, 1);
        uint64_t end = (uint64_t)sqlite3_column_int64(stmt, 3);
        uint64_t fault = (uint64_t)sqlite3_column_int64(stmt, 5);
        uint64_t known_fault = (uint64_t)sqlite3_column_int64(stmt, 7);
        if (known_fault && (!fault || known_fault < fault)) fault = known_fault;
        int closed = sqlite3_column_type(stmt, 3) != SQLITE_NULL;
        int active = sqlite3_column_int(stmt, 6);
        if (!expected ? active && !fault : (seq > start && (!fault || seq < fault))) {
            int anchor = member_log_checkpoint(db, channel, member, start, sqlite3_column_blob(stmt, 2));
            if (anchor < 0) rc = -anchor;
            else if (!anchor) allowed = 2;
            else if (closed && (!fault || end < fault) && sqlite3_column_type(stmt, 4) != SQLITE_NULL) {
                anchor = member_log_checkpoint(db, channel, member, end, sqlite3_column_blob(stmt, 4));
                if (anchor < 0) rc = -anchor;
                else allowed = anchor ? seq <= end : 2;
            } else allowed = !closed || seq <= end;
        }
        if (allowed == 1 && out) memcpy(out, sqlite3_column_blob(stmt, 0), 32);
    }
    rc = finish(stmt, rc == SQLITE_ROW || rc == SQLITE_DONE ? SQLITE_OK : rc);
    if (rc) {
        DEBUG_ERROR(DEBUG_CATEGORY_GROUP, "CHAT grant lookup ch=%s right=%u seq=%llu rc=%d", channel, right, (unsigned long long)seq, rc);
        return -rc;
    }
    return allowed;
}

int admin_state_chat_grant(sqlite3* db, const char* channel, const uint8_t member[32], unsigned right, uint8_t grant[32]) {
    int rc = chat_grant_read(db, channel, member, right, 0, NULL, grant);
    return rc == 1 ? SQLITE_OK : rc < 0 ? -rc : SQLITE_AUTH;
}

int admin_state_chat_authorized(sqlite3* db, const char* channel, const uint8_t member[32], unsigned right, uint64_t seq,
    const uint8_t grant[32]) {
    return chat_grant_read(db, channel, member, right, seq, grant, NULL);
}

static int payload(sqlite3* db, const struct admin_log_record* r, const char* path, sqlite3_stmt** stmt) {
    int rc = sqlite3_prepare_v2(db, "SELECT json_extract(?1,?2)", -1, stmt, NULL);
    if (!rc) rc = sqlite3_bind_text(*stmt, 1, (const char*)r->body, (int)r->body_size, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_text(*stmt, 2, path, -1, SQLITE_STATIC);
    if (!rc) rc = sqlite3_step(*stmt);
    return rc == SQLITE_DONE ? SQLITE_ERROR : rc;
}

/* Отсутствующее поле не заменяет прежнее значение. */
static int payload_int(sqlite3* db, const struct admin_log_record* r, const char* path, int max, int* out) {
    sqlite3_stmt* stmt = NULL;
    int rc = payload(db, r, path, &stmt);
    if (rc == SQLITE_ROW) {
        int type = sqlite3_column_type(stmt, 0);
        sqlite3_int64 value = sqlite3_column_int64(stmt, 0);
        if (type == SQLITE_NULL) rc = SQLITE_OK;
        else if (type != SQLITE_INTEGER || value < 0 || value > max) rc = SQLITE_MISMATCH;
        else { *out = (int)value; rc = SQLITE_OK; }
    }
    return finish(stmt, rc);
}

static int payload_hex(sqlite3* db, const struct admin_log_record* r, const char* path, uint8_t* out, size_t size) {
    sqlite3_stmt* stmt = NULL;
    int rc = payload(db, r, path, &stmt);
    if (rc == SQLITE_ROW) {
        int type = sqlite3_column_type(stmt, 0);
        const char* hex = (const char*)sqlite3_column_text(stmt, 0);
        rc = type == SQLITE_TEXT && hex && sqlite3_column_bytes(stmt, 0) == (int)(size * 2) &&
            !sc_hex_to_binary(hex, out, size) ? SQLITE_OK : SQLITE_MISMATCH;
    }
    return finish(stmt, rc);
}

/* Создатель удостоверяет genesis собственной подписью над ключами группы и устройства. */
static int genesis_authorized(sqlite3* db, const struct admin_log_record* r) {
    uint8_t group_x[32], subject_x[32], message[136], signature[64];
    int rc = payload_hex(db, r, "$.join_sig", signature, sizeof(signature));
    if (rc) return rc;
    if (sc_identity_public_x("admin log JOIN group", r->group, group_x) ||
        sc_identity_public_x("admin log JOIN subject", r->subject, subject_x)) return SQLITE_AUTH;
    int bytes = member_sync_build_join_msg(group_x, r->group, r->subject, subject_x, message, sizeof(message));
    return bytes > 0 && sc_ed25519_verify(r->subject, message, (size_t)bytes, signature) == SC_OK ? SQLITE_OK : SQLITE_AUTH;
}

static int join_attempt_key(const uint8_t group[32], const uint8_t inviter[32], const uint8_t guest[32], uint64_t attempt, uint8_t key[32]) {
    uint8_t message[JOIN_CONSENT_SIZE];
    int rc = join_consent_message(group, inviter, guest, attempt, message);
    if (rc) return rc;
    if (EVP_Digest(message, sizeof(message), key, NULL, EVP_sha256(), NULL) == 1) return SQLITE_OK;
    DEBUG_ERROR(DEBUG_CATEGORY_GROUP, "admin JOIN attempt digest failed attempt=%016llx", (unsigned long long)attempt);
    return SQLITE_ERROR;
}

/* Нулевая голова означает, что согласие ещё не использовано на текущей ветке. */
static int join_attempt_read(sqlite3* db, const uint8_t group[32], const uint8_t key[32], struct admin_log_head* out) {
    sqlite3_stmt* stmt = NULL;
    struct admin_log_head found = {0};
    int rc = sqlite3_prepare_v2(db, "SELECT json_extract(value,'$[0]'),json_extract(value,'$[1]')"
        " FROM group_admin_state WHERE group_id=?1 AND kind=?2 AND subject=?3", -1, &stmt, NULL);
    if (!rc) rc = state_bind(stmt, group, STATE_JOIN_ATTEMPT, key);
    if (!rc) rc = sqlite3_step(stmt);
    if (rc == SQLITE_ROW) {
        int valid = sqlite3_column_type(stmt, 0) == SQLITE_INTEGER && sqlite3_column_type(stmt, 1) == SQLITE_TEXT;
        sqlite3_int64 seq = sqlite3_column_int64(stmt, 0);
        const char* hex = (const char*)sqlite3_column_text(stmt, 1);
        if (!valid || seq <= 0 || !hex || sqlite3_column_bytes(stmt, 1) != 128 || sc_hex_to_binary(hex, found.signature, 64)) rc = SQLITE_CORRUPT;
        else { found.seq = (uint64_t)seq; rc = SQLITE_OK; }
    } else if (rc == SQLITE_DONE) rc = SQLITE_OK;
    rc = finish(stmt, rc);
    if (!rc) *out = found;
    else DEBUG_ERROR(DEBUG_CATEGORY_GROUP, "admin JOIN attempt read rc=%d", rc);
    return rc;
}

int admin_state_join_read(sqlite3* db, const uint8_t group[32], const uint8_t inviter[32], const uint8_t guest[32],
    uint64_t attempt, struct admin_log_head* join) {
    if (!db || !join) {
        DEBUG_ERROR(DEBUG_CATEGORY_GROUP, "admin JOIN read requires SQLite snapshot and result");
        return SQLITE_MISUSE;
    }
    uint8_t key[32];
    struct admin_member_state member;
    struct admin_log_head found;
    int rc = join_attempt_key(group, inviter, guest, attempt, key);
    if (!rc) rc = join_attempt_read(db, group, key, &found);
    if (!rc) rc = admin_state_member(db, group, guest, &member);
    if (rc) return rc;
    if (!found.seq || !member.active || member.banned || memcmp(member.join, found.signature, 64)) {
        DEBUG_DEBUG(DEBUG_CATEGORY_GROUP, "admin JOIN attempt no longer current attempt=%016llx seq=%llu active=%d banned=%d",
            (unsigned long long)attempt, (unsigned long long)found.seq, member.active, member.banned);
        return SQLITE_AUTH;
    }
    *join = found;
    return SQLITE_OK;
}

/* Повтор consent — новая запись только на ветке, на которой её ещё не было. */
static int join_attempt_apply(sqlite3* db, const struct admin_log_record* r) {
    uint8_t encoded[8], key[32];
    struct admin_join_consent consent = {0};
    int rc = payload_hex(db, r, "$.attempt", encoded, sizeof(encoded));
    if (!rc) rc = payload_hex(db, r, "$.consent", consent.signature, sizeof(consent.signature));
    if (rc) return rc;
    for (unsigned i = 0; i < sizeof(encoded); i++) consent.attempt = (consent.attempt << 8) | encoded[i];
    rc = admin_join_consent_verify(r->group, r->signer, r->subject, &consent);
    if (!rc) rc = join_attempt_key(r->group, r->signer, r->subject, consent.attempt, key);
    struct admin_log_head used;
    if (!rc) rc = join_attempt_read(db, r->group, key, &used);
    if (rc) return rc;
    if (used.seq) {
        DEBUG_WARN(DEBUG_CATEGORY_GROUP, "admin JOIN consent reused attempt=%016llx old_seq=%llu new_seq=%llu",
            (unsigned long long)consent.attempt, (unsigned long long)used.seq, (unsigned long long)r->seq);
        return SQLITE_CONSTRAINT;
    }
    char hex[129], body[158];
    format_hex(r->signature, 64, hex);
    int bytes = snprintf(body, sizeof(body), "[%llu,\"%s\"]", (unsigned long long)r->seq, hex);
    return state_save(db, r, STATE_JOIN_ATTEMPT, key, body, (size_t)bytes);
}

unsigned admin_state_member_rights(const struct admin_member_state* m) {
    return m->active && !m->banned ? (m->owner_rights | m->delegated_rights) & ~m->denied : 0;
}

static int member_can_invite(sqlite3* db, const uint8_t group[32], const struct admin_member_state* author) {
    if (!author->active || author->banned || (author->denied & ADMIN_RIGHT_INVITE)) return SQLITE_AUTH;
    if (admin_state_member_rights(author) & ADMIN_RIGHT_INVITE) return SQLITE_OK;
    unsigned flags;
    int rc = admin_state_policy(db, group, &flags);
    if (rc) return rc;
    return author->verified && (flags & ADMIN_POLICY_VERIFIED_INVITE) ? SQLITE_OK : SQLITE_AUTH;
}

int admin_state_invite_read(sqlite3* db, const uint8_t group[32], const uint8_t member[32]) {
    struct admin_member_state author;
    int rc = admin_state_member(db, group, member, &author);
    return rc ? rc : member_can_invite(db, group, &author);
}

static int chat_member_rights(sqlite3* db, const uint8_t group[32], const struct admin_member_state* member, unsigned* out) {
    int chat = 0;
    *out = 0;
    int rc = chat_group(db, group, &chat);
    if (rc || !chat) return rc;
    unsigned flags = 0;
    rc = admin_state_policy(db, group, &flags);
    if (rc == SQLITE_NOTFOUND) rc = SQLITE_OK;
    if (!rc) *out = chat_rights(member, flags);
    return rc;
}

static int membership_join(sqlite3* db, const struct admin_log_record* r, int root, const struct admin_member_state* author,
    struct admin_member_state* member) {
    if (member->banned) return SQLITE_AUTH;
    int rc = root ? SQLITE_OK : member_can_invite(db, r->group, author);
    if (rc) return rc;
    if (r->cut_seq) return SQLITE_CONSTRAINT;
    rc = r->action == ADMIN_LOG_GENESIS ? genesis_authorized(db, r) : join_attempt_apply(db, r);
    if (rc) return rc;
    unsigned before, after;
    rc = chat_member_rights(db, r->group, member, &before);
    if (rc) return rc;
    if (!member->active) {
        unsigned denied = member->denied;
        memset(member, 0, sizeof(*member));
        member->denied = denied;
    }
    member->active = 1;
    memcpy(member->join, r->signature, sizeof(member->join));
    if (r->action == ADMIN_LOG_GENESIS) {
        member->owner_rights = ADMIN_RIGHT_ALL;
        member->verified = 1;
        /* У ранее подписанных genesis без поля сохраняется исходная политика при воспроизведении. */
        int flags = ADMIN_POLICY_EDIT_OWN | ADMIN_POLICY_DELETE_OWN;
        rc = payload_int(db, r, "$.policy_flags", ADMIN_POLICY_ALL, &flags);
        if (!rc) rc = policy_save(db, r, (unsigned)flags);
        if (!rc) rc = state_save(db, r, STATE_INFO, r->group, (const char*)r->body, r->body_size);
    }
    if (!rc) rc = chat_member_rights(db, r->group, member, &after);
    if (!rc) rc = chat_grant_change(db, r, before, after, r->cut_seq, r->cut_hash);
    return rc ? rc : member_save(db, r, member);
}

static int leave_receipt(sqlite3* db, const struct admin_log_record* action, int* exists) {
    sqlite3_stmt* stmt = NULL;
    int rc = sqlite3_prepare_v2(db, exists ? "SELECT 1 FROM group_leave_receipts WHERE group_id=?1 AND signature=?2" :
        "INSERT INTO group_leave_receipts VALUES(?1,?2) ON CONFLICT DO NOTHING", -1, &stmt, NULL);
    if (!rc) rc = sqlite3_bind_blob(stmt, 1, action->group, 32, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_blob(stmt, 2, action->signature, 64, SQLITE_STATIC);
    if (!rc) rc = sqlite3_step(stmt);
    if (exists) *exists = rc == SQLITE_ROW;
    return finish(stmt, rc == SQLITE_ROW || rc == SQLITE_DONE ? SQLITE_OK : rc);
}

static int membership_end(sqlite3* db, const struct admin_log_record* row, const struct admin_log_record* action,
    const struct admin_member_state* author, struct admin_member_state* member) {
    if (action->action == ADMIN_LOG_LEAVE) {
        if (memcmp(action->signer, action->subject, 32)) return SQLITE_AUTH;
    } else if (memcmp(action->signer, action->group, 32) && !(admin_state_member_rights(author) & ADMIN_RIGHT_EXCLUDE)) return SQLITE_AUTH;
    uint8_t join[64];
    int rc = payload_hex(db, action, "$.join", join, sizeof(join));
    if (rc) return rc;
    if (!member->active || memcmp(join, member->join, sizeof(join))) return SQLITE_CONSTRAINT;
    unsigned before;
    rc = chat_member_rights(db, row->group, member, &before);
    if (!rc) rc = chat_grant_change(db, row, before, 0, action->cut_seq, action->cut_hash);
    member->active = 0;
    if (!rc) rc = member_save(db, row, member);
    if (!rc && action->action == ADMIN_LOG_LEAVE) rc = leave_receipt(db, action, NULL);
    return rc;
}

static int permissions_change(sqlite3* db, const struct admin_log_record* r, unsigned rights, int root,
    struct admin_member_state* member) {
    int grant = 0, revoke = 0;
    int rc = payload_int(db, r, "$.grant", ADMIN_RIGHT_ALL, &grant);
    if (!rc) rc = payload_int(db, r, "$.revoke", ADMIN_RIGHT_ALL, &revoke);
    if (rc) return rc;
    if ((grant & revoke) || !(grant | revoke) || !member->active) return SQLITE_CONSTRAINT;
    if (root) {
        member->owner_rights = (member->owner_rights | (unsigned)grant) & ~(unsigned)revoke;
        member->delegated_rights &= ~(unsigned)revoke;
        member->denied = (member->denied | (unsigned)revoke) & ~(unsigned)grant;
    } else {
        if (((unsigned)(grant | revoke) & ~rights) || (grant && !(rights & ADMIN_RIGHT_ADD_ADMIN)) ||
            (revoke && !(rights & ADMIN_RIGHT_REMOVE_ADMIN)) || ((unsigned)grant & member->denied) ||
            ((unsigned)revoke & member->owner_rights)) return SQLITE_AUTH;
        member->delegated_rights = (member->delegated_rights | (unsigned)grant) & ~(unsigned)revoke;
    }
    return member_save(db, r, member);
}

static int member_flags(sqlite3* db, const struct admin_log_record* r, unsigned rights, struct admin_member_state* m) {
    if (!m->active) return SQLITE_CONSTRAINT;
    struct admin_member_state original = *m;
    int rc = payload_int(db, r, "$.verified", 1, &m->verified);
    if (!rc) rc = payload_int(db, r, "$.supernode", 1, &m->supernode);
    if (!rc) rc = payload_int(db, r, "$.storage", 1, &m->storage);
    if (rc) return rc;
    if ((m->verified != original.verified && !(rights & ADMIN_RIGHT_VERIFY)) ||
        ((m->storage != original.storage || m->supernode != original.supernode) && !(rights & ADMIN_RIGHT_INFRASTRUCTURE)))
        return SQLITE_AUTH;
    unsigned before, after;
    rc = chat_member_rights(db, r->group, &original, &before);
    if (!rc) rc = chat_member_rights(db, r->group, m, &after);
    if (!rc) rc = chat_grant_change(db, r, before, after, r->cut_seq, r->cut_hash);
    return rc ? rc : member_save(db, r, m);
}

/* Вернуть точные двоичные данные из поля HEX. Буфер принадлежит вызывающему. */
static int payload_frame(sqlite3* db, const struct admin_log_record* r, const char* path, size_t limit, struct admin_log_frame* out) {
    sqlite3_stmt* stmt = NULL;
    int rc = payload(db, r, path, &stmt);
    uint8_t* decoded = NULL;
    size_t size = 0;
    if (rc == SQLITE_ROW && sqlite3_column_type(stmt, 0) == SQLITE_NULL) rc = SQLITE_OK;
    else if (rc == SQLITE_ROW) {
        const char* data = (const char*)sqlite3_column_text(stmt, 0);
        int bytes = sqlite3_column_bytes(stmt, 0);
        if (!data || bytes <= 0 || bytes % 2 || (size_t)bytes / 2 > limit) rc = SQLITE_MISMATCH;
        else {
            size = (size_t)bytes / 2;
            decoded = u_malloc(size);
            if (!decoded) rc = SQLITE_NOMEM;
            else rc = sc_hex_to_binary(data, decoded, size) ? SQLITE_MISMATCH : SQLITE_OK;
        }
    }
    rc = finish(stmt, rc);
    if (rc) u_free(decoded);
    else *out = (struct admin_log_frame){decoded, size};
    return rc;
}

int admin_state_proof_cut(sqlite3* db, const struct admin_log_record* r, uint64_t* invalid_from) {
    struct admin_log_frame parent = {0}, first = {0}, second = {0};
    int kind = 0;
    int rc = payload_int(db, r, "$.kind", ADMIN_LOG_PROOF_TIME, &kind);
    if (!rc) rc = payload_frame(db, r, "$.parent", ADMIN_LOG_BODY_MAX, &parent);
    if (!rc) rc = payload_frame(db, r, "$.first", ADMIN_LOG_BODY_MAX, &first);
    if (!rc) rc = payload_frame(db, r, "$.second", ADMIN_LOG_BODY_MAX, &second);
    if (!rc) rc = admin_log_verify_member_proof(r->group, r->subject, (enum admin_log_proof_kind)kind,
        parent.data ? &parent : NULL, &first, &second, invalid_from);
    u_free((void*)parent.data);
    u_free((void*)first.data);
    u_free((void*)second.data);
    return rc;
}

static int mark_proof(sqlite3* db, const struct admin_log_record* r, uint64_t invalid_from) {
    int chat = 0;
    int rc = chat_group(db, r->group, &chat);
    if (rc || !chat) return rc;
    sqlite3_stmt* stmt = NULL;
    rc = sqlite3_prepare_v2(db, "INSERT OR IGNORE INTO chat_dirty_messages SELECT group_id,scope_id,feedback_author,feedback_kind FROM chat_action_scopes"
        " WHERE group_id=?1 AND member_id=?2 AND seq>=?3"
        " UNION SELECT b.group_id,b.scope_id,b.feedback_author,b.feedback_kind FROM chat_grants g JOIN chat_action_scopes b"
        " ON b.group_id=g.group_id AND b.member_id=g.member_id AND b.grant_id=g.grant_id"
        " WHERE g.group_id=?1 AND g.member_id=?2 AND g.to_seq>=?3 AND b.seq<?3", -1, &stmt, NULL);
    if (!rc) rc = sqlite3_bind_blob(stmt, 1, r->group, 32, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_blob(stmt, 2, r->subject, 32, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_int64(stmt, 3, (sqlite3_int64)invalid_from);
    if (!rc) rc = done(stmt);
    return finish(stmt, rc);
}

static int accept_proof(sqlite3* db, const struct admin_log_record* r, struct admin_member_state* member) {
    uint64_t invalid_from;
    int rc = admin_state_proof_cut(db, r, &invalid_from);
    if (rc) return rc;
    unsigned before;
    rc = chat_member_rights(db, r->group, member, &before);
    if (!rc) rc = chat_grant_change(db, r, before, 0, invalid_from - 1, NULL);
    if (!rc) rc = mark_proof(db, r, invalid_from);
    if (rc) return rc;
    member->active = 0;
    member->banned = 1;
    if (!member->invalid_from || invalid_from < member->invalid_from) member->invalid_from = invalid_from;
    return member_save(db, r, member);
}

int admin_transfer_decode(sqlite3* db, const struct admin_log_record* r, struct admin_log_frame* frame, struct admin_log_record* original) {
    int rc = payload_frame(db, r, "$.record", ADMIN_LOG_ORIGINAL_FRAME_MAX, frame);
    if (!rc && frame->data) rc = admin_log_decode(frame, r->group, original);
    if (!rc && frame->data) rc = admin_log_validate_body(db, original);
    if (!rc && frame->data && (memcmp(original->subject, r->subject, 32) || original->cut_seq != r->cut_seq ||
        memcmp(original->cut_hash, r->cut_hash, 32))) rc = SQLITE_CONSTRAINT;
    return rc;
}

/* Проверяем и применяем одну исходную запись. Границы переноса совпадают с границами двух транзакций. */
static int apply_transfer(sqlite3* db, const struct admin_log_record* r, struct transfer_context* ctx) {
    struct admin_log_frame nested = {0};
    struct admin_log_record original = {0};
    int rc = admin_transfer_decode(db, r, &nested, &original);
    int marker = r->action == ADMIN_LOG_BEGIN || r->action == ADMIN_LOG_END;
    if (!rc && !nested.data) {
        return marker && !ctx->start && r->body_size <= ADMIN_LOG_BODY_MAX ? SQLITE_OK : SQLITE_CONSTRAINT;
    }
    if (!rc && !memcmp(r->signer, r->group, 32)) rc = SQLITE_AUTH;
    if (!rc && r->action != ADMIN_LOG_END) {
        struct admin_member_state witness;
        rc = admin_state_member(db, r->group, r->signer, &witness);
        if (!rc && !witness.active) rc = SQLITE_AUTH;
    }
    if (!rc && marker && r->action != original.action) rc = SQLITE_CONSTRAINT;
    if (!rc && !marker && original.action != ADMIN_LOG_LEAVE && original.action != ADMIN_LOG_EXCLUDE) rc = SQLITE_CONSTRAINT;
    if (!rc && r->action == ADMIN_LOG_BEGIN) {
        ctx->start = original.seq;
        memcpy(ctx->signer, original.signer, 32);
    } else if (!rc && r->tx_start) {
        if (!ctx->start || original.tx_start != ctx->start || original.prev_seq != ctx->last ||
            memcmp(original.signer, ctx->signer, 32) || memcmp(original.prev_signature, ctx->signature, 64)) rc = SQLITE_CONSTRAINT;
    } else if (!rc && original.tx_start) rc = SQLITE_CONSTRAINT;
    if (!rc && !marker) {
        struct admin_member_state author, member;
        rc = admin_state_member(db, r->group, original.signer, &author);
        if (!rc) rc = admin_state_member(db, r->group, original.subject, &member);
        if (!rc) rc = membership_end(db, r, &original, &author, &member);
    }
    if (!rc) rc = admin_replay_archive(db, &original, &nested);
    if (!rc && r->tx_start) {
        ctx->last = original.seq;
        memcpy(ctx->signature, original.signature, 64);
        if (r->action == ADMIN_LOG_END) ctx->start = 0;
    }
    if (rc) DEBUG_WARN(DEBUG_CATEGORY_GROUP, "admin transfer rejected seq=%llu source_seq=%llu rc=%d",
        (unsigned long long)r->seq, (unsigned long long)original.seq, rc);
    u_free((void*)nested.data);
    return rc;
}

static int mark_moderation(sqlite3* db, const struct admin_log_record* r) {
    uint8_t id[32];
    int rc = payload_hex(db, r, "$.message_id", id, 32);
    sqlite3_stmt* stmt = NULL;
    if (!rc) rc = sqlite3_prepare_v2(db, "INSERT OR IGNORE INTO chat_dirty_messages(group_id,message_id) VALUES(?1,?2)", -1, &stmt, NULL);
    if (!rc) rc = sqlite3_bind_blob(stmt, 1, r->group, 32, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_blob(stmt, 2, id, 32, SQLITE_STATIC);
    if (!rc) rc = done(stmt);
    return finish(stmt, rc);
}

/* Модерация адресует проверяемый объект по message_id, а не по ключу модератора. */
static int moderate_message(sqlite3* db, const struct admin_log_record* r, unsigned rights) {
    int edit = r->action == ADMIN_LOG_MESSAGE_EDIT;
    if (!(rights & (edit ? ADMIN_RIGHT_EDIT_MESSAGE : ADMIN_RIGHT_DELETE_MESSAGE)) || r->cut_seq ||
        !memcmp(r->signer, r->subject, 32)) return SQLITE_AUTH;
    uint8_t identity[64], message[32];
    int rc = payload_hex(db, r, "$.message_id", identity, 32);
    if (rc) return rc;
    memcpy(identity + 32, r->subject, 32);
    if (EVP_Digest(identity, sizeof(identity), message, NULL, EVP_sha256(), NULL) != 1) return SQLITE_ERROR;
    if (edit) {
        sqlite3_stmt* text = NULL;
        rc = payload(db, r, "$.text", &text);
        if (rc == SQLITE_ROW) {
            const char* value = (const char*)sqlite3_column_text(text, 0);
            int bytes = sqlite3_column_bytes(text, 0);
            rc = sqlite3_column_type(text, 0) == SQLITE_TEXT && value && bytes > 0 && bytes <= DB_SYNC_MESSAGE_MAX &&
                (size_t)bytes == strlen(value) ? SQLITE_OK : SQLITE_MISMATCH;
        }
        rc = finish(text, rc);
        if (rc) return rc;
    }
    sqlite3_stmt* stmt = NULL;
    rc = sqlite3_prepare_v2(db, "SELECT json_extract(value,'$[0]') FROM group_admin_state"
        " WHERE group_id=?1 AND kind=?2 AND subject=?3", -1, &stmt, NULL);
    if (!rc) rc = state_bind(stmt, r->group, STATE_MODERATION, message);
    if (!rc) rc = sqlite3_step(stmt);
    int deleted = rc == SQLITE_ROW && sqlite3_column_int(stmt, 0) == ADMIN_LOG_MESSAGE_DELETE;
    rc = finish(stmt, rc == SQLITE_ROW || rc == SQLITE_DONE ? SQLITE_OK : rc);
    if (rc || deleted) return rc;
    char* json = sqlite3_mprintf("[%u,%lld,\"%s\",%.*s]", r->action, (long long)r->seq,
        sc_public_key_hex(r->subject, (char[65]){0}), (int)r->body_size, (const char*)r->body);
    if (!json) return SQLITE_NOMEM;
    rc = state_save(db, r, STATE_MODERATION, message, json, strlen(json));
    sqlite3_free(json);
    return rc ? rc : mark_moderation(db, r);
}

int admin_state_moderation(sqlite3* db, const char* channel, const uint8_t author[32], const uint8_t message[32],
    int* action, uint8_t signature[64], char** text) {
    uint8_t identity[64], subject[32];
    memcpy(identity, message, 32);
    memcpy(identity + 32, author, 32);
    if (EVP_Digest(identity, sizeof(identity), subject, NULL, EVP_sha256(), NULL) != 1) return SQLITE_ERROR;
    *action = 0;
    *text = NULL;
    sqlite3_stmt* stmt = NULL;
    int rc = sqlite3_prepare_v2(db, "SELECT json_extract(s.value,'$[0]'),a.signature,json_extract(s.value,'$[3].text')"
        " FROM group_admin_state s JOIN group_admin_chain a ON a.group_id=s.group_id AND a.seq=json_extract(s.value,'$[1]')"
        " WHERE s.group_id=(SELECT ed25519_pubkey FROM channels WHERE channel_id=?1) AND s.kind=?2 AND s.subject=?3",
        -1, &stmt, NULL);
    if (!rc) rc = sqlite3_bind_text(stmt, 1, channel, -1, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_int(stmt, 2, STATE_MODERATION);
    if (!rc) rc = sqlite3_bind_blob(stmt, 3, subject, 32, SQLITE_STATIC);
    if (!rc) rc = sqlite3_step(stmt);
    if (rc == SQLITE_ROW) {
        *action = sqlite3_column_int(stmt, 0);
        if (sqlite3_column_bytes(stmt, 1) != 64) rc = SQLITE_CORRUPT;
        else {
            memcpy(signature, sqlite3_column_blob(stmt, 1), 64);
            if (*action == ADMIN_LOG_MESSAGE_EDIT) *text = sqlite3_mprintf("%s", sqlite3_column_text(stmt, 2));
            rc = *action == ADMIN_LOG_MESSAGE_EDIT && !*text ? SQLITE_NOMEM : SQLITE_OK;
        }
    }
    rc = finish(stmt, rc == SQLITE_DONE ? SQLITE_OK : rc);
    if (rc) {
        sqlite3_free(*text);
        *text = NULL;
        DEBUG_ERROR(DEBUG_CATEGORY_GROUP, "CHAT moderation lookup ch=%s rc=%d", channel, rc);
    }
    return rc;
}

/* Персональные границы транзакции применяются перед общими флагами. */
static int policy_cutoff(sqlite3* db, const struct admin_log_record* r, struct transfer_context* ctx,
    const struct admin_member_state* member) {
    if (!r->tx_start || !member->active || (ctx->cutoff_tx && ctx->cutoff_tx != r->tx_start)) return SQLITE_CONSTRAINT;
    int flags = -1;
    unsigned current;
    int chat = 0;
    int rc = chat_group(db, r->group, &chat);
    if (rc || !chat) return rc ? rc : SQLITE_CONSTRAINT;
    rc = payload_int(db, r, "$.flags", ADMIN_POLICY_ALL, &flags);
    if (!rc) rc = admin_state_policy(db, r->group, &current);
    if (rc) return rc;
    if (flags < 0 || (ctx->cutoff_tx && ctx->cutoff_policy != (unsigned)flags)) return SQLITE_CONSTRAINT;
    unsigned before = chat_rights(member, current), after = chat_rights(member, (unsigned)flags);
    if (before == after) return SQLITE_CONSTRAINT;
    rc = chat_grant_change(db, r, before, after, r->cut_seq, r->cut_hash);
    if (!rc) {
        ctx->cutoff_tx = r->tx_start;
        ctx->cutoff_policy = (unsigned)flags;
    }
    return rc;
}

static int policy_change(sqlite3* db, const struct admin_log_record* r, struct transfer_context* ctx) {
    int flags = -1;
    unsigned current;
    int rc = payload_int(db, r, "$.flags", ADMIN_POLICY_ALL, &flags);
    if (!rc) rc = admin_state_policy(db, r->group, &current);
    if (rc) return rc;
    if (flags < 0 || (ctx->cutoff_tx && (ctx->cutoff_tx != r->tx_start || ctx->cutoff_policy != (unsigned)flags))) return SQLITE_CONSTRAINT;
    int chat = 0;
    rc = chat_group(db, r->group, &chat);
    if (rc) return rc;
    if (chat && (((unsigned)flags ^ current) & ADMIN_POLICY_CONTENT)) {
        if (!r->tx_start) return SQLITE_CONSTRAINT;
        sqlite3_stmt* stmt = NULL;
        rc = sqlite3_prepare_v2(db, "SELECT json_extract(m.value,'$[2]'),coalesce(sum(g.right),0)"
            " FROM group_admin_state m LEFT JOIN chat_grants g ON g.group_id=m.group_id AND g.member_id=m.subject"
            " AND g.closed IS NULL WHERE m.group_id=?1 AND m.kind=?2 AND json_extract(m.value,'$[1]')=1 GROUP BY m.subject",
            -1, &stmt, NULL);
        if (!rc) rc = sqlite3_bind_blob(stmt, 1, r->group, 32, SQLITE_STATIC);
        if (!rc) rc = sqlite3_bind_int(stmt, 2, STATE_MEMBER);
        if (!rc) while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
            struct admin_member_state member = {.active=1,.verified=sqlite3_column_int(stmt, 0)};
            if (chat_rights(&member, (unsigned)flags) != (unsigned)sqlite3_column_int(stmt, 1)) {
                rc = SQLITE_CONSTRAINT;
                break;
            }
        }
        rc = finish(stmt, rc == SQLITE_DONE ? SQLITE_OK : rc);
        if (rc) return rc;
    }
    ctx->cutoff_tx = 0;
    return policy_save(db, r, (unsigned)flags);
}

static int state_apply(sqlite3* db, const struct admin_log_record* r, void* context) {
    struct transfer_context* transfer = context;
    if (transfer->cutoff_tx && r->action != ADMIN_LOG_CUTOFF && r->action != ADMIN_LOG_POLICY) return SQLITE_CONSTRAINT;
    if (r->action == ADMIN_LOG_BEGIN || r->action == ADMIN_LOG_END || r->action == ADMIN_LOG_TRANSFER)
        return apply_transfer(db, r, transfer);
    if (transfer->start) return SQLITE_CONSTRAINT;
    int root = !memcmp(r->signer, r->group, 32);
    struct admin_member_state author = {0}, member;
    int rc = root ? SQLITE_OK : admin_state_member(db, r->group, r->signer, &author);
    if (!rc && !root && !author.active) rc = SQLITE_AUTH;
    if (!rc) rc = admin_state_member(db, r->group, r->subject, &member);
    if (rc) return rc;
    unsigned rights = root ? ADMIN_RIGHT_ALL : admin_state_member_rights(&author);
    switch (r->action) {
        case ADMIN_LOG_GENESIS:
        case ADMIN_LOG_JOIN:
            return membership_join(db, r, root, &author, &member);
        case ADMIN_LOG_LEAVE:
        case ADMIN_LOG_EXCLUDE:
            return membership_end(db, r, r, &author, &member);
        case ADMIN_LOG_PROOF:
            return accept_proof(db, r, &member);
        case ADMIN_LOG_ADMIN_RIGHTS:
            return permissions_change(db, r, rights, root, &member);
        case ADMIN_LOG_MEMBER_FLAGS:
            return member_flags(db, r, rights, &member);
        case ADMIN_LOG_CUTOFF:
            return root ? policy_cutoff(db, r, transfer, &member) : SQLITE_AUTH;
        case ADMIN_LOG_POLICY:
            return root ? policy_change(db, r, transfer) : SQLITE_AUTH;
        case ADMIN_LOG_GROUP_INFO:
        case ADMIN_LOG_GROUP_AVATAR:
            return root ? state_save(db, r, r->action == ADMIN_LOG_GROUP_INFO ? STATE_INFO : STATE_AVATAR,
                r->group, (const char*)r->body, r->body_size) : SQLITE_AUTH;
        case ADMIN_LOG_MESSAGE_EDIT:
        case ADMIN_LOG_MESSAGE_DELETE:
            return moderate_message(db, r, rights);
        default:
            DEBUG_WARN(DEBUG_CATEGORY_GROUP, "admin projection unsupported action=%u seq=%llu", r->action, (unsigned long long)r->seq);
            return SQLITE_MISMATCH;
    }
}

int admin_state_update(sqlite3* db, const uint8_t group[32], uint64_t common_seq,
    const struct admin_log_frame* frames, size_t count, int* changed) {
    struct transfer_context transfer = {0};
    const struct admin_log_projection projection = {.apply=state_apply,.undo=state_undo,.preserve=admin_replay_capture,.context=&transfer};
    return admin_log_update(db, group, common_seq, frames, count, &projection, changed);
}

static int append_group_action(sqlite3* db, const uint8_t group[32], const uint8_t signer[32], const uint8_t seed[32], const uint8_t* subject,
    uint64_t timestamp, uint16_t action, const char* json, const struct member_log_head* personal, int* changed) {
    if (changed) *changed = 0;
    if (!db || sqlite3_get_autocommit(db) || !group || !signer || !seed || !timestamp || !changed) {
        DEBUG_ERROR(DEBUG_CATEGORY_GROUP, "administrative action=%u requires signing identity and WRITE", action);
        return SQLITE_MISUSE;
    }
    struct admin_log_head head;
    int rc = admin_log_head(db, group, &head);
    if (rc) return rc;
    if (!head.seq || head.seq == INT64_MAX) {
        DEBUG_ERROR(DEBUG_CATEGORY_GROUP, "group admin action has unavailable journal head seq=%llu", (unsigned long long)head.seq);
        return SQLITE_CONSTRAINT;
    }
    struct admin_log_record record = {.seq=head.seq + 1,.prev_seq=head.seq,.timestamp=timestamp,.action=action,
        .body=(const uint8_t*)json,.body_size=strlen(json)};
    memcpy(record.group, group, 32);
    memcpy(record.signer, signer, 32);
    if (subject) memcpy(record.subject, subject, 32);
    if (personal) {
        record.cut_seq = personal->seq;
        memcpy(record.cut_hash, personal->hash, sizeof(record.cut_hash));
    }
    memcpy(record.prev_signature, head.signature, 64);
    uint8_t small[ADMIN_LEAVE_WIRE_SIZE];
    size_t size = ADMIN_LOG_HEADER_SIZE + record.body_size + ADMIN_LOG_SIGNATURE_SIZE;
    uint8_t* wire = size <= sizeof(small) ? small : u_malloc(size);
    if (!wire) {
        DEBUG_ERROR(DEBUG_CATEGORY_GROUP, "administrative action buffer allocation failed action=%u bytes=%zu", action, size);
        return SQLITE_NOMEM;
    }
    rc = admin_log_sign(&record, seed, wire, &size);
    if (!rc) {
        const struct admin_log_frame frame = {wire,size};
        rc = admin_state_update(db, group, head.seq, &frame, 1, changed);
    }
    if (wire != small) u_free(wire);
    return rc;
}

static int publish_member_proof(sqlite3* db, const char* channel, const uint8_t group[32], const uint8_t signer[32], const uint8_t seed[32],
    uint64_t timestamp, const uint8_t subject[32], int* changed) {
    uint8_t wire[3][MEMBER_LOG_WIRE_MAX];
    size_t size[] = {sizeof(wire[0]),sizeof(wire[1]),sizeof(wire[2])};
    uint64_t fault;
    int found = member_log_fault(db, channel, subject, &fault, wire[0], &size[0], wire[1], &size[1]);
    if (found != 1) return found < 0 ? -found : SQLITE_CORRUPT;
    struct member_log_record a, b;
    if (member_log_decode(wire[0], size[0], subject, &a) || member_log_decode(wire[1], size[1], subject, &b)) return SQLITE_CORRUPT;
    int kind = a.seq == b.seq ? ADMIN_LOG_PROOF_FORK : ADMIN_LOG_PROOF_TIME;
    unsigned first = a.seq > b.seq ? 1 : 0, second = 1 - first;
    size_t parent = 0;
    if (kind == ADMIN_LOG_PROOF_FORK && fault > 1) {
        int read = member_log_get(db, channel, subject, fault - 1, wire[2], &size[2]);
        if (read != 1) {
            DEBUG_ERROR(DEBUG_CATEGORY_GROUP, "member proof missing shared parent ch=%s member=%s seq=%llu result=%d",
                channel, sc_public_key_hex(subject, (char[65]){0}), (unsigned long long)(fault - 1), read);
            return read < 0 ? -read : SQLITE_CORRUPT;
        }
        parent = size[2];
    }
    struct strbuf body = strbuf_new();
    char hex[2 * MEMBER_LOG_WIRE_MAX + 1];
    int rc = strbuf_addf(&body, "{\"kind\":%d", kind) < 0 ? SQLITE_NOMEM : SQLITE_OK;
    if (!rc && parent) {
        format_hex(wire[2], parent, hex);
        if (strbuf_addf(&body, ",\"parent\":\"%s\"", hex) < 0) rc = SQLITE_NOMEM;
    }
    if (!rc) {
        format_hex(wire[first], size[first], hex);
        if (strbuf_addf(&body, ",\"first\":\"%s\"", hex) < 0) rc = SQLITE_NOMEM;
    }
    if (!rc) {
        format_hex(wire[second], size[second], hex);
        if (strbuf_addf(&body, ",\"second\":\"%s\"}", hex) < 0) rc = SQLITE_NOMEM;
    }
    if (!rc) rc = append_group_action(db, group, signer, seed, subject, timestamp, ADMIN_LOG_PROOF, strbuf_str(&body), NULL, changed);
    strbuf_free(&body);
    return rc;
}

int admin_state_publish_pending_proof(sqlite3* db, const uint8_t signer[32], const uint8_t seed[32], uint64_t timestamp, char channel[65]) {
    channel[0] = '\0';
    sqlite3_stmt* st = NULL;
    int rc = sqlite3_prepare_v2(db,
        "SELECT f.group_id,f.member_id FROM member_faults f JOIN channels c ON c.ed25519_pubkey=f.group_id"
        " JOIN group_admin_state w ON w.group_id=f.group_id AND w.kind=?2 AND w.subject=?1"
        " LEFT JOIN group_admin_state m ON m.group_id=f.group_id AND m.kind=?2 AND m.subject=f.member_id"
        " WHERE c.group_type='chat' AND f.member_id<>?1 AND f.group_id<>?1"
        " AND json_extract(w.value,'$[1]')=1 AND json_extract(w.value,'$[5]')=0"
        " AND COALESCE(json_extract(m.value,'$[9]') BETWEEN 1 AND f.seq,0)=0"
        " AND NOT EXISTS(SELECT 1 FROM chat_join_recovery j WHERE j.channel=c.channel_id AND j.admin_confirmed=0)"
        " ORDER BY f.group_id,f.member_id LIMIT 1", -1, &st, NULL);
    if (!rc) rc = sqlite3_bind_blob(st, 1, signer, 32, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_int(st, 2, STATE_MEMBER);
    if (!rc) rc = sqlite3_step(st);
    int found = rc == SQLITE_ROW;
    uint8_t group[32], subject[32];
    if (found) {
        if (sqlite3_column_bytes(st, 0) != 32 || sqlite3_column_bytes(st, 1) != 32) rc = SQLITE_CORRUPT;
        else {
            memcpy(group, sqlite3_column_blob(st, 0), sizeof(group));
            memcpy(subject, sqlite3_column_blob(st, 1), sizeof(subject));
            rc = SQLITE_OK;
        }
    } else if (rc == SQLITE_DONE) rc = SQLITE_OK;
    rc = finish(st, rc);
    if (rc || !found) return rc;
    char selected[65];
    sc_public_key_hex(group, selected);
    int changed = 0;
    rc = publish_member_proof(db, selected, group, signer, seed, timestamp, subject, &changed);
    if (rc) DEBUG_WARN(DEBUG_CATEGORY_GROUP, "member proof publication failed ch=%s member=%s rc=%d",
        selected, sc_public_key_hex(subject, (char[65]){0}), rc);
    if (!rc && changed) memcpy(channel, selected, sizeof(selected));
    return rc;
}

int admin_state_moderation_write(sqlite3* db, const uint8_t group[32], const uint8_t signer[32], const uint8_t seed[32],
    uint64_t timestamp, const uint8_t author[32], const uint8_t message[32], const char* text, int* changed) {
    if (!db || !author || !message || (text && (!text[0] || strlen(text) > DB_SYNC_MESSAGE_MAX))) {
        DEBUG_ERROR(DEBUG_CATEGORY_GROUP, "administrative moderation requires valid author, message and text");
        return SQLITE_MISUSE;
    }
    sqlite3_stmt* st = NULL;
    const char* sql = text ? "SELECT json_object('message_id',?1,'text',?2)" : "SELECT json_object('message_id',?1)";
    int rc = sqlite3_prepare_v2(db, sql, -1, &st, NULL);
    char id[65]; sc_public_key_hex(message, id);
    if (!rc) rc = sqlite3_bind_text(st, 1, id, -1, SQLITE_STATIC);
    if (!rc && text) rc = sqlite3_bind_text(st, 2, text, -1, SQLITE_STATIC);
    if (!rc) rc = sqlite3_step(st);
    if (rc == SQLITE_ROW) {
        const char* json = (const char*)sqlite3_column_text(st, 0);
        rc = json ? append_group_action(db, group, signer, seed, author, timestamp,
            text ? ADMIN_LOG_MESSAGE_EDIT : ADMIN_LOG_MESSAGE_DELETE, json, NULL, changed) : SQLITE_NOMEM;
    }
    return finish(st, rc);
}

enum { POLICY_FRAME_SIZE = ADMIN_LOG_HEADER_SIZE + 32 + ADMIN_LOG_SIGNATURE_SIZE };

static int policy_frame(struct admin_log_record* r, const uint8_t seed[32], uint16_t action, const char* json,
    const uint8_t* member, const struct member_log_head* cutoff, uint8_t wire[POLICY_FRAME_SIZE], struct admin_log_frame* out) {
    r->prev_seq = r->seq++;
    r->action = action;
    r->body = (const uint8_t*)json;
    r->body_size = strlen(json);
    memcpy(r->subject, member ? member : (const uint8_t[32]){0}, sizeof(r->subject));
    r->cut_seq = cutoff ? cutoff->seq : 0;
    memcpy(r->cut_hash, cutoff ? cutoff->hash : (const uint8_t[32]){0}, sizeof(r->cut_hash));
    size_t size = POLICY_FRAME_SIZE;
    int rc = admin_log_sign(r, seed, wire, &size);
    if (!rc) {
        memcpy(r->prev_signature, wire + size - ADMIN_LOG_SIGNATURE_SIZE, sizeof(r->prev_signature));
        *out = (struct admin_log_frame){wire,size};
    }
    return rc;
}

/* Индекс активных участников задаёт размер транзакции. Для каждого затронутого автора читается только голова. */
static int policy_transaction(sqlite3* db, const uint8_t group[32], const uint8_t seed[32], uint64_t timestamp,
    unsigned flags, unsigned changed_flags, const char* body, int* changed) {
    struct admin_log_head head;
    int rc = admin_log_head(db, group, &head);
    sqlite3_stmt* st = NULL;
    if (!rc) rc = sqlite3_prepare_v2(db, "SELECT subject,count(*) OVER () FROM group_admin_state"
        " WHERE group_id=?1 AND kind=?2 AND json_extract(value,'$[1]')=1 AND json_extract(value,'$[5]')=0"
        " AND (?3 OR json_extract(value,'$[2]')=0) ORDER BY subject", -1, &st, NULL);
    if (!rc) rc = sqlite3_bind_blob(st, 1, group, 32, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_int(st, 2, STATE_MEMBER);
    if (!rc) rc = sqlite3_bind_int(st, 3, (changed_flags & (ADMIN_POLICY_EDIT_OWN | ADMIN_POLICY_DELETE_OWN)) != 0);
    if (!rc) rc = sqlite3_step(st);
    uint64_t subjects = rc == SQLITE_ROW ? (uint64_t)sqlite3_column_int64(st, 1) : 0;
    if (rc != SQLITE_ROW && rc != SQLITE_DONE) return finish(st, rc);
    if (!head.seq || head.seq > INT64_MAX - 3 || subjects > INT64_MAX - 3 - head.seq ||
        subjects > SIZE_MAX / POLICY_FRAME_SIZE - 3 || subjects > SIZE_MAX / sizeof(struct admin_log_frame) - 3)
        return finish(st, SQLITE_TOOBIG);
    size_t count = (size_t)subjects + 3, used = 0;
    struct admin_log_frame* frames = u_malloc(count * sizeof(*frames));
    uint8_t (*wire)[POLICY_FRAME_SIZE] = u_malloc(count * sizeof(*wire));
    int step = rc;
    if (!frames || !wire) rc = SQLITE_NOMEM;
    else {
        char channel[65]; sc_public_key_hex(group, channel);
        struct admin_log_record r = {.seq=head.seq,.tx_start=head.seq + 1,.timestamp=timestamp};
        memcpy(r.group, group, 32);
        memcpy(r.signer, group, 32);
        memcpy(r.prev_signature, head.signature, 64);
        rc = policy_frame(&r, seed, ADMIN_LOG_BEGIN, "{}", NULL, NULL, wire[used], &frames[used]);
        if (!rc) used++;
        while (!rc && step == SQLITE_ROW) {
            const uint8_t* member = sqlite3_column_blob(st, 0);
            if (!member || sqlite3_column_bytes(st, 0) != 32 || used > subjects) { rc = SQLITE_CORRUPT; break; }
            struct member_log_head cutoff;
            rc = -member_log_valid_head(db, channel, member, &cutoff, NULL);
            if (!rc) rc = policy_frame(&r, seed, ADMIN_LOG_CUTOFF, body, member, &cutoff, wire[used], &frames[used]);
            if (!rc) { used++; step = sqlite3_step(st); }
        }
        if (!rc && step != SQLITE_DONE) rc = step;
        if (!rc && used != subjects + 1) rc = SQLITE_CORRUPT;
        if (!rc) { rc = policy_frame(&r, seed, ADMIN_LOG_POLICY, body, NULL, NULL, wire[used], &frames[used]); used++; }
        if (!rc) rc = policy_frame(&r, seed, ADMIN_LOG_END, "{}", NULL, NULL, wire[used], &frames[used]);
    }
    rc = finish(st, rc);
    if (!rc) rc = admin_state_update(db, group, head.seq, frames, count, changed);
    DEBUG_DEBUG(DEBUG_CATEGORY_GROUP, "CHAT policy transaction group=%s flags=%u cutoffs=%llu changed=%d rc=%d",
        sc_public_key_hex(group, (char[65]){0}), flags, (unsigned long long)subjects, *changed, rc);
    u_free(wire);
    u_free(frames);
    return rc;
}

int admin_state_policy_write(sqlite3* db, const uint8_t group[32], const uint8_t seed[32],
    uint64_t timestamp, unsigned flags, int* changed) {
    if (changed) *changed = 0;
    if (!db || sqlite3_get_autocommit(db) || !group || !seed || !changed || !timestamp || (flags & ~ADMIN_POLICY_ALL)) {
        DEBUG_ERROR(DEBUG_CATEGORY_GROUP, "CHAT policy requires valid flags, group key and WRITE");
        return SQLITE_MISUSE;
    }
    unsigned current;
    int chat = 0, rc = chat_group(db, group, &chat);
    if (!rc && !chat) rc = SQLITE_MISMATCH;
    if (!rc) rc = admin_state_policy(db, group, &current);
    if (rc) return rc;
    if (flags == current) return SQLITE_OK;
    char body[32]; snprintf(body, sizeof(body), "{\"flags\":%u}", flags);
    if ((flags ^ current) & ADMIN_POLICY_CONTENT) return policy_transaction(db, group, seed, timestamp, flags, flags ^ current, body, changed);
    return append_group_action(db, group, group, seed, NULL, timestamp, ADMIN_LOG_POLICY, body, NULL, changed);
}

int admin_state_exclude_write(sqlite3* db, const uint8_t group[32], const uint8_t signer[32], const uint8_t seed[32],
    const uint8_t member[32], uint64_t timestamp, const uint8_t join[64], const struct member_log_head* cutoff, int* changed) {
    if (!member || !join || !cutoff) {
        DEBUG_ERROR(DEBUG_CATEGORY_GROUP, "administrative exclusion requires member, JOIN and cutoff");
        return SQLITE_MISUSE;
    }
    char hex[129], body[140];
    format_hex(join, 64, hex);
    snprintf(body, sizeof(body), "{\"join\":\"%s\"}", hex);
    return append_group_action(db, group, signer, seed, member, timestamp, ADMIN_LOG_EXCLUDE, body, cutoff, changed);
}

int admin_state_rights_write(sqlite3* db, const uint8_t group[32], const uint8_t signer[32], const uint8_t seed[32],
    const uint8_t member[32], uint64_t timestamp, unsigned grant, unsigned revoke, int* changed) {
    if (!member || ((grant | revoke) & ~ADMIN_RIGHT_ALL) || !(grant | revoke) || (grant & revoke)) {
        DEBUG_ERROR(DEBUG_CATEGORY_GROUP, "administrative rights edit invalid member or masks grant=%u revoke=%u", grant, revoke);
        return SQLITE_MISUSE;
    }
    char body[48];
    snprintf(body, sizeof(body), "{\"grant\":%u,\"revoke\":%u}", grant, revoke);
    return append_group_action(db, group, signer, seed, member, timestamp, ADMIN_LOG_ADMIN_RIGHTS, body, NULL, changed);
}

int admin_state_chat_member_flags_write(sqlite3* db, const uint8_t group[32], const uint8_t signer[32], const uint8_t seed[32], const uint8_t member[32],
    uint64_t timestamp, int verified, int supernode, int storage, int* changed) {
    if (changed) *changed = 0;
    if (!db || sqlite3_get_autocommit(db) || !group || !signer || !seed || !member || !changed || !timestamp ||
        verified < -1 || verified > 1 || supernode < -1 || supernode > 1 || storage < -1 || storage > 1) {
        DEBUG_ERROR(DEBUG_CATEGORY_GROUP, "CHAT member flags require signer, subject and WRITE");
        return SQLITE_MISUSE;
    }
    unsigned policy;
    int chat = 0, rc = chat_group(db, group, &chat);
    if (rc || !chat) return rc;
    rc = admin_state_policy(db, group, &policy);
    if (rc == SQLITE_NOTFOUND) return SQLITE_OK;
    struct admin_member_state before;
    if (!rc) rc = admin_state_member(db, group, member, &before);
    if (rc) return rc;
    if (!before.active || before.banned) {
        DEBUG_WARN(DEBUG_CATEGORY_GROUP, "CHAT member flags refused for inactive member=%s", sc_public_key_hex(member, (char[65]){0}));
        return SQLITE_AUTH;
    }
    struct admin_member_state after = before;
    if (verified >= 0) after.verified = verified;
    if (supernode >= 0) after.supernode = supernode;
    if (storage >= 0) after.storage = storage;
    if (before.verified == after.verified && before.supernode == after.supernode && before.storage == after.storage) return SQLITE_OK;
    struct member_log_head personal = {0};
    if (chat_rights(&before, policy) != chat_rights(&after, policy)) {
        char channel[65];
        if (member_log_head(db, sc_public_key_hex(group, channel), member, &personal)) return SQLITE_ERROR;
        if (personal.blocked) {
            DEBUG_WARN(DEBUG_CATEGORY_GROUP, "CHAT member flags refused for invalid journal member=%s", sc_public_key_hex(member, (char[65]){0}));
            return SQLITE_AUTH;
        }
    }
    char body[96];
    snprintf(body, sizeof(body), "{\"verified\":%d,\"supernode\":%d,\"storage\":%d}", after.verified, after.supernode, after.storage);
    return append_group_action(db, group, signer, seed, member, timestamp, ADMIN_LOG_MEMBER_FLAGS, body, &personal, changed);
}

int admin_state_leave_sign(sqlite3* db, const uint8_t group[32], const uint8_t member[32], const uint8_t seed[32],
    uint64_t timestamp, uint8_t wire[ADMIN_LEAVE_WIRE_SIZE]) {
    if (!db || !group || !member || !seed || !wire || !timestamp) {
        DEBUG_ERROR(DEBUG_CATEGORY_GROUP, "self-leave signature invalid arguments");
        return SQLITE_MISUSE;
    }
    struct admin_member_state state;
    struct admin_log_head head;
    struct member_log_head personal;
    int rc = admin_state_member(db, group, member, &state);
    if (!rc && (!state.active || state.banned)) rc = SQLITE_AUTH;
    if (!rc) rc = admin_log_head(db, group, &head);
    if (!rc && (!head.seq || head.seq == INT64_MAX)) rc = SQLITE_CONSTRAINT;
    char channel[65];
    if (!rc && member_log_head(db, sc_public_key_hex(group, channel), member, &personal)) rc = SQLITE_ERROR;
    if (!rc && personal.blocked) rc = SQLITE_AUTH;
    if (rc) {
        DEBUG_WARN(DEBUG_CATEGORY_GROUP, "self-leave signature refused group=%s rc=%d", sc_public_key_hex(group, channel), rc);
        return rc;
    }
    char join[129], body[140];
    format_hex(state.join, sizeof(state.join), join);
    snprintf(body, sizeof(body), "{\"join\":\"%s\"}", join);
    struct admin_log_record record = {.seq=head.seq + 1,.prev_seq=head.seq,.timestamp=timestamp,.action=ADMIN_LOG_LEAVE,
        .cut_seq=personal.seq,.body=(const uint8_t*)body,.body_size=sizeof(body) - 1};
    memcpy(record.group, group, 32);
    memcpy(record.signer, member, 32);
    memcpy(record.subject, member, 32);
    memcpy(record.prev_signature, head.signature, 64);
    memcpy(record.cut_hash, personal.hash, 32);
    size_t size = ADMIN_LEAVE_WIRE_SIZE;
    return admin_log_sign(&record, seed, wire, &size);
}

int admin_state_leave_write(sqlite3* db, const uint8_t group[32], const uint8_t origin[32], const uint8_t signer[32],
    const uint8_t seed[32], uint64_t timestamp, const uint8_t wire[ADMIN_LEAVE_WIRE_SIZE], int* changed) {
    if (!db || sqlite3_get_autocommit(db) || !group || !origin || !signer || !seed || !wire || !changed || !timestamp) {
        DEBUG_ERROR(DEBUG_CATEGORY_GROUP, "self-leave requires WRITE and signed message");
        return SQLITE_MISUSE;
    }
    const struct admin_log_frame original = {wire, ADMIN_LEAVE_WIRE_SIZE};
    struct admin_log_record leave;
    *changed = 0;
    int rc = admin_log_decode(&original, group, &leave);
    if (!rc && (leave.action != ADMIN_LOG_LEAVE || leave.tx_start || memcmp(leave.signer, origin, 32) ||
        memcmp(leave.subject, origin, 32))) rc = SQLITE_AUTH;
    int exists = 0;
    if (!rc) rc = leave_receipt(db, &leave, &exists);
    if (!rc && exists) {
        struct admin_member_state member;
        uint8_t episode[64];
        rc = payload_hex(db, &leave, "$.join", episode, sizeof(episode));
        if (!rc) rc = admin_state_member(db, group, origin, &member);
        if (!rc && (!member.active || memcmp(episode, member.join, 64))) return SQLITE_OK;
    }
    if (rc) return rc;

    struct admin_log_head head;
    rc = admin_log_head(db, group, &head);
    if (rc) return rc;
    if (leave.prev_seq == head.seq && !memcmp(leave.prev_signature, head.signature, 64))
        return admin_state_update(db, group, head.seq, &original, 1, changed);
    return admin_replay_transfer(db, &leave, &original, signer, seed, timestamp, changed);
}

int admin_state_invite_write(sqlite3* db, const uint8_t group[32], const uint8_t seed[32], const uint8_t member[32],
    uint64_t timestamp, int enabled, int* changed) {
    if (changed) *changed = 0;
    if (!db || sqlite3_get_autocommit(db) || !group || !seed || !member || !changed) {
        DEBUG_ERROR(DEBUG_CATEGORY_GROUP, "admin invitation right requires group key, subject and WRITE");
        return SQLITE_MISUSE;
    }
    struct admin_member_state prior;
    int rc = admin_state_member(db, group, member, &prior);
    if (rc || !prior.active) return rc;
    if (enabled ? (prior.owner_rights & ADMIN_RIGHT_INVITE) : (prior.denied & ADMIN_RIGHT_INVITE)) return SQLITE_OK;
    struct admin_log_head head;
    rc = admin_log_head(db, group, &head);
    if (rc) return rc;
    if (!head.seq || head.seq == INT64_MAX) return SQLITE_CONSTRAINT;
    char body[32];
    int n = snprintf(body, sizeof(body), "{\"%s\":%u}", enabled ? "grant" : "revoke", ADMIN_RIGHT_INVITE);
    struct admin_log_record record = {.seq=head.seq + 1,.prev_seq=head.seq,.timestamp=timestamp,.action=ADMIN_LOG_ADMIN_RIGHTS,
        .body=(const uint8_t*)body,.body_size=(size_t)n};
    memcpy(record.group, group, 32);
    memcpy(record.signer, group, 32);
    memcpy(record.subject, member, 32);
    memcpy(record.prev_signature, head.signature, 64);
    uint8_t wire[ADMIN_LOG_HEADER_SIZE + sizeof(body) + ADMIN_LOG_SIGNATURE_SIZE];
    size_t size = sizeof(wire);
    rc = admin_log_sign(&record, seed, wire, &size);
    if (rc) return rc;
    const struct admin_log_frame frame = {wire, size};
    return admin_state_update(db, group, head.seq, &frame, 1, changed);
}

int admin_state_join_write(sqlite3* db, const uint8_t group[32], const uint8_t inviter[32], const uint8_t inviter_seed[32],
    const uint8_t guest[32], const struct admin_join_consent* consent, uint64_t timestamp, struct admin_log_head* join, int* changed) {
    if (changed) *changed = 0;
    if (!db || sqlite3_get_autocommit(db) || !inviter_seed || !join || !changed || timestamp > INT64_MAX) {
        DEBUG_ERROR(DEBUG_CATEGORY_GROUP, "admin JOIN append requires identity, outputs and WRITE");
        return SQLITE_MISUSE;
    }

    const char* stage = "consent";
    int rc = admin_join_consent_verify(group, inviter, guest, consent);
    struct admin_member_state author, member;
    if (rc) goto done;
    stage = "current authorities";
    if (memcmp(group, inviter, 32)) {
        rc = admin_state_member(db, group, inviter, &author);
        if (!rc) rc = member_can_invite(db, group, &author);
        if (rc) goto done;
    }
    rc = admin_state_member(db, group, guest, &member);
    if (rc) goto done;
    if (member.banned) { rc = SQLITE_AUTH; goto done; }

    uint8_t key[32];
    struct admin_log_head known, head;
    stage = "attempt lookup";
    rc = join_attempt_key(group, inviter, guest, consent->attempt, key);
    if (!rc) rc = join_attempt_read(db, group, key, &known);
    if (rc) goto done;
    if (known.seq) {
        if (member.active && !memcmp(member.join, known.signature, 64)) {
            *join = known;
            DEBUG_DEBUG(DEBUG_CATEGORY_GROUP, "admin JOIN retry attempt=%016llx seq=%llu", (unsigned long long)consent->attempt,
                (unsigned long long)known.seq);
            return SQLITE_OK;
        }
        rc = SQLITE_AUTH;
        stage = "attempt belongs to a closed episode";
        goto done;
    }

    stage = "head";
    rc = admin_log_head(db, group, &head);
    if (rc) goto done;
    if (!head.seq || head.seq == INT64_MAX) { rc = head.seq ? SQLITE_FULL : SQLITE_NOTFOUND; goto done; }

    char hex[129], body[192];
    format_hex(consent->signature, 64, hex);
    int length = snprintf(body, sizeof(body), "{\"attempt\":\"%016llx\",\"consent\":\"%s\"}", (unsigned long long)consent->attempt, hex);
    struct admin_log_record record = {.seq=head.seq + 1,.prev_seq=head.seq,.timestamp=timestamp,.action=ADMIN_LOG_JOIN,
        .body=(const uint8_t*)body,.body_size=(size_t)length};
    memcpy(record.group, group, 32);
    memcpy(record.signer, inviter, 32);
    memcpy(record.subject, guest, 32);
    memcpy(record.prev_signature, head.signature, 64);
    uint8_t wire[ADMIN_LOG_HEADER_SIZE + sizeof(body) + ADMIN_LOG_SIGNATURE_SIZE];
    size_t size = sizeof(wire);
    stage = "sign and apply";
    rc = admin_log_sign(&record, inviter_seed, wire, &size);
    if (!rc) {
        const struct admin_log_frame frame = {wire,size};
        rc = admin_state_update(db, group, head.seq, &frame, 1, changed);
        if (!rc && !*changed) rc = SQLITE_CONSTRAINT;
    }
    if (!rc) {
        join->seq = record.seq;
        memcpy(join->signature, wire + size - ADMIN_LOG_SIGNATURE_SIZE, 64);
        DEBUG_INFO(DEBUG_CATEGORY_GROUP, "admin JOIN appended ch=%s guest=%s attempt=%016llx seq=%llu",
            sc_public_key_hex(group, (char[65]){0}), sc_public_key_hex(guest, (char[65]){0}),
            (unsigned long long)consent->attempt, (unsigned long long)record.seq);
        return SQLITE_OK;
    }
done:
    DEBUG_WARN(DEBUG_CATEGORY_GROUP, "admin JOIN rejected ch=%s guest=%s attempt=%016llx stage=%s rc=%d",
        sc_public_key_hex(group, (char[65]){0}), sc_public_key_hex(guest, (char[65]){0}),
        (unsigned long long)(consent ? consent->attempt : 0), stage, rc);
    return rc;
}

int admin_state_create(sqlite3* db, const uint8_t group[32], const uint8_t group_seed[32], const uint8_t founder[32],
    const uint8_t join_sig[64], uint64_t timestamp, const char* initial, const unsigned* initial_policy) {
    if (!db || sqlite3_get_autocommit(db) || !group || !group_seed || !founder || !join_sig || !initial ||
        (initial_policy && (*initial_policy & ~ADMIN_POLICY_ALL))) {
        DEBUG_ERROR(DEBUG_CATEGORY_GROUP, "admin projection genesis requires identity, description, valid policy and WRITE");
        return SQLITE_MISUSE;
    }
    char signature[129];
    format_hex(join_sig, 64, signature);
    char* body = initial_policy
        ? sqlite3_mprintf("{\"join_sig\":\"%s\",\"group_info\":%s,\"policy_flags\":%u}", signature, initial, *initial_policy)
        : sqlite3_mprintf("{\"join_sig\":\"%s\",\"group_info\":%s}", signature, initial);
    size_t body_size = body ? strlen(body) : 0;
    size_t size = ADMIN_LOG_HEADER_SIZE + body_size + ADMIN_LOG_SIGNATURE_SIZE;
    uint8_t* wire = body && body_size <= ADMIN_LOG_BODY_MAX ? u_malloc(size) : NULL;
    int rc = !body || (body_size <= ADMIN_LOG_BODY_MAX && !wire) ? SQLITE_NOMEM :
        body_size > ADMIN_LOG_BODY_MAX ? SQLITE_TOOBIG : SQLITE_OK;
    if (!rc) {
        struct admin_log_record record = {.seq=1,.timestamp=timestamp,.action=ADMIN_LOG_GENESIS,
            .body=(const uint8_t*)body,.body_size=body_size};
        memcpy(record.group, group, 32);
        memcpy(record.signer, group, 32);
        memcpy(record.subject, founder, 32);
        rc = admin_log_sign(&record, group_seed, wire, &size);
    }
    if (!rc) {
        const struct admin_log_frame frame = {wire,size};
        int changed;
        rc = admin_state_update(db, group, 0, &frame, 1, &changed);
        if (!rc && !changed) rc = SQLITE_CONSTRAINT;
    }
    u_free(wire);
    sqlite3_free(body);
    if (rc) DEBUG_WARN(DEBUG_CATEGORY_GROUP, "admin projection genesis rejected rc=%d", rc);
    return rc;
}
